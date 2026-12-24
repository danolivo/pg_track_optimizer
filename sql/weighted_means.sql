/*
 * twa_error and wca_error are weighted means of the node errors, see #56,
 * #66 and #67: they must stay within the range of the node errors whatever
 * the plan shape, and a cheap plan root (a Limit, MIN()/MAX() over an index)
 * must not inflate the weights of its subtree.
 */
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS cleaned;

SET pg_track_optimizer.mode = 'forced';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE wm_test (x integer) WITH (autovacuum_enabled = off);
INSERT INTO wm_test (x) SELECT g FROM generate_series(1, 10000) g;
CREATE INDEX wm_test_x_idx ON wm_test (x);
VACUUM ANALYZE wm_test;

-- A single-node plan: both weighted means are the plain mean
SELECT x FROM wm_test WHERE x % 10 = 0 AND x <= 20;

-- A Limit far cheaper than the Seq Scan below it
SELECT x FROM wm_test WHERE x % 10 = 0 LIMIT 1;

-- MIN() over an index: a cheap Limit inside an InitPlan
SELECT min(x) FROM wm_test;

/*
 * No node error here can exceed ln(10000): plan_rows is clamped to at least
 * one row, and no node produces more than 10000 rows.  So neither can a
 * weighted mean of them.
 */
SELECT
  query, plan_nodes,
  avg_avg > 0. AS has_error,
  CASE WHEN plan_nodes = 1 THEN abs(twa_avg - avg_avg) < 1e-9 END AS twa_is_avg,
  CASE WHEN plan_nodes = 1 THEN abs(wca_avg - avg_avg) < 1e-9 END AS wca_is_avg,
  twa_max <= ln(10000) AS twa_bounded,
  wca_max <= ln(10000) AS wca_bounded
FROM pg_track_optimizer
WHERE query LIKE 'SELECT %FROM wm_test%'
ORDER BY query COLLATE "C";

DROP TABLE wm_test;
SELECT pg_track_optimizer_reset() >= 0 AS cleaned;
DROP EXTENSION pg_track_optimizer;
