/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */

#include <postgres.h>
#include <access/heapam.h>
#include <access/htup_details.h>
#include <access/tableam.h>
#include <catalog/pg_type.h>
#include <utils/builtins.h>
#include <utils/datum.h>
#include <utils/fmgroids.h>
#include <utils/lsyscache.h>
#include <utils/memutils.h>
#include <utils/syscache.h>
#include <utils/typcache.h>

#include "adaptive_selection.h"
#include "guc.h"

/*
 * Number of algorithms that can be scored (excluding NULL and BOOL which are type-specific)
 */
#define NUM_SCORABLE_ALGORITHMS 4

/*
 * Thresholds for algorithm scoring decisions
 */
#define DICTIONARY_CARDINALITY_THRESHOLD 0.1  /* distinct/total ratio below this favors dictionary */
#define DELTADELTA_VARIANCE_THRESHOLD 0.01	  /* normalized variance below this favors deltadelta */
#define GORILLA_XOR_BITS_THRESHOLD 8.0		  /* avg XOR bits below this favors gorilla */

/*
 * Internal helper functions
 */
static double compute_delta_variance(double *deltas, int count, double mean);
static void update_numeric_stats(ColumnStats *stats, Datum value, Oid typid,
								 double *prev_value, bool *has_prev, int *delta_count,
								 double *sum_deltas, double *deltas);
static void update_string_stats(ColumnStats *stats, Datum value, Oid typid);
static void update_xor_stats(ColumnStats *stats, Datum value, Oid typid,
							 uint64 *prev_bits, bool *has_prev_bits, int *xor_count);
static double score_deltadelta(ColumnStats *stats, Oid typid);
static double score_gorilla(ColumnStats *stats, Oid typid);
static double score_dictionary(ColumnStats *stats, Oid typid);
static double score_array(ColumnStats *stats, Oid typid);
static bool algorithm_supports_type(CompressionAlgorithm algo, Oid typid);
static uint64 datum_to_bits(Datum value, Oid typid);

/*
 * Algorithm names for logging
 */
static const char *algorithm_names[] = {
	[_INVALID_COMPRESSION_ALGORITHM] = "invalid",
	[COMPRESSION_ALGORITHM_ARRAY] = "array",
	[COMPRESSION_ALGORITHM_DICTIONARY] = "dictionary",
	[COMPRESSION_ALGORITHM_GORILLA] = "gorilla",
	[COMPRESSION_ALGORITHM_DELTADELTA] = "deltadelta",
	[COMPRESSION_ALGORITHM_BOOL] = "bool",
	[COMPRESSION_ALGORITHM_NULL] = "null",
	[COMPRESSION_ALGORITHM_UUID] = "uuid"
};

const char *
adaptive_algorithm_name(CompressionAlgorithm algo)
{
	if (algo >= 0 && algo < _END_COMPRESSION_ALGORITHMS)
		return algorithm_names[algo];
	return "unknown";
}

/*
 * Sample rows from a relation using system sampling.
 * This is a simplified sampling approach - we use a sequential scan
 * and take every Nth row to get approximately sample_size rows.
 */
static HeapTuple *
sample_rows(Relation rel, int sample_size, int *actual_count)
{
	TableScanDesc scan;
	HeapTuple tuple;
	HeapTuple *samples;
	int64 total_rows;
	int step;
	int count = 0;
	int row_index = 0;
	MemoryContext oldctx;

	/* Estimate total rows from reltuples */
	total_rows = (int64) rel->rd_rel->reltuples;
	if (total_rows <= 0)
		total_rows = sample_size * 10; /* Assume some rows if no stats */

	/* Calculate step for sampling */
	step = Max(1, total_rows / sample_size);

	samples = palloc(sizeof(HeapTuple) * sample_size);

	scan = table_beginscan(rel, GetActiveSnapshot(), 0, NULL);

	oldctx = MemoryContextSwitchTo(CurrentMemoryContext);

	while ((tuple = heap_getnext(scan, ForwardScanDirection)) != NULL)
	{
		if (row_index % step == 0 && count < sample_size)
		{
			samples[count] = heap_copytuple(tuple);
			count++;
		}
		row_index++;
	}

	MemoryContextSwitchTo(oldctx);
	table_endscan(scan);

	*actual_count = count;
	return samples;
}

