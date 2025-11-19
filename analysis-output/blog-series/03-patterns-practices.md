# Patterns and Practices in TimescaleDB

> **Analysis based on commit:** [`6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`](https://github.com/timescale/timescaledb/tree/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0)

## What You'll Learn

- The design patterns that make TimescaleDB maintainable and performant
- How caching is implemented with reference counting
- Error handling and memory management patterns
- The dependency injection pattern for Apache/TSL separation

## Introduction

A codebase with 150,000+ lines of C needs clear patterns to stay maintainable. TimescaleDB employs several well-established patterns adapted for PostgreSQL's environment. Understanding these patterns helps you navigate the code and contribute effectively.

## Reference-Counted Caching

The most important pattern in TimescaleDB is its caching system. Nearly every operation starts with a cache lookup.

### The Problem

Looking up hypertable metadata requires catalog scans—expensive operations. But caching in a database is tricky:
- Multiple transactions might access the same data
- Schema changes must invalidate caches
- Memory must be managed carefully

### The Solution: Reference Counting with Pinning

TimescaleDB's cache uses reference counting to track usage and prevent premature freeing:

```c
// From src/cache.c
// https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cache.c

typedef struct CacheEntry {
    void *data;
    int refcount;          // Number of active users
    bool valid;            // Still valid?
    // ...
} CacheEntry;

// Get an entry (increments refcount)
CacheEntry *
cache_get(Cache *cache, CacheKey *key) {
    CacheEntry *entry = hash_search(cache->htab, key, ...);
    if (entry) {
        entry->refcount++;
        return entry;
    }
    return NULL;
}

// Release an entry (decrements refcount)
void
cache_release(Cache *cache, CacheEntry *entry) {
    entry->refcount--;
    if (entry->refcount == 0 && !entry->valid) {
        // Safe to free now
        cache_remove(cache, entry);
    }
}
```

### The Pin Pattern

For long-running operations, entries are "pinned" to prevent invalidation:

```c
// Pin entry for duration of operation
Hypertable *ht = ts_hypertable_cache_get_entry(cache, relid);
ts_cache_pin(cache, ht);

// ... long operation ...

// Release pin when done
ts_cache_release(cache, ht);
```

This pattern appears throughout the codebase:
- Hypertable cache (`src/hypertable_cache.c`)
- Chunk cache
- Connection cache

### Invalidation

Caches are invalidated on catalog changes through PostgreSQL's invalidation system:

```c
// Register for invalidation callbacks
CacheRegisterRelcacheCallback(cache_invalidate_callback, ...);

static void
cache_invalidate_callback(Datum arg, Oid relid) {
    // Mark entries as invalid
    // Actual removal happens when refcount hits 0
}
```

## The Hook Chain Pattern

We covered hooks in the architecture post, but the pattern deserves more attention. TimescaleDB implements the **Decorator Pattern** for PostgreSQL hooks.

### The Pattern

```c
// 1. Save previous hook
static planner_hook_type prev_planner_hook = NULL;

void _init(void) {
    prev_planner_hook = planner_hook;
    planner_hook = my_planner_hook;
}

// 2. Call previous hook in implementation
static PlannedStmt *
my_planner_hook(Query *parse, ...) {
    // Do my work first (or after)

    // Then call previous
    if (prev_planner_hook)
        return prev_planner_hook(parse, ...);
    else
        return standard_planner(parse, ...);
}
```

### Why This Matters

- **Composability**: Multiple extensions can use the same hook
- **Robustness**: If TimescaleDB doesn't handle something, it falls through
- **Debugging**: Each layer can log what it's doing

## Dependency Injection: Cross-Module Functions

The separation between Apache and TSL code is implemented through a form of dependency injection using function pointers.

### The Interface

From [`src/cross_module_fn.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cross_module_fn.h):

```c
typedef struct CrossModuleFunctions {
    // Compression functions
    bool (*process_compress_table)(AlterTableCmd *, Hypertable *);
    Datum (*compress_chunk)(PG_FUNCTION_ARGS);

    // Continuous aggregate functions
    void (*continuous_agg_refresh)(const CaggRefreshState *, ...);

    // 50+ more function pointers
} CrossModuleFunctions;

// Global pointer to current implementations
extern TSDLLEXPORT CrossModuleFunctions *ts_cm_functions;
```

### Default Implementations

The Apache code provides defaults that return errors:

```c
// From src/cross_module_fn.c
static bool
error_no_tsl_feature(AlterTableCmd *cmd, Hypertable *ht) {
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("feature requires TimescaleDB Enterprise")));
    return false;
}

