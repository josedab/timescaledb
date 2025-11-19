# Extending and Automating TimescaleDB

> **Analysis based on commit:** [`6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0`](https://github.com/timescale/timescaledb/tree/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0)

## What You'll Learn

- How TimescaleDB's background worker system enables automation
- Creating and managing compression, retention, and refresh policies
- Building custom jobs for specialized workflows
- Integration patterns for external systems

## Introduction

Time-series data management involves repetitive tasks: compressing old data, deleting expired data, refreshing aggregates. Manual execution doesn't scale.

TimescaleDB solves this with **policies**—scheduled jobs that run automatically. In this post, we'll explore the background worker architecture that enables policies and how to extend it for custom needs.

## Background Worker Architecture

TimescaleDB uses PostgreSQL's background worker infrastructure for job scheduling.

### The Scheduler

A dedicated scheduler process manages all jobs:

From [`src/bgw/scheduler.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/bgw/scheduler.c):

```c
void
ts_bgw_scheduler_main(Datum main_arg) {
    while (!got_SIGTERM) {
        // Check for jobs due to run
        List *jobs = ts_bgw_job_get_scheduled(now);

        foreach(lc, jobs) {
            BgwJob *job = lfirst(lc);

            if (job_is_due(job)) {
                // Launch worker for this job
                launch_job_worker(job);
            }
        }

        // Sleep until next check
        wait_for_event_or_timeout(1000);  // 1 second
    }
}
```

### Job Execution

Each job runs in its own background worker process:

```c
// From src/bgw/job.c
void
ts_bgw_job_execute(BgwJob *job) {
    // Set up memory context
    MemoryContext job_context = AllocSetContextCreate(...);

    PG_TRY();
    {
        // Dispatch based on job type
        switch (job->bgw_type) {
            case JOB_TYPE_COMPRESS:
                tsl_compress_chunks_job(job);
                break;
            case JOB_TYPE_REFRESH_CONTINUOUS_AGGREGATE:
                tsl_refresh_continuous_aggregate_job(job);
                break;
            case JOB_TYPE_RETENTION:
                ts_bgw_policy_retention_execute(job);
                break;
            case JOB_TYPE_CUSTOM:
                execute_custom_job(job);
                break;
        }

        // Update job statistics
        ts_bgw_job_stat_mark_end(job, JOB_SUCCESS);
    }
    PG_CATCH();
    {
        ts_bgw_job_stat_mark_end(job, JOB_FAILURE);
        PG_RE_THROW();
    }
    PG_END_TRY();
}
```

### Job State Machine

Jobs transition through states:

```
SCHEDULED → RUNNING → SUCCESS/FAILURE
    ↑                      │
    └──────────────────────┘
         (reschedule)
```

## Built-in Policies

### Compression Policy

Automatically compress chunks older than a threshold:

```sql
-- Compress chunks older than 7 days
SELECT add_compression_policy('metrics', INTERVAL '7 days');
```

The policy job:

```c
// From tsl/src/bgw_policy/compression_api.c
void
tsl_compress_chunks_job(BgwJob *job) {
    // Get policy configuration
    Hypertable *ht = ts_hypertable_get_by_id(job->hypertable_id);
    Interval *threshold = job->config.compress_after;

    // Find chunks older than threshold
    List *chunks = ts_chunk_get_chunks_older_than(
        ht,
        threshold,
        ...
    );

    // Compress each chunk
    foreach(lc, chunks) {
        Chunk *chunk = lfirst(lc);

        if (!ts_chunk_is_compressed(chunk)) {
            tsl_compress_chunk(chunk->table_id);
        }
    }
}
```

### Retention Policy

Delete data older than a threshold:

```sql
-- Drop chunks older than 30 days
SELECT add_retention_policy('metrics', INTERVAL '30 days');
```

### Continuous Aggregate Refresh Policy

Keep continuous aggregates up-to-date:

```sql
-- Refresh hourly_metrics every hour
SELECT add_continuous_aggregate_policy(
    'hourly_metrics',
    start_offset => INTERVAL '2 hours',
    end_offset => INTERVAL '1 hour',
    schedule_interval => INTERVAL '1 hour'
);
```

## Creating Custom Jobs

For specialized workflows, you can create custom jobs that run any PL/pgSQL procedure.

### Defining the Procedure

```sql
CREATE OR REPLACE PROCEDURE custom_maintenance(job_id INT, config JSONB)
LANGUAGE plpgsql AS $$
DECLARE
    hypertable_name TEXT;
    rows_cleaned INT;
BEGIN
    -- Extract config
    hypertable_name := config->>'hypertable';

    -- Do custom work
    DELETE FROM metrics
    WHERE value IS NULL
      AND time < now() - interval '1 day';

    GET DIAGNOSTICS rows_cleaned = ROW_COUNT;

    RAISE NOTICE 'Cleaned % null rows from %', rows_cleaned, hypertable_name;
END;
$$;
```

### Scheduling the Job

```sql
SELECT add_job(
    'custom_maintenance',                     -- Procedure name
    '1 hour',                                 -- Schedule interval
    config => '{"hypertable": "metrics"}'::jsonb
);
```

### Managing Jobs

```sql
-- View all jobs
SELECT * FROM timescaledb_information.jobs;

-- View job history
SELECT * FROM timescaledb_information.job_stats;

-- Run job immediately
CALL run_job(job_id);

-- Pause/resume
SELECT alter_job(job_id, scheduled => false);
SELECT alter_job(job_id, scheduled => true);

-- Delete job
SELECT delete_job(job_id);
```

## Job Configuration

Jobs store configuration in JSONB:

```sql
-- Update job configuration
SELECT alter_job(
    job_id,
    config => jsonb_set(
        config,
        '{batch_size}',
        '1000'::jsonb
    )
);
```

Common configuration patterns:

```jsonb
{
    "hypertable_id": 1,
    "compress_after": "7 days",
    "batch_size": 1000,
    "retry_period": "1 hour"
}
```

## Integration Patterns

### With Monitoring Systems

Export job status to Prometheus/Grafana:

```sql
-- Create view for monitoring
CREATE VIEW job_metrics AS
SELECT
    job_id,
    proc_name,
    total_runs,
    total_successes,
    total_failures,
    last_run_status,
    last_run_duration
FROM timescaledb_information.job_stats;
```

### With External Systems

Use `pg_notify` for event-driven integration:

```sql
CREATE OR REPLACE PROCEDURE notify_on_compress(job_id INT, config JSONB)
LANGUAGE plpgsql AS $$
BEGIN
    -- Compress chunks
    PERFORM compress_chunk(c)
    FROM show_chunks('metrics', older_than => interval '7 days') c
    WHERE NOT is_compressed(c);

    -- Notify external system
    PERFORM pg_notify('timescaledb_events', json_build_object(
        'event', 'compression_complete',
        'hypertable', config->>'hypertable',
        'timestamp', now()
    )::text);
END;
$$;
```

### With Data Pipelines

Use policies to trigger ETL processes:

```sql
CREATE OR REPLACE PROCEDURE export_to_s3(job_id INT, config JSONB)
LANGUAGE plpgsql AS $$
BEGIN
    -- Export old data to S3 (using aws_s3 extension)
    PERFORM aws_s3.table_export_to_s3(
        query => format(
            'SELECT * FROM %I WHERE time < %L',
            config->>'table',
            now() - (config->>'older_than')::interval
        ),
        bucket => config->>'s3_bucket',
        path => 'exports/' || to_char(now(), 'YYYY/MM/DD/')
    );

    -- Optionally delete exported data
    IF (config->>'delete_after')::boolean THEN
        EXECUTE format(
            'SELECT drop_chunks(%L, older_than => %L)',
            config->>'table',
            config->>'older_than'
        );
    END IF;
END;
$$;
```

## Error Handling and Retries

### Automatic Retries

Failed jobs are automatically retried:

```c
// From src/bgw/job.c
if (job_failed) {
    // Calculate next retry time
    TimestampTz retry_time = calculate_retry_time(
        job,
        job->retry_period  // Default: 5 minutes
    );

    ts_bgw_job_stat_schedule_retry(job, retry_time);
}
```

### Configuring Retry Behavior

```sql
SELECT alter_job(
    job_id,
    retry_period => INTERVAL '1 minute',
    max_retries => 3
);
```

### Custom Error Handling

```sql
CREATE OR REPLACE PROCEDURE robust_job(job_id INT, config JSONB)
LANGUAGE plpgsql AS $$
DECLARE
    attempt INT := 0;
    max_attempts INT := 3;
BEGIN
    WHILE attempt < max_attempts LOOP
        BEGIN
            -- Try the operation
            PERFORM do_work();
            RETURN;  -- Success

        EXCEPTION WHEN OTHERS THEN
            attempt := attempt + 1;
            IF attempt >= max_attempts THEN
                RAISE;  -- Final failure
            END IF;
            -- Wait before retry
            PERFORM pg_sleep(attempt * 5);
        END;
    END LOOP;
END;
$$;
```

## Monitoring and Observability

### Job Statistics

```sql
-- Job history with execution details
SELECT
    j.job_id,
    j.proc_name,
    s.total_runs,
    s.total_successes,
    s.total_failures,
    s.consecutive_failures,
    s.last_run_duration,
    s.next_start
FROM timescaledb_information.jobs j
JOIN timescaledb_information.job_stats s USING (job_id);
```

### Error Details

```sql
-- View recent errors
SELECT
    job_id,
    pid,
    start_time,
    finish_time,
    err_message
FROM timescaledb_information.job_errors
ORDER BY start_time DESC
LIMIT 10;
```

### Alerting on Failures

```sql
-- Create alert for consecutive failures
CREATE OR REPLACE FUNCTION check_job_health()
RETURNS trigger AS $$
BEGIN
    IF NEW.consecutive_failures >= 3 THEN
        PERFORM pg_notify('alerts', json_build_object(
            'type', 'job_failure',
            'job_id', NEW.job_id,
            'failures', NEW.consecutive_failures
        )::text);
    END IF;
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;
```

## Best Practices

### 1. Design Idempotent Jobs

Jobs may be retried. Ensure they can run multiple times safely:

```sql
-- Good: Only compress uncompressed chunks
PERFORM compress_chunk(c)
FROM show_chunks('metrics') c
WHERE NOT is_compressed(c);

-- Bad: Might fail on retry
PERFORM compress_chunk(c) FROM show_chunks('metrics') c;
```

### 2. Use Appropriate Scheduling

- **Compression**: Daily during low-traffic periods
- **Retention**: Daily or weekly
- **CAGG refresh**: Depends on freshness needs (hourly to real-time)

### 3. Monitor Job Duration

Jobs that take too long may overlap:

```sql
-- Check for long-running jobs
SELECT job_id, last_run_duration
FROM timescaledb_information.job_stats
WHERE last_run_duration > interval '1 hour';
```

### 4. Resource Management

Use PostgreSQL's resource controls:

```sql
-- Limit memory for compression jobs
ALTER ROLE timescaledb_background_worker
SET work_mem = '256MB';

-- Use specific tablespace for temp data
ALTER ROLE timescaledb_background_worker
SET temp_tablespaces = 'fast_ssd';
```

## Key Takeaways

1. **Background workers** enable automated, scheduled tasks through a dedicated scheduler process.

2. **Built-in policies** handle compression, retention, and CAGG refresh with minimal configuration.

3. **Custom jobs** run any PL/pgSQL procedure on a schedule for specialized workflows.

4. **Job configuration** is stored in JSONB, making it easy to parameterize and update.

5. **Monitoring** through information views enables alerting and observability.

## Next Steps

In the final post, we'll analyze TimescaleDB's performance characteristics in detail, including benchmarks, bottlenecks, and optimization opportunities.

## Code References

- Scheduler: [`src/bgw/scheduler.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/bgw/scheduler.c)
- Job execution: [`src/bgw/job.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/src/bgw/job.c)
- Compression policy: [`tsl/src/bgw_policy/compression_api.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/bgw_policy/compression_api.c)
- Retention policy: [`tsl/src/bgw_policy/retention_api.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/bgw_policy/retention_api.c)
- CAGG refresh policy: [`tsl/src/bgw_policy/refresh_cagg_api.c`](https://github.com/timescale/timescaledb/blob/6b765f8d70a7d5db1396aa7b7ae5e7758f9c83e0/tsl/src/bgw_policy/refresh_cagg_api.c)
