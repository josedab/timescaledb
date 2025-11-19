# TimescaleDB Terminology Glossary

> **Analysis based on commit:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

This glossary defines key terms used throughout TimescaleDB's codebase and documentation.

## Core Concepts

### Hypertable
A virtual table that provides automatic time-based (and optionally space-based) partitioning. Users interact with hypertables using standard SQL; TimescaleDB transparently manages the underlying partitions.

**Code location:** `src/hypertable.c`, `src/hypertable.h`

```sql
-- Create a hypertable
SELECT create_hypertable('metrics', 'time');
```

### Chunk
A physical PostgreSQL table that stores a subset of hypertable data. Each chunk covers a specific time range and is identified by a numeric ID. Chunks are stored in the `_timescaledb_internal` schema.

**Code location:** `src/chunk.c`, `src/chunk.h`

**Naming pattern:** `_timescaledb_internal._hyper_<hypertable_id>_<chunk_id>_chunk`

### Dimension
An axis for partitioning data. The primary dimension is typically time; additional dimensions can partition by space (e.g., device_id).

**Code location:** `src/dimension.c`, `src/dimension.h`

**Types:**
- **Open dimension**: Time-based, range partitioning
- **Closed dimension**: Space-based, hash partitioning

### Hyperspace
The N-dimensional partitioning schema for a hypertable. A hyperspace defines how data is distributed across chunks.

**Code location:** `src/dimension.c`

### Hypercube
A point in the N-dimensional hyperspace that identifies a specific chunk. Each hypercube is defined by a set of dimension slices.

### Dimension Slice
A range on a single dimension axis. For time dimensions, a slice represents a time interval (e.g., 7 days). For space dimensions, a slice represents a hash range.

**Code location:** `src/dimension_slice.c`

## Compression (TSL)

### Compressed Chunk
A chunk that has been converted from row-based to columnar storage format. Compressed chunks achieve 85-95% storage reduction.

**Code location:** `tsl/src/compression/`

### Segment
A group of compressed rows that share the same values for segment-by columns. Segments are the unit of compression.

### Segment-by Column
A column used to group rows during compression. All rows with the same segment-by value are stored together.

### Order-by Column
A column that determines the sort order within a segment. Typically the time column.

### Compression Algorithm

| Algorithm | Use Case | Code Location |
|-----------|----------|---------------|
| **DeltaDelta** | Timestamps | `tsl/src/compression/algorithms/deltadelta.c` |
| **Gorilla** | Floating-point | `tsl/src/compression/algorithms/gorilla.c` |
| **Dictionary** | Low-cardinality strings | `tsl/src/compression/algorithms/dictionary.c` |
| **Array** | Generic arrays | `tsl/src/compression/algorithms/array.c` |

## Continuous Aggregates (TSL)

### Continuous Aggregate (CAGG)
A materialized view that incrementally maintains aggregations as new data arrives. Unlike standard materialized views, CAGGs only recompute affected time buckets.

**Code location:** `tsl/src/continuous_aggs/`

```sql
CREATE MATERIALIZED VIEW hourly_metrics
WITH (timescaledb.continuous) AS
SELECT time_bucket('1 hour', time), avg(value)
FROM metrics
GROUP BY 1;
```

### Invalidation
The process of marking time buckets that need re-aggregation due to data changes. Invalidations are tracked lazily and processed during refresh.

**Code location:** `tsl/src/continuous_aggs/invalidation.c`

### Materialization
The process of computing and storing aggregate results. Can be triggered manually or automatically via policy.

### Real-time Aggregation
The ability to combine materialized data with recent unmaterialized data during queries.

## Background Workers

### Background Worker (BGW)
A PostgreSQL process that runs outside of client connections. TimescaleDB uses BGWs for job scheduling and execution.

**Code location:** `src/bgw/`

### Job
A scheduled task managed by the TimescaleDB job scheduler. Jobs include compression, retention, CAGG refresh, and custom functions.

**Code location:** `src/bgw/job.c`

### Policy
A rule that automates data management. Policies create jobs that run on a schedule.

