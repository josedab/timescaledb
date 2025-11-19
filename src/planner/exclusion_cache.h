/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <nodes/pg_list.h>

#include "export.h"
#include "hypertable.h"

/*
 * Exclusion cache for incremental query planning.
 *
 * This cache stores chunk exclusion decisions for common predicates,
 * allowing subsequent queries with similar time ranges to reuse
 * previously computed chunk lists without re-scanning all chunks.
 */

/* Cache key for exclusion lookups - normalized to chunk boundaries */
typedef struct ExclusionCacheKey
{
	Oid hypertable_relid;
	int64 range_start;        /* Normalized to chunk boundaries */
	int64 range_end;          /* Normalized to chunk boundaries */
	int32 space_partition;    /* -1 for all space partitions */
} ExclusionCacheKey;

/* Cache entry storing the exclusion results */
typedef struct ExclusionCacheEntry
{
	ExclusionCacheKey key;
	List *chunk_oids;         /* List of matching chunk OIDs */
	int num_chunks;           /* Number of chunks in the list */
	TransactionId valid_xid;  /* Transaction ID for invalidation */
	TimestampTz cached_at;    /* When this entry was cached */
} ExclusionCacheEntry;

/* Cache statistics */
typedef struct ExclusionCacheStats
{
	int64 entries;
	int64 hits;
	int64 misses;
	int64 invalidations;
	int64 memory_bytes;
} ExclusionCacheStats;

/* Initialize the exclusion cache subsystem */
extern void ts_exclusion_cache_init(void);

/* Cleanup the exclusion cache subsystem */
extern void ts_exclusion_cache_fini(void);

/* Lookup chunks in the exclusion cache */
extern ExclusionCacheEntry *ts_exclusion_cache_lookup(const ExclusionCacheKey *key);

/* Insert a new exclusion cache entry */
extern void ts_exclusion_cache_insert(const ExclusionCacheKey *key, List *chunk_oids);

/* Invalidate exclusion cache entries for a hypertable */
extern void ts_exclusion_cache_invalidate_hypertable(Oid hypertable_relid);

/* Invalidate all exclusion cache entries */
extern void ts_exclusion_cache_invalidate_all(void);

/* Get cache statistics */
extern ExclusionCacheStats ts_exclusion_cache_get_stats(void);

/* Normalize a timestamp value to chunk boundaries */
extern int64 ts_normalize_to_chunk_boundary(Hypertable *ht, int64 value, bool round_up);

/* Check if cache entry is still valid */
extern bool ts_exclusion_cache_entry_is_valid(const ExclusionCacheEntry *entry);

/* Reset cache statistics */
extern void ts_exclusion_cache_reset_stats(void);
