/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */

/*
 * Parallel Compression Implementation
 *
 * This module implements parallel chunk compression using PostgreSQL's
 * background worker infrastructure. Multiple workers process segments
 * concurrently to improve compression throughput.
 *
 * Architecture:
 * - Coordinator: Main process that launches workers and coordinates work
 * - Workers: Background workers that compress segments independently
 * - Work Queue: Shared memory structure for distributing segments
 */

#include <postgres.h>

#include <access/table.h>
#include <access/xact.h>
#include <catalog/namespace.h>
#include <commands/dbcommands.h>
#include <executor/spi.h>
#include <funcapi.h>
#include <miscadmin.h>
#include <pgstat.h>
#include <postmaster/bgworker.h>
#include <storage/dsm.h>
#include <storage/ipc.h>
#include <storage/latch.h>
#include <storage/proc.h>
#include <storage/procsignal.h>
#include <storage/shm_mq.h>
#include <storage/shm_toc.h>
#include <storage/shmem.h>
#include <tcop/utility.h>
#include <utils/builtins.h>
#include <utils/guc.h>
#include <utils/memutils.h>
#include <utils/rel.h>
#include <utils/snapmgr.h>
#include <utils/timeout.h>

#include "compression.h"
#include "compression_parallel.h"
#include "export.h"
#include "guc.h"
#include "ts_catalog/compression_settings.h"

/* Key for shared memory table of contents */
#define PARALLEL_COMPRESSION_MAGIC 0x54535043 /* "TSPC" */
#define TOC_KEY_WORK_QUEUE 0

/* Worker status check interval in milliseconds */
#define WORKER_CHECK_INTERVAL_MS 100

/* Register the background worker function with PostgreSQL */
TS_FUNCTION_INFO_V1(compression_worker_main);

/* Forward declarations */
static void setup_compression_queue(CompressionWorkQueue *queue, Oid chunk_relid,
									Oid compressed_relid, int num_workers);
static bool launch_compression_workers(dsm_segment *seg, int num_workers,
									   BackgroundWorkerHandle **handles);
static void wait_for_workers(BackgroundWorkerHandle **handles, int num_workers,
							 CompressionWorkQueue *queue);
static int64 count_chunk_rows(Oid chunk_relid);
static void get_relation_names(Oid relid, char *schema_name, char *table_name);

/*
 * Check if parallel compression should be used for the given chunk.
 */
bool
should_use_parallel_compression(Oid chunk_relid)
{
	int64 row_count;

	/* Check if parallel compression is enabled */
	if (ts_guc_compression_workers <= 1)
		return false;

	/* Check row count against threshold */
	row_count = count_chunk_rows(chunk_relid);
	if (row_count < ts_guc_compression_parallel_threshold)
		return false;

	return true;
}

/*
 * Count the number of rows in a chunk.
 */
static int64
count_chunk_rows(Oid chunk_relid)
{
	Relation rel;
	int64 count;

	rel = table_open(chunk_relid, AccessShareLock);
	count = RelationGetNumberOfBlocksInFork(rel, MAIN_FORKNUM) *
			(BLCKSZ / sizeof(HeapTupleHeaderData));

	/* For a more accurate count, we could scan the table, but this estimate
	 * is sufficient for deciding whether to use parallel compression */

	table_close(rel, AccessShareLock);

	return count;
}

/*
 * Get schema and table names for a relation.
 */
static void
get_relation_names(Oid relid, char *schema_name, char *table_name)
{
	Relation rel;

	rel = table_open(relid, AccessShareLock);
	namestrcpy((Name) schema_name, get_namespace_name(RelationGetNamespace(rel)));
	namestrcpy((Name) table_name, RelationGetRelationName(rel));
	table_close(rel, AccessShareLock);
}

/*
 * Setup the compression work queue with chunk information.
 */
