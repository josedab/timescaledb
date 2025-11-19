/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */

#include <postgres.h>
#include <access/xact.h>
#include <fmgr.h>
#include <miscadmin.h>
#include <utils/builtins.h>
#include <utils/lsyscache.h>
#include <utils/snapmgr.h>

#include "precreation_api.h"

#include "bgw/job.h"
#include "bgw/job_stat.h"
#include "bgw/timer.h"
#include "bgw_policy/job.h"
#include "bgw_policy/job_api.h"
#include "bgw_policy/policies_v2.h"
#include "bgw_policy/policy_config.h"
#include "chunk.h"
#include "dimension.h"
#include "dimension_slice.h"
#include "errors.h"
#include "guc.h"
#include "hypercube.h"
#include "hypertable.h"
#include "hypertable_cache.h"
#include "jsonb_utils.h"
#include "policy_utils.h"
#include "utils.h"

/* Default max runtime is unlimited for chunk precreation */
#define DEFAULT_MAX_RUNTIME                                                                        \
	DatumGetIntervalP(DirectFunctionCall3(interval_in, CStringGetDatum("0"), InvalidOid, -1))

/* Default retry period for chunk precreation jobs is 5 minutes */
#define DEFAULT_RETRY_PERIOD                                                                       \
	DatumGetIntervalP(DirectFunctionCall3(interval_in, CStringGetDatum("5 min"), InvalidOid, -1))

/* Default schedule interval for chunk precreation is 1 hour */
#define DEFAULT_PRECREATION_SCHEDULE_INTERVAL                                                      \
	DatumGetIntervalP(DirectFunctionCall3(interval_in, CStringGetDatum("1 hour"), InvalidOid, -1))

/* Default buffer count - number of chunks to pre-create */
#define DEFAULT_BUFFER_COUNT 4

int32
policy_chunk_precreation_get_buffer_count(const Jsonb *config)
{
	bool found;
	int32 buffer_count =
		ts_jsonb_get_int32_field(config, POL_PRECREATION_CONF_KEY_BUFFER_COUNT, &found);

	if (!found)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("could not find %s in config for job", POL_PRECREATION_CONF_KEY_BUFFER_COUNT)));

	return buffer_count;
}

/*
 * Get the latest (most recent) chunk's end time for the time dimension
 */
static int64
get_latest_chunk_end(const Hypertable *ht)
{
	const Dimension *time_dim = hyperspace_get_open_dimension(ht->space, 0);
	if (!time_dim)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("hypertable must have an open (time) dimension")));

	/* Get the latest slice for this dimension */
	DimensionSlice *latest_slice = ts_dimension_slice_nth_latest_slice(time_dim->fd.id, 1);

	if (latest_slice == NULL)
	{
		/* No chunks exist yet, return current time as starting point */
		if (IS_TIMESTAMP_TYPE(ts_dimension_get_partition_type(time_dim)))
		{
			return ts_timer_get_current_timestamp();
		}
		else
		{
			/* For integer time, we need the current "now" value */
			Oid now_func = ts_get_integer_now_func(time_dim, false);
			if (OidIsValid(now_func))
			{
				return ts_time_value_to_internal(OidFunctionCall0(now_func),
												 ts_dimension_get_partition_type(time_dim));
			}
			return 0;
		}
	}

	return latest_slice->fd.range_end;
}

/*
 * Count existing chunks that are "empty" (future chunks beyond the latest data)
 * For simplicity, we count chunks whose start time is >= latest_end
 */
static int
count_future_chunks(const Hypertable *ht, int64 current_time)
{
	const Dimension *time_dim = hyperspace_get_open_dimension(ht->space, 0);
	if (!time_dim)
		return 0;

	/* Scan for dimension slices that start at or after current_time */
	DimensionVec *slices =
		ts_dimension_slice_scan_range_limit(time_dim->fd.id,
											BTGreaterEqualStrategyNumber,
											current_time,
											InvalidStrategy,
											0,
											0,
											NULL);

	return slices ? slices->num_slices : 0;
}

