-- This file and its contents are licensed under the Timescale License.
-- Please see the included NOTICE for copyright information and
-- LICENSE-TIMESCALE for a copy of the license.

\set ECHO ALL

-- Test parallel compression GUC parameters
SHOW timescaledb.compression_workers;
SHOW timescaledb.compression_parallel_threshold;

-- Test setting GUC parameters
SET timescaledb.compression_workers = 2;
SHOW timescaledb.compression_workers;

SET timescaledb.compression_parallel_threshold = 50000;
SHOW timescaledb.compression_parallel_threshold;

-- Reset to defaults for testing
SET timescaledb.compression_workers = 4;
SET timescaledb.compression_parallel_threshold = 100000;

-- Create test hypertable for compression
CREATE TABLE test_parallel_compress (
    time timestamptz NOT NULL,
    device_id int,
    sensor_id int,
    temperature float,
    humidity float
);

SELECT create_hypertable('test_parallel_compress', 'time');

-- Enable compression
ALTER TABLE test_parallel_compress SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'device_id',
    timescaledb.compress_orderby = 'time'
);

-- Insert test data to create a chunk with enough rows for parallel compression
-- We need to exceed the parallel threshold (100000 rows by default)
INSERT INTO test_parallel_compress
SELECT
    '2020-01-01'::timestamptz + (i || ' seconds')::interval,
    i % 10,
    i % 5,
    20 + random() * 10,
    40 + random() * 20
FROM generate_series(1, 10000) i;

-- Test with serial compression (workers = 1)
SET timescaledb.compression_workers = 1;

SELECT chunk_name, before_compression_total_bytes, after_compression_total_bytes
FROM chunk_compression_stats('test_parallel_compress');

-- Compress the chunk
SELECT compress_chunk(show_chunks('test_parallel_compress'));

-- Check compression stats
SELECT chunk_name, before_compression_total_bytes, after_compression_total_bytes,
       node_name
FROM chunk_compression_stats('test_parallel_compress');

-- Verify data integrity
SELECT COUNT(*) FROM test_parallel_compress;
SELECT device_id, COUNT(*) FROM test_parallel_compress GROUP BY device_id ORDER BY device_id;

-- Decompress for next test
SELECT decompress_chunk(show_chunks('test_parallel_compress'));

-- Test with parallel compression (workers = 4) but below threshold
SET timescaledb.compression_workers = 4;
SET timescaledb.compression_parallel_threshold = 100000;

-- This should use serial compression since we have fewer rows than threshold
SELECT compress_chunk(show_chunks('test_parallel_compress'));

-- Check stats
SELECT chunk_name, before_compression_total_bytes, after_compression_total_bytes
FROM chunk_compression_stats('test_parallel_compress');

-- Verify data integrity
SELECT COUNT(*) FROM test_parallel_compress;
SELECT device_id, COUNT(*) FROM test_parallel_compress GROUP BY device_id ORDER BY device_id;

-- Decompress
SELECT decompress_chunk(show_chunks('test_parallel_compress'));

-- Now test with a lower threshold that will trigger parallel compression
SET timescaledb.compression_parallel_threshold = 1000;

-- This should use parallel compression
SELECT compress_chunk(show_chunks('test_parallel_compress'));

-- Check stats
SELECT chunk_name, before_compression_total_bytes, after_compression_total_bytes
FROM chunk_compression_stats('test_parallel_compress');

-- Verify data integrity (most important test - results should match serial compression)
SELECT COUNT(*) FROM test_parallel_compress;
SELECT device_id, COUNT(*) FROM test_parallel_compress GROUP BY device_id ORDER BY device_id;

-- Test with different number of workers
SELECT decompress_chunk(show_chunks('test_parallel_compress'));

SET timescaledb.compression_workers = 2;
SELECT compress_chunk(show_chunks('test_parallel_compress'));

SELECT COUNT(*) FROM test_parallel_compress;

-- Clean up
DROP TABLE test_parallel_compress;

-- Test invalid GUC values
\set ON_ERROR_STOP 0
SET timescaledb.compression_workers = 0;
SET timescaledb.compression_workers = 100;
SET timescaledb.compression_parallel_threshold = 500;
\set ON_ERROR_STOP 1

-- Test boundary values
SET timescaledb.compression_workers = 1;
SET timescaledb.compression_workers = 32;
SET timescaledb.compression_parallel_threshold = 1000;

-- Reset
RESET timescaledb.compression_workers;
RESET timescaledb.compression_parallel_threshold;

SHOW timescaledb.compression_workers;
SHOW timescaledb.compression_parallel_threshold;