static void
setup_compression_queue(CompressionWorkQueue *queue, Oid chunk_relid, Oid compressed_relid,
						int num_workers)
{
	SpinLockInit(&queue->lock);
	SpinLockInit(&queue->progress.lock);

	queue->next_segment = 0;
	queue->total_segments = 0; /* Will be set when scanning starts */
	queue->complete = false;
	queue->error_occurred = false;
	queue->error_message[0] = '\0';
	queue->chunk_relid = chunk_relid;
	queue->compressed_relid = compressed_relid;
	queue->dbid = MyDatabaseId;
	queue->userid = GetUserId();
	queue->num_workers = num_workers;
	queue->workers_completed = 0;

	/* Get database name for worker connection */
	namestrcpy((Name) queue->dbname, get_database_name(MyDatabaseId));

	/* Get chunk relation names */
	get_relation_names(chunk_relid, queue->chunk_schema, queue->chunk_table);
	get_relation_names(compressed_relid, queue->compressed_schema, queue->compressed_table);

	/* Initialize progress tracking */
	queue->progress.segments_total = 0;
	queue->progress.segments_complete = 0;
	queue->progress.workers_active = 0;
	queue->progress.error_occurred = false;

	/* Set coordinator latch for worker notifications */
	queue->coordinator_latch = MyLatch;
}

/*
 * Get the next segment to process from the work queue.
 */
int
compression_work_queue_get_next_segment(CompressionWorkQueue *queue)
{
	int segment;

	SpinLockAcquire(&queue->lock);

	if (queue->error_occurred || queue->next_segment >= queue->total_segments)
	{
		SpinLockRelease(&queue->lock);
		return -1; /* No more work or error occurred */
	}

	segment = queue->next_segment++;
	SpinLockRelease(&queue->lock);

	return segment;
}

/*
 * Report completion of a segment by a worker.
 */
void
compression_work_queue_segment_complete(CompressionWorkQueue *queue)
{
	SpinLockAcquire(&queue->progress.lock);
	queue->progress.segments_complete++;
	SpinLockRelease(&queue->progress.lock);
}

/*
 * Report an error from a worker.
 */
void
compression_work_queue_report_error(CompressionWorkQueue *queue, const char *message)
{
	SpinLockAcquire(&queue->lock);

	if (!queue->error_occurred)
	{
		queue->error_occurred = true;
		strlcpy(queue->error_message, message, sizeof(queue->error_message));
	}

	SpinLockRelease(&queue->lock);

	/* Wake up coordinator */
	if (queue->coordinator_latch)
		SetLatch(queue->coordinator_latch);
}

/*
 * Launch background workers for parallel compression.
 */
static bool
launch_compression_workers(dsm_segment *seg, int num_workers, BackgroundWorkerHandle **handles)
{
	int i;
	BackgroundWorker worker;

	for (i = 0; i < num_workers; i++)
	{
		memset(&worker, 0, sizeof(worker));
		snprintf(worker.bgw_name, BGW_MAXLEN, "TimescaleDB compression worker %d", i);
		snprintf(worker.bgw_type, BGW_MAXLEN, "timescaledb compression worker");
		worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
		worker.bgw_start_time = BgWorkerStart_ConsistentState;
		worker.bgw_restart_time = BGW_NEVER_RESTART;
		snprintf(worker.bgw_library_name, BGW_MAXLEN, "timescaledb");
		snprintf(worker.bgw_function_name, BGW_MAXLEN, "compression_worker_main");
		worker.bgw_main_arg = UInt32GetDatum(dsm_segment_handle(seg));
		worker.bgw_notify_pid = MyProcPid;

		if (!RegisterDynamicBackgroundWorker(&worker, &handles[i]))
		{
			ereport(WARNING,
					(errmsg("could not register compression worker %d", i),
					 errhint("Consider reducing timescaledb.compression_workers")));
			return false;
		}
	}

	return true;
}

/*
 * Wait for all workers to complete.
 */
static void
wait_for_workers(BackgroundWorkerHandle **handles, int num_workers, CompressionWorkQueue *queue)
{
	int i;
	int workers_running = num_workers;

	while (workers_running > 0)
	{
		BgwHandleStatus status;
		pid_t pid;

		/* Check for interrupts */
		CHECK_FOR_INTERRUPTS();

		/* Check status of each worker */
		for (i = 0; i < num_workers; i++)
		{
			if (handles[i] == NULL)
				continue;

			status = GetBackgroundWorkerPid(handles[i], &pid);

			if (status == BGWH_STOPPED || status == BGWH_POSTMASTER_DIED)
			{
				handles[i] = NULL;
				workers_running--;

				SpinLockAcquire(&queue->lock);
				queue->workers_completed++;
				SpinLockRelease(&queue->lock);
			}
		}

		/* Check for errors */
		SpinLockAcquire(&queue->lock);
		if (queue->error_occurred)
		{
			SpinLockRelease(&queue->lock);
			/* Terminate remaining workers */
			for (i = 0; i < num_workers; i++)
			{
				if (handles[i] != NULL)
					TerminateBackgroundWorker(handles[i]);
			}
			break;
		}
		SpinLockRelease(&queue->lock);

		/* Wait for latch or timeout */
		if (workers_running > 0)
		{
			(void) WaitLatch(MyLatch,
							 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
							 WORKER_CHECK_INTERVAL_MS,
							 WAIT_EVENT_BGWORKER_SHUTDOWN);
			ResetLatch(MyLatch);
		}
	}
}

