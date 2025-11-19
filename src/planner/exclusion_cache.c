/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */

/*
 * Exclusion cache implementation for incremental query planning.
 *
 * This cache stores chunk exclusion decisions for common predicates,
 * dramatically reducing planning time for hypertables with many chunks.
 */

#include <postgres.h>
#include <access/xact.h>
#include <storage/lwlock.h>
#include <utils/hsearch.h>
#include <utils/memutils.h>
#include <utils/timestamp.h>

#include "exclusion_cache.h"
#include "guc.h"
#include "hypertable.h"
#include "dimension.h"

/* Maximum number of cache entries - configurable via GUC */
#define EXCLUSION_CACHE_DEFAULT_SIZE 1024

/* Memory context for the exclusion cache */
static MemoryContext ExclusionCacheContext = NULL;

/* Hash table for cache entries */
static HTAB *ExclusionCacheHash = NULL;

/* Cache statistics */
static ExclusionCacheStats CacheStats = { 0 };

/* Total memory used by cache entries */
static Size CacheMemoryUsed = 0;

/*
 * Hash function for ExclusionCacheKey
 */
static uint32
exclusion_cache_key_hash(const void *key, Size keysize)
{
	const ExclusionCacheKey *k = (const ExclusionCacheKey *) key;
	uint32 hash;

	hash = hash_uint32(k->hypertable_relid);
	hash = hash_combine(hash, hash_any((const unsigned char *) &k->range_start, sizeof(int64)));
	hash = hash_combine(hash, hash_any((const unsigned char *) &k->range_end, sizeof(int64)));
	hash = hash_combine(hash, hash_uint32(k->space_partition));

	return hash;
}

/*
 * Comparison function for ExclusionCacheKey
 */
static int
exclusion_cache_key_compare(const void *key1, const void *key2, Size keysize)
{
	const ExclusionCacheKey *k1 = (const ExclusionCacheKey *) key1;
	const ExclusionCacheKey *k2 = (const ExclusionCacheKey *) key2;

	if (k1->hypertable_relid != k2->hypertable_relid)
		return (k1->hypertable_relid < k2->hypertable_relid) ? -1 : 1;

	if (k1->range_start != k2->range_start)
		return (k1->range_start < k2->range_start) ? -1 : 1;

	if (k1->range_end != k2->range_end)
		return (k1->range_end < k2->range_end) ? -1 : 1;

	if (k1->space_partition != k2->space_partition)
		return (k1->space_partition < k2->space_partition) ? -1 : 1;

	return 0;
}

/*
 * Initialize the exclusion cache subsystem
 */
void
ts_exclusion_cache_init(void)
{
	HASHCTL hashctl;

	if (ExclusionCacheContext != NULL)
		return; /* Already initialized */

	/* Create memory context for the cache */
	ExclusionCacheContext = AllocSetContextCreate(TopMemoryContext,
												  "TimescaleDB Exclusion Cache",
												  ALLOCSET_DEFAULT_SIZES);

	/* Create hash table */
	MemSet(&hashctl, 0, sizeof(hashctl));
	hashctl.keysize = sizeof(ExclusionCacheKey);
	hashctl.entrysize = sizeof(ExclusionCacheEntry);
	hashctl.hcxt = ExclusionCacheContext;
	hashctl.hash = exclusion_cache_key_hash;
	hashctl.match = exclusion_cache_key_compare;

	ExclusionCacheHash = hash_create("TimescaleDB Exclusion Cache Hash",
									 EXCLUSION_CACHE_DEFAULT_SIZE,
									 &hashctl,
									 HASH_ELEM | HASH_CONTEXT | HASH_FUNCTION | HASH_COMPARE);

	/* Reset statistics */
	MemSet(&CacheStats, 0, sizeof(CacheStats));
	CacheMemoryUsed = 0;
}

/*
 * Cleanup the exclusion cache subsystem
 */
void
ts_exclusion_cache_fini(void)
{
	if (ExclusionCacheContext != NULL)
	{
		MemoryContextDelete(ExclusionCacheContext);
		ExclusionCacheContext = NULL;
		ExclusionCacheHash = NULL;
	}
}

/*
 * Check if incremental planning is enabled
 */