/*
 * Analyze a column by sampling data and computing statistics.
 */
ColumnStats *
adaptive_analyze_column(Relation rel, AttrNumber attnum, int sample_size)
{
	ColumnStats *stats;
	HeapTuple *samples;
	int actual_count;
	TupleDesc tupdesc;
	Form_pg_attribute attr;
	Oid typid;
	int16 typlen;
	bool typbyval;

	/* For numeric delta calculations */
	double prev_value = 0;
	bool has_prev = false;
	double *deltas;
	double sum_deltas = 0;
	int delta_count = 0;

	/* For XOR bit calculations (Gorilla) */
	uint64 prev_bits = 0;
	bool has_prev_bits = false;
	int xor_count = 0;

	/* Simple hash table for distinct counting */
	HTAB *distinct_hash;
	HASHCTL hash_ctl;

	stats = palloc0(sizeof(ColumnStats));
	deltas = palloc(sizeof(double) * sample_size);

	tupdesc = RelationGetDescr(rel);
	attr = TupleDescAttr(tupdesc, attnum - 1);
	typid = attr->atttypid;
	get_typlenbyval(typid, &typlen, &typbyval);

	/* Set up hash table for distinct counting */
	memset(&hash_ctl, 0, sizeof(hash_ctl));
	hash_ctl.keysize = sizeof(Datum);
	hash_ctl.entrysize = sizeof(Datum);
	hash_ctl.hcxt = CurrentMemoryContext;
	distinct_hash = hash_create("Distinct counter",
								sample_size,
								&hash_ctl,
								HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	/* Sample rows */
	samples = sample_rows(rel, sample_size, &actual_count);

	/* Analyze each sampled value */
	for (int i = 0; i < actual_count; i++)
	{
		Datum value;
		bool isnull;
		bool found;

		value = heap_getattr(samples[i], attnum, tupdesc, &isnull);

		if (isnull)
		{
			stats->null_count++;
			stats->count++;
			continue;
		}

		stats->count++;

		/* Count distinct values */
		hash_search(distinct_hash, &value, HASH_ENTER, &found);
		if (!found)
			stats->distinct_count++;

		/* Update type-specific statistics */
		switch (typid)
		{
			case INT2OID:
			case INT4OID:
			case INT8OID:
			case FLOAT4OID:
			case FLOAT8OID:
			case TIMESTAMPOID:
			case TIMESTAMPTZOID:
			case DATEOID:
				update_numeric_stats(stats, value, typid, &prev_value, &has_prev,
									 &delta_count, &sum_deltas, deltas);
				update_xor_stats(stats, value, typid, &prev_bits, &has_prev_bits, &xor_count);
				break;

			case TEXTOID:
			case VARCHAROID:
			case BPCHAROID:
				update_string_stats(stats, value, typid);
				break;

			default:
				/* For other types, just count values for dictionary scoring */
				break;
		}

		heap_freetuple(samples[i]);
	}

	/* Compute derived statistics */
	if (delta_count > 0)
	{
		stats->avg_delta = sum_deltas / delta_count;
		stats->delta_variance = compute_delta_variance(deltas, delta_count, stats->avg_delta);
	}

	if (xor_count > 0)
	{
		stats->avg_xor_bits = stats->avg_xor_bits / xor_count;
	}

	if (stats->count - stats->null_count > 0)
	{
		stats->avg_length = (double) stats->total_length / (stats->count - stats->null_count);
	}

	/* Cleanup */
	hash_destroy(distinct_hash);
	pfree(samples);
	pfree(deltas);

	return stats;
}

/*
 * Update numeric statistics for a value
 */
static void
update_numeric_stats(ColumnStats *stats, Datum value, Oid typid,
					 double *prev_value, bool *has_prev, int *delta_count,
					 double *sum_deltas, double *deltas)
{
	double num_value;

	/* Convert to double for statistics */
	switch (typid)
	{
		case INT2OID:
			num_value = (double) DatumGetInt16(value);
			break;
		case INT4OID:
			num_value = (double) DatumGetInt32(value);
			break;
		case INT8OID:
			num_value = (double) DatumGetInt64(value);
			break;
		case FLOAT4OID:
			num_value = (double) DatumGetFloat4(value);
			break;
		case FLOAT8OID:
			num_value = DatumGetFloat8(value);
			break;
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
			num_value = (double) DatumGetTimestamp(value);
			break;
		case DATEOID:
			num_value = (double) DatumGetDateADT(value);
			break;
		default:
			return;
	}

	/* Update min/max */
	if (stats->count == 1 || num_value < stats->min_value)
		stats->min_value = num_value;
	if (stats->count == 1 || num_value > stats->max_value)
		stats->max_value = num_value;

	/* Calculate delta from previous value */
	if (*has_prev)
	{
		double delta = num_value - *prev_value;
		deltas[*delta_count] = delta;
		*sum_deltas += delta;
		(*delta_count)++;
	}

	*prev_value = num_value;
	*has_prev = true;
}

/*
 * Update string statistics for a value
 */
static void
update_string_stats(ColumnStats *stats, Datum value, Oid typid)
{
	char *str;
	int len;

	str = TextDatumGetCString(value);
	len = strlen(str);

	stats->total_length += len;
	if (len > stats->max_length)
		stats->max_length = len;

	pfree(str);
}

/*
 * Convert a datum to bits for XOR analysis
 */
static uint64
datum_to_bits(Datum value, Oid typid)
{
	switch (typid)
	{
		case INT2OID:
			return (uint64) DatumGetInt16(value);
		case INT4OID:
			return (uint64) DatumGetInt32(value);
		case INT8OID:
			return (uint64) DatumGetInt64(value);
		case FLOAT4OID:
		{
			float4 f = DatumGetFloat4(value);
			uint32 bits;
			memcpy(&bits, &f, sizeof(bits));
			return (uint64) bits;
		}
		case FLOAT8OID:
		{
			float8 f = DatumGetFloat8(value);
			uint64 bits;
			memcpy(&bits, &f, sizeof(bits));
			return bits;
		}
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
			return (uint64) DatumGetTimestamp(value);
		default:
			return 0;
	}
}

/*
 * Update XOR bit statistics for Gorilla scoring
 */
static void
update_xor_stats(ColumnStats *stats, Datum value, Oid typid,
				 uint64 *prev_bits, bool *has_prev_bits, int *xor_count)
{
	uint64 bits = datum_to_bits(value, typid);

	if (*has_prev_bits)
	{
		uint64 xor_result = bits ^ *prev_bits;
		int bit_count = __builtin_popcountll(xor_result);
		stats->avg_xor_bits += bit_count;
		(*xor_count)++;
	}

	*prev_bits = bits;
	*has_prev_bits = true;
}

/*
 * Compute variance of delta values
 */
static double
compute_delta_variance(double *deltas, int count, double mean)
{
	double sum_sq_diff = 0;

	if (count == 0)
		return 0;

	for (int i = 0; i < count; i++)
	{
		double diff = deltas[i] - mean;
		sum_sq_diff += diff * diff;
	}

	return sum_sq_diff / count;
}

/*
 * Score DeltaDelta algorithm for the column.
 * Good for data with regular intervals (low delta variance).
 */
static double
score_deltadelta(ColumnStats *stats, Oid typid)
{
	double normalized_variance;
	double mean_abs;

	/* Only works for numeric types */
	switch (typid)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
		case DATEOID:
			break;
		default:
			return 0.0;
	}

	/* Not enough data for meaningful deltas */
	if (stats->count < ADAPTIVE_MIN_VALUES)
		return 0.5;

	/* Normalize variance by mean squared to make it scale-independent */
	mean_abs = fabs(stats->avg_delta);
	if (mean_abs < 1.0)
		mean_abs = 1.0; /* Avoid division by very small numbers */

	normalized_variance = stats->delta_variance / (mean_abs * mean_abs);

	/* Score: high when variance is low (regular intervals) */
	/* Score formula: 1.0 / (1.0 + normalized_variance) */
	return 1.0 / (1.0 + normalized_variance * 10);
}