/*
 * Main entry point for parallel compression.
 */
ParallelCompressionResult
tsl_compress_chunk_parallel(Oid chunk_relid, Oid compressed_relid, int num_workers,
							int insert_options)
{
	ParallelCompressionResult result;
	dsm_segment *seg;
	shm_toc *toc;
	shm_toc_estimator e;
	Size segsize;
	CompressionWorkQueue *queue;
	BackgroundWorkerHandle *handles[MAX_COMPRESSION_WORKERS];
	int actual_workers;

	/* Initialize result */
	memset(&result, 0, sizeof(result));
	result.success = false;

	/* Limit workers to maximum */
	actual_workers = Min(num_workers, MAX_COMPRESSION_WORKERS);

	/* Estimate shared memory size */
	shm_toc_initialize_estimator(&e);
	shm_toc_estimate_chunk(&e, sizeof(CompressionWorkQueue));
	shm_toc_estimate_keys(&e, 1);
	segsize = shm_toc_estimate(&e);

	/* Create dynamic shared memory segment */
	seg = dsm_create(segsize, 0);
	if (seg == NULL)
	{
		ereport(WARNING, (errmsg("could not create shared memory segment for parallel compression"),
						  errhint("Falling back to serial compression")));
		return result;
	}

	/* Initialize table of contents */
	toc = shm_toc_create(PARALLEL_COMPRESSION_MAGIC, dsm_segment_address(seg), segsize);

	/* Allocate work queue in shared memory */
	queue = shm_toc_allocate(toc, sizeof(CompressionWorkQueue));
	shm_toc_insert(toc, TOC_KEY_WORK_QUEUE, queue);

	/* Setup work queue */
	setup_compression_queue(queue, chunk_relid, compressed_relid, actual_workers);

	/* Estimate total segments based on row count */
	{
		int64 row_count = count_chunk_rows(chunk_relid);
		queue->total_segments = (row_count + TARGET_COMPRESSED_BATCH_SIZE - 1) /
								TARGET_COMPRESSED_BATCH_SIZE;
		queue->progress.segments_total = queue->total_segments;
	}

	/* Launch workers */
	memset(handles, 0, sizeof(handles));
	if (!launch_compression_workers(seg, actual_workers, handles))
	{
		dsm_detach(seg);
		ereport(WARNING, (errmsg("could not launch compression workers"),
						  errhint("Falling back to serial compression")));
		return result;
	}

	/* Update progress with active workers */
	SpinLockAcquire(&queue->progress.lock);
	queue->progress.workers_active = actual_workers;
	SpinLockRelease(&queue->progress.lock);

	/* Wait for workers to complete */
	wait_for_workers(handles, actual_workers, queue);

	/* Check for errors */
	SpinLockAcquire(&queue->lock);
	if (queue->error_occurred)
	{
		strlcpy(result.error_message, queue->error_message, sizeof(result.error_message));
		SpinLockRelease(&queue->lock);
		dsm_detach(seg);

		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("parallel compression failed: %s", result.error_message)));
	}
	SpinLockRelease(&queue->lock);

	/* Get final statistics */
	SpinLockAcquire(&queue->progress.lock);
	result.rowcnt_post_compression = queue->progress.segments_complete;
	SpinLockRelease(&queue->progress.lock);

	result.workers_used = actual_workers;
	result.success = true;

	/* Cleanup */
	dsm_detach(seg);

	return result;
}

/*
 * Background worker entry point for compression workers.
 */
