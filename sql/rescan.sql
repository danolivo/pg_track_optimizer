-- Non-parameterised rescan factor (f_rescan, see plan_error.h): which plans
-- give a sample and which give none, and the exact value for each kind of
-- repetition.  Needs effort = 'full'.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

CREATE TABLE rs_small (id integer PRIMARY KEY, k integer, payload text)
  WITH (parallel_workers = 0);
INSERT INTO rs_small SELECT g, g % 10, md5(g::text) FROM generate_series(1, 1000) g;
CREATE TABLE rs_big (id integer, small_id integer);
INSERT INTO rs_big SELECT g, g % 1000 + 1 FROM generate_series(1, 20000) g;
CREATE TABLE rs_tiny (k integer, v text);
INSERT INTO rs_tiny SELECT g, md5(g::text) FROM generate_series(0, 9) g;
VACUUM ANALYZE rs_small, rs_big, rs_tiny;

SET pg_track_optimizer.mode = 'forced';
SET pg_track_optimizer.effort = 'full';
SET max_parallel_workers_per_gather = 0;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_memoize = off;
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SET enable_indexonlyscan = off;

-- The inner side of a Nested Loop without Materialize: the join clause
-- cannot parameterise a Seq Scan, so rs_big is read again for every outer
-- row.
SET enable_material = off;
SELECT count(*) FROM rs_small s JOIN rs_big b ON b.small_id = s.id
WHERE s.id <= 5;

-- The same join with Materialize: rs_big is read once, the rescans read the
-- tuplestore.  The extra qual keeps its queryId apart from the query above
-- on PG 17, which ignores aliases.
SET enable_material = on;
SELECT count(*) FROM rs_small sm JOIN rs_big bm ON bm.small_id = sm.id
WHERE sm.id <= 5 AND bm.id > 0;
SET enable_material = off;

-- A correlated SubPlan whose inner side of a Nested Loop is not
-- parameterised, but runs once per call: its repetitions come from the
-- SubPlan, whose every call has a new parameter value.
SELECT count(*) FROM rs_small o WHERE o.id <= 4
  AND (SELECT count(*) FROM rs_small m CROSS JOIN rs_tiny t
       WHERE m.id = o.id) > 0;

-- A parameterised inner side: new pages on every pass, f_reread's business.
RESET enable_indexscan;
SELECT count(*) FROM rs_big b JOIN rs_small s ON s.id = b.small_id
WHERE b.id <= 100;
SET enable_indexscan = off;

-- A Hash Join reads each table once.
RESET enable_hashjoin;
SELECT count(*) FROM rs_small s JOIN rs_big b ON s.id = b.small_id;
SET enable_hashjoin = off;

-- A parallel Seq Scan: every participant executes it once.
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SELECT count(*) FROM rs_big WHERE id > 0;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
SET max_parallel_workers_per_gather = 0;

-- A hashed SubPlan runs once.
SELECT count(*) FROM rs_small s
WHERE s.id NOT IN (SELECT b.small_id FROM rs_big b WHERE b.id > 19000);

SET pg_track_optimizer.mode = 'disabled';

SELECT
  CASE
    WHEN query LIKE '%rs_small sm JOIN%' THEN 'materialize'
    WHEN query LIKE '%CROSS JOIN rs_tiny%' THEN 'correlated subplan'
    WHEN query LIKE '%b.id <= 100%' THEN 'parameterised'
    WHEN query LIKE '%NOT IN%' THEN 'hashed subplan'
    WHEN query LIKE '%WHERE id > 0%' THEN 'parallel seqscan'
    WHEN query LIKE '%s.id <= 5%' THEN 'nestloop'
    ELSE 'hash join'
  END AS kind, rs_cnt, rs_max > 0 AS positive, nexecs
FROM pg_track_optimizer
WHERE query LIKE 'SELECT count(*) FROM rs_%'
ORDER BY kind;

-- An uncorrelated SubPlan returns the same result on every call, so its
-- rescans are rereads; the scan in a correlated one gets a new parameter
-- value on every call.  Both SubPlans run for every row of rs_small.
SET pg_track_optimizer.mode = 'forced';
SELECT count(*) FROM rs_small u
WHERE u.id + 5000 > ALL (SELECT t.k FROM rs_tiny t);
SELECT count(*) FROM rs_small c
WHERE c.id + 5000 > ALL (SELECT t.k FROM rs_tiny t WHERE t.k <> c.k);
SET pg_track_optimizer.mode = 'disabled';

SELECT CASE WHEN query LIKE '%t.k <> c.k%' THEN 'correlated'
            ELSE 'uncorrelated' END AS kind,
       rs_cnt, rs_max > 0 AS positive
