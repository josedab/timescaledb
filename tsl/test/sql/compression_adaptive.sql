-- This file and its contents are licensed under the Timescale License.
-- Please see the included NOTICE for copyright information and
-- LICENSE-TIMESCALE for a copy of the license.

-- Test adaptive compression algorithm selection

\c :TEST_DBNAME :ROLE_DEFAULT_PERM_USER

-- Check that the GUC is available
SHOW timescaledb.enable_adaptive_compression_selection;

-- Test 1: Regular timestamps with regular intervals (should favor DeltaDelta)
CREATE TABLE test_regular_timestamps (
    time TIMESTAMPTZ NOT NULL,
    value FLOAT8
);

SELECT create_hypertable('test_regular_timestamps', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert data with regular 1-second intervals
INSERT INTO test_regular_timestamps
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'), random()
FROM generate_series(1, 1000) i;

-- Enable compression
ALTER TABLE test_regular_timestamps SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

-- Test with adaptive selection disabled (default)
SET timescaledb.enable_adaptive_compression_selection = false;
SELECT compress_chunk(ch) FROM show_chunks('test_regular_timestamps') ch LIMIT 1;

-- Verify compression worked
SELECT count(*) > 0 AS has_compressed_data
FROM _timescaledb_internal._compressed_hypertable_2;

-- Decompress
SELECT decompress_chunk(ch) FROM show_chunks('test_regular_timestamps') ch LIMIT 1;

-- Test with adaptive selection enabled
SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_regular_timestamps') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_regular_timestamps;

-- Clean up
DROP TABLE test_regular_timestamps;

-- Test 2: Irregular timestamps (should favor Array over DeltaDelta)
CREATE TABLE test_irregular_timestamps (
    time TIMESTAMPTZ NOT NULL,
    value FLOAT8
);

SELECT create_hypertable('test_irregular_timestamps', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert data with highly irregular intervals (random gaps)
INSERT INTO test_irregular_timestamps
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second' * (1 + 100 * random())), random()
FROM generate_series(1, 1000) i;

ALTER TABLE test_irregular_timestamps SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_irregular_timestamps') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_irregular_timestamps;

DROP TABLE test_irregular_timestamps;

-- Test 3: Low cardinality strings (should favor Dictionary)
CREATE TABLE test_low_cardinality (
    time TIMESTAMPTZ NOT NULL,
    status TEXT
);

SELECT create_hypertable('test_low_cardinality', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert data with only 5 distinct values
INSERT INTO test_low_cardinality
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'),
       (ARRAY['pending', 'active', 'completed', 'failed', 'cancelled'])[1 + (i % 5)]
FROM generate_series(1, 1000) i;

ALTER TABLE test_low_cardinality SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_low_cardinality') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_low_cardinality;

DROP TABLE test_low_cardinality;

-- Test 4: High cardinality strings (should favor Array over Dictionary)
CREATE TABLE test_high_cardinality (
    time TIMESTAMPTZ NOT NULL,
    uuid_text TEXT
);

SELECT create_hypertable('test_high_cardinality', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert unique UUID strings (high cardinality)
INSERT INTO test_high_cardinality
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'),
       gen_random_uuid()::text
FROM generate_series(1, 1000) i;

ALTER TABLE test_high_cardinality SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_high_cardinality') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_high_cardinality;

DROP TABLE test_high_cardinality;

-- Test 5: Float data with small changes (should favor Gorilla)
CREATE TABLE test_float_small_changes (
    time TIMESTAMPTZ NOT NULL,
    temperature FLOAT8
);

SELECT create_hypertable('test_float_small_changes', 'time', chunk_time_interval => INTERVAL '1 day');

-- Insert float data with small incremental changes
INSERT INTO test_float_small_changes
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'),
       20.0 + (i * 0.001) + (random() * 0.0001)
FROM generate_series(1, 1000) i;

ALTER TABLE test_float_small_changes SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_float_small_changes') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_float_small_changes;

DROP TABLE test_float_small_changes;

-- Test 6: Verify adaptive selection doesn't break with small datasets
CREATE TABLE test_small_dataset (
    time TIMESTAMPTZ NOT NULL,
    value INT
);

SELECT create_hypertable('test_small_dataset', 'time', chunk_time_interval => INTERVAL '1 day');

-- Only 5 rows - below adaptive threshold
INSERT INTO test_small_dataset
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'), i
FROM generate_series(1, 5) i;

ALTER TABLE test_small_dataset SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SELECT compress_chunk(ch) FROM show_chunks('test_small_dataset') ch LIMIT 1;

-- Should still work (falls back to type-based selection)
SELECT count(*) FROM test_small_dataset;

DROP TABLE test_small_dataset;

-- Test 7: Mixed column types
CREATE TABLE test_mixed_types (
    time TIMESTAMPTZ NOT NULL,
    int_val INT,
    float_val FLOAT8,
    text_val TEXT
);

SELECT create_hypertable('test_mixed_types', 'time', chunk_time_interval => INTERVAL '1 day');

INSERT INTO test_mixed_types
SELECT '2024-01-01'::TIMESTAMPTZ + (i * INTERVAL '1 second'),
       i,
       20.0 + random(),
       (ARRAY['A', 'B', 'C'])[1 + (i % 3)]
FROM generate_series(1, 1000) i;

ALTER TABLE test_mixed_types SET (
    timescaledb.compress,
    timescaledb.compress_orderby = 'time'
);

SET timescaledb.enable_adaptive_compression_selection = true;
SET client_min_messages = DEBUG1;
SELECT compress_chunk(ch) FROM show_chunks('test_mixed_types') ch LIMIT 1;
SET client_min_messages = NOTICE;

-- Verify data integrity
SELECT count(*) FROM test_mixed_types;

-- Decompress and verify
SELECT decompress_chunk(ch) FROM show_chunks('test_mixed_types') ch;
SELECT count(*) FROM test_mixed_types;

DROP TABLE test_mixed_types;

-- Reset settings
RESET timescaledb.enable_adaptive_compression_selection;
