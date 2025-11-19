/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <nodes/pathnodes.h>

#include "export.h"

/*
 * Path template cache for incremental query planning.
 *
 * This cache stores generated path templates for chunks, allowing
 * subsequent queries to clone cached paths instead of regenerating
 * them from scratch.
 */

/* Cache key for path template lookups */
typedef struct PathTemplateCacheKey
{
	Oid chunk_relid;
	RelOptKind relopt_kind;
} PathTemplateCacheKey;

/* Cache entry storing the path template */
typedef struct PathTemplateCacheEntry
{
	PathTemplateCacheKey key;

	/* Statistics used when generating this path */
	double rows;
	int width;
	BlockNumber pages;
	double tuples;

	/* Cached path information (not the actual path, but metadata) */
	Cost startup_cost;
	Cost total_cost;
	double path_rows;
	int path_width;

	/* Path type information */
	NodeTag pathtype;
	bool parallel_safe;
	bool parallel_aware;
	int parallel_workers;

	/* Timestamp for cache management */
	TimestampTz cached_at;
	TransactionId valid_xid;
} PathTemplateCacheEntry;

/* Cache statistics */
typedef struct PathTemplateCacheStats
{
	int64 entries;
	int64 hits;
	int64 misses;
	int64 invalidations;
	int64 memory_bytes;
} PathTemplateCacheStats;

/* Initialize the path template cache subsystem */
extern void ts_path_template_cache_init(void);

/* Cleanup the path template cache subsystem */
extern void ts_path_template_cache_fini(void);

/* Lookup path template in cache */
extern PathTemplateCacheEntry *ts_path_template_cache_lookup(Oid chunk_relid,
															 RelOptKind relopt_kind);

/* Insert a new path template cache entry */
extern void ts_path_template_cache_insert(Oid chunk_relid, RelOptKind relopt_kind, Path *path,
										  RelOptInfo *rel);

/* Invalidate cache entry for a chunk */
extern void ts_path_template_cache_invalidate(Oid chunk_relid);

/* Invalidate all path template cache entries */
extern void ts_path_template_cache_invalidate_all(void);

/* Get cache statistics */
extern PathTemplateCacheStats ts_path_template_cache_get_stats(void);

/* Check if cached stats are still valid for the relation */
extern bool ts_path_template_stats_valid(const PathTemplateCacheEntry *entry, RelOptInfo *rel);

/* Apply cached path template to create a new path */
extern Path *ts_path_template_apply(const PathTemplateCacheEntry *entry, PlannerInfo *root,
									RelOptInfo *rel);

/* Reset cache statistics */
extern void ts_path_template_cache_reset_stats(void);
