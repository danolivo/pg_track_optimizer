/*-------------------------------------------------------------------------
 *
 * pg_track_optimizer.c
 *		Passing through a query plan, detect planning issues.
 *
 * Copyright (c) 2024-2025 Andrei Lepikhov
 *
 * This software may be modified and distributed under the terms
 * of the MIT licence. See the LICENSE file for details.
 *
 * IDENTIFICATION
 *	  contrib/pg_track_optimizer/pg_track_optimizer.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "access/parallel.h"
#include "catalog/pg_database.h"
#include "commands/dbcommands.h"
#include "commands/explain.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#endif
#include "executor/executor.h"
#include "executor/instrument.h"
#include "funcapi.h"
#include "lib/dshash.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/queryjumble.h"
#include "pgstat.h"
#include "port/pg_crc32c.h"
#include "storage/dsm_registry.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"

#include "plan_error.h"
#include "queryid_mask.h"
#include "rstats.h"

#if (PG_VERSION_NUM < 180000)
PG_MODULE_MAGIC;
#else
PG_MODULE_MAGIC_EXT(
					.name = "pg_track_optimizer",
					.version = "0.9.3"
);
#endif

#define DATATBL_NCOLS	(19)

/* INJECTION_POINT() grew a second argument in PostgreSQL 18 */
#if PG_VERSION_NUM >= 180000
#define PGTO_INJECTION_POINT(name) INJECTION_POINT(name, NULL)
#else
#define PGTO_INJECTION_POINT(name) INJECTION_POINT(name)
#endif

#define EXTENSION_NAME "pg_track_optimizer"

/*
 * Version of the data layout - of BOTH the statistics file format and the
 * shared memory structures (PgtoRoot, PgtoDirEntry, PgtoDbState and
 * DSMOptimizerTrackerEntry).  Bump it on any change to any of them.
 *
 * The version is part of the name of the root DSM segment and of every
 * statistics file, so code of one version never meets data of another: after
 * a package upgrade without a restart, backends that load the new library
 * (LOAD, session_preload_libraries, a first function call) create and use
 * their own segment and their own files, while backends still running the
 * old library keep theirs until the restart.
 *
 * One constant for both layouts rather than two on purpose: if a file name
 * carried only the file format version, two coexisting library versions with
 * different shared memory layouts but the same file format would write the
 * same file under two unrelated locks.
 */
#define PGTO_DATA_VERSION	20261227

/* Name of the root DSM segment of this layout version */
#define PGTO_ROOT_NAME		EXTENSION_NAME "." CppAsString2(PGTO_DATA_VERSION)

/*
 * Name of the memory budget segment.  It is deliberately NOT versioned: the
 * budget is one for all databases and all coexisting library versions.  The
 * layout of PgtoBudget is therefore frozen forever - any change to it needs a
 * new segment name.  The DSM registry's size check would refuse an accidental
 * change of its size.
 */
#define PGTO_BUDGET_NAME	EXTENSION_NAME ".budget"

/* Every statistics file of this layout version starts with this prefix */
#define PGTO_FILE_PREFIX	EXTENSION_NAME "." CppAsString2(PGTO_DATA_VERSION) "."

/*
 * The memory budget shared by every database and every library version.
 * FROZEN: see PGTO_BUDGET_NAME.
 */
typedef struct PgtoBudget
{
	/*
	 * Bytes charged to the entries of every hash table: for every entry, the
	 * fixed-size struct plus the query text it owns.  This is the payload the
	 * extension asks the allocator for; the DSA adds its own overhead on top,
	 * so the real footprint runs somewhat above it.
	 *
	 * Read without any lock, written only by the backend that completed (or
	 * removed) the entry being accounted, or by a file load in one step.
	 * Entries of abandoned tables - of dropped databases and of library
	 * versions no longer in use - stay charged until the restart frees their
	 * memory: the charge never claims less than what is really occupied.
	 */
	pg_atomic_uint64	mem;
} PgtoBudget;

/*
 * Root of the shared state of one layout version.
 *
 * Holds one DSA area for everything of this version and a directory that
 * maps a database OID onto that database's state (see PgtoDbState).  Never
 * removed: the DSM registry cannot remove a segment, and roots of library
 * versions no longer in use simply live until the restart.
 */
typedef struct PgtoRoot
{
	/*
	 * LWLock tranches of this layout version, so that waits show up in
	 * pg_stat_activity under names of their own: the DSA, the partitions of
	 * every dshash table (the directory and the per-database tables), and
	 * the per-database flush locks.
	 */
	int					dsa_tranche_id;
	int					hash_tranche_id;
	int					flush_tranche_id;
	dsa_handle			dsah;
	dshash_table_handle	dirh;				/* the directory */

	/*
	 * Number of entries in the hash tables of every database.
	 * Usage:
	 * - Cheap access to the number of elements of the shared tables.
	 * Design choice explanation: should be accessible on read without
	 * acquiring any lock (scalability in read). Written together with the
	 * memory charge, see entry_charge()/entry_release().
	 */
	pg_atomic_uint32	htab_counter;

	/*
	 * Sizes of the shared structures, compared on attach: a mismatch means
	 * that a layout was changed without bumping PGTO_DATA_VERSION.
	 */
	uint32				root_size;
	uint32				dirent_size;
	uint32				dbstate_size;
	uint32				entry_size;
} PgtoRoot;

/*
 * Directory entry: database OID -> the database's state.
 *
 * 'state' doubles as the entry's validity marker, exactly like query_ptr of a
 * hash table entry: it is InvalidDsaPointer until the database's table has
 * been created and its statistics file loaded, and storing the real pointer
 * is the very last step.  An error midway leaves an entry the next opener
 * rebuilds.
 */
typedef struct PgtoDirEntry
{
	Oid					dbOid;		/* hash key */
	dsa_pointer			state;		/* PgtoDbState */
} PgtoDirEntry;

/*
 * Shared state of one database.
 *
 * Allocated in the root's DSA and never freed until the restart, so a pointer
 * to it stays valid for as long as the backend lives: a database's directory
 * entry may be removed (DROP DATABASE) but its state and its hash table are
 * only abandoned.  Hash tables are never destroyed at runtime, so no backend
 * can be left holding a dshash_table pointing at freed memory.
 */
typedef struct PgtoDbState
{
	Oid					dbOid;
	dshash_table_handle	htabh;		/* the database's hash table */

	/*
	 * Serialises the flushes of this database's statistics file.  The load is
	 * serialised by the directory partition lock instead: it happens before
	 * the state is published, see pgto_store_open().
	 */
	LWLock				lock;

	/* Set under 'lock' by DROP DATABASE: never write this file again */
	bool				dropped;

	/* The table differs from what is in the file */
	pg_atomic_uint32	need_syncing;
} PgtoDbState;

/*
 * Backend-local handle of one database's statistics: everything the code
 * working with the data needs, without knowing how the shared objects and the
 * file are named or found.
 */
typedef struct PgtoStore
{
	Oid					dbOid;
	PgtoDbState		   *state;
	dshash_table	   *htab;
} PgtoStore;

/*
 * Key for the tracker hash table.
 * Since it is impossible to imagine when a query could be used in another
 * database, use the database oid to reduce chance of collision and possible
 * other filtering options.
 */
typedef struct DSMOptimizerTrackerKey
{
	Oid			dbOid;
	uint64		queryId;
} DSMOptimizerTrackerKey;

/*
 * Entry in the optimiser tracking hash table.
 *
 * Contains both per-execution snapshots (overwritten each time) and
 * cumulative statistics (accumulated across all executions).
 */
typedef struct DSMOptimizerTrackerEntry
{
	DSMOptimizerTrackerKey	key;

	/* Per-execution statistics (most recent execution only - snapshots) */
	int32					evaluated_nodes;	/* Number of plan nodes evaluated (last execution) */
	int32					plan_nodes;			/* Total number of plan nodes (last execution) */

	/* Cumulative statistics (accumulated across all executions) */
	RStats					avg_error;			/* Average estimation error - running stats */
	RStats					rms_error;			/* Root mean square error - running stats */
	RStats					twa_error;			/* Time-weighted average error - running stats */
	RStats					wca_error;			/* Weighted Cost Average error - running stats */
	RStats					blks_accessed;		/* Block I/O (hits + reads + writes) - running stats */
	RStats					temp_blks;			/* Temp blocks (read + written) - work_mem indicator */
	RStats					exec_time;			/* Execution time per query - running stats (milliseconds) */
	RStats					f_join_filter;	/* Maximum filtered rows (nfiltered1+nfiltered2) across JOIN nodes */
	RStats					f_scan_filter;	/* Maximum nfiltered1 for leaf nodes in the query plan */
	RStats					f_worst_splan;	/* Worst SubPlan factor: (nloops/log(nloops+1)) * (time/total_time) */
	RStats					f_reread;		/* Parameterised scan factor */
	RStats					f_rescan;		/* Non-parameterised rescan factor */
	RStats					njoins;			/* Number of JOIN nodes per execution - running stats */
	int64					nexecs;				/* Number of executions tracked */

	/*
	 * Metadata.
	 *
	 * query_ptr doubles as the entry's validity marker.  A writer sets it to
	 * InvalidDsaPointer as the very first store after inserting the entry and
	 * assigns the real allocation as the very last store of initialization,
	 * so an invalid pointer means "initialization did not complete".  Readers
	 * (sequential scans, flush, reset) skip such entries and the next writer
	 * of the same key rebuilds them, which keeps a failure anywhere in the
	 * initialization window - the query text allocation included - from ever
	 * exposing a half-built entry.
	 *
	 * NB: the allocation is therefore performed into a local variable and
	 * published in a single store.  Keep it the last failure-prone operation
	 * of the window: an error between a successful allocation and that store
	 * orphans the allocation (nothing references it, so not even reset can
	 * reclaim it - only a hash table reset that destroys the DSA does).
	 *
	 * Accessed only under the entry's dshash partition lock; LWLock
	 * acquire/release provides the required memory barriers.
	 */
	dsa_pointer				query_ptr;			/* Pointer to query text in shared memory */
} DSMOptimizerTrackerEntry;

/*
 * The tranche of the partition locks is allocated at runtime, when the root
 * of this layout version is created, so it is filled in by
 * pgto_set_hash_tranche() before any table is created or attached.
 */
static dshash_parameters dsh_params = {
	sizeof(DSMOptimizerTrackerKey),
	sizeof(DSMOptimizerTrackerEntry),
	dshash_memcmp,
	dshash_memhash,
#if PG_VERSION_NUM >= 170000
	dshash_memcpy,
#endif
	0
};

static dshash_parameters dir_params = {
	sizeof(Oid),
	sizeof(PgtoDirEntry),
	dshash_memcmp,
	dshash_memhash,
#if PG_VERSION_NUM >= 170000
	dshash_memcpy,
#endif
	0
};

static void
pgto_set_hash_tranche(int tranche_id)
{
	dsh_params.tranche_id = tranche_id;
	dir_params.tranche_id = tranche_id;
}

/* Shared state of this layout version, attached by pgto_attach_root() */
static PgtoBudget *budget = NULL;
static PgtoRoot *root = NULL;
static dsa_area *area = NULL;
static dshash_table *directory = NULL;

/*
 * The store of the database this backend is connected to.  Opened once and
 * kept for the backend's lifetime: MyDatabaseId never changes, and a database
 * cannot be dropped while a backend is connected to it.
 */
