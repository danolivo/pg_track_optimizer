/*-------------------------------------------------------------------------
 *
 * pgto_compat.h
 *		Differences between the supported PostgreSQL versions (17 and up).
 *
 * The rest of the code uses the wrappers below and keeps a version check
 * only where its behaviour differs, not just the spelling of an API.
 *
 * Copyright (c) 2024-2026, Andrei Lepikhov
 *
 * IDENTIFICATION
 *	  pg_track_optimizer/pgto_compat.h
 *
 * This software may be modified and distributed under the terms
 * of the MIT licence. See the LICENSE file for details.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGTO_COMPAT_H
#define PGTO_COMPAT_H

#include "executor/execdesc.h"
#include "executor/instrument.h"
#include "nodes/queryjumble.h"
#include "storage/dsm_registry.h"
#include "storage/lwlock.h"
#include "utils/injection_point.h"

/* -----------------------------------------------------------------------------
 * Per-node instrumentation
 *
 * PostgreSQL 19 split the per-node counters (NodeInstrumentation) from the
 * timer and buffer usage they embed (Instrumentation, as 'instr').
 */
#if PG_VERSION_NUM >= 190000
typedef NodeInstrumentation PgtoNodeInstr;
#else
typedef Instrumentation PgtoNodeInstr;
#endif

/* Inclusive time of a finished node over all its loops, msecs */
static inline double
pgto_instr_total_ms(PgtoNodeInstr *instr)
{
#if PG_VERSION_NUM >= 190000
	return INSTR_TIME_IS_ZERO(instr->instr.total) ? 0. :
		INSTR_TIME_GET_MILLISEC(instr->instr.total);
#else
	return instr->total * 1000.;
#endif
}

static inline BufferUsage *
pgto_instr_bufusage(PgtoNodeInstr *instr)
{
#if PG_VERSION_NUM >= 190000
	return &instr->instr.bufusage;
#else
	return &instr->bufusage;
#endif
}

/* -----------------------------------------------------------------------------
 * Query-level instrumentation
 *
 * PostgreSQL 19 has query_instr, which core allocates when asked through
 * query_instr_options; before it the extension allocates totaltime itself.
 */

/* Is the query-level timer and buffer usage there? */
static inline bool
pgto_query_instr_present(QueryDesc *queryDesc)
{
#if PG_VERSION_NUM >= 190000
	return queryDesc->query_instr != NULL &&
		(queryDesc->query_instr_options & INSTRUMENT_TIMER) != 0;
#else
	return queryDesc->totaltime != NULL;
#endif
}

/* Execution time of the query, msecs */
static inline double
pgto_query_total_ms(QueryDesc *queryDesc)
{
#if PG_VERSION_NUM >= 190000
	return INSTR_TIME_IS_ZERO(queryDesc->query_instr->total) ? 0. :
		INSTR_TIME_GET_MILLISEC(queryDesc->query_instr->total);
#else
	return queryDesc->totaltime->total * 1000.;
#endif
}

static inline BufferUsage *
pgto_query_bufusage(QueryDesc *queryDesc)
{
#if PG_VERSION_NUM >= 190000
	return &queryDesc->query_instr->bufusage;
#else
	return &queryDesc->totaltime->bufusage;
#endif
}

/* -----------------------------------------------------------------------------
 * DSM registry and LWLock tranches
 *
 * PostgreSQL 19 passes an argument to the init callback of a named DSM
 * segment and keeps tranche names in shared memory: a tranche is named once,
 * when it is created, instead of in every backend.
 */
#if PG_VERSION_NUM >= 190000
#define PGTO_DSM_INIT_ARGS	void *ptr, void *arg
#define pgto_get_named_segment(name, size, init, found) \
	GetNamedDSMSegment((name), (size), (init), (found), NULL)
#define pgto_new_tranche(name)	LWLockNewTrancheId(name)
#define pgto_register_tranche(id, name)	((void) 0)
#else
#define PGTO_DSM_INIT_ARGS	void *ptr
#define pgto_get_named_segment(name, size, init, found) \
	GetNamedDSMSegment((name), (size), (init), (found))
#define pgto_new_tranche(name)	LWLockNewTrancheId()
#define pgto_register_tranche(id, name)	LWLockRegisterTranche((id), (name))
#endif

/* -----------------------------------------------------------------------------
 * Miscellaneous
 */

/* INJECTION_POINT() grew a second argument in PostgreSQL 18 */
#if PG_VERSION_NUM >= 180000
#define PGTO_INJECTION_POINT(name) INJECTION_POINT(name, NULL)
#else
#define PGTO_INJECTION_POINT(name) INJECTION_POINT(name)
#endif

/*
 * post_parse_analyze_hook receives the JumbleState by const pointer from
 * PostgreSQL 19 on.  The extension only passes it along.
 */
#if PG_VERSION_NUM >= 190000
typedef const JumbleState *pgto_jumble_state;
#else
typedef JumbleState *pgto_jumble_state;
#endif

#endif							/* PGTO_COMPAT_H */
