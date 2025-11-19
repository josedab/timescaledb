# RFC-0002: Parallel Compression

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Enable parallel compression of chunks by processing multiple segments concurrently using PostgreSQL's background worker infrastructure.

## Motivation

Chunk compression is currently single-threaded. For large chunks with millions of rows, compression can take minutes:

```
Chunk size: 10M rows
Segments: 10,000 (at 1000 rows/segment)
Current: Serial processing → 10,000 × 1ms = 10s
Parallel: 4 workers → 2.5s
```

### Problems Solved

1. **Compression latency**: Large chunks take too long to compress
2. **Resource utilization**: Only one CPU core used
3. **Policy delays**: Compression policies fall behind

### Expected Benefits

- 2-4x compression throughput (scales with worker count)
- Better CPU utilization
- Faster policy completion

## Detailed Design

### Architecture Overview

```
                    ┌─────────────────┐
                    │ Compression Job │
                    └────────┬────────┘
                             │
                    ┌────────▼────────┐
                    │ Coordinator     │
                    │ - Segment queue │
                    │ - Result merge  │
                    └────────┬────────┘
                             │
           ┌─────────────────┼─────────────────┐
           │                 │                 │
    ┌──────▼──────┐   ┌──────▼──────┐   ┌──────▼──────┐
    │  Worker 1   │   │  Worker 2   │   │  Worker 3   │
    │ Segments    │   │ Segments    │   │ Segments    │
    │ 1,4,7,...   │   │ 2,5,8,...   │   │ 3,6,9,...   │
    └─────────────┘   └─────────────┘   └─────────────┘
```

### Segment Queue

Use a shared work queue for segment distribution:

```c
typedef struct CompressionWorkQueue {
    slock_t lock;
    int next_segment;           // Next segment to process
    int total_segments;         // Total segments in chunk
    bool complete;              // All segments queued
    Oid chunk_relid;            // Chunk being compressed
    CompressionSettings *settings;
} CompressionWorkQueue;

// Worker pulls segments from queue
static int
get_next_segment(CompressionWorkQueue *queue) {
    int segment;

    SpinLockAcquire(&queue->lock);
    if (queue->next_segment >= queue->total_segments) {
        SpinLockRelease(&queue->lock);
        return -1;  // No more work
    }
    segment = queue->next_segment++;
    SpinLockRelease(&queue->lock);

    return segment;
}
```

### Worker Implementation

Each worker compresses assigned segments independently:

```c
void
compression_worker_main(Datum arg) {
    CompressionWorkQueue *queue = (CompressionWorkQueue *) arg;
    int segment;

    // Connect to database
    BackgroundWorkerInitializeConnection(queue->dbname, NULL, 0);

    // Process segments until queue empty
    while ((segment = get_next_segment(queue)) >= 0) {
        // Read segment data
        SegmentData *data = read_segment(queue->chunk_relid, segment);

        // Compress segment
        CompressedSegment *compressed = compress_segment(
            data,
            queue->settings
        );

        // Write to compressed chunk
        write_compressed_segment(
            queue->compressed_relid,
            compressed
        );
    }
}
```

### Coordinator Logic

The main compression function coordinates workers:

```c
void
tsl_compress_chunk_parallel(Oid chunk_relid, int num_workers) {
    CompressionWorkQueue *queue;
    BackgroundWorkerHandle *handles[MAX_WORKERS];

    // Set up shared state
    queue = setup_compression_queue(chunk_relid);

    // Launch workers
    for (int i = 0; i < num_workers; i++) {
        handles[i] = launch_compression_worker(queue);
    }

    // Wait for completion
    for (int i = 0; i < num_workers; i++) {
        wait_for_worker(handles[i]);
    }

    // Finalize (update catalog, etc.)
    finalize_compression(chunk_relid, queue->compressed_relid);
}
```

### Concurrency Control

Key concurrency considerations:

1. **Segment independence**: Segments are independent, no coordination needed
2. **Write coordination**: Use per-segment locking for compressed table writes
3. **Error handling**: If any worker fails, abort entire compression

```c
// Write with segment-level locking
static void
write_compressed_segment(Oid relid, CompressedSegment *seg) {
    Relation rel = table_open(relid, RowExclusiveLock);

    // Insert compressed segment
    // Each segment is independent, no conflict possible

    table_close(rel, NoLock);
}
```