static PgtoStore mystore = {InvalidOid, NULL, NULL};

static bool exit_callback_registered = false;

static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;

static void track_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
								  bool readOnlyTree,
								  ProcessUtilityContext context, ParamListInfo params,
								  QueryEnvironment *queryEnv, DestReceiver *dest,
								  QueryCompletion *qc);

/*
 * The module's work modes:
 * - NORMAL - track the query if the log_min_error threshold is exceeded
 * - FORCED - track each query
 * - DISABLED - do not track any queries
 *
 * XXX: What about DML commands? It seems they use nfilteredX/ntuples2
 * instrumentation fields in a way we don't count here. Is it a subject for
 * correction our method?
 */
typedef enum
{
	TRACK_MODE_NORMAL,
	TRACK_MODE_FORCED,
	/* XXX: Do we need 'frozen' mode ? */
	TRACK_MODE_DISABLED,
} TrackMode;

static const struct config_enum_entry format_options[] = {
	{"normal", TRACK_MODE_NORMAL, false},
	{"forced", TRACK_MODE_FORCED, false},
	{"disabled", TRACK_MODE_DISABLED, false},
	{NULL, 0, false}
};

/*
 * Instrumentation effort levels.  The per-tuple cost of tracking is driven
 * by which executor instrumentation we request, so let the user choose how
 * much to pay:
 *
 * - ROWS: per-node row counters only.  No clock reads.  Still computes the
 *   estimation-error metrics that drive detection (avg/rms/wca error) plus
 *   query-level execution time and buffer statistics, which come from the
 *   cheap query-level instrumentation.  Time-weighted metrics (twa_error,
 *   filter factors, SubPlan factor) are not collected.
 * - TIMING: adds per-node INSTRUMENT_TIMER - two clock reads per tuple per
 *   node - enabling all time-weighted metrics.  This is the default and
 *   matches the historical behaviour metric-wise.
 * - FULL: adds per-node INSTRUMENT_BUFFERS and includes buffer usage in the
 *   logged EXPLAIN output.  The per-node buffer counters feed only the
 *   parameterised scan and rescan factors (f_reread, f_rescan); block
 *   statistics come from the query-level instrumentation.
 *
 * A level is a minimum, not a filter: the metrics follow the instrumentation
 * the query actually has, so a user's EXPLAIN (ANALYZE, BUFFERS) at a lower
 * level adds samples of the metrics it enables.
 */
typedef enum
{
	TRACK_EFFORT_ROWS,
	TRACK_EFFORT_TIMING,
	TRACK_EFFORT_FULL,
} TrackEffort;

static const struct config_enum_entry effort_options[] = {
	{"rows", TRACK_EFFORT_ROWS, false},
	{"timing", TRACK_EFFORT_TIMING, false},
	{"full", TRACK_EFFORT_FULL, false},
	{NULL, 0, false}
};

static int track_mode = TRACK_MODE_DISABLED;
static int track_effort = TRACK_EFFORT_TIMING;
static double log_min_error = -1.0;
static int hash_mem = 4096;

/*
 * Limits the number of query text bytes stored per entry.
 * Query text storage can never be switched off entirely - at least the
 * terminating NUL byte is always stored. Use -1 to leave the length
 * unbounded.
 */
static int query_text_max_length = -1;

static bool auto_flush = true;

/* Per-plan-node instrumentation flags implied by the current effort level */
static inline int
effort_instrument_options(void)
{
	int		options = INSTRUMENT_ROWS;

	if (track_effort >= TRACK_EFFORT_TIMING)
		options |= INSTRUMENT_TIMER;
	if (track_effort >= TRACK_EFFORT_FULL)
		options |= INSTRUMENT_BUFFERS;

	return options;
}

void _PG_init(void);

static uint32 _load_hash_table(PgtoStore *store);
/* _flush_hash_table() result when the write failed below ERROR level */
#define PGTO_FLUSH_FAILED	PG_UINT32_MAX

static uint32 _flush_hash_table(PgtoStore *store, int elevel);
static uint32 pgto_store_flush(PgtoStore *store, bool conditional,
							   int elevel, bool *skipped);
static void pto_before_shmem_exit(int code, Datum arg);

static inline bool
track_optimizer_enabled(QueryDesc *queryDesc, int eflags)
{
	if (IsQueryIdEnabled() && !IsParallelWorker() &&
		queryDesc->plannedstmt->utilityStmt == NULL &&
		(log_min_error >= 0. || track_mode == TRACK_MODE_FORCED) &&
		track_mode != TRACK_MODE_DISABLED &&
		((eflags & EXEC_FLAG_EXPLAIN_ONLY) == 0))
		return true;

	return false;
}

/* -----------------------------------------------------------------------------
 *
 * Shared state: the budget, the versioned root and the per-database stores
 *
 * -------------------------------------------------------------------------- */

/*
 * Build the name of a database's statistics file (or of its temporary file).
 * The only place a file name is built.
 */
static void
pgto_file_path(Oid dbOid, bool tmp, char *path)
{
	snprintf(path, MAXPGPATH, "%s/%s%u.%s", PG_STAT_TMP_DIR, PGTO_FILE_PREFIX,
			 dbOid, tmp ? "tmp" : "stat");
}

/*
 * Remove the statistics files that do not belong to this layout version,
 * including the single pg_track_optimizer.stat of the versions that kept every
 * database in one file.
 *
 * Called while the budget segment is being created, i.e. right after a start
 * (see pgto_init_budget()): there is only one binary, so after a restart
 * nothing but the current version can exist and the files of any other one
 * are dead.  Temporary files of the current version are leftovers of an
 * interrupted flush: no backend of any version can be flushing before its
 * root exists, so remove them too.
 */
static void
pgto_remove_stale_files(void)
{
	DIR			   *dir;
	struct dirent  *de;
	const char	   *ext_prefix = EXTENSION_NAME ".";
	const size_t	ext_prefix_len = strlen(ext_prefix);
	const size_t	cur_prefix_len = strlen(PGTO_FILE_PREFIX);

	dir = AllocateDir(PG_STAT_TMP_DIR);
	while ((de = ReadDirExtended(dir, PG_STAT_TMP_DIR, LOG)) != NULL)
	{
		char	path[MAXPGPATH];
		size_t	len = strlen(de->d_name);

		if (strncmp(de->d_name, ext_prefix, ext_prefix_len) != 0)
			continue;

		/* A statistics file of the current version: keep it */
		if (strncmp(de->d_name, PGTO_FILE_PREFIX, cur_prefix_len) == 0 &&
			len > 5 && strcmp(de->d_name + len - 5, ".stat") == 0)
			continue;

		snprintf(path, sizeof(path), "%s/%s", PG_STAT_TMP_DIR, de->d_name);
		if (unlink(path) < 0)
			ereport(LOG,
					(errcode_for_file_access(),
					 errmsg("[%s] could not remove stale file \"%s\": %m",
							EXTENSION_NAME, path)));
		else
			elog(LOG, "[%s] removed stale file \"%s\"", EXTENSION_NAME, path);
	}
	FreeDir(dir);
}

/*
 * First-time initialization of the budget segment.  Secured by the lock on
 * DSM registry.
 */
static void
#if PG_VERSION_NUM < 190000
pgto_init_budget(void *ptr)
#else
pgto_init_budget(void *ptr, void *arg)
#endif
{
	PgtoBudget *state = (PgtoBudget *) ptr;

	pg_atomic_init_u64(&state->mem, 0);

	/*
	 * The budget segment is created once per postmaster lifetime, by the
	 * first backend of any budget-aware layout version touching the
	 * extension, and every version attaches it before creating its own root.
	 * So right now, under the DSM registry lock, no root of any such version
	 * exists yet and nobody can be flushing: the only safe moment to remove
	 * the files of other versions.  A newer library loaded later without a
	 * restart finds the budget and leaves the files of the running versions
	 * alone; they go at the next start.  A library older than the budget
	 * segment cannot be told apart this way; its files are removed even if
	 * it is still running - it can only ever lose a snapshot that no newer
	 * version would read.
	 */
	pgto_remove_stale_files();
}

/*
 * First-time initialization of the root of this layout version.  Secured by
 * the lock on DSM registry.
 */
static void
#if PG_VERSION_NUM < 190000
pgto_init_root(void *ptr)
#else
pgto_init_root(void *ptr, void *arg)
#endif
{
	PgtoRoot   *state = (PgtoRoot *) ptr;

	Assert(area == NULL && directory == NULL);

#if PG_VERSION_NUM < 190000
	state->dsa_tranche_id = LWLockNewTrancheId();
	state->hash_tranche_id = LWLockNewTrancheId();
	state->flush_tranche_id = LWLockNewTrancheId();
#else
	state->dsa_tranche_id = LWLockNewTrancheId("pgto_dsa");
	state->hash_tranche_id = LWLockNewTrancheId("pgto_hash");
	state->flush_tranche_id = LWLockNewTrancheId("pgto_flush");
#endif
	pgto_set_hash_tranche(state->hash_tranche_id);

	area = dsa_create(state->dsa_tranche_id);
	state->dsah = dsa_get_handle(area);
	dsa_pin(area);

	directory = dshash_create(area, &dir_params, 0);
	state->dirh = dshash_get_hash_table_handle(directory);
	pg_atomic_init_u32(&state->htab_counter, 0);

	state->root_size = sizeof(PgtoRoot);
	state->dirent_size = sizeof(PgtoDirEntry);
	state->dbstate_size = sizeof(PgtoDbState);
	state->entry_size = sizeof(DSMOptimizerTrackerEntry);

}

/*
 * Attach to the budget and to the root of this layout version, creating them
 * on first use.  Using DSM for shared memory segments we need to check
 * attachment at each point where we are going to use it.
 */
static void
pgto_attach_root(void)
{
	bool			found;
	MemoryContext	mctx;

	if (directory != NULL)
		return;

	mctx = MemoryContextSwitchTo(TopMemoryContext);

#if PG_VERSION_NUM < 190000
	budget = GetNamedDSMSegment(PGTO_BUDGET_NAME, sizeof(PgtoBudget),
								pgto_init_budget, &found);
	root = GetNamedDSMSegment(PGTO_ROOT_NAME, sizeof(PgtoRoot),
							  pgto_init_root, &found);
#else
	budget = GetNamedDSMSegment(PGTO_BUDGET_NAME, sizeof(PgtoBudget),
								pgto_init_budget, &found, NULL);
	root = GetNamedDSMSegment(PGTO_ROOT_NAME, sizeof(PgtoRoot),
							  pgto_init_root, &found, NULL);
#endif

	if (found)
	{
		/*
		 * The segment name carries PGTO_DATA_VERSION, so a mismatch here means
		 * a layout was changed without bumping it.  Refuse to read foreign
		 * data rather than corrupt it.
		 */
		if (root->root_size != sizeof(PgtoRoot) ||
			root->dirent_size != sizeof(PgtoDirEntry) ||
			root->dbstate_size != sizeof(PgtoDbState) ||
			root->entry_size != sizeof(DSMOptimizerTrackerEntry))
			ereport(ERROR,
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("[%s] shared memory segment \"%s\" has an unexpected layout",
							EXTENSION_NAME, PGTO_ROOT_NAME),
					 errdetail("The data layout was changed without a change of the data version.")));

		Assert(root->dirh != DSHASH_HANDLE_INVALID);
		pgto_set_hash_tranche(root->hash_tranche_id);
		area = dsa_attach(root->dsah);
		directory = dshash_attach(area, &dir_params, root->dirh, NULL);
	}

	dsa_pin_mapping(area);

