# TimescaleDB Quick Start Analysis

> **Analysis based on commit:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`
> **Date:** 2025-11-19

## Executive Summary

TimescaleDB is a **PostgreSQL extension** that transforms PostgreSQL into a high-performance time-series database. It achieves 10-100x query performance improvements through intelligent partitioning, specialized compression, and query optimization—all while maintaining full SQL compatibility.

## Key Numbers at a Glance

| Metric | Value |
|--------|-------|
| Total C/H Code | ~153,580 lines |
| SQL Code | ~82,007 lines |
| Source Files | 1,091 |
| Test Files | 414+ SQL tests |
| PostgreSQL Versions | 15, 16, 17, 18 |
| Compression Ratio | 85-95% typical |

## Architecture in 30 Seconds

```
User Query → PostgreSQL Parser
                ↓
         TimescaleDB Hooks
                ↓
    ┌──────────────────────────┐
    │   Hypertable Abstraction │  ← User-facing table
    └──────────────────────────┘
                ↓
    ┌──────────────────────────┐
    │      Chunk Manager       │  ← Physical partitions
    └──────────────────────────┘
                ↓
    ┌──────────────────────────┐
    │   Storage (Compressed)   │  ← TSL columnar storage
    └──────────────────────────┘
```

## Core Concepts (5 Things to Know)

### 1. Hypertables
Virtual tables that automatically partition data by time (and optionally space). Users interact with hypertables; TimescaleDB handles the rest.

```sql
-- Create a hypertable from any table
SELECT create_hypertable('metrics', 'time');
```

### 2. Chunks
Physical PostgreSQL tables that store time-partitioned data. Each chunk covers a time range and contains a subset of hypertable data.

### 3. Compression (TSL)
Columnar compression achieving 85-95% storage reduction using specialized algorithms:
- **DeltaDelta**: For timestamps
- **Gorilla**: For floating-point metrics
- **Dictionary**: For categorical strings

### 4. Continuous Aggregates (TSL)
Incrementally-updated materialized views that maintain pre-computed aggregations as new data arrives.

### 5. Dual Licensing
- **Apache 2.0**: Core hypertable functionality (src/)
- **Timescale License**: Compression, continuous aggregates, advanced features (tsl/)

## Where to Start Reading

### Understanding the Extension Pattern
1. `src/loader/loader.c` - How TimescaleDB loads into PostgreSQL
2. `src/extension.c` - Extension lifecycle and state management

### Core Data Structures
1. `src/hypertable.c` - Hypertable operations
2. `src/chunk.c` - Chunk management (largest file: 5,548 LOC)

### Query Optimization
1. `src/planner/planner.c` - PostgreSQL planner integration
2. `src/planner/expand_hypertable.c` - Chunk exclusion logic

### Compression (TSL)
1. `tsl/src/compression/compression.c` - Main compression logic
2. `tsl/src/compression/algorithms/` - Individual algorithms

## Top 10 Files by Size

| File | Lines | Purpose |
|------|-------|---------|
| src/process_utility.c | 5,711 | DDL command handling |
| src/chunk.c | 5,548 | Chunk management |
| src/hypertable.c | 2,603 | Hypertable operations |
| src/planner/planner.c | 1,800+ | Query planning |
| tsl/src/compression/compression.c | 3,000+ | Compression engine |

## Design Patterns to Know

1. **PostgreSQL Hook Chain** - Non-invasive integration via function pointers
2. **Reference-Counted Caching** - Performance optimization with safe invalidation
3. **Dependency Injection** - Clean Apache/TSL separation
4. **Catalog Pattern** - 23 metadata tables for state management

## Quick Performance Wins

TimescaleDB achieves its performance through:
- **Chunk exclusion**: Query planning eliminates irrelevant chunks (1000x speedup possible)
- **Batch filtering**: Min/max metadata skips compressed batches without decompression
- **Caching**: Multi-level cache hierarchy with 95%+ hit rates

## What's Different from Standard PostgreSQL

| Feature | PostgreSQL | TimescaleDB |
|---------|------------|-------------|
| Partitioning | Manual | Automatic |
| Compression | TOAST only | Columnar + specialized algorithms |
| Time queries | Full scans | Chunk exclusion |
| Aggregations | Re-computed | Continuous (incremental) |
| Data lifecycle | Manual | Policy-based automation |

## Next Steps

1. **Deep dive**: Read `repository-structure.md` for full codebase map
2. **Metrics**: See `metrics-summary.md` for code quality data
3. **Terminology**: Check `terminology-glossary.md` for project-specific terms

## Key Repositories and Resources

- **Source**: https://github.com/timescale/timescaledb
- **Docs**: https://docs.timescale.com/
- **Community**: https://slack.timescale.com/
