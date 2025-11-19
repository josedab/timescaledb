# Understanding TimescaleDB: Architecture and Core Concepts

> **Analysis based on commit:** [`6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`](https://github.com/timescale/timescaledb/tree/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0)

## What You'll Learn

- How TimescaleDB integrates with PostgreSQL as an extension
- The key abstractions that enable time-series performance
- Why the architecture was designed this way and what trade-offs were made
- Where to find key components in the codebase

## Introduction

TimescaleDB is a PostgreSQL extension that transforms Postgres into a purpose-built time-series database. But what does that actually mean at a technical level? How does an extension achieve 10-100x performance improvements without modifying PostgreSQL's source code?

In this post, we'll explore the architectural decisions that make TimescaleDB work. We'll see how it hooks into PostgreSQL's execution pipeline, the abstractions it introduces, and the trade-offs involved in its design.

## The PostgreSQL Extension Model

TimescaleDB uses PostgreSQL's extension system—the same mechanism that powers PostGIS, pg_stat_statements, and hundreds of other extensions. This approach has profound implications:

**Benefits**:
- Works across PostgreSQL versions (15, 16, 17, 18)
- No PostgreSQL source code modifications required
- Users get standard PostgreSQL compatibility
- Leverages PostgreSQL's reliability, ACID compliance, and ecosystem

**Constraints**:
- Must work within PostgreSQL's execution model
- Limited to PostgreSQL's extension points (hooks)
- Can't modify core data structures

The key to TimescaleDB's power is **strategic use of PostgreSQL's hook system**. Let's see how this works.

## Hook-Based Integration

PostgreSQL provides several function pointers (hooks) that extensions can override to modify behavior. TimescaleDB uses five primary hooks:

```c
// From src/planner/planner.c
// https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/planner.c

void _planner_init(void) {
    // Save previous hooks (chain pattern)
    prev_planner_hook = planner_hook;
    planner_hook = ts_planner_main;

    prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
    set_rel_pathlist_hook = ts_set_rel_pathlist;

    // ... more hooks
}
```

| Hook | Purpose | TimescaleDB Usage |
|------|---------|-------------------|
| `post_parse_analyze_hook` | After SQL parsing | Lazy extension loading |
| `planner_hook` | Query planning | Identify hypertables, optimize plans |
| `set_rel_pathlist_hook` | Path generation | Add custom scan paths |
| `ProcessUtility_hook` | DDL commands | Intercept CREATE TABLE, etc. |
| `shmem_startup_hook` | Shared memory | Initialize shared state |

### The Hook Chain Pattern

TimescaleDB follows the "good citizen" pattern—it saves and calls previous hooks, allowing multiple extensions to coexist:

```c
static PlannedStmt *
ts_planner_main(Query *parse, const char *query_string,
                int cursor_options, ParamListInfo bound_params) {
    PlannedStmt *stmt;

    // TimescaleDB planning logic here

    // Call previous planner (PostgreSQL's or another extension's)
    if (prev_planner_hook)
        stmt = prev_planner_hook(parse, query_string, ...);
    else
        stmt = standard_planner(parse, query_string, ...);

    return stmt;
}
```

## Core Abstractions

TimescaleDB introduces several abstractions that sit atop PostgreSQL tables. Understanding these is key to understanding the codebase.

### Hypertables

A **hypertable** is a virtual table that users interact with. Behind the scenes, data is partitioned into chunks based on time (and optionally other dimensions).

```sql
-- User creates a regular table
CREATE TABLE metrics (
    time TIMESTAMPTZ NOT NULL,
    device_id INT,
    temperature FLOAT
);

-- TimescaleDB converts it to a hypertable
SELECT create_hypertable('metrics', 'time');

-- User queries the hypertable normally
SELECT * FROM metrics WHERE time > now() - interval '1 hour';
```

The hypertable abstraction is implemented in [`src/hypertable.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/hypertable.c):

```c
// From src/hypertable.c (lines ~100-150)
typedef struct Hypertable {
    FormData_hypertable fd;      // Catalog data
    Oid main_table_relid;        // Parent table OID
    Hyperspace *space;           // Partitioning schema
    // ... caching info
} Hypertable;
```

### Chunks

A **chunk** is a physical PostgreSQL table that stores a subset of hypertable data. Each chunk:
- Covers a specific time range
- Has CHECK constraints for its range
- Is stored in `_timescaledb_internal` schema

The chunk abstraction is the largest module in the codebase at 5,548 lines ([`src/chunk.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/chunk.c)):

```c
// From src/chunk.c
typedef struct Chunk {
    FormData_chunk fd;           // Catalog data
    Oid table_id;                // Physical table OID
    Hypercube *cube;             // Position in hyperspace
    // ... constraints, indexes
} Chunk;
```

When you insert data, TimescaleDB:
1. Extracts the time value
2. Finds or creates the appropriate chunk
3. Routes the tuple to that chunk

```c
// Simplified from src/hypertable.c:ts_hypertable_find_chunk_for_point
Chunk *
ts_hypertable_find_chunk_for_point(Hypertable *ht, Point *point) {
    // Check cache first
    Chunk *chunk = ts_chunk_cache_lookup(ht->space, point);
    if (chunk)
        return chunk;

    // Find in catalog or create new
    return ts_chunk_find_or_create(ht->space, point, ...);
}
```

