/*-------------------------------------------------------------------------
 *
 * plan_error.h
 *		Pass through a query plan and calculate estimation error.
 *
 * Copyright (c) 2024-2026, Andrei Lepikhov
 *
 * IDENTIFICATION
 *	  pg_track_optimizer/plan_error.h
 *
 * This software may be modified and distributed under the terms
 * of the MIT licence. See the LICENSE file for details.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PLAN_ERROR_H
#define PLAN_ERROR_H

#include "executor/execdesc.h"

/*
 * The per-execution metrics that the extension accumulates, in the order of
 * the columns of the pg_track_optimizer() function.  Adding a metric takes an
 * entry here, its computation in plan_error.c and its column in the SQL
 * script.
 */
typedef enum PgtoMetric
{
	/* Mean and root mean square of the node errors |ln(actual / planned)| */
	PGTO_AVG_ERROR,
	PGTO_RMS_ERROR,

	/*
	 * Weighted means of the node errors: Sum(e_i * w_i) / Sum(w_i) over the
	 * assessed nodes, so each lies between the smallest and the largest node
	 * error, whatever the plan size.  The weights are exclusive: the node's
	 * own time (TWA, needs per-node timing) or planned cost scaled by the
	 * actual loops (WCA), without its children.  The time of an InitPlan is
	 * taken from the node that evaluated it, not from the node it is
	 * attached to.
	 */
	PGTO_TWA_ERROR,
	PGTO_WCA_ERROR,

	/* Shared and local hits + reads, plus temp blocks read */
	PGTO_BLKS_ACCESSED,

	/* Temp blocks written: sorts and hashes spilling to disk */
	PGTO_TEMP_BLKS,

	/* Execution time, msecs */
	PGTO_EXEC_TIME,

	/*
	 * Filter factors, needing per-node timing: the maximum over the JOIN
	 * nodes, or over the leaf nodes, of filtered / produced rows per loop
	 * times the node's share of the exclusive time.
	 */
	PGTO_JOIN_FILTER,
	PGTO_SCAN_FILTER,

	/*
	 * Worst SubPlan factor, needing per-node timing: the maximum over the
	 * SubPlans of (nloops / ln(nloops + 1)) * (subplan time / query time).
	 * The damping reflects that converting 10K loops to one is not ten times
	 * more valuable than converting 1K.  Comparable across queries: the
	 * highest values are the best candidates for a JOIN rewrite.
	 */
	PGTO_WORST_SPLAN,

	/*
	 * Parameterised scan factor, needing per-node buffer usage.  For a
	 * parameterised scan, A is its page accesses over all loops, without the
	 * SubPlans and InitPlans it evaluated, and P is the relpages of its heap,
	 * i.e. one full scan of the table:
	 *   k = A / P         - full scans the parameterised access cost
	 *   s = A / A_query   - the node's share of the query's page accesses
	 *   f_reread = max over parameterised scans of k * s
	 * Unbounded on purpose: a very bad query must stand out at once.  No
	 * sample without a parameterised scan of a table with known relpages.
	 */
	PGTO_REREAD,

	/*
	 * Non-parameterised rescan factor, needing per-node buffer usage.  For a
	 * non-parameterised scan, A is its page accesses over all loops,
	 * SubPlans and InitPlans it evaluated included, and n is the number of
	 * its passes per execution of its repetition boundary; each pass reads
	 * the same pages:
	 *   g(n) = n / ln(n + 1)          - the loop factor of f_worst_splan
	 *   s = A / A_query               - the node's share of the query
	 *   f_rescan = max over such scans with n > 1 of g(n) * s
	 * Unbounded, as f_reread.  No sample without such a scan.
	 */
	PGTO_RESCAN,

	/* Number of JOIN nodes (NestLoop, HashJoin, MergeJoin) */
	PGTO_NJOINS,

	PGTO_NMETRICS
} PgtoMetric;

/* What plan_error() found out about one execution */
typedef struct PlanErrorResult
{
	/*
	 * Value of every metric; -1 if this execution gives it no sample: not
	 * collected at the instrumentation the query had, or nothing in the plan
	 * to measure.  Every value is >= 0 otherwise.
	 */
	double		metric[PGTO_NMETRICS];

	int			evaluated_nodes;	/* nodes assessed */
	int			plan_nodes;			/* nodes in the plan */
} PlanErrorResult;

extern void plan_error(QueryDesc *queryDesc, PlanErrorResult *result);

#endif							/* PLAN_ERROR_H */