**Types:**
- Compression policy
- Retention policy
- Refresh policy (CAGG)
- Reorder policy

## Query Planning

### Chunk Exclusion
An optimization that eliminates chunks from query planning based on WHERE clause predicates. This can reduce scanned data by 100-1000x.

**Code location:** `src/planner/expand_hypertable.c`

### Chunk Append
A custom executor node that performs runtime chunk filtering. Unlike static exclusion, this handles parameterized queries.

**Code location:** `src/nodes/chunk_append/`

### Partial Aggregation
An optimization that pushes aggregation down to chunks, then combines partial results. Enables parallel aggregation.

**Code location:** `src/planner/partialize.c`

## PostgreSQL Integration

### Extension
A PostgreSQL mechanism for adding functionality. TimescaleDB is a PostgreSQL extension that uses hooks to modify behavior.

### Hook
A function pointer in PostgreSQL that allows extensions to intercept and modify operations.

**Key hooks:**
- `planner_hook` - Query planning
- `ProcessUtility_hook` - DDL commands
- `set_rel_pathlist_hook` - Path selection
- `post_parse_analyze_hook` - Lazy loading

### GUC (Grand Unified Configuration)
PostgreSQL's configuration system. TimescaleDB adds 100+ GUC parameters.

**Code location:** `src/guc.c`

### Catalog
System tables that store metadata. TimescaleDB maintains 23 catalog tables in the `_timescaledb_catalog` schema.

**Code location:** `src/ts_catalog/`

### Memory Context
PostgreSQL's memory management abstraction. Code allocates from contexts; entire contexts can be freed at once.

## Licensing

### Apache 2.0 (Apache License)
Open-source license for core TimescaleDB functionality in the `src/` directory.

### TSL (Timescale License)
Source-available license for advanced features in the `tsl/` directory. Free for most uses; requires license for managed services.

### Cross-module Functions
Interface between Apache and TSL code. Allows TSL to override default implementations.

**Code location:** `src/cross_module_fn.h`, `src/cross_module_fn.c`

## Data Management

### Data Tiering
Moving older data to cheaper storage (e.g., S3). A TSL feature.

### Retention
Automatic deletion of data older than a specified age. Implemented via drop_chunks policy.

### Reorder
Reorganizing chunk data to match a specified index order. Improves compression and query performance.

## API Functions

### Hypertable Functions

| Function | Purpose |
|----------|---------|
| `create_hypertable()` | Convert table to hypertable |
| `add_dimension()` | Add partitioning dimension |
| `set_chunk_time_interval()` | Change chunk size |

### Chunk Functions

| Function | Purpose |
|----------|---------|
| `show_chunks()` | List chunks |
| `drop_chunks()` | Delete old chunks |
| `compress_chunk()` | Compress a chunk |
| `decompress_chunk()` | Decompress a chunk |

### Information Views

| View | Content |
|------|---------|
| `timescaledb_information.hypertables` | Hypertable metadata |
| `timescaledb_information.chunks` | Chunk metadata |
| `timescaledb_information.compression_settings` | Compression config |
| `timescaledb_information.jobs` | Scheduled jobs |

## Internal Schemas

### `_timescaledb_catalog`
Contains metadata tables (hypertable definitions, dimensions, chunks, etc.).

### `_timescaledb_internal`
Contains chunk tables and internal functions.

### `_timescaledb_functions`
Contains SQL functions (moved from `_timescaledb_internal` in v2.10+).

### `_timescaledb_config`
Contains configuration data.

### `timescaledb_information`
Contains user-friendly information views.

### `timescaledb_experimental`
Contains experimental features.

## Abbreviations

| Abbrev | Meaning |
|--------|---------|
| BGW | Background Worker |
| CAGG | Continuous Aggregate |
| DDL | Data Definition Language |
| DML | Data Manipulation Language |
| GUC | Grand Unified Configuration |
| HTI | Hypertable ID |
| LOC | Lines of Code |
| RLS | Row-Level Security |
| TSL | Timescale License |
