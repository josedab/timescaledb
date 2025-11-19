# RFC-0003: Chunk Statistics Caching

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Cache chunk dimension statistics (min/max time, row counts) in memory to avoid repeated catalog lookups during query planning.

## Motivation

Query planning for hypertables with many chunks is slow because each chunk's statistics must be fetched from catalog tables:

```
Planning time vs chunk count:
100 chunks:   ~10ms
1000 chunks:  ~100ms
10000 chunks: ~1s
```

Most of this time is spent in catalog scans for chunk dimension slices.

### Problems Solved

1. **Planning latency**: Catalog scans for each chunk
2. **Repeated work**: Same statistics fetched multiple times
3. **Scalability**: Planning time grows linearly with chunks

### Expected Benefits

- 50-80% reduction in planning time
- O(1) statistics lookup instead of O(n) catalog scans
- Better scaling for large hypertables

## Detailed Design

### Statistics Cache Structure

```c
typedef struct ChunkStatsCacheEntry {
    int32 chunk_id;
    int32 hypertable_id;

    // Dimension statistics (up to 2 dimensions)
    struct {
        int16 dimension_id;
        int64 min_value;
        int64 max_value;
    } dimensions[2];

    // Row count (if available)
    int64 row_count;

    // Compression status
    bool is_compressed;

    // Cache metadata
    TransactionId valid_xid;    // Valid as of this XID
    TimestampTz last_access;
} ChunkStatsCacheEntry;

typedef struct ChunkStatsCache {
    HTAB *htab;                 // Hash table: chunk_id -> entry
    int32 hypertable_id;        // Which hypertable
    int max_entries;            // Cache size limit
} ChunkStatsCache;
```

### Cache Population

Populate cache on first access to hypertable:

```c
static void
populate_chunk_stats_cache(ChunkStatsCache *cache, Hypertable *ht) {
    // Single catalog scan to get all chunks
    ScanIterator iter = ts_chunk_scan_iterator_create(ht->fd.id);

    while (ts_scan_iterator_next(&iter)) {
        Chunk *chunk = ts_chunk_from_tuple(&iter);

        // Get dimension slices
        List *slices = ts_dimension_slice_scan_by_chunk_id(chunk->fd.id);

        // Create cache entry
        ChunkStatsCacheEntry *entry = create_entry(
            chunk->fd.id,
            slices,
            chunk->row_count,
            chunk->is_compressed
        );

        // Insert into cache
        hash_insert(cache->htab, entry);
    }
}
```

### Cache Lookup

Replace catalog scans with cache lookups:

```c
// In expand_hypertable.c
static List *
get_chunks_in_range(Hypertable *ht, int64 min_time, int64 max_time) {
    List *result = NIL;
    ChunkStatsCache *cache = get_or_create_stats_cache(ht);

    // Iterate cache instead of catalog
    HASH_SEQ_STATUS status;
    hash_seq_init(&status, cache->htab);

    ChunkStatsCacheEntry *entry;
    while ((entry = hash_seq_search(&status)) != NULL) {
        // Check if chunk overlaps range
        if (entry->dimensions[0].max_value >= min_time &&
            entry->dimensions[0].min_value <= max_time) {
            result = lappend_int(result, entry->chunk_id);
        }
    }

    return result;
}
```

### Cache Invalidation

Invalidate on relevant catalog changes:

```c
// Register for catalog invalidation
void
_chunk_stats_cache_init(void) {
    CacheRegisterRelcacheCallback(
        chunk_stats_invalidate_callback,
        PointerGetDatum(NULL)
    );
}

static void
chunk_stats_invalidate_callback(Datum arg, Oid relid) {
    // Check if relid is a chunk or catalog table
    if (is_chunk_table(relid) || is_catalog_table(relid)) {
        // Invalidate affected hypertable's cache
        invalidate_stats_cache(get_hypertable_id(relid));
    }
}
```

### Integration with Existing Cache

Integrate with existing hypertable cache:

```c
typedef struct Hypertable {
    // Existing fields...

    // NEW: Pointer to stats cache
    ChunkStatsCache *stats_cache;
} Hypertable;
```

## Example Usage

### Before

```sql
EXPLAIN (ANALYZE) SELECT * FROM metrics WHERE time > now() - interval '1 hour';

Planning Time: 150.234 ms  -- Slow!
Execution Time: 5.678 ms
```

### After

```sql
EXPLAIN (ANALYZE) SELECT * FROM metrics WHERE time > now() - interval '1 hour';

Planning Time: 12.345 ms  -- 10x faster!
Execution Time: 5.678 ms
```

### Monitoring

```sql
-- View cache statistics
SELECT * FROM timescaledb_information.chunk_stats_cache;

hypertable | entries | hits | misses | hit_rate
-----------|---------|------|--------|----------
metrics    | 1000    | 9500 | 500    | 95%
```

## Implementation Plan

### Phase 1: Cache Infrastructure (2 days)
1. Define ChunkStatsCacheEntry structure
2. Create cache hash table management
3. Add to Hypertable structure

### Phase 2: Population and Lookup (2 days)
1. Implement populate_chunk_stats_cache()
2. Replace catalog scans with cache lookups
3. Handle cache misses (fallback to catalog)

### Phase 3: Invalidation (1 day)
1. Register invalidation callbacks
2. Implement selective invalidation
3. Handle transaction boundaries

### Phase 4: Testing (1-2 days)
1. Correctness tests
2. Invalidation tests
3. Performance benchmarks

**Total estimated effort: 3-5 days**

## Backwards Compatibility

**Fully backwards compatible:**
- No API changes
- No configuration changes
- No behavior changes (same query results)
- Pure performance optimization

## Alternatives Considered

### 1. Catalog Index Optimization

Add better indexes to catalog tables.

**Rejected because:**
- PostgreSQL catalog access overhead remains
- Index maintenance cost
- Less effective than caching

### 2. Materialized Statistics Table

Create a separate table with pre-computed statistics.

**Rejected because:**
- Synchronization complexity
- Storage overhead
- Cache is simpler and sufficient

### 3. Statistics in Hypertable Metadata

Store all chunk statistics in hypertable row.

**Rejected because:**
- Row size limits
- Update overhead on every chunk change
- Doesn't scale

## Open Questions

1. **Cache size limits**: How to handle hypertables with millions of chunks?

2. **Shared memory**: Should the cache be in shared memory for multi-process benefit?

3. **Partial invalidation**: Can we invalidate only changed entries instead of entire cache?

## Success Criteria

- [ ] 50-80% reduction in planning time for 1000+ chunk hypertables
- [ ] Cache hit rate >95% in steady state
- [ ] Correct invalidation on chunk create/drop/modify
- [ ] Memory usage bounded (<1MB per 1000 chunks)
- [ ] All existing tests pass

## Appendix: Memory Estimation

Each cache entry: ~100 bytes
1000 chunks: ~100KB
10000 chunks: ~1MB

Acceptable memory overhead for the performance benefit.
