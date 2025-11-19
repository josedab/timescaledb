/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */

/*
 * Functions to retrieve planning cache information for monitoring.
 */

#include <postgres.h>
#include <catalog/pg_type.h>
#include <funcapi.h>
#include <utils/builtins.h>

#include "exclusion_cache.h"
#include "path_template_cache.h"

/*
 * Return planning cache statistics.
 *
 * Returns a set of records with cache type, entries, hits, misses, hit_rate, and memory_mb.
 */
PG_FUNCTION_INFO_V1(ts_planning_cache_stats);
Datum
ts_planning_cache_stats(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;
	TupleDesc tupdesc;
	AttInMetadata *attinmeta;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcontext;

		funcctx = SRF_FIRSTCALL_INIT();
		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		/* Build tuple descriptor */
		tupdesc = CreateTemplateTupleDesc(6);
		TupleDescInitEntry(tupdesc, (AttrNumber) 1, "cache_type", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 2, "entries", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 3, "hits", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 4, "misses", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 5, "hit_rate", FLOAT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 6, "memory_mb", FLOAT8OID, -1, 0);

		attinmeta = TupleDescGetAttInMetadata(tupdesc);
		funcctx->attinmeta = attinmeta;

		/* We will return 2 rows (exclusion_cache and path_template) */
		funcctx->max_calls = 2;

		MemoryContextSwitchTo(oldcontext);
	}

	funcctx = SRF_PERCALL_SETUP();

	if (funcctx->call_cntr < funcctx->max_calls)
	{
		Datum values[6];
		bool nulls[6];
		HeapTuple tuple;
		Datum result;
		int64 total_requests;
		double hit_rate;

		MemSet(nulls, 0, sizeof(nulls));

		if (funcctx->call_cntr == 0)
		{
			/* Exclusion cache stats */
			ExclusionCacheStats stats = ts_exclusion_cache_get_stats();

			values[0] = CStringGetTextDatum("exclusion_cache");
			values[1] = Int64GetDatum(stats.entries);
			values[2] = Int64GetDatum(stats.hits);
			values[3] = Int64GetDatum(stats.misses);

			total_requests = stats.hits + stats.misses;
			hit_rate = (total_requests > 0) ? ((double) stats.hits / total_requests * 100.0) : 0.0;
			values[4] = Float8GetDatum(hit_rate);
			values[5] = Float8GetDatum((double) stats.memory_bytes / (1024.0 * 1024.0));
		}
		else
		{
			/* Path template cache stats */
			PathTemplateCacheStats stats = ts_path_template_cache_get_stats();

			values[0] = CStringGetTextDatum("path_template");
			values[1] = Int64GetDatum(stats.entries);
			values[2] = Int64GetDatum(stats.hits);
			values[3] = Int64GetDatum(stats.misses);

			total_requests = stats.hits + stats.misses;
			hit_rate = (total_requests > 0) ? ((double) stats.hits / total_requests * 100.0) : 0.0;
			values[4] = Float8GetDatum(hit_rate);
			values[5] = Float8GetDatum((double) stats.memory_bytes / (1024.0 * 1024.0));
		}

		tuple = heap_form_tuple(funcctx->attinmeta->tupdesc, values, nulls);
		result = HeapTupleGetDatum(tuple);

		SRF_RETURN_NEXT(funcctx, result);
	}

	SRF_RETURN_DONE(funcctx);
}

/*
 * Reset planning cache statistics.
 */
PG_FUNCTION_INFO_V1(ts_planning_cache_reset_stats);
Datum
ts_planning_cache_reset_stats(PG_FUNCTION_ARGS)
{
	ts_exclusion_cache_reset_stats();
	ts_path_template_cache_reset_stats();

	PG_RETURN_VOID();
}

/*
 * Invalidate all planning caches.
 */
PG_FUNCTION_INFO_V1(ts_planning_cache_invalidate);
Datum
ts_planning_cache_invalidate(PG_FUNCTION_ARGS)
{
	ts_exclusion_cache_invalidate_all();
	ts_path_template_cache_invalidate_all();

	PG_RETURN_VOID();
}