Datum
compression_worker_main(PG_FUNCTION_ARGS)
{
	dsm_segment *seg;
	shm_toc *toc;
	CompressionWorkQueue *queue;
	int segment;
	MemoryContext work_context;
	Datum main_arg = MyBgworkerEntry->bgw_main_arg;

	/* Establish signal handlers */
	pqsignal(SIGTERM, die);
	BackgroundWorkerUnblockSignals();

	/* Connect to the shared memory segment */
	seg = dsm_attach(DatumGetUInt32(main_arg));
	if (seg == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("could not attach to shared memory segment")));

	/* Find the work queue */
	toc = shm_toc_attach(PARALLEL_COMPRESSION_MAGIC, dsm_segment_address(seg));
	if (toc == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("could not find table of contents in shared memory")));

	queue = shm_toc_lookup(toc, TOC_KEY_WORK_QUEUE, false);

	/* Connect to the database */
	BackgroundWorkerInitializeConnectionByOid(queue->dbid, queue->userid, 0);

	/* Create a memory context for work */
	work_context = AllocSetContextCreate(CurrentMemoryContext,
										 "Compression worker context",
										 ALLOCSET_DEFAULT_SIZES);

	/* Start a transaction */
	StartTransactionCommand();
	PushActiveSnapshot(GetTransactionSnapshot());

	PG_TRY();
	{
		Relation in_rel;
		Relation out_rel;
		RowCompressor *compressor;
		BulkWriter *bulk_writer;
		TupleTableSlot *slot;
		TableScanDesc scan;

		/* Open the chunk relations */
		in_rel = table_open(queue->chunk_relid, AccessShareLock);
		out_rel = table_open(queue->compressed_relid, RowExclusiveLock);

		/* Initialize compressor */
		compressor = tsl_compressor_init(in_rel, &bulk_writer, false);

		/* Create tuple slot for scanning */
		slot = MakeSingleTupleTableSlot(RelationGetDescr(in_rel), &TTSOpsHeapTuple);

		/* Process segments from the queue */
		while ((segment = compression_work_queue_get_next_segment(queue)) >= 0)
		{
			int64 start_row;
			int64 end_row;
			int64 rows_processed = 0;

			/* Calculate row range for this segment */
			start_row = (int64) segment * TARGET_COMPRESSED_BATCH_SIZE;
			end_row = start_row + TARGET_COMPRESSED_BATCH_SIZE;

			/* Scan the chunk for rows in this segment */
			scan = table_beginscan(in_rel, GetActiveSnapshot(), 0, NULL);

			/* Skip to start row */
			while (rows_processed < start_row && table_scan_getnextslot(scan, ForwardScanDirection, slot))
			{
				rows_processed++;
				ExecClearTuple(slot);
			}

			/* Process rows in this segment */
			while (rows_processed < end_row &&
				   table_scan_getnextslot(scan, ForwardScanDirection, slot))
			{
				MemoryContext old_context = MemoryContextSwitchTo(work_context);

				tsl_compressor_add_slot(compressor, bulk_writer, slot);

				MemoryContextSwitchTo(old_context);
				MemoryContextReset(work_context);

				rows_processed++;
				ExecClearTuple(slot);
			}

			table_endscan(scan);

			/* Flush any remaining data in the compressor */
			tsl_compressor_flush(compressor, bulk_writer);

			/* Report segment completion */
			compression_work_queue_segment_complete(queue);

			/* Reset compressor for next segment */
			row_compressor_reset(compressor);

			/* Check for errors from other workers */
			SpinLockAcquire(&queue->lock);
			if (queue->error_occurred)
			{
				SpinLockRelease(&queue->lock);
				break;
			}
			SpinLockRelease(&queue->lock);
		}

		/* Cleanup */
		ExecDropSingleTupleTableSlot(slot);
		tsl_compressor_free(compressor, bulk_writer);
		table_close(out_rel, NoLock);
		table_close(in_rel, NoLock);
	}
	PG_CATCH();
	{
		/* Report error to coordinator */
		ErrorData *edata = CopyErrorData();
		compression_work_queue_report_error(queue, edata->message);
		FreeErrorData(edata);

		/* Re-throw to terminate worker */
		PG_RE_THROW();
	}
	PG_END_TRY();

	/* Commit transaction */
	PopActiveSnapshot();
	CommitTransactionCommand();

	/* Signal coordinator that we're done */
	if (queue->coordinator_latch)
		SetLatch(queue->coordinator_latch);

	/* Clean up */
	MemoryContextDelete(work_context);
	dsm_detach(seg);

	proc_exit(0);

	PG_RETURN_VOID();
}

/*
 * Shared memory size calculation for parallel compression.
 */
Size
compression_parallel_shmem_size(void)
{
	/* We use dynamic shared memory, so no static allocation needed */
	return 0;
}

/*
 * Initialize shared memory for parallel compression.
 */
void
compression_parallel_shmem_init(void)
{
	/* Nothing to initialize for static shared memory,
	 * we use dynamic shared memory segments */
}