static bool
exclusion_cache_is_enabled(void)
{
	/* Use the GUC variable when available */
	extern bool ts_guc_enable_incremental_planning;
	return ts_guc_enable_incremental_planning;
}

/*
 * Check if cache entry is still valid
 */
bool
ts_exclusion_cache_entry_is_valid(const ExclusionCacheEntry *entry)
{
	TransactionId current_xid;

	if (entry == NULL)
		return false;

	/* Check if the transaction that created the entry has committed */
	current_xid = GetCurrentTransactionIdIfAny();
	if (TransactionIdIsValid(entry->valid_xid) &&
		!TransactionIdEquals(entry->valid_xid, current_xid))
	{
		/*
		 * Entry was created in a different transaction.
		 * For now, we consider it valid as long as it exists.
		 * More sophisticated invalidation will be handled by the
		 * relcache invalidation callbacks.
		 */
	}

	return true;
}

/*
 * Lookup chunks in the exclusion cache
 */
ExclusionCacheEntry *
ts_exclusion_cache_lookup(const ExclusionCacheKey *key)
{
	ExclusionCacheEntry *entry;
	bool found;

	if (ExclusionCacheHash == NULL || !exclusion_cache_is_enabled())
		return NULL;

	entry = hash_search(ExclusionCacheHash, key, HASH_FIND, &found);

	if (found && ts_exclusion_cache_entry_is_valid(entry))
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
maybe_evict_entries(void)
{
	extern int ts_guc_planning_cache_size;
	Size max_memory = (Size) ts_guc_planning_cache_size * 1024 * 1024;
	HASH_SEQ_STATUS status;
	ExclusionCacheEntry *entry;
	ExclusionCacheEntry *oldest_entry = NULL;
	TimestampTz oldest_time = 0;

	if (CacheMemoryUsed <= max_memory)
		return;

	/* Find and remove oldest entry until we're under the limit */
	while (CacheMemoryUsed > max_memory)
	{
		oldest_entry = NULL;
		oldest_time = PG_INT64_MAX;

		hash_seq_init(&status, ExclusionCacheHash);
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
			Size entry_size = sizeof(ExclusionCacheEntry);
			if (oldest_entry->chunk_oids != NIL)
			{
				entry_size += list_length(oldest_entry->chunk_oids) * sizeof(Oid);
				list_free(oldest_entry->chunk_oids);
			}
			CacheMemoryUsed -= entry_size;
			CacheStats.entries--;

			hash_search(ExclusionCacheHash, &oldest_entry->key, HASH_REMOVE, NULL);
		}
		else
		{
			break;
		}
	}
}

/*
 * Insert a new exclusion cache entry
 */
void
ts_exclusion_cache_insert(const ExclusionCacheKey *key, List *chunk_oids)
{
	ExclusionCacheEntry *entry;
	bool found;
	MemoryContext old_context;
	Size entry_size;

	if (ExclusionCacheHash == NULL || !exclusion_cache_is_enabled())
		return;

	/* Switch to cache memory context for allocations */
	old_context = MemoryContextSwitchTo(ExclusionCacheContext);

	entry = hash_search(ExclusionCacheHash, key, HASH_ENTER, &found);

	if (found)
	{
		/* Entry already exists - update it */
		if (entry->chunk_oids != NIL)
		{
			Size old_size = list_length(entry->chunk_oids) * sizeof(Oid);
			CacheMemoryUsed -= old_size;
			list_free(entry->chunk_oids);
		}
	}
	else
	{
		CacheStats.entries++;
	}

	/* Copy the key */
	memcpy(&entry->key, key, sizeof(ExclusionCacheKey));

	/* Copy chunk OIDs list */
	entry->chunk_oids = list_copy(chunk_oids);
	entry->num_chunks = list_length(chunk_oids);
	entry->valid_xid = GetCurrentTransactionIdIfAny();
	entry->cached_at = GetCurrentTimestamp();

	/* Update memory accounting */
	entry_size = sizeof(ExclusionCacheEntry) + list_length(chunk_oids) * sizeof(Oid);
	CacheMemoryUsed += entry_size;
	CacheStats.memory_bytes = CacheMemoryUsed;

	MemoryContextSwitchTo(old_context);

	/* Evict old entries if needed */
	maybe_evict_entries();
}