/*
 * Create a chunk for a specific time range.
 * This creates the chunk with the appropriate dimension slices.
 */
static Chunk *
create_chunk_for_time_range(const Hypertable *ht, int64 range_start, int64 range_end)
{
	const Hyperspace *hs = ht->space;
	int num_dims = hs->num_dimensions;
	Hypercube *hc;
	Chunk *chunk;
	bool created = false;

	/* Allocate hypercube with the right number of dimensions */
	hc = ts_hypercube_alloc(num_dims);

	/* Add the time dimension slice */
	const Dimension *time_dim = hyperspace_get_open_dimension(hs, 0);
	ts_hypercube_add_slice_from_range(hc, time_dim->fd.id, range_start, range_end);

	/* For space-partitioned hypertables, we need to create chunks for each partition */
	if (num_dims > 1)
	{
		/* For simplicity in this implementation, we'll create a chunk for the first partition
		 * A more complete implementation would iterate through all partitions */
		for (int i = 1; i < num_dims; i++)
		{
			const Dimension *dim = &hs->dimensions[i];
			if (dim->type == DIMENSION_TYPE_CLOSED)
			{
				/* Use the first partition (0 to partition_interval) */
				int64 partition_end = dim->fd.num_slices > 0 ?
					DIMENSION_SLICE_CLOSED_MAX / dim->fd.num_slices : DIMENSION_SLICE_CLOSED_MAX;
				ts_hypercube_add_slice_from_range(hc, dim->fd.id, 0, partition_end);
			}
		}
	}

	/* Create the chunk using the hypercube */
	chunk = ts_chunk_find_or_create_without_cuts(ht,
												 hc,
												 NameStr(ht->fd.associated_schema_name),
												 NameStr(ht->fd.associated_table_prefix),
												 InvalidOid,
												 &created);

	if (created)
	{
		elog(LOG,
			 "pre-created chunk %s for hypertable %s, range [" INT64_FORMAT ", " INT64_FORMAT ")",
			 get_rel_name(chunk->table_id),
			 get_rel_name(ht->main_table_relid),
			 range_start,
			 range_end);
	}

	ts_hypercube_free(hc);

	return chunk;
}

/*
 * Execute the chunk precreation policy job.
 * This creates chunks ahead of time to avoid latency spikes during insertion.
 */
bool
policy_chunk_precreation_execute(int32 job_id, Jsonb *config)
{
	int32 hypertable_id = policy_config_get_hypertable_id(config);
	int32 buffer_count = policy_chunk_precreation_get_buffer_count(config);
	Cache *hcache;
	Hypertable *ht;
	const Dimension *time_dim;
	int64 chunk_interval;
	int64 latest_end;
	int64 current_time;
	int existing_future_count;
	int chunks_to_create;

	/* Get the hypertable */
	hcache = ts_hypertable_cache_pin();
	ht = ts_hypertable_cache_get_entry_by_id(hcache, hypertable_id);

	if (!ht)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("hypertable with id %d not found", hypertable_id)));
	}

	/* Get the time dimension and its interval */
	time_dim = hyperspace_get_open_dimension(ht->space, 0);
	if (!time_dim)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("hypertable must have an open (time) dimension")));
	}

	chunk_interval = time_dim->fd.interval_length;

	/* Get current time */
	if (IS_TIMESTAMP_TYPE(ts_dimension_get_partition_type(time_dim)))
	{
		current_time = ts_timer_get_current_timestamp();
	}
	else
	{
		Oid now_func = ts_get_integer_now_func(time_dim, false);
		if (OidIsValid(now_func))
		{
			current_time = ts_time_value_to_internal(OidFunctionCall0(now_func),
													 ts_dimension_get_partition_type(time_dim));
		}
		else
		{
			ts_cache_release(&hcache);
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("integer time dimension requires a now function")));
		}
	}

	/* Get the latest chunk's end time */
	latest_end = get_latest_chunk_end(ht);

	/* Use whichever is later: current time or latest chunk end */
	if (latest_end < current_time)
		latest_end = current_time;

	/* Count existing future chunks */
	existing_future_count = count_future_chunks(ht, current_time);

	/* Calculate how many chunks we need to create */
	chunks_to_create = buffer_count - existing_future_count;

	elog(DEBUG1,
		 "chunk precreation: buffer_count=%d, existing_future=%d, to_create=%d",
		 buffer_count,
		 existing_future_count,
		 chunks_to_create);

	/* Create chunks as needed */
	for (int i = 0; i < chunks_to_create; i++)
	{
		int64 range_start = latest_end + (i * chunk_interval);
		int64 range_end = range_start + chunk_interval;

		create_chunk_for_time_range(ht, range_start, range_end);
	}

	ts_cache_release(&hcache);

	return true;
}

