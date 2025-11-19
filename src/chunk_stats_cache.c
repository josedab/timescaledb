/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */
#include <postgres.h>
#include <access/xact.h>
#include <utils/builtins.h>
#include <utils/catcache.h>
#include <utils/inval.h>
#include <utils/memutils.h>
#include <utils/timestamp.h>

#include "chunk.h"
#include "chunk_constraint.h"
#include "chunk_stats_cache.h"
#include "dimension_slice.h"
#include "hypertable.h"
#include "scan_iterator.h"
#include "ts_catalog/catalog.h"

/*
 * Global hash table mapping hypertable_id -> ChunkStatsCache
 * This allows us to maintain one stats cache per hypertable.
 */
static HTAB *chunk_stats_cache_htab = NULL;
static MemoryContext chunk_stats_cache_mcxt = NULL;

/*
 * Entry in the global hypertable -> cache mapping
 */
typedef struct ChunkStatsCacheMapEntry
{
	int32 hypertable_id;		/* Key - must be first */
	ChunkStatsCache *cache;
} ChunkStatsCacheMapEntry;

/*
 * Create a new chunk statistics cache for a hypertable.
 */
ChunkStatsCache *
ts_chunk_stats_cache_create(int32 hypertable_id, MemoryContext parent_mcxt)
{
	MemoryContext cache_mcxt;
	ChunkStatsCache *cache;
	HASHCTL hctl;

	/* Create a memory context for this cache */
	cache_mcxt = AllocSetContextCreate(parent_mcxt,
									   "ChunkStatsCache",
									   ALLOCSET_DEFAULT_SIZES);

	/* Allocate the cache structure */
	cache = (ChunkStatsCache *) MemoryContextAllocZero(cache_mcxt, sizeof(ChunkStatsCache));
	cache->hypertable_id = hypertable_id;
	cache->mcxt = cache_mcxt;
	cache->max_entries = 0; /* Unlimited by default */
	cache->num_entries = 0;
	cache->hits = 0;
	cache->misses = 0;
	cache->invalidations = 0;
	cache->is_populated = false;

	/* Initialize the hash table for chunk entries */
	MemSet(&hctl, 0, sizeof(hctl));
	hctl.keysize = sizeof(int32);
	hctl.entrysize = sizeof(ChunkStatsCacheEntry);
	hctl.hcxt = cache_mcxt;

	cache->htab = hash_create("ChunkStatsCache entries",
							  256, /* Initial size */
							  &hctl,
							  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	return cache;
}

/*
 * Destroy a chunk statistics cache.
 */
void
ts_chunk_stats_cache_destroy(ChunkStatsCache *cache)
{
	if (cache == NULL)
		return;

	if (cache->htab != NULL)
		hash_destroy(cache->htab);

	MemoryContextDelete(cache->mcxt);
}

/*
 * Populate the cache with all chunks from the catalog.
 */
void
ts_chunk_stats_cache_populate(ChunkStatsCache *cache)
{
	List *chunk_ids;
	ListCell *lc;
	MemoryContext old_mcxt;
	ScanIterator chunk_it;
	ScanIterator constr_it;
	ScanIterator slice_it;

	if (cache->is_populated)
		return;

	old_mcxt = MemoryContextSwitchTo(cache->mcxt);

	/* Get all chunk IDs for this hypertable */
	chunk_ids = ts_chunk_get_chunk_ids_by_hypertable_id(cache->hypertable_id);

	/* Create iterators */
	chunk_it = ts_chunk_scan_iterator_create(cache->mcxt);
	constr_it = ts_chunk_constraint_scan_iterator_create(cache->mcxt);
	slice_it = ts_dimension_slice_scan_iterator_create(NULL, cache->mcxt);

	/* Process each chunk */
	foreach (lc, chunk_ids)
	{
		int32 chunk_id = lfirst_int(lc);
		bool found;
		bool isnull;
		ChunkStatsCacheEntry *entry;
		Datum datum;

		/* Scan chunk metadata */
		ts_chunk_scan_iterator_set_chunk_id(&chunk_it, chunk_id);
		ts_scan_iterator_start_or_restart_scan(&chunk_it);
		TupleInfo *ti = ts_scan_iterator_next(&chunk_it);

		if (ti == NULL)
			continue;

		/* Create entry in hash table */
		entry = (ChunkStatsCacheEntry *) hash_search(cache->htab,
													&chunk_id,
													HASH_ENTER,
													&found);

		if (!found)
		{
			cache->num_entries++;

			entry->chunk_id = chunk_id;
			entry->hypertable_id = cache->hypertable_id;
			entry->num_dimensions = 0;
			entry->last_access = GetCurrentTimestamp();

			/* Get dropped status */
			datum = slot_getattr(ti->slot, Anum_chunk_dropped, &isnull);
			entry->is_dropped = isnull ? false : DatumGetBool(datum);

			/* Get compressed status - check if compressed_chunk_id is set */
			datum = slot_getattr(ti->slot, Anum_chunk_compressed_chunk_id, &isnull);
			entry->is_compressed = !isnull && DatumGetInt32(datum) != 0;
		}

		/* Skip dimension scanning for dropped chunks */
		if (entry->is_dropped)
			continue;

		/* Scan constraints for this chunk to get dimension slices */
		ts_chunk_constraint_scan_iterator_set_chunk_id(&constr_it, chunk_id);
		ts_scan_iterator_start_or_restart_scan(&constr_it);

		while (ts_scan_iterator_next(&constr_it) != NULL)
		{
			TupleInfo *constr_ti = ts_scan_iterator_tuple_info(&constr_it);
			int32 slice_id;

			/* Get dimension_slice_id if this is a dimension constraint */
			datum = slot_getattr(constr_ti->slot,
								Anum_chunk_constraint_dimension_slice_id,
								&isnull);

			if (isnull)
				continue; /* Not a dimension constraint */

			slice_id = DatumGetInt32(datum);

			/* Look up the dimension slice */
			DimensionSlice *slice = ts_dimension_slice_scan_iterator_get_by_id(&slice_it, slice_id);

			if (slice != NULL && entry->num_dimensions < CHUNK_STATS_MAX_DIMENSIONS)
			{
				int idx = entry->num_dimensions;
				entry->dimensions[idx].dimension_id = slice->fd.dimension_id;
				entry->dimensions[idx].min_value = slice->fd.range_start;
				entry->dimensions[idx].max_value = slice->fd.range_end;
				entry->num_dimensions++;
			}
		}
	}

	ts_scan_iterator_close(&chunk_it);
	ts_scan_iterator_close(&constr_it);
	ts_scan_iterator_close(&slice_it);

	list_free(chunk_ids);

	cache->is_populated = true;

	MemoryContextSwitchTo(old_mcxt);
}

/*
 * Get a cache entry for a specific chunk.
 */
ChunkStatsCacheEntry *
ts_chunk_stats_cache_get_entry(ChunkStatsCache *cache, int32 chunk_id)
{
	ChunkStatsCacheEntry *entry;
	bool found;

	if (!cache->is_populated)
		ts_chunk_stats_cache_populate(cache);

	entry = (ChunkStatsCacheEntry *) hash_search(cache->htab, &chunk_id, HASH_FIND, &found);

	if (found)
	{
		cache->hits++;
		entry->last_access = GetCurrentTimestamp();
		return entry;
	}
	else
	{
		cache->misses++;
		return NULL;
	}
}

/*
 * Get all chunks that overlap with a dimension range.
 * Returns a list of chunk IDs.
 */
List *
ts_chunk_stats_cache_get_chunks_in_range(ChunkStatsCache *cache, int16 dimension_id,
										int64 min_value, int64 max_value)
{
	List *result = NIL;
	HASH_SEQ_STATUS status;
	ChunkStatsCacheEntry *entry;

	if (!cache->is_populated)
		ts_chunk_stats_cache_populate(cache);

	hash_seq_init(&status, cache->htab);
	while ((entry = (ChunkStatsCacheEntry *) hash_seq_search(&status)) != NULL)
	{
		if (entry->is_dropped)
			continue;

		/* Check each dimension for overlap */
		for (int i = 0; i < entry->num_dimensions; i++)
		{
			if (entry->dimensions[i].dimension_id == dimension_id)
			{
				/* Check for overlap: chunk_max >= query_min AND chunk_min <= query_max */
				if (entry->dimensions[i].max_value >= min_value &&
					entry->dimensions[i].min_value <= max_value)
				{
					result = lappend_int(result, entry->chunk_id);
				}
				break;
			}
		}
	}

	return result;
}

/*
 * Get all chunk IDs from the cache.
 * Returns a list of all non-dropped chunk IDs.
 */
List *
ts_chunk_stats_cache_get_all_chunk_ids(ChunkStatsCache *cache)
{
	List *result = NIL;
	HASH_SEQ_STATUS status;
	ChunkStatsCacheEntry *entry;

	if (!cache->is_populated)
		ts_chunk_stats_cache_populate(cache);

	hash_seq_init(&status, cache->htab);
	while ((entry = (ChunkStatsCacheEntry *) hash_seq_search(&status)) != NULL)
	{
		if (!entry->is_dropped)
			result = lappend_int(result, entry->chunk_id);
	}

	return result;
}

/*
 * Invalidate the entire cache.
 */
void
ts_chunk_stats_cache_invalidate(ChunkStatsCache *cache)
{
	if (cache == NULL)
		return;

	cache->invalidations++;

	/* Clear the hash table */
	if (cache->htab != NULL)
	{
		HASH_SEQ_STATUS status;
		ChunkStatsCacheEntry *entry;

		hash_seq_init(&status, cache->htab);
		while ((entry = (ChunkStatsCacheEntry *) hash_seq_search(&status)) != NULL)
		{
			hash_search(cache->htab, &entry->chunk_id, HASH_REMOVE, NULL);
		}
	}

	cache->num_entries = 0;
	cache->is_populated = false;
}

/*
 * Invalidate a single chunk in the cache.
 */
void
ts_chunk_stats_cache_invalidate_chunk(ChunkStatsCache *cache, int32 chunk_id)
{
	bool found;

	if (cache == NULL || !cache->is_populated)
		return;

	hash_search(cache->htab, &chunk_id, HASH_REMOVE, &found);

	if (found)
	{
		cache->num_entries--;
		cache->invalidations++;
	}

	/*
	 * After invalidating a single chunk, mark cache as unpopulated
	 * so it will be repopulated on next access. This is simpler than
	 * trying to selectively re-fetch just the invalidated chunk.
	 */
	cache->is_populated = false;
}

/*
 * Get or create the stats cache for a hypertable.
 * This is the main entry point for getting a cache.
 */
ChunkStatsCache *
ts_chunk_stats_cache_get_for_hypertable(int32 hypertable_id)
{
	ChunkStatsCacheMapEntry *map_entry;
	bool found;

	if (chunk_stats_cache_htab == NULL)
		return NULL;

	map_entry = (ChunkStatsCacheMapEntry *) hash_search(chunk_stats_cache_htab,
													   &hypertable_id,
													   HASH_ENTER,
													   &found);

	if (!found)
	{
		/* Create a new cache for this hypertable */
		map_entry->hypertable_id = hypertable_id;
		map_entry->cache = ts_chunk_stats_cache_create(hypertable_id, chunk_stats_cache_mcxt);
	}

	return map_entry->cache;
}

/*
 * Get cache statistics for monitoring.
 */
ChunkStatsCacheStats
ts_chunk_stats_cache_get_stats(ChunkStatsCache *cache)
{
	ChunkStatsCacheStats stats;

	MemSet(&stats, 0, sizeof(stats));

	if (cache == NULL)
		return stats;

	stats.hypertable_id = cache->hypertable_id;
	stats.num_entries = cache->num_entries;
	stats.hits = cache->hits;
	stats.misses = cache->misses;

	if (cache->hits + cache->misses > 0)
		stats.hit_rate = (double) cache->hits / (double) (cache->hits + cache->misses);
	else
		stats.hit_rate = 0.0;

	return stats;
}

/*
 * Relcache invalidation callback.
 * Called when catalog tables are modified.
 */
static void
chunk_stats_cache_relcache_callback(Datum arg, Oid relid)
{
	HASH_SEQ_STATUS status;
	ChunkStatsCacheMapEntry *map_entry;

	if (chunk_stats_cache_htab == NULL)
		return;

	/*
	 * If relid is InvalidOid, invalidate all caches.
	 * Otherwise, we'd need to determine which hypertable is affected.
	 * For simplicity, invalidate all caches on any catalog change.
	 */
	hash_seq_init(&status, chunk_stats_cache_htab);
	while ((map_entry = (ChunkStatsCacheMapEntry *) hash_seq_search(&status)) != NULL)
	{
		if (map_entry->cache != NULL)
			ts_chunk_stats_cache_invalidate(map_entry->cache);
	}
}

/*
 * Syscache invalidation callback for chunk catalog.
 */
static void
chunk_stats_cache_syscache_callback(Datum arg, int cacheid, uint32 hashvalue)
{
	HASH_SEQ_STATUS status;
	ChunkStatsCacheMapEntry *map_entry;

	if (chunk_stats_cache_htab == NULL)
		return;

	/* Invalidate all caches on syscache invalidation */
	hash_seq_init(&status, chunk_stats_cache_htab);
	while ((map_entry = (ChunkStatsCacheMapEntry *) hash_seq_search(&status)) != NULL)
	{
		if (map_entry->cache != NULL)
			ts_chunk_stats_cache_invalidate(map_entry->cache);
	}
}

/*
 * Initialize the chunk stats cache module.
 */
void
_chunk_stats_cache_init(void)
{
	HASHCTL hctl;

	/* Create memory context for all caches */
	chunk_stats_cache_mcxt = AllocSetContextCreate(CacheMemoryContext,
												   "ChunkStatsCacheContext",
												   ALLOCSET_DEFAULT_SIZES);

	/* Create global hash table for hypertable -> cache mapping */
	MemSet(&hctl, 0, sizeof(hctl));
	hctl.keysize = sizeof(int32);
	hctl.entrysize = sizeof(ChunkStatsCacheMapEntry);
	hctl.hcxt = chunk_stats_cache_mcxt;

	chunk_stats_cache_htab = hash_create("ChunkStatsCache map",
										32, /* Initial size */
										&hctl,
										HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	/* Register for cache invalidation callbacks */
	CacheRegisterRelcacheCallback(chunk_stats_cache_relcache_callback, (Datum) 0);

	/*
	 * We can't register for syscache callbacks on our own catalog tables
	 * because they're not in the PostgreSQL syscache. The relcache callback
	 * will catch most invalidations.
	 */
}

/*
 * Clean up the chunk stats cache module.
 */
void
_chunk_stats_cache_fini(void)
{
	HASH_SEQ_STATUS status;
	ChunkStatsCacheMapEntry *map_entry;

	if (chunk_stats_cache_htab == NULL)
		return;

	/* Destroy all caches */
	hash_seq_init(&status, chunk_stats_cache_htab);
	while ((map_entry = (ChunkStatsCacheMapEntry *) hash_seq_search(&status)) != NULL)
	{
		if (map_entry->cache != NULL)
			ts_chunk_stats_cache_destroy(map_entry->cache);
	}

	hash_destroy(chunk_stats_cache_htab);
	chunk_stats_cache_htab = NULL;

	if (chunk_stats_cache_mcxt != NULL)
	{
		MemoryContextDelete(chunk_stats_cache_mcxt);
		chunk_stats_cache_mcxt = NULL;
	}
}