#if PG_VERSION_NUM < 190000
	/* Names are backend-local before PostgreSQL 19: register them here */
	LWLockRegisterTranche(root->dsa_tranche_id, "pgto_dsa");
	LWLockRegisterTranche(root->hash_tranche_id, "pgto_hash");
	LWLockRegisterTranche(root->flush_tranche_id, "pgto_flush");
#endif

	MemoryContextSwitchTo(mctx);
}

/*
 * Remove every entry of a table that was never published: no other backend
 * can see it, and nothing in it has been charged to the budget.
 */
static void
pgto_table_clear_unpublished(dshash_table *htab)
{
	dshash_seq_status			stat;
	DSMOptimizerTrackerEntry   *entry;

	dshash_seq_init(&stat, htab, true);
	while ((entry = dshash_seq_next(&stat)) != NULL)
	{
		if (DsaPointerIsValid(entry->query_ptr))
			dsa_free(area, entry->query_ptr);
		dshash_delete_current(&stat);
	}
	dshash_seq_term(&stat);
}

/*
 * Fill a store for the given database state.  The local dshash_table is
 * allocated in the current memory context.
 */
static void
pgto_store_attach(PgtoDbState *state, PgtoStore *store)
{
	Assert(OidIsValid(state->dbOid) &&
		   state->htabh != DSHASH_HANDLE_INVALID);

	store->htab = dshash_attach(area, &dsh_params, state->htabh, NULL);
	store->dbOid = state->dbOid;
	store->state = state;
}

/*
 * Open the store of a database.
 *
 * If the database has no state yet and 'create' is true, create its hash
 * table and load its statistics file.  That happens while holding the
 * exclusive lock of the directory partition, before the state is published:
 * backends of the same database wait for the load to finish, and nobody can
 * flush a table nobody can see yet.  Other databases whose OIDs fall into the
 * same partition wait too - once per database per restart.
 *
 * The store is filled only on success; an error leaves it untouched.  Local
 * structures are allocated in the current memory context.
 *
 * Returns false if the database has no state and 'create' is false.
 */
static bool
pgto_store_open(Oid dbOid, bool create, PgtoStore *store)
{
	PgtoDirEntry   *de;
	PgtoDbState	   *state;
	dsa_pointer		state_ptr;
	PgtoStore		tmp;
	bool			found;

	Assert(directory != NULL && OidIsValid(dbOid));

	de = dshash_find(directory, &dbOid, false);
	if (de != NULL)
	{
		state_ptr = de->state;
		dshash_release_lock(directory, de);

		if (DsaPointerIsValid(state_ptr))
		{
			pgto_store_attach(dsa_get_address(area, state_ptr), store);
			return true;
		}
	}

	if (!create)
		return false;

	de = dshash_find_or_insert(directory, &dbOid, &found);
	if (!found)
		/* Uninitialized memory: mark the entry incomplete first */
		de->state = InvalidDsaPointer;

	if (DsaPointerIsValid(de->state))
	{
		/* Somebody built it between our two lookups */
		state_ptr = de->state;
		dshash_release_lock(directory, de);
		pgto_store_attach(dsa_get_address(area, state_ptr), store);
		return true;
	}

	/*
	 * Build the database's state.  We hold the exclusive partition lock; an
	 * error from here on leaves the directory entry incomplete, and the next
	 * opener builds it again.
	 */
	state_ptr = dsa_allocate0(area, sizeof(PgtoDbState));
	state = (PgtoDbState *) dsa_get_address(area, state_ptr);
	state->dbOid = dbOid;
	LWLockInitialize(&state->lock, root->flush_tranche_id);
	state->dropped = false;
	pg_atomic_init_u32(&state->need_syncing, 0);

	/*
	 * If this throws, the state chunk above leaks: a few dozen bytes until the
	 * restart, after an out-of-memory error.  Not worth a PG_TRY of its own.
	 */
	tmp.dbOid = dbOid;
	tmp.state = state;
	tmp.htab = dshash_create(area, &dsh_params, 0);
	state->htabh = dshash_get_hash_table_handle(tmp.htab);

	PG_TRY();
	{
		/* Failures inside are soft: they leave the table empty */
		(void) _load_hash_table(&tmp);
	}
	PG_CATCH();
	{
		/*
		 * Something unexpected escaped the load.  Do not try to clean the
		 * table up here: the error may have come from inside a dshash
		 * operation that still holds one of the table's partition locks,
		 * and a cleanup scan would wait for that lock forever.  Abandon the
		 * table instead - nobody has seen it - together with whatever the
		 * load reserved against the budget: like any abandoned table, it
		 * stays charged until the restart frees it.  The directory entry
		 * stays incomplete, and the next opener builds a new table.
		 */
		dsa_free(area, state_ptr);
		PG_RE_THROW();
	}
	PG_END_TRY();

	/* This store publishes the database - keep it last */
	de->state = state_ptr;
	dshash_release_lock(directory, de);

	*store = tmp;
	return true;
}

/*
 * Release a store opened for a foreign database.  The backend's own store is
 * kept for its lifetime.
 */
static void
pgto_store_close(PgtoStore *store)
{
	if (store->htab == NULL || store->htab == mystore.htab)
		return;

	dshash_detach(store->htab);
	store->htab = NULL;
	store->state = NULL;
	store->dbOid = InvalidOid;
}

/*
 * Open, for a database state found in the directory, the store to work with:
 * the backend's own store if it is ours, a transient one otherwise.  Close it
 * with pgto_store_close().
 */
static void
pgto_store_for_state(PgtoDbState *state, PgtoStore *store)
{
	if (mystore.state == state)
		*store = mystore;
	else
		pgto_store_attach(state, store);
}

/*
 * Collect the states of every database of this layout version.
 *
 * The directory is released before the caller touches any table, so the
 * directory lock is never held while waiting for a table lock: see the lock
 * order in pgto_store_open().  The states themselves stay valid forever.
 */
static List *
pgto_collect_states(void)
{
	dshash_seq_status	stat;
	PgtoDirEntry	   *de;
	List			   *states = NIL;

	Assert(directory != NULL);

	dshash_seq_init(&stat, directory, false);
	while ((de = dshash_seq_next(&stat)) != NULL)
	{
		if (DsaPointerIsValid(de->state))
			states = lappend(states, dsa_get_address(area, de->state));
	}
	dshash_seq_term(&stat);

	return states;
}

/*
 * Forget a database that DROP DATABASE has just removed: delete its directory
 * entry, so that a database reusing the OID starts from scratch instead of
 * inheriting stale statistics, and unlink its file, so that the data does not
 * come back after a restart.
 *
 * The hash table is abandoned, not destroyed: its memory - and its charge
 * against the budget - is given back by the restart.  No scan, no attach.
 *
 * A late on-exit flush of the dropped database cannot resurrect the file:
 * its backends run their before_shmem_exit callbacks before leaving the
 * ProcArray, and dropdb() waits for them to leave.  A cluster-wide flush that
 * collected the state before the directory entry went away is stopped by the
 * 'dropped' flag, set under the same lock that every flush takes.
 */
static void
pgto_store_drop(Oid dbOid)
{
	PgtoDirEntry   *de;
	PgtoDbState	   *state = NULL;
	char			path[MAXPGPATH];

	pgto_attach_root();

	de = dshash_find(directory, &dbOid, true);
	if (de != NULL)
	{
		if (DsaPointerIsValid(de->state))
			state = (PgtoDbState *) dsa_get_address(area, de->state);
		dshash_delete_entry(directory, de);
	}

	if (state != NULL)
	{
		LWLockAcquire(&state->lock, LW_EXCLUSIVE);
		state->dropped = true;
	}

	pgto_file_path(dbOid, false, path);
	if (unlink(path) < 0 && errno != ENOENT)
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("[%s] could not remove file \"%s\": %m",
						EXTENSION_NAME, path)));

	if (state != NULL)
		LWLockRelease(&state->lock);
}

/*
 * Attach to the shared state and open the store of the database this backend
 * is connected to.
 */
static void
track_attach_shmem(void)
{
	MemoryContext	mctx;

	if (mystore.htab != NULL)
		return;

	pgto_attach_root();

	if (!OidIsValid(MyDatabaseId))
		return;

	mctx = MemoryContextSwitchTo(TopMemoryContext);
	(void) pgto_store_open(MyDatabaseId, true, &mystore);
	MemoryContextSwitchTo(mctx);

	/*
	 * Register the on-exit flush callback in this backend.  Registering it
	 * in _PG_init() is not enough: under shared_preload_libraries _PG_init()
	 * runs in the postmaster only, whose on_exit callbacks are cleared in
	 * forked children (and the postmaster itself fails the IsUnderPostmaster
	 * check in the callback), so auto_flush would never fire anywhere.
	 */
	if (!exit_callback_registered)
	{
		before_shmem_exit(pto_before_shmem_exit, (Datum) 0);
		exit_callback_registered = true;
	}
}

/*
 * Here we need it to enable instrumentation.
 */
static void
explain_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	track_attach_shmem();

	if (track_optimizer_enabled(queryDesc, eflags))
	{
		queryDesc->instrument_options |= effort_instrument_options();
#if PG_VERSION_NUM >= 190000
		/*
		 * Ask core to set up query-level instrumentation for us.  This MUST
		 * be done before standard_ExecutorStart: core inspects
		 * query_instr_options there and allocates query_instr only if it is
		 * non-zero (see standard_ExecutorStart in execMain.c).  Setting the
		 * options later has no effect, and plan_error() needs both timing
		 * and buffer usage from query_instr.
		 */
		queryDesc->query_instr_options |= INSTRUMENT_TIMER | INSTRUMENT_BUFFERS;
#endif
	}

	if (prev_ExecutorStart)
		prev_ExecutorStart(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);

	if (!track_optimizer_enabled(queryDesc, eflags))
		return;

#if PG_VERSION_NUM < 190000
	/*
	 * Pre-19 PostgreSQL has no query_instr; allocate totaltime ourselves in
	 * the per-query context so it goes away at ExecutorEnd.
	 */
	if (queryDesc->totaltime == NULL)
	{
		MemoryContext oldcxt;

		oldcxt = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);
		queryDesc->totaltime = InstrAlloc(1, INSTRUMENT_ALL, false);
		MemoryContextSwitchTo(oldcxt);
	}
#endif
}

/*
 * Copy-paste from auto_explain code
 */
