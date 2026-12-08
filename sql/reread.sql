-- Page re-reading factor (f_reread).
--
-- For every executed scan node, A is its page accesses (shared + local,
-- hits + reads) and P is the relpages sum of the relations it reads.
-- f_reread = max over scan nodes of max(0, A - P) / page accesses of the
-- query.  It needs per-node buffer usage, i.e. effort = 'full'.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

CREATE TABLE rr_small (id integer PRIMARY KEY, payload text);
INSERT INTO rr_small SELECT g, md5(g::text) FROM generate_series(1, 1000) g;
CREATE TABLE rr_big (id integer, small_id integer);
INSERT INTO rr_big SELECT g, g % 1000 + 1 FROM generate_series(1, 20000) g;
VACUUM ANALYZE rr_small, rr_big;

-- Never vacuumed or analysed: relpages stays 0, so its size is unknown.
-- Autovacuum is off so that it cannot become known in the middle of the test.
CREATE TABLE rr_unknown (id integer) WITH (autovacuum_enabled = off);
INSERT INTO rr_unknown SELECT generate_series(1, 1000);

SET pg_track_optimizer.mode = 'forced';
SET pg_track_optimizer.effort = 'full';
SET max_parallel_workers_per_gather = 0;

-- The inner side of a Nested Loop reads rr_small and its index once per
-- outer row: almost every page access of the query is a repeated one.
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT count(*) FROM rr_big b JOIN rr_small s ON s.id = b.small_id;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;

-- A single Seq Scan reads every page of a freshly vacuumed table once.
SELECT count(*) FROM rr_big;

-- The only scanned relation has unknown relpages: no sample is added.
SELECT count(*) FROM rr_unknown;

SET pg_track_optimizer.mode = 'disabled';

SELECT rr_cnt, rr_max > 0.9 AS rereads_dominate, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%FROM rr_big b JOIN rr_small s%'
  AND query NOT LIKE '%pg_track_optimizer%';

SELECT rr_cnt, rr_max = 0 AS no_rereads, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%count(*) FROM rr_big%'
  AND query NOT LIKE '%JOIN%'
  AND query NOT LIKE '%pg_track_optimizer%';

SELECT rr_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%count(*) FROM rr_unknown%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- Clean up
DROP TABLE rr_small, rr_big, rr_unknown;
RESET max_parallel_workers_per_gather;
RESET pg_track_optimizer.effort;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
DROP EXTENSION pg_track_optimizer;
