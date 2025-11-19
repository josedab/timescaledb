# Query Optimization: How TimescaleDB Makes Time-Series Queries Fast

> **Analysis based on commit:** [`6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`](https://github.com/timescale/timescaledb/tree/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0)

## What You'll Learn

- How chunk exclusion eliminates irrelevant data at planning time
- Runtime filtering with the ChunkAppend custom executor
- How continuous aggregates provide pre-computed results
- Partial aggregation and pushdown optimization

## Introduction

TimescaleDB's headline feature is performance—10-100x faster queries on time-series data compared to vanilla PostgreSQL. But how does it actually achieve this?

The answer isn't a single optimization but a combination of techniques: eliminating chunks at planning time, filtering at runtime, pre-computing aggregates, and pushing computation down to chunks. Let's explore each.

## Chunk Exclusion: The Foundation

The most important optimization is **chunk exclusion**—eliminating chunks from the query plan based on WHERE clause predicates.

### The Problem

Consider a hypertable with a year of data in daily chunks—365 chunks. A query for the last hour should only touch one chunk, but standard PostgreSQL would plan to scan all 365.

### The Solution

TimescaleDB's planner hook analyzes WHERE clauses and excludes chunks that can't contain matching rows.

From [`src/planner/expand_hypertable.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/expand_hypertable.c):

```c
// Simplified chunk exclusion logic
List *
ts_plan_expand_hypertable_chunks(Hypertable *ht, PlannerInfo *root,
                                  RelOptInfo *rel) {
    List *result = NIL;

    // Get restriction info from WHERE clause
    HypertableRestrictInfo *hri = ts_hypertable_restrict_info_create(rel);

    // Extract time range from predicates
    ts_hypertable_restrict_info_add_restrictions(hri, rel->baserestrictinfo);

    // Get only chunks that overlap the time range
    List *chunks = ts_chunk_get_chunks_in_range(
        ht,
        hri->dimension_ranges,  // e.g., [now() - 1 hour, now()]
        ...
    );

    // Add each matching chunk to plan
    foreach(lc, chunks) {
        Chunk *chunk = lfirst(lc);
        result = lappend(result, expand_single_chunk(chunk, ...));
    }

    return result;
}
```

### The Algorithm

Chunk exclusion uses the chunk's dimension slices (time ranges):

```
Query: WHERE time > '2024-01-15' AND time < '2024-01-16'

Chunks:
  chunk_1: [2024-01-01, 2024-01-08)  → EXCLUDE (ends before query)
  chunk_2: [2024-01-08, 2024-01-15)  → EXCLUDE (ends before query)
  chunk_3: [2024-01-15, 2024-01-22)  → INCLUDE (overlaps)
  chunk_4: [2024-01-22, 2024-01-29)  → EXCLUDE (starts after query)
```

The exclusion check is simple interval comparison:
```c
// Include if: chunk.end > query.start AND chunk.start < query.end
bool include = (chunk_end > query_start) && (chunk_start < query_end);
```

### Impact

For typical time-series workloads:
- **Recent data queries**: 95-99% of chunks excluded
- **Historical analysis**: Depends on range, often 80%+ excluded
- **Planning time**: Minimal overhead (microseconds per chunk check)

## Runtime Filtering: ChunkAppend

Chunk exclusion works great for constant predicates. But what about:

```sql
-- Parameterized query
PREPARE recent_data(timestamptz) AS
  SELECT * FROM metrics WHERE time > $1;

EXECUTE recent_data(now() - interval '1 hour');
```

At planning time, `$1` is unknown—we can't exclude chunks. This is where **ChunkAppend** comes in.

### The Custom Executor Node

ChunkAppend is a custom executor node that filters chunks at runtime:

```c
// From src/nodes/chunk_append/exec.c
typedef struct ChunkAppendState {
    CustomScanState css;
    List *initial_subplans;      // All chunks
    List *filtered_subplans;     // After runtime filtering
    Oid *chunk_relids;
    // ...
} ChunkAppendState;
```

### Runtime Exclusion

When the executor initializes ChunkAppend, it has access to parameter values:

```c
static void
chunk_append_begin(CustomScanState *node, EState *estate, int eflags) {
    ChunkAppendState *state = (ChunkAppendState *) node;

    // Now we know parameter values
    foreach(lc, state->initial_subplans) {
        SubPlan *subplan = lfirst(lc);

        // Check if chunk matches runtime predicates
        if (chunk_matches_runtime_constraints(subplan, estate)) {
            state->filtered_subplans = lappend(
                state->filtered_subplans,
                subplan
            );
        }
    }
}
```

### Query Plan Example

```sql
EXPLAIN SELECT * FROM metrics WHERE time > now() - interval '1 hour';

->  Custom Scan (ChunkAppend) on metrics
      Chunks excluded during startup: 364
      ->  Seq Scan on _hyper_1_365_chunk
            Filter: (time > (now() - '01:00:00'))
```

The "Chunks excluded during startup" line shows runtime exclusion in action.

## Continuous Aggregates: Pre-Computed Results

For aggregate queries, even chunk exclusion isn't enough. Scanning and aggregating millions of rows is slow.

### The Solution

Continuous aggregates pre-compute and incrementally maintain aggregations:

```sql
-- Create continuous aggregate
CREATE MATERIALIZED VIEW hourly_metrics
WITH (timescaledb.continuous) AS
SELECT
    time_bucket('1 hour', time) AS hour,
    device_id,
    avg(temperature) AS avg_temp,
    max(temperature) AS max_temp
FROM metrics
GROUP BY 1, 2;

-- Query hits pre-computed data
SELECT * FROM hourly_metrics
WHERE hour > now() - interval '1 day';
```

### Incremental Maintenance

The key is **incremental refresh**—only recomputing affected buckets:

From [`tsl/src/continuous_aggs/refresh.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/continuous_aggs/refresh.c):

```c
void
continuous_agg_refresh_internal(ContinuousAgg *cagg,
                                int64 start, int64 end) {
    // 1. Find invalidated buckets in range
    List *invalidations = get_invalidations(cagg, start, end);

    // 2. For each invalidated bucket, recompute
    foreach(lc, invalidations) {
        TimeBucket *bucket = lfirst(lc);

        // Query source data for this bucket
        Datum result = compute_aggregate(cagg, bucket);

        // MERGE into materialization
        merge_into_materialization(cagg, bucket, result);
    }

    // 3. Clear processed invalidations
    clear_invalidations(cagg, invalidations);
}
```

### Invalidation Tracking

When data changes, affected buckets are marked invalid:

```c
// On INSERT to source hypertable
void
track_invalidation(Hypertable *ht, HeapTuple tuple) {
    // Extract time value
    int64 time = get_time_value(tuple);

    // Determine which buckets are affected
    int64 bucket_start = time_bucket_start(time);

    // Record invalidation (very cheap - just a log entry)
    record_invalidation(ht->id, bucket_start);
}
```

This is **lazy invalidation**—we just record that something changed. Actual recomputation happens during refresh.

### Real-Time Aggregation

By default, queries combine materialized and recent data:

```sql
-- Returns: materialized data + unmaterialized recent data
SELECT * FROM hourly_metrics WHERE hour > now() - interval '1 day';
```

The query planner rewrites this to UNION the materialized table with aggregated recent data.

## Partial Aggregation

For queries that can't use continuous aggregates, TimescaleDB optimizes standard aggregates through **partial aggregation**.

### The Concept

Instead of:
1. Collect all rows from all chunks
2. Compute aggregate once

TimescaleDB does:
1. Compute partial aggregate per chunk (in parallel)
2. Combine partial results

### Implementation

From [`src/planner/partialize.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/partialize.c):

```c
// Transform aggregate for parallel execution
static void
partialize_agg(PlannerInfo *root, Aggref *agg, ...) {
    // Create partial aggregate (runs per-chunk)
    Aggref *partial = copyObject(agg);
    partial->aggsplit = AGGSPLIT_INITIAL_SERIAL;

    // Create finalize aggregate (combines results)
    Aggref *finalize = copyObject(agg);
    finalize->aggsplit = AGGSPLIT_FINAL_DESERIAL;
}
```

### Query Plan

```sql
EXPLAIN SELECT avg(temperature) FROM metrics WHERE time > now() - interval '1 day';

->  Finalize Aggregate
      ->  Gather
            Workers Planned: 4
            ->  Partial Aggregate
                  ->  Parallel Seq Scan on _hyper_1_365_chunk
```

The partial results (sum and count for avg) are computed per worker, then combined.

## Compressed Chunk Optimization

When querying compressed data, additional optimizations apply.

### Vectorized Operations

For aggregates on compressed data, TimescaleDB can operate directly on compressed batches:

```c
// From tsl/src/nodes/vector_agg/
// Instead of decompressing all rows, compute aggregate on batch metadata

// For COUNT: use batch.count
// For MIN/MAX: use batch.min, batch.max
// For SUM: decompress and sum (still batched)
```

### Batch Skipping

Compressed segments include min/max metadata. The DecompressChunk node uses this:

```c
// Skip entire segment if it can't match
if (segment.max_time < query_min_time) {
    // Skip 1000 rows without decompression
    continue;
}
```

This can eliminate 90%+ of data for selective queries.

## Custom Scan Nodes

TimescaleDB implements several custom scan nodes for specialized operations.

### GapFill

Fills gaps in time-series data:

```sql
SELECT
    time_bucket_gapfill('1 hour', time) AS hour,
    locf(avg(temperature)) AS temperature  -- Last observation carried forward
FROM metrics
WHERE time > now() - interval '1 day'
GROUP BY 1;
```

### Skip Scan

For queries with `DISTINCT ON`:

```sql
-- Get latest reading per device (skip scan optimization)
SELECT DISTINCT ON (device_id) *
FROM metrics
ORDER BY device_id, time DESC;
```

Instead of scanning all rows, skip scan jumps to the next distinct value.

## Analyzing Query Performance

### EXPLAIN ANALYZE

Always use `EXPLAIN ANALYZE` to understand query execution:

```sql
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
SELECT avg(temperature)
FROM metrics
WHERE time > now() - interval '1 hour';
```

Key things to look for:
- **Chunks excluded during startup**: Runtime exclusion count
- **Actual time**: Real execution time
- **Buffers**: Shared/local buffer hits and reads

### TimescaleDB-Specific Output

```sql
->  Custom Scan (ChunkAppend) on metrics
      Chunks excluded during startup: 364
      ->  Custom Scan (DecompressChunk)
            Batches removed by filter: 95
```

## Optimization Guidelines

### 1. Design for Chunk Exclusion

```sql
-- Good: time predicate allows exclusion
WHERE time > now() - interval '1 hour'

-- Bad: no time predicate
WHERE device_id = 'sensor_1'
-- (Still scans all chunks, unless partitioned by device_id)
```

### 2. Choose Chunk Size Wisely

- **Too small**: Planning overhead, many chunks to manage
- **Too large**: Less exclusion benefit, bigger chunks to scan
- **Rule of thumb**: 25% of memory per chunk, or 1 million rows

### 3. Use Continuous Aggregates

For frequently-run aggregate queries:
```sql
-- Runs in milliseconds instead of seconds
SELECT * FROM hourly_metrics WHERE hour > now() - interval '7 days';
```

### 4. Compress Old Data

Compression provides:
- Storage savings (85-95%)
- Query speedup via batch skipping
- Better cache efficiency

## Key Takeaways

1. **Chunk exclusion** at planning time eliminates most chunks for time-range queries, reducing scanned data by 10-100x.

2. **ChunkAppend** provides runtime exclusion for parameterized queries when compile-time exclusion isn't possible.

3. **Continuous aggregates** pre-compute and incrementally maintain aggregations, turning O(n) queries into O(1).

4. **Partial aggregation** enables parallel aggregate computation across chunks.

5. **Batch skipping** on compressed data uses min/max metadata to skip entire segments without decompression.

## Next Steps

In the next post, we'll examine TimescaleDB's performance characteristics in detail, including current bottlenecks and optimization opportunities.

## Code References

- Chunk exclusion: [`src/planner/expand_hypertable.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/expand_hypertable.c)
- ChunkAppend executor: [`src/nodes/chunk_append/`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/nodes/chunk_append/)
- Continuous agg refresh: [`tsl/src/continuous_aggs/refresh.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/continuous_aggs/refresh.c)
- Partial aggregation: [`src/planner/partialize.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/partialize.c)
- Vector aggregation: [`tsl/src/nodes/vector_agg/`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/nodes/vector_agg/)