/*
 * The policy_chunk_precreation_proc function is called by the background worker
 * to execute the chunk precreation job.
 */
Datum
policy_chunk_precreation_proc(PG_FUNCTION_ARGS)
{
	if (PG_NARGS() != 2 || PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_VOID();

	ts_feature_flag_check(FEATURE_POLICY);
	TS_PREVENT_FUNC_IF_READ_ONLY();

	policy_chunk_precreation_execute(PG_GETARG_INT32(0), PG_GETARG_JSONB_P(1));

	PG_RETURN_VOID();
}

/*
 * Validate the configuration for a chunk precreation policy.
 */
Datum
policy_chunk_precreation_check(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0))
	{
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("config must not be NULL")));
	}

	Jsonb *config = PG_GETARG_JSONB_P(0);

	/* Validate hypertable_id */
	int32 hypertable_id = policy_config_get_hypertable_id(config);
	Cache *hcache = ts_hypertable_cache_pin();
	Hypertable *ht = ts_hypertable_cache_get_entry_by_id(hcache, hypertable_id);

	if (!ht)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("hypertable with id %d not found", hypertable_id)));
	}

	/* Validate buffer_count */
	int32 buffer_count = policy_chunk_precreation_get_buffer_count(config);
	if (buffer_count <= 0)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("buffer_count must be greater than 0")));
	}

	ts_cache_release(&hcache);

	PG_RETURN_VOID();
}

/*
 * Validate that the hypertable is suitable for chunk precreation.
 */
static Hypertable *
validate_precreation_hypertable(Cache *hcache, Oid user_htoid)
{
	Hypertable *ht = ts_hypertable_cache_get_entry(hcache, user_htoid, true /* missing_ok */);

	if (ht == NULL)
	{
		ts_cache_release(&hcache);
		const char *relname = get_rel_name(user_htoid);
		if (relname)
			ereport(ERROR,
					(errcode(ERRCODE_TS_HYPERTABLE_NOT_EXIST),
					 errmsg("\"%s\" is not a hypertable", relname)));
		else
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("object with id \"%u\" not found", user_htoid)));
	}

	/* Check that the hypertable has a time dimension */
	const Dimension *dim = hyperspace_get_open_dimension(ht->space, 0);
	if (!dim)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("hypertable \"%s\" must have an open (time) dimension for chunk precreation",
						get_rel_name(user_htoid))));
	}

	return ht;
}

/*
 * Add a chunk precreation policy to a hypertable.
 */
