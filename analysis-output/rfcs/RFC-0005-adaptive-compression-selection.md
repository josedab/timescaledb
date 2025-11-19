# RFC-0005: Adaptive Compression Algorithm Selection

**Status:** Draft
**Author:** Analysis Team
**Created:** 2025-11-19
**Commit Reference:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Summary

Implement adaptive compression algorithm selection that analyzes sample data to choose the optimal algorithm instead of selecting based solely on data type.

## Motivation

Current algorithm selection is based on data type:
- TIMESTAMPTZ → DeltaDelta
- FLOAT8 → Gorilla
- TEXT → Dictionary

But optimal selection depends on actual data characteristics:
- Irregular timestamps compress poorly with DeltaDelta
- High-cardinality strings compress poorly with Dictionary
- Some numeric patterns suit different algorithms

### Problems Solved

1. **Suboptimal compression**: Type-based selection misses data patterns
2. **Wasted storage**: Poor algorithm choice = worse ratio
3. **Manual tuning**: Users must guess optimal settings

### Expected Benefits

- 10-30% better compression ratios
- Automatic optimization without user tuning
- Better match between algorithm and data characteristics

## Detailed Design

### Data Analysis Phase

Before compression, sample the data to determine characteristics:

```c
typedef struct ColumnStats {
    int64 count;
    int64 null_count;
    int64 distinct_count;

    // For numeric columns
    double min_value;
    double max_value;
    double avg_delta;        // Average difference between values
    double delta_variance;   // How regular are differences?

    // For string columns
    int64 total_length;
    int64 max_length;
    int64 avg_length;
} ColumnStats;

static ColumnStats *
analyze_column(Relation rel, AttrNumber attnum, int sample_size) {
    ColumnStats *stats = palloc0(sizeof(ColumnStats));

    // Sample rows
    HeapTuple *sample = sample_rows(rel, sample_size);

    for (int i = 0; i < sample_size; i++) {
        Datum value = heap_getattr(sample[i], attnum, ...);

        // Update statistics
        update_stats(stats, value);
    }

    // Compute derived statistics
    stats->delta_variance = compute_variance(stats);

    return stats;
}
```

### Algorithm Scoring

Score each algorithm for the column based on statistics:

```c
typedef struct AlgorithmScore {
    CompressionAlgorithm algo;
    double score;           // Higher is better
    double estimated_ratio; // Predicted compression ratio
} AlgorithmScore;

static AlgorithmScore *
score_algorithms(ColumnStats *stats, Oid typid) {
    AlgorithmScore *scores = palloc(sizeof(AlgorithmScore) * NUM_ALGORITHMS);

    // Score DeltaDelta (good for regular intervals)
    scores[0].algo = COMPRESSION_DELTADELTA;
    scores[0].score = score_deltadelta(stats);
    // High score if delta_variance is low (regular intervals)
    // scores[0].score = 1.0 / (1.0 + stats->delta_variance);

    // Score Gorilla (good for similar consecutive values)
    scores[1].algo = COMPRESSION_GORILLA;
    scores[1].score = score_gorilla(stats);
    // High score if consecutive values have few different bits

    // Score Dictionary (good for low cardinality)
    scores[2].algo = COMPRESSION_DICTIONARY;
    scores[2].score = score_dictionary(stats);
    // High score if distinct_count << count
    // scores[2].score = 1.0 - (stats->distinct_count / stats->count);

    // Score Array (fallback)
    scores[3].algo = COMPRESSION_ARRAY;
    scores[3].score = 0.5;  // Baseline

    return scores;
}
```

### Algorithm Selection Logic

```c
static CompressionAlgorithm
select_best_algorithm(ColumnStats *stats, Oid typid) {
    AlgorithmScore *scores = score_algorithms(stats, typid);

    // Find highest score
    CompressionAlgorithm best = COMPRESSION_ARRAY;
    double best_score = 0;

    for (int i = 0; i < NUM_ALGORITHMS; i++) {
        // Check if algorithm is applicable to this type
        if (!algorithm_supports_type(scores[i].algo, typid))
            continue;

        if (scores[i].score > best_score) {
            best_score = scores[i].score;
            best = scores[i].algo;
        }
    }

    return best;
}
```

### Integration with Compression

Modify compression to use adaptive selection:

```c
void
compress_chunk_adaptive(Oid chunk_relid) {
    Relation rel = table_open(chunk_relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);

    // Analyze each column
    CompressionAlgorithm *algorithms =
        palloc(sizeof(CompressionAlgorithm) * tupdesc->natts);

    for (int i = 0; i < tupdesc->natts; i++) {
        ColumnStats *stats = analyze_column(rel, i + 1, SAMPLE_SIZE);
        algorithms[i] = select_best_algorithm(stats, tupdesc->attrs[i].atttypid);

        // Log selection for debugging
        elog(DEBUG1, "Column %s: selected %s (score: %.2f)",
             NameStr(tupdesc->attrs[i].attname),
             algorithm_name(algorithms[i]),
             best_score);
    }

    // Proceed with compression using selected algorithms
    compress_with_algorithms(rel, algorithms);

    table_close(rel, AccessShareLock);
}
```

