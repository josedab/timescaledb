# RFC-0004: Per-Batch Memory Context Reset

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Implement consistent per-batch memory context reset patterns across all batch-processing operations to bound memory usage at O(1) instead of O(n).

## Motivation

Some batch operations in TimescaleDB accumulate memory throughout processing without periodic reset:

```c
// Current pattern in some places
while ((tuple = get_next()) != NULL) {
    result = process(tuple);  // Allocates memory
    // Memory not freed until entire operation completes
}
```

For large operations (millions of rows), this leads to:
- Memory bloat
- OOM errors
- Poor cache behavior

### Problems Solved

1. **Memory growth**: Unbounded memory usage during batch operations
2. **OOM errors**: Large operations fail unnecessarily
3. **Performance**: Poor memory locality affects cache efficiency

### Expected Benefits

- Bounded memory usage: O(1) instead of O(n)
- Predictable resource consumption
- Better performance through cache efficiency

## Detailed Design

### Identify Problem Areas

Audit the codebase for batch operations without proper context reset:

**Known locations:**
- Some compression paths
- COPY operations
- Bulk inserts
- Background job processing

### Standard Pattern

Implement consistent pattern across all batch operations:

```c
void
process_batch_operation(Relation rel) {
    MemoryContext batch_ctx = AllocSetContextCreate(
        CurrentMemoryContext,
        "BatchOperation",
        ALLOCSET_DEFAULT_SIZES
    );
    MemoryContext old_ctx = CurrentMemoryContext;

    int batch_count = 0;
    const int RESET_INTERVAL = 1000;

    PG_TRY();
    {
        while ((tuple = get_next_tuple()) != NULL) {
            MemoryContextSwitchTo(batch_ctx);

            // Process tuple (allocations go to batch_ctx)
            process_tuple(tuple);

            MemoryContextSwitchTo(old_ctx);

            // Reset periodically
            if (++batch_count >= RESET_INTERVAL) {
                MemoryContextReset(batch_ctx);
                batch_count = 0;
            }
        }
    }
    PG_FINALLY();
    {
        MemoryContextSwitchTo(old_ctx);
        MemoryContextDelete(batch_ctx);
    }
    PG_END_TRY();
}
```

### Macro for Consistency

Create a macro to enforce the pattern:

```c
#define FOREACH_TUPLE_WITH_RESET(tuple, scan, batch_size, body) \
    do { \
        MemoryContext _batch_ctx = AllocSetContextCreate( \
            CurrentMemoryContext, \
            "TupleProcessing", \
            ALLOCSET_DEFAULT_SIZES \
        ); \
        MemoryContext _old_ctx = CurrentMemoryContext; \
        int _count = 0; \
        HeapTuple tuple; \
        \
        while ((tuple = heap_getnext(scan, ForwardScanDirection)) != NULL) { \
            MemoryContextSwitchTo(_batch_ctx); \
            body \
            MemoryContextSwitchTo(_old_ctx); \
            if (++_count >= batch_size) { \
                MemoryContextReset(_batch_ctx); \
                _count = 0; \
            } \
        } \
        MemoryContextDelete(_batch_ctx); \
    } while (0)

// Usage:
FOREACH_TUPLE_WITH_RESET(tuple, scan, 1000, {
    process_tuple(tuple);
});
```

### Specific Fixes

#### 1. Compression Path

```c
// In tsl/src/compression/compression.c
static void
compress_chunk_impl(Oid chunk_relid, ...) {
    MemoryContext compress_ctx = AllocSetContextCreate(...);

    while (get_next_batch(&batch, BATCH_SIZE)) {
        MemoryContextSwitchTo(compress_ctx);

        // Compress batch
        compress_batch(&batch);

        MemoryContextSwitchTo(old_ctx);
        MemoryContextReset(compress_ctx);  // ADD THIS
    }
}
```

#### 2. Background Job Processing

```c
// In src/bgw/job.c
void
process_job_batch(BgwJob *job) {
    MemoryContext job_ctx = AllocSetContextCreate(...);

    while (has_more_work(job)) {
        MemoryContextSwitchTo(job_ctx);

        do_work_item(job);

        MemoryContextSwitchTo(old_ctx);
        MemoryContextReset(job_ctx);  // ADD THIS
    }
}
```

### Configuration

Add GUC for batch size tuning:

```c
DefineCustomIntVariable(
    "timescaledb.memory_reset_batch_size",
    "Number of items to process before memory context reset",
    NULL,
    &ts_guc_memory_reset_batch_size,
    1000,    // Default
    100,     // Min
    100000,  // Max
    PGC_USERSET,
    0, NULL, NULL, NULL
);
```

## Example Usage

### Before

```
-- Large COPY operation
COPY metrics FROM '/data/large_file.csv';

Memory usage over time:
Start:    100 MB
Middle:   2 GB
End:      4 GB (OOM risk!)
```

### After

```
-- Large COPY operation
COPY metrics FROM '/data/large_file.csv';

Memory usage over time:
Start:    100 MB
Middle:   150 MB
End:      150 MB (stable!)
```

## Implementation Plan

### Phase 1: Audit (1 day)
1. Identify all batch processing loops
2. Categorize by memory impact
3. Prioritize fixes

### Phase 2: Core Fixes (1-2 days)
1. Fix high-impact locations
2. Implement macro/helper
3. Add GUC parameter

### Phase 3: Testing (1 day)
1. Memory usage tests
2. Large data tests
3. Performance verification

**Total estimated effort: 2-3 days**

## Backwards Compatibility

**Fully backwards compatible:**
- No API changes
- No behavior changes
- Better resource usage only

## Alternatives Considered

### 1. Increase PostgreSQL work_mem

Let users configure more memory.

**Rejected because:**
- Doesn't bound usage
- Still OOM risk
- Not a real fix

### 2. Memory Pooling

Implement custom memory pool.

**Rejected because:**
- Complex
- PostgreSQL contexts work well
- Overkill for this problem

## Open Questions

1. **Batch size**: What's the optimal default? Tradeoff between reset overhead and memory usage.

2. **Monitoring**: Should we expose memory context statistics for debugging?

## Success Criteria

- [ ] Memory usage bounded during large operations
- [ ] No OOM errors for operations that previously failed
- [ ] <1% performance overhead from resets
- [ ] All existing tests pass

## Appendix: Memory Context Overhead

Context reset is cheap:
- Reset: ~10µs for 1MB context
- 1000 tuples: ~1ms processing
- Overhead: <1%
