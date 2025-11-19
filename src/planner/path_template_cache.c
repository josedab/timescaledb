/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */

/*
 * Path template cache implementation for incremental query planning.
 *
 * This cache stores path metadata for chunks, allowing subsequent queries
 * to reuse cost estimates and path parameters without regenerating them.
 */

#include <postgres.h>
#include <access/xact.h>
#include <optimizer/cost.h>
#include <optimizer/pathnode.h>
#include <utils/hsearch.h>
#include <utils/memutils.h>
#include <utils/timestamp.h>

#include "path_template_cache.h"
#include "guc.h"

/* Maximum number of cache entries */
#define PATH_TEMPLATE_CACHE_DEFAULT_SIZE 4096

/* Memory context for the path template cache */
static MemoryContext PathTemplateCacheContext = NULL;

/* Hash table for cache entries */
static HTAB *PathTemplateCacheHash = NULL;

/* Cache statistics */
static PathTemplateCacheStats CacheStats = { 0 };

/* Total memory used by cache entries */
static Size CacheMemoryUsed = 0;

/*
 * Hash function for PathTemplateCacheKey
 */
static uint32
path_template_cache_key_hash(const void *key, Size keysize)
{
	const PathTemplateCacheKey *k = (const PathTemplateCacheKey *) key;
	uint32 hash;

	hash = hash_uint32(k->chunk_relid);
	hash = hash_combine(hash, hash_uint32((uint32) k->relopt_kind));

	return hash;
}

/*
 * Comparison function for PathTemplateCacheKey
 */
static int
path_template_cache_key_compare(const void *key1, const void *key2, Size keysize)
{
	const PathTemplateCacheKey *k1 = (const PathTemplateCacheKey *) key1;
	const PathTemplateCacheKey *k2 = (const PathTemplateCacheKey *) key2;

	if (k1->chunk_relid != k2->chunk_relid)
		return (k1->chunk_relid < k2->chunk_relid) ? -1 : 1;

	if (k1->relopt_kind != k2->relopt_kind)
		return (k1->relopt_kind < k2->relopt_kind) ? -1 : 1;

	return 0;
}

/*
 * Initialize the path template cache subsystem
 */
void
ts_path_template_cache_init(void)
{
	HASHCTL hashctl;

	if (PathTemplateCacheContext != NULL)
		return; /* Already initialized */

	/* Create memory context for the cache */
	PathTemplateCacheContext = AllocSetContextCreate(TopMemoryContext,
													 "TimescaleDB Path Template Cache",
													 ALLOCSET_DEFAULT_SIZES);

	/* Create hash table */
	MemSet(&hashctl, 0, sizeof(hashctl));
	hashctl.keysize = sizeof(PathTemplateCacheKey);
	hashctl.entrysize = sizeof(PathTemplateCacheEntry);
	hashctl.hcxt = PathTemplateCacheContext;
	hashctl.hash = path_template_cache_key_hash;
	hashctl.match = path_template_cache_key_compare;

	PathTemplateCacheHash = hash_create("TimescaleDB Path Template Cache Hash",
										PATH_TEMPLATE_CACHE_DEFAULT_SIZE,
										&hashctl,
										HASH_ELEM | HASH_CONTEXT | HASH_FUNCTION | HASH_COMPARE);

	/* Reset statistics */
	MemSet(&CacheStats, 0, sizeof(CacheStats));
	CacheMemoryUsed = 0;
}

/*
 * Cleanup the path template cache subsystem
 */
void
ts_path_template_cache_fini(void)
{
	if (PathTemplateCacheContext != NULL)
	{
		MemoryContextDelete(PathTemplateCacheContext);
		PathTemplateCacheContext = NULL;
		PathTemplateCacheHash = NULL;
	}
}

/*
 * Check if incremental planning is enabled
 */
static bool
path_template_cache_is_enabled(void)
{
	extern bool ts_guc_enable_incremental_planning;
	return ts_guc_enable_incremental_planning;
}

/*
 * Lookup path template in cache
 */