### Dimensions and Hyperspace

A **hyperspace** defines the partitioning schema—how data is divided across chunks. It consists of one or more **dimensions**:

- **Open dimension** (time): Range-based partitioning by time intervals
- **Closed dimension** (space): Hash-based partitioning by a column like device_id

```c
// From src/dimension.h
typedef struct Dimension {
    DimensionType type;          // OPEN (time) or CLOSED (space)
    int16 column_attno;          // Which column
    int64 interval_length;       // Time interval or hash buckets
    // ...
} Dimension;
```

This multi-dimensional partitioning enables queries to skip entire ranges of data—both by time AND by device.

## Architecture Overview

Here's how the components fit together:

```
┌─────────────────────────────────────────────────┐
│              User Query (SQL)                    │
└─────────────────────┬───────────────────────────┘
                      │
                      ▼
┌─────────────────────────────────────────────────┐
│         PostgreSQL Parser/Analyzer               │
└─────────────────────┬───────────────────────────┘
                      │
                      ▼
┌─────────────────────────────────────────────────┐
│    TimescaleDB Planner Hook                      │
│    - Identify hypertables                        │
│    - Chunk exclusion                             │
│    - Custom paths                                │
└─────────────────────┬───────────────────────────┘
                      │
                      ▼
┌─────────────────────────────────────────────────┐
│    PostgreSQL Executor                           │
│    + TimescaleDB Custom Nodes                    │
│    - ChunkAppend (runtime filtering)             │
│    - DecompressChunk (columnar decompression)    │
└─────────────────────┬───────────────────────────┘
                      │
                      ▼
┌─────────────────────────────────────────────────┐
│    Physical Storage                              │
│    - Chunks (PostgreSQL tables)                  │
│    - Metadata (_timescaledb_catalog)             │
└─────────────────────────────────────────────────┘
```

## The Loader System

TimescaleDB uses a clever two-stage loading system. The initial extension is minimal—just enough to register hooks. Full initialization happens lazily on first use.

From [`src/loader/loader.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/loader/loader.c):

```c
// State machine for extension lifecycle
typedef enum {
    EXTENSION_STATE_UNKNOWN,
    EXTENSION_STATE_TRANSITIONING,
    EXTENSION_STATE_CREATED,
    // ...
} ExtensionState;
```

This lazy loading approach means:
- PostgreSQL starts quickly
- The full extension loads only when needed
- Version upgrades are handled gracefully

## Dual Licensing: Apache and TSL

TimescaleDB uses a dual-license model:

- **Apache 2.0** (`src/`): Core hypertable functionality—fully open source
- **Timescale License** (`tsl/`): Advanced features—source available, free for most uses

The separation is implemented through function pointers in [`src/cross_module_fn.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cross_module_fn.h):

```c
typedef struct CrossModuleFunctions {
    // 50+ function pointers
    bool (*process_compress_table)(AlterTableCmd *, ...);
    void (*continuous_agg_refresh)(...);
    // ... more TSL functions
} CrossModuleFunctions;

// Default implementations return errors or no-ops
TSDLLEXPORT CrossModuleFunctions ts_cm_functions_default = {
    .process_compress_table = error_no_tsl_feature,
    // ...
};
```

When the TSL module loads, it replaces these defaults with real implementations. This keeps the Apache code self-contained while allowing seamless TSL integration.

## Why This Architecture?

The architectural decisions make sense when you understand the constraints:

### Trade-off: Performance vs. PostgreSQL Compatibility

TimescaleDB could achieve better performance by modifying PostgreSQL internals. Instead, it prioritizes compatibility:
- Users keep PostgreSQL's stability and security
- Ecosystem tools (pg_dump, replication) work unchanged
- Upgrades follow PostgreSQL's process

### Trade-off: Complexity vs. Transparency

The hypertable abstraction adds complexity (multiple tables, metadata catalogs), but provides:
- Automatic partitioning without user management
- Query optimization via chunk exclusion
- Feature addition (compression, tiering) per-chunk

### Trade-off: Memory vs. Query Speed

The aggressive caching strategy (hypertable cache, chunk cache) trades memory for performance:
- Repeated lookups hit cache (95%+ hit rate typical)
- Invalidation on schema changes
- Reference counting prevents use-after-free

## Key Takeaways

1. **TimescaleDB is a PostgreSQL extension** that uses hooks to modify behavior without changing PostgreSQL source code.

2. **Hypertables provide abstraction** over time-partitioned chunks, enabling automatic management and query optimization.

3. **Hook chain pattern** allows coexistence with other extensions and maintains PostgreSQL compatibility.

4. **Dual licensing** cleanly separates open-source core from advanced features through function pointer indirection.

5. **Lazy loading** keeps startup fast and handles version transitions gracefully.

## Next Steps

In the next post, we'll dive deep into TimescaleDB's compression engine—how it achieves 85-95% storage reduction using specialized algorithms for time-series data.

## Code References

- Extension loading: [`src/loader/loader.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/loader/loader.c)
- Hypertable implementation: [`src/hypertable.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/hypertable.c)
- Chunk management: [`src/chunk.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/chunk.c)
- Planner hooks: [`src/planner/planner.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/planner/planner.c)
- Cross-module interface: [`src/cross_module_fn.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cross_module_fn.h)
