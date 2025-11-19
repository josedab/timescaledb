/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <fmgr.h>
#include <postmaster/bgworker.h>
#include <storage/dsm.h>
#include <storage/latch.h>
#include <storage/shmem.h>
#include <storage/spin.h>

#include "ts_catalog/compression_settings.h"

/* Maximum number of parallel compression workers */
#define MAX_COMPRESSION_WORKERS 32

/* Progress tracking for parallel compression */
typedef struct CompressionProgress
{
	slock_t lock;
	int64 segments_total;
	int64 segments_complete;
	int workers_active;
	bool error_occurred;
	char error_message[256];
} CompressionProgress;

/*
 * Shared work queue for distributing segments among workers.
 * This structure is placed in dynamic shared memory so all workers can access it.
 */
typedef struct CompressionWorkQueue
{
	slock_t lock;
	int next_segment;		  /* Next segment index to process */
	int total_segments;		  /* Total number of segments in chunk */
	bool complete;			  /* All segments have been queued */
	bool error_occurred;	  /* An error occurred in one of the workers */
	char error_message[256];  /* Error message from worker */
	Oid chunk_relid;		  /* OID of chunk being compressed */
	Oid compressed_relid;	  /* OID of compressed chunk table */
	Oid dbid;				  /* Database OID */
	Oid userid;				  /* User ID for workers */
	int num_workers;		  /* Number of workers to launch */
	int workers_completed;	  /* Number of workers that have finished */
	CompressionProgress progress; /* Progress tracking */

	/* Database and schema names for worker connection */
	char dbname[NAMEDATALEN];
	char chunk_schema[NAMEDATALEN];
	char chunk_table[NAMEDATALEN];
	char compressed_schema[NAMEDATALEN];
	char compressed_table[NAMEDATALEN];

	/* Compression settings serialized for workers */
	int n_segmentby_columns;
	int n_orderby_columns;

	/* Latch for coordinator to wait on workers */
	Latch *coordinator_latch;
} CompressionWorkQueue;

/*
 * Per-worker state for parallel compression.
 * Each worker has its own instance of this structure.
 */
typedef struct CompressionWorkerState
{
	int worker_id;
	dsm_segment *segment;
	CompressionWorkQueue *queue;
	int64 segments_processed;
	int64 rows_compressed;
	bool error_occurred;
	char error_message[256];
} CompressionWorkerState;

/*
 * Result of parallel compression operation.
 */
typedef struct ParallelCompressionResult
{
	int64 rowcnt_pre_compression;
	int64 rowcnt_post_compression;
	int64 rowcnt_frozen;
	int workers_used;
	bool success;
	char error_message[256];
} ParallelCompressionResult;

/* Function declarations */

/*
 * Check if parallel compression should be used for the given chunk.
 * Returns true if the chunk has enough rows and parallel compression is enabled.
 */
extern bool should_use_parallel_compression(Oid chunk_relid);

/*
 * Main entry point for parallel compression.
 * Compresses chunk using multiple background workers.
 */
extern ParallelCompressionResult tsl_compress_chunk_parallel(Oid chunk_relid, Oid compressed_relid,
															 int num_workers, int insert_options);

/*
 * Get the next segment to process from the work queue.
 * Returns -1 if no more segments are available.
 */
extern int compression_work_queue_get_next_segment(CompressionWorkQueue *queue);

/*
 * Report completion of a segment by a worker.
 */
extern void compression_work_queue_segment_complete(CompressionWorkQueue *queue);

/*
 * Report an error from a worker.
 */
extern void compression_work_queue_report_error(CompressionWorkQueue *queue, const char *message);

/*
 * Background worker entry point for compression workers.
 */
extern Datum compression_worker_main(PG_FUNCTION_ARGS);

/*
 * Initialize shared memory for parallel compression.
 * Should be called during extension initialization.
 */
extern void compression_parallel_shmem_init(void);

/*
 * Request shared memory space for parallel compression.
 * Called during shared memory size calculation.
 */
extern Size compression_parallel_shmem_size(void);