static void
_explain_statement(QueryDesc *queryDesc, double normalized_error)
{
	ExplainState   *es = NewExplainState();
	double			msec;

	if (log_min_error < 0. || normalized_error < log_min_error)
		return;
#if PG_VERSION_NUM >= 190000
	msec = INSTR_TIME_GET_MILLISEC(queryDesc->query_instr->total);
#else
	msec = queryDesc->totaltime->total * 1000.0;
#endif
	/*
	 * We are triggered by an estimation error. So, show only the options which
	 * can be useful to determine a possible solution.  Timing and buffers in
	 * the printed plan reflect what the current effort level collected.
	 */
	es->analyze = (queryDesc->instrument_options & INSTRUMENT_ROWS) != 0;
	es->verbose = false;
	es->buffers = (queryDesc->instrument_options & INSTRUMENT_BUFFERS) != 0;
	es->wal = false;
	es->timing = (queryDesc->instrument_options & INSTRUMENT_TIMER) != 0;
	es->summary = true;
	es->format = EXPLAIN_FORMAT_TEXT;
	es->settings = true;

	ExplainBeginOutput(es);
	ExplainQueryText(es, queryDesc);
	ExplainPrintPlan(es, queryDesc);
	ExplainEndOutput(es);

	/* Remove last line break */
	if (es->str->len > 0 && es->str->data[es->str->len - 1] == '\n')
		es->str->data[--es->str->len] = '\0';

	/*
	 * Note: we rely on the existing logging of context or
	 * debug_query_string to identify just which statement is being
	 * reported.  This isn't ideal but trying to do it here would
	 * often result in duplication.
	 * NOTE: Don't afraid special symbols inside a query plan: errmsg works out
	 * this issue (see, autoexplain do the same).
	 */
	ereport(LOG,
			(errmsg("queryId: "INT64_FORMAT" duration: %.3f ms, relative error: %.4lf, plan:\n%s",
					queryDesc->plannedstmt->queryId, msec, normalized_error,
					es->str->data),
			 errhidestmt(true)));
}

/* The memory budget, in bytes */
static inline uint64
memory_limit(void)
{
	return (uint64) hash_mem * 1024;
}

/*
 * Bytes charged to an entry that owns a query text of 'len' bytes (not
 * counting the terminating NUL).
 */
static inline uint64
entry_memory_cost(Size len)
{
	return (uint64) MAXALIGN(sizeof(DSMOptimizerTrackerEntry)) +
		MAXALIGN(len + 1);
}

/*
 * Is there room in the budget for one more entry costing 'cost' bytes?
 *
 * Deliberately racy: the check is made before the hash table partition lock
 * is held, so concurrent backends may all see room and each admit one entry.
 * The overshoot is bounded by the number of backends inserting at that
 * instant times the cost of an entry - and because the query text is not
 * capped, a single entry can be as large as the longest statement the server
 * accepts.  Sizing hash_mem for a workload of machine-generated statements
 * has to allow for that.
 */
static bool
memory_available(uint64 cost)
{
	return pg_atomic_read_u64(&budget->mem) + cost <= memory_limit();
}

/*
 * Account for an entry entering or leaving the hash table.
 *
 * The counter and the charge always move together, so they are updated in one
 * place: a future change that adds or drops an entry cannot update one and
 * forget the other.  Charge exactly once per completed entry and release
 * exactly once when it is dropped, with the same cost both times.
 */
static void
entry_charge(uint64 cost)
{
	pg_atomic_fetch_add_u32(&root->htab_counter, 1);
	pg_atomic_fetch_add_u64(&budget->mem, cost);
}

static void
entry_release(uint64 cost)
{
	uint64		before;

	pg_atomic_fetch_sub_u32(&root->htab_counter, 1);
	before = pg_atomic_fetch_sub_u64(&budget->mem, cost);

	/*
	 * An underflow here would not be a cosmetic accounting error: it makes
	 * memory_available() report a full budget forever, silently stopping all
	 * tracking until the next restart.  Clamp so that a mistake in the
	 * charge/release pairing cannot turn the extension off.
	 */
	Assert(before >= cost);

	if (unlikely(before < cost))
		pg_atomic_write_u64(&budget->mem, 0);
}

/*
 * Write (UBSERT/UPDATE) an entry into the HTAB.
 *
 * Returns false if memory limit was exceeded.
 */
static bool
store_data(QueryDesc *queryDesc, PlanEstimatorContext *ctx)
{
	DSMOptimizerTrackerEntry   *entry;
	DSMOptimizerTrackerKey		key;
	bool						found;
	size_t						querylen = -2;
	dshash_table			   *htab = mystore.htab;

	Assert(queryDesc->plannedstmt->queryId != UINT64CONST(0));

	/* No database to store into: nothing to do */
	if (htab == NULL)
		return false;

	/* The backend's own store is opened once and never changes */
	Assert(mystore.state != NULL && mystore.dbOid == MyDatabaseId &&
		   mystore.state->dbOid == MyDatabaseId);

	if (!(ctx->avg_error >= log_min_error || track_mode == TRACK_MODE_FORCED))
		return false;

	memset(&key, 0, sizeof(DSMOptimizerTrackerKey));
	key.dbOid = MyDatabaseId;
	key.queryId = queryDesc->plannedstmt->queryId;

	/*
	 * Look the key up without inserting first.  The budget gates the paths
	 * that allocate a query text, and only those: an entry that is already
	 * complete costs nothing extra to update, so a spent budget must not stop
	 * the statistics of the queries the table already tracks.  Not inserting
	 * speculatively also keeps a workload of ever-new query IDs from churning
	 * entries through the DSA once the budget is gone.
	 *
	 * Both paths below charge the same way, so every entry that reaches
	 * initialization has been paid for exactly once and the code that follows
	 * needs no further budget check.  Refusals are silent: logging here would
	 * quickly overfill log files under high transaction rates (thousands per
	 * second).  Users should monitor the budget via
	 * pg_track_optimizer_status() instead.
	 */
	entry = dshash_find(htab, &key, true);
	if ((entry == NULL) || !DsaPointerIsValid(entry->query_ptr))
	{
		/* Calculate query text length and cut off if requested */
		querylen = strlen(queryDesc->sourceText);
		if (query_text_max_length >= 0)
			querylen = pg_mbcliplen(queryDesc->sourceText, (int) querylen,
									query_text_max_length);
	}

	if (entry == NULL)
	{
		if (!memory_available(entry_memory_cost(querylen)))
			return false;

		entry = dshash_find_or_insert(htab, &key, &found);

		if (!found)
			/*
			 * A freshly inserted entry holds uninitialized memory, so its
			 * query_ptr may look like anything.  Mark the entry incomplete
			 * with the very first store, before any operation that could
			 * fail.
			 */
			entry->query_ptr = InvalidDsaPointer;
	}
	else if (!DsaPointerIsValid(entry->query_ptr) &&
			 !memory_available(entry_memory_cost(querylen)))
	{
		/*
		 * An entry left incomplete by an initialization that failed earlier.
		 * Rebuilding it allocates a query text just like a fresh insert does,
		 * so it has to pass the same check.  Leave the placeholder behind for
		 * a later execution to rebuild: it was never charged, and dropping it
		 * here would only make the next execution re-insert the same key.
		 */
		dshash_release_lock(htab, entry);
		return false;
	}

	/*
	 * Store per-execution statistics (most recent execution only).
	 * These values are overwritten on each execution, showing only the latest
	 * query execution metrics.
	 */
	entry->evaluated_nodes = ctx->nnodes;
	entry->plan_nodes = ctx->counter;

	if (!DsaPointerIsValid(entry->query_ptr))
	{
		dsa_pointer	query_ptr;
		char	   *strptr;

		/*
		 * A fresh entry, or one left behind by an initialization that failed
		 * midway: build it from scratch.  Such an entry owns nothing - the
		 * query text is published in the same store that marks the entry
		 * complete - so there is nothing to release first.  Nothing has been
		 * charged for it either; the charge happens below, once the entry is
		 * complete.
		 *
		 * The budget was checked before we got here, for both ways in.
		 */
		rstats_set_empty(&entry->avg_error);
		rstats_set_empty(&entry->rms_error);
		rstats_set_empty(&entry->twa_error);
		rstats_set_empty(&entry->wca_error);
		rstats_set_empty(&entry->blks_accessed);
		rstats_set_empty(&entry->temp_blks);
		rstats_set_empty(&entry->exec_time);
		rstats_set_empty(&entry->f_join_filter);
		rstats_set_empty(&entry->f_scan_filter);
		rstats_set_empty(&entry->f_worst_splan);
		rstats_set_empty(&entry->f_reread);
		rstats_set_empty(&entry->f_rescan);
		rstats_set_empty(&entry->njoins);

		entry->nexecs = 0;

		/*
		 * Allocate the query text last, so that the only failure-prone
		 * operation of this window sits right next to the store that
		 * publishes it.  dsa_allocate0() throws on out-of-shared-memory; the
		 * abort path then releases the partition lock and leaves an entry
		 * that readers skip and the next execution of this query rebuilds.
		 */
		PGTO_INJECTION_POINT("pg_track_optimizer-query-text-alloc");

		/* querylen is unsigned: compare against the sentinel, not zero */
		Assert(querylen != (size_t) -2);
		query_ptr = dsa_allocate0(area, querylen + 1);
		Assert(DsaPointerIsValid(query_ptr));
		strptr = (char *) dsa_get_address(area, query_ptr);
		strlcpy(strptr, queryDesc->sourceText, querylen + 1);

		/* This store completes the entry - keep it last */
		PGTO_INJECTION_POINT("pg_track_optimizer-entry-publish");
		entry->query_ptr = query_ptr;

		/*
		 * Global accounting after the entry-local state is complete: an
		 * incomplete leftover was never counted, so completing it (fresh or
		 * rebuilt) counts it exactly once.  The charge is derived from the
		 * text length, the same way reset_htab() derives the release.
		 */
		entry_charge(entry_memory_cost(querylen));
	}

	/*
	 * Accumulate cumulative statistics across executions.
	 *
	 * All error metrics (avg_error, rms_error, twa_error, wca_error) are only
	 * accumulated when non-negative. Negative values can occur legitimately when
	 * calculations produce undefined results (e.g., division by zero cost in wca_error).
	 *
	 * blks_accessed & temp_blks: Always accumulated. Block access counts are
	 * always >= 0 and represent valid physical I/O measurements for every
	 * execution.
	 */
	if (ctx->avg_error >= 0.)
		rstats_add_value(&entry->avg_error, ctx->avg_error);
	if (ctx->rms_error >= 0.)
		rstats_add_value(&entry->rms_error, ctx->rms_error);
	if (ctx->twa_error >= 0.)
		rstats_add_value(&entry->twa_error, ctx->twa_error);
	if (ctx->wca_error >= 0.)
		rstats_add_value(&entry->wca_error, ctx->wca_error);
	Assert(ctx->blks_accessed >= 0);
	rstats_add_value(&entry->blks_accessed, (double) ctx->blks_accessed);
	Assert(ctx->temp_blks >= 0);
	rstats_add_value(&entry->temp_blks, (double) ctx->temp_blks);

	/*
	 * Time-weighted factors are only computed when per-node timing was
	 * collected (effort >= timing); plan_error() reports -1 otherwise and
	 * the running statistics simply accumulate fewer samples.
	 */
	if (ctx->f_join_filter >= 0.)
		rstats_add_value(&entry->f_join_filter, ctx->f_join_filter);
	if (ctx->f_scan_filter >= 0.)
		rstats_add_value(&entry->f_scan_filter, ctx->f_scan_filter);
	if (ctx->f_worst_splan >= 0.)
		rstats_add_value(&entry->f_worst_splan, ctx->f_worst_splan);

	/*
	 * -1 without per-node buffer usage (effort = full, or the query's own
	 * EXPLAIN BUFFERS) or without a parameterised scan of a table with known
	 * relpages: add no sample then, not even a zero.
	 */
	if (ctx->f_reread >= 0.)
		rstats_add_value(&entry->f_reread, ctx->f_reread);

	/*
	 * -1 without per-node buffer usage or without a non-parameterised scan
	 * executed more than once: no sample either.
	 */
	if (ctx->f_rescan >= 0.)
		rstats_add_value(&entry->f_rescan, ctx->f_rescan);
	Assert(ctx->njoins >= 0);
	rstats_add_value(&entry->njoins, (double) ctx->njoins);

	/* Accumulate execution-level totals */
	Assert(ctx->totaltime >= 0.);
	rstats_add_value(&entry->exec_time, ctx->totaltime);
	entry->nexecs++;

	/*
	 * The in-memory state now differs from what is on disk, whether the
	 * entry was just created or merely updated.  Tracked accumulations on
	 * existing entries must reach the disk on exit just like new entries.
	 */
	/*
	 * Read before writing: in the steady state the flag is already set, and
	 * an unconditional store from every tracked execution would keep the
	 * cache line bouncing between all backends of the database.
	 */
	if (pg_atomic_read_u32(&mystore.state->need_syncing) == 0)
		pg_atomic_write_u32(&mystore.state->need_syncing, 1);

	dshash_release_lock(htab, entry);

	return true;
}

