-- DROP DATABASE must make this extension forget the database being dropped,
-- instead of letting its statistics linger - or worse, resurface as if they
-- belonged to some future database that happens to reuse the same OID (see
-- pgto_store_drop() in pg_track_optimizer.c).
--
-- The dropped database's hash table is abandoned rather than destroyed, and
-- stays charged against the budget until restart, so status figures do not
-- shrink.  What must disappear at once is the database itself: its directory
-- entry, and with it every row pg_track_optimizer() returned for it.  The
-- file side (the statistics file is unlinked) is covered by a TAP test.
CREATE EXTENSION pg_track_optimizer;
SELECT pg_track_optimizer_reset() >= 0 AS cleaned;

CREATE DATABASE pgto_dropdb_probe;
SELECT oid AS probe_oid FROM pg_database
WHERE datname = 'pgto_dropdb_probe' \gset
\c pgto_dropdb_probe
CREATE EXTENSION pg_track_optimizer;
-- Two distinct, never-elsewhere-used query shapes.
SELECT 8675309 AS dropdb_probe_marker_one;
SELECT 'dropdb_probe_marker_two'::text;

\c contrib_regression
SELECT count(*) > 0 AS probe_tracked
FROM pg_track_optimizer() WHERE dboid = :probe_oid;

DROP DATABASE pgto_dropdb_probe;

-- The dropped database can no longer be reached by name, so the view would
-- hide its rows anyway; ask the function directly.
SELECT count(*) AS probe_rows_after_drop
FROM pg_track_optimizer() WHERE dboid = :probe_oid;

SELECT pg_track_optimizer_reset() >= 0 AS cleaned;
DROP EXTENSION pg_track_optimizer;