FROM pg_track_optimizer
WHERE query LIKE '%> ALL (SELECT t.k FROM rs_tiny t%'
  AND query NOT LIKE '%pg_track_optimizer%'
ORDER BY kind;

-- Exact values.  The expected value is computed from EXPLAIN (ANALYZE,
-- BUFFERS, VERBOSE) of the same execution and compared with what the
-- extension stored for that EXPLAIN.
CREATE FUNCTION rs_pages(n jsonb) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$
  SELECT coalesce((n->>'Shared Hit Blocks')::float8, 0) +
         coalesce((n->>'Shared Read Blocks')::float8, 0) +
         coalesce((n->>'Local Hit Blocks')::float8, 0) +
         coalesce((n->>'Local Read Blocks')::float8, 0)
$$;

-- Loops of an EXPLAIN node per parallel participant: the workers that
-- executed it, and the leader if it executed it too.
CREATE FUNCTION rs_loops(n jsonb) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE
  loops float8 := (n ->> 'Actual Loops')::float8;
  wl    float8;
  np    integer;
BEGIN
  IF n -> 'Workers' IS NULL THEN
    RETURN loops;
  END IF;
  SELECT coalesce(sum((w ->> 'Actual Loops')::float8), 0),
         count(*) FILTER (WHERE (w ->> 'Actual Loops')::float8 > 0)
  INTO wl, np
  FROM jsonb_array_elements(n -> 'Workers') w;
  IF loops - wl > 0 THEN
    np := np + 1;
  END IF;
  RETURN loops / greatest(np, 1);
END
$$;

-- Finds the node scanning rel (a table name or an alias) with node type typ
-- below EXPLAIN node n.
-- Returns {"node": ..., "base": ...}, where base is the loops per
-- participant of the root of the nearest enclosing SubPlan or InitPlan, or 1.
CREATE FUNCTION rs_find(n jsonb, rel text, typ text, base float8)
RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE
  c     jsonb;
  found jsonb;
BEGIN
  IF rel IN (n ->> 'Relation Name', n ->> 'Alias') AND
     n ->> 'Node Type' = typ THEN
    RETURN jsonb_build_object('node', n, 'base', base);
  END IF;
  FOR c IN SELECT jsonb_array_elements(coalesce(n -> 'Plans', '[]'))
  LOOP
    found := rs_find(c, rel, typ,
                     CASE WHEN c ->> 'Parent Relationship' IN ('SubPlan', 'InitPlan')
                          THEN rs_loops(c) ELSE base END);
    IF found IS NOT NULL THEN
      RETURN found;
    END IF;
  END LOOP;
  RETURN NULL;
END
$$;

-- The loops each scan reported, and its loops per participant
CREATE TEMP TABLE rs_seen (query text, loops float8, per_participant float8);

-- g(n) * A / Q for the scan of scan_rel by a node of scan_type, where n is
-- its loops per participant, divided by those of the enclosing SubPlan or
-- InitPlan if it is correlated, and Q is the page accesses of the top node.
CREATE FUNCTION rs_expected(query text, scan_rel text, scan_type text,
                            correlated bool)
RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE
  res   json;
  plan  jsonb;
  found jsonb;
  n     float8;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, VERBOSE, COSTS OFF, TIMING OFF, ' ||
          'FORMAT JSON) ' || query INTO res;
  plan := res::jsonb -> 0 -> 'Plan';
  found := rs_find(plan, scan_rel, scan_type, 1);
  n := rs_loops(found -> 'node');
  INSERT INTO rs_seen
    VALUES (query, (found -> 'node' ->> 'Actual Loops')::float8, n);
  IF correlated THEN
    n := n / (found ->> 'base')::float8;
  END IF;
  RETURN n / ln(n + 1) *
         rs_pages(found -> 'node') / rs_pages(plan);
END
$$;