/*
 * Invalidate exclusion cache entries for a hypertable
 */
void
ts_exclusion_cache_invalidate_hypertable(Oid hypertable_relid)
{
	HASH_SEQ_STATUS status;
	ExclusionCacheEntry *entry;
	List *to_remove = NIL;
	ListCell *lc;

	if (ExclusionCacheHash == NULL)
		return;

	/* Find all entries for this hypertable */
	hash_seq_init(&status, ExclusionCacheHash);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		if (entry->key.hypertable_relid == hypertable_relid)
		{
			to_remove = lappend(to_remove, entry);
		}
	}

	/* Remove the entries */
	foreach (lc, to_remove)
	{
		entry = (ExclusionCacheEntry *) lfirst(lc);

		Size entry_size = sizeof(ExclusionCacheEntry);
		if (entry->chunk_oids != NIL)
		{
			entry_size += list_length(entry->chunk_oids) * sizeof(Oid);
			list_free(entry->chunk_oids);
		}
		CacheMemoryUsed -= entry_size;
		CacheStats.entries--;
		CacheStats.invalidations++;

		hash_search(ExclusionCacheHash, &entry->key, HASH_REMOVE, NULL);
	}

	list_free(to_remove);
}

/*
 * Invalidate all exclusion cache entries
 */
void
ts_exclusion_cache_invalidate_all(void)
{
	HASH_SEQ_STATUS status;
	ExclusionCacheEntry *entry;

	if (ExclusionCacheHash == NULL)
		return;

	/* Free all chunk lists */
	hash_seq_init(&status, ExclusionCacheHash);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		if (entry->chunk_oids != NIL)
		{
			list_free(entry->chunk_oids);
		}
		CacheStats.invalidations++;
	}

	/* Reset the hash table */
	hash_destroy(ExclusionCacheHash);

	/* Recreate it */
	HASHCTL hashctl;
	MemSet(&hashctl, 0, sizeof(hashctl));
	hashctl.keysize = sizeof(ExclusionCacheKey);
	hashctl.entrysize = sizeof(ExclusionCacheEntry);
	hashctl.hcxt = ExclusionCacheContext;
	hashctl.hash = exclusion_cache_key_hash;
	hashctl.match = exclusion_cache_key_compare;

	ExclusionCacheHash = hash_create("TimescaleDB Exclusion Cache Hash",
									 EXCLUSION_CACHE_DEFAULT_SIZE,
									 &hashctl,
									 HASH_ELEM | HASH_CONTEXT | HASH_FUNCTION | HASH_COMPARE);

	CacheStats.entries = 0;
	CacheMemoryUsed = 0;
}

/*
 * Get cache statistics
 */
ExclusionCacheStats
ts_exclusion_cache_get_stats(void)
{
	CacheStats.memory_bytes = CacheMemoryUsed;
	return CacheStats;
}

/*
 * Reset cache statistics
 */
void
ts_exclusion_cache_reset_stats(void)
{
	CacheStats.hits = 0;
	CacheStats.misses = 0;
	CacheStats.invalidations = 0;
}

/*
 * Normalize a timestamp value to chunk boundaries.
 *
 * This increases cache hit rate by normalizing query predicates
 * to chunk boundaries, allowing multiple queries within the same
 * chunk range to share cache entries.
 */
int64
ts_normalize_to_chunk_boundary(Hypertable *ht, int64 value, bool round_up)
{
	const Dimension *dim;
	int64 chunk_interval;

	if (ht == NULL || ht->space == NULL || ht->space->num_dimensions == 0)
		return value;

	/* Get the time dimension (always first dimension) */
	dim = &ht->space->dimensions[0];

	if (dim->fd.interval_length <= 0)
		return value;

	chunk_interval = dim->fd.interval_length;

	if (round_up)
	{
		/* Round up to next chunk boundary */
		int64 remainder = value % chunk_interval;
		if (remainder > 0)
			return value + (chunk_interval - remainder);
		return value;
	}
	else
	{
		/* Round down to previous chunk boundary */
		int64 remainder = value % chunk_interval;
		if (remainder < 0)
			return value - (chunk_interval + remainder);
		return value - remainder;
	}
}
