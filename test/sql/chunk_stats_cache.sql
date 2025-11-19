-- This file and its contents are licensed under the Apache License 2.0.
-- Please see the included NOTICE for copyright information and
-- LICENSE-APACHE for a copy of the license.

-- Test chunk statistics cache functionality

-- Create a hypertable with multiple chunks for testing
CREATE TABLE chunk_stats_test(time timestamptz NOT NULL, device_id int, value float);
SELECT create_hypertable('chunk_stats_test', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert data to create multiple chunks
INSERT INTO chunk_stats_test
SELECT t, (random() * 10)::int, random() * 100
FROM generate_series('2023-01-01'::timestamptz, '2023-01-10'::timestamptz, '1 hour') t;

-- Verify chunks were created
SELECT count(*) AS chunk_count FROM show_chunks('chunk_stats_test');

-- Test basic querying - the cache should be used for planning
EXPLAIN (COSTS OFF) SELECT * FROM chunk_stats_test WHERE time > '2023-01-05' AND time < '2023-01-07';

-- Test that the cache correctly excludes chunks
SELECT count(*) FROM chunk_stats_test WHERE time > '2023-01-05' AND time < '2023-01-07';

-- Test with multiple hypertables
CREATE TABLE chunk_stats_test2(time timestamptz NOT NULL, sensor_id int, reading float);
SELECT create_hypertable('chunk_stats_test2', 'time', chunk_time_interval => INTERVAL '1 day');

INSERT INTO chunk_stats_test2
SELECT t, (random() * 5)::int, random() * 50
FROM generate_series('2023-01-01'::timestamptz, '2023-01-05'::timestamptz, '1 hour') t;

-- Query both hypertables to populate their caches
EXPLAIN (COSTS OFF) SELECT * FROM chunk_stats_test WHERE time > '2023-01-03';
EXPLAIN (COSTS OFF) SELECT * FROM chunk_stats_test2 WHERE time > '2023-01-03';

-- Test cache invalidation by creating a new chunk
INSERT INTO chunk_stats_test VALUES ('2023-01-15', 1, 50.0);

-- The new chunk should be included in subsequent queries
SELECT count(*) FROM show_chunks('chunk_stats_test');

-- Verify the new data is accessible
SELECT count(*) FROM chunk_stats_test WHERE time > '2023-01-14';

-- Test cache invalidation by dropping a chunk
SELECT drop_chunks('chunk_stats_test', older_than => '2023-01-03');

-- Verify chunks were dropped
SELECT count(*) FROM show_chunks('chunk_stats_test');

-- Queries should still work correctly after dropping chunks
SELECT count(*) FROM chunk_stats_test WHERE time > '2023-01-05';

-- Test with space partitioning (multiple dimensions)
CREATE TABLE chunk_stats_test3(time timestamptz NOT NULL, device_id int NOT NULL, value float);
SELECT create_hypertable('chunk_stats_test3', 'time', chunk_time_interval => INTERVAL '1 day');
SELECT add_dimension('chunk_stats_test3', 'device_id', number_partitions => 4);

INSERT INTO chunk_stats_test3
SELECT t, d, random() * 100
FROM generate_series('2023-01-01'::timestamptz, '2023-01-05'::timestamptz, '1 hour') t,
     generate_series(1, 10) d;

-- Verify chunks with 2D partitioning
SELECT count(*) FROM show_chunks('chunk_stats_test3');

-- Query with both dimension constraints
EXPLAIN (COSTS OFF) SELECT * FROM chunk_stats_test3
WHERE time > '2023-01-03' AND device_id = 5;

-- Test correctness with complex queries
SELECT count(*) FROM chunk_stats_test3 WHERE time > '2023-01-03' AND device_id = 5;

-- Test cache behavior with concurrent operations
BEGIN;
INSERT INTO chunk_stats_test VALUES ('2023-01-20', 2, 75.0);
-- Cache should be invalidated within the transaction
SELECT count(*) FROM show_chunks('chunk_stats_test');
ROLLBACK;

-- After rollback, the chunk count should be the same as before
SELECT count(*) FROM show_chunks('chunk_stats_test');

-- Test with dropped column scenario
ALTER TABLE chunk_stats_test ADD COLUMN extra_col text;
INSERT INTO chunk_stats_test VALUES ('2023-01-21', 3, 80.0, 'test');

-- Queries should still work correctly
SELECT count(*) FROM chunk_stats_test WHERE time > '2023-01-20';

-- Test performance benefit with many chunks
CREATE TABLE many_chunks_test(time timestamptz NOT NULL, value float);
SELECT create_hypertable('many_chunks_test', 'time', chunk_time_interval => INTERVAL '1 hour');

-- Create 100 chunks
INSERT INTO many_chunks_test
SELECT t, random() * 100
FROM generate_series('2023-01-01'::timestamptz, '2023-01-05'::timestamptz, '1 minute') t;

-- Verify chunk count
SELECT count(*) AS chunk_count FROM show_chunks('many_chunks_test');

-- Query should use the cache for efficient planning
EXPLAIN (COSTS OFF) SELECT * FROM many_chunks_test
WHERE time > '2023-01-03' AND time < '2023-01-04';

-- Verify result correctness
SELECT count(*) FROM many_chunks_test
WHERE time > '2023-01-03' AND time < '2023-01-04';

-- Cleanup
DROP TABLE chunk_stats_test CASCADE;
DROP TABLE chunk_stats_test2 CASCADE;
DROP TABLE chunk_stats_test3 CASCADE;
DROP TABLE many_chunks_test CASCADE;