SET pg_track_optimizer.mode = 'forced';
CREATE TEMP TABLE rs_exp AS
  -- A Nested Loop rescanning a Seq Scan: n = 5, s close to 1.  The extra
  -- qual keeps its queryId apart from the nestloop query above on PG 17,
  -- where EXPLAIN gets the queryId of the explained query.
  SELECT 'nestloop' AS kind, rs_expected(
    'SELECT count(*) FROM rs_small sx JOIN rs_big bx ON bx.small_id = sx.id
     WHERE sx.id <= 5 AND bx.id <> 0', 'rs_big', 'Seq Scan', false) AS v
  UNION ALL
  -- An uncorrelated SubPlan without Materialize, not hashed because the
  -- operator is not an equality: run once per row of rs_small passing the
  -- first qual
  SELECT 'uncorrelated subplan', rs_expected(
    'SELECT count(*) FROM rs_small su
     WHERE su.id <= 5 AND su.id + 5000 > ALL (SELECT bu.small_id FROM rs_big bu)',
    'rs_big', 'Seq Scan', false)
  UNION ALL
  -- A correlated SubPlan run 4 times, each call rescanning rs_tiny for the
  -- 3 rows of m: n = 12 / 4 = 3, and s well below 1
  SELECT 'correlated subplan', rs_expected(
    'SELECT count(*) FROM rs_small oc WHERE oc.id <= 4
       AND (SELECT count(*) FROM rs_small mc CROSS JOIN rs_tiny tc
            WHERE mc.k = oc.k AND mc.id <= 30) > 0',
    'rs_tiny', 'Seq Scan', true)
  UNION ALL
  -- A correlated InitPlan inside a correlated SubPlan, evaluated lazily: the
  -- CASE reads it in 3 of the 6 calls, and each time rs_tiny ti2 is rescanned
  -- for the 5 rows of ti1.  n = 15 / 3 = 5, the passes per evaluation of the
  -- InitPlan, not 15 / 6 per call of the SubPlan.
  SELECT 'correlated initplan', rs_expected(
    'SELECT count(*) FROM rs_small oi WHERE oi.id <= 6
       AND (SELECT CASE WHEN oi.id % 2 = 0
                        THEN (SELECT count(*) FROM rs_tiny ti1 CROSS JOIN rs_tiny ti2
                              WHERE ti1.k <= oi.k)
                        ELSE 0 END) >= 0',
    'ti2', 'Seq Scan', true);
-- An Index Scan with constant quals only on the inner side
RESET enable_indexscan;
SET enable_seqscan = off;
INSERT INTO rs_exp SELECT 'index scan', rs_expected(
  'SELECT count(*) FROM rs_tiny ti JOIN rs_small si
     ON si.id <= 300 AND si.k = ti.k', 'rs_small', 'Index Scan', false);
RESET enable_seqscan;
SET enable_indexscan = off;
-- A Gather on the inner side of a Nested Loop: each rescan starts the
-- workers again, and every participant scans its part once per rescan, so
-- n is the number of rescans, 3.  The extra qual keeps its queryId apart
-- from the nestloop query on PG 17.
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
INSERT INTO rs_exp SELECT 'gather', rs_expected(
  'SELECT count(*) FROM rs_small sg JOIN rs_big bg ON bg.small_id = sg.id
   WHERE sg.id <= 3 AND bg.id >= 0', 'rs_big', 'Seq Scan', false);
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
SET max_parallel_workers_per_gather = 0;
SET pg_track_optimizer.mode = 'disabled';

SELECT e.kind, t.rs_cnt, abs(t.rs_max - e.v) <= 1e-6 * e.v AS exact
FROM rs_exp e JOIN pg_track_optimizer t
  ON t.query LIKE 'EXPLAIN%' AND
     t.query LIKE CASE e.kind WHEN 'nestloop' THEN '%rs_big bx %'
                              WHEN 'uncorrelated subplan' THEN '%rs_big bu)%'
                              WHEN 'correlated subplan' THEN '%rs_tiny tc%'
                              WHEN 'correlated initplan' THEN '%rs_tiny ti2%'
                              WHEN 'index scan' THEN '%rs_small si%'
                              ELSE '%rs_big bg %' END
ORDER BY e.kind;

-- The Gather case: the participants are divided out, so the factor is the
-- one of the passes, below what the loops the node reports would give.  If
-- no worker took part, loops and passes are the same and there is nothing to
-- divide; the number of launched workers may also change between rescans,
-- so neither is printed.
SELECT t.rs_max > 0 AND
       (s.loops = s.per_participant OR
        t.rs_max < s.loops / ln(s.loops + 1)) AS participants_divided_out
FROM rs_seen s, pg_track_optimizer t
WHERE s.query LIKE '%rs_big bg %'
  AND t.query LIKE 'EXPLAIN%' AND t.query LIKE '%rs_big bg %';

-- Clean up
DROP FUNCTION rs_expected, rs_find, rs_loops, rs_pages;
DROP TABLE rs_small, rs_big, rs_tiny;
RESET max_parallel_workers_per_gather;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_memoize;
RESET enable_indexscan;
RESET enable_bitmapscan;
RESET enable_indexonlyscan;
RESET enable_material;
RESET pg_track_optimizer.effort;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
DROP EXTENSION pg_track_optimizer;
