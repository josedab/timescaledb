/*
 * This file and its contents are licensed under the Apache License 2.0.
 * Please see the included NOTICE for copyright information and
 * LICENSE-APACHE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <access/heapam.h>
#include <utils/memutils.h>

/*
 * Memory context utilities for batch processing with periodic resets.
 *
 * These utilities implement per-batch memory context reset patterns
 * to bound memory usage at O(1) instead of O(n) during batch operations.
 */

/*
 * FOREACH_TUPLE_WITH_RESET
 *
 * A macro to process tuples from a table scan with periodic memory context
 * reset. This prevents memory bloat during large batch operations by
 * periodically resetting the memory context after processing a batch of tuples.
 *
 * Parameters:
 *   tuple      - Variable name for the HeapTuple
 *   scan       - TableScanDesc for the scan
 *   batch_size - Number of tuples to process before resetting memory
 *   body       - Code block to execute for each tuple
 *
 * Usage example:
 *   FOREACH_TUPLE_WITH_RESET(tuple, scan, 1000, {
 *       process_tuple(tuple);
 *   });
 */
#define FOREACH_TUPLE_WITH_RESET(tuple, scan, batch_size, body) \
	do { \
		MemoryContext _batch_ctx = AllocSetContextCreate( \
			CurrentMemoryContext, \
			"TupleProcessing", \
			ALLOCSET_DEFAULT_SIZES \
		); \
		MemoryContext _old_ctx = CurrentMemoryContext; \
		int _count = 0; \
		HeapTuple tuple; \
		\
		while ((tuple = heap_getnext(scan, ForwardScanDirection)) != NULL) { \
			MemoryContextSwitchTo(_batch_ctx); \
			body \
			MemoryContextSwitchTo(_old_ctx); \
			if (++_count >= batch_size) { \
				MemoryContextReset(_batch_ctx); \
				_count = 0; \
			} \
		} \
		MemoryContextDelete(_batch_ctx); \
	} while (0)

/*
 * FOREACH_SLOT_WITH_RESET
 *
 * Similar to FOREACH_TUPLE_WITH_RESET but for TupleTableSlot-based scans.
 *
 * Parameters:
 *   slot       - TupleTableSlot pointer
 *   scan       - TableScanDesc for the scan
 *   batch_size - Number of tuples to process before resetting memory
 *   body       - Code block to execute for each slot
 *
 * Usage example:
 *   TupleTableSlot *slot = table_slot_create(rel, NULL);
 *   FOREACH_SLOT_WITH_RESET(slot, scan, 1000, {
 *       process_slot(slot);
 *   });
 */
#define FOREACH_SLOT_WITH_RESET(slot, scan, batch_size, body) \
	do { \
		MemoryContext _batch_ctx = AllocSetContextCreate( \
			CurrentMemoryContext, \
			"SlotProcessing", \
			ALLOCSET_DEFAULT_SIZES \
		); \
		MemoryContext _old_ctx = CurrentMemoryContext; \
		int _count = 0; \
		\
		while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) { \
			MemoryContextSwitchTo(_batch_ctx); \
			body \
			MemoryContextSwitchTo(_old_ctx); \
			if (++_count >= batch_size) { \
				MemoryContextReset(_batch_ctx); \
				_count = 0; \
			} \
		} \
		MemoryContextDelete(_batch_ctx); \
	} while (0)

/*
 * BatchMemoryContext
 *
 * A helper structure for managing batch memory contexts manually.
 * Use this when you need more control over the memory context lifecycle
 * than the macros provide.
 */
typedef struct BatchMemoryContext
{
	MemoryContext batch_ctx;
	MemoryContext old_ctx;
	int count;
	int batch_size;
} BatchMemoryContext;

/*
 * Initialize a batch memory context for manual batch processing.
 */
static inline void
batch_memory_context_init(BatchMemoryContext *bmc, int batch_size, const char *name)
{
	bmc->batch_ctx = AllocSetContextCreate(
		CurrentMemoryContext,
		name,
		ALLOCSET_DEFAULT_SIZES
	);
	bmc->old_ctx = CurrentMemoryContext;
	bmc->count = 0;
	bmc->batch_size = batch_size;
}

/*
 * Switch to the batch memory context before processing an item.
 */
static inline void
batch_memory_context_begin_item(BatchMemoryContext *bmc)
{
	MemoryContextSwitchTo(bmc->batch_ctx);
}

/*
 * End processing of an item and reset if batch is full.
 * Returns true if a reset occurred.
 */
static inline bool
batch_memory_context_end_item(BatchMemoryContext *bmc)
{
	bool reset_occurred = false;

	MemoryContextSwitchTo(bmc->old_ctx);

	if (++bmc->count >= bmc->batch_size)
	{
		MemoryContextReset(bmc->batch_ctx);
		bmc->count = 0;
		reset_occurred = true;
	}

	return reset_occurred;
}

/*
 * Clean up the batch memory context.
 */
static inline void
batch_memory_context_finish(BatchMemoryContext *bmc)
{
	MemoryContextSwitchTo(bmc->old_ctx);
	MemoryContextDelete(bmc->batch_ctx);
	bmc->batch_ctx = NULL;
}
