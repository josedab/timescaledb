# TimescaleDB Repository Structure

> **Analysis based on commit:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Directory Overview

```
timescaledb/
├── src/                    # Apache-licensed core (41,976 LOC)
├── tsl/                    # Timescale-licensed features (36,772 LOC)
├── sql/                    # SQL installation scripts
├── test/                   # Test suite
├── scripts/                # Build and utility scripts
├── cmake/                  # CMake modules
├── .github/                # CI/CD workflows
└── docs/                   # Documentation
```

## Detailed Structure

### `/src` - Core Extension (Apache 2.0)

```
src/
├── loader/                 # Extension loading mechanism
│   ├── loader.c           # Main loader (state machine)
│   └── bgw_launcher.c     # Background worker launcher
│
├── planner/               # Query planning (7 files)
│   ├── planner.c          # Main hook registration
│   ├── expand_hypertable.c # Chunk expansion/exclusion
│   ├── partialize.c       # Aggregate partitioning
│   └── ...
│
├── nodes/                 # Custom executor nodes
│   ├── chunk_append/      # ChunkAppend for runtime filtering
│   └── hypertable_modify/ # INSERT/UPDATE/DELETE handling
│
├── ts_catalog/            # Metadata catalog (10 files)
│   ├── catalog.h          # 23 catalog table definitions
│   ├── hypertable.c       # Hypertable catalog ops
│   └── chunk.c            # Chunk catalog ops
│
├── bgw/                   # Background workers (8 files)
│   ├── scheduler.c        # Job scheduler
│   ├── job.c              # Job execution
│   └── timer.c            # Timing utilities
│
├── net/                   # Network utilities
│   ├── conn.c             # Connection handling
│   └── conn_ssl.c         # SSL support
│
├── telemetry/             # Usage telemetry
│   └── telemetry.c        # Metrics collection
│
├── import/                # Copied PostgreSQL code
│   └── ts_ht_hypertable_utils.c
│
├── compat/                # Version compatibility
│   └── compat.h           # PG version abstractions
│
└── [Core files]
    ├── hypertable.c       # Hypertable operations (2,603 LOC)
    ├── chunk.c            # Chunk management (5,548 LOC)
    ├── dimension.c        # Dimension handling
    ├── cache.c            # Cache infrastructure
    ├── hypertable_cache.c # Hypertable-specific caching
    ├── process_utility.c  # DDL interception (5,711 LOC)
    ├── extension.c        # Extension lifecycle
    ├── guc.c              # Configuration (GUCs)
    ├── cross_module_fn.c  # Apache/TSL interface
    └── ...
```

### `/tsl` - Timescale License Features

```
tsl/
├── src/
│   ├── compression/           # Columnar compression
│   │   ├── compression.c      # Main compression logic
│   │   ├── create.c           # Compression setup
│   │   └── algorithms/        # Compression algorithms
│   │       ├── deltadelta.c   # For timestamps
│   │       ├── gorilla.c      # For floats
│   │       ├── dictionary.c   # For strings
│   │       ├── array.c        # Generic arrays
│   │       └── ...
│   │
│   ├── continuous_aggs/       # Continuous aggregates
│   │   ├── create.c           # CAGG creation
│   │   ├── refresh.c          # Refresh logic
│   │   ├── materialize.c      # Materialization
│   │   └── invalidation.c     # Invalidation tracking
│   │
│   ├── nodes/                 # Custom TSL executors
│   │   ├── gapfill/           # Time-series gap filling
│   │   ├── skip_scan/         # Skip scan optimization
│   │   └── vector_agg/        # Vectorized aggregation
│   │
│   ├── bgw_policy/            # Automated policies
│   │   ├── compression_api.c  # Compression policy
│   │   ├── retention_api.c    # Data retention
│   │   └── reorder_api.c      # Reorder optimization
│   │
│   ├── chunk_api.c            # Chunk manipulation API
│   ├── reorder.c              # Chunk reordering
│   └── init.c                 # TSL initialization
│
└── test/                      # TSL-specific tests
    ├── sql/                   # 234 SQL test files
    ├── expected/              # Expected outputs
    └── isolation/             # 28 concurrency tests
```

### `/sql` - Installation Scripts

