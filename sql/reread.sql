-- Parameterised scan factor (f_reread, see plan_error.h): which plans give
-- a sample and which give none.  Needs effort = 'full'.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

CREATE TABLE rr_small (id integer PRIMARY KEY, payload text);
INSERT INTO rr_small SELECT g, md5(g::text) FROM generate_series(1, 1000) g;
CREATE TABLE rr_big (id integer, small_id integer);
INSERT INTO rr_big SELECT g, g % 1000 + 1 FROM generate_series(1, 20000) g;
CREATE TABLE rr_empty (v text);
VACUUM ANALYZE rr_small, rr_big, rr_empty;

-- Never vacuumed or analysed: relpages stays 0, so its size is unknown.
-- Autovacuum is off so that it cannot become known in the middle of the test.
CREATE TABLE rr_unknown (id integer) WITH (autovacuum_enabled = off);
INSERT INTO rr_unknown SELECT generate_series(1, 1000);

SET pg_track_optimizer.mode = 'forced';
SET pg_track_optimizer.effort = 'full';
SET max_parallel_workers_per_gather = 0;

-- The parameterised inner side of a Nested Loop reads rr_small and its index
-- once per outer row: thousands of full scans of rr_small worth of pages,
-- and almost all page accesses of the query.
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT count(*) FROM rr_big b JOIN rr_small s ON s.id = b.small_id;

-- A correlated SubPlan: the scan inside it gets a parameter from the outer
-- query on every call.
SELECT count(*) FROM rr_small s
WHERE s.id > (SELECT max(x.id) - 2 FROM rr_small x WHERE x.id < s.id + 1);

-- The same join with Memoize: the inner scan runs once per distinct key, so
-- it costs far fewer full scans of rr_small.  The WHERE clause keeps its
-- queryId apart from the query above on PG 17, which ignores aliases.
SET enable_memoize = on;
SELECT count(*) FROM rr_big bm JOIN rr_small sm ON sm.id = bm.small_id
WHERE bm.id > 0;
SET enable_memoize = off;

-- A correlated InitPlan inside a correlated SubPlan is recomputed on every
-- call, so the scan using its result is parameterised.  The InitPlan has no
-- scan of its own, so the sample can only come from the rr_small scan.
SELECT count(*) FROM rr_big b WHERE b.id <= 50
  AND (SELECT count(*) FROM rr_small s WHERE s.id = (SELECT b.small_id)) > 0;

-- An uncorrelated InitPlan in the Filter of the parameterised inner scan:
-- it is evaluated inside that scan, but only once, so its pages must not
-- inflate the scan.  With the InitPlan the factor is not above the one with
-- a constant, as the InitPlan only adds to the query's page accesses.
SELECT count(*) FROM rr_big bi JOIN rr_small si ON si.id = bi.small_id
WHERE bi.id <= 100 AND si.payload <> (SELECT max(id)::text FROM rr_big);
SELECT count(*) FROM rr_big bi JOIN rr_small si ON si.id = bi.small_id
WHERE bi.id <= 100 AND si.payload <> 'zzz';

-- A correlated SubPlan in the Index Cond of the parameterised inner scan:
-- the Nested Loop evaluates it when it rescans the inner side, so its pages
-- are not part of the inner scan and must not be subtracted from it.  The
-- SubPlan scans a table with unknown relpages, so the sample can only come
-- from the rr_small scan.
SELECT count(*) FROM rr_big bs JOIN rr_small ss
  ON ss.id = (SELECT max(u.id) FROM rr_unknown u WHERE u.id <= bs.small_id)
WHERE bs.id <= 100;

-- A non-parameterised inner side of a Nested Loop: rescanned on every outer
-- row, but it reads the same pages each time.  That is a different class of
-- planning error, so nothing is added.
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SET enable_indexonlyscan = off;
SELECT count(*) FROM rr_small s JOIN rr_big b ON b.small_id = s.id
WHERE s.id <= 5;
RESET enable_indexscan;
RESET enable_bitmapscan;
RESET enable_indexonlyscan;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;