static void
track_ExecutorEnd(QueryDesc *queryDesc)
{
	MemoryContext			oldcxt;
	double					normalized_error = -1.0;
	PlanEstimatorContext	ctx;

	track_attach_shmem();
#if PG_VERSION_NUM >= 190000
	if (!queryDesc->query_instr ||
		!(queryDesc->query_instr_options & INSTRUMENT_TIMER) ||
#else
	if (!queryDesc->totaltime ||
#endif
		!track_optimizer_enabled(queryDesc, queryDesc->estate->es_top_eflags) ||
		queryDesc->plannedstmt->queryId == 0)
		/*
		 * Just to remember: a stranger extension can decide somewhere in the
		 * middle to change queryId, eflags or another global variable. So,
		 * trust only local variables and check the state whenever possible.
		 */
		goto end;

	/* TODO: need shared state 'status' instead of assertions */
	Assert(queryDesc->planstate->instrument &&
		   queryDesc->instrument_options & INSTRUMENT_ROWS);

	/*
	 * Make sure we operate in the per-query context, so any cruft will be
	 * discarded later during ExecutorEnd.
	 */
	oldcxt = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);

	/*
	 * Make sure stats accumulation is done.  (Note: it's okay if several
	 * levels of hook all do this.)
	 *
	 * On PG >= 19 the query-level Instrumentation is updated directly by
	 * core's InstrStart/InstrStop pair around ExecutorRun (InstrStop folds
	 * elapsed time straight into ->total), so there is no end-loop step
	 * here.  Pre-19 totaltime was a NodeInstrumentation and did need the
	 * end-loop call.
	 */
#if PG_VERSION_NUM < 190000
	InstrEndLoop(queryDesc->totaltime);
#endif

	/*
	 * Check that the plan was actually executed (not just a cursor declared
	 * and closed without fetching).  We check the root plan node's running
	 * flag (set by InstrStopNode during ExecutorRun) or nloops (already
	 * incremented if EXPLAIN ANALYZE called InstrEndLoop before us).
	 */
	if ((queryDesc->planstate->instrument->running ||
		queryDesc->planstate->instrument->nloops > 0) &&
#if PG_VERSION_NUM >= 190000
		!INSTR_TIME_IS_ZERO(queryDesc->query_instr->total)
#else
		queryDesc->totaltime->total > 0.0
#endif
		)
	{
		normalized_error = plan_error(queryDesc, &ctx);

		/*
		 * Store data in the hash table and/or print it to the log. Decision on what
		 * to do each routine makes individually.
		 */
		store_data(queryDesc, &ctx);
		_explain_statement(queryDesc, normalized_error);
	}

	MemoryContextSwitchTo(oldcxt);

end:
	if (prev_ExecutorEnd)
		prev_ExecutorEnd(queryDesc);
	else
		standard_ExecutorEnd(queryDesc);
}

void
_PG_init(void)
{
	/*
	 * Inform the postmaster that we want to enable query_id calculation if
	 * compute_query_id is set to auto.
	 */
	EnableQueryId();

	DefineCustomEnumVariable("pg_track_optimizer.mode",
							 "Extension operation mode",
							 NULL,
							 &track_mode,
							 TRACK_MODE_DISABLED,
							 format_options,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomEnumVariable("pg_track_optimizer.effort",
							 "Instrumentation effort spent on tracked queries",
							 "rows: row counters only - cheapest, estimation-error"
							 " metrics still collected; timing: adds per-node timing"
							 " and the time-weighted metrics (default); full: adds"
							 " per-node buffer accounting to the logged EXPLAIN",
							 &track_effort,
							 TRACK_EFFORT_TIMING,
							 effort_options,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomRealVariable("pg_track_optimizer.log_min_error",
							 "Sets the minimum planning error above which plans will be logged",
							 "Zero prints all plans; -1 turns this feature off",
							 &log_min_error,
							 -1.0,
							 -1.0, INT_MAX, /* Looks like such a huge error, as INT_MAX, doesn't make sense */
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomIntVariable("pg_track_optimizer.hash_mem",
							"Maximum size of DSM memory for the hash tables",
							"Bounds the entries and the query texts of all "
							"databases together; new queries stop being "
							"tracked once it is spent",
							&hash_mem,
							4096,
							0, INT_MAX,
							PGC_SIGHUP,
							GUC_UNIT_KB,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_track_optimizer.query_text_max_length",
							"Truncates the stored query string to this many bytes, to save DSM and storage space",
							"-1 means no limit (default)",
							&query_text_max_length,
							-1,
							-1, INT_MAX,
							PGC_SUSET,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomBoolVariable("pg_track_optimizer.auto_flush",
							 "Automatically flush statistics to disk on backend shutdown",
							 NULL,
							 &auto_flush,
							 true,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	/*
	 * Defines pg_track_optimizer.queryid_mask_temp_names and installs its hook.
	 * Must precede MarkGUCPrefixReserved() below, which closes the prefix to
	 * further definitions.
	 */
	queryid_mask_init();

	MarkGUCPrefixReserved("pg_track_optimizer");

	prev_ExecutorStart = ExecutorStart_hook;
	ExecutorStart_hook = explain_ExecutorStart;
	prev_ExecutorEnd = ExecutorEnd_hook;
	ExecutorEnd_hook = track_ExecutorEnd;
	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = track_ProcessUtility;

	/*
	 * NB: the on-exit flush callback is registered per backend in
	 * track_attach_shmem(), not here - _PG_init() may be running in the
	 * postmaster, whose exit-callback list does not propagate to children.
	 */
}

/* -----------------------------------------------------------------------------
 *
 * UI routines
 *
 */

PG_FUNCTION_INFO_V1(pg_track_optimizer);
PG_FUNCTION_INFO_V1(pg_track_optimizer_status);
PG_FUNCTION_INFO_V1(to_reset);

/*
 * Return the current status of the extension.
 */
Datum
pg_track_optimizer_status(PG_FUNCTION_ARGS)
{
	TupleDesc	tupdesc;
	Datum		values[6];
	bool		nulls[6];
	HeapTuple	tuple;
	const char *mode_str;
	uint32		entries;
	uint64		mem_used;
	bool		is_synced = true;
	List	   *states;
	ListCell   *lc;

	track_attach_shmem();

	/* Get current mode as string */
	switch (track_mode)
	{
		case TRACK_MODE_NORMAL:
			mode_str = "normal";
			break;
		case TRACK_MODE_FORCED:
			mode_str = "forced";
			break;
		case TRACK_MODE_DISABLED:
			mode_str = "disabled";
			break;
		default:
			elog(ERROR, "unexpected mode value %d", track_mode);
			break;
	}

	/*
	 * Budget accounting.  The two atomics are read separately, so a
	 * concurrent insert may be reflected in one and not yet in the other;
	 * this is a status report, not a consistent snapshot.
	 *
	 * The scopes differ on purpose: mem_used is the one budget of every
	 * database and every library version (see PgtoBudget), while entries and
	 * dsa_size describe this layout version, all databases.
	 */
	entries = pg_atomic_read_u32(&root->htab_counter);
	mem_used = pg_atomic_read_u64(&budget->mem);

	/* Synced only if every database of this version is */
	states = pgto_collect_states();
	foreach(lc, states)
	{
		PgtoDbState *state = (PgtoDbState *) lfirst(lc);

		if (pg_atomic_read_u32(&state->need_syncing) != 0)
		{
			is_synced = false;
			break;
		}
	}
	list_free(states);

	/* Build tuple descriptor */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("function returning record called in context that cannot accept type record")));

	/*
	 * The library and the installed SQL definition are versioned separately,
	 * so a mismatch is a real possibility rather than an internal invariant:
	 * report it instead of describing one version's columns with the other's
	 * descriptor.
	 */
	if (tupdesc->natts != lengthof(values))
		elog(ERROR, "incorrect number of output arguments");

	memset(nulls, 0, sizeof(nulls));
	values[0] = CStringGetTextDatum(mode_str);
	values[1] = Int64GetDatum((int64) entries);
	values[2] = Int64GetDatum((int64) mem_used);

	/*
	 * The DSA total is what this layout version really occupies: the charged
	 * payload plus the allocator's own overhead, plus the directory and the
	 * per-database states.  Reported next to mem_used because hash_mem bounds
	 * the charge, not the footprint - see entry_memory_cost() - and a budget
	 * below the 1MB initial DSA segment bounds nothing at all.
	 */
	values[3] = Int64GetDatum((int64) dsa_get_total_size(area));
	values[4] = BoolGetDatum(is_synced);
	values[5] = Int32GetDatum((int32) PGTO_DATA_VERSION);

	tuple = heap_form_tuple(tupdesc, values, nulls);

	PG_RETURN_DATUM(HeapTupleGetDatum(tuple));
}

/*
 * Return all tracked query statistics of every database.
 *
 * This exposes query texts of all users and databases, so EXECUTE is revoked
 * from PUBLIC in the install script; the DBA delegates access with GRANT.
 * There are no per-row visibility checks - whoever is granted access sees
 * everything - which keeps the extension lightweight and simple.
 */
Datum
pg_track_optimizer(PG_FUNCTION_ARGS)
{
	ReturnSetInfo			   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Datum						values[DATATBL_NCOLS];
	bool						nulls[DATATBL_NCOLS];
	List					   *states;
	ListCell				   *lc;

	track_attach_shmem();

	InitMaterializedSRF(fcinfo, 0);

	/*
	 * The library and the installed SQL definition are versioned separately,
	 * and columns have been added without a version bump, so an older
	 * definition may describe fewer columns than are filled in below.  Report
	 * it before tuplestore_putvalues() reads past its descriptor.
	 */
	if (rsinfo->setDesc->natts != DATATBL_NCOLS)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("installed SQL definition of %s() returns %d columns, library expects %d",
						"pg_track_optimizer", rsinfo->setDesc->natts,
						DATATBL_NCOLS),
				 errhint("Recreate the extension with DROP EXTENSION and CREATE EXTENSION.")));

	states = pgto_collect_states();
	foreach(lc, states)
	{
		PgtoStore					store;
		dshash_seq_status			stat;
		DSMOptimizerTrackerEntry   *entry;

		pgto_store_for_state((PgtoDbState *) lfirst(lc), &store);

		dshash_seq_init(&stat, store.htab, false);
		while ((entry = dshash_seq_next(&stat)) != NULL)
		{
			int		i = 0;
			char   *str;

			CHECK_FOR_INTERRUPTS();

			/* Skip entries whose initialization did not complete */
			if (!DsaPointerIsValid(entry->query_ptr))
				continue;

			Assert(entry->key.queryId != UINT64CONST(0) &&
				   entry->key.dbOid == store.dbOid);

			memset(nulls, 0, DATATBL_NCOLS);
			values[i++] = ObjectIdGetDatum(entry->key.dbOid);
			values[i++] = Int64GetDatum(entry->key.queryId);

			/* Query string (validity established by the skip above) */
			str = (char *) dsa_get_address(area, entry->query_ptr);
			values[i++] = CStringGetTextDatum(str);

			/* Fill-in cumulative statistics fields */
			values[i++] = RStatsPGetDatum(&entry->avg_error);
			values[i++] = RStatsPGetDatum(&entry->rms_error);
			values[i++] = RStatsPGetDatum(&entry->twa_error);
			values[i++] = RStatsPGetDatum(&entry->wca_error);
			values[i++] = RStatsPGetDatum(&entry->blks_accessed);
			values[i++] = RStatsPGetDatum(&entry->temp_blks);
			values[i++] = RStatsPGetDatum(&entry->exec_time);
			values[i++] = RStatsPGetDatum(&entry->f_join_filter);
			values[i++] = RStatsPGetDatum(&entry->f_scan_filter);
			values[i++] = RStatsPGetDatum(&entry->f_worst_splan);
			values[i++] = RStatsPGetDatum(&entry->f_reread);
			values[i++] = RStatsPGetDatum(&entry->f_rescan);
			values[i++] = RStatsPGetDatum(&entry->njoins);

			values[i++] = Int32GetDatum(entry->evaluated_nodes);
			values[i++] = Int32GetDatum(entry->plan_nodes);
			values[i++] = Int64GetDatum(entry->nexecs);

			tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
			Assert(i == DATATBL_NCOLS);
		}
		dshash_seq_term(&stat);

		pgto_store_close(&store);
	}
	list_free(states);

	return (Datum) 0;
}

/*
 * Reset the state of this extension to default for the calling database:
 * remove every entry of its hash table, releasing the DSA memory charged for
 * each one's query text, and return how many were removed.
 *
 * Scoped to a single database, on purpose: everything a caller can see or
 * delegate is scoped to current_database() - the pg_track_optimizer view
 * filters on it, and the install script's GRANT model (see
 * sql/privileges.sql) assumes a role given EXECUTE on
 * pg_track_optimizer_reset() in one database cannot touch another database's
 * data. This does not apply to pg_track_optimizer_status(): its
 * entries/mem_used/dsa_size figures are deliberately cluster-wide, because
 * hash_mem is one cluster-wide memory budget shared by every database - do
 * not "fix" that to match.
 *
 * Entries are deleted one by one; the table itself is never destroyed, so no
 * other backend can be left holding a pointer to a destroyed table.
 */
static uint32
reset_htab(void)
{
	dshash_seq_status			stat;
	DSMOptimizerTrackerEntry   *entry;
	uint32						counter = 0;

	track_attach_shmem();
	if (mystore.htab == NULL)
		return 0;

	dshash_seq_init(&stat, mystore.htab, true);
	while ((entry = dshash_seq_next(&stat)) != NULL)
	{
		CHECK_FOR_INTERRUPTS();

		/*
		 * An entry whose initialization did not complete owns no query text
		 * and was never added to htab_counter: just drop it.
		 */
		if (DsaPointerIsValid(entry->query_ptr))
		{
			const char *str = dsa_get_address(area, entry->query_ptr);

			/* Release exactly what store_data() charged for this entry */
			uint64		cost = entry_memory_cost(strlen(str));

			Assert(entry->key.queryId != UINT64CONST(0));

			/* At first, free memory, allocated for the query text */
			dsa_free(area, entry->query_ptr);
			entry_release(cost);

			/*
			 * htab_counter may be changes simultaneously. So, calculate how
			 * much entries we removed using a local variable.
			 */
			counter++;
		}

		dshash_delete_current(&stat);
	}
	dshash_seq_term(&stat);

	if (counter == 0)
		return 0;

	/*
	 * Flush final state of the table to the disk. There are some records
	 * might be added simultaneously; the only flaw is that later we do an
	 * extra flush of the same table. I think it is good trade-off with code
	 * complexity.
	 */
	(void) pgto_store_flush(&mystore, false, ERROR, NULL);

	/*
	 * Let user know how much records we actually removed (hash table might be
	 * filled in parallel)
	 */
	return counter;
}

/*
 * No hardcoded superuser check here: EXECUTE is revoked from PUBLIC in the
 * install script, and the DBA may delegate the privilege with GRANT.
 */
Datum
to_reset(PG_FUNCTION_ARGS)
{
	PG_RETURN_UINT32(reset_htab());
}

/*
 * track_ProcessUtility
 *		Notice a successful DROP DATABASE and forget this extension's data
 *		for it (see pgto_store_drop()).
 *
 *		PostgreSQL's core cumulative-stats subsystem cleans up after DROP
 *		DATABASE via a hardcoded call to pgstat_drop_database() inside
 *		dropdb() itself - there is no generic extension point for it. (Unlike
 *		ordinary catalog objects, whose removal fires object_access_hook,
 *		databases do not go through that path.) ProcessUtility_hook is the
 *		standard place extensions intercept utility commands they have no
 *		other way to observe.
 *
 *		The target must be resolved to an OID *before* calling down: once
 *		dropdb() has committed, the pg_database row - and any syscache
 *		lookup for it - is gone. There is a narrow race between this lookup
 *		and dropdb()'s own internal one (e.g. a concurrent rename of the
 *		same OID to a different name), but the consequence of losing it is
 *		only a missed or misdirected best-effort cleanup, never a correctness
 *		or safety issue - the same stale-entry exposure this hook exists to
 *		shrink, not a new one.
 */
static void
track_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
					  bool readOnlyTree,
					  ProcessUtilityContext context, ParamListInfo params,
					  QueryEnvironment *queryEnv, DestReceiver *dest,
					  QueryCompletion *qc)
{
	Node   *parsetree = pstmt->utilityStmt;
	Oid		dropped_dboid = InvalidOid;

	if (IsA(parsetree, DropdbStmt))
	{
		DropdbStmt *stmt = (DropdbStmt *) parsetree;

		/*
		 * missing_ok: if the name doesn't resolve, the call below either
		 * raises an error (missing_ok = false, so we never reach the cleanup)
		 * or silently no-ops (missing_ok = true, in which case InvalidOid
		 * correctly means "nothing to forget").
		 */
		dropped_dboid = get_database_oid(stmt->dbname, true);
	}

	if (prev_ProcessUtility)
		prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
							 params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);

	/*
	 * Reaching this point means the call above returned instead of throwing,
	 * i.e. the drop actually succeeded - ereport(ERROR) inside it would have
	 * unwound past this function entirely, so pgto_store_drop() below never
	 * runs for a failed or rolled-back drop.
	 */
	if (OidIsValid(dropped_dboid))
		pgto_store_drop(dropped_dboid);
}