### Configuration

```sql
-- Enable adaptive selection (default: type-based)
ALTER TABLE metrics SET (
    timescaledb.compress_algorithm_selection = 'adaptive'
);

-- Or per-column override
ALTER TABLE metrics SET (
    timescaledb.compress_algorithm_column_temperature = 'gorilla',
    timescaledb.compress_algorithm_column_status = 'dictionary'
);
```

### Metadata Storage

Store selected algorithms for future reference:

```sql
-- In _timescaledb_catalog.compression_settings
ALTER TABLE compression_settings ADD COLUMN
    selected_algorithms JSONB;

-- Example:
-- {"time": "deltadelta", "temperature": "gorilla", "status": "dictionary"}
```

## Example Usage

### Scenario 1: Irregular Timestamps

```sql
-- Data with irregular timestamps
INSERT INTO events (time, ...) VALUES
    ('2024-01-01 10:00:00'),
    ('2024-01-01 10:00:05'),  -- 5s gap
    ('2024-01-01 10:02:00'),  -- 115s gap
    ('2024-01-01 10:02:01');  -- 1s gap

-- Type-based: DeltaDelta → Poor compression (high variance)
-- Adaptive: Array → Better compression for irregular data
```

### Scenario 2: High-Cardinality Strings

```sql
-- UUIDs as strings
INSERT INTO logs (id, ...) VALUES
    ('550e8400-e29b-41d4-a716-446655440000'),
    ('6ba7b810-9dad-11d1-80b4-00c04fd430c8'),
    ...

-- Type-based: Dictionary → Poor (cardinality = count)
-- Adaptive: Array → Better for high cardinality
```

### Monitoring

```sql
-- View algorithm selections
SELECT
    chunk_name,
    column_name,
    selected_algorithm,
    selection_score,
    compression_ratio
FROM timescaledb_information.compression_algorithm_stats;
```

## Implementation Plan

### Phase 1: Statistics Collection (2 weeks)
1. Implement ColumnStats structure
2. Create analyze_column() with sampling
3. Compute derived statistics

### Phase 2: Scoring Functions (2 weeks)
1. Implement score functions for each algorithm
2. Research optimal scoring formulas
3. Tune thresholds

### Phase 3: Integration (1 week)
1. Integrate with compression path
2. Add configuration options
3. Store selected algorithms

### Phase 4: Testing and Tuning (1-2 weeks)
1. Test on various data patterns
2. Benchmark compression ratios
3. Tune scoring parameters

**Total estimated effort: 6-8 weeks**

## Backwards Compatibility

**Backwards compatible with opt-in:**
- Default remains type-based selection
- Adaptive selection is opt-in via configuration
- No storage format changes

## Alternatives Considered

### 1. Try All Algorithms

Compress with each algorithm and pick best.

**Rejected because:**
- Very slow (N× compression time)
- Wasteful of resources

### 2. User-Specified Algorithms

Let users specify algorithm per column.

**Already supported**, but:
- Requires user expertise
- Doesn't adapt to changing data

### 3. Machine Learning Selection

Train ML model for selection.

**Rejected because:**
- Overkill for this problem
- Hard to explain decisions
- Heuristics work well

## Open Questions

1. **Sample size**: How many rows to sample? Trade-off between accuracy and overhead.

2. **Reanalysis**: Should we reanalyze on each compression or cache results?

3. **Score calibration**: How to calibrate scores across algorithms for fair comparison?

4. **Mixed patterns**: What if data patterns change within a chunk?

## Success Criteria

- [ ] 10-30% better compression ratios on test datasets
- [ ] Correct algorithm selection for known patterns
- [ ] Analysis overhead <5% of compression time
- [ ] All existing tests pass
- [ ] Clear logging of selection decisions

## Appendix: Scoring Formulas

### DeltaDelta Score

```
score = 1.0 / (1.0 + normalized_variance(deltas))

Where:
- deltas = differences between consecutive values
- normalized_variance = variance / mean²

Good when: variance ≈ 0 (regular intervals)
```

### Dictionary Score

```
score = 1.0 - (distinct_count / total_count)

Good when: few distinct values relative to total
Threshold: score > 0.9 for dictionary
```

### Gorilla Score

```
score = 1.0 - avg_changed_bits / 64

Where:
- avg_changed_bits = average XOR bit count between consecutive values

Good when: consecutive values are similar
```
