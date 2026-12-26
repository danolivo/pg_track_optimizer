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

#include "executor/executor.h"
#include "nodes/nodeFuncs.h"

/*
 * Data structure used for error estimation as well as for statistics gathering.
 *
 * NOTES:
 * twa_error and wca_error are weighted means of the node errors: each is
 * Sum(e_i * w_i) / Sum(w_i) over the assessed nodes, so it lies between the
 * smallest and the largest node error, whatever the plan size.  The weights
 * are exclusive: the node's own time (or cost) without its children.  The
 * time of an InitPlan is taken from the node that evaluated it, not from the
 * node it is attached to: see charge_initplan_time().  A metric is -1 if no
 * nodes were assessed or all its weights are zero.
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
	 * provides it; without it f_reread and f_rescan are reported as -1.
	 */
	bool	has_buffers;

	double	totaltime; /* In msecs */

	/*
	 * Inclusive time (msecs, over all loops) and inclusive cost (total_cost
	 * scaled by the actual loops) of the subtrees visited so far below the
	 * current node: prediction_walker() subtracts them from the node's own
	 * inclusive values to get its exclusive weights.
	 */
	double	subtree_time;
	double	subtree_cost;

	/* Sums of the exclusive time and cost weights of the assessed nodes */
	double	twa_weight;
	double	wca_weight;

#ifdef USE_ASSERT_CHECKING
	/* Range of the node errors: a weighted mean must stay within it */
	double	min_error;
	double	max_error;
#endif

	/* Number of nodes assessed */
	int		nnodes;

	/*
	 * Total number of nodes in the plan.  prediction_walker() also detects
	 * leaf nodes by it: a node is a leaf if the descent visited nothing.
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
	int64	blks_accessed;	/* Shared and local hits + reads, plus temp blocks read */
	int64	temp_blks;		/* Temp blocks written - indicates work_mem issues */

	/*
	 * Relation page accesses of the whole query: shared and local, hits and
	 * reads.  Unlike blks_accessed it excludes temp blocks, which are not
	 * pages of any relation.  Denominator of f_reread and f_rescan.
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
	 * Parameterised scan factor.
	 *
	 * For a parameterised scan (see node_parameterised()), A is its page
	 * accesses over all loops, without the SubPlans and InitPlans it
	 * evaluated (see charge_initplans()), and P is the relpages of its heap,
	 * i.e. one full scan of the table:
	 *   k = A / P         - full scans the parameterised access cost
	 *   s = A / A_query   - the node's share of the query's page accesses
	 *   f_reread = max over parameterised scans of k * s
	 * Do not bound it: a very bad query must stand out at once.
	 *
	 * -1 (not collected) without per-node buffer usage or without a
	 * parameterised scan of a table with known relpages.
	 */
	double	f_reread;

	/*
	 * Non-parameterised rescan factor.
	 *
	 * For a non-parameterised scan, A is its page accesses over all loops,
	 * SubPlans and InitPlans it evaluated included, and n is the number of
	 * its passes per execution of its repetition boundary (see
	 * rescan_node()); each pass reads the same pages:
	 *   g(n) = n / ln(n + 1)          - the loop factor of f_worst_splan
	 *   s = A / A_query               - the node's share of the query
	 *   f_rescan = max over such scans with n > 1 of g(n) * s
	 * Do not bound it, as f_reread.
	 *
	 * -1 (not collected) without per-node buffer usage or without such a
	 * scan.
	 */
	double	f_rescan;

	/*
	 * Loops per participant of the root of the nearest enclosing correlated
	 * SubPlan or InitPlan of the node being walked, 1 outside of them.  The
	 * repetitions it causes are parameterised: f_rescan leaves them out.
	 */
	double	rescan_base;

	/* Roots of the correlated SubPlans and InitPlans seen so far */
	List	   *boundary_roots;

	/*
	 * The node being walked and the fraction of its full-run rows the planner
	 * expects it to produce: see child_row_fraction().  Its children derive
	 * their own fraction from these two; prediction_walker() saves and
	 * restores them around the descent.  NULL and 1 above the plan root.
	 */
	PlanState  *fraction_parent;
	double		parent_fraction;

	/*
	 * Parameters seen so far that do not parameterise a scan.  See
	 * collect_fixed_params().
	 */
	Bitmapset  *fixed_params;

	/*
	 * InitPlans seen so far, as PendingInitPlan.  See charge_initplans() and
	 * charge_initplan_time().
	 */
	List	   *initplans;

} PlanEstimatorContext;

extern double plan_error(QueryDesc *queryDesc, PlanEstimatorContext *ctx);

#endif /* PLAN_ERROR_H */