TSDLLEXPORT CrossModuleFunctions ts_cm_functions_default = {
    .process_compress_table = error_no_tsl_feature,
    // ...
};
```

### TSL Override

When the TSL module loads, it replaces defaults with real implementations:

```c
// From tsl/src/init.c
CrossModuleFunctions tsl_cm_functions = {
    .process_compress_table = tsl_process_compress_table,
    .compress_chunk = tsl_compress_chunk,
    // ... real implementations
};

void
_PG_init(void) {
    // Replace default with TSL implementations
    ts_cm_functions = &tsl_cm_functions;
}
```

### Benefits

- **Clean separation**: Apache code compiles without TSL
- **Runtime flexibility**: TSL can be loaded/unloaded
- **Testability**: Easy to mock TSL functions

## Memory Management Patterns

PostgreSQL uses **memory contexts**—hierarchical pools that can be freed all at once. TimescaleDB follows this pattern carefully.

### Per-Operation Contexts

```c
// Create context for operation
MemoryContext opctx = AllocSetContextCreate(
    CurrentMemoryContext,
    "Compression",
    ALLOCSET_DEFAULT_SIZES
);

// Switch to it
MemoryContext old = MemoryContextSwitchTo(opctx);

// Do work - all allocations go to opctx
process_batch();

// Switch back and clean up
MemoryContextSwitchTo(old);
MemoryContextDelete(opctx);  // Frees everything at once
```

### Per-Tuple Context Reset

For batch operations, TimescaleDB resets context per tuple to prevent memory bloat:

```c
// From compression code
MemoryContext per_tuple_ctx = AllocSetContextCreate(...);

while ((tuple = get_next_tuple()) != NULL) {
    MemoryContext old = MemoryContextSwitchTo(per_tuple_ctx);

    // Process tuple
    compress_tuple(tuple);

    MemoryContextSwitchTo(old);
    MemoryContextReset(per_tuple_ctx);  // Free without full delete
}
```

This keeps memory usage O(1) instead of O(n) for large batches.

## Error Handling Patterns

PostgreSQL uses a setjmp/longjmp-based exception system. TimescaleDB follows established patterns.

### Error Reporting

```c
// From throughout the codebase
ereport(ERROR,
        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
         errmsg("chunk interval must be positive"),
         errhint("Specify an interval greater than zero")));
```

The `ereport` macro:
- Sets error code (for programmatic handling)
- Sets message (for users)
- Optionally adds hints, details, context

### Try-Catch Pattern

```c
// Using PG_TRY/PG_CATCH
PG_TRY();
{
    // Risky operation
    do_something_that_might_fail();
}
PG_CATCH();
{
    // Clean up on error
    release_resources();
    PG_RE_THROW();  // Re-raise after cleanup
}
PG_END_TRY();
```

### Guard Clauses

TimescaleDB uses early returns for validation:

```c
Chunk *
ts_chunk_get_by_id(int32 chunk_id, bool missing_ok) {
    // Guard: validate input
    if (chunk_id <= 0) {
        if (missing_ok)
            return NULL;
        ereport(ERROR, (errmsg("invalid chunk id")));
    }

    // Main logic
    return chunk_scan_by_id(chunk_id);
}
```

## The Catalog Pattern

TimescaleDB stores metadata in 23 catalog tables (similar to PostgreSQL's system catalogs).

### Catalog Definition

From [`src/ts_catalog/catalog.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/ts_catalog/catalog.h):