/*
 * Score Gorilla algorithm for the column.
 * Good for floating-point data where consecutive values have similar bit patterns.
 */
static double
score_gorilla(ColumnStats *stats, Oid typid)
{
	/* Only works for float types */
	switch (typid)
	{
		case FLOAT4OID:
		case FLOAT8OID:
			break;
		default:
			return 0.0;
	}

	/* Not enough data */
	if (stats->count < ADAPTIVE_MIN_VALUES)
		return 0.5;

	/* Score: high when average XOR bits is low */
	/* Max bits for float8 is 64, for float4 is 32 */
	double max_bits = (typid == FLOAT8OID) ? 64.0 : 32.0;
	return 1.0 - (stats->avg_xor_bits / max_bits);
}

/*
 * Score Dictionary algorithm for the column.
 * Good for low cardinality data (few distinct values).
 */
static double
score_dictionary(ColumnStats *stats, Oid typid)
{
	double cardinality_ratio;
	int64 non_null_count;

	/* Needs a hash function for the type */
	TypeCacheEntry *tentry = lookup_type_cache(typid, TYPECACHE_HASH_PROC_FINFO);
	if (tentry->hash_proc_finfo.fn_addr == NULL)
		return 0.0;

	non_null_count = stats->count - stats->null_count;
	if (non_null_count == 0)
		return 0.0;

	/* Calculate cardinality ratio */
	cardinality_ratio = (double) stats->distinct_count / non_null_count;

	/* Score: high when cardinality ratio is low */
	return 1.0 - cardinality_ratio;
}

