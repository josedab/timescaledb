# TimescaleDB Dependency Graph

> **Analysis based on commit:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## External Dependencies

### Required Dependencies

| Dependency | Version | Purpose | License |
|------------|---------|---------|---------|
| PostgreSQL | 15.10 - 18.1 | Database engine | PostgreSQL License |
| CMake | 3.15+ | Build system | BSD-3 |
| C11 Compiler | GCC/Clang/MSVC | Compilation | Various |

### Optional Dependencies

| Dependency | Version | Purpose | Required When |
|------------|---------|---------|---------------|
| OpenSSL | 1.0+ | SSL/TLS support | PG built with SSL |
| libpq | (with PG) | Database client | TSL on Unix |
| flex | any | Lexer generation | Building from source |
| bison | any | Parser generation | Building from source |

### Development Dependencies

| Dependency | Purpose | Used In |
|------------|---------|---------|
| clang-format 14+ | C code formatting | CI |
| cmake-format | CMake formatting | CI |
| perltidy | Perl formatting | CI |
| Perl 5.8+ | Test framework | Testing |
| IPC::Run | Process control | Testing |
| Test::Most | Test assertions | Testing |
| Python 3 | CI scripts | CI/CD |
| testgres | Cluster testing | CI |

## Internal Module Dependencies

### Module Dependency Graph

```
                    ┌─────────────┐
                    │   loader    │
                    └──────┬──────┘
                           │
                    ┌──────▼──────┐
                    │  extension  │
                    └──────┬──────┘
                           │
              ┌────────────┼────────────┐
              │            │            │
       ┌──────▼──────┐  ┌──▼───┐  ┌─────▼─────┐
       │   planner   │  │ guc  │  │ telemetry │
       └──────┬──────┘  └──────┘  └───────────┘
              │
    ┌─────────┼─────────┬─────────┐
    │         │         │         │
┌───▼───┐ ┌───▼───┐ ┌───▼───┐ ┌───▼───┐
│ chunk │ │ cache │ │catalog│ │ bgw   │
└───┬───┘ └───┬───┘ └───┬───┘ └───────┘
    │         │         │
    └─────────┴────┬────┘
                   │
            ┌──────▼──────┐
            │cross_module │
            └──────┬──────┘
                   │
        ┌──────────┼──────────┐
        │          │          │
   ┌────▼────┐ ┌───▼───┐ ┌────▼────┐
   │compress │ │ cagg  │ │policies │
   └─────────┘ └───────┘ └─────────┘
        TSL        TSL        TSL
```

### Core Module Relationships

#### Loader → Extension
The loader initializes the extension and manages the lifecycle state machine.

```c
// src/loader/loader.c
post_parse_analyze_hook → ts_extension_load_only()
```

#### Extension → Cross-Module
Extension initializes the cross-module function table that bridges Apache and TSL.

```c
// src/cross_module_fn.c
TSDLLEXPORT CrossModuleFunctions ts_cm_functions_default = { ... }
```

#### Planner → Chunk/Cache
Query planner accesses chunks through the cache layer.

```c
// src/planner/planner.c
ts_planner_main() → ts_hypertable_cache_get() → ts_chunk_find()
```

#### Catalog → All Modules
All modules access metadata through the catalog layer.

```c
// src/ts_catalog/catalog.h
23 catalog tables accessed by all modules
```

### Apache ↔ TSL Interface

The cross-module system allows TSL to override Apache defaults:

```c
// src/cross_module_fn.h
typedef struct CrossModuleFunctions {
    // 50+ function pointers
    void (*create_upper_paths_hook)(PlannerInfo *, ...);
    bool (*process_compress_table)(AlterTableCmd *, ...);
    void (*continuous_agg_refresh)(const CaggRefreshState *, ...);
    // ...
} CrossModuleFunctions;
```

**Key Integration Points:**

| Function Group | Apache Default | TSL Override |
|----------------|----------------|--------------|
| Compression | No-op | Full implementation |
| Continuous Aggs | Error | Full implementation |
| Data Tiering | Error | Full implementation |
| Policies | Basic | Extended |

