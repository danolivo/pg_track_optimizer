
-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pg_track_optimizer" to load this file. \quit

/* *****************************************************************************
 *
 * The RStats' base type definition is here
 *
 * ****************************************************************************/

CREATE TYPE rstats;

-- Input/Output functions
CREATE FUNCTION rstats_in(cstring)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

CREATE FUNCTION rstats_out(rstats)
RETURNS cstring
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

-- Binary I/O functions
CREATE FUNCTION rstats_recv(internal)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

CREATE FUNCTION rstats_send(rstats)
RETURNS bytea
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

-- Create the type
CREATE TYPE rstats (
  INTERNALLENGTH = 40,
  INPUT          = rstats_in,
  OUTPUT         = rstats_out,
  RECEIVE        = rstats_recv,
  SEND           = rstats_send,
  ALIGNMENT      = double
);
COMMENT ON TYPE rstats IS
  'Incremental statistics type using Welford''s algorithm';

--
-- Initialization operator (double precision -> rstats)
--

CREATE FUNCTION rstats() RETURNS rstats
AS 'MODULE_PATHNAME', 'rstats_empty_constructor'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION rstats(ANYELEMENT) RETURNS rstats
AS 'MODULE_PATHNAME', 'rstats_constructor'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION rstats_init_double(double precision)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;
CREATE FUNCTION rstats_init_int4(integer)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;
CREATE FUNCTION rstats_init_numeric(numeric)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

-- Cast to rstats
--
-- ASSIGNMENT, not IMPLICIT: an IMPLICIT cast is a candidate during ordinary
-- operator/function overload resolution, not just in assignment contexts.
-- With these casts IMPLICIT, `numeric + integer` became ambiguous database-
-- wide: the resolver found two equally-reachable candidates -
-- numeric_add(numeric,numeric) via the built-in integer->numeric cast, and
-- +(rstats,integer) via a numeric->rstats cast minted by this extension -
-- and refused to pick one ("operator is not unique: numeric + integer").
-- That broke a real application transaction (a month-end cost-allocation
-- query, unrelated to this extension) once pg_track_optimizer was installed
-- into `public`.
-- ASSIGNMENT still allows `INSERT`/`UPDATE` into an rstats column and
-- function-return coercion; it is simply excluded from expression-level
-- operator resolution, which is all that is needed here - every place this
-- extension or its tests convert a plain number to rstats already uses an
-- explicit `::rstats` cast.
CREATE CAST (double precision AS rstats)
WITH FUNCTION rstats_init_double(double precision)
AS ASSIGNMENT;
CREATE CAST (integer AS rstats)
WITH FUNCTION rstats_init_int4(integer)
AS ASSIGNMENT;
CREATE CAST (numeric AS rstats)
WITH FUNCTION rstats_init_numeric(numeric)
AS ASSIGNMENT;

-- Binary serialization casts
-- Cast rstats to bytea uses rstats_send directly
CREATE CAST (rstats AS bytea)
WITH FUNCTION rstats_send(rstats)
AS ASSIGNMENT;

-- Wrapper function for bytea to rstats cast
CREATE FUNCTION rstats_from_bytea(bytea)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;

-- Cast bytea to rstats requires wrapper since rstats_recv expects internal
-- Note: This enables round-trip serialization for backups and testing
CREATE CAST (bytea AS rstats)
WITH FUNCTION rstats_from_bytea(bytea)
AS ASSIGNMENT;

--
-- Addition operator (rstats + double precision)
--

CREATE FUNCTION rstats_add(rstats, double precision)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;
COMMENT ON FUNCTION rstats_add(rstats, double precision)
  IS 'Add a new double value to running statistics';
CREATE FUNCTION rstats_add(rstats, integer)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE STRICT;
COMMENT ON FUNCTION rstats_add(rstats, integer)
  IS 'Add a new integer value to running statistics';