/* -----------------------------------------------------------------------------
 *
 * Disk operations
 *
 * -------------------------------------------------------------------------- */

PG_FUNCTION_INFO_V1(to_flush);

static const uint32 DATA_FILE_HEADER	= 12354678;
static const uint32 DATA_FORMAT_VERSION = PGTO_DATA_VERSION;
static const char *DATA_PG_VERSION_STR = PG_VERSION_STR;

/*
 * IMPLEMENTATION NOTES:
 * dump/restore statistics is an optional procedure that is executed in
 * an infrequent and non-concurrent mode. Also, it is not any critical for
 * production - it should be executed in testing environment, on replica or
 * in a maintenance window. So, for the sake of laconic and clear code, use
 * simplistic coding approach with a single fsync if the flush operation has
 * been done successfully.
 *
 * NOTE: query execution statistics inherently platform-dependent. So, skip
 * reading the data file if PG_VERSION_STR has been changed.
 *
 * Every database has its own file, named by pgto_file_path() after the
 * database OID and PGTO_DATA_VERSION.  The version is still written inside
 * the file and checked on load, as a cheap second line of defence.
 */

/*
 * Specifics of storing the dshash table:
 * We don't block the table entirely, so we don't know how many records
 * will be eventually stored. We write an EOF marker entry (with queryId=0
 * and dbOid=InvalidOid) after all records, followed by the actual count.
 * Returns the number of records written.
 *
 * Failures are reported at 'elevel'.  Below ERROR - the on-exit flush, where
 * an ERROR would be promoted to FATAL - the function cleans up and returns
 * PGTO_FLUSH_FAILED instead, so that the caller can keep the database dirty.
 *
 * The caller holds the store's flush lock.
 */