### Configuration

New GUC parameters:

```c
// Maximum workers per compression job
DefineCustomIntVariable(
    "timescaledb.compression_workers",
    "Number of parallel workers for compression",
    NULL,
    &ts_guc_compression_workers,
    4,      // Default
    1,      // Min
    32,     // Max
    PGC_USERSET,
    0, NULL, NULL, NULL
);

// Minimum chunk size for parallel compression
DefineCustomIntVariable(
    "timescaledb.compression_parallel_threshold",
    "Minimum rows for parallel compression",
    NULL,
    &ts_guc_compression_parallel_threshold,
    100000,  // Default: 100K rows
    1000,    // Min
    INT_MAX, // Max
    PGC_USERSET,
    0, NULL, NULL, NULL
);
```

## Example Usage

### Before

```sql
-- Compress large chunk (serial)
SELECT compress_chunk('_timescaledb_internal._hyper_1_1_chunk');
-- Time: 15000ms (15 seconds)
```

### After

```sql
-- Set parallel workers
SET timescaledb.compression_workers = 4;

-- Compress large chunk (parallel)
SELECT compress_chunk('_timescaledb_internal._hyper_1_1_chunk');
-- Time: 4000ms (4 seconds)
```

### Monitoring

```sql
-- View compression progress
SELECT * FROM timescaledb_information.compression_progress;

chunk_id | segments_total | segments_complete | workers_active
---------|----------------|-------------------|---------------
1        | 10000          | 7500              | 4
```

## Implementation Plan

### Phase 1: Infrastructure (1 week)
1. Implement CompressionWorkQueue in shared memory
2. Create worker registration and launch logic
3. Add GUC parameters

### Phase 2: Worker Implementation (1 week)
1. Implement compression_worker_main()
2. Add segment reading/writing with proper locking
3. Error handling and cleanup

### Phase 3: Coordinator (3 days)
1. Implement coordinator logic
2. Progress tracking
3. Graceful shutdown

### Phase 4: Testing (1 week)
1. Correctness testing (parallel vs serial results)
2. Concurrency stress testing
3. Performance benchmarking

### Phase 5: Documentation (2 days)
1. Update docs
2. Add monitoring views
3. Performance tuning guide

**Total estimated effort: 3-4 weeks**

## Backwards Compatibility

**Fully backwards compatible:**
- Default behavior unchanged (can set workers=1)
- No storage format changes
- No API changes

New behavior is opt-in via GUC parameter.

## Alternatives Considered

### 1. PostgreSQL Parallel Query

Use PostgreSQL's built-in parallel query infrastructure.

**Rejected because:**
- Not designed for custom executor nodes
- Limited control over worker allocation
- Doesn't fit compression's batch model

### 2. External Process Pool

Use external processes (not background workers).

**Rejected because:**
- More complex deployment
- Less integrated
- Security concerns

### 3. Async/Coroutine Model

Use cooperative multitasking within single process.

**Rejected because:**
- Limited parallelism (single core)
- Complex state management
- PostgreSQL not designed for it

## Open Questions

1. **Worker crashes**: How to handle partial compression if a worker crashes mid-segment?

2. **Resource limits**: Should we respect `max_parallel_workers` or have separate limit?

3. **Policy integration**: Should compression policies automatically use parallel compression?

4. **Memory**: How to manage memory across workers (each needs working set)?

## Success Criteria

- [ ] 2-4x throughput improvement with 4 workers
- [ ] Linear scaling up to 8 workers
- [ ] No correctness regressions
- [ ] Graceful handling of worker failures
- [ ] Memory usage bounded (not 4x)
- [ ] All existing tests pass

## Appendix: Resource Estimation

### Memory Usage

Each worker needs:
- ~1.1MB per batch for compression working set
- ~100KB for segment data
- PostgreSQL overhead

With 4 workers: ~5MB additional memory (acceptable)

### CPU Usage

Compression is CPU-bound. Expected scaling:
- 1 worker: 1x (baseline)
- 2 workers: 1.9x (some coordination overhead)
- 4 workers: 3.5x
- 8 workers: 6x

### I/O Impact

Parallel reads might saturate storage:
- Monitor I/O wait
- Consider I/O scheduling
- SSD recommended for best results
