# RFC-0007: Incremental Query Planning

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Implement incremental query planning for hypertables that caches and reuses planning work across queries, dramatically reducing planning time for hypertables with many chunks.

## Motivation

Query planning time for hypertables grows linearly with chunk count:

```
Chunks   Planning Time
100      10ms
1,000    100ms
10,000   1,000ms
100,000  10,000ms
```

For OLTP workloads with frequent short queries, planning can dominate execution time.

### Problems Solved

1. **Planning overhead**: O(n) planning with chunk count
2. **Scalability**: Large hypertables become impractical
3. **Resource waste**: Repeated planning work for similar queries

### Expected Benefits

- 10× reduction in planning time for large hypertables
- Better scalability to millions of chunks
- Faster query response times

## Detailed Design

### Approach: Cached Plan Components

Instead of full query plan caching (which has invalidation issues), cache the intermediate planning components:

1. **Chunk statistics cache** (RFC-0003)
2. **Chunk exclusion results** (new)
3. **Path generation templates** (new)

### Chunk Exclusion Cache

Cache exclusion decisions for common predicates:

```c
typedef struct ExclusionCacheKey {
    Oid hypertable_relid;
    int64 range_start;        // Normalized to bucket boundaries
    int64 range_end;
    int32 space_partition;    // -1 for all
} ExclusionCacheKey;

typedef struct ExclusionCacheEntry {
    ExclusionCacheKey key;
    List *chunk_ids;          // List of matching chunk IDs
    TransactionId valid_xid;  // For invalidation
} ExclusionCacheEntry;
```

### Predicate Normalization

Normalize predicates to increase cache hits:

```c
// Original predicate
WHERE time > '2024-01-15 10:23:45'

// Normalized to chunk boundaries
WHERE time > '2024-01-15 00:00:00'  // Start of chunk

// This allows cache sharing across queries in same chunk
```

### Incremental Expansion

For repeated similar queries, incrementally update the chunk list:

```c
List *
ts_plan_expand_hypertable_incremental(Hypertable *ht,
                                       int64 range_start,
                                       int64 range_end) {
    // Check exclusion cache
    ExclusionCacheKey key = {
        .hypertable_relid = ht->main_table_relid,
        .range_start = normalize_to_chunk(range_start),
        .range_end = normalize_to_chunk(range_end)
    };

    ExclusionCacheEntry *cached = exclusion_cache_lookup(&key);

    if (cached && is_valid(cached)) {
        // Cache hit! Return cached chunk list
        return list_copy(cached->chunk_ids);
    }

    // Cache miss: compute chunk list
    List *chunks = compute_chunk_exclusion(ht, range_start, range_end);

    // Store in cache for next time
    exclusion_cache_insert(&key, chunks);

    return chunks;
}
```

### Path Template Caching

Cache the generated paths for chunks:

```c
typedef struct PathTemplateCacheEntry {
    Oid chunk_relid;
    RelOptKind relopt_kind;

    // Cached path template
    Path *template_path;

    // Statistics used to generate it
    double rows;
    int width;
} PathTemplateCacheEntry;

// Clone cached path instead of regenerating
static Path *
get_or_create_chunk_path(PlannerInfo *root, Oid chunk_relid) {
    PathTemplateCacheEntry *cached = path_template_cache_lookup(chunk_relid);

    if (cached && stats_still_valid(cached)) {
        // Clone the template
        return copy_path(cached->template_path);
    }

    // Generate new path
    Path *path = create_chunk_path(root, chunk_relid);

    // Cache it
    path_template_cache_insert(chunk_relid, path);

    return path;
}
```

### Invalidation Strategy

Multiple invalidation triggers:

```c
// Invalidate on:
// 1. New chunk creation
// 2. Chunk deletion
// 3. Chunk modification (compression status)
// 4. Statistics update (ANALYZE)

static void
planning_cache_invalidate_callback(Datum arg, Oid relid) {
    if (is_chunk_table(relid)) {
        // Invalidate path template
        path_template_cache_invalidate(relid);

        // Invalidate affected exclusion entries
        Oid ht_relid = get_hypertable_for_chunk(relid);
        exclusion_cache_invalidate_hypertable(ht_relid);
    }
}
```

### Integration with Planner Hook

```c
static PlannedStmt *
ts_planner_main(Query *parse, ...) {
    // Enable incremental planning for this query
    IncrementalPlanningContext ctx = {
        .enabled = true,
        .exclusion_cache = get_exclusion_cache(),
        .path_cache = get_path_template_cache()
    };

    // Modified planning with caching
    return plan_with_cache(&ctx, parse, ...);
}
```

### Configuration