static uint32
_flush_hash_table(PgtoStore *store, int elevel)
{
	dshash_seq_status			stat;
	DSMOptimizerTrackerEntry   *entry;
	DSMOptimizerTrackerEntry	eof_entry;
	char						tmpfile[MAXPGPATH];
	char						filename[MAXPGPATH];
	File						file = -1;
	ssize_t						written;
	uint32						counter = 0;
	const uint32				verstr_len = strlen(DATA_PG_VERSION_STR);
	off_t						filepos = 0;
	pg_crc32c					crc;
	int							save_errno;
	bool						scanning = false;

	Assert(LWLockHeldByMeInMode(&store->state->lock, LW_EXCLUSIVE));

	pgto_file_path(store->dbOid, true, tmpfile);
	pgto_file_path(store->dbOid, false, filename);

	file = PathNameOpenFile(tmpfile, O_CREAT | O_WRONLY | O_TRUNC | PG_BINARY);
	if (file < 0)
	{
		ereport(elevel,
			(errcode_for_file_access(),
			 errmsg("[%s] could not open file \"%s\" for writing: %m",
			 EXTENSION_NAME, tmpfile)));
		return PGTO_FLUSH_FAILED;
	}

	/* Initialize CRC32C checksum computation */
	INIT_CRC32C(crc);

	/* Add a header to the file for more reliable identification of the data */
	written = FileWrite(file, &DATA_FILE_HEADER, sizeof(uint32), filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(uint32))
		goto error;
	COMP_CRC32C(crc, &DATA_FILE_HEADER, sizeof(uint32));
	filepos += written;

	written = FileWrite(file, &DATA_FORMAT_VERSION, sizeof(uint32), filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(uint32))
		goto error;
	COMP_CRC32C(crc, &DATA_FORMAT_VERSION, sizeof(uint32));
	filepos += written;

	written = FileWrite(file, &verstr_len, sizeof(uint32), filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(uint32))
		goto error;
	COMP_CRC32C(crc, &verstr_len, sizeof(uint32));
	filepos += written;

	written = FileWrite(file, DATA_PG_VERSION_STR, verstr_len, filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != verstr_len)
		goto error;
	COMP_CRC32C(crc, DATA_PG_VERSION_STR, verstr_len);
	filepos += written;

	dshash_seq_init(&stat, store->htab, false);
	scanning = true;
	while ((entry = dshash_seq_next(&stat)) != NULL)
	{
		char   *str;
		uint32	len;

		CHECK_FOR_INTERRUPTS();

		/* Never persist entries whose initialization did not complete */
		if (!DsaPointerIsValid(entry->query_ptr))
			continue;

		Assert(entry->key.queryId != UINT64CONST(0) &&
			   entry->key.dbOid == store->dbOid);

		str = (char *) dsa_get_address(area, entry->query_ptr);
		len = strlen(str);

		/*
		 * Write data into the file. It is more or less stable procedure:
		 * We declare this extension has no support of dump/restore on different
		 * hardware/OS platforms. So, it is safe.
		 */
		written = FileWrite(file, entry, sizeof(DSMOptimizerTrackerEntry),
							filepos, WAIT_EVENT_DATA_FILE_WRITE);
		if (written != sizeof(DSMOptimizerTrackerEntry))
			goto error;
		COMP_CRC32C(crc, entry, sizeof(DSMOptimizerTrackerEntry));
		filepos += written;

		written = FileWrite(file, &len, sizeof(uint32), filepos,
							WAIT_EVENT_DATA_FILE_WRITE);
		if (written != sizeof(uint32))
			goto error;
		COMP_CRC32C(crc, &len, sizeof(uint32));
		filepos += written;

		written = FileWrite(file, str, len, filepos,
							WAIT_EVENT_DATA_FILE_WRITE);
		if (written != len)
			goto error;
		COMP_CRC32C(crc, str, len);
		filepos += written;

		counter++;
	}
	dshash_seq_term(&stat);
	scanning = false;

	/*
	 * Write EOF marker entry: an entry with queryId=0 and dbOid=InvalidOid
	 * signals end of records. This allows the reader to detect end of data
	 * without knowing the record count upfront.
	 */
	memset(&eof_entry, 0, sizeof(DSMOptimizerTrackerEntry));

	written = FileWrite(file, &eof_entry, sizeof(DSMOptimizerTrackerEntry),
						filepos, WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(DSMOptimizerTrackerEntry))
		goto error;
	COMP_CRC32C(crc, &eof_entry, sizeof(DSMOptimizerTrackerEntry));
	filepos += written;

	/* Write the actual record count after EOF marker for verification */
	written = FileWrite(file, &counter, sizeof(uint32), filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(uint32))
		goto error;
	COMP_CRC32C(crc, &counter, sizeof(uint32));
	filepos += written;

	/* Finalize CRC32C computation and write it to the file */
	FIN_CRC32C(crc);
	written = FileWrite(file, &crc, sizeof(pg_crc32c), filepos,
						WAIT_EVENT_DATA_FILE_WRITE);
	if (written != sizeof(pg_crc32c))
		goto error;
	filepos += written;

	/*
	 * Sync the file to disk before making it visible via rename.
	 * This ensures crash safety - data must be durable before directory update.
	 */
	if (FileSync(file, WAIT_EVENT_DATA_FILE_SYNC) != 0)
		goto error;
	FileClose(file);

	/*
	 * A failed rename means nothing reached the file: report it as a failed
	 * flush, so that the caller keeps need_syncing set instead of reporting
	 * success.  The leftover temporary file is truncated by the next flush.
	 */
	if (durable_rename(tmpfile, filename, elevel) != 0)
		return PGTO_FLUSH_FAILED;
	elog(LOG, "[%s] %u records stored in file \"%s\"",
		 EXTENSION_NAME, counter, filename);
	return counter;

	/*
	 * Before throwing an error we should remove (potentially) inconsistent
	 * temporary file.  Save errno first: FileClose()/unlink() may clobber it
	 * and %m below must report the original write failure.
	 */
error:
	save_errno = errno;

	/* Below ERROR nobody else would release the partition lock */
	if (scanning)
		dshash_seq_term(&stat);
	FileClose(file);
	unlink(tmpfile);

	errno = save_errno;
	ereport(elevel,
			(errcode_for_file_access(),
			 errmsg("[%s] could not write file \"%s\": %m",
			 EXTENSION_NAME, tmpfile)));

	return PGTO_FLUSH_FAILED;
}

/*
 * Read a database's data file record by record and add each record into the
 * database's new hash table.
 * NOTE: Must be executed in a safe state where no concurrency is present:
 * pgto_store_open() calls it before the table is published, holding the
 * directory partition lock of the database.
 * TODO: we may add 'reload' option if user wants to fix a problem.
 *
 * Records are read until an EOF marker entry is encountered (queryId=0 and
 * dbOid=InvalidOid). After the EOF marker, a stored record count is read
 * for verification.
 *
 * Every record is charged against the shared budget as it is read, and the
 * whole file is refused if it does not fit into what is left of the budget.
 *
 * IMPORTANT: this runs during the ExecutorStart hook (or a function call) of
 * whatever user query happens to touch the database first after a restart.
 * The statistics file is an optional cache: no defect in it - corruption,
 * truncation, version mismatch - may ever abort that innocent query.  Every
 * failure path below reports the reason at WARNING, throws away whatever
 * fraction was loaded and continues with an empty hash table.
 */
static uint32
_load_hash_table(PgtoStore *store)
{
	File						file;
	ssize_t						nbytes;
	uint32						header;
	int32						fmtver;
	char					   *ver_str;
	uint32						verstr_len;
	DSMOptimizerTrackerEntry	disk_entry;
	DSMOptimizerTrackerEntry   *entry;
	uint32						stored_nrecs;
	uint32						counter = 0;
	uint64						mem = 0;
	off_t						filepos = 0;
	pg_crc32c					crc;
	pg_crc32c					stored_crc;
	char						filename[MAXPGPATH];
	dshash_table			   *htab = store->htab;
	uint64						charged;

	pgto_file_path(store->dbOid, false, filename);

	file = PathNameOpenFile(filename, O_RDONLY | PG_BINARY);
	if (file < 0)
	{
		if (errno != ENOENT)
			ereport(WARNING,
					(errcode_for_file_access(),
					 errmsg("[%s] could not open file \"%s\": %m",
							EXTENSION_NAME, filename)));
		/* Nothing to load */
		return -1;
	}

	/* Initialize CRC32C checksum computation */
	INIT_CRC32C(crc);

	nbytes = FileRead(file, &header, sizeof(uint32), filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != sizeof(uint32))
		goto read_error;
	if (header != DATA_FILE_HEADER)
		goto data_header_error;
	COMP_CRC32C(crc, &header, sizeof(uint32));
	filepos += sizeof(uint32);

	nbytes = FileRead(file, &fmtver, sizeof(uint32), filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != sizeof(uint32))
		goto read_error;
	if (fmtver != DATA_FORMAT_VERSION)
		goto data_version_error;
	COMP_CRC32C(crc, &fmtver, sizeof(uint32));
	filepos += nbytes;

	nbytes = FileRead(file, &verstr_len, sizeof(uint32), filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != sizeof(uint32))
		goto read_error;

	/*
	 * Length fields come from an unverified file (the CRC is only checked at
	 * the very end), so bound them before using them for allocations: a
	 * corrupted length must not drive a multi-gigabyte palloc.
	 */
	if (verstr_len == 0 || verstr_len > 1024)
		goto length_error;
	COMP_CRC32C(crc, &verstr_len, sizeof(uint32));
	filepos += nbytes;

	ver_str = palloc0(verstr_len + 1);

	nbytes = FileRead(file, ver_str, verstr_len, filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != verstr_len)
		goto read_error;
	if (strcmp(ver_str, DATA_PG_VERSION_STR) != 0)
	{
		ereport(WARNING,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("[%s] file \"%s\" has been written on different platform",
			 EXTENSION_NAME, filename),
			 errdetail("skip data file load for safety"),
			 errhint("remove the file manually or reset statistics in advance")));

		/* No entries yet added to HTAB. simple exit path */
		pfree(ver_str);
		goto end;
	}
	COMP_CRC32C(crc, ver_str, verstr_len);
	pfree(ver_str);
	filepos += nbytes;

	/*
	 * Read records until we encounter the EOF marker entry (queryId=0 and
	 * dbOid=InvalidOid).
	 */
	for (;;)
	{
		char   *str;
		uint32	len;
		uint64	cost;
		bool	found;

		/* Read the entry header */
		nbytes = FileRead(file, &disk_entry, sizeof(DSMOptimizerTrackerEntry),
						  filepos, WAIT_EVENT_DATA_FILE_READ);
		if (nbytes != sizeof(DSMOptimizerTrackerEntry))
			goto read_error;
		COMP_CRC32C(crc, &disk_entry, sizeof(DSMOptimizerTrackerEntry));
		filepos += nbytes;

		/* Check for EOF marker: queryId=0 and dbOid=InvalidOid */
		if (disk_entry.key.queryId == UINT64CONST(0) &&
			!OidIsValid(disk_entry.key.dbOid))
			break;

		/* Validate entry has valid key, belonging to this database */
		if (disk_entry.key.queryId == UINT64CONST(0) ||
			disk_entry.key.dbOid != store->dbOid)
			goto data_corrupted_error;

		/* Load query string */
		nbytes = FileRead(file, &len, sizeof(uint32), filepos,
						  WAIT_EVENT_DATA_FILE_READ);
		if (nbytes != sizeof(uint32))
			goto read_error;
		/* Bound the length before allocating: see verstr_len above */
		if (len >= MaxAllocSize)
			goto length_error;
		COMP_CRC32C(crc, &len, sizeof(uint32));
		filepos += nbytes;

		/*
		 * Reserve the record's charge before making room for it.  The budget
		 * is shared, and other databases may be loading or inserting at the
		 * same time: reserving atomically, record by record, keeps
		 * concurrent loads from all passing the check and overshooting it by
		 * whole files.  Every reservation made here is summed up in 'mem' and
		 * given back in one step if the load fails.
		 */
		cost = entry_memory_cost(len);
		charged = pg_atomic_fetch_add_u64(&budget->mem, cost);
		if (charged + cost > memory_limit())
		{
			pg_atomic_fetch_sub_u64(&budget->mem, cost);
			ereport(WARNING,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("[%s] file \"%s\" holds more data than \"%s\" allows ("UINT64_FORMAT" bytes)",
				 EXTENSION_NAME, filename, "pg_track_optimizer.hash_mem",
				 memory_limit()),
				 errdetail("Loading stopped at record %u, which needs "UINT64_FORMAT" bytes on top of the "UINT64_FORMAT" already charged; skip data file load for safety.",
				 counter, cost, charged),
				 errhint("raise the limit, remove the file manually or reset statistics in advance")));
			goto soft_failed_end;
		}

		/*
		 * No-OOM allocation: an out-of-memory condition while loading an
		 * optional cache should degrade to an empty table, not abort the
		 * user query we are riding on.
		 */
		mem += cost;
		disk_entry.query_ptr = dsa_allocate_extended(area, len + 1,
													 DSA_ALLOC_NO_OOM | DSA_ALLOC_ZERO);
		if (!DsaPointerIsValid(disk_entry.query_ptr))
		{
			ereport(WARNING,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("[%s] out of shared memory while loading file \"%s\"",
				 EXTENSION_NAME, filename),
				 errdetail("skip data file load for safety")));
			goto soft_failed_end;
		}
		str = (char *) dsa_get_address(area, disk_entry.query_ptr);
		nbytes = FileRead(file, str, len, filepos, WAIT_EVENT_DATA_FILE_READ);
		if (nbytes != len)
		{
			/* Not in the table yet, so clearing the table would not free it */
			dsa_free(area, disk_entry.query_ptr);
			goto read_error;
		}
		COMP_CRC32C(crc, str, len);
		filepos += nbytes;

		entry = dshash_find_or_insert(htab, &disk_entry.key, &found);
		if (found)
		{
			/* Release the lock before the table is cleared */
			dshash_release_lock(htab, entry);
			dsa_free(area, disk_entry.query_ptr);
			ereport(WARNING,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("[%s] file \"%s\" has duplicate record with dbOid %u and queryId "UINT64_FORMAT,
				 EXTENSION_NAME, filename, disk_entry.key.dbOid, disk_entry.key.queryId)));
			goto soft_failed_end;
		}

		/*
		 * TODO: copy all data in one operation. At least we will not do
		 * annoying copy DSM pointer.
		 */
		entry->evaluated_nodes = disk_entry.evaluated_nodes;
		entry->plan_nodes = disk_entry.plan_nodes;
		memcpy(&entry->avg_error, &disk_entry.avg_error, sizeof(RStats));
		memcpy(&entry->rms_error, &disk_entry.rms_error, sizeof(RStats));
		memcpy(&entry->twa_error, &disk_entry.twa_error, sizeof(RStats));
		memcpy(&entry->wca_error, &disk_entry.wca_error, sizeof(RStats));
		memcpy(&entry->blks_accessed, &disk_entry.blks_accessed, sizeof(RStats));
		memcpy(&entry->temp_blks, &disk_entry.temp_blks, sizeof(RStats));
		memcpy(&entry->exec_time, &disk_entry.exec_time, sizeof(RStats));
		memcpy(&entry->f_join_filter, &disk_entry.f_join_filter, sizeof(RStats));
		memcpy(&entry->f_scan_filter, &disk_entry.f_scan_filter, sizeof(RStats));
		memcpy(&entry->f_worst_splan, &disk_entry.f_worst_splan, sizeof(RStats));
		memcpy(&entry->f_reread, &disk_entry.f_reread, sizeof(RStats));
		memcpy(&entry->f_rescan, &disk_entry.f_rescan, sizeof(RStats));
		memcpy(&entry->njoins, &disk_entry.njoins, sizeof(RStats));

		entry->nexecs = disk_entry.nexecs;

		/* Publishes the entry, exactly as in store_data(): keep it last */
		entry->query_ptr = disk_entry.query_ptr;

		dshash_release_lock(htab, entry);
		counter++;
	}

	/* Read stored record count for verification */
	nbytes = FileRead(file, &stored_nrecs, sizeof(uint32), filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != sizeof(uint32))
		goto read_error;
	COMP_CRC32C(crc, &stored_nrecs, sizeof(uint32));
	filepos += nbytes;

	/* Verify record count matches */
	if (counter != stored_nrecs)
	{
		ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" record count mismatch",
			 EXTENSION_NAME, filename),
			 errdetail("Read %u records, but file claims %u", counter, stored_nrecs),
			 errhint("File may be corrupted")));
		goto soft_failed_end;
	}

	/*
	 * Finalize CRC computation and verify against stored checksum.
	 * This detects any corruption from disk errors, partial writes, or bit flips.
	 */
	FIN_CRC32C(crc);

	nbytes = FileRead(file, &stored_crc, sizeof(pg_crc32c), filepos,
					  WAIT_EVENT_DATA_FILE_READ);
	if (nbytes != sizeof(pg_crc32c))
		goto crc_read_error;
	filepos += nbytes;

	if (!EQ_CRC32C(crc, stored_crc))
	{
		ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" has incorrect CRC32C checksum",
			 EXTENSION_NAME, filename),
			 errdetail("Expected %08X, found %08X", stored_crc, crc),
			 errhint("File is corrupted - skipping load for safety")));
		goto soft_failed_end;
	}

	/* Verify we're at EOF - no extra data after the checksum. */
	nbytes = FileRead(file, &disk_entry, 1, filepos, WAIT_EVENT_DATA_FILE_READ);
	if (nbytes == 1)
	{
		ereport(WARNING,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("[%s] file \"%s\" contains more data than expected",
				 EXTENSION_NAME, filename)));
		goto soft_failed_end;
	}

	FileClose(file);

	/*
	 * The memory has been charged record by record; count the entries now.
	 * See entry_charge() for the pairing.
	 */
	pg_atomic_fetch_add_u32(&root->htab_counter, counter);
	elog(LOG, "[%s] %u records loaded from file \"%s\"",
		 EXTENSION_NAME, counter, filename);
	return counter;

