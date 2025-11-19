# RFC-0006: Chunk Pre-Creation for High-Ingest Workloads

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Implement proactive chunk creation to avoid insert latency spikes when new chunks must be created on-demand during high-throughput ingestion.

## Motivation

When the first tuple arrives for a new time range, TimescaleDB creates a new chunk. This involves:
- Catalog updates
- Table creation
- Constraint creation
- Index creation

This takes 10-50ms, causing latency spikes during steady ingestion:

```
Insert latencies over time:
99%:   0.5ms (normal)
99.9%: 50ms  (chunk creation spike)
```

### Problems Solved

1. **Latency spikes**: P99.9 latency during chunk creation
2. **Throughput dips**: Serialization during chunk creation
3. **Unpredictability**: Hard to guarantee SLOs

### Expected Benefits

- 50% reduction in P99 insert latency
- Elimination of chunk creation spikes
- Predictable insert performance

## Detailed Design

### Pre-Creation Strategy

Create chunks ahead of time based on:
1. **Time**: Create chunks for upcoming time ranges
2. **Policy**: Background job to maintain chunk buffer

### Architecture

```
                 ┌─────────────────┐
                 │ Pre-creation    │
                 │ Background Job  │
                 └────────┬────────┘
                          │
                          ▼
                 ┌─────────────────┐
                 │ Chunk Buffer    │
                 │ (N empty chunks │
                 │  ready for use) │
                 └────────┬────────┘
                          │
                          ▼
                 ┌─────────────────┐
                 │ Insert Path     │
                 │ (finds existing │
                 │  chunk)         │
                 └─────────────────┘
```

### Configuration

```sql
-- Enable pre-creation with buffer size
SELECT add_chunk_precreation_policy(
    'metrics',
    buffer_count => 4,           -- Keep 4 chunks ready
    check_interval => '1 minute' -- Check every minute
);
```

### Pre-Creation Job

```c
void
ts_precreate_chunks_job(BgwJob *job) {
    Hypertable *ht = ts_hypertable_get_by_id(job->hypertable_id);
    int buffer_count = job->config.buffer_count;

    // Get latest chunk's end time
    int64 latest_end = get_latest_chunk_end(ht);

    // Get chunk interval
    int64 interval = get_chunk_interval(ht);

    // Count existing empty (future) chunks
    int empty_count = count_empty_chunks(ht, latest_end);

    // Create more if needed
    while (empty_count < buffer_count) {
        int64 next_start = latest_end + (empty_count * interval);
        int64 next_end = next_start + interval;

        // Create chunk for time range
        create_chunk_for_range(ht, next_start, next_end);

        empty_count++;
    }
}
```

### Chunk Creation Function

```c
static Chunk *
create_chunk_for_range(Hypertable *ht, int64 start, int64 end) {
    // Create dimension slice for time range
    DimensionSlice *slice = ts_dimension_slice_create(
        ht->space->dimensions[0].fd.id,
        start,
        end
    );

    // Create hypercube
    Hypercube *cube = ts_hypercube_from_slices(list_make1(slice));

    // Create chunk
    Chunk *chunk = ts_chunk_create(
        ht,
        cube,
        NULL,  // No specific point
        NULL   // No table prefix
    );

    // Log creation
    elog(LOG, "Pre-created chunk %d for hypertable %d, range [%ld, %ld)",
         chunk->fd.id, ht->fd.id, start, end);

    return chunk;
}
```

### Insert Path Integration

The insert path already handles existing chunks efficiently:

```c
// In ts_chunk_find_or_create (existing code)
Chunk *
ts_chunk_find_or_create(Hypertable *ht, Point *point, ...) {
    // First try to find existing chunk (cache lookup)
    Chunk *chunk = ts_chunk_cache_get(ht->space, point);

    if (chunk)
        return chunk;  // Fast path: pre-created chunk found

    // Slow path: create on demand
    // This should rarely happen with pre-creation
    return ts_chunk_create(ht, ...);
}
```

### Space-Partitioned Hypertables

For hypertables with space partitioning, pre-create chunks for each partition:

```c
static void
precreate_chunks_with_space(Hypertable *ht, int64 start, int64 end) {
    int num_partitions = ht->space->num_dimensions > 1 ?
                         ht->space->dimensions[1].fd.num_slices : 1;

    for (int i = 0; i < num_partitions; i++) {
        // Create chunk for each space partition
        create_chunk_for_range_and_partition(ht, start, end, i);
    }
}
```

### Cleanup of Unused Chunks

Pre-created chunks that are never used (e.g., data stops arriving) should be cleaned up:

```c
void
ts_cleanup_empty_chunks_job(BgwJob *job) {
    Hypertable *ht = ts_hypertable_get_by_id(job->hypertable_id);

    // Find chunks with no data that are past their time range
    List *empty_old_chunks = find_empty_old_chunks(
        ht,
        job->config.cleanup_after
    );

    // Drop them
    foreach(lc, empty_old_chunks) {
        Chunk *chunk = lfirst(lc);
        ts_chunk_drop(chunk, DROP_RESTRICT);
    }
}
```

## Example Usage

### Setup

```sql
-- Create hypertable with pre-creation
CREATE TABLE metrics (
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('metrics', 'time',
    chunk_time_interval => INTERVAL '1 day'
);

-- Enable pre-creation policy
SELECT add_chunk_precreation_policy(
    'metrics',
    buffer_count => 7,             -- Week's worth of chunks
    check_interval => INTERVAL '1 hour'
);
```

### Monitoring

```sql
-- View pre-created chunks
SELECT chunk_name, range_start, range_end, is_empty
FROM timescaledb_information.chunks
WHERE hypertable_name = 'metrics'
  AND is_empty = true
ORDER BY range_start;

-- View policy status
SELECT *
FROM timescaledb_information.jobs
WHERE proc_name = 'chunk_precreation';
```

### Before vs After

**Before (without pre-creation):**
```
Insert latency P99.9: 50ms (chunk creation spike)
```

**After (with pre-creation):**
```
Insert latency P99.9: 0.8ms (no spikes)
```

## Implementation Plan

### Phase 1: Core Functionality (1 week)
1. Implement create_chunk_for_range()
2. Create pre-creation job function
3. Add policy API

### Phase 2: Configuration (3 days)
1. Add job configuration parameters
2. Create add/remove policy functions
3. Handle space-partitioned tables

### Phase 3: Cleanup (3 days)
1. Implement unused chunk cleanup
2. Add cleanup policy option
3. Handle edge cases

### Phase 4: Testing (4 days)
1. Latency benchmarks
2. Edge case testing
3. Integration tests

**Total estimated effort: 2-3 weeks**

## Backwards Compatibility

**Fully backwards compatible:**
- Pre-creation is opt-in via policy
- No changes to default behavior
- No storage format changes

## Alternatives Considered

### 1. Async Chunk Creation

Create chunks asynchronously after insert.

**Rejected because:**
- Doesn't eliminate first-insert latency
- Complexity of async coordination

### 2. Pooled Chunk Templates

Pre-create table templates, instantiate on demand.

**Rejected because:**
- PostgreSQL doesn't support table templates
- Would need custom implementation

### 3. Reduced Chunk Creation Cost

Optimize chunk creation itself.

**Complementary but:**
- Still has inherent cost (DDL, indexes)
- Pre-creation eliminates cost from insert path

## Open Questions

1. **Space partitions**: Pre-create for all partitions or just used ones?

2. **Dynamic intervals**: What if chunk_time_interval changes?

3. **Multi-node**: How does this work with distributed hypertables?

4. **Monitoring**: How to alert if pre-creation falls behind?

## Success Criteria

- [ ] P99 insert latency reduced by 50%
- [ ] Elimination of chunk creation spikes in steady state
- [ ] Empty chunk cleanup works correctly
- [ ] No regression for workloads without pre-creation
- [ ] All existing tests pass

## Appendix: Latency Analysis

### Chunk Creation Breakdown

| Operation | Time |
|-----------|------|
| Catalog insert | 5ms |
| Table creation | 10ms |
| Constraint creation | 5ms |
| Index creation | 20ms |
| **Total** | **40ms** |

### With Pre-Creation

| Operation | Time |
|-----------|------|
| Cache lookup | 0.01ms |
| Lock acquisition | 0.1ms |
| **Total** | **0.11ms** |

**Improvement: 360×**
