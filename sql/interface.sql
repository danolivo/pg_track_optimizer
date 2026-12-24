CREATE EXTENSION pg_track_optimizer;
SELECT * FROM pg_track_optimizer_reset();

-- Absolute byte figures depend on the platform, so check the invariants that
-- must hold whatever they are: the charge stays inside the budget, and the
-- real footprint covers the charge.
SELECT mode, entries > 0 AS has_entries,
       mem_used > 0 AS has_used,
       mem_used <= pg_size_bytes(current_setting('pg_track_optimizer.hash_mem'))
         AS within_budget,
       dsa_size >= mem_used AS dsa_covers_the_charge,
       is_synced,
       format_version > 0 AS has_format_version
FROM pg_track_optimizer_status;

\d pg_track_optimizer
\df pg_track_optimizer_flush
\df pg_track_optimizer_reset
\d pg_track_optimizer_status

-- The schema is forced by the control file: neither an already-installed
-- extension nor a fresh install may relocate it elsewhere.
ALTER EXTENSION pg_track_optimizer SET SCHEMA public;

-- An SQL definition older than the library, with fewer output columns, is
-- reported instead of being filled past its descriptor.
CREATE FUNCTION pto_stale_definition(OUT dboid oid, OUT queryid bigint)
RETURNS SETOF record
AS '$libdir/pg_track_optimizer', 'pg_track_optimizer'
LANGUAGE C STRICT VOLATILE;
SELECT * FROM pto_stale_definition();
DROP FUNCTION pto_stale_definition;

SELECT * FROM pg_track_optimizer_reset();
DROP EXTENSION pg_track_optimizer;
CREATE EXTENSION pg_track_optimizer SCHEMA public;
