-- Weights of twa_error and wca_error (issues #66 and #67).
--
-- Both are weighted means of the node errors: each node weighs its exclusive
-- share of the time (over all its loops) or of the planned cost (once per
-- loop), the weights are divided by their sum, so both metrics are on the
-- scale of avg_error and stay between the smallest and the largest node
-- error.  Timing is machine dependent, so the checks compare orderings and
-- bounds, never absolute values of twa_error.  The asserts of a cassert
-- build check the same bounds and the time bookkeeping on every execution.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

-- a and b are equal: the planner multiplies their selectivities, 0.1 * 0.1,
-- while the real selectivity of a = 1 AND b = 1 is 0.1.
CREATE TABLE w_outer AS SELECT gs AS id FROM generate_series(1, 100000) gs;
CREATE TABLE w_inner AS
  SELECT gs AS id, gs % 10 AS a, gs % 10 AS b
  FROM generate_series(1, 5000) gs;
ANALYZE w_outer, w_inner;

SET pg_track_optimizer.mode = 'forced';
SET max_parallel_workers_per_gather = 0;

--
-- A single node: every mean of one error is that error.
--
SELECT id FROM w_inner WHERE a = 1 AND b = 1 AND id < 100;

SELECT evaluated_nodes,
       abs(twa_avg - avg_avg) < 1e-9 AS twa_is_avg,
       abs(wca_avg - avg_avg) < 1e-9 AS wca_is_avg,
       avg_avg > 0 AS has_error
FROM pg_track_optimizer
WHERE query LIKE 'SELECT id FROM w_inner WHERE a = 1%';

--
-- Exact estimates: all the means are zero, whatever the plan size.
--
SELECT count(*) FROM w_outer;

SELECT evaluated_nodes, avg_avg, twa_avg, wca_avg
FROM pg_track_optimizer
WHERE query LIKE 'SELECT count(*) FROM w_outer%';

--
-- Limit over an expensive scan.  The Limit costs a fraction of its input:
-- weighed by its share of the root's cost, as before, the scan below got a
-- weight far above 1 and wca_error far above any node error.  Its own
-- exclusive cost is zero now.
--
SELECT id FROM w_inner WHERE a = 2 AND b = 2 LIMIT 1;

SELECT evaluated_nodes,
       wca_max <= avg_max * evaluated_nodes + 1e-9 AS wca_within_errors,
       twa_max <= avg_max * evaluated_nodes + 1e-9 AS twa_within_errors,
       wca_max > 0 AS has_error
FROM pg_track_optimizer
WHERE query LIKE 'SELECT id FROM w_inner WHERE a = 2 AND b = 2 LIMIT%';

--
-- Nested Loop with a misestimated inner side executed in many loops, against
-- the same query forced to a Hash Join.  The filter on w_outer is estimated
-- well, the one on w_inner ten times too low.  In the Nested Loop the inner
-- scan of w_inner runs 200 times and burns nearly all the time, so its error
-- dominates twa_error, which exceeds the plain mean of the errors.  In the
-- Hash Join it runs once, and the scan of w_outer takes most of the time.
-- Weighted by the time of one loop, as before, the inner scan counted for
-- almost nothing and twa_error stayed below avg_error.
--
-- Both runs have the same query id: reset between them.
--
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT count(*) FROM w_outer o JOIN w_inner i ON o.id = i.id
WHERE o.id <= 200 AND i.a = 1 AND i.b = 1;
CREATE TEMP TABLE w_nl AS
  SELECT twa_avg AS twa, avg_avg AS avg FROM pg_track_optimizer
  WHERE query LIKE 'SELECT count(*) FROM w_outer o JOIN w_inner i%';
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;

SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
SET enable_nestloop = off;
SET enable_mergejoin = off;
SELECT count(*) FROM w_outer o JOIN w_inner i ON o.id = i.id
WHERE o.id <= 200 AND i.a = 1 AND i.b = 1;
CREATE TEMP TABLE w_hj AS
  SELECT twa_avg AS twa FROM pg_track_optimizer
  WHERE query LIKE 'SELECT count(*) FROM w_outer o JOIN w_inner i%';
RESET enable_nestloop;
RESET enable_mergejoin;

SELECT nl.twa > nl.avg AS nl_time_in_errors, nl.twa >= hj.twa AS nl_weighs_more
FROM w_nl nl, w_hj hj;

--
-- InitPlans and CTEs: their time is subtracted from the node that evaluated
-- them, not from the node they are attached to.  Only the bounds and the
-- cassert checks can be tested here.
--
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

-- InitPlan attached above the join, evaluated by the scan of w_inner
SELECT count(*) FROM w_outer o JOIN w_inner i ON o.id = i.id
WHERE i.a = (SELECT max(a) FROM w_inner WHERE id < 10);

-- One WITH query read by two CTE Scans
WITH c AS MATERIALIZED (SELECT id FROM w_inner WHERE a = 3 AND b = 3)
SELECT count(*) FROM c c1 JOIN c c2 USING (id);

-- Parallel plans: the time of the nodes below a Gather is summed over the
-- participants and may exceed the Gather's own.  With an InitPlan that the
-- Gather evaluates itself.
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SELECT count(*) FROM w_inner WHERE a = 4 AND b = 4;
SELECT count(*) FROM w_inner WHERE a = (SELECT max(id) % 10 FROM w_outer);
RESET max_parallel_workers_per_gather;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;

SELECT twa_cnt = nexecs AS twa_collected,
       twa_min >= 0 AND twa_max <= avg_max * evaluated_nodes + 1e-9
         AS twa_within_errors,
       wca_min >= 0 AND wca_max <= avg_max * evaluated_nodes + 1e-9
         AS wca_within_errors,
       sf_min >= 0 AND sf_max >= sf_min AS sf_defined
FROM pg_track_optimizer
WHERE query LIKE '%w_inner%' AND query NOT LIKE '%pg_track_optimizer%'
ORDER BY query COLLATE "C";

RESET max_parallel_workers_per_gather;
DROP TABLE w_outer, w_inner;
DROP EXTENSION pg_track_optimizer;