```c
DefineCustomBoolVariable(
    "timescaledb.enable_incremental_planning",
    "Enable incremental query planning cache",
    NULL,
    &ts_guc_incremental_planning,
    true,        // Default enabled
    PGC_USERSET,
    0, NULL, NULL, NULL
);

DefineCustomIntVariable(
    "timescaledb.planning_cache_size",
    "Size of planning cache in MB",
    NULL,
    &ts_guc_planning_cache_size,
    64,          // 64 MB default
    1,           // Min
    1024,        // Max
    PGC_USERSET,
    0, NULL, NULL, NULL
);
```

## Example Usage

### Before

```sql
-- Large hypertable: 10,000 chunks
EXPLAIN ANALYZE
SELECT * FROM metrics WHERE time > now() - interval '1 hour';

Planning Time: 1200.567 ms  -- Dominates!
Execution Time: 5.234 ms
```

### After

```sql
-- First query: populates cache
EXPLAIN ANALYZE
SELECT * FROM metrics WHERE time > now() - interval '1 hour';

Planning Time: 150.234 ms   -- Initial planning
Execution Time: 5.234 ms

-- Subsequent queries: cache hit
EXPLAIN ANALYZE
SELECT * FROM metrics WHERE time > now() - interval '1 hour';

Planning Time: 12.345 ms    -- 10× faster!
Execution Time: 5.234 ms
```

### Monitoring

```sql
-- View planning cache statistics
SELECT * FROM timescaledb_information.planning_cache_stats;

cache_type        | entries | hits  | misses | hit_rate | memory_mb
------------------|---------|-------|--------|----------|----------
exclusion_cache   | 1000    | 45000 | 5000   | 90%      | 12
path_template     | 5000    | 30000 | 10000  | 75%      | 48
```

## Implementation Plan

### Phase 1: Exclusion Cache (3 weeks)
1. Design cache data structures
2. Implement predicate normalization
3. Build cache lookup/insert logic
4. Add invalidation handlers

### Phase 2: Path Template Cache (3 weeks)
1. Design path template storage
2. Implement path cloning
3. Handle statistics invalidation
4. Integrate with planner

### Phase 3: Integration (2 weeks)
1. Integrate with planner hook
2. Add configuration parameters
3. Implement monitoring views

### Phase 4: Testing and Tuning (2-4 weeks)
1. Correctness testing
2. Performance benchmarking
3. Cache tuning
4. Edge case handling

**Total estimated effort: 8-12 weeks**

## Backwards Compatibility

**Backwards compatible with new default:**
- Incremental planning enabled by default
- Can be disabled via GUC
- No behavior changes (same query results)

## Alternatives Considered

### 1. Full Query Plan Caching

Cache entire query plans.

**Rejected because:**
- Complex invalidation requirements
- Different parameter values need different plans
- PostgreSQL's own plan cache exists

### 2. Prepared Statement Optimization

Improve prepared statement handling.

**Complementary but:**
- Doesn't help ad-hoc queries
- Already somewhat optimized

### 3. Reduce Chunk Count

Use larger chunks to reduce planning.

**User-controllable but:**
- Reduces exclusion effectiveness
- Doesn't solve fundamental scaling issue

## Open Questions

1. **Shared memory**: Should caches be in shared memory for multi-process benefit?

2. **Cache eviction**: LRU or other eviction policy?

3. **Parameter handling**: How to handle parameterized queries optimally?

4. **PREPARE interaction**: How does this interact with PostgreSQL's prepared statement cache?

## Success Criteria

- [ ] 10× planning time reduction for 10K+ chunk hypertables
- [ ] Cache hit rate >80% for typical workloads
- [ ] Correct invalidation on schema changes
- [ ] Memory usage bounded by configuration
- [ ] All existing tests pass
- [ ] No regression for small hypertables

## Appendix: Complexity Analysis

### Current Planning

```
For query Q with N chunks:
- Fetch N chunk statistics: O(N)
- Exclusion check: O(N)
- Path generation: O(N)
- Join enumeration: O(N²) in worst case
Total: O(N²)
```

### With Incremental Planning

```
First query:
- Same as current: O(N²)

Subsequent similar queries:
- Cache lookup: O(1)
- Exclusion lookup: O(1)
- Path cloning: O(M) where M = matched chunks
Total: O(M) where M << N
```

### Memory Usage

```
Exclusion cache entry: ~100 bytes
Path template entry: ~1-5 KB

For 10K chunks, 1K exclusion patterns:
Exclusion: 100KB
Paths: 50MB
Total: ~50MB (configurable)
```

## Risk Assessment

| Risk | Likelihood | Impact | Mitigation |
|------|------------|--------|------------|
| Cache invalidation bugs | Medium | High | Comprehensive testing |
| Memory pressure | Low | Medium | Configurable limits |
| Performance regression | Low | Medium | Disable flag |
| Correctness issues | Medium | High | Extensive validation |

**Overall risk: High** (due to planner complexity)

This RFC requires careful implementation and extensive testing due to the complexity of PostgreSQL's planner integration.
