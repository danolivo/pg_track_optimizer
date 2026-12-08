/*-------------------------------------------------------------------------
 *
 * plan_error.h
 *		Pass through a query plan and calculate estimation error.
 *
 * Copyright (c) 2024-2025 Andrei Lepikhov
 *
 * This software may be modified and distributed under the terms
 * of the MIT licence. See the LICENSE file for details.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PLAN_ERROR_H
#define PLAN_ERROR_H

#include "executor/executor.h"
#include "nodes/nodeFuncs.h"

/*
 * Data structure used for error estimation as well as for statistics gathering.
 *
 * NOTES:
 * 1. Need to consider that cost may be potentially zero. What about totaltime?
 * 2. The wca_error behaves a little differently: normally, it should have a
 * positive value, or -1 if no nodes to be taken into account. Also, it may be
 * in [-1;0) range if total cost is zero.
 */
typedef struct PlanEstimatorContext
{
	/*
	 * Whether per-node timing (INSTRUMENT_TIMER) was collected for this
	 * execution.  Without it, the time-weighted metrics (twa_error and the
	 * f_* factors) are reported as -1 and skipped by the accumulator.
	 * Query-level totaltime is always available regardless.
	 */
	bool	has_timing;

	/*
	 * Whether per-node buffer usage (INSTRUMENT_BUFFERS) was collected for
	 * this execution.  Only effort = full (or EXPLAIN (ANALYZE, BUFFERS))
	 * provides it; without it f_reread is reported as -1.
	 */
	bool	has_buffers;

	double	totaltime; /* In msecs */
	double	totalcost;

	/* Number of nodes assessed */
	int		nnodes;

	/*
	 * Total number of nodes in the plan. Originally used to detect leaf nodes.
	 * Now, it is a part of statistics.
	 */
	int 	counter;

	/* Number of JOIN nodes (NestLoop, HashJoin, MergeJoin) in the plan */
	int		njoins;

	/* Different types of planning error may be placed here */
	double	avg_error;
	double	rms_error;
	double	twa_error;
	double	wca_error;

	/* Buffer usage statistics for this query execution */
	int64	blks_accessed;	/* Sum of all block hits, reads, and writes */
	int64	temp_blks;		/* Temp blocks (read + written) - indicates work_mem issues */

	/*
	 * Relation page accesses of the whole query: shared and local, hits and
	 * reads.  Unlike blks_accessed it excludes temp blocks, which are not
	 * pages of any relation.  Denominator of f_reread.
	 */
	int64	page_accesses;

	/* JOIN filtering statistics */
	double	f_join_filter;

	/* Scan node filtering statistics */
	double	f_scan_filter;

	/*
	 * Identify and track SubPlans.
	 *
	 * SubPlans are correlated subqueries that execute within plan nodes.
	 * They're not regular child nodes in the plan tree - instead they're
	 * referenced from expression nodes (quals, targetlists, etc).
	 *
	 * Each SubPlan executes multiple times (once per outer row). We track
	 * a dimensionless factor that indicates optimization potential:
	 *   sp_factor = (nloops / log(nloops + 1)) * (subplan_time / query_time)
	 *
	 * This factor can be compared across different queries to identify the
	 * most promising optimization candidates (highest values = best targets
	 * for JOIN conversion).
	 */
	double	f_worst_splan;

	/*
	 * Page re-reading factor.
	 *
	 * For every executed scan node, A is its page accesses (shared + local,
	 * hits + reads, taken from the node instrumentation as is, so it includes
	 * child bitmap index scans and the node's SubPlans/InitPlans) and P is the
	 * relpages sum of the relations it can read (heap and/or index, no TOAST).
	 * A node cannot touch more than P distinct pages of its own relations, so
	 * anything above P is a repeated access or the work of its subplans:
	 *   f_reread = max over scan nodes of max(0, A - P) / page_accesses
	 *
	 * Nodes whose relpages are unknown (<= 0) are skipped.  The factor stays
	 * -1 (not collected) when no scan node qualifies or per-node buffer usage
	 * was not collected.
	 */
	double	f_reread;

} PlanEstimatorContext;

extern double plan_error(QueryDesc *queryDesc, PlanEstimatorContext *ctx);

#endif /* PLAN_ERROR_H */
