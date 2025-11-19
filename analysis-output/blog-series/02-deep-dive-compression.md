# Deep Dive: TimescaleDB's Compression Engine

> **Analysis based on commit:** [`6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`](https://github.com/timescale/timescaledb/tree/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0)

## What You'll Learn

- How TimescaleDB's columnar compression achieves 85-95% storage reduction
- The specialized algorithms used for different data types
- How queries work on compressed data
- Trade-offs between compression ratio, query speed, and write performance

## Introduction

Storage costs and query performance are perennial concerns for time-series databases. TimescaleDB addresses both through its compression feature—converting row-based PostgreSQL tables into a columnar format with specialized compression algorithms.

But this isn't just "gzip for your database." TimescaleDB uses type-specific algorithms that understand time-series patterns, achieving compression ratios that generic algorithms can't match. Let's explore how it works.

## The Compression Model

Traditional row-based storage looks like this:

```
Row 1: [time1, device1, temp1, humidity1]
Row 2: [time2, device1, temp2, humidity2]
Row 3: [time3, device1, temp3, humidity3]
...
```

TimescaleDB's compressed format is columnar:

```
Segment (device1):
  time_column:     [compressed: time1, time2, time3, ...]
  temp_column:     [compressed: temp1, temp2, temp3, ...]
  humidity_column: [compressed: humidity1, humidity2, humidity3, ...]
  metadata:        {min_time, max_time, count}
```

This columnar layout enables:
- **Better compression**: Similar values stored together compress better
- **Column pruning**: Queries only decompress needed columns
- **Batch filtering**: Metadata enables skipping entire segments

## Compression Algorithms

TimescaleDB doesn't use a single compression algorithm. It selects the best algorithm for each column's data type.

### DeltaDelta: For Timestamps

Time-series timestamps have a predictable pattern—they're usually evenly spaced. DeltaDelta exploits this:

```
Timestamps:    1000, 1010, 1020, 1030, 1040
First delta:   10,   10,   10,   10
Second delta:  0,    0,    0
```

When the interval is constant, the second-order delta is zero—which compresses extremely well.

From [`tsl/src/compression/algorithms/deltadelta.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/deltadelta.c):

```c
// Encoding: store deltas of deltas
static void
deltadelta_compress(int64 *values, int count, StringInfo output) {
    int64 prev = 0;
    int64 prev_delta = 0;

    for (int i = 0; i < count; i++) {
        int64 delta = values[i] - prev;
        int64 delta_delta = delta - prev_delta;

        // Use variable-length encoding for delta_delta
        write_varint(output, zigzag_encode(delta_delta));

        prev = values[i];
        prev_delta = delta;
    }
}
```

**Compression ratio**: Up to 95% for regular timestamps

### Gorilla: For Floating-Point Values

Gorilla compression (from Facebook's time-series database) exploits the fact that adjacent metric values are often similar:

```
Temperature: 23.5, 23.6, 23.5, 23.7
XOR deltas:  small, small, small (few bits differ)
```

The algorithm:
1. XOR each value with the previous
2. Encode the XOR result using bit-level compression
3. Store leading zeros, meaningful bits, and trailing zeros

From [`tsl/src/compression/algorithms/gorilla.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/gorilla.c):

```c
// Simplified Gorilla encoding
static void
gorilla_compress_float(float8 *values, int count, ...) {
    uint64 prev_bits = 0;

    for (int i = 0; i < count; i++) {
        uint64 curr_bits = float8_to_bits(values[i]);
        uint64 xor_result = curr_bits ^ prev_bits;

        if (xor_result == 0) {
            // Same as previous - encode as single bit
            write_bit(output, 0);
        } else {
            // Different - encode XOR with position info
            encode_xor(output, xor_result);
        }

        prev_bits = curr_bits;
    }
}
```

**Compression ratio**: 70-85% for typical metrics

### Dictionary: For Low-Cardinality Strings

For columns with repeated string values (device names, status codes), dictionary encoding works well:

```
Values:   ["sensor_a", "sensor_b", "sensor_a", "sensor_a"]
Dictionary: {0: "sensor_a", 1: "sensor_b"}
Encoded:  [0, 1, 0, 0]
```

From [`tsl/src/compression/algorithms/dictionary.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/dictionary.c):

```c
typedef struct DictionaryCompressor {
    StringInfo dict;              // String storage
    HTAB *dictionary;             // Hash table for lookup
    int num_entries;              // Dictionary size
} DictionaryCompressor;
```

**Compression ratio**: Depends on cardinality—excellent for low cardinality

### Array: Generic Fallback

For data types without specialized algorithms, Array compression stores values as a PostgreSQL array with optional TOAST compression:

**Compression ratio**: 20-50%, depending on data

## Segment-By and Order-By

Compression isn't applied row-by-row. Data is first grouped and sorted:

```sql
ALTER TABLE metrics SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'device_id',
    timescaledb.compress_orderby = 'time DESC'
);
```

- **Segment-by**: Group rows by these columns (each unique combination becomes a segment)
- **Order-by**: Sort rows within each segment (improves delta encoding)

This creates segments like:
```
Segment (device_id = 'sensor_a'):
  1000 rows, sorted by time DESC
  Compressed columns with min/max metadata
```

The segment-by choice dramatically affects:
- **Compression ratio**: More rows per segment = better compression
- **Query performance**: Queries filtering on segment-by columns skip entire segments

## The Compression Process

When you compress a chunk (manually or via policy), here's what happens:

```c
// Simplified from tsl/src/compression/compression.c
void
compress_chunk(Oid chunk_relid) {
    // 1. Create compressed chunk table
    Oid compressed_relid = create_compressed_chunk(...);

    // 2. Scan original chunk
    HeapScanDesc scan = heap_beginscan(chunk_relid, ...);

    // 3. Group by segment columns, sort by order columns
    Tuplesortstate *sort = tuplesort_begin_heap(...);
    while ((tuple = heap_getnext(scan, ...)) != NULL) {
        tuplesort_puttuple(sort, tuple);
    }
    tuplesort_performsort(sort);

    // 4. Batch into groups of 1000 rows
    while (get_next_batch(&batch, 1000)) {
        // 5. Compress each column with appropriate algorithm
        for (int col = 0; col < ncols; col++) {
            compressed[col] = compress_column(batch, col);
        }

        // 6. Write compressed segment
        write_compressed_segment(compressed_relid, compressed);
    }

    // 7. Drop original data
    truncate_table(chunk_relid);
}
```

The batch size of 1000 rows balances:
- Compression efficiency (more rows = better patterns)
- Memory usage (~1.1MB working set per batch)
- Decompression granularity (smaller batches = faster filtering)

## Querying Compressed Data

Here's where it gets interesting. How do you query columnar data in a row-based database?

### The DecompressChunk Node

TimescaleDB adds a custom executor node that decompresses on-the-fly:

```sql
EXPLAIN SELECT * FROM metrics WHERE time > '2024-01-01';

->  Custom Scan (DecompressChunk)
      ->  Seq Scan on _compressed_hyper_1_1_chunk
          Filter: (_ts_meta_min_1 > '2024-01-01')
```

The planner inserts a DecompressChunk node above the scan:

```c
// From tsl/src/nodes/decompress_chunk/
typedef struct DecompressChunkState {
    CustomScanState css;
    TupleTableSlot *decompressed_slot;
    BatchState current_batch;
    // ...
} DecompressChunkState;
```

### Batch Filtering

The key optimization is **batch filtering using metadata**. Each compressed segment stores min/max values:

```c
// Check if segment can be skipped
if (segment_max_time < query_min_time) {
    // Skip entire segment (1000 rows) without decompressing!
    continue;
}
```

This is huge for range queries. If you're querying the last hour and have a year of data, you might skip 99% of segments without decompression.

### Lazy Column Decompression

Currently, all columns in a segment are decompressed together. Future optimization could decompress only requested columns:

```sql
-- Only need 'time' and 'temperature'
SELECT time, temperature FROM metrics WHERE ...

-- Ideal: only decompress those two columns
-- Current: decompresses all columns in segment
```

## Performance Characteristics

### Write Performance

Compression adds overhead:
- **Grouping and sorting**: O(n log n)
- **Compression**: O(n) but with per-algorithm cost
- **Typical time**: 10-100ms per chunk

This is why compression is done asynchronously via policies on older data, not on insert.

### Read Performance

It depends:
- **Selective queries** (small time range): Faster due to batch skipping
- **Full scans**: Slower due to decompression overhead
- **Aggregate queries**: Can be much faster with partial aggregation

### Storage Reduction

Real-world results:
- **IoT sensor data**: 90-95% reduction
- **Application metrics**: 85-90% reduction
- **Logs with varied content**: 70-80% reduction

## Trade-Offs and Design Decisions

### Why Chunk-Level Compression?

TimescaleDB compresses entire chunks, not individual rows. This enables:
- Asynchronous compression (no write path impact)
- Better compression (more data = better patterns)
- Simple decompression (whole-segment at a time)

But it means:
- Updates require decompress/modify/recompress
- Mixed compressed/uncompressed data complicates queries

### Why Custom Algorithms?

Generic algorithms (LZ4, zstd) achieve 40-60% on time-series data. TimescaleDB's algorithms achieve 85-95% because they understand the patterns:
- Timestamps: Regular intervals → DeltaDelta
- Metrics: Similar values → Gorilla
- Categories: Repeated strings → Dictionary

The trade-off is implementation complexity and maintenance burden.

### Why 1000-Row Batches?

This balances:
- **Compression**: Larger batches compress better
- **Memory**: Smaller batches use less RAM
- **Granularity**: Smaller batches enable finer filtering

Facebook's Gorilla paper used similar batch sizes for the same reasons.

## Practical Usage

### Enabling Compression

```sql
-- Enable compression on hypertable
ALTER TABLE metrics SET (
    timescaledb.compress,
    timescaledb.compress_segmentby = 'device_id',
    timescaledb.compress_orderby = 'time DESC'
);

-- Compress a specific chunk
SELECT compress_chunk('_timescaledb_internal._hyper_1_1_chunk');

-- Or set up automatic compression
SELECT add_compression_policy('metrics', INTERVAL '7 days');
```

### Choosing Segment-By Columns

Good choices:
- Columns frequently in WHERE clauses
- Columns with moderate cardinality (10s to 1000s)

Bad choices:
- High-cardinality columns (too many small segments)
- Columns never filtered on (no benefit)

### Monitoring Compression

```sql
-- View compression statistics
SELECT * FROM hypertable_compression_stats('metrics');

-- Check compression ratio
SELECT
    pg_size_pretty(before_compression_total_bytes) as before,
    pg_size_pretty(after_compression_total_bytes) as after,
    round(1 - (after_compression_total_bytes::numeric /
               before_compression_total_bytes), 2) as ratio
FROM hypertable_compression_stats('metrics');
```

## Key Takeaways

1. **Columnar compression** stores similar values together, enabling type-specific algorithms that achieve 85-95% compression.

2. **Algorithm selection is automatic** based on column data type—DeltaDelta for timestamps, Gorilla for floats, Dictionary for strings.

3. **Segment-by columns** determine how data is grouped; choose columns you frequently filter on.

4. **Batch filtering** skips entire compressed segments using min/max metadata—critical for range query performance.

5. **Compression is asynchronous**—done via policies on older data to avoid write path overhead.

## Next Steps

In the next post, we'll explore the design patterns used throughout TimescaleDB, including caching strategies, error handling, and the cross-module architecture.

## Code References

- Main compression logic: [`tsl/src/compression/compression.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/compression.c)
- DeltaDelta algorithm: [`tsl/src/compression/algorithms/deltadelta.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/deltadelta.c)
- Gorilla algorithm: [`tsl/src/compression/algorithms/gorilla.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/gorilla.c)
- Dictionary algorithm: [`tsl/src/compression/algorithms/dictionary.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/compression/algorithms/dictionary.c)
- DecompressChunk node: [`tsl/src/nodes/decompress_chunk/`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/nodes/decompress_chunk/)
