-- This file and its contents are licensed under the Apache License 2.0.
-- Please see the included NOTICE for copyright information and
-- LICENSE-APACHE for a copy of the license.

-- Planning cache statistics function
CREATE OR REPLACE FUNCTION _timescaledb_functions.planning_cache_stats()
RETURNS TABLE(
    cache_type TEXT,
    entries BIGINT,
    hits BIGINT,
    misses BIGINT,
    hit_rate DOUBLE PRECISION,
    memory_mb DOUBLE PRECISION
)
AS '@MODULE_PATHNAME@', 'ts_planning_cache_stats'
LANGUAGE C VOLATILE;

-- Reset planning cache statistics
CREATE OR REPLACE FUNCTION _timescaledb_functions.planning_cache_reset_stats()
RETURNS VOID
AS '@MODULE_PATHNAME@', 'ts_planning_cache_reset_stats'
LANGUAGE C VOLATILE;

-- Invalidate all planning caches
CREATE OR REPLACE FUNCTION _timescaledb_functions.planning_cache_invalidate()
RETURNS VOID
AS '@MODULE_PATHNAME@', 'ts_planning_cache_invalidate'
LANGUAGE C VOLATILE;

-- Convenience view for planning cache statistics
CREATE OR REPLACE VIEW timescaledb_information.planning_cache_stats AS
SELECT
    cache_type,
    entries,
    hits,
    misses,
    ROUND(hit_rate::numeric, 1) AS hit_rate,
    ROUND(memory_mb::numeric, 2) AS memory_mb
FROM _timescaledb_functions.planning_cache_stats();