```
sql/
├── pre_install/           # Pre-installation setup
├── updates/               # Migration scripts (70+ files)
│   ├── 2.0.0--2.0.1.sql
│   ├── 2.23.1--2.24.0.sql
│   └── ...
├── common/                # Shared SQL utilities
├── information_views.sql  # Information schema views
└── [46 installation scripts]
```

### `/test` - Test Suite

```
test/
├── sql/                   # 180 SQL regression tests
├── expected/              # Expected outputs (7.3MB)
├── isolation/             # 12 concurrency specs
│   └── specs/
├── src/                   # C unit tests
├── t/                     # TAP tests (Perl)
├── perl/                  # Perl test infrastructure
│   └── TimescaleNode.pm
└── [Test configuration files]
```

### `/cmake` - Build System

```
cmake/
├── FindPostgreSQL.cmake   # PostgreSQL detection
├── GenerateScripts.cmake  # Script generation
├── test-defs.cmake        # Test definitions
└── [Build configuration]
```

### `/.github` - CI/CD

```
.github/
├── workflows/             # 47+ GitHub Actions
│   ├── linux-build-and-test.yaml
│   ├── windows-build-and-test.yaml
│   ├── sanitizer-build-and-test.yaml
│   ├── pg_upgrade-test.yaml
│   ├── memory-tests.yaml
│   └── ...
└── [Issue templates, etc.]
```

## Key Files by Function

### Extension Entry Points
| File | Purpose |
|------|---------|
| `src/loader/loader.c` | Extension loading state machine |
| `src/extension.c` | Extension lifecycle management |
| `tsl/src/init.c` | TSL feature initialization |

### Data Management
| File | Purpose |
|------|---------|
| `src/hypertable.c` | Hypertable CRUD operations |
| `src/chunk.c` | Chunk lifecycle management |
| `src/dimension.c` | Dimension handling |
| `src/ts_catalog/*.c` | Metadata persistence |

### Query Processing
| File | Purpose |
|------|---------|
| `src/process_utility.c` | DDL command interception |
| `src/planner/planner.c` | Planner hook registration |
| `src/planner/expand_hypertable.c` | Chunk exclusion logic |

### Performance Features
| File | Purpose |
|------|---------|
| `src/cache.c` | Cache infrastructure |
| `tsl/src/compression/*.c` | Compression engine |
| `tsl/src/continuous_aggs/*.c` | Incremental aggregation |

### Background Processing
| File | Purpose |
|------|---------|
| `src/bgw/scheduler.c` | Job scheduling |
| `src/bgw/job.c` | Job execution |
| `tsl/src/bgw_policy/*.c` | Policy implementations |

## File Statistics

### By Directory (Lines of Code)

| Directory | LOC | Files | Description |
|-----------|-----|-------|-------------|
| `src/` | 41,976 | 52 .c + 57 .h | Apache core |
| `tsl/src/` | 36,772 | 80+ files | TSL features |
| `sql/` | 82,007 | 116+ files | Installation/migration |
| `test/` | 48,293 | 414 tests | Test suite |

### Largest Files

1. `src/process_utility.c` - 5,711 lines (DDL handling)
2. `src/chunk.c` - 5,548 lines (Chunk management)
3. `tsl/src/compression/compression.c` - 3,000+ lines
4. `src/hypertable.c` - 2,603 lines

## Module Dependencies

```
loader/
  └── extension.c
        └── cross_module_fn.c
              └── [Apache modules] ←→ [TSL modules]

User Query
  └── process_utility.c (DDL)
  └── planner/planner.c (DML)
        └── expand_hypertable.c
              └── chunk.c
                    └── ts_catalog/
```

## Build Artifacts

```
build/
├── timescaledb-X.Y.Z.so       # Apache extension
├── timescaledb-tsl-X.Y.Z.so   # TSL extension
└── sql/                       # Generated SQL scripts
```

## Navigation Tips

1. **Start with hooks**: `src/planner/planner.c:ts_planner_main()` registers all hooks
2. **Follow the cache**: Most operations check `src/hypertable_cache.c` first
3. **Trace DDL**: `src/process_utility.c:process_utility_handler()` handles all DDL
4. **Understand chunks**: `src/chunk.c:ts_chunk_find_or_create_without_cuts()` is called on every INSERT