-- No COMMUTATOR here: declaring one would mint a shell operator
-- (double precision + rstats) with no implementation behind it.  The
-- operation is not commutative anyway - the value is folded INTO the
-- statistics object, so only the (rstats, value) form exists.
CREATE OPERATOR + (
  LEFTARG  = rstats,
  RIGHTARG = double precision,
  FUNCTION = rstats_add
);
COMMENT ON OPERATOR + (rstats, double precision)
  IS 'Add a double value to running statistics';

CREATE OPERATOR + (
  LEFTARG  = rstats,
  RIGHTARG = integer,
  FUNCTION = rstats_add
);
COMMENT ON OPERATOR + (rstats, integer)
  IS 'Add an integer value to running statistics';

-- Equality comparison operator
CREATE FUNCTION rstats_eq(rstats, rstats)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'rstats_eq'
    LANGUAGE C IMMUTABLE STRICT;

COMMENT ON FUNCTION rstats_eq(rstats, rstats)
  IS 'Check equality of two rstats objects';

CREATE OPERATOR = (
  LEFTARG  = rstats,
  RIGHTARG = rstats,
  FUNCTION = rstats_eq,
  COMMUTATOR = =
);

COMMENT ON OPERATOR = (rstats, rstats) IS 'Equality operator for rstats type';

-- Field accessor operator
CREATE FUNCTION rstats_get_field(rstats, text)
RETURNS double precision
AS 'MODULE_PATHNAME', 'rstats_get_field'
LANGUAGE C IMMUTABLE STRICT;

COMMENT ON FUNCTION rstats_get_field(rstats, text)
  IS 'Access rstats field by name using -> operator';

CREATE OPERATOR -> (
  LEFTARG  = rstats,
  RIGHTARG = text,
  FUNCTION = rstats_get_field
);

COMMENT ON OPERATOR -> (rstats, text)
  IS 'Field accessor operator for rstats type (e.g., stats -> ''mean'')';

--
-- Aggregate function for collecting values into rstats
--

CREATE FUNCTION rstats_agg_sfunc(rstats, double precision)
RETURNS rstats
AS 'MODULE_PATHNAME'
LANGUAGE C IMMUTABLE;
COMMENT ON FUNCTION rstats_agg_sfunc(rstats, double precision)
  IS 'State transition function for rstats_agg aggregate';

CREATE AGGREGATE rstats_agg(double precision) (
  SFUNC = rstats_agg_sfunc,
  STYPE = rstats
);
COMMENT ON AGGREGATE rstats_agg(double precision)
  IS 'Aggregate function that collects values and computes running statistics';

CREATE FUNCTION rstats_distance(rstats, rstats)
RETURNS float8
AS 'MODULE_PATHNAME', 'rstats_distance'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR <-> (
    LEFTARG = rstats,
    RIGHTARG = rstats,
    FUNCTION = rstats_distance,
    COMMUTATOR = <->
);

COMMENT ON OPERATOR <-> (rstats, rstats) IS
'Mahalanobis distance between two statistical distributions (lower = more similar)';

/* *****************************************************************************
 *
 * The pg_track_optimizer's UI objects is defined here
 *
 * ****************************************************************************/

/*
 * pg_track_optimizer - the tracked statistics of one database, or of every
 * database when db is NULL (the default).  Not STRICT on purpose.
 */
CREATE FUNCTION pg_track_optimizer(
	db					Oid DEFAULT NULL,
	OUT dboid			Oid,
	OUT queryid			bigint,
	OUT query           text,
	OUT avg_error		rstats,
	OUT rms_error		rstats,
	OUT twa_error		rstats,
	OUT wca_error		rstats,
	OUT blks_accessed   rstats,
	OUT temp_blks       rstats,
	OUT exec_time       rstats,
	OUT f_join_filter   rstats,
	OUT f_scan_filter   rstats,
	OUT f_worst_splan   rstats,
	OUT f_reread        rstats,
	OUT f_rescan        rstats,
	OUT njoins          rstats,
	OUT evaluated_nodes integer,
	OUT plan_nodes      integer,
	OUT nexecs          bigint
)
RETURNS setof record
AS 'MODULE_PATHNAME', 'pg_track_optimizer'
LANGUAGE C VOLATILE;