Datum
policy_chunk_precreation_add_internal(Oid user_rel_oid, int32 buffer_count,
									  Interval *default_schedule_interval,
									  bool user_defined_schedule_interval, bool if_not_exists,
									  bool fixed_schedule, TimestampTz initial_start,
									  const char *timezone)
{
	NameData application_name;
	NameData proc_name, proc_schema, check_schema, check_name, owner;
	int32 job_id;
	Hypertable *hypertable;
	Cache *hcache;
	Oid owner_id;

	hcache = ts_hypertable_cache_pin();
	hypertable = validate_precreation_hypertable(hcache, user_rel_oid);

	owner_id = ts_hypertable_permissions_check(user_rel_oid, GetUserId());
	ts_bgw_job_validate_job_owner(owner_id);

	/* Make sure that an existing policy doesn't exist on this hypertable */
	List *jobs = ts_bgw_job_find_by_proc_and_hypertable_id(POLICY_PRECREATION_PROC_NAME,
														   FUNCTIONS_SCHEMA_NAME,
														   hypertable->fd.id);

	if (jobs != NIL)
	{
		if (!if_not_exists)
		{
			ts_cache_release(&hcache);
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("chunk precreation policy already exists for hypertable \"%s\"",
							get_rel_name(user_rel_oid)),
					 errhint("Set option \"if_not_exists\" to true to avoid error.")));
		}

		Assert(list_length(jobs) == 1);
		BgwJob *existing = linitial(jobs);

		/* Check if the buffer_count is the same */
		bool found;
		int32 existing_buffer_count =
			ts_jsonb_get_int32_field(existing->fd.config, POL_PRECREATION_CONF_KEY_BUFFER_COUNT, &found);

		if (found && existing_buffer_count == buffer_count)
		{
			ts_cache_release(&hcache);
			ereport(NOTICE,
					(errmsg("chunk precreation policy already exists for hypertable \"%s\", skipping",
							get_rel_name(user_rel_oid))));
			PG_RETURN_INT32(-1);
		}
		else
		{
			ts_cache_release(&hcache);
			ereport(WARNING,
					(errmsg("chunk precreation policy already exists for hypertable \"%s\"",
							get_rel_name(user_rel_oid)),
					 errdetail("A policy already exists with different arguments."),
					 errhint("Remove the existing policy before adding a new one.")));
			PG_RETURN_INT32(-1);
		}
	}

	/* Validate buffer_count */
	if (buffer_count <= 0)
	{
		ts_cache_release(&hcache);
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("buffer_count must be greater than 0")));
	}

	/* Use default schedule interval if not specified */
	if (!user_defined_schedule_interval)
	{
		default_schedule_interval = DEFAULT_PRECREATION_SCHEDULE_INTERVAL;
	}

	/* Insert a new job into jobs table */
	namestrcpy(&application_name, "Chunk Precreation Policy");
	namestrcpy(&proc_name, POLICY_PRECREATION_PROC_NAME);
	namestrcpy(&proc_schema, FUNCTIONS_SCHEMA_NAME);
	namestrcpy(&check_name, POLICY_PRECREATION_CHECK_NAME);
	namestrcpy(&check_schema, FUNCTIONS_SCHEMA_NAME);
	namestrcpy(&owner, GetUserNameFromId(owner_id, false));

	/* Build the configuration JSONB */
	JsonbParseState *parse_state = NULL;

	pushJsonbValue(&parse_state, WJB_BEGIN_OBJECT, NULL);
	ts_jsonb_add_int32(parse_state, POLICY_CONFIG_KEY_HYPERTABLE_ID, hypertable->fd.id);
	ts_jsonb_add_int32(parse_state, POL_PRECREATION_CONF_KEY_BUFFER_COUNT, buffer_count);

	JsonbValue *result = pushJsonbValue(&parse_state, WJB_END_OBJECT, NULL);
	Jsonb *config = JsonbValueToJsonb(result);

	job_id = ts_bgw_job_insert_relation(&application_name,
										default_schedule_interval,
										DEFAULT_MAX_RUNTIME,
										JOB_RETRY_UNLIMITED,
										DEFAULT_RETRY_PERIOD,
										&proc_schema,
										&proc_name,
										&check_schema,
										&check_name,
										owner_id,
										true,
										fixed_schedule,
										hypertable->fd.id,
										config,
										initial_start,
										timezone);

	if (!TIMESTAMP_NOT_FINITE(initial_start))
	{
		ts_bgw_job_stat_upsert_next_start(job_id, initial_start);
	}

	ts_cache_release(&hcache);
	PG_RETURN_INT32(job_id);
}

/*
 * User-facing function to add a chunk precreation policy.
 */