## Data Flow Dependencies

### INSERT Path

```
INSERT Statement
      │
      ▼
┌─────────────────┐
│ process_utility │ (DDL check)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ planner/planner │ (Plan modification)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│chunk_tuple_rout │ (Chunk routing)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│   hypertable    │ (Find/create chunk)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│     chunk       │ (Physical insert)
└─────────────────┘
```

### SELECT Path

```
SELECT Statement
      │
      ▼
┌─────────────────┐
│ planner/planner │ (Hook intercept)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│expand_hypertable│ (Chunk exclusion)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│hypertable_cache │ (Metadata lookup)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│  chunk_append   │ (Runtime filter)
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│PostgreSQL Exec  │ (Scan chunks)
└─────────────────┘
```

## Build Dependency Graph

### CMake Target Dependencies

```
timescaledb (main)
├── timescaledb-loader
├── timescaledb-functions
│   ├── hypertable
│   ├── chunk
│   ├── dimension
│   ├── cache
│   ├── planner
│   ├── bgw
│   └── ...
└── timescaledb-tsl
    ├── compression
    ├── continuous_aggs
    ├── policies
    └── ...
```

### Library Build Order

1. **PostgreSQL Server** (external)
2. **timescaledb-loader.so** (loader module)
3. **timescaledb-X.Y.Z.so** (main Apache module)
4. **timescaledb-tsl-X.Y.Z.so** (TSL module)

## Test Dependencies

### Test Framework Stack

```
┌─────────────────┐
│   CMake/CTest   │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│   pg_regress    │ (PostgreSQL test runner)
└────────┬────────┘
         │
    ┌────┴────┐
    │         │
    ▼         ▼
┌───────┐ ┌───────┐
│  SQL  │ │  TAP  │
│ Tests │ │ Tests │
└───────┘ └───────┘
```

### Test Isolation

```
Test Database
├── Roles (super_user, default_perm_user, ...)
├── Tablespaces (TEST_TABLESPACE1-3)
└── Schemas (_timescaledb_*)
```

## Version Compatibility Matrix

### PostgreSQL Version Dependencies

| Feature | PG 15 | PG 16 | PG 17 | PG 18 |
|---------|-------|-------|-------|-------|
| Core | Yes | Yes | Yes | Yes |
| Compression | Yes | Yes | Yes | Yes |
| CAGG | Yes | Yes | Yes | Yes |
| MERGE | No | Yes | Yes | Yes |
| FakeTime | No | Yes | Yes | Yes |

### Deprecated API Handling

The `src/compat/` directory provides version abstractions:

```c
// src/compat/compat.h
#if PG_VERSION_NUM >= 160000
    // PG16+ code
#else
    // Older PG code
#endif
```

## Circular Dependency Avoidance

TimescaleDB carefully avoids circular dependencies through:

1. **Layered Architecture**: Lower layers don't depend on higher layers
2. **Function Pointers**: Cross-module calls through indirection
3. **Forward Declarations**: Used extensively in headers

### Dependency Rules

| Module | Can Depend On | Cannot Depend On |
|--------|---------------|------------------|
| loader | PostgreSQL only | extension, planner |
| extension | loader | planner, chunk |
| planner | extension, cache | bgw |
| chunk | catalog, cache | planner |
| TSL modules | All Apache | - |

## Package Dependencies

### Linux (APT/RPM)

```
timescaledb-2-postgresql-16
├── postgresql-16
├── libc6
└── libssl (if PG built with SSL)
```

### macOS (Homebrew)

```
timescaledb
├── postgresql@16
└── openssl (if needed)
```

### Windows (MSI)

```
timescaledb-16
├── postgresql-16
└── Visual C++ Runtime
```

## Recommendations

### Dependency Management

1. **Keep dependencies minimal**: Only PostgreSQL required
2. **Version carefully**: Support last 4 major PG versions
3. **Document clearly**: Track all optional dependencies

### Architecture

1. **Maintain layering**: Avoid upward dependencies
2. **Use cross-module**: Keep Apache/TSL boundary clean
3. **Cache aggressively**: Reduce cross-module calls