-- The same join as a Hash Join: each table is scanned once.
SET enable_nestloop = off;
SET enable_mergejoin = off;
SELECT count(*) FROM rr_small s JOIN rr_big b ON s.id = b.small_id;
RESET enable_nestloop;
RESET enable_mergejoin;

-- A single Seq Scan.
SELECT count(*) FROM rr_big;

-- A scan that refers to the result of an InitPlan: computed once, so it is
-- not a parameterisation.
SELECT count(*) FROM rr_big WHERE small_id > (SELECT max(id) - 10 FROM rr_small);

-- A parallel Seq Scan: every participant executes it once.
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SELECT count(*) FROM rr_big WHERE id > 0;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
SET max_parallel_workers_per_gather = 0;

-- LockRows and ModifyTable force their epqParam into extParam of every scan
-- below them, for EvalPlanQual rechecks.  That is not a parameterisation.
SELECT id FROM rr_small WHERE id <= 3 ORDER BY id FOR UPDATE;
UPDATE rr_small SET payload = payload WHERE id <= 3;
DELETE FROM rr_big WHERE id < 0;

-- A genuinely parameterised scan below ModifyTable still counts.
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
UPDATE rr_big SET small_id = small_id FROM rr_small s
WHERE s.id = rr_big.small_id AND rr_big.id <= 1000;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;

SET pg_track_optimizer.mode = 'disabled';

-- Parameterised scans: one sample each
SELECT rr_cnt, rr_max > 100 AS rescans_dominate, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%FROM rr_big b JOIN rr_small s%'
  AND query NOT LIKE '%pg_track_optimizer%';

SELECT rr_cnt, rr_max > 0 AS defined, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%FROM rr_small x WHERE x.id < s.id%'
  AND query NOT LIKE '%pg_track_optimizer%';

SELECT m.rr_cnt, m.rr_max < n.rr_max AS memoize_cheaper
FROM pg_track_optimizer m, pg_track_optimizer n
WHERE m.query LIKE '%FROM rr_big bm JOIN rr_small sm%'
  AND n.query LIKE '%FROM rr_big b JOIN rr_small s%'
  AND m.query NOT LIKE '%pg_track_optimizer%'
  AND n.query NOT LIKE '%pg_track_optimizer%';

SELECT rr_cnt, rr_max > 0 AS defined, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%s.id = (SELECT b.small_id)%'
  AND query NOT LIKE '%pg_track_optimizer%';

SELECT i.rr_cnt, i.rr_max <= c.rr_max AS initplan_not_charged
FROM pg_track_optimizer i, pg_track_optimizer c
WHERE i.query LIKE '%si.payload <> (SELECT max(id)%'
  AND c.query LIKE '%si.payload <> ''zzz''%'
  AND i.query NOT LIKE '%pg_track_optimizer%'
  AND c.query NOT LIKE '%pg_track_optimizer%';

SELECT rr_cnt, rr_max > 1 AS index_cond_subplan_kept, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%FROM rr_big bs JOIN rr_small ss%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- No parameterised scan: no sample
SELECT
  CASE
    WHEN query LIKE '%s.id <= %' THEN 'nestloop, not parameterised'
    WHEN query LIKE '%JOIN rr_big b%' THEN 'hash join'
    WHEN query LIKE '%(SELECT max(id)%' THEN 'initplan'
    WHEN query LIKE '%WHERE id > 0%' THEN 'parallel seqscan'
    ELSE 'seqscan'
  END AS kind, rr_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE 'SELECT count(*) FROM rr_%'
  AND query NOT LIKE '%rr_big b JOIN%'
  AND query NOT LIKE '%rr_big bm JOIN%'
  AND query NOT LIKE '%rr_big bi JOIN%'
  AND query NOT LIKE '%rr_big bs JOIN%'
  AND query NOT LIKE '%FROM rr_small x%'
  AND query NOT LIKE '%(SELECT b.small_id)%'