```c
// Table definitions
typedef enum CatalogTable {
    HYPERTABLE = 0,
    DIMENSION,
    DIMENSION_SLICE,
    CHUNK,
    CHUNK_CONSTRAINT,
    // ... 18 more
    _MAX_CATALOG_TABLES
} CatalogTable;

// Column definitions for each table
typedef struct FormData_hypertable {
    int32 id;
    NameData schema_name;
    NameData table_name;
    // ...
} FormData_hypertable;
```

### Catalog Access Pattern

```c
// Scan catalog for hypertable
ScanIterator iterator = ts_scan_iterator_create(
    HYPERTABLE,           // Which catalog table
    AccessShareLock,      // Lock mode
    CurrentMemoryContext
);

ts_scan_iterator_set_index(
    &iterator,
    HYPERTABLE_ID_INDEX,  // Which index
    1,                    // Number of keys
    key                   // Search key
);

while (ts_scan_iterator_next(&iterator)) {
    FormData_hypertable *fd = ts_scan_iterator_tuple(&iterator);
    // Process hypertable
}

ts_scan_iterator_close(&iterator);
```

This pattern provides:
- Consistent access across all catalogs
- Proper lock management
- Index-optimized lookups

## Testing Patterns

TimescaleDB has comprehensive testing patterns worth highlighting.

### SQL Regression Tests

Tests are SQL files with expected output:

```sql
-- test/sql/create_hypertable.sql
\set ON_ERROR_STOP 0
-- Test error case
SELECT create_hypertable('nonexistent', 'time');
\set ON_ERROR_STOP 1

-- Test success case
CREATE TABLE test(time TIMESTAMPTZ);
SELECT create_hypertable('test', 'time');

-- Verify
SELECT * FROM _timescaledb_catalog.hypertable;
```

### Isolation Tests

For concurrency testing:

```sql
-- test/isolation/specs/concurrent_add_dimension.spec
setup {
    CREATE TABLE dim_test(time TIMESTAMPTZ, device int);
    SELECT create_hypertable('dim_test', 'time');
}

session "s1"
step "add_dim1" { SELECT add_dimension('dim_test', 'device', 4); }

session "s2"
step "add_dim2" { SELECT add_dimension('dim_test', 'device', 4); }

permutation "add_dim1" "add_dim2"
```

### Version-Specific Expected Output

PostgreSQL versions have different output. TimescaleDB handles this:

```
test/expected/
├── query-15.out
├── query-16.out
├── query-17.out
└── query-18.out
```

## Configuration Pattern (GUCs)

TimescaleDB uses PostgreSQL's GUC system for configuration:

```c
// From src/guc.c
DefineCustomIntVariable(
    "timescaledb.max_cached_chunks_per_hypertable",
    "Maximum cached chunks per hypertable",
    NULL,
    &ts_guc_max_cached_chunks_per_hypertable,
    100,          // Default
    0,            // Min
    65536,        // Max
    PGC_USERSET,  // Context
    0,            // Flags
    NULL,         // Check hook
    NULL,         // Assign hook
    NULL          // Show hook
);
```

This gives users familiar PostgreSQL-style configuration:

```sql
SET timescaledb.max_cached_chunks_per_hypertable = 200;
```

## Key Takeaways

1. **Reference-counted caching** provides thread-safe, invalidation-aware caching with the pin pattern for long operations.

2. **Hook chaining** enables multiple extensions to coexist by saving and calling previous hooks.

3. **Cross-module function pointers** provide clean dependency injection between Apache and TSL code.

4. **Memory contexts** with per-tuple reset keep memory usage bounded during batch operations.

5. **Catalog pattern** provides consistent, index-optimized access to all metadata tables.

## Next Steps

In the next post, we'll examine how TimescaleDB optimizes queries through chunk exclusion, custom executor nodes, and aggregate optimization.

## Code References

- Cache implementation: [`src/cache.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cache.c)
- Hypertable cache: [`src/hypertable_cache.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/hypertable_cache.c)
- Cross-module functions: [`src/cross_module_fn.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/cross_module_fn.h)
- Catalog definitions: [`src/ts_catalog/catalog.h`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/ts_catalog/catalog.h)
- GUC configuration: [`src/guc.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/guc.c)
