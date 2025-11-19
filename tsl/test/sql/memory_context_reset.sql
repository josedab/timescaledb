-- This file and its contents are licensed under the Timescale License.
-- Please see the included NOTICE for copyright information and
-- LICENSE-TIMESCALE for a copy of the license.

-- Test memory_reset_batch_size GUC and memory context reset functionality
-- during compression operations

-- Check default value
SHOW timescaledb.memory_reset_batch_size;

-- Test setting the GUC to different values
SET timescaledb.memory_reset_batch_size = 100;
SHOW timescaledb.memory_reset_batch_size;

SET timescaledb.memory_reset_batch_size = 1000;
SHOW timescaledb.memory_reset_batch_size;

SET timescaledb.memory_reset_batch_size = 10000;
SHOW timescaledb.memory_reset_batch_size;

-- Test boundary values
SET timescaledb.memory_reset_batch_size = 100;  -- minimum
SHOW timescaledb.memory_reset_batch_size;

SET timescaledb.memory_reset_batch_size = 100000;  -- maximum
SHOW timescaledb.memory_reset_batch_size;

-- Reset to default
SET timescaledb.memory_reset_batch_size = 1000;

-- Test that compression works correctly with different batch sizes
CREATE TABLE test_memory_reset (
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('test_memory_reset', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert enough data to trigger multiple batch resets
INSERT INTO test_memory_reset
SELECT
    '2023-01-01'::timestamptz + (i * interval '1 minute'),
    i % 10,
    random() * 100
FROM generate_series(1, 5000) i;

-- Enable compression
ALTER TABLE test_memory_reset SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'device_id',
    timescaledb.compress_orderby = 'time DESC'
);

-- Count rows before compression
SELECT count(*) AS before_count FROM test_memory_reset;

-- Test compression with small batch size (more resets)
SET timescaledb.memory_reset_batch_size = 100;
SELECT compress_chunk(show_chunks('test_memory_reset'));

-- Count rows after compression (via decompression)
SET timescaledb.enable_transparent_decompression = ON;
SELECT count(*) AS after_count FROM test_memory_reset;

-- Verify data integrity by checking aggregates
SELECT
    count(*) AS total_rows,
    count(DISTINCT device_id) AS unique_devices,
    round(avg(value)::numeric, 2) AS avg_value
FROM test_memory_reset;

-- Test decompression
SELECT decompress_chunk(show_chunks('test_memory_reset'));

-- Recompress with larger batch size
SET timescaledb.memory_reset_batch_size = 1000;
SELECT compress_chunk(show_chunks('test_memory_reset'));

-- Verify counts again
SELECT count(*) AS final_count FROM test_memory_reset;

-- Cleanup
DROP TABLE test_memory_reset;

-- Test 2: Test with continuous aggregate refresh (if applicable)
CREATE TABLE test_cagg_memory (
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    value FLOAT
);

SELECT create_hypertable('test_cagg_memory', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert data
INSERT INTO test_cagg_memory
SELECT
    '2023-01-01'::timestamptz + (i * interval '1 hour'),
    i % 5,
    random() * 100
FROM generate_series(1, 1000) i;

-- Create a continuous aggregate
CREATE MATERIALIZED VIEW test_cagg_memory_hourly
WITH (timescaledb.continuous) AS
SELECT
    time_bucket('1 hour', time) AS bucket,
    device_id,
    avg(value) AS avg_value,
    count(*) AS count
FROM test_cagg_memory
GROUP BY bucket, device_id
WITH NO DATA;

-- Refresh with small batch size
SET timescaledb.memory_reset_batch_size = 100;
CALL refresh_continuous_aggregate('test_cagg_memory_hourly', NULL, NULL);

-- Check the continuous aggregate has data
SELECT count(*) AS cagg_rows FROM test_cagg_memory_hourly;

-- Cleanup
DROP MATERIALIZED VIEW test_cagg_memory_hourly;
DROP TABLE test_cagg_memory;

-- Reset to default
RESET timescaledb.memory_reset_batch_size;
SHOW timescaledb.memory_reset_batch_size;