PathTemplateCacheEntry *
ts_path_template_cache_lookup(Oid chunk_relid, RelOptKind relopt_kind)
{
	PathTemplateCacheKey key;
	PathTemplateCacheEntry *entry;
	bool found;

	if (PathTemplateCacheHash == NULL || !path_template_cache_is_enabled())
		return NULL;

	key.chunk_relid = chunk_relid;
	key.relopt_kind = relopt_kind;

	entry = hash_search(PathTemplateCacheHash, &key, HASH_FIND, &found);

	if (found)
	{
		CacheStats.hits++;
		return entry;
	}

	CacheStats.misses++;
	return NULL;
}

/*
 * Evict oldest entries if cache is too large
 */
static void
maybe_evict_path_entries(void)
{
	extern int ts_guc_planning_cache_size;
	/* Use half of the total cache size for path templates */
	Size max_memory = (Size) ts_guc_planning_cache_size * 1024 * 1024 / 2;
	HASH_SEQ_STATUS status;
	PathTemplateCacheEntry *entry;
	PathTemplateCacheEntry *oldest_entry = NULL;
	TimestampTz oldest_time = 0;

	if (CacheMemoryUsed <= max_memory)
		return;

	/* Find and remove oldest entries until we're under the limit */
	while (CacheMemoryUsed > max_memory)
	{
		oldest_entry = NULL;
		oldest_time = PG_INT64_MAX;

		hash_seq_init(&status, PathTemplateCacheHash);
		while ((entry = hash_seq_search(&status)) != NULL)
		{
			if (entry->cached_at < oldest_time)
			{
				oldest_time = entry->cached_at;
				oldest_entry = entry;
			}
		}

		if (oldest_entry != NULL)
		{
			CacheMemoryUsed -= sizeof(PathTemplateCacheEntry);
			CacheStats.entries--;

			hash_search(PathTemplateCacheHash, &oldest_entry->key, HASH_REMOVE, NULL);
		}
		else
		{
			break;
		}
	}
}

/*
 * Insert a new path template cache entry
 */
void
ts_path_template_cache_insert(Oid chunk_relid, RelOptKind relopt_kind, Path *path, RelOptInfo *rel)
{
	PathTemplateCacheKey key;
	PathTemplateCacheEntry *entry;
	bool found;

	if (PathTemplateCacheHash == NULL || !path_template_cache_is_enabled())
		return;

	if (path == NULL || rel == NULL)
		return;

	key.chunk_relid = chunk_relid;
	key.relopt_kind = relopt_kind;

	entry = hash_search(PathTemplateCacheHash, &key, HASH_ENTER, &found);

	if (!found)
	{
		CacheStats.entries++;
		CacheMemoryUsed += sizeof(PathTemplateCacheEntry);
	}

	/* Copy the key */
	memcpy(&entry->key, &key, sizeof(PathTemplateCacheKey));

	/* Store relation statistics */
	entry->rows = rel->rows;
	entry->width = rel->reltarget->width;
	entry->pages = rel->pages;
	entry->tuples = rel->tuples;

	/* Store path cost information */
	entry->startup_cost = path->startup_cost;
	entry->total_cost = path->total_cost;
	entry->path_rows = path->rows;
	entry->path_width = path->pathtarget->width;

	/* Store path type information */
	entry->pathtype = path->pathtype;
	entry->parallel_safe = path->parallel_safe;
	entry->parallel_aware = path->parallel_aware;
	entry->parallel_workers = path->parallel_workers;

	/* Timestamp for cache management */
	entry->cached_at = GetCurrentTimestamp();
	entry->valid_xid = GetCurrentTransactionIdIfAny();

	CacheStats.memory_bytes = CacheMemoryUsed;

	/* Evict old entries if needed */
	maybe_evict_path_entries();
}

/*
 * Invalidate cache entry for a chunk
 */
void
ts_path_template_cache_invalidate(Oid chunk_relid)
{
	PathTemplateCacheKey key;

	if (PathTemplateCacheHash == NULL)
		return;

	/* Invalidate entries for all relopt_kinds */
	for (int i = RELOPT_BASEREL; i <= RELOPT_OTHER_MEMBER_REL; i++)
	{
		key.chunk_relid = chunk_relid;
		key.relopt_kind = (RelOptKind) i;

		if (hash_search(PathTemplateCacheHash, &key, HASH_REMOVE, NULL))
		{
			CacheMemoryUsed -= sizeof(PathTemplateCacheEntry);
			CacheStats.entries--;
			CacheStats.invalidations++;
		}
	}
}

