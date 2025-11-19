-- This file and its contents are licensed under the Timescale License.
-- Please see the included NOTICE for copyright information and
-- LICENSE-TIMESCALE for a copy of the license.

-- Test lazy column decompression visibility in EXPLAIN output.
-- This test verifies that the "Decompressed Columns" and "Total Columns"
-- properties are correctly shown in EXPLAIN VERBOSE output for ColumnarScan.

-- Create a wide table with multiple columns to demonstrate lazy decompression
CREATE TABLE wide_metrics(
    time timestamptz NOT NULL,
    device_id int,
    temperature float,
    humidity float,
    pressure float,
    wind_speed float,
    wind_direction float,
    precipitation float,
    uv_index float,
    visibility float
);

SELECT create_hypertable('wide_metrics', 'time');

-- Configure compression
ALTER TABLE wide_metrics SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'device_id',
    timescaledb.compress_orderby = 'time'
);

-- Insert test data
INSERT INTO wide_metrics
SELECT
    '2024-01-01'::timestamptz + (i * interval '1 minute'),
    i % 10,  -- device_id
    20.0 + random() * 10,  -- temperature
    50.0 + random() * 30,  -- humidity
    1013.0 + random() * 10, -- pressure
    random() * 20,  -- wind_speed
    random() * 360, -- wind_direction
    random() * 5,   -- precipitation
    random() * 11,  -- uv_index
    random() * 10   -- visibility
FROM generate_series(1, 1000) i;

-- Compress the chunk
SELECT count(compress_chunk(c)) FROM show_chunks('wide_metrics') c;

-- Analyze for accurate statistics
ANALYZE wide_metrics;

-- Test 1: Select only 2 columns (time and temperature)
-- Should show Decompressed Columns: 2, Total Columns: 10
EXPLAIN (COSTS OFF)
SELECT time, temperature FROM wide_metrics WHERE device_id = 1;

-- Test 2: Select all columns
-- Should show Decompressed Columns: 10, Total Columns: 10
EXPLAIN (COSTS OFF)
SELECT * FROM wide_metrics WHERE device_id = 1;

-- Test 3: Select with WHERE clause on non-selected column
-- Should show Decompressed Columns: 3 (time, temperature, humidity for filter)
EXPLAIN (COSTS OFF)
SELECT time, temperature FROM wide_metrics WHERE device_id = 1 AND humidity > 60;

-- Test 4: Select single column
-- Should show Decompressed Columns: 1, Total Columns: 10
EXPLAIN (COSTS OFF)
SELECT temperature FROM wide_metrics WHERE device_id = 1;

-- Test 5: Select with aggregation (only needs aggregated column)
-- Should show Decompressed Columns based on what's needed
EXPLAIN (COSTS OFF)
SELECT avg(temperature) FROM wide_metrics WHERE device_id = 1;

-- Test 6: Select multiple non-consecutive columns
-- Should correctly count only the needed columns
EXPLAIN (COSTS OFF)
SELECT time, pressure, uv_index FROM wide_metrics WHERE device_id = 1;

-- Test 7: Using EXPLAIN ANALYZE to show runtime column decompression
-- This also verifies the feature works at execution time
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)
SELECT time, temperature FROM wide_metrics WHERE device_id = 1;

-- Cleanup
DROP TABLE wide_metrics;