/*
 * Score Array algorithm (baseline fallback).
 * This is always a valid option but usually not optimal.
 */
static double
score_array(ColumnStats *stats, Oid typid)
{
	/* Array is the universal fallback */
	return 0.3; /* Baseline score */
}

/*
 * Check if an algorithm supports the given type
 */
static bool
algorithm_supports_type(CompressionAlgorithm algo, Oid typid)
{
	TypeCacheEntry *tentry;

	switch (algo)
	{
		case COMPRESSION_ALGORITHM_DELTADELTA:
			switch (typid)
			{
				case INT2OID:
				case INT4OID:
				case INT8OID:
				case TIMESTAMPOID:
				case TIMESTAMPTZOID:
				case DATEOID:
					return true;
				default:
					return false;
			}

		case COMPRESSION_ALGORITHM_GORILLA:
			return (typid == FLOAT4OID || typid == FLOAT8OID);

		case COMPRESSION_ALGORITHM_DICTIONARY:
			/* Needs hash and equality functions */
			tentry = lookup_type_cache(typid, TYPECACHE_EQ_OPR_FINFO | TYPECACHE_HASH_PROC_FINFO);
			return (tentry->hash_proc_finfo.fn_addr != NULL &&
					tentry->eq_opr_finfo.fn_addr != NULL);

		case COMPRESSION_ALGORITHM_ARRAY:
			return true; /* Always supported */

		default:
			return false;
	}
}

/*
 * Score all applicable algorithms for a column
 */
