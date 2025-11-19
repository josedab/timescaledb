/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <utils/hsearch.h>
#include <utils/timestamp.h>

#include "export.h"

/*
 * Maximum number of dimensions to track statistics for.
 * Most hypertables have 1 or 2 dimensions.
 */
#define CHUNK_STATS_MAX_DIMENSIONS 2

/*
 * Cache entry for a single chunk's statistics.
 * This caches dimension min/max values to avoid catalog lookups during planning.
 */
typedef struct ChunkStatsCacheEntry
{
	int32 chunk_id;			/* Primary key - must be first for hash table */
	int32 hypertable_id;	/* Parent hypertable */

	/* Dimension statistics (up to CHUNK_STATS_MAX_DIMENSIONS dimensions) */
	int num_dimensions;
	struct
	{
		int16 dimension_id;
		int64 min_value;	/* range_start */
		int64 max_value;	/* range_end */
	} dimensions[CHUNK_STATS_MAX_DIMENSIONS];

	/* Chunk metadata */
	bool is_dropped;
	bool is_compressed;

	/* Cache metadata */
	TimestampTz last_access;	/* When this entry was last accessed */
} ChunkStatsCacheEntry;

/*
 * Per-hypertable chunk statistics cache.
 * Caches all chunk statistics for a single hypertable.
 */
typedef struct ChunkStatsCache
{
	HTAB *htab;				/* Hash table: chunk_id -> ChunkStatsCacheEntry */
	int32 hypertable_id;	/* Which hypertable this cache is for */
	int max_entries;		/* Maximum cache size (0 = unlimited) */
	int num_entries;		/* Current number of entries */

	/* Statistics */
	uint64 hits;
	uint64 misses;
	uint64 invalidations;

	/* Memory context for this cache */
	MemoryContext mcxt;

	/* Whether the cache is populated */
	bool is_populated;
} ChunkStatsCache;

/*
 * Query structure for looking up chunks by dimension range.
 */
typedef struct ChunkStatsQuery
{
	int32 hypertable_id;
	int16 dimension_id;
	int64 min_value;
	int64 max_value;
} ChunkStatsQuery;

/* Cache initialization and cleanup */
extern TSDLLEXPORT ChunkStatsCache *ts_chunk_stats_cache_create(int32 hypertable_id,
															   MemoryContext parent_mcxt);
extern TSDLLEXPORT void ts_chunk_stats_cache_destroy(ChunkStatsCache *cache);

/* Cache population */
extern TSDLLEXPORT void ts_chunk_stats_cache_populate(ChunkStatsCache *cache);

/* Cache lookup */
extern TSDLLEXPORT ChunkStatsCacheEntry *ts_chunk_stats_cache_get_entry(ChunkStatsCache *cache,
																	   int32 chunk_id);

/* Get chunks matching a dimension range (returns list of chunk_ids) */
extern TSDLLEXPORT List *ts_chunk_stats_cache_get_chunks_in_range(ChunkStatsCache *cache,
																 int16 dimension_id,
																 int64 min_value,
																 int64 max_value);

/* Get all chunk IDs from cache */
extern TSDLLEXPORT List *ts_chunk_stats_cache_get_all_chunk_ids(ChunkStatsCache *cache);

/* Cache invalidation */
extern TSDLLEXPORT void ts_chunk_stats_cache_invalidate(ChunkStatsCache *cache);
extern TSDLLEXPORT void ts_chunk_stats_cache_invalidate_chunk(ChunkStatsCache *cache, int32 chunk_id);

/* Get or create cache for a hypertable */
extern TSDLLEXPORT ChunkStatsCache *ts_chunk_stats_cache_get_for_hypertable(int32 hypertable_id);

/* Cache statistics for monitoring */
typedef struct ChunkStatsCacheStats
{
	int32 hypertable_id;
	int num_entries;
	uint64 hits;
	uint64 misses;
	double hit_rate;
} ChunkStatsCacheStats;

extern TSDLLEXPORT ChunkStatsCacheStats ts_chunk_stats_cache_get_stats(ChunkStatsCache *cache);

/* Module initialization and cleanup */
extern void _chunk_stats_cache_init(void);
extern void _chunk_stats_cache_fini(void);
