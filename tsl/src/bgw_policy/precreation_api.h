/*
 * This file and its contents are licensed under the Timescale License.
 * Please see the included NOTICE for copyright information and
 * LICENSE-TIMESCALE for a copy of the license.
 */
#pragma once

#include <postgres.h>
#include <utils/jsonb.h>
#include <utils/timestamp.h>

/* Policy proc and check function names */
#define POLICY_PRECREATION_PROC_NAME "policy_chunk_precreation"
#define POLICY_PRECREATION_CHECK_NAME "policy_chunk_precreation_check"

/* Configuration keys for chunk precreation policy */
#define POL_PRECREATION_CONF_KEY_BUFFER_COUNT "buffer_count"

/* User-facing API functions */
extern Datum policy_chunk_precreation_add(PG_FUNCTION_ARGS);
extern Datum policy_chunk_precreation_remove(PG_FUNCTION_ARGS);

/* Job execution and check functions */
extern Datum policy_chunk_precreation_proc(PG_FUNCTION_ARGS);
extern Datum policy_chunk_precreation_check(PG_FUNCTION_ARGS);

/* Internal functions for use by other modules */
extern int32 policy_chunk_precreation_get_buffer_count(const Jsonb *config);
extern bool policy_chunk_precreation_execute(int32 job_id, Jsonb *config);

/* Internal add/remove functions */
extern Datum policy_chunk_precreation_add_internal(Oid user_rel_oid, int32 buffer_count,
												   Interval *default_schedule_interval,
												   bool user_defined_schedule_interval,
												   bool if_not_exists, bool fixed_schedule,
												   TimestampTz initial_start, const char *timezone);
extern bool policy_chunk_precreation_remove_internal(Oid user_rel_oid, bool if_exists);