AlgorithmScore *
adaptive_score_algorithms(ColumnStats *stats, Oid typid, int *num_scores)
{
	AlgorithmScore *scores;
	int count = 0;

	scores = palloc(sizeof(AlgorithmScore) * NUM_SCORABLE_ALGORITHMS);

	/* Score each algorithm */
	if (algorithm_supports_type(COMPRESSION_ALGORITHM_DELTADELTA, typid))
	{
		scores[count].algo = COMPRESSION_ALGORITHM_DELTADELTA;
		scores[count].score = score_deltadelta(stats, typid);
		scores[count].estimated_ratio = 0; /* Not calculated yet */
		count++;
	}

	if (algorithm_supports_type(COMPRESSION_ALGORITHM_GORILLA, typid))
	{
		scores[count].algo = COMPRESSION_ALGORITHM_GORILLA;
		scores[count].score = score_gorilla(stats, typid);
		scores[count].estimated_ratio = 0;
		count++;
	}

	if (algorithm_supports_type(COMPRESSION_ALGORITHM_DICTIONARY, typid))
	{
		scores[count].algo = COMPRESSION_ALGORITHM_DICTIONARY;
		scores[count].score = score_dictionary(stats, typid);
		scores[count].estimated_ratio = 0;
		count++;
	}

	/* Array is always an option */
	scores[count].algo = COMPRESSION_ALGORITHM_ARRAY;
	scores[count].score = score_array(stats, typid);
	scores[count].estimated_ratio = 0;
	count++;

	*num_scores = count;
	return scores;
}

/*
 * Select the best compression algorithm based on statistics
 */
CompressionAlgorithm
adaptive_select_best_algorithm(ColumnStats *stats, Oid typid)
{
	AlgorithmScore *scores;
	int num_scores;
	CompressionAlgorithm best = COMPRESSION_ALGORITHM_ARRAY;
	double best_score = 0;

	scores = adaptive_score_algorithms(stats, typid, &num_scores);

	for (int i = 0; i < num_scores; i++)
	{
		if (scores[i].score > best_score)
		{
			best_score = scores[i].score;
			best = scores[i].algo;
		}
	}

	pfree(scores);

	elog(DEBUG1, "Adaptive compression: selected %s (score: %.3f) for type %u",
		 adaptive_algorithm_name(best), best_score, typid);

	return best;
}

/*
 * Check if adaptive selection is available for a type
 */
bool
adaptive_selection_available(Oid typid)
{
	/* For BOOL and UUID, we have dedicated algorithms */
	if (typid == BOOLOID || typid == UUIDOID)
		return false;

	/* For other types, check if we have multiple algorithm options */
	int options = 0;

	if (algorithm_supports_type(COMPRESSION_ALGORITHM_DELTADELTA, typid))
		options++;
	if (algorithm_supports_type(COMPRESSION_ALGORITHM_GORILLA, typid))
		options++;
	if (algorithm_supports_type(COMPRESSION_ALGORITHM_DICTIONARY, typid))
		options++;

	/* Array is always available, so need at least one other option */
	return options > 0;
}

/*
 * Get a compressor for a column using adaptive algorithm selection
 */
Compressor *
adaptive_compressor_for_column(Relation rel, AttrNumber attnum, Oid typid)
{
	ColumnStats *stats;
	CompressionAlgorithm algo;
	const CompressionAlgorithmDefinition *def;

	/* Check if adaptive selection is available for this type */
	if (!adaptive_selection_available(typid))
	{
		/* Fall back to type-based selection */
		algo = compression_get_default_algorithm(typid);
	}
	else
	{
		/* Analyze column and select best algorithm */
		stats = adaptive_analyze_column(rel, attnum, ADAPTIVE_SAMPLE_SIZE);

		/* If we don't have enough data, fall back to type-based */
		if (stats->count < ADAPTIVE_MIN_VALUES)
		{
			pfree(stats);
			algo = compression_get_default_algorithm(typid);
		}
		else
		{
			algo = adaptive_select_best_algorithm(stats, typid);
			pfree(stats);
		}
	}

	/* Get the compressor for the selected algorithm */
	def = algorithm_definition(algo);
	return def->compressor_for_type(typid);
}