/*
 * Invalidate all path template cache entries
 */
void
ts_path_template_cache_invalidate_all(void)
{
	if (PathTemplateCacheHash == NULL)
		return;

	/* Reset the hash table */
	hash_destroy(PathTemplateCacheHash);

	/* Recreate it */
	HASHCTL hashctl;
	MemSet(&hashctl, 0, sizeof(hashctl));
	hashctl.keysize = sizeof(PathTemplateCacheKey);
	hashctl.entrysize = sizeof(PathTemplateCacheEntry);
	hashctl.hcxt = PathTemplateCacheContext;
	hashctl.hash = path_template_cache_key_hash;
	hashctl.match = path_template_cache_key_compare;

	PathTemplateCacheHash = hash_create("TimescaleDB Path Template Cache Hash",
										PATH_TEMPLATE_CACHE_DEFAULT_SIZE,
										&hashctl,
										HASH_ELEM | HASH_CONTEXT | HASH_FUNCTION | HASH_COMPARE);

	CacheStats.invalidations += CacheStats.entries;
	CacheStats.entries = 0;
	CacheMemoryUsed = 0;
}

/*
 * Get cache statistics
 */
PathTemplateCacheStats
ts_path_template_cache_get_stats(void)
{
	CacheStats.memory_bytes = CacheMemoryUsed;
	return CacheStats;
}

/*
 * Reset cache statistics
 */
void
ts_path_template_cache_reset_stats(void)
{
	CacheStats.hits = 0;
	CacheStats.misses = 0;
	CacheStats.invalidations = 0;
}

/*
 * Check if cached stats are still valid for the relation.
 *
 * Returns true if the relation statistics haven't changed significantly
 * since the path template was cached.
 */
bool
ts_path_template_stats_valid(const PathTemplateCacheEntry *entry, RelOptInfo *rel)
{
	double row_ratio;
	double tuple_ratio;

	if (entry == NULL || rel == NULL)
		return false;

	/* Check if statistics have changed significantly */
	if (rel->rows > 0 && entry->rows > 0)
	{
		row_ratio = rel->rows / entry->rows;
		if (row_ratio < 0.5 || row_ratio > 2.0)
			return false;
	}

	if (rel->tuples > 0 && entry->tuples > 0)
	{
		tuple_ratio = rel->tuples / entry->tuples;
		if (tuple_ratio < 0.5 || tuple_ratio > 2.0)
			return false;
	}

	/* Check if width has changed significantly */
	if (entry->width > 0 && rel->reltarget->width > 0)
	{
		if (abs(rel->reltarget->width - entry->width) > entry->width / 2)
			return false;
	}

	/* Check if pages changed significantly */
	if (entry->pages > 0 && rel->pages != entry->pages)
	{
		double page_ratio = (double) rel->pages / (double) entry->pages;
		if (page_ratio < 0.5 || page_ratio > 2.0)
			return false;
	}

	return true;
}

/*
 * Apply cached path template to create a new path.
 *
 * This creates a new path using the cached cost estimates,
 * which is much faster than regenerating the path from scratch.
 */
Path *
ts_path_template_apply(const PathTemplateCacheEntry *entry, PlannerInfo *root, RelOptInfo *rel)
{
	Path *path;

	if (entry == NULL || root == NULL || rel == NULL)
		return NULL;

	/* Create a basic sequential scan path with cached costs */
	path = (Path *) create_seqscan_path(root, rel, NULL, 0);

	/* Override with cached values */
	path->startup_cost = entry->startup_cost;
	path->total_cost = entry->total_cost;
	path->rows = entry->path_rows;
	path->parallel_safe = entry->parallel_safe;
	path->parallel_aware = entry->parallel_aware;
	path->parallel_workers = entry->parallel_workers;

	return path;
}