/*
 * Show queries from current database and expose statistical data as a set of
 * separate columns.  Only the current database's table is read.
 */
CREATE VIEW pg_track_optimizer AS SELECT
  t.queryid, t.query,

  /* Average error statistics */
  t.avg_error -> 'min' AS avg_min, t.avg_error -> 'max' AS avg_max,
  t.avg_error -> 'count' AS avg_cnt,
  t.avg_error -> 'mean' AS avg_avg, t.avg_error -> 'stddev' AS avg_dev,

  /* RMS error statistics */
  t.rms_error -> 'min' AS rms_min, t.rms_error -> 'max' AS rms_max,
  t.rms_error -> 'count' AS rms_cnt,
  t.rms_error -> 'mean' AS rms_avg, t.rms_error -> 'stddev' AS rms_dev,

  /* Time-weighted average error statistics */
  t.twa_error -> 'min' AS twa_min, t.twa_error -> 'max' AS twa_max,
  t.twa_error -> 'count' AS twa_cnt,
  t.twa_error -> 'mean' AS twa_avg, t.twa_error -> 'stddev' AS twa_dev,

  /* Planning error, weighted by cost factor */
  t.wca_error -> 'min' AS wca_min, t.wca_error -> 'max' AS wca_max,
  t.wca_error -> 'count' AS wca_cnt,
  t.wca_error -> 'mean' AS wca_avg, t.wca_error -> 'stddev' AS wca_dev,

  /* Blocks statistics */
  t.blks_accessed -> 'min' AS blks_min, t.blks_accessed -> 'max' AS blks_max,
  t.blks_accessed -> 'count' AS blks_cnt,
  t.blks_accessed -> 'mean' AS blks_avg, t.blks_accessed -> 'stddev' AS blks_dev,

  /* Temp blocks statistics (work_mem indicator) */
  t.temp_blks -> 'min' AS temp_min, t.temp_blks -> 'max' AS temp_max,
  t.temp_blks -> 'count' AS temp_cnt,
  t.temp_blks -> 'mean' AS temp_avg, t.temp_blks -> 'stddev' AS temp_dev,

  /* Execution time statistics (milliseconds) */
  t.exec_time -> 'min' AS time_min, t.exec_time -> 'max' AS time_max,
  t.exec_time -> 'count' AS time_cnt,
  t.exec_time -> 'mean' AS time_avg, t.exec_time -> 'stddev' AS time_dev,

  /* JOIN filtering factor statistics (time-weighted filtering overhead) */
  t.f_join_filter -> 'min' AS jf_min, t.f_join_filter -> 'max' AS jf_max,
  t.f_join_filter -> 'count' AS jf_cnt,
  t.f_join_filter -> 'mean' AS jf_avg, t.f_join_filter -> 'stddev' AS jf_dev,

  /* Scan filtering factor statistics (time-weighted filtering overhead) */
  t.f_scan_filter -> 'min' AS sf_min, t.f_scan_filter -> 'max' AS sf_max,
  t.f_scan_filter -> 'count' AS sf_cnt,
  t.f_scan_filter -> 'mean' AS sf_avg, t.f_scan_filter -> 'stddev' AS sf_dev,

  /* Worst SubPlan factor (nloops / ln(nloops + 1) * time share) statistics */
  t.f_worst_splan -> 'min' AS sp_min, t.f_worst_splan -> 'max' AS sp_max,
  t.f_worst_splan -> 'count' AS sp_cnt,
  t.f_worst_splan -> 'mean' AS sp_avg, t.f_worst_splan -> 'stddev' AS sp_dev,

  /* Parameterised scan factor statistics */
  t.f_reread -> 'min' AS rr_min, t.f_reread -> 'max' AS rr_max,
  t.f_reread -> 'count' AS rr_cnt,
  t.f_reread -> 'mean' AS rr_avg, t.f_reread -> 'stddev' AS rr_dev,

  /* Non-parameterised rescan factor statistics */
  t.f_rescan -> 'min' AS rs_min, t.f_rescan -> 'max' AS rs_max,
  t.f_rescan -> 'count' AS rs_cnt,
  t.f_rescan -> 'mean' AS rs_avg, t.f_rescan -> 'stddev' AS rs_dev,

  /* Number of JOIN nodes statistics */
  t.njoins -> 'min' AS nj_min, t.njoins -> 'max' AS nj_max,
  t.njoins -> 'count' AS nj_cnt,
  t.njoins -> 'mean' AS nj_avg, t.njoins -> 'stddev' AS nj_dev,

  t.evaluated_nodes, t.plan_nodes, t.nexecs
