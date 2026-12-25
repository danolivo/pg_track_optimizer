/*
 * Below an early-terminating node the planner expects only a share of a
 * node's full run, see #77 and child_row_fraction().  Every estimate below is
 * exact for the rows the planner expected, so the queries must show no error;
 * only the one with a misestimated filter must keep it.
 */
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS cleaned;

SET pg_track_optimizer.mode = 'forced';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE et (x integer, y integer) WITH (autovacuum_enabled = off);
INSERT INTO et (x, y) SELECT g, (g * 7919) % 10000 FROM generate_series(1, 10000) g;
CREATE INDEX et_x_idx ON et (x);
CREATE TABLE eo (id integer) WITH (autovacuum_enabled = off);
INSERT INTO eo (id) SELECT g FROM generate_series(1, 10) g;
CREATE TABLE eg (a integer, b integer) WITH (autovacuum_enabled = off);
INSERT INTO eg (a, b) SELECT g / 100, (g * 7919) % 10000 FROM generate_series(0, 9999) g;
CREATE INDEX eg_a_idx ON eg (a);
VACUUM ANALYZE et, eo, eg;

-- MIN() over an index: a Limit in an InitPlan
SELECT min(x) FROM et;

-- A Limit over a Seq Scan
SELECT x FROM et LIMIT 1;

-- With an OFFSET the child produces OFFSET + LIMIT rows
SELECT count(*) FROM (SELECT x FROM et OFFSET 100 LIMIT 10) s;

-- A Sort gets the fraction, the Seq Scan below it runs to the end
SELECT count(*) FROM (SELECT y FROM et ORDER BY y LIMIT 5) s;

-- A Limit on the inner side of a Nested Loop: the fraction is per loop
SELECT count(*) FROM eo, LATERAL (SELECT x FROM et WHERE et.x > eo.id LIMIT 1) s;

-- An EXISTS SubPlan stops at the first row of each call
SELECT count(*) FILTER (WHERE e)
FROM (SELECT EXISTS (SELECT 1 FROM et WHERE et.x > eo.id) AS e FROM eo) s;

-- The cost of an InitPlan attached to the Limit is not a part of its child's
SELECT x, (SELECT sum(id) FROM eo) FROM et LIMIT 1;

-- A window frame covering the whole input: the scan runs to the end
SELECT count(*) OVER () FROM et LIMIT 1;

-- An Incremental Sort reads the first group before its first output row
SELECT a, b FROM eg ORDER BY a, b LIMIT 1;

-- Below another Limit the OFFSET rows are still read in full: 101, not 11
SELECT count(*) FROM (SELECT * FROM (SELECT b FROM eg OFFSET 100 LIMIT 10) q LIMIT 1) s;

-- A misestimated filter under a Limit: the scan runs to the end, an error
SELECT count(*) FROM (SELECT x FROM et WHERE x % 2 = 3 LIMIT 10) s;

SELECT query, evaluated_nodes,
  avg_avg = 0 AS no_error,
  twa_cnt = nexecs AND wca_cnt = nexecs AS collected,
  twa_avg = 0 AND wca_avg = 0 AS no_weighted_error
FROM pg_track_optimizer
WHERE query LIKE '%FROM et%' AND query NOT LIKE '%pg_track_optimizer%'
ORDER BY query COLLATE "C";

/*
 * Small errors only.  The startup cost of an Incremental Sort includes
 * sorting the first group, so the scan is expected to produce a little more
 * than the group, instead of one row.  The outer Limit over a subquery was
 * costed over the SubqueryScan removed from the plan, so the inner Limit
 * expects 2 rows instead of 1; its scan expects 102 rows instead of 11.
 */
SELECT query, avg_avg * evaluated_nodes < 1 AS small_error
FROM pg_track_optimizer
WHERE query LIKE '%FROM eg%' AND query NOT LIKE '%pg_track_optimizer%'
ORDER BY query COLLATE "C";

DROP TABLE et, eo, eg;
SELECT pg_track_optimizer_reset() >= 0 AS cleaned;
DROP EXTENSION pg_track_optimizer;
