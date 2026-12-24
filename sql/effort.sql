-- Instrumentation effort levels (pg_track_optimizer.effort).
--
-- 'rows' collects per-node row counters only: the estimation-error metrics
-- (avg/rms/wca) and the query-level statistics (exec_time, blocks) are
-- still gathered, while the time-weighted metrics (twa_error, filter and
-- SubPlan factors) are skipped.  'timing' collects every metric except the
-- parameterised scan and rescan factors (f_reread, f_rescan), which need the
-- per-node buffer usage that only 'full' collects.  Every query has a
-- correlated SubPlan, so that it has a parameterised scan for f_reread, and
-- an uncorrelated SubPlan without Materialize, rescanned for every row, for
-- f_rescan.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;

CREATE TABLE effort_test AS SELECT gs AS x FROM generate_series(1, 1000) gs;
ANALYZE effort_test;

SET pg_track_optimizer.mode = 'forced';
SET enable_material = off;

SET pg_track_optimizer.effort = 'rows';
SELECT count(*) FROM effort_test t
WHERE x > 10 AND x <= (SELECT max(e.x) FROM effort_test e WHERE e.x <= t.x)
  AND x > ALL (SELECT -u.x FROM effort_test u);

SET pg_track_optimizer.effort = 'timing';
SELECT sum(x) FROM effort_test t
WHERE x > 20 AND x <= (SELECT max(e.x) FROM effort_test e WHERE e.x <= t.x)
  AND x > ALL (SELECT -u.x FROM effort_test u);

SET pg_track_optimizer.effort = 'full';
SELECT max(x) FROM effort_test t
WHERE x > 30 AND x <= (SELECT max(e.x) FROM effort_test e WHERE e.x <= t.x)
  AND x > ALL (SELECT -u.x FROM effort_test u);

SET pg_track_optimizer.mode = 'disabled';
RESET enable_material;

-- rows effort: estimation errors and query-level stats have one sample,
-- time-weighted metrics, f_reread and f_rescan have none
SELECT avg_cnt, rms_cnt, wca_cnt, twa_cnt, jf_cnt, sf_cnt, sp_cnt, rr_cnt, rs_cnt,
       time_cnt, blks_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%count(*) FROM effort_test t%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- timing effort: every metric but f_reread and f_rescan has a sample
SELECT avg_cnt, rms_cnt, wca_cnt, twa_cnt, jf_cnt, sf_cnt, sp_cnt, rr_cnt, rs_cnt,
       time_cnt, blks_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%sum(x) FROM effort_test t%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- full effort: every metric has a sample
SELECT avg_cnt, rms_cnt, wca_cnt, twa_cnt, jf_cnt, sf_cnt, sp_cnt, rr_cnt, rs_cnt,
       time_cnt, blks_cnt, nexecs
FROM pg_track_optimizer
WHERE query LIKE '%max(x) FROM effort_test t%'
  AND query NOT LIKE '%pg_track_optimizer%';

-- Clean up
DROP TABLE effort_test;
RESET pg_track_optimizer.effort;
SELECT pg_track_optimizer_reset() >= 0 AS reset_ok;
DROP EXTENSION pg_track_optimizer;