FROM pg_track_optimizer(
  (SELECT oid FROM pg_database WHERE datname = current_database())) t;
COMMENT ON VIEW pg_track_optimizer IS 'query tracking data for current database';

CREATE FUNCTION pg_track_optimizer_flush()
RETURNS integer
AS 'MODULE_PATHNAME', 'pg_track_optimizer_flush'
LANGUAGE C STRICT VOLATILE;

CREATE FUNCTION pg_track_optimizer_reset()
RETURNS integer
AS 'MODULE_PATHNAME', 'pg_track_optimizer_reset'
LANGUAGE C STRICT VOLATILE;

/*
 * pg_track_optimizer_status - Return current extension status.
 *
 * Returns:
 *   mode           - current tracking mode ('disabled', 'normal', or 'forced')
 *   entries        - number of queries currently tracked, all databases
 *   mem_used       - bytes of the pg_track_optimizer.hash_mem budget charged,
 *                    query texts included.  The budget is one for every
 *                    database and every library version running at once;
 *                    entries of dropped databases stay charged until restart
 *   dsa_size       - shared memory the library of this backend really
 *                    occupies, i.e. its share of the charge plus the
 *                    allocator's own overhead.  Unlike mem_used, it does not
 *                    cover other library versions running at once
 *   is_synced      - whether the statistics of every database are on disk
 *   format_version - version of the data layout (shared memory and files)
 *                    the library of this backend uses
 */
CREATE FUNCTION pg_track_optimizer_status(
	OUT mode           text,
	OUT entries        bigint,
	OUT mem_used       bigint,
	OUT dsa_size       bigint,
	OUT is_synced      boolean,
	OUT format_version integer
)
RETURNS record
AS 'MODULE_PATHNAME', 'pg_track_optimizer_status'
LANGUAGE C STRICT VOLATILE;

CREATE VIEW pg_track_optimizer_status AS
  SELECT * FROM pg_track_optimizer_status();

COMMENT ON VIEW pg_track_optimizer_status IS
  'Current status of the pg_track_optimizer extension';

/* *****************************************************************************
 *
 * Access control
 *
 * The tracked data includes query texts of all users and all databases, so
 * reading or managing it is restricted to superusers by default.  The DBA
 * can delegate with plain GRANTs.  Note that reading through the view needs
 * both SELECT on the view and EXECUTE on the pg_track_optimizer() function:
 * function permissions inside a view are checked as the calling user.
 *
 * USAGE on the schema itself is a separate matter from the per-object grants
 * below: without it, an unqualified reference to any object here - even one
 * a role has been explicitly granted - resolves as "does not exist" rather
 * than "permission denied", because name lookup skips schemas the caller
 * cannot see into.  A freshly created schema grants USAGE to nobody but its
 * owner, unlike the "public" schema this extension used to default to, so
 * grant it back explicitly; it exposes no data by itself.
 *
 * ****************************************************************************/

GRANT USAGE ON SCHEMA @extschema@ TO PUBLIC;

REVOKE ALL ON FUNCTION pg_track_optimizer(oid) FROM PUBLIC;
REVOKE ALL ON pg_track_optimizer FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_track_optimizer_flush() FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_track_optimizer_reset() FROM PUBLIC;

-- Status contains no query texts and may stay generally readable.
GRANT SELECT ON pg_track_optimizer_status TO PUBLIC;
