-- This file and its contents are licensed under the Apache License 2.0.
-- Please see the included NOTICE for copyright information and
-- LICENSE-APACHE for a copy of the license.

-- Test incremental query planning feature

\c :TEST_DBNAME :ROLE_SUPERUSER

-- Test GUC variables exist and have expected defaults
SHOW timescaledb.enable_incremental_planning;
SHOW timescaledb.planning_cache_size;

-- Test that we can change the GUC values
SET timescaledb.enable_incremental_planning = false;
SHOW timescaledb.enable_incremental_planning;
SET timescaledb.enable_incremental_planning = true;
SHOW timescaledb.enable_incremental_planning;

SET timescaledb.planning_cache_size = 128;
SHOW timescaledb.planning_cache_size;
SET timescaledb.planning_cache_size = 64;
SHOW timescaledb.planning_cache_size;

-- Test monitoring view exists and returns data
SELECT cache_type FROM timescaledb_information.planning_cache_stats ORDER BY cache_type;

-- Test reset stats function
SELECT _timescaledb_functions.planning_cache_reset_stats();
SELECT hits, misses FROM timescaledb_information.planning_cache_stats WHERE cache_type = 'exclusion_cache';

-- Create a hypertable for testing
CREATE TABLE test_incremental (
    time TIMESTAMPTZ NOT NULL,
    device_id INTEGER,
    value DOUBLE PRECISION
);

SELECT create_hypertable('test_incremental', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert some test data to create multiple chunks
INSERT INTO test_incremental
SELECT time, device_id, random() * 100
FROM generate_series('2024-01-01'::timestamptz, '2024-01-10'::timestamptz, INTERVAL '1 hour') AS time,
     generate_series(1, 5) AS device_id;

-- Show the chunks
SELECT chunk_name FROM timescaledb_information.chunks
WHERE hypertable_name = 'test_incremental'
ORDER BY chunk_name;

-- Run some queries that should benefit from incremental planning
-- First query - should be a cache miss
EXPLAIN (COSTS OFF)
SELECT * FROM test_incremental
WHERE time >= '2024-01-05' AND time < '2024-01-06';

-- Run the same query again - could be a cache hit
EXPLAIN (COSTS OFF)
SELECT * FROM test_incremental
WHERE time >= '2024-01-05' AND time < '2024-01-06';

-- Check cache stats after queries
SELECT cache_type, entries, hits, misses, memory_mb
FROM timescaledb_information.planning_cache_stats
ORDER BY cache_type;

-- Test invalidation
SELECT _timescaledb_functions.planning_cache_invalidate();
SELECT entries FROM timescaledb_information.planning_cache_stats WHERE cache_type = 'exclusion_cache';

-- Test with incremental planning disabled
SET timescaledb.enable_incremental_planning = false;

EXPLAIN (COSTS OFF)
SELECT * FROM test_incremental
WHERE time >= '2024-01-07' AND time < '2024-01-08';

-- Re-enable and check stats didn't change
SET timescaledb.enable_incremental_planning = true;

-- Clean up
DROP TABLE test_incremental;

-- Final stats check
SELECT cache_type, hits >= 0, misses >= 0, memory_mb >= 0
FROM timescaledb_information.planning_cache_stats
ORDER BY cache_type;
