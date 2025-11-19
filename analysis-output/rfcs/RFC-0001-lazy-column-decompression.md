# RFC-0001: Lazy Column Decompression

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Implement lazy (on-demand) column decompression in the DecompressChunk executor node, decompressing only the columns actually needed by the query instead of all columns in the segment.

## Motivation

Currently, when querying compressed data, TimescaleDB decompresses all columns in a segment even if the query only needs a subset:

```sql
-- Only needs 2 columns
SELECT time, temperature FROM metrics WHERE time > now() - interval '1 hour';
-- Current behavior: decompresses ALL columns (time, temperature, humidity, pressure, device_id, ...)
```

For wide tables (10+ columns), this wastes significant CPU time decompressing unused columns.

### Problems Solved

1. **CPU overhead**: Decompressing unused columns wastes cycles
2. **Memory usage**: Decompressed columns consume memory unnecessarily
3. **Query latency**: Unnecessary work increases latency

### Expected Benefits

- 30-50% reduction in decompression time for selective queries
- Proportional memory savings
- Better cache utilization

## Detailed Design

### Architecture Changes

The DecompressChunk node needs to track which columns are actually required:

```c
// Modified DecompressChunkState
typedef struct DecompressChunkState {
    CustomScanState css;

    // NEW: Bitmask of required columns
    Bitmapset *required_columns;

    // NEW: Lazily populated column data
    Datum *column_values;      // Array of column values (NULL if not loaded)
    bool *column_loaded;       // Track which columns are loaded

    // Existing fields...
} DecompressChunkState;
```

### Determining Required Columns

During planning, analyze the query to determine which columns are needed:

```c
// In create_decompress_chunk_path or similar
static Bitmapset *
get_required_columns(PlannerInfo *root, RelOptInfo *rel, Index relid) {
    Bitmapset *required = NULL;

    // Columns in target list
    pull_varattnos((Node *) rel->reltarget->exprs, relid, &required);

    // Columns in WHERE clause
    pull_varattnos((Node *) rel->baserestrictinfo, relid, &required);

    // Columns in ORDER BY
    // ... etc

    return required;
}
```

### Lazy Decompression Logic

Modify the tuple construction to decompress lazily:

```c
// Modified tuple fetch
static TupleTableSlot *
decompress_chunk_exec(CustomScanState *node) {
    DecompressChunkState *state = (DecompressChunkState *) node;

    // Get next compressed segment
    if (!get_next_segment(state))
        return NULL;

    // Only decompress required columns
    for (int i = 0; i < state->num_columns; i++) {
        if (bms_is_member(i, state->required_columns)) {
            if (!state->column_loaded[i]) {
                state->column_values[i] = decompress_column(
                    state->compressed_data,
                    i
                );
                state->column_loaded[i] = true;
            }
        }
    }

    // Build tuple from decompressed columns
    return build_tuple(state);
}
```

### Handling Column Dependencies

Some columns may be implicitly required:
- Segment-by columns (always needed for filtering)
- Order-by columns (needed for ordering)
- Columns referenced in expressions

```c
static Bitmapset *
add_implicit_columns(Bitmapset *required, CompressionSettings *settings) {
    // Always need segment-by columns for filtering
    for (int i = 0; i < settings->num_segmentby; i++) {
        required = bms_add_member(required, settings->segmentby_cols[i]);
    }

    return required;
}
```

### Integration Points

Files to modify:
- `tsl/src/nodes/decompress_chunk/decompress_chunk.c` - Main decompression logic
- `tsl/src/nodes/decompress_chunk/planner.c` - Planning logic
- `tsl/src/compression/compression.c` - Per-column decompression API

## Example Usage

### Before

```sql
EXPLAIN (ANALYZE, BUFFERS)
SELECT time, temperature FROM metrics WHERE time > now() - interval '1 hour';

->  Custom Scan (DecompressChunk)
      Decompressed columns: 8  -- ALL columns
      Batches decompressed: 100
      Execution time: 150ms
```

### After

```sql
EXPLAIN (ANALYZE, BUFFERS)
SELECT time, temperature FROM metrics WHERE time > now() - interval '1 hour';

->  Custom Scan (DecompressChunk)
      Decompressed columns: 2  -- Only required columns
      Batches decompressed: 100
      Execution time: 75ms
```

## Implementation Plan

### Phase 1: Infrastructure (3 days)
1. Add `required_columns` field to DecompressChunkState
2. Implement `get_required_columns()` analysis
3. Add per-column decompression API

### Phase 2: Executor Changes (5 days)
1. Modify DecompressChunk to use lazy decompression
2. Handle implicit column dependencies
3. Update tuple construction

### Phase 3: Testing (4 days)
1. Unit tests for column requirement analysis
2. Regression tests for correctness
3. Performance benchmarks

### Phase 4: Documentation and Cleanup (2 days)
1. Update EXPLAIN output
2. Document behavior
3. Code review and cleanup

**Total estimated effort: 2-3 weeks**

## Backwards Compatibility

This change is **fully backwards compatible**:
- No API changes
- No configuration changes
- Query results unchanged
- Performance improvement only

The only visible change is in EXPLAIN output showing which columns were decompressed.

## Alternatives Considered

### 1. Columnar Storage Format Change

Change the on-disk format to store columns separately for independent access.

**Rejected because:**
- Breaking change to storage format
- Requires migration
- More complex implementation

### 2. Decompression Caching

Cache decompressed columns across queries.

**Rejected because:**
- Memory pressure concerns
- Invalidation complexity
- Lazy decompression achieves most benefit

### 3. Query Rewriting

Rewrite queries to only select needed columns from compressed table.

**Rejected because:**
- Doesn't help with wide SELECTs
- Complex to maintain

## Open Questions

1. **Column statistics**: Should we track decompression time per column for monitoring?

2. **Projection pushdown**: Can we push column selection into the compressed segment scan?

3. **TOAST interaction**: How does this interact with TOASTed compressed data?

## Success Criteria

- [ ] 30-50% decompression time reduction for queries selecting <50% of columns
- [ ] Memory usage reduced proportionally
- [ ] No regression for queries selecting all columns
- [ ] All existing tests pass
- [ ] EXPLAIN output shows decompressed column count

## Appendix: Affected Code Paths

```
Query
  └── Planner
        └── create_decompress_chunk_path()  [MODIFY]
              └── determine required columns
  └── Executor
        └── decompress_chunk_exec()  [MODIFY]
              └── for each required column:
                    └── decompress_column()  [NEW API]
              └── build_tuple()  [MODIFY]
```
