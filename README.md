# pg_track_optimizer

[![PostgreSQL Extension Tests](https://github.com/danolivo/pg_track_optimizer/actions/workflows/test.yml/badge.svg)](https://github.com/danolivo/pg_track_optimizer/actions/workflows/test.yml)
[![PostgreSQL Extension Installcheck](https://github.com/danolivo/pg_track_optimizer/actions/workflows/installcheck.yml/badge.svg)](https://github.com/danolivo/pg_track_optimizer/actions/workflows/installcheck.yml)

A lightweight PostgreSQL extension for detecting suboptimal query plans by analysing the gap between planner estimates and actual execution statistics.

**Compatible with PostgreSQL 17 and above.**

> **📢 We will provide backward compatibility guarantees and upgrade scripts** as soon as the first deployment is reported. If you're using this extension in production, please [open an issue](https://github.com/danolivo/pg_track_optimizer/issues) to let us know — your feedback will shape our stability commitments.

## Overview

PostgreSQL's query planner makes sophisticated predictions about row counts, selectivity, and execution costs to choose optimal query plans. However, these predictions may be incorrect due to outdated statistics, data skew, correlation, or complex predicates. As a result, the planner may choose suboptimal execution strategies.

In large databases with thousands of queries, identifying which plans suffer from poor cardinality estimates is like finding a needle in a haystack. **pg_track_optimizer** solves this by automatically tracking the estimation error for every query and surfacing the worst offenders.

## How It Works

The extension hooks into PostgreSQL's executor to compare:
- **Estimated rows** (what the planner predicted)
- **Actual rows** (what execution produced)

For each plan node, it calculates the relative error using logarithmic scale:
```
error = |log(actual_rows / estimated_rows)|
```

`estimated_rows` is the planner's estimate for a full run of the node.  Below
an early-terminating node (`LIMIT`, `MIN()`/`MAX()`, an `EXISTS` subquery) the
node is stopped before the end, so the estimate is scaled by the share of its
run the planner expected.  The planner works bottom-up and chooses the top
path by `startup + f × (total − startup)`, which assumes that every node of a
streaming subtree runs the share `f`; the extension takes exactly that
expectation and reports the deviations from it:
- a `Limit` passes `f = (Limit.total_cost − child.startup_cost) /
  (child.total_cost − child.startup_cost)`, the inverse of the interpolation
  it was costed with: `(OFFSET + LIMIT) / rows` for a `LIMIT`,
  `1 / rows` for `MIN()`/`MAX()`.  Below another early-terminating node the
  `Limit`'s own cost is interpolated by its fraction first, so the `OFFSET`
  rows, read before the first output row, are kept in full:
  `(OFFSET + f × LIMIT) / rows`;
- a SubPlan or InitPlan starts afresh: `1 / rows` for `EXISTS`, `0.5` for
  `ANY`/`ALL` without a hash table (as `cost_subplan()` assumes), 1 otherwise;
- the fraction passes through every node but those whose children's work is
  in their startup cost: a `Sort`, `Hash`, hashed or plain `Agg`, hashed
  `SetOp`, `RecursiveUnion`, bitmap heap scan, `ModifyTable` or custom scan
  gets it for its own output and gives 1 to its children.  The inner side of a
  Nested Loop and of a Hash Join gets 1: a limit cuts the number of loops, not
  the rows of each.  A `WindowAgg` and an `Incremental Sort` read some input before their first
  output row, which the planner puts into their startup cost: the first window
  frame (all of the input for a frame covering it), the first group.  Their
  child gets `s + f × (1 − s)`, with `s` the share of its run inside the
  node's startup cost;
- the cost of the InitPlans that the planner charges to a `Limit` at the top
  of the plan is taken out before the inversion.

The cost weight of `wca_error` below uses the same interpolation.

Known deviations, which the extension reports as errors because the
planner's model makes them:
- an `Append` runs its children one after another, yet the model gives each of
  them the share `f`, so the first children of an `Append` under a `LIMIT`
  show an error;
- the row error cannot see a violation of the uniformity assumption itself: a
  node under a `LIMIT` returns exactly the rows asked for even if it read far
  more input than planned to find them.
- the costs stored in the plan may belong to a tree that is no longer there:
  a `Limit` over a subquery is costed over a `SubqueryScan`, which adds
  `cpu_tuple_cost` per row, and the trivial `SubqueryScan` is removed from
  the final plan.  The fraction inverted over the remaining child is then a
  little too large, e.g. 5 rows expected instead of 3.  Similarly, the
  startup cost of an `Incremental Sort` includes sorting the first group, so
  its child is expected to produce a little more than that group.

Outside of a `LIMIT` the planner does not interpolate, so these keep their
full-run estimate: the inner side of a semi or anti join that stops at the
first match on each loop, a `Merge Join` that stops reading one input early,
and a `WITH` query that its CTE Scans read only partially.

Four error metrics are computed (all as rstats cumulative types tracking running statistics across executions):
- **avg_error**: Simple average across all plan nodes
- **rms_error**: Root Mean Square (RMS) - emphasises large errors
- **twa_error**: Time-Weighted Average (TWA) - highlighting errors in time-consuming nodes
- **wca_error**: Cost-Weighted Average (WCA) - highlighting errors in high-cost nodes according to the planner

The two weighted metrics are weighted means, `Σ error_i × w_i / Σ w_i`, on the
same scale as `avg_error`: each lies between the smallest and the largest node
error, whatever the plan size.  The weights are exclusive, i.e. the node's own
share without its children:
- time: the node's execution time over all loops minus that of its children
  (SubPlans included).  An InitPlan is evaluated lazily, inside the node that
  first reads its output, so its time is subtracted from that node rather
  than from the node it is attached to; a `Gather` evaluates the ones it
  passes to its workers itself.  The CTE Scans reading a `WITH` query share
  its time in the order of a children-first walk, each up to its own time;
  whatever no evaluator takes stays with the node the InitPlan is attached
  to;
- cost: the planner's `total_cost` scaled by the actual number of loops, minus
  the same value of its children.  Below an early-terminating node the cost is
  interpolated by the fraction described above, so a `Limit` or
  `MIN()`/`MAX()` gets almost no weight itself, and the scan below it gets the
  cost of the share the planner expected it to run.

Both are clamped at zero: a parallel-aware child sums the time of all the
processes and may exceed its `Gather`, and a planned cost is only an
approximation of the work done.

Queries with high error values are candidates for investigation: missing indexes, outdated statistics, or planner limitations.

## Features

-  **Automatic detection** of queries with poor cardinality estimates
-  **Multiple error metrics** to identify different types of issues
-  **Shared memory tracking** - zero disk overhead during operation
-  **Measured overhead** - within noise while disabled; 2-5% on cached OLTP
   point lookups in `normal` mode; on tuple-heavy scans and joins 35-42%
   with `effort = timing`, within a few percent with `effort = rows`;
   `forced` mode loses 55-62% at 60-120 clients executing the same query.
   Full table in [`benchmarking.md`](benchmarking.md)
-  **Query logging** - automatically log EXPLAIN for problematic queries
-  **Persistent storage** - statistics are written to disk when a backend
   exits normally (`auto_flush`) or on an explicit `pg_track_optimizer_flush()`
   call, one file per database, and each database's file is read back the
   first time that database is touched after a server start. After a crash,
   whatever accumulated since the last flush is lost.
-  **No restart to install** - shared memory is allocated on first use, so
   `LOAD` or `session_preload_libraries` is enough; `shared_preload_libraries`
   is optional
-  **Flexible modes** - track all queries or only problematic ones

## Installation

### Building from Source

```bash
# Clone the repository
git clone https://github.com/danolivo/pg_track_optimizer.git
cd pg_track_optimizer

# Build and install (requires PostgreSQL dev packages); pg_config must be in
# PATH, or pass PG_CONFIG=/path/to/pg_config
make
sudo make install
```

Outside a PostgreSQL source tree the build uses PGXS on its own, so
`USE_PGXS=1` is optional.  To build in the source tree instead, put the
repository under `contrib/`.

### Installing from PGXN

```bash
pgxn install pg_track_optimizer
```

### Loading the Extension

No server restart is needed. Create the extension in your database:
```sql
CREATE EXTENSION pg_track_optimizer;
```

and load the library into the sessions you want tracked. The shared memory
the extension needs is allocated lazily, through the DSM registry, the first
time any backend touches it, so there is no `shmem_request_hook` and nothing
that has to happen in the postmaster. How you load the library decides the
scope of tracking:

- `LOAD 'pg_track_optimizer';` - tracks the current session only. Calling
  any of the extension's functions (`pg_track_optimizer()`,
  `pg_track_optimizer_status()`, ...) loads the library into that session
  too, so a session that merely inspects the statistics starts tracking
  its own queries from that point on, subject to `mode`.
- `session_preload_libraries = 'pg_track_optimizer'` - tracks every backend
  started after the setting is reloaded (`SELECT pg_reload_conf();`).
  Existing connections are not affected; still no restart.
- `shared_preload_libraries = 'pg_track_optimizer'` - the library is loaded
  once in the postmaster and inherited by every child, so every backend is
  tracked, background workers included, and no connection can slip through
  unloaded. This one does require a restart, but it remains the simplest
  option for "track everything".

Whichever list you use, all backends share one set of statistics: an entry
added by a `LOAD`ed session is visible to every other backend that loads the
library, and the segment lives until the server shuts down.

All of the extension's objects - the `rstats` type, its operators, the
`pg_track_optimizer` and `pg_track_optimizer_status` views, and the
management functions - are created in a dedicated `pgto` schema rather than
wherever `CREATE EXTENSION` happens to be pointed. (Not `pg_track_optimizer`
itself: PostgreSQL reserves the `pg_` prefix for its own system schemas and
refuses to create one under that name.) PostgreSQL creates the `pgto` schema
automatically the first time the extension is installed, and the schema is
fixed: `CREATE EXTENSION pg_track_optimizer SCHEMA other_name` is rejected.
Add the schema to `search_path` to reach the views and functions unqualified:

```sql
ALTER DATABASE mydb SET search_path = "$user", public, pgto;
```

or qualify individual references, e.g. `SELECT * FROM
pgto.pg_track_optimizer_status;`.

### Upgrading

There are no update scripts between versions yet, so `ALTER EXTENSION
pg_track_optimizer UPDATE` reports that there is no update path.  An upgrade
replaces the extension instead, and the tracked statistics start from
scratch:

1. If the history matters, copy it out first.  The view has no columns of
   the extension's own types, so a plain table survives `DROP EXTENSION`.
   The view shows the current database only, so do it in each database.
   Qualify the view with the schema the installed version lives in, which
   for 0.9.2 is wherever it was created:
   ```sql
   SELECT extnamespace::regnamespace FROM pg_extension
   WHERE extname = 'pg_track_optimizer';
   -- say it returns public
   CREATE TABLE pgto_history AS SELECT * FROM public.pg_track_optimizer;
   ```
2. Install the new build: `make install`, or `pgxn install pg_track_optimizer`.
3. With `shared_preload_libraries`, restart the server: every backend runs
   the library the postmaster loaded at start.  Otherwise a restart is not
   required: backends that load the new library get shared memory and files
   of their own, while sessions that loaded the old one keep it until they
   reconnect, see [Upgrading without a restart](#upgrading-without-a-restart).
   A restart is still the simplest way to have every session on the new
   build.
4. Recreate the extension in every database that has it:
   ```sql
   DROP EXTENSION pg_track_optimizer;
   CREATE EXTENSION pg_track_optimizer;
   ```
   `DROP EXTENSION` refuses to drop objects that your own views or functions
   depend on: drop those first and recreate them afterwards, or use
   `CASCADE`, which drops them too.
5. Grant access again: the grants belonged to the dropped objects.

A new build never reads the statistics files of an old one: their names
carry the data layout version, and at the first start after the upgrade the
files of other versions are removed, see
[Managing Statistics](#managing-statistics).  Skipping step 4 does not go unnoticed either: if the installed SQL
definitions do not match the library, the functions that return statistics,
`pg_track_optimizer()` and `pg_track_optimizer_status()`, report an error
instead of returning data.

#### From 0.9.2 to 0.9.3

- All objects live in the fixed `pgto` schema, and the extension is no
  longer relocatable.  In 0.9.2 they were created wherever `CREATE EXTENSION`
  pointed, usually `public`: add `pgto` to `search_path` or qualify the
  references.
- Query texts and statistics are readable by superusers only by default;
  the status view stays open to everyone.  To delegate:
  ```sql
  GRANT EXECUTE ON FUNCTION pgto.pg_track_optimizer(oid) TO monitoring;
  GRANT SELECT ON pgto.pg_track_optimizer TO monitoring;
  ```
- View columns: `lf_*` (scan filter factor) is renamed to `sf_*`, and new
  factors add their own columns, see [Column Descriptions](#column-descriptions).
- `pg_track_optimizer_status` reports `entries`, `mem_used` and `dsa_size`
  instead of `entries_left`.
- `pg_track_optimizer_reset()` clears the calling database only.
- `pg_track_optimizer()` takes an optional database OID and returns every
  database without it, as before; `GRANT`/`REVOKE` name it
  `pg_track_optimizer(oid)`.
- The casts from `numeric`, `integer` and `double precision` to `rstats` are
  assignment casts, no longer implicit: as implicit casts they made plain
  `numeric + integer` ambiguous in every database that had the extension.
  An expression that relied on the implicit conversion needs an explicit
  cast now.
- `hash_mem` bounds the memory really used, query texts included, so the
  same setting holds fewer entries than in 0.9.2.
- Statistics are kept per database, each in its own file,
  `pg_stat_tmp/pg_track_optimizer.<version>.<database oid>.stat`.  The single
  `pg_track_optimizer.stat` of 0.9.2 is removed at the first start, and its
  history is not loaded.
- `shared_preload_libraries` is no longer required, see
  [Loading the Extension](#loading-the-extension).

## Configuration

### GUC Parameters

#### `pg_track_optimizer.mode`
Controls when the extension collects statistics.

- **`disabled`** (default): Extension is inactive
- **`normal`**: Track only queries exceeding `log_min_error`
- **`forced`**: Track all queries

```sql
-- Track all queries during debugging
SET pg_track_optimizer.mode = 'forced';

-- Track only problematic queries in production
SET pg_track_optimizer.mode = 'normal';
```

#### `pg_track_optimizer.effort`
How much executor instrumentation tracked queries pay for.  The per-tuple
instrumentation cost dominates the extension's overhead on row-heavy plans
(see [`benchmarking.md`](benchmarking.md)), so pick the level that matches
what you need:

- **`rows`**: per-node row counters only - no per-tuple clock reads.  The
  estimation-error metrics that drive detection (`avg_error`, `rms_error`,
  `wca_error`), execution time, and block statistics are all still
  collected.  Time-weighted metrics (`twa_error`, join/scan filter factors,
  SubPlan factor) are skipped and simply accumulate no samples.
- **`timing`** (default): adds per-node timing, enabling every metric
  except the parameterised scan and rescan factors (`f_reread`, `f_rescan`).
- **`full`**: additionally collects per-node buffer usage and includes it
  in the logged EXPLAIN output.  `f_reread` and `f_rescan` are the only
  stored metrics that depend on it.

The level is a minimum.  A metric is computed whenever the instrumentation
it needs is there, and a query can ask for more itself: an
`EXPLAIN (ANALYZE, BUFFERS)` run at `effort = timing` can add `f_reread` and
`f_rescan` samples, and an `EXPLAIN ANALYZE` run at `effort = rows` can add
time-weighted samples, if the plan has what the metric measures (for
`f_reread`, a parameterised scan of a table with a known size; for
`f_rescan`, a non-parameterised scan executed more than once).  On PostgreSQL
18 and later `EXPLAIN ANALYZE` includes `BUFFERS` by default, so it can add
these samples at any level.  The sample counts (`*_cnt`) show how many executions contributed.

```sql
-- Cheap always-on estimation-error tracking for row-heavy workloads
SET pg_track_optimizer.effort = 'rows';
```

#### `pg_track_optimizer.log_min_error`
Threshold for logging query plans to PostgreSQL log.

```sql
-- Log queries with relative error > 2.0
SET pg_track_optimizer.log_min_error = 2.0;
```

When a query exceeds this threshold in `normal` mode, its EXPLAIN ANALYZE output is written to the PostgreSQL log file.

#### `pg_track_optimizer.hash_mem`
Memory budget for the shared memory hash tables (default `4MB`). It covers
everything the tables store: the fixed-size entries *and* the query texts,
which are variable-length and usually the larger half. Changing it requires a
configuration reload — it governs a cluster-wide resource, so it cannot be set
per session. The budget is one for all databases, and also for every build of
the library running at once after an upgrade without a restart (see
[Upgrading without a restart](#upgrading-without-a-restart)).

```sql
-- Allow 10MB for query tracking
ALTER SYSTEM SET pg_track_optimizer.hash_mem = '10MB';
SELECT pg_reload_conf();
```

Two caveats when sizing it:

- It bounds what the extension *requests*, not what the shared memory allocator
  consumes. Entry and text allocations are rounded up to allocation size
  classes, and the table's own bookkeeping is not charged, so the real
  footprint runs roughly 1.2–1.5× `mem_used`. The floor is the 1 MB initial
  segment, which a `hash_mem` below that cannot reduce. Compare `dsa_size`
  with `mem_used` in `pg_track_optimizer_status` to see the actual ratio for
  your workload.
- *Lowering* it below what the saved statistics need makes the next server
  start refuse a database's file once the budget is spent — with a warning
  naming the shortfall — and begin that database with an empty table. Flush
  and archive first if the history matters.
- Statistics of a dropped database stay in shared memory, and charged
  against the budget, until the next restart.

#### `pg_track_optimizer.query_text_max_length`
Caps how many bytes of query text are stored per entry, to bound the DSM
footprint of statements that can run to tens of kilobytes (bulk `INSERT`s,
generated reporting queries, and the like).

- **`-1`** (default): no limit — the full query text is stored
- **`0`** or higher: the text is truncated to at most this many bytes, cut
  at a character boundary so multi-byte encodings are never split mid-character

```sql
-- Keep only the first 500 bytes of each stored query text
ALTER SYSTEM SET pg_track_optimizer.query_text_max_length = 500;
SELECT pg_reload_conf();
```

Truncation happens once, when an entry's query text is first stored;
entries already tracked keep whatever length they were stored at until
reset. Lowering this alongside `hash_mem` is the more predictable way to
control memory use for workloads with unusually long, machine-generated
statement text — unlike `hash_mem` alone, which only bounds the *aggregate*
budget and can still let a handful of huge statements crowd out many
smaller ones.

#### `pg_track_optimizer.auto_flush`
Controls automatic flushing of statistics to disk on backend shutdown.

- **`on`** (default): Automatically save statistics when a backend exits normally
- **`off`**: Disable automatic flushing; statistics are only saved via explicit `pg_track_optimizer_flush()` calls

```sql
-- Disable automatic flushing (superuser only)
ALTER SYSTEM SET pg_track_optimizer.auto_flush = off;
SELECT pg_reload_conf();
```

This parameter can only be changed by superusers. When enabled, statistics are automatically persisted to disk when backends shut down, ensuring data is not lost on normal server restarts. Disabling this may be useful in high-throughput environments where the flush overhead is undesirable.

#### `pg_track_optimizer.queryid_mask_temp_names`
Gives every temporary relation the same identity in the query id, so that
statements differing only in the name of a temporary table share one entry.

- **`off`** (default): the server's own query id is used unchanged
- **`on`**: the fingerprint is recomputed with temporary relations collapsed

```sql
-- Superuser only; takes effect for statements parsed afterwards
SET pg_track_optimizer.queryid_mask_temp_names = on;
SELECT pg_track_optimizer_reset();
```

Applications that generate SQL mechanically name their temporary tables after
a per-session counter, so one logical statement reaches the server as
`tt165` in one session and as `tt1551` in the next. Without this setting each
name becomes its own entry, the shape of the workload disappears under
thousands of single-call rows, and the `hash_mem` budget is spent on keys that
will never be seen again. On a three-hour run against such a workload, 12 297
of 17 586 tracked statements referenced a distinct `pg_temp.tt<N>` and 12 492
had exactly one execution.

What still tells statements apart is the rest of the parse tree — target list,
column numbers, join structure, quals — so a different query over a temporary
table remains a different entry. What it deliberately merges is two unrelated
temporary tables of the same shape queried the same way; that is why it is off
by default.

Two caveats. Entries recorded before the setting changed keep their old key, so
reset the statistics after toggling it. And for other consumers of the query id
— `pg_stat_statements` in particular — to observe the collapsed value, this
module must be loaded *after* them, because hooks run in the reverse of the
order they were installed. That means listing it after them in whichever
preload list you use, `shared_preload_libraries` or
`session_preload_libraries`, or issuing `LOAD` only once they are loaded.

### Choosing `mode` and `effort`

`log_min_error` decides which queries are stored and logged; it does not
decide which queries are instrumented. In `normal` mode every executed
query carries the instrumentation that `effort` selects, whether or not it
ends up crossing the threshold. `forced` adds a hash table update on every
execution.

| Situation | Suggested setting |
|---|---|
| Extension preloaded, tracking not wanted right now | `mode = disabled` |
| Production OLTP, short queries | `mode = normal`, any `effort` |
| Production with scans, joins or analytical queries | `mode = normal`, `effort = rows` |
| Investigating a specific workload, moderate concurrency | `mode = forced` |
| Time-weighted metrics needed (`twa_error`, filter and SubPlan factors) | `effort = timing` or `full` |
| Parameterised scan or rescan factor needed (`f_reread`, `f_rescan`) | `effort = full` |

Measured throughput for every combination of the two parameters is in
[`benchmarking.md`](benchmarking.md).

## Usage

### Viewing Tracked Queries

```sql
SELECT
    queryid,
    query,
    avg_avg, avg_min, avg_max,  -- avg_error expanded fields
    rms_avg, rms_min, rms_max,  -- rms_error expanded fields
    twa_avg, twa_min, twa_max,  -- twa_error expanded fields
    wca_avg, wca_min, wca_max,  -- wca_error expanded fields
    blks_avg, blks_min, blks_max,  -- blks_accessed expanded fields
    temp_avg, temp_min, temp_max,  -- temp_blks expanded fields
    time_avg, time_min, time_max,  -- exec_time expanded fields
    evaluated_nodes,
    plan_nodes,
    nexecs
FROM pg_track_optimizer
ORDER BY avg_avg DESC
LIMIT 10;
```

**Example output:**
```
   queryid   |                    query                         | avg_avg | time_avg | blks_avg | evaluated_nodes | plan_nodes | nexecs
-------------+--------------------------------------------------+---------+----------+----------+-----------------+------------+--------
 42387612345 | SELECT * FROM orders WHERE customer_id = $1      |    4.23 |   152.34 |    28456 |               5 |          7 |    142
 98765432109 | SELECT COUNT(*) FROM products WHERE category...  |    3.87 |    23.41 |     5632 |               3 |          4 |     23
```

The view shows the current database.  The function underneath it,
`pg_track_optimizer(db oid DEFAULT NULL)`, returns the raw `rstats` columns
with a `dboid` column: of one database if given its OID, of every database
if called without an argument.  Either way, the statistics of a database
show up once a session with the library loaded has run a query in it since
the server start: its file is loaded at that moment.
The view reads only the current database's table.

### Column Descriptions

| Column | Type | Description |
|--------|------|-------------|
| `queryid` | bigint | Internal PostgreSQL query identifier (same as in pg_stat_statements) |
| `query` | text | The SQL query (normalised, with literals replaced by `$1`, `$2`, etc.) |
| `avg_error` | rstats | Simple average of log-scale errors across plan nodes per execution. Tracks running statistics of average error values across query executions. |
| `rms_error` | rstats | Root Mean Square (RMS) error per execution. Tracks running statistics of RMS error values across query executions. |
| `twa_error` | rstats | Time-Weighted Average (TWA) error per execution: the mean node error, each node weighted by its exclusive share of the execution time (needs per-node timing). Tracks running statistics of TWA error values across query executions. |
| `wca_error` | rstats | Cost-Weighted Average (WCA) error per execution: the mean node error, each node weighted by its exclusive share of the planned cost, scaled by the actual loops. Tracks running statistics of WCA error values across query executions. |
| `blks_accessed` | rstats | Running statistics of blocks accessed per execution: shared and local buffer hits and reads, plus temp blocks read. Hits and reads count alike: whether a page was cached depends on the workload, not on the plan. |
| `temp_blks` | rstats | Running statistics of temp blocks written per execution. Temp blocks indicate sorts or hash joins spilling to disk, signaling insufficient work_mem. |
| `exec_time` | rstats | Execution time per query in milliseconds. Tracks running statistics of execution times across query executions. |
| `f_join_filter` | rstats | JOIN filtering factor - dimensionless time-weighted filtering overhead for JOIN nodes per execution. Calculated as (filtered_rows / produced_rows) × the node's exclusive share of the execution time, maximum over the JOIN nodes. Tracks running statistics across executions. Higher values indicate JOINs where excessive filtering significantly impacts query performance, suggesting potential for better join strategies, indexes, or query rewrites. |
| `f_scan_filter` | rstats | Scan filtering factor - dimensionless time-weighted filtering overhead for scan nodes per execution. Calculated as (filtered_rows / produced_rows) × the node's exclusive share of the execution time, maximum over the scan nodes. Tracks running statistics across executions. Higher values indicate scans where many rows were fetched but filtered out, consuming significant query time - prime candidates for better indexes or predicate pushdown. |
| `f_worst_splan` | rstats | Worst SubPlan factor per execution: (nloops / ln(nloops + 1)) × the SubPlan's share of the query's execution time, maximum over the SubPlans (needs per-node timing). Tracks running statistics across executions. SubPlans execute once per outer row, making their effective cost much higher than planned. High values indicate expensive correlated subqueries that may benefit from being rewritten as JOINs or lateral joins. |
| `f_reread` | rstats | Parameterised scan factor per execution (needs per-node buffer usage: `effort = full`, or the query's own `EXPLAIN (ANALYZE, BUFFERS)`): how many full scans of a table its parameterised scan cost, weighted by the scan's share of the query's page accesses. A scan is parameterised when its plan refers to a parameter that changes from one execution of the node to the next: a Nested Loop parameter or a parameter of a correlated SubPlan. Results of uncorrelated InitPlans, the Gather rescan parameter and the EvalPlanQual parameter of LockRows and ModifyTable do not count, so a plain `SELECT ... FOR UPDATE`, `UPDATE` or `DELETE` gets no sample. For every executed parameterised scan of a heap, A is its page accesses (shared and local, hits and reads, over all loops; child bitmap index scans included; SubPlans and InitPlans the node evaluated in its filter, target list, TABLESAMPLE arguments or TID quals excluded, wherever the InitPlan is attached, and for a Bitmap Heap Scan also those in the index quals of its bitmap subtree) and P is the `relpages` of its heap - what one Seq Scan of the table would touch. That holds for index scans too: an Index Only Scan over an all-visible table touches mostly index pages, yet it is still compared with one pass over the heap. k = A / P is the number of full scans the parameterised access cost and s = A / page accesses of the query is its weight (shared and local hits and reads of the whole query, without temp blocks, which are not pages of any table); the factor is the maximum over parameterised scan nodes of k × s. k < 1 means the parameterisation paid off, k > 1 that it touched more pages than one full pass over the table, which points at the choice between a Nested Loop and a Hash or Merge Join. Hits and reads are counted alike: whether a page was in shared buffers depends on the workload, not on the plan. The factor is unbounded on purpose: a very bad query stands out at once. Non-parameterised scans add nothing, whether executed once or rescanned (e.g. the inner side of a Nested Loop without Materialize): repeated reading of the same data is a different class of planning error, measured by `f_rescan`. Scan nodes over relations with unknown size are skipped too: `relpages <= 0`, i.e. never vacuumed or analysed, or empty at that moment. So are nodes that scan no heap (Foreign, Custom, Function, CTE and Values scans; a Bitmap Index Scan counts as part of its Bitmap Heap Scan). If no scan node qualifies, no sample is added, so `rr_cnt` may be lower than `nexecs`: `rr_cnt` counts the executions that had a parameterised heap scan of a table with a known size, among those collected with per-node buffer usage. |
| `f_rescan` | rstats | Non-parameterised rescan factor per execution (needs per-node buffer usage, as `f_reread`): how much of the query's page accesses went into reading the same data again. It covers the heap scans that are not parameterised, in the sense of `f_reread`, yet are executed more than once: the inner side of a Nested Loop without Materialize when the join clause cannot parameterise it, an uncorrelated SubPlan that is neither hashed nor materialised, a Gather on the inner side of a Nested Loop or inside a SubPlan (every rescan starts the workers and reads the table again), the outer side of a rescanned Hash Join. Each pass reads the same pages, so all passes but one are wasted. For every such scan, n is its number of passes: its loops per parallel participant (a Parallel Seq Scan run once by two workers and the leader reports 3 loops, but makes one pass), divided by the loops per participant of the root of the nearest enclosing correlated SubPlan or InitPlan, if any: the repetitions such a subquery causes have a new parameter value each time, so they are not rereads of the same data. A is the node's page accesses as they are, over all loops and participants, child bitmap index scans and the SubPlans the node evaluated included, since every pass runs them again. With g(n) = n / ln(n + 1), the same damping as the loop factor of `f_worst_splan`, and s = A / page accesses of the query, the factor is the maximum of g(n) × s over the scans with n > 1. g grows a little slower than n: 1.82 for 2 passes, 4.17 for 10, 145 for 1000. While the node does not dominate the query, s grows with n too. Like `f_reread`, the factor is unbounded and counts hits and reads alike. Materialize, CTE Scan and Memoize hits read their tuplestore, not the table, so they add nothing. If no scan was repeated, no sample is added: `rs_cnt` counts the executions that had a non-parameterised rescan, among those collected with per-node buffer usage. |
| `njoins` | rstats | Number of JOIN nodes (NestLoop, HashJoin, MergeJoin) per execution. Tracks running statistics across executions. Useful for detecting plan variability: if min and max differ significantly within the same queryId, it indicates that different executions produced plans with different JOIN structures - a sign of plan instability or parameter-sensitive planning that may warrant investigation. |
| `evaluated_nodes` | integer | Number of plan nodes analysed |
| `plan_nodes` | integer | Total plan nodes (some may be skipped, e.g., never-executed branches) |
| `nexecs` | bigint | Number of times the query was executed |

> **Note**: The columns `evaluated_nodes`, `plan_nodes`, `exec_time`, `nexecs`, `blks_accessed`, and `temp_blks` provide query execution metrics similar to those found in `pg_stat_statements`. These are included directly in `pg_track_optimizer` for user convenience, providing additional criteria for query filtering and analysis without requiring installation of `pg_stat_statements` or other extensions that may introduce additional overhead.

### The RStats Type

The `RStats` type is a custom PostgreSQL type for tracking running statistics using Welford's algorithm for numerical stability (thanks [pg_running_stats](https://github.com/chanukyasds/pg_running_stats) for the idea and coding template). It's used for the `avg_error`, `rms_error`, `twa_error`, `wca_error`, `blks_accessed`, `temp_blks`, `exec_time`, `f_join_filter`, `f_scan_filter`, `f_worst_splan`, `f_reread`, `f_rescan` and `njoins` columns to provide detailed statistics about all error metrics, block access patterns, temp block usage (work_mem indicator), execution times, the planning factors and the plan shape across multiple query executions.

**Fields accessible via the `->` operator:**
- `count`: Number of observations
- `mean`: Average value
- `stddev`: Standard deviation
- `min`: Minimum value observed
- `max`: Maximum value observed

**Example usage:**
```sql
-- Get average blocks accessed and WCA error statistics per execution
SELECT queryid,
       wca_error -> 'mean' as avg_wca_error,
       wca_error -> 'stddev' as stddev_wca_error,
       blks_accessed -> 'mean' as avg_blocks,
       blks_accessed -> 'stddev' as stddev_blocks
FROM pg_track_optimizer()
WHERE blks_accessed -> 'mean' > 1000
ORDER BY wca_error -> 'mean' DESC;

-- Use the view to get pre-calculated statistics
SELECT queryid, query,
       wca_avg, wca_dev, wca_min, wca_max,
       blks_avg, blks_dev
FROM pg_track_optimizer
WHERE wca_avg > 2.0
ORDER BY wca_avg DESC;
```

The RStats type maintains numerically stable incremental statistics, automatically updating mean, stddev, min, and max as new values are accumulated. This provides richer statistical insight than simple totals or averages, especially useful for understanding the variability in query performance and cardinality estimation across multiple executions.

For detailed documentation of the RStats type including all operators (`+`, `=`, `<->`), aggregate functions, casts, and design decisions, see [rstats.md](rstats.md).

### Managing Statistics

```sql
-- Save current statistics to disk
SELECT pg_track_optimizer_flush();

-- Clear the tracked statistics of the current database
SELECT pg_track_optimizer_reset();
```

Statistics live in shared memory until `pg_track_optimizer_reset()` is called or PostgreSQL shuts down. Every database has its own hash table and its own file, `pg_stat_tmp/pg_track_optimizer.<version>.<database oid>.stat`. With `auto_flush` on (the default) every normally exiting backend writes its own database's file, and a database's file is loaded back the first time that database is touched after a start, so a clean restart loses nothing; a crash loses whatever accumulated since the last flush. Use `pg_track_optimizer_flush()` to save a snapshot of every database explicitly, e.g. before maintenance. `pg_track_optimizer_reset()` clears the current database only. `DROP DATABASE` removes the dropped database's file and its statistics disappear from `pg_track_optimizer()` at once. This happens only if the session running `DROP DATABASE` has the library loaded (always so with `shared_preload_libraries`); otherwise the file stays until removed by hand, and a database that later reuses the same OID would load it.

The file name carries the version of the data layout (`format_version` in `pg_track_optimizer_status`). Builds that change the layout of the files or of the shared memory bump the version; at start, files of any other version are removed, so on an upgrade or a rollback across such a build the statistics start empty. Archive a copy of the files first if the history matters.

#### Upgrading without a restart

The shared memory of the extension is named after the data layout version too. After a package upgrade without a restart, backends that load the new library (`LOAD`, `session_preload_libraries`, the first call of one of its functions) create and use their own shared memory and files, while backends that loaded the old library keep theirs, until the restart. Each build sees only its own statistics; the memory budget is shared. With `shared_preload_libraries` this cannot happen: every backend inherits the library loaded by the postmaster.

> **Note**: `pg_track_optimizer_flush()` and `pg_track_optimizer_reset()` are revoked from `PUBLIC`, so by default only superusers can run them; `GRANT EXECUTE` delegates them to other roles.

### Checking Extension Status

Use `pg_track_optimizer_status()` or the `pg_track_optimizer_status` view to monitor the extension state:

```sql
SELECT * FROM pg_track_optimizer_status;
```

**Example output:**
```
  mode  | entries | mem_used | dsa_size | is_synced | format_version
--------+---------+----------+----------+-----------+----------------
 normal |     412 |   671744 |  1048576 | f         |       20261228
```

| Column | Type | Description |
|--------|------|-------------|
| `mode` | text | Current tracking mode: `disabled`, `normal`, or `forced` |
| `entries` | bigint | Number of queries currently tracked, all databases |
| `mem_used` | bigint | Bytes of the `hash_mem` budget charged, query texts included. One budget for all databases and all library builds running at once; statistics of dropped databases stay charged until restart |
| `dsa_size` | bigint | Shared memory this library build really occupies: its share of the charge plus allocator overhead. Unlike `mem_used`, it does not include other builds running at once after an upgrade without a restart |
| `is_synced` | boolean | Whether the statistics of every database have been flushed to disk (`true` = synced, `false` = pending changes) |
| `format_version` | integer | Version of the data layout (shared memory and files) used by the library loaded in this backend |

This is useful for:
- Verifying the extension is enabled and in the expected mode
- Monitoring `mem_used` against `hash_mem` to avoid silent drops (once the budget is spent, new queries are silently ignored)
- Sizing `hash_mem` against the real footprint, by comparing `dsa_size` with `mem_used` (meaningful while a single build of the library is running)
- Checking if statistics need to be flushed before maintenance or shutdown

## Interpreting Results

### High `avg_avg` (average error)
Indicates consistent estimation errors across the plan. Possible causes:
- **Outdated statistics**: Run `ANALYZE` on affected tables
- **Data correlation**: Planner assumes independence between columns
- **Complex predicates**: Non-linear filters that statistics can't capture

### High `rms_avg` (RMS error)
Suggests a few plan nodes with huge errors.

### High `twa_avg` (time-weighted average error)
The mean error, each node weighted by its exclusive share of the execution time. It is on the same scale as `avg_avg`: `twa_avg ≫ avg_avg` means the errors sit in the nodes that dominate the execution time, `twa_avg ≪ avg_avg` that they sit in cheap nodes.

### High `wca_avg` (cost-weighted average error)
The mean error, each node weighted by its exclusive share of the planned cost. Compared with `avg_avg` it tells whether the errors sit in the nodes the planner considered expensive. Compared with `twa_avg` it shows where the planner's view of the cost and the real time diverge.

### High `temp_avg` (temp blocks)
Indicates queries using temp blocks, which signal work_mem issues rather than optimisation problems:
- **Insufficient work_mem**: Sorts, hash joins, or aggregates spilling to disk
- **Memory-intensive operations**: Queries with high memory requirements exceeding work_mem
- **Quick fix**: Unlike optimisation errors, this can often be resolved by simply increasing work_mem

## Example Workflow

### 1. Enable Tracking in Production
```sql
ALTER SYSTEM SET pg_track_optimizer.mode = 'normal';
ALTER SYSTEM SET pg_track_optimizer.log_min_error = 3.0;
SELECT pg_reload_conf();
```

### 2. Let It Run
The extension will automatically track queries exceeding the error threshold. Problematic queries will appear in PostgreSQL logs with full EXPLAIN ANALYZE output.

### 3. Review Worst Offenders
```sql
SELECT
    query,
    avg_error -> 'mean' AS avg_avg,
    nexecs,
    exec_time -> 'mean' AS avg_time_ms
FROM pg_track_optimizer()
WHERE avg_error -> 'mean' > 2.0
ORDER BY exec_time -> 'mean' DESC;
```

### 4. Investigate and Fix
- Check if `ANALYZE` is running regularly
- Look for missing indexes
- Consider extended statistics for correlated columns
- Review complex WHERE clauses

### 5. Verify Improvements
```sql
-- Reset statistics
SELECT pg_track_optimizer_reset();

-- Run workload again
-- Re-check error metrics
```

## Regression Test Expected Output Files

PostgreSQL's `pg_regress` supports multiple alternative expected output files
(`test.out`, `test_1.out`, `test_2.out`, …).  It tries each in order and
passes if any matches.  This extension uses that mechanism to handle
differences in plan output across PostgreSQL versions.

| File | PostgreSQL version | Key differences |
|------|--------------------|-----------------|
| `expected/pg_track_optimizer.out` | all versions | all EXPLAIN output routed through `portable_explain_analyze`; `Heap Fetches` and `rows=N.00` normalised; `Index Searches` filtered out |
| `expected/join_filtering.out` | all versions | `Index Searches` and `rows=N.00` normalised by `portable_explain_analyze` |
| `expected/subplan.out` | PG 19+ | `SubPlan expr_1` naming (new in PG 19); output via `portable_explain_analyze` |
| `expected/subplan_1.out` | PG 17–18 | `SubPlan 1` naming; output via `portable_explain_analyze` |
| `expected/interface.out` | all versions | No version-specific differences |
| `expected/reread.out` | all versions | No EXPLAIN output; only counts and comparisons |
| `expected/weighted_means.out` | all versions | No EXPLAIN output; only orderings and bounds of the weighted metrics, never timing-dependent values |

## Implementation Notes

- **Filtering metrics**: The extension tracks filtering overhead separately from error calculations via `f_scan_filter` and `f_join_filter` metrics. For leaf nodes (scans), `f_scan_filter` captures `nfiltered1` weighted by relative time and output rows. For JOIN nodes, `f_join_filter` captures `nfiltered1 + nfiltered2` similarly weighted. These metrics help identify inefficient scans or joins where many rows are fetched but filtered out. Filtered tuples are **not** included in error calculations (`avg_error`, `rms_error`, etc.) to keep error metrics focused on cardinality estimation accuracy rather than filtering efficiency.
- **Rescan factor**: `f_rescan` is a qualitative statistic too.  An uncorrelated InitPlan evaluated in a rescanned node is computed once, yet its pages stay in the node's A.  A scan in the recursive term of a recursive CTE runs once per iteration and is counted, although the planner had no other choice.  Passes that stop early (semi and anti joins, `LIMIT`, `> ALL` that fails) read less than full ones, and the factor does not tell them apart.  Worker slots accumulate over Gather rescans, so when the number of launched workers changes between rescans the number of passes is approximate.  Every worker of a non-parallel-aware subtree below Gather reads all of it, at the same time: that duplication is not counted as passes.
- **Parameterised scan factor**: `f_reread` takes table sizes from `pg_class.relpages` in the relcache only, never from the storage manager, so it costs a few field reads per scan node. It is a qualitative statistic: a table that grew since its last VACUUM/ANALYZE inflates it in proportion, detoasting in a scan's quals adds TOAST pages to A but not to P, and non-parameterised rescans and single-pass index scans with poor heap correlation are not covered. An InitPlan is evaluated lazily by the first expression that reads its output, and its pages are subtracted from that node only; the first referring node in a children-first walk of the plan that has run that expression is taken as that node. Quals and target lists count as run once the node fetched a tuple. This is wrong when a qual short-circuits before it reads the output, and when two nodes refer to the same InitPlan output and a Hash Join builds its inner side first. SubPlans and InitPlans in the index conditions of an Index Scan or Index Only Scan are left in: for a parameterised scan, the parent evaluates them when it rescans the scan. The index conditions of the Bitmap Index Scans below a Bitmap Heap Scan are the exception: the heap scan rescans them inside its own call, so their SubPlans and InitPlans are subtracted from it. Parameterisation is decided from the plan (`extParam` minus outputs of uncorrelated InitPlans, Gather rescan parameters and LockRows/ModifyTable `epqParam`), not from the loop counts. Temporary tables are not processed by autovacuum, so they only contribute once a manual VACUUM or ANALYZE gives them a positive `relpages`.
- **Never-executed nodes**: Nodes in unexecuted branches (e.g., alternative index paths in conditional plans) are skipped. Without actual execution, we cannot determine how many tuples these subtrees would have produced, even for a single hypothetical call, making error calculation impossible for these paths.
- **Memory overhead**: Large query texts consume shared memory
- **No automatic cleanup**: Statistics must be manually reset or flushed

## Performance Impact

Measured on 60 vCPU with the dataset fully cached; the full table, test
conditions and workload definitions are in
[`benchmarking.md`](benchmarking.md).

- **`disabled`**: within measurement noise on every workload.
- **`normal`**: 2-5% on point lookups, at 1 to 120 concurrent clients. On
  plans that move many tuples the cost follows `effort`: `rows` stays
  within a few percent, `timing` and `full` cost 35-42%.
- **`forced`**: 4-7% up to 16 concurrent clients; at 60-120 clients
  executing the same query, throughput drops by 55-62%.
- **Memory**: Configurable via `hash_mem`, typically 1-10 MB; entries and
  query texts are charged against it together
- **I/O**: None during operation; flush occurs on explicit call or backend shutdown (configurable via `auto_flush`)

See [Choosing `mode` and `effort`](#choosing-mode-and-effort) for how these
numbers map onto the settings.

## PGXN Distribution

To prepare and publish a release to [PGXN](https://pgxn.org/):

1. **Update the version** consistently in three files:
   - `Makefile` (`EXTVERSION`)
   - `META.json` (`version` and `provides` → `version`, `file`)
   - `pg_track_optimizer.control` (`default_version`)

2. **Commit and tag** the release:
   ```bash
   git commit -am "Release X.Y.Z"
   git tag vX.Y.Z
   ```

3. **Build the distribution zip**:
   ```bash
   make dist
   ```
   This runs `git archive` on `HEAD` and produces
   `pg_track_optimizer-X.Y.Z.zip`, so run it on the tagged commit.  Check
   that the archive builds the way the PGXN client builds it, with a plain
   `make` (no `USE_PGXS`):
   ```bash
   d=$(mktemp -d) && unzip -q pg_track_optimizer-X.Y.Z.zip -d "$d" &&
   make -C "$d/pg_track_optimizer-X.Y.Z"
   ```

4. **Upload to PGXN**:
   ```bash
   pgxn-utils upload pg_track_optimizer-X.Y.Z.zip
   ```
   Or upload manually at https://manager.pgxn.org/upload.

> **Tip**: Install the PGXN client with `pip install pgxn-utils` or `sudo apt install pgxnclient`.

## Licence

This project is licenced under the MIT Licence. See the LICENCE file for details.
