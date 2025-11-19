# RFC Prioritization Matrix

> **Analysis based on commit:** `6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`

## Overview

This document prioritizes the proposed improvements based on impact and effort. Each RFC addresses a specific bottleneck or optimization opportunity identified during the codebase analysis.

## Impact vs Effort Grid

```
         │ Low Effort      │ Medium Effort    │ High Effort
─────────┼─────────────────┼──────────────────┼─────────────────
High     │ RFC-0003        │ RFC-0001         │ RFC-0005
Impact   │ RFC-0004        │ RFC-0002         │ RFC-0007
         │                 │ RFC-0006         │
─────────┼─────────────────┼──────────────────┼─────────────────
Medium   │                 │                  │
Impact   │                 │                  │
─────────┼─────────────────┼──────────────────┼─────────────────
Low      │                 │                  │
Impact   │                 │                  │
```

## RFC Summary Table

| RFC | Title | Category | Effort | Impact | Priority |
|-----|-------|----------|--------|--------|----------|
| 0001 | Lazy Column Decompression | Strategic | 2-3 weeks | High | P1 |
| 0002 | Parallel Compression | Strategic | 3-4 weeks | High | P1 |
| 0003 | Chunk Statistics Caching | Quick Win | 3-5 days | High | P0 |
| 0004 | Per-Batch Memory Context Reset | Quick Win | 2-3 days | High | P0 |
| 0005 | Adaptive Compression Selection | Long-term | 6-8 weeks | High | P2 |
| 0006 | Chunk Pre-Creation | Strategic | 2-3 weeks | Medium-High | P1 |
| 0007 | Incremental Query Planning | Long-term | 8-12 weeks | High | P2 |

## Categorization

### Quick Wins (P0) - Implement First

These have the best impact-to-effort ratio and should be prioritized:

1. **RFC-0003: Chunk Statistics Caching**
   - 50-80% planning time reduction
   - 3-5 days effort
   - Low risk

2. **RFC-0004: Per-Batch Memory Context Reset**
   - Bounded memory usage
   - 2-3 days effort
   - Very low risk

### Strategic (P1) - Plan for Next Quarter

Significant impact but require more design and testing:

1. **RFC-0001: Lazy Column Decompression**
   - 30-50% decompression speedup
   - 2-3 weeks effort
   - Medium risk (API changes possible)

2. **RFC-0002: Parallel Compression**
   - 2-4x compression throughput
   - 3-4 weeks effort
   - Medium risk (concurrency complexity)

3. **RFC-0006: Chunk Pre-Creation**
   - Smoother insert latency
   - 2-3 weeks effort
   - Low-medium risk

### Long-term (P2) - Research and Prototype

Require significant research and architectural changes:

1. **RFC-0005: Adaptive Compression Selection**
   - 10-30% better compression
   - 6-8 weeks effort
   - Medium risk

2. **RFC-0007: Incremental Query Planning**
   - 10x planning speedup for large hypertables
   - 8-12 weeks effort
   - High risk (planner complexity)

## Implementation Roadmap

### Phase 1: Quick Wins (Weeks 1-2)
- RFC-0003: Chunk Statistics Caching
- RFC-0004: Per-Batch Memory Context Reset

### Phase 2: Strategic - Compression (Weeks 3-8)
- RFC-0001: Lazy Column Decompression
- RFC-0002: Parallel Compression

### Phase 3: Strategic - Insert Path (Weeks 9-12)
- RFC-0006: Chunk Pre-Creation

### Phase 4: Long-term Research (Ongoing)
- RFC-0005: Adaptive Compression Selection
- RFC-0007: Incremental Query Planning

## Dependencies

```
RFC-0003 (Caching) ──┐
                     ├──> RFC-0007 (Incremental Planning)
RFC-0001 (Lazy)     ─┘

RFC-0002 (Parallel) ──> RFC-0005 (Adaptive) [independent but synergistic]

RFC-0006 (Pre-creation) [independent]
RFC-0004 (Memory) [independent]
```

## Risk Assessment

| RFC | Technical Risk | Compatibility Risk | Overall |
|-----|---------------|-------------------|---------|
| 0001 | Medium | Low | Medium |
| 0002 | Medium | Low | Medium |
| 0003 | Low | None | Low |
| 0004 | Very Low | None | Very Low |
| 0005 | Medium | Low | Medium |
| 0006 | Low | Low | Low |
| 0007 | High | Medium | High |

## Success Metrics

| RFC | Primary Metric | Target |
|-----|----------------|--------|
| 0001 | Decompression throughput | 30-50% improvement |
| 0002 | Compression throughput | 2-4x improvement |
| 0003 | Planning time | 50-80% reduction |
| 0004 | Memory usage | Bounded at O(1) |
| 0005 | Compression ratio | 10-30% better |
| 0006 | Insert P99 latency | 50% reduction |
| 0007 | Planning time (large HT) | 10x reduction |

## Stakeholder Approvals Required

- **P0 RFCs**: Engineering team lead
- **P1 RFCs**: Engineering team lead + Product
- **P2 RFCs**: Engineering team lead + Product + Architecture review

## Next Steps

1. Review and approve prioritization
2. Create detailed design docs for P0 RFCs
3. Assign ownership and timelines
4. Begin implementation of RFC-0003 and RFC-0004
