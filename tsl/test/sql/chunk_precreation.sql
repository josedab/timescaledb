-- This file and its contents are licensed under the Timescale License.
-- Please see the included NOTICE for copyright information and
-- LICENSE-TIMESCALE for a copy of the license.

-- Test chunk pre-creation policy

-- Create a test hypertable with daily chunks
CREATE TABLE metrics(
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('metrics', 'time', chunk_time_interval => INTERVAL '1 day');

-- Test adding a chunk precreation policy
SELECT add_chunk_precreation_policy('metrics', buffer_count => 4) as precreation_job_id \gset

-- Verify the job was created
SELECT id, application_name, proc_name, hypertable_id
FROM _timescaledb_config.bgw_job
WHERE id = :precreation_job_id;

-- Verify the configuration
SELECT config
FROM _timescaledb_config.bgw_job
WHERE id = :precreation_job_id;

-- Count chunks before running the job
SELECT COUNT(*) as chunk_count_before FROM show_chunks('metrics');

-- Run the job to create chunks
CALL run_job(:precreation_job_id);

-- Count chunks after running the job
-- Should have buffer_count (4) chunks
SELECT COUNT(*) as chunk_count_after FROM show_chunks('metrics');

-- Verify the chunks are future chunks
SELECT chunk_name, range_start, range_end
FROM timescaledb_information.chunks
WHERE hypertable_name = 'metrics'
ORDER BY range_start;

-- Test running the job again - should not create more chunks
CALL run_job(:precreation_job_id);
SELECT COUNT(*) as chunk_count_same FROM show_chunks('metrics');

-- Test if_not_exists behavior
SELECT add_chunk_precreation_policy('metrics', buffer_count => 4, if_not_exists => true);

\set ON_ERROR_STOP 0
-- Should error without if_not_exists
SELECT add_chunk_precreation_policy('metrics', buffer_count => 4);
\set ON_ERROR_STOP 1

-- Test removing the policy
SELECT remove_chunk_precreation_policy('metrics');

-- Verify job was removed
SELECT COUNT(*) FROM _timescaledb_config.bgw_job WHERE id = :precreation_job_id;

-- Test removing when policy doesn't exist
\set ON_ERROR_STOP 0
SELECT remove_chunk_precreation_policy('metrics');
\set ON_ERROR_STOP 1

-- Test with if_exists
SELECT remove_chunk_precreation_policy('metrics', if_exists => true);

-- Test with different buffer_count
SELECT add_chunk_precreation_policy('metrics', buffer_count => 7) as new_job_id \gset

-- Verify the new configuration
SELECT config->>'buffer_count' as buffer_count
FROM _timescaledb_config.bgw_job
WHERE id = :new_job_id;

-- Clean up
SELECT remove_chunk_precreation_policy('metrics');
DROP TABLE metrics CASCADE;

-- Test with integer time dimension
CREATE TABLE metrics_int(
    time BIGINT NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('metrics_int', 'time', chunk_time_interval => 86400000000);

-- Create a now function for integer time
CREATE OR REPLACE FUNCTION metrics_int_now() RETURNS BIGINT LANGUAGE SQL STABLE AS
$$ SELECT extract(epoch from now())::BIGINT * 1000000 $$;

SELECT set_integer_now_func('metrics_int', 'metrics_int_now');

-- Add policy for integer time hypertable
SELECT add_chunk_precreation_policy('metrics_int', buffer_count => 3) as int_job_id \gset

-- Run the job
CALL run_job(:int_job_id);

-- Verify chunks were created
SELECT COUNT(*) as int_chunk_count FROM show_chunks('metrics_int');

-- Clean up
SELECT remove_chunk_precreation_policy('metrics_int');
DROP TABLE metrics_int CASCADE;
DROP FUNCTION metrics_int_now;

-- Test error cases
\set ON_ERROR_STOP 0

-- Test invalid buffer_count
CREATE TABLE test_error(time TIMESTAMPTZ NOT NULL, val INT);
SELECT create_hypertable('test_error', 'time');

-- Buffer count must be greater than 0
SELECT add_chunk_precreation_policy('test_error', buffer_count => 0);
SELECT add_chunk_precreation_policy('test_error', buffer_count => -1);

DROP TABLE test_error CASCADE;

-- Test on non-hypertable
CREATE TABLE regular_table(id INT, val INT);
SELECT add_chunk_precreation_policy('regular_table');
DROP TABLE regular_table;

\set ON_ERROR_STOP 1

-- Test with schedule_interval parameter
CREATE TABLE metrics_custom(
    time TIMESTAMPTZ NOT NULL,
    value FLOAT
);

SELECT create_hypertable('metrics_custom', 'time', chunk_time_interval => INTERVAL '1 hour');

SELECT add_chunk_precreation_policy(
    'metrics_custom',
    buffer_count => 6,
    schedule_interval => INTERVAL '30 minutes'
) as custom_job_id \gset

-- Verify the schedule interval
SELECT schedule_interval
FROM _timescaledb_config.bgw_job
WHERE id = :custom_job_id;

-- Clean up
SELECT remove_chunk_precreation_policy('metrics_custom');
DROP TABLE metrics_custom CASCADE;

-- Test with space partitioning
CREATE TABLE metrics_space(
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('metrics_space', 'time', chunk_time_interval => INTERVAL '1 day');
SELECT add_dimension('metrics_space', 'device_id', number_partitions => 2);

-- Add precreation policy
SELECT add_chunk_precreation_policy('metrics_space', buffer_count => 2) as space_job_id \gset

-- Run the job - with space partitioning, creates chunk for first partition
CALL run_job(:space_job_id);

-- Verify chunks were created
SELECT COUNT(*) as space_chunk_count FROM show_chunks('metrics_space');

-- Clean up
SELECT remove_chunk_precreation_policy('metrics_space');
DROP TABLE metrics_space CASCADE;

-- Verify no jobs are left
SELECT COUNT(*) as remaining_jobs
FROM _timescaledb_config.bgw_job
WHERE proc_name = 'policy_chunk_precreation';
