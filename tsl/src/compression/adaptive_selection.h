/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <access/attnum.h>
#include <utils/relcache.h>

#include "compression.h"

/*
 * Default sample size for analyzing column data characteristics.
 * This is a trade-off between accuracy and overhead.
 */
#define ADAPTIVE_SAMPLE_SIZE 1000

/*
 * Minimum number of values required to make adaptive selection meaningful.
 * Below this threshold, we fall back to type-based selection.
 */
#define ADAPTIVE_MIN_VALUES 10

/*
 * ColumnStats holds statistics computed from sampling a column's data.
 * These statistics are used to score different compression algorithms.
 */
typedef struct ColumnStats
{
	int64 count;		 /* Total values sampled */
	int64 null_count;	 /* Number of NULL values */
	int64 distinct_count; /* Approximate distinct values */

	/* For numeric columns */
	double min_value;	   /* Minimum value seen */
	double max_value;	   /* Maximum value seen */
	double avg_delta;	   /* Average difference between consecutive values */
	double delta_variance; /* Variance of deltas (how regular are differences) */

	/* For string columns */
	int64 total_length; /* Sum of all string lengths */
	int64 max_length;   /* Maximum string length */
	double avg_length;  /* Average string length */

	/* For bit-level analysis (Gorilla scoring) */
	double avg_xor_bits; /* Average XOR bit count between consecutive values */
} ColumnStats;

/*
 * AlgorithmScore holds a score for a specific compression algorithm.
 * Higher scores indicate better predicted compression for the data.
 */
typedef struct AlgorithmScore
{
	CompressionAlgorithm algo;
	double score;			/* Higher is better (0.0 to 1.0) */
	double estimated_ratio; /* Predicted compression ratio */
} AlgorithmScore;

/*
 * Analyze a column's data by sampling rows to determine characteristics.
 *
 * rel: Relation to sample from
 * attnum: Attribute number of the column to analyze
 * sample_size: Number of rows to sample
 *
 * Returns a ColumnStats structure with computed statistics.
 * Caller is responsible for freeing the result.
 */
extern ColumnStats *adaptive_analyze_column(Relation rel, AttrNumber attnum, int sample_size);

/*
 * Score all applicable compression algorithms for a column based on statistics.
 *
 * stats: Statistics computed from analyze_column
 * typid: PostgreSQL type OID of the column
 * num_scores: Output parameter for number of scores returned
 *
 * Returns an array of AlgorithmScore structures.
 * Caller is responsible for freeing the result.
 */
extern AlgorithmScore *adaptive_score_algorithms(ColumnStats *stats, Oid typid, int *num_scores);

/*
 * Select the best compression algorithm for a column based on sampled data.
 *
 * stats: Statistics computed from analyze_column
 * typid: PostgreSQL type OID of the column
 *
 * Returns the CompressionAlgorithm with the highest score.
 */
extern CompressionAlgorithm adaptive_select_best_algorithm(ColumnStats *stats, Oid typid);

/*
 * Get a compressor for the given column using adaptive algorithm selection.
 * This samples data from the relation to determine the best algorithm.
 *
 * rel: Relation containing the column
 * attnum: Attribute number of the column
 * typid: PostgreSQL type OID of the column
 *
 * Returns a Compressor for the selected algorithm.
 */
extern Compressor *adaptive_compressor_for_column(Relation rel, AttrNumber attnum, Oid typid);

/*
 * Check if adaptive selection is available for the given type.
 * Some types may not have multiple algorithm options.
 */
extern bool adaptive_selection_available(Oid typid);

/*
 * Get the name of an algorithm as a string for logging.
 */
extern const char *adaptive_algorithm_name(CompressionAlgorithm algo);