/*
 * Failure exits.  Everything lands at WARNING: an unusable statistics file
 * must degrade to an empty hash table, never abort the user query whose
 * ExecutorStart we are running in.  Paths that may have inserted entries
 * already go through soft_failed_end to empty the table again.
 */
read_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] could not read file \"%s\": it is possibly truncated",
			 EXTENSION_NAME, filename),
			 errdetail("skip data file load for safety"),
			 errhint("remove the file manually or reset statistics in advance")));
	goto soft_failed_end;
data_header_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" has incompatible header version %d instead of %d",
			 EXTENSION_NAME, filename, header, DATA_FILE_HEADER),
			 errdetail("skip data file load for safety"),
			 errhint("remove the file manually or reset statistics in advance")));
	goto soft_failed_end;
data_version_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" has incompatible data format version %d instead of %d",
			 EXTENSION_NAME, filename, fmtver, DATA_FORMAT_VERSION),
			 errdetail("skip data file load for safety"),
			 errhint("remove the file manually or reset statistics in advance")));
	goto soft_failed_end;
data_corrupted_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" contains invalid entry with queryId "UINT64_FORMAT" and dbOid %u",
			 EXTENSION_NAME, filename, disk_entry.key.queryId, disk_entry.key.dbOid),
			 errhint("File may be corrupted")));
	goto soft_failed_end;
length_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" contains an implausible string length",
			 EXTENSION_NAME, filename),
			 errdetail("skip data file load for safety"),
			 errhint("remove the file manually or reset statistics in advance")));
	goto soft_failed_end;
crc_read_error:
	ereport(WARNING,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("[%s] file \"%s\" is missing CRC32C checksum",
			 EXTENSION_NAME, filename),
			 errdetail("File may be truncated or corrupted"),
			 errhint("Remove the file manually or reset statistics in advance")));
	/* FALLTHROUGH */
soft_failed_end:
	pgto_table_clear_unpublished(htab);
	/* Give back everything reserved for the records we have just dropped */
	if (mem > 0)
		pg_atomic_fetch_sub_u64(&budget->mem, mem);
end:
	if (file >= 0)
		FileClose(file);

	return -1;
}

/*
 * Flush one database's table to its file under the database's flush lock.
 *
 * With 'conditional', give up instead of waiting if the lock is busy, and
 * report that through 'skipped'.  A database dropped meanwhile is never
 * written: see pgto_store_drop().
 *
 * Failures are reported at 'elevel'; see _flush_hash_table().  Either way a
 * failed write leaves the database marked as not synced.
 *
 * Returns the number of records written.
 */
static uint32
pgto_store_flush(PgtoStore *store, bool conditional, int elevel,
				 bool *skipped)
{
	uint32		counter = 0;

	Assert(store->htab != NULL && store->state != NULL &&
		   store->state->dbOid == store->dbOid);

	if (skipped)
		*skipped = false;

	if (conditional)
	{
		if (!LWLockConditionalAcquire(&store->state->lock, LW_EXCLUSIVE))
		{
			if (skipped)
				*skipped = true;
			return 0;
		}
	}
	else
		LWLockAcquire(&store->state->lock, LW_EXCLUSIVE);

	if (!store->state->dropped)
	{
		/*
		 * Clear the flag before the write: an update racing with the scan
		 * sets it again and is picked up by a later flush.
		 */
		pg_atomic_write_u32(&store->state->need_syncing, 0);
		PG_TRY();
		{
			counter = _flush_hash_table(store, elevel);
		}
		PG_CATCH();
		{
			/*
			 * Nothing reached the disk: re-arm the flag, so that the status
			 * does not claim the database is synced and the next exiting
			 * backend tries again.
			 *
			 * Do not release the lock here: ereport(ERROR) has reset the
			 * interrupt holdoff count, and LWLockRelease() of a lock taken
			 * before the error would trip its assertion.  The error cleanup
			 * releases it with LWLockReleaseAll(), which handles that.
			 */
			pg_atomic_write_u32(&store->state->need_syncing, 1);
			PG_RE_THROW();
		}
		PG_END_TRY();

		/* A failure reported below ERROR: nothing reached the disk either */
		if (counter == PGTO_FLUSH_FAILED)
		{
			pg_atomic_write_u32(&store->state->need_syncing, 1);
			counter = 0;
		}
	}

	LWLockRelease(&store->state->lock);

	return counter;
}

/*
 * Write the statistics of every database of this layout version to disk.
 *
 * No hardcoded superuser check here: EXECUTE is revoked from PUBLIC in the
 * install script, and the DBA may delegate the privilege with GRANT.
 */
Datum
to_flush(PG_FUNCTION_ARGS)
{
	uint32		counter = 0;
	List	   *states;
	ListCell   *lc;

	track_attach_shmem();

	states = pgto_collect_states();
	foreach(lc, states)
	{
		PgtoStore	store;

		pgto_store_for_state((PgtoDbState *) lfirst(lc), &store);
		counter += pgto_store_flush(&store, false, ERROR, NULL);
		pgto_store_close(&store);
	}
	list_free(states);

	PG_RETURN_UINT32(counter);
}

static void
pto_before_shmem_exit(int code, Datum arg)
{
	bool			skipped = false;

	/*
	 * Flush only on the clean exit of a regular backend.  Parallel workers
	 * attach to the hash table too, but flushing the whole file on every
	 * worker exit would be pure overhead - their leader's exit covers it.
	 */
	if (!IsUnderPostmaster || IsParallelWorker() || code != 0 ||
		mystore.htab == NULL || !auto_flush)
		return;

	/*
	 * On the backend shutdown flush only the backend's own database, and only
	 * if something new arrived.
	 */
	if (pg_atomic_read_u32(&mystore.state->need_syncing) == 0)
		return;

	elog(DEBUG1, "[%s] saving hash table to the disk", EXTENSION_NAME);

	/*
	 * If another backend is flushing this database right now, skip our flush
	 * instead of queueing for the lock.  Under connection churn, exiting
	 * backends otherwise convoy behind this exclusive lock while each rewrites
	 * the whole file with an fsync; the half-exited backends keep their PGPROC
	 * slots, pile up, and new connections start failing with "sorry, too
	 * many clients already".  Leaving need_syncing set delegates the write
	 * to the next exiting backend (or an explicit flush): whatever the
	 * current lock holder's table scan has already passed will be picked up
	 * by that later flush.  The lock is per database, so flushes of other
	 * databases never make us skip.
	 *
	 * We run inside proc_exit(), where ereport() promotes an ERROR to FATAL,
	 * so failures are reported at LOG: a failed write then leaves the
	 * database dirty for the next exiting backend or an explicit flush.
	 */
	(void) pgto_store_flush(&mystore, true, LOG, &skipped);

	if (skipped)
		elog(DEBUG1, "[%s] skipping on-exit flush: another flush is in progress",
			 EXTENSION_NAME);
}