Datum
policy_chunk_precreation_add(PG_FUNCTION_ARGS)
{
	/* The function is not STRICT but we can't allow required args to be NULL */
	if (PG_ARGISNULL(0))
	{
		ts_feature_flag_check(FEATURE_POLICY);
		PG_RETURN_NULL();
	}

	Oid user_rel_oid = PG_GETARG_OID(0);
	int32 buffer_count = PG_ARGISNULL(1) ? DEFAULT_BUFFER_COUNT : PG_GETARG_INT32(1);
	bool user_defined_schedule_interval = !(PG_ARGISNULL(2));
	Interval *default_schedule_interval =
		PG_ARGISNULL(2) ? DEFAULT_PRECREATION_SCHEDULE_INTERVAL : PG_GETARG_INTERVAL_P(2);
	bool if_not_exists = PG_ARGISNULL(3) ? false : PG_GETARG_BOOL(3);
	TimestampTz initial_start = PG_ARGISNULL(4) ? DT_NOBEGIN : PG_GETARG_TIMESTAMPTZ(4);
	bool fixed_schedule = !PG_ARGISNULL(4);
	text *timezone = PG_ARGISNULL(5) ? NULL : PG_GETARG_TEXT_PP(5);
	char *valid_timezone = NULL;

	ts_feature_flag_check(FEATURE_POLICY);
	TS_PREVENT_FUNC_IF_READ_ONLY();

	/* If users pass in -infinity for initial_start, then use the current_timestamp instead */
	if (fixed_schedule)
	{
		ts_bgw_job_validate_schedule_interval(default_schedule_interval);
		if (TIMESTAMP_NOT_FINITE(initial_start))
			initial_start = ts_timer_get_current_timestamp();
	}

	if (timezone != NULL)
		valid_timezone = ts_bgw_job_validate_timezone(PG_GETARG_DATUM(5));

	return policy_chunk_precreation_add_internal(user_rel_oid,
												 buffer_count,
												 default_schedule_interval,
												 user_defined_schedule_interval,
												 if_not_exists,
												 fixed_schedule,
												 initial_start,
												 valid_timezone);
}

/*
 * Remove a chunk precreation policy from a hypertable.
 */
bool
policy_chunk_precreation_remove_internal(Oid user_rel_oid, bool if_exists)
{
	Hypertable *ht;
	Cache *hcache;

	ht = ts_hypertable_cache_get_cache_and_entry(user_rel_oid, CACHE_FLAG_MISSING_OK, &hcache);
	if (!ht)
	{
		const char *relname = get_rel_name(user_rel_oid);

		if (!relname)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("relation is not a hypertable")));
		else
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("relation \"%s\" is not a hypertable", relname)));
	}

	List *jobs = ts_bgw_job_find_by_proc_and_hypertable_id(POLICY_PRECREATION_PROC_NAME,
														   FUNCTIONS_SCHEMA_NAME,
														   ht->fd.id);

	ts_cache_release(&hcache);

	if (jobs == NIL)
	{
		if (!if_exists)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("chunk precreation policy not found for hypertable \"%s\"",
							get_rel_name(user_rel_oid))));
		else
		{
			ereport(NOTICE,
					(errmsg("chunk precreation policy not found for hypertable \"%s\", skipping",
							get_rel_name(user_rel_oid))));
			return false;
		}
	}

	ts_hypertable_permissions_check(user_rel_oid, GetUserId());

	Assert(list_length(jobs) == 1);
	BgwJob *job = linitial(jobs);

	ts_bgw_job_delete_by_id(job->fd.id);

	return true;
}

/*
 * User-facing function to remove a chunk precreation policy.
 */
Datum
policy_chunk_precreation_remove(PG_FUNCTION_ARGS)
{
	Oid user_rel_oid = PG_GETARG_OID(0);
	bool if_exists = PG_ARGISNULL(1) ? false : PG_GETARG_BOOL(1);

	ts_feature_flag_check(FEATURE_POLICY);
	TS_PREVENT_FUNC_IF_READ_ONLY();

	if (policy_chunk_precreation_remove_internal(user_rel_oid, if_exists))
		PG_RETURN_BOOL(true);
	else
		PG_RETURN_BOOL(false);
}