ORDER BY kind;

SELECT
  CASE
    WHEN query LIKE '%FOR UPDATE%' THEN 'lockrows'
    WHEN query LIKE 'DELETE%' THEN 'delete'
    WHEN query LIKE '%FROM rr_small s%' THEN 'update, parameterised'
    ELSE 'update'
  END AS kind, rr_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%FOR UPDATE%' OR query LIKE 'UPDATE rr_%'
   OR query LIKE 'DELETE FROM rr_%'
ORDER BY kind;

-- Exact values.  The checks above only bound the factor from below, which a
-- formula without the A / page accesses weight or without the SubPlan or
-- InitPlan subtraction would pass too.  Here the expected value is computed
-- from EXPLAIN (ANALYZE, BUFFERS) of the same execution and relpages, and
-- compared with what the extension stored for that EXPLAIN.
CREATE FUNCTION rr_pages(n jsonb) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$
  SELECT coalesce((n->>'Shared Hit Blocks')::float8, 0) +
         coalesce((n->>'Shared Read Blocks')::float8, 0) +
         coalesce((n->>'Local Hit Blocks')::float8, 0) +
         coalesce((n->>'Local Read Blocks')::float8, 0)
$$;

-- Page accesses of the SubPlans of an EXPLAIN node and of its bitmap
-- subtree: a Bitmap Heap Scan evaluates the Index Cond SubPlans of its
-- Bitmap Index Scans inside its own call.
CREATE FUNCTION rr_subplan_pages(n jsonb) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE
  c     jsonb;
  total float8 := 0;
BEGIN
  FOR c IN SELECT jsonb_array_elements(coalesce(n -> 'Plans', '[]'))
  LOOP
    IF c ->> 'Parent Relationship' = 'SubPlan' THEN
      total := total + rr_pages(c);
    ELSIF c ->> 'Node Type' IN ('Bitmap Index Scan', 'BitmapAnd', 'BitmapOr') THEN
      total := total + rr_subplan_pages(c);
    END IF;
  END LOOP;
  RETURN total;
END
$$;

-- Finds the node scanning rel with node type typ below EXPLAIN node n.
-- Returns {"node": ..., "ip": ...}, where ip is the page accesses of the
-- InitPlans attached to the node's ancestors, or NULL if it is not found.
CREATE FUNCTION rr_find(n jsonb, rel text, typ text, ip float8)
RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE
  c     jsonb;
  found jsonb;
  here  float8 := ip;
BEGIN
  IF n ->> 'Relation Name' = rel AND n ->> 'Node Type' = typ THEN
    RETURN jsonb_build_object('node', n, 'ip', ip);
  END IF;
  FOR c IN SELECT jsonb_array_elements(coalesce(n -> 'Plans', '[]'))
  LOOP
    IF c ->> 'Parent Relationship' = 'InitPlan' THEN
      here := here + rr_pages(c);
    END IF;
  END LOOP;
  FOR c IN SELECT jsonb_array_elements(coalesce(n -> 'Plans', '[]'))
  LOOP
    found := rr_find(c, rel, typ, here);
    IF found IS NOT NULL THEN
      RETURN found;
    END IF;
  END LOOP;
  RETURN NULL;
END
$$;

-- (A / P) * (A / Q) for the scan of scan_rel by a node of scan_type, where
-- A excludes the SubPlans the node evaluated and, if asked, the InitPlans of
-- its ancestors, and Q is the page accesses of the top node.
CREATE FUNCTION rr_expected(query text, scan_rel text, scan_type text,
                            minus_initplans bool)
RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE
  res   json;
  plan  jsonb;
  found jsonb;
  node  jsonb;
  a     float8;
  p     float8;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF, FORMAT JSON) ' ||
          query INTO res;
  plan := res::jsonb -> 0 -> 'Plan';
  found := rr_find(plan, scan_rel, scan_type, 0);
  node := found -> 'node';
  a := rr_pages(node) - rr_subplan_pages(node);
  IF minus_initplans THEN
    a := a - (found ->> 'ip')::float8;
  END IF;
  SELECT relpages INTO p FROM pg_class WHERE relname = scan_rel;
  RETURN (a / p) * (a / rr_pages(plan));
END
$$;

SET pg_track_optimizer.mode = 'forced';
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
CREATE TEMP TABLE rr_exp AS
  -- The weight: s = A / Q is well below 1 here
  SELECT 'weight' AS kind, rr_expected(
    'SELECT count(*) FROM rr_big bx JOIN rr_small sx ON sx.id = bx.small_id
     WHERE bx.id <= 100', 'rr_small', 'Index Only Scan', false) AS v
  UNION ALL
  -- A SubPlan in the inner Filter, scanning a table with unknown relpages
  SELECT 'subplan', rr_expected(
    'SELECT count(*) FROM rr_big by2 JOIN rr_small sy ON sy.id = by2.small_id
     WHERE by2.id <= 100 AND sy.payload <>
       (SELECT max(u.id)::text FROM rr_unknown u WHERE u.id <= by2.small_id)',
    'rr_small', 'Index Scan', false)
  UNION ALL
  -- An uncorrelated InitPlan of the top node, evaluated in the inner Filter.
  -- min() keeps the queryId apart from the similar query above on PG 17.
  SELECT 'initplan', rr_expected(
    'SELECT count(*) FROM rr_big bz JOIN rr_small sz ON sz.id = bz.small_id
     WHERE bz.id <= 100 AND sz.payload <> (SELECT min(id)::text FROM rr_big)',
    'rr_small', 'Index Scan', true);
-- A SubPlan in the Index Cond of a Bitmap Index Scan below the parameterised
-- Bitmap Heap Scan.  min() keeps the queryId apart from the similar query
-- above on PG 17.
SET enable_indexscan = off;
SET enable_indexonlyscan = off;
INSERT INTO rr_exp SELECT 'bitmap', rr_expected(
  'SELECT count(*) FROM rr_big bb JOIN rr_small sb
     ON sb.id = (SELECT min(u.id) FROM rr_unknown u WHERE u.id >= bb.small_id)
   WHERE bb.id <= 100', 'rr_small', 'Bitmap Heap Scan', false);
RESET enable_indexscan;
RESET enable_indexonlyscan;
-- A SubPlan in the TID Cond of a parameterised Tid Scan: TidNext()
-- evaluates it inside the scan's own call on every rescan.
INSERT INTO rr_exp SELECT 'tidscan', rr_expected(
  'SELECT count(*) FROM rr_big bt JOIN rr_small st
     ON st.ctid = (SELECT min(u.ctid) FROM rr_unknown u WHERE u.id >= bt.small_id)
   WHERE bt.id <= 100', 'rr_small', 'Tid Scan', false);
-- A correlated InitPlan in the TID Cond of a Tid Range Scan inside a
-- correlated SubPlan: TidRangeNext() evaluates it inside the scan's call.
INSERT INTO rr_exp SELECT 'tidrange', rr_expected(
  'SELECT count(*) FROM rr_big br WHERE br.id <= 50 AND
     (SELECT count(*) FROM rr_small sr
      WHERE sr.ctid < (SELECT min(u.ctid) FROM rr_unknown u
                       WHERE u.id >= br.small_id)) > 0',
  'rr_small', 'Tid Range Scan', true);
-- A correlated InitPlan in REPEATABLE of a Sample Scan inside a correlated
-- SubPlan: tablesample_init() evaluates it inside the scan's call.
INSERT INTO rr_exp SELECT 'tablesample', rr_expected(
  'SELECT count(*) FROM rr_big bq WHERE bq.id <= 20 AND
     (SELECT count(*) FROM rr_small sq TABLESAMPLE SYSTEM (100)
        REPEATABLE ((SELECT max(u.id) FROM rr_unknown u
                     WHERE u.id >= bq.small_id))
      WHERE sq.id <= bq.small_id) > 0',
  'rr_small', 'Sample Scan', true);
-- The outer filter is pushed into both UNION ALL branches, so two scans
-- refer to the same InitPlan output.  The first one in the plan fetches no
-- tuples and never evaluates its filter: the InitPlan is evaluated in the
-- parameterised scan of the second branch and must be charged to it.
INSERT INTO rr_exp SELECT 'fetched', rr_expected(
  'SELECT count(*) FROM (SELECT v AS k FROM rr_empty
                        UNION ALL
                        SELECT sf.payload FROM rr_big bf
                        JOIN rr_small sf ON sf.id = bf.small_id
                        WHERE bf.id <= 100) u
   WHERE u.k <> (SELECT max(id)::text FROM rr_big)',
  'rr_small', 'Index Scan', true);
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;
SET pg_track_optimizer.mode = 'disabled';

SELECT e.kind, t.rr_cnt, abs(t.rr_max - e.v) <= 1e-6 * e.v AS exact
FROM rr_exp e JOIN pg_track_optimizer t
  ON t.query LIKE 'EXPLAIN%' AND
     t.query LIKE CASE e.kind WHEN 'weight' THEN '%rr_big bx %'
                              WHEN 'subplan' THEN '%rr_big by2 %'
                              WHEN 'bitmap' THEN '%rr_big bb %'
                              WHEN 'tidscan' THEN '%rr_big bt %'
                              WHEN 'tidrange' THEN '%rr_big br %'
                              WHEN 'fetched' THEN '%FROM rr_empty%'
                              WHEN 'tablesample' THEN '%rr_big bq %'
                              ELSE '%rr_big bz %' END
ORDER BY e.kind;

-- A parameterised scan in a query that touches no page at all still adds a
-- sample, equal to 0.
SET pg_track_optimizer.mode = 'forced';
SELECT sum((SELECT count(*) FROM rr_small z TABLESAMPLE SYSTEM (0)
            WHERE z.id = g))
FROM generate_series(1, 5) g;
SET pg_track_optimizer.mode = 'disabled';
SELECT rr_cnt, rr_max, nexecs FROM pg_track_optimizer
WHERE query LIKE '%TABLESAMPLE SYSTEM (0)%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- A parameterised scan of a table with unknown relpages adds no sample.
-- The same statement adds one once ANALYZE gives the table a size.
SET pg_track_optimizer.mode = 'forced';
SELECT count(*) FROM rr_small s WHERE s.id <= 50
  AND s.id >= (SELECT min(u.id) FROM rr_unknown u WHERE u.id >= s.id);
SET pg_track_optimizer.mode = 'disabled';
SELECT rr_cnt, nexecs FROM pg_track_optimizer
WHERE query LIKE '%u.id >= s.id)%' AND query NOT LIKE '%pg_track_optimizer%';
ANALYZE rr_unknown;
SET pg_track_optimizer.mode = 'forced';
SELECT count(*) FROM rr_small s WHERE s.id <= 50
  AND s.id >= (SELECT min(u.id) FROM rr_unknown u WHERE u.id >= s.id);
SET pg_track_optimizer.mode = 'disabled';
SELECT rr_cnt, nexecs FROM pg_track_optimizer
WHERE query LIKE '%u.id >= s.id)%' AND query NOT LIKE '%pg_track_optimizer%';

-- Clean up
DROP FUNCTION rr_expected, rr_find, rr_subplan_pages, rr_pages;
DROP TABLE rr_small, rr_big, rr_unknown, rr_empty;
RESET max_parallel_workers_per_gather;
RESET pg_track_optimizer.effort;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
DROP EXTENSION pg_track_optimizer;
