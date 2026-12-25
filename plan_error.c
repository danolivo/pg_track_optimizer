/*-------------------------------------------------------------------------
 *
 * plan_error.c
 *		Pass through a query plan and calculate estimation error.
 *
 * Copyright (c) 2024-2025 Andrei Lepikhov
 *
 * This software may be modified and distributed under the terms
 * of the MIT licence. See the LICENSE file for details.
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <math.h>

#include "executor/instrument.h"
#include "nodes/execnodes.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "utils/rel.h"

#include "plan_error.h"

/*
 * An InitPlan seen on the way down the plan tree, waiting for the plan node
 * whose expression evaluated it.  See charge_initplans() and
 * charge_initplan_time().
 */
typedef struct PendingInitPlan
{
	SubPlanState *sps;

	/* The node taken as the one that evaluated it, NULL until found */
	PlanState  *evaluator;

	/*
	 * Inclusive time of the InitPlan not yet subtracted from the exclusive
	 * time of any node, msecs; -1 until first needed.
	 */
	double		time_left;
} PendingInitPlan;

/*
 * Inclusive time of a plan node over all its loops (and, below a Gather, all
 * its participants), in msecs.  0 without instrumentation.  The caller must
 * know that per-node timing was collected.
 */
static double
node_incl_time(PlanState *pstate)
{
	if (pstate == NULL || pstate->instrument == NULL)
		return 0.;

	/* Idempotent: the node may be finished already */
	InstrEndLoop(pstate->instrument);

#if PG_VERSION_NUM >= 190000
	return INSTR_TIME_IS_ZERO(pstate->instrument->instr.total) ? 0. :
		INSTR_TIME_GET_MILLISEC(pstate->instrument->instr.total);
#else
	return pstate->instrument->total * 1000.;
#endif
}

/* Returns the time of an InitPlan still to be subtracted somewhere */
static double
initplan_time_left(PendingInitPlan *pending)
{
	if (pending->time_left < 0.)
		pending->time_left = node_incl_time(pending->sps->planstate);

	return pending->time_left;
}

/*
 * PARAM_EXEC parameters and SubPlans referenced by the expressions that a
 * plan node evaluates inside its own ExecProcNode() call.
 */
typedef struct NodeExprRefs
{
	Bitmapset  *paramids;
	Bitmapset  *subplan_ids;
} NodeExprRefs;

static bool
expr_refs_walker(Node *node, void *context)
{
	NodeExprRefs *refs = (NodeExprRefs *) context;

	if (node == NULL)
		return false;

	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC)
		refs->paramids = bms_add_member(refs->paramids,
										((Param *) node)->paramid);
	else if (IsA(node, SubPlan))
		refs->subplan_ids = bms_add_member(refs->subplan_ids,
										   ((SubPlan *) node)->plan_id);

	/* Descends into SubPlan args too: they are evaluated by this node */
	return expression_tree_walker(node, expr_refs_walker, context);
}

/*
 * Adds to *refs the index quals of a Bitmap Heap Scan's bitmap subtree.
 */
static void
bitmap_expr_refs(Plan *plan, NodeExprRefs *refs)
{
	switch (nodeTag(plan))
	{
		case T_BitmapIndexScan:
			expr_refs_walker((Node *) ((BitmapIndexScan *) plan)->indexqual,
							 refs);
			break;
		case T_BitmapAnd:
			foreach_ptr(Plan, child, ((BitmapAnd *) plan)->bitmapplans)
				bitmap_expr_refs(child, refs);
			break;
		case T_BitmapOr:
			foreach_ptr(Plan, child, ((BitmapOr *) plan)->bitmapplans)
				bitmap_expr_refs(child, refs);
			break;
		default:
			break;
	}
}

/*
 * Fills *refs from the expressions of a plan node that are evaluated inside
 * its ExecProcNode() call, so that the buffer accesses of the SubPlans and
 * InitPlans they evaluate are part of the node's instrumentation: quals,
 * target list, join quals, a Result's one-time filter, the TABLESAMPLE
 * arguments of a Sample Scan, the TID quals of a Tid Scan or Tid Range Scan,
 * the index quals of a Bitmap Heap Scan's bitmap subtree, and the parameter
 * of the WITH query a CTE Scan reads.
 *
 * TABLESAMPLE arguments and TID quals belong here: SampleNext(), TidNext()
 * and TidRangeNext() evaluate them inside the scan's ExecProcNode(), and a
 * rescan only discards the result.
 *
 * A node's own index quals are left out on purpose.  For a parameterised
 * scan, their runtime keys are computed in ExecReScan(), which the parent
 * (Nested Loop, SubPlan, Memoize) calls inside its own ExecProcNode(): their
 * SubPlans and InitPlans are charged to the parent, not to the scan.  The
 * bitmap subtree is the exception: ExecReScanBitmapHeapScan() leaves the
 * rescan of a child with changed parameters to MultiExecProcNode(), which
 * the Bitmap Heap Scan calls inside its own ExecProcNode().
 */
static void
node_expr_refs(PlanState *pstate, NodeExprRefs *refs)
{
	Plan	   *plan = pstate->plan;
#if PG_VERSION_NUM >= 190000
	NodeInstrumentation *instr = pstate->instrument;
#else
	Instrumentation *instr = pstate->instrument;
#endif
	bool		per_tuple;

	refs->paramids = NULL;
	refs->subplan_ids = NULL;

	/*
	 * Quals, target list and join quals run only for the tuples the node
	 * fetched: a node that produced and rejected nothing has not evaluated
	 * them, so it has not evaluated an InitPlan they refer to either.  A
	 * qual that short-circuits before it reads a parameter is still taken
	 * as having read it.
	 */
	per_tuple = instr->ntuples + instr->nfiltered1 + instr->nfiltered2 > 0.;

	if (per_tuple)
	{
		expr_refs_walker((Node *) plan->qual, refs);
		expr_refs_walker((Node *) plan->targetlist, refs);
	}

	/* The rest runs once the node is executed, whatever it fetches */
	switch (nodeTag(plan))
	{
		case T_NestLoop:
		case T_MergeJoin:
		case T_HashJoin:
			if (per_tuple)
				expr_refs_walker((Node *) ((Join *) plan)->joinqual, refs);
			break;
		case T_Result:
			expr_refs_walker(((Result *) plan)->resconstantqual, refs);
			break;
		case T_BitmapHeapScan:
			bitmap_expr_refs(outerPlan(plan), refs);
			break;
		case T_SampleScan:
			{
				TableSampleClause *tsc = ((SampleScan *) plan)->tablesample;

				/* tablesample_init() evaluates them on the first fetch */
				expr_refs_walker((Node *) tsc->args, refs);
				expr_refs_walker((Node *) tsc->repeatable, refs);
			}
			break;
		case T_TidScan:
			expr_refs_walker((Node *) ((TidScan *) plan)->tidquals, refs);
			break;
		case T_TidRangeScan:
			expr_refs_walker((Node *) ((TidRangeScan *) plan)->tidrangequals,
							 refs);
			break;
		case T_CteScan:

			/*
			 * The WITH query is an InitPlan setting cteParam.  A CTE Scan
			 * pulls its tuples from inside its own ExecProcNode(), so it is an
			 * evaluator of that InitPlan, whatever its quals refer to.
			 */
			refs->paramids = bms_add_member(refs->paramids,
											((CteScan *) plan)->cteParam);
			break;
		default:
			break;
	}
}

/*
 * Returns true for a scan node that reads a heap.  Not for joins, Bitmap
 * Index Scan (part of its Bitmap Heap Scan) and Foreign/Custom/CTE/Function/
 * Values scans.
 */
static bool
heap_scan_node(PlanState *pstate)
{
	switch (nodeTag(pstate))
	{
		case T_SeqScanState:
		case T_SampleScanState:
		case T_TidScanState:
		case T_TidRangeScanState:
		case T_IndexScanState:
		case T_IndexOnlyScanState:
		case T_BitmapHeapScanState:
			return true;
		default:
			return false;
	}
}

/*
 * Returns relpages of the heap a scan node reads, from the relcache.
 *
 * Index scans get the heap size too, not the index size: the factor compares
 * a parameterised scan with one Seq Scan of its table.
 *
 * Returns -1 for a node that scans no heap (see heap_scan_node()) and for
 * relpages <= 0: never vacuumed or analysed, or empty at that moment, which
 * says nothing about the table size.
 *
 * No smgrnblocks(): the factor is a statistic, and ExecutorEnd must stay
 * cheap.
 */
static double
scan_heap_pages(PlanState *pstate)
{
	Relation	rel;

	if (!heap_scan_node(pstate))
		return -1.;

	/* All of them embed a ScanState */
	rel = ((ScanState *) pstate)->ss_currentRelation;

	if (rel == NULL || rel->rd_rel->relpages <= 0)
		return -1.;

	return (double) rel->rd_rel->relpages;
}

/*
 * Returns page accesses (shared + local, hits + reads) of a plan node over
 * all loops and all parallel participants, 0 without instrumentation.
 * ExecParallelFinish() has already folded the workers' buffer usage into the
 * leader's instrumentation.
 */
static double
node_page_accesses(PlanState *pstate)
{
	BufferUsage *bufusage;

	if (pstate == NULL || pstate->instrument == NULL)
		return 0.;

#if PG_VERSION_NUM >= 190000
	bufusage = &pstate->instrument->instr.bufusage;
#else
	bufusage = &pstate->instrument->bufusage;
#endif

	return (double) (bufusage->shared_blks_hit + bufusage->shared_blks_read +
					 bufusage->local_blks_hit + bufusage->local_blks_read);
}

/*
 * Adds to ctx->fixed_params the PARAM_EXEC parameters that a plan node sets
 * for its subtree without parameterising any scan in it:
 *
 * - outputs of an uncorrelated InitPlan: it runs once per query.  A
 *   correlated one (inside a correlated SubPlan, referring to the outer
 *   query) is recomputed on every call, so its outputs do parameterise the
 *   scans that use them;
 * - Gather/Gather Merge rescan_param, which the planner puts into extParam
 *   of the parallel-aware nodes below to signal a rescan;
 * - LockRows/ModifyTable epqParam, which the planner forces into extParam of
 *   every scan below, so that an EvalPlanQual recheck rescans them.
 *
 * Each of them sits on an ancestor of the scans referring to it, or on the
 * scan itself, so the caller must collect a node's parameters before
 * descending into it.  Every InitPlan is also registered in ctx->initplans
 * for charge_initplans().  A node type that finalize_plan() starts treating the
 * same way must be added here, or every scan below it counts as
 * parameterised.
 */
static void
collect_fixed_params(PlanState *pstate, PlanEstimatorContext *ctx)
{
	Plan	   *plan = pstate->plan;
	int			paramid = -1;

	foreach_node(SubPlanState, sps, pstate->initPlan)
	{
		PendingInitPlan *pending = palloc(sizeof(PendingInitPlan));

		pending->sps = sps;
		pending->evaluator = NULL;
		pending->time_left = -1.;
		ctx->initplans = lappend(ctx->initplans, pending);

		/* The ancestors' parameters are already collected */
		if (bms_nonempty_difference(sps->planstate->plan->extParam,
									ctx->fixed_params))
			continue;

		foreach_int(setparam, sps->subplan->setParam)
			ctx->fixed_params = bms_add_member(ctx->fixed_params, setparam);
	}

	/*
	 * Gather evaluates the InitPlans listed in initParam itself, before it
	 * starts the workers: no node below gets their buffer accesses or time.
	 * Claim them now, before the nodes below are walked.
	 */
	if (IsA(plan, Gather) || IsA(plan, GatherMerge))
	{
		Bitmapset  *initparam = IsA(plan, Gather) ?
			((Gather *) plan)->initParam : ((GatherMerge *) plan)->initParam;

		foreach_ptr(PendingInitPlan, pending, ctx->initplans)
		{
			if (pending->evaluator != NULL)
				continue;

			foreach_int(setparam, pending->sps->subplan->setParam)
			{
				if (bms_is_member(setparam, initparam))
				{
					pending->evaluator = pstate;
					break;
				}
			}
		}
	}

	switch (nodeTag(plan))
	{
		case T_Gather:
			paramid = ((Gather *) plan)->rescan_param;
			break;
		case T_GatherMerge:
			paramid = ((GatherMerge *) plan)->rescan_param;
			break;
		case T_LockRows:
			paramid = ((LockRows *) plan)->epqParam;
			break;
		case T_ModifyTable:
			paramid = ((ModifyTable *) plan)->epqParam;
			break;
		default:
			break;
	}

	if (paramid >= 0)
		ctx->fixed_params = bms_add_member(ctx->fixed_params, paramid);
}

/*
 * Returns true if the node's plan refers to a PARAM_EXEC parameter that
 * changes between executions of the node: a Nested Loop parameter or a
 * parameter of a correlated SubPlan.  Requires ctx->fixed_params to hold
 * the parameters set by the node's ancestors.
 *
 * The parameters collected by collect_fixed_params() do not count: they are
 * set once per query or only signal a rescan.  A non-parameterised scan that
 * is rescanned rereads the same pages: a different class of planning error,
 * measured by f_rescan, not by f_reread.
 *
 * Applied to the root of a SubPlan or InitPlan, it tells whether the
 * subquery is correlated: recomputed with a new parameter value.
 */
static bool
node_parameterised(PlanState *pstate, PlanEstimatorContext *ctx)
{
	return bms_nonempty_difference(pstate->plan->extParam,
								   ctx->fixed_params);
}

/*
 * Returns the page accesses of the SubPlans of a node that refs refers to,
 * and of its bitmap subtree for a Bitmap Heap Scan: see node_expr_refs().
 *
 * One SubPlan may have several SubPlanStates, e.g. one in the Recheck Cond
 * of a Bitmap Heap Scan and one in the Index Cond of its Bitmap Index Scan.
 * They share one planstate, so each plan_id is counted once, via *seen.
 */
static double
subplan_accesses(PlanState *pstate, NodeExprRefs *refs, Bitmapset **seen)
{
	double		accesses = 0.;
	PlanState **plans = NULL;
	int			nplans = 0;

	foreach_node(SubPlanState, sps, pstate->subPlan)
	{
		int			plan_id = sps->subplan->plan_id;

		if (bms_is_member(plan_id, refs->subplan_ids) &&
			!bms_is_member(plan_id, *seen))
		{
			accesses += node_page_accesses(sps->planstate);
			*seen = bms_add_member(*seen, plan_id);
		}
	}

	switch (nodeTag(pstate))
	{
		case T_BitmapHeapScanState:
			plans = &outerPlanState(pstate);
			nplans = 1;
			break;
		case T_BitmapAndState:
			plans = ((BitmapAndState *) pstate)->bitmapplans;
			nplans = ((BitmapAndState *) pstate)->nplans;
			break;
		case T_BitmapOrState:
			plans = ((BitmapOrState *) pstate)->bitmapplans;
			nplans = ((BitmapOrState *) pstate)->nplans;
			break;
		default:
			/* Bitmap Index Scan, or not a bitmap node: no bitmap children */
			break;
	}

	for (int i = 0; i < nplans; i++)
		accesses += subplan_accesses(plans[i], refs, seen);

	return accesses;
}

/* Returns true if refs refer to an output of the InitPlan */
static bool
initplan_referenced(PendingInitPlan *pending, NodeExprRefs *refs)
{
	foreach_int(setparam, pending->sps->subplan->setParam)
	{
		if (bms_is_member(setparam, refs->paramids))
			return true;
	}

	return false;
}

/*
 * Takes this executed plan node as the evaluator of the InitPlans it refers
 * to that have none yet, and returns the page accesses of those InitPlans.
 *
 * An InitPlan is evaluated lazily, by the first expression that reads one of
 * its outputs, wherever the InitPlan is attached: usually to the top node of
 * its query level.  Its buffer accesses then fall inside the ExecProcNode()
 * call of the node that evaluated it, and inflate that node's A.  The plan
 * tree is walked children first, which is the order in which a node and its
 * children first evaluate their expressions, so the first node referring to
 * an InitPlan's output is taken as the one that evaluated it.  A correlated
 * InitPlan is recomputed on every call, but by the same node.
 *
 * Hash Join builds its inner side before it reads the outer one, so when
 * both sides refer to the same InitPlan output (e.g. through equivalence
 * classes) the outer side is charged instead of the inner one.
 */
static double
charge_initplans(PlanState *pstate, NodeExprRefs *refs,
				 PlanEstimatorContext *ctx)
{
	double		accesses = 0.;

	foreach_ptr(PendingInitPlan, pending, ctx->initplans)
	{
		if (pending->evaluator != NULL || !initplan_referenced(pending, refs))
			continue;

		accesses += node_page_accesses(pending->sps->planstate);
		pending->evaluator = pstate;
	}

	return accesses;
}

/*
 * Returns the part of the InitPlans' time that this plan node holds in its
 * inclusive time without having them as children, at most room msecs, and
 * subtracts it from their time_left.  charge_initplans() must have been
 * called for the node.
 *
 * The node holds the time of the InitPlans it evaluated: the ones it was
 * taken as the evaluator of, here or by the Gather case of
 * collect_fixed_params().  A WITH query is the exception: every CTE Scan
 * reading it pulls a part of its tuples, in an order the walk cannot know, so
 * each of them takes what fits in its room, first come first served.  That is
 * an approximation: the first scan in walk order need not be the one that ran
 * the WITH query, e.g. a Hash Join builds its inner side first, and the
 * instrumentation cannot tell, since every CTE Scan counts the tuples it read
 * from the tuplestore, wherever they came from.
 *
 * Whatever no evaluator takes, e.g. the time of an InitPlan whose evaluator
 * was guessed wrong, is subtracted at the node the InitPlan is attached to:
 * see release_initplans().  Every InitPlan's time is thus subtracted once, as
 * the time of a child is.
 */
static double
charge_initplan_time(PlanState *pstate, NodeExprRefs *refs,
					 PlanEstimatorContext *ctx, double room)
{
	double		taken = 0.;

	foreach_ptr(PendingInitPlan, pending, ctx->initplans)
	{
		double		time;

		if (pending->evaluator != pstate &&
			!(pending->sps->subplan->subLinkType == CTE_SUBLINK &&
			  initplan_referenced(pending, refs)))
			continue;

		time = Min(initplan_time_left(pending), room - taken);
		if (time <= 0.)
			continue;

		pending->time_left -= time;
		taken += time;
	}

	/*
	 * Each step fits in room - taken, but the rounding of the sum may still
	 * exceed room by an ulp: the caller subtracts the result from room.
	 */
	taken = Min(taken, room);

	Assert(taken >= 0. && taken <= Max(room, 0.));
	return taken;
}

/*
 * Returns the time left of the InitPlans attached to this plan node, which no
 * evaluator below has taken, and closes them: nothing is left to subtract.
 */
static double
release_initplans(PlanState *pstate, PlanEstimatorContext *ctx)
{
	double		time = 0.;

	foreach_node(SubPlanState, sps, pstate->initPlan)
	{
		bool		found PG_USED_FOR_ASSERTS_ONLY = false;

		foreach_ptr(PendingInitPlan, pending, ctx->initplans)
		{
			if (pending->sps != sps)
				continue;

			time += initplan_time_left(pending);
			pending->time_left = 0.;
			found = true;
			break;
		}

		/* collect_fixed_params() registers every InitPlan of the node */
		Assert(found);
	}

	return time;
}

/*
 * Raises ctx->f_reread to the factor of one executed plan node, if the node
 * is a parameterised scan of a table with known relpages.  See f_reread in
 * plan_error.h.
 */
static void
reread_node(PlanState *pstate, PlanEstimatorContext *ctx,
			NodeExprRefs *refs, double initplan_accesses)
{
	double		accesses;
	double		pages;
	double		factor;
	Bitmapset  *seen = NULL;

	if (!ctx->has_buffers)
		return;

	pages = scan_heap_pages(pstate);
	if (pages <= 0.)
		return;

	/*
	 * Not even a zero for a non-parameterised scan: rr_avg must average over
	 * parameterised scans only.
	 */
	if (!node_parameterised(pstate, ctx))
		return;

	/*
	 * The node's instrumentation includes its child Bitmap Index Scans, which
	 * belong to the parameterised access, and the SubPlans and InitPlans the
	 * node evaluated, which do not: their scans are evaluated as nodes of
	 * their own.  Only the ones in refs were evaluated inside the node's
	 * ExecProcNode(): see node_expr_refs().
	 */
	accesses = node_page_accesses(pstate) - initplan_accesses -
		subplan_accesses(pstate, refs, &seen);
	accesses = Max(accesses, 0.);

	/*
	 * (A / P) * (A / A_query).  A query that touched no page at all, e.g. a
	 * TABLESAMPLE SYSTEM (0) scan below a Function Scan, still had a
	 * parameterised scan: its A is 0 too, and so is the factor.
	 */
	if (ctx->page_accesses > 0)
		factor = (accesses / pages) * (accesses / (double) ctx->page_accesses);
	else
		factor = 0.;

	/* f_reread starts at -1: the first qualifying node makes it defined */
	if (factor > ctx->f_reread)
		ctx->f_reread = factor;
}

/*
 * Returns the loops of an executed plan node per parallel participant.
 *
 * After ExecParallelCleanup() a node's nloops is the sum over the leader and
 * all workers, so a Parallel Seq Scan run by two workers and the leader has
 * nloops = 3 after a single pass.  Dividing by the participants that executed
 * the node gives the passes: 1 for that scan, the number of rescans for a
 * parallel subtree below a rescanned Gather.  A worker slot that was never
 * launched has nloops = 0 and does not count, nor does a leader that did not
 * execute the node.
 *
 * Every worker of a non-parallel-aware subtree below Gather reads all of it,
 * but at the same time, not again: the division leaves that duplication out.
 *
 * Worker slots accumulate over Gather rescans, and the number of launched
 * workers may change from one rescan to the next: the result is then an
 * approximation, good enough for a qualitative statistic.
 */
static double
loops_per_participant(PlanState *pstate)
{
	double		nloops = pstate->instrument->nloops;
	double		wloops = 0.;
	int			participants = 0;

	if (pstate->worker_instrument == NULL)
		return nloops;

	for (int i = 0; i < pstate->worker_instrument->num_workers; i++)
	{
		double		n = pstate->worker_instrument->instrument[i].nloops;

		if (n > 0.)
		{
			participants++;
			wloops += n;
		}
	}

	/* The leader's own loops: the rest of the aggregated count */
	if (nloops - wloops > 0.)
		participants++;

	return participants > 0 ? nloops / participants : nloops;
}

/*
 * Registers the roots of the node's correlated InitPlans and SubPlans as
 * repetition boundaries for f_rescan: see rescan_node().  ctx->fixed_params
 * must already hold the parameters set by the node and its ancestors.
 */
static void
collect_boundaries(PlanState *pstate, PlanEstimatorContext *ctx)
{
	foreach_node(SubPlanState, sps, pstate->initPlan)
	{
		if (node_parameterised(sps->planstate, ctx))
			ctx->boundary_roots = lappend(ctx->boundary_roots, sps->planstate);
	}

	foreach_node(SubPlanState, sps, pstate->subPlan)
	{
		if (node_parameterised(sps->planstate, ctx))
			ctx->boundary_roots = lappend(ctx->boundary_roots, sps->planstate);
	}
}

/*
 * Raises ctx->f_rescan to the factor of one executed plan node, if the node
 * is a non-parameterised heap scan executed more than once per execution of
 * its repetition boundary.  See f_rescan in plan_error.h.
 *
 * base is the loops per participant of the root of the nearest enclosing
 * correlated SubPlan or InitPlan, 1 outside of them.  Each call of such a
 * subquery has a new parameter value, so its repetitions are parameterised
 * ones, not rereads of the same data; only the passes within one call count
 * here.  The repetitions caused by an uncorrelated SubPlan do count: it
 * returns the same result on every call.
 *
 * A is the node's page accesses as they are: its child Bitmap Index Scans and
 * the SubPlans it evaluated are run again on every pass, so they are part of
 * the cost of the repetition.  An uncorrelated InitPlan is evaluated once,
 * yet its pages stay in A: an accepted overestimate.
 */
static void
rescan_node(PlanState *pstate, PlanEstimatorContext *ctx, double base)
{
	double		passes;
	double		accesses;
	double		factor;

	if (!ctx->has_buffers || !heap_scan_node(pstate) || base <= 0.)
		return;

	/* A parameterised scan reads new pages on every pass: see f_reread */
	if (node_parameterised(pstate, ctx))
		return;

	/* Not even a zero for a single pass: rs_avg averages over rescans only */
	passes = loops_per_participant(pstate) / base;
	if (passes <= 1.)
		return;

	accesses = node_page_accesses(pstate);

	/* g(n) * (A / A_query), g damped like the f_worst_splan loop factor */
	if (ctx->page_accesses > 0)
		factor = passes / log(passes + 1.) *
			(accesses / (double) ctx->page_accesses);
	else
		factor = 0.;

	/* f_rescan starts at -1: the first qualifying node makes it defined */
	if (factor > ctx->f_rescan)
		ctx->f_rescan = factor;
}

/*
 * Returns the cost that the planner charged to the node for the InitPlans
 * attached to it.  SS_charge_for_initplans() adds the cost of a query level's
 * InitPlans to the startup and total costs of its top plan node after that
 * node has been costed, and SS_attach_initplans() attaches them to the same
 * node, so the costs of the node and its child don't agree by this amount.
 * Computed as SS_compute_initplan_cost() does.
 */
static double
attached_initplan_cost(Plan *plan)
{
	double		cost = 0.;

	foreach_node(SubPlan, initsubplan, plan->initPlan)
		cost += initsubplan->startup_cost + initsubplan->per_call_cost;

	return cost;
}

/*
 * Returns the fraction of its child's full run that the planner expects a
 * Limit node to consume, given the Limit's own fraction.
 *
 * The planner costs a Limit by linear interpolation over the costs of its
 * child, so invert that interpolation from the costs stored in the plan
 * instead of re-estimating the LIMIT and OFFSET values.
 * adjust_limit_rows_costs() moves the startup cost by the OFFSET rows, which
 * are read before the first output row whatever the parent takes, and puts
 * the LIMIT rows into the run cost; create_minmaxagg_plan() interpolates
 * 1 / final_rel->rows of the run.  So take the share of its own run the Limit
 * is expected to produce, interpolate its cost like any node's and invert
 * that cost over its child's: (offset_rows + fraction * count_rows) /
 * input_rows.  With a fraction of 1 the OFFSET and LIMIT rows are all read;
 * with an OFFSET only the total cost is not changed and the result is 1.
 */
static double
limit_row_fraction(PlanState *pstate, double fraction)
{
	Plan	   *limit = pstate->plan;
	Plan	   *child = outerPlan(limit);
	double		run_cost;
	double		startup_cost;
	double		total_cost;
	double		consumed;

	Assert(IsA(pstate, LimitState) && child != NULL);

	run_cost = child->total_cost - child->startup_cost;
	if (run_cost <= 0.)
		return 1.;

	/*
	 * The InitPlans charged to a Limit at the top are none of its child's;
	 * the charge is added to both costs.
	 */
	startup_cost = limit->startup_cost - attached_initplan_cost(limit);
	total_cost = limit->total_cost - attached_initplan_cost(limit);

	consumed = startup_cost + fraction * (total_cost - startup_cost);
	return Min(Max((consumed - child->startup_cost) / run_cost, 0.), 1.);
}

/*
 * Returns the share of its child's run that the planner put into the startup
 * cost of a single-child node: the input it must consume before its first
 * output row.  cost_windowagg() charges the rows of the first window frame
 * this way, cost_incremental_sort() the first group.  The node's own startup
 * work, e.g. sorting the first group, makes the share a little too large.
 */
static double
startup_share(Plan *plan)
{
	Plan	   *child = outerPlan(plan);
	double		run_cost;
	double		share;

	Assert(child != NULL);

	run_cost = child->total_cost - child->startup_cost;
	if (run_cost <= 0.)
		return 1.;

	/* As for a Limit: an attached InitPlan's charge is not the child's input */
	share = (plan->startup_cost - attached_initplan_cost(plan) -
			 child->startup_cost) / run_cost;
	return Min(Max(share, 0.), 1.);
}

/*
 * Returns the fraction of its full-run rows the planner expects the root of a
 * SubPlan or InitPlan to produce on each call, following cost_subplan().  The
 * per_call_cost is not inverted: it holds the cost of the testexpr too.
 */
static double
subplan_row_fraction(SubPlanState *sps)
{
	SubPlan    *subplan = sps->subplan;

	/* A hash table is filled with the whole result */
	if (subplan->useHashTable)
		return 1.;

	switch (subplan->subLinkType)
	{
		case EXISTS_SUBLINK:
			/* The first row answers the question */
			return 1. / clamp_row_est(sps->planstate->plan->plan_rows);
		case ANY_SUBLINK:
		case ALL_SUBLINK:
			/* cost_subplan() assumes half of the rows on average */
			return 0.5;
		default:
			return 1.;
	}
}

/*
 * Returns the fraction of its full-run rows the planner expects the node to
 * produce, given its parent and the parent's own fraction in ctx.
 *
 * The planner works bottom-up and applies the fraction of rows needed only to
 * the top path, choosing it by startup + f * (total - startup).  That choice
 * implicitly assumes that every node of a streaming subtree runs the share f
 * of its full run; take exactly that expectation.  The descent has the shape
 * of ExecSetTupleBound(), but it passes a fraction rather than a bound, so it
 * goes through filters and joins and stops only at the nodes whose children's
 * work is in their startup cost and doesn't scale with the interpolation.
 * Such a node gets the fraction for its own output, its children get 1.
 *
 * Append is passed through too, although it runs its children one after
 * another: the planner's model gives each of them the share f, and an error
 * that model makes is reported as such.
 */
static double
child_row_fraction(PlanState *pstate, PlanEstimatorContext *ctx)
{
	PlanState  *parent = ctx->fraction_parent;
	double		fraction = ctx->parent_fraction;

	/* The plan root runs to the end */
	if (parent == NULL)
		return 1.;

	/* SubPlans and InitPlans are called afresh, whatever their parent takes */
	foreach_node(SubPlanState, sps, parent->initPlan)
	{
		if (sps->planstate == pstate)
			return subplan_row_fraction(sps);
	}
	foreach_node(SubPlanState, sps, parent->subPlan)
	{
		if (sps->planstate == pstate)
			return subplan_row_fraction(sps);
	}

	switch (nodeTag(parent))
	{
		case T_LimitState:
			/* Nested limits compose, the OFFSET rows of each read in full */
			return limit_row_fraction(parent, fraction);

		case T_NestLoopState:
			/*
			 * A limit cuts the number of inner loops, not the rows of each:
			 * real_rows is per loop already.
			 */
		case T_HashJoinState:
			/* The inner side is the Hash, built in full */
			return pstate == outerPlanState(parent) ? fraction : 1.;

		case T_AggState:
			return ((Agg *) parent->plan)->aggstrategy == AGG_SORTED ?
				fraction : 1.;

		case T_SetOpState:
			return ((SetOp *) parent->plan)->strategy == SETOP_SORTED ?
				fraction : 1.;

		case T_WindowAggState:
		case T_IncrementalSortState:
			{
				/*
				 * The input consumed before the first output row is read
				 * whatever the parent takes; the rest proportionally.  For a
				 * frame covering the whole input it is all of it.
				 */
				double		share = startup_share(parent->plan);

				return share + fraction * (1. - share);
			}

		case T_SortState:
		case T_HashState:
		case T_RecursiveUnionState:
		case T_BitmapHeapScanState:
		case T_BitmapAndState:
		case T_BitmapOrState:
		case T_ModifyTableState:
		case T_CustomScanState:
			return 1.;

		default:
			return fraction;
	}
}

/*
 * prediction_walker
 *		planstate_tree_walker() callback: walks the subtree, then folds the
 *		node into the PlanEstimatorContext passed as context.  Always returns
 *		false, so that the whole tree is visited.
 */
static bool
prediction_walker(PlanState *pstate, void *context)
{
	double					plan_rows,
							real_rows = 0;
	PlanEstimatorContext   *ctx = (PlanEstimatorContext *) context;
	double					nloops;
	int						tmp_counter;
	double					relative_time;
	double					node_error;
	double					node_time; /* Time in msecs. */
	double					node_cost;
	double					excl_time;
	double					excl_cost;
	double					outer_time = ctx->subtree_time;
	double					outer_cost = ctx->subtree_cost;
	double					children_time;
	double					children_cost;
	double					outer_base = ctx->rescan_base;
	double					rescan_base;
	PlanState			   *outer_fraction_parent = ctx->fraction_parent;
	double					outer_parent_fraction = ctx->parent_fraction;
	double					row_fraction;

	/* At first, increment the counter */
	ctx->counter++;

	tmp_counter = ctx->counter;

	/*
	 * Before descending: node_parameterised() of the scans below must know
	 * the parameters this node sets for them.
	 */
	collect_fixed_params(pstate, ctx);

	/*
	 * The root of a correlated SubPlan or InitPlan starts a new repetition
	 * boundary for f_rescan, its subtree included.  InstrEndLoop() is
	 * idempotent, so finishing the root's loop before its subtree is fine.
	 */
	if (pstate->instrument != NULL &&
		list_member_ptr(ctx->boundary_roots, pstate))
	{
		InstrEndLoop(pstate->instrument);
		ctx->rescan_base = loops_per_participant(pstate);
	}
	rescan_base = ctx->rescan_base;
	collect_boundaries(pstate, ctx);

	/* The share of its full run the planner expects the node to produce */
	row_fraction = child_row_fraction(pstate, ctx);
	Assert(row_fraction >= 0. && row_fraction <= 1.);

	/*
	 * Collect the inclusive time and cost of the children: everything
	 * planstate_tree_walker() visits, InitPlans and SubPlans included.
	 */
	ctx->subtree_time = ctx->subtree_cost = 0.;
	ctx->fraction_parent = pstate;
	ctx->parent_fraction = row_fraction;
	planstate_tree_walker(pstate, prediction_walker, context);
	ctx->fraction_parent = outer_fraction_parent;
	ctx->parent_fraction = outer_parent_fraction;
	children_time = ctx->subtree_time;
	children_cost = ctx->subtree_cost;

	/*
	 * A node without instrumentation passes its children through to its
	 * parent; an instrumented one passes its own inclusive values instead,
	 * see below.
	 */
	ctx->subtree_time = outer_time + children_time;
	ctx->subtree_cost = outer_cost + children_cost;

	ctx->rescan_base = outer_base;

	/* The SubPlan factor is a time ratio: nothing to compute without timing */
	if (pstate->subPlan != NIL && ctx->has_timing)
	{
		/*
		 * Analyze SubPlans to find the worst cost factor.
		 *
		 * SubPlans are correlated subqueries that execute multiple times
		 * (once per outer row). We calculate a dimensionless factor that
		 * indicates optimization potential using:
		 *   sp_factor = (nloops / log(nloops + 1)) * (subplan_time / query_time)
		 *
		 * The logarithmic dampening reflects that optimization value doesn't
		 * grow linearly with loops - converting 10K loops to 1 isn't 10× more
		 * valuable than converting 1K loops to 1.
		 */
		foreach_node(SubPlanState, sps, pstate->subPlan)
		{
#if PG_VERSION_NUM >= 190000
			NodeInstrumentation	   *instr = sps->planstate->instrument;
#else
			Instrumentation		   *instr = sps->planstate->instrument;
#endif
			double					subplan_time;
			double					loop_factor;
			double					cost_factor;

			/*
			 * TODO:
			 * As the 5e6d8d2 says: non-correlated suplans might be executed in
			 * parallel. So, we leave it in not totally correct form at the
			 * moment in hope it is not very frequent case and we will have time
			 * to fix it in the near future.
			 */
			Assert(instr != NULL /*&& sps->planstate->worker_instrument == NULL*/);

			InstrEndLoop(instr);

			if (instr->nloops <= 0. || ctx->totaltime <= 0.)
				continue;

			nloops = instr->nloops;
#if PG_VERSION_NUM >= 190000
			subplan_time = INSTR_TIME_GET_MILLISEC(instr->instr.total);
#else
			subplan_time = instr->total * 1000.;
#endif
			/*
			 * Inclusive on purpose, unlike the twa_error weights: the
			 * factor rates the whole SubPlan, its subtree included, as one
			 * candidate for rewriting into a JOIN.
			 */
			relative_time = subplan_time / ctx->totaltime;

			/*
			 * Calculate logarithmically dampened loop factor.
			 * This creates super-linear but sub-quadratic growth.
			 */
			loop_factor = nloops / log(nloops + 1.);

			/*
			 * Final factor is dimensionless: loop_factor × time_ratio
			 * This can be compared across different queries to identify
			 * the most promising optimization candidates.
			 */
			cost_factor = loop_factor * relative_time;

			/*
			 * Track the maximum (worst) SubPlan cost factor.
			 * Higher values indicate subplans that consume significant time
			 * and execute many loops - prime candidates for JOIN conversion.
			 */
			if (cost_factor > ctx->f_worst_splan)
				ctx->f_worst_splan = cost_factor;
		}
	}

	if (!pstate->instrument)
		return false;

	/*
	 * Finish the node before analysis. And only after that we can touch any
	 * instrument fields.
	 */

	InstrEndLoop(pstate->instrument);
	nloops = pstate->instrument->nloops;
	if (ctx->has_timing)
	{
		node_time = node_incl_time(pstate);

		/*
		 * The InitPlans attached to the node were walked as its children, but
		 * their time is inside the node that evaluated them, which may be any
		 * node below.  Take them out here: charge_initplan_time() and
		 * release_initplans() subtract it where it belongs.  Their cost stays:
		 * the planner charges it to the node they are attached to.
		 */
		foreach_node(SubPlanState, sps, pstate->initPlan)
			children_time -= node_incl_time(sps->planstate);
	}
	else
		node_time = 0.0;

	/*
	 * Exclusive weights of the node.  The instrumented time sums all loops
	 * already; the planner's total_cost is per loop, so scale it by the
	 * actual loops: that charges the inner side of a Nested Loop and a
	 * SubPlan for every execution.  The parent's total_cost includes the
	 * planned cost of its children's executions, the actual loops replace the
	 * planned ones in the subtraction.  That is not exact: the Nested Loop
	 * cost counts the inner rescans at their rescan cost, a never executed
	 * child subtracts nothing.  A weight needs no more.  The clamp absorbs
	 * that, timing noise, and the Gather case, where the instrumentation of
	 * a parallel-aware child sums all the processes and may exceed the wall
	 * clock time (and the per-process cost) of its parent.
	 *
	 * Below an early-terminating node the planner expects only the share
	 * row_fraction of the run: interpolate the cost the way it costs a Limit,
	 * so that the child of a Limit doesn't keep the weight of a full run.
	 */
	Assert(pstate->plan->total_cost >= 0.);
	node_cost = nloops * (pstate->plan->startup_cost + row_fraction *
						  (pstate->plan->total_cost - pstate->plan->startup_cost));
	excl_time = Max(node_time - children_time, 0.);
	excl_cost = Max(node_cost - children_cost, 0.);
	/* The node's inclusive values replace those of its children */
	ctx->subtree_time = outer_time + node_time;
	ctx->subtree_cost = outer_cost + node_cost;

	/*
	 * The parameterised scan and rescan factors need buffer usage only, so
	 * evaluate them before the timing-based early exit below.  InitPlans are
	 * charged on every executed node, scan or not, so that a later scan is
	 * not charged an InitPlan that an earlier node evaluated.  Without buffer
	 * usage the expressions are only looked at when there is an InitPlan
	 * whose time may have to be moved.
	 */
	if (nloops > 0.0 &&
		(ctx->has_buffers || (ctx->has_timing && ctx->initplans != NIL)))
	{
		NodeExprRefs refs;
		double		initplan_accesses;

		node_expr_refs(pstate, &refs);
		initplan_accesses = charge_initplans(pstate, &refs, ctx);

		if (ctx->has_buffers)
		{
			reread_node(pstate, ctx, &refs, initplan_accesses);
			rescan_node(pstate, ctx, rescan_base);
		}

		if (ctx->has_timing)
			excl_time -= charge_initplan_time(pstate, &refs, ctx, excl_time);
	}

	if (ctx->has_timing && pstate->initPlan != NIL)
		excl_time = Max(excl_time - release_initplans(pstate, ctx), 0.);

	Assert(excl_time >= 0.);

	if (nloops <= 0.0 || (ctx->has_timing && node_time <= 0.0))
		/*
		 * Skip 'never executed' case or "0-Tuple situation" and the case of
		 * manual switching off of the timing instrumentation
		 */
		return false;

	/*
	 * Calculate the number of rows predicted by the optimiser and really passed
	 * through the node. This simplistic code becomes a bit tricky in the case
	 * of parallel workers.
	 *
	 * Clarification: we take into account tuples that nodes has filtered.
	 * Although EXPLAINed nrows shows number of tuples 'produced', we follow
	 * this logic  because any tuple that came to the node needs some efforts
	 * and resources to be processed. So, according to the idea of detection
	 * potential non-optimal decisions filtered tuples should add into the error
	 * estimation too: we have an evidence on frequent IndexScan non-optimality
	 * because fetched but filtered tuples strike queries' performance.
	 */
	if (pstate->worker_instrument)
	{
		double	wnloops = 0.;
		double	wntuples = 0.;
		double	divisor = pstate->worker_instrument->num_workers;
		double	leader_contribution;
		int i;

		Assert(pstate->worker_instrument->instrument != NULL);

		/* XXX: Copy-pasted from the get_parallel_divisor() */
		if (parallel_leader_participation)
		{
			leader_contribution = 1.0 - (0.3 * divisor);
			if (leader_contribution > 0)
				divisor += leader_contribution;
		}

		plan_rows = pstate->plan->plan_rows * divisor;

		/*
		 * Clarification for the Claude:
		 * This is a little tricky part of the code.
		 * The pstate's instrument contains aggregated data and
		 * worker_instrument contains per-worker data. Calculation of
		 * how much tuples were actually processed per loop is not trivial here.
		 * Imagine skewed case when each worker executed different number of
		 * loops and processed different number of tuples. Let's say:
		 * Worker 1: nloops = 1, ntuples = 2
		 * Worker 2: nloops = 10, ntuples = 50
		 * Using averaged value we have: 52/11 = 4.7
		 * But actually worker 1 processed 2 tuples per loop and worker 2 - five
		 * So, they processed 2+5 = 7 tuples per loop.
		 */
		for (i = 0; i < pstate->worker_instrument->num_workers; i++)
		{
#if PG_VERSION_NUM >= 190000
			NodeInstrumentation *instr = &pstate->worker_instrument->instrument[i];
#else
			Instrumentation	    *instr = &pstate->worker_instrument->instrument[i];
#endif
			if (instr->nloops <= 0.0)
			{
				/*
				 * Worker could start but not to process any tuples just because
				 * of laziness. Skip such a node.
				 */

				/*
				 * In development, check that we live in the space of correct
				 * assumptions
				 */
				Assert(instr->ntuples <= 0.);

				continue;
			}

			/*
			 * In leaf nodes we should get into account filtered tuples
			 *
			 * NOTE:
			 * We don't consider filtered tuples in non-leaf nodes.
			 * The planner's prediction for filtered tuples comes from the nrows
			 * values of incoming and outgoing tuples.
			 * The extension mature enough including separate leaf and join
			 * filtering factors in the final report. So, we may detect fetching
			 * inefficiencies in leaf nodes using that factor and let our error
			 * to reflect prediction mismatches only.
			 * Do not remove this code entirely for a while for the info and
			 * possibly quick switch in the future.
			 */
#if 0
			if (tmp_counter == ctx->counter)
				wntuples += instr->nfiltered1 + instr->nfiltered2 +
																instr->ntuples2;
#endif

			/* NOTE: nloops == 0 are filtered before */
			wntuples += instr->ntuples;
			wnloops += instr->nloops;
			real_rows += instr->ntuples / instr->nloops;
		}

		Assert(nloops >= wnloops);

		/* Calculate the portion of work done by the main process */
		if (nloops - wnloops > 0.0)
		{
			double	ntuples = pstate->instrument->ntuples;

			/* In leaf nodes we should take into account filtered tuples */
#if 0 /* Mostly for the info and possibly quick switch in the future */
			if (tmp_counter == ctx->counter)
				ntuples += (pstate->instrument->nfiltered1 +
												pstate->instrument->nfiltered2 +
												pstate->instrument->ntuples2);
#endif
			Assert(ntuples >= wntuples);
			real_rows += (ntuples - wntuples) / (nloops - wnloops);
		}
	}
	else
	{
		plan_rows = pstate->plan->plan_rows;
		real_rows = pstate->instrument->ntuples / nloops;

		/* In leaf nodes we should take into account filtered tuples */
#if 0 /* Mostly for the info and possibly quick switch in the future */
		if (tmp_counter == ctx->counter)
			real_rows += (pstate->instrument->nfiltered1 +
									pstate->instrument->nfiltered2 +
									pstate->instrument->ntuples2) / nloops;
#endif
	}

	/*
	 * plan_rows is the estimate of a full run; an early-terminating ancestor
	 * takes only its share of it, see child_row_fraction().
	 */
	plan_rows = clamp_row_est(plan_rows * row_fraction);

	/*
	 * For parameterised subplans it is typical when real_rows less than 1.
	 * If all rows were filtered, assume there were only 1 tuple across all the
	 * loops. It shouldn't be huge overestimation unless single iteration of
	 * this subtree costs a lot.
	 */
	if (real_rows <= 0.0)
		real_rows = 1. / pstate->instrument->nloops;

	/* Don't afraid overflow here because plan_rows forced to be >= 1 */
	node_error = fabs(log(real_rows / plan_rows));
	ctx->avg_error += node_error;
	ctx->rms_error += node_error * node_error;
#ifdef USE_ASSERT_CHECKING
	ctx->min_error = Min(ctx->min_error, node_error);
	ctx->max_error = Max(ctx->max_error, node_error);
#endif

	/*
	 * Weighted means: accumulate the numerators and the sums of the weights,
	 * plan_error() divides one by the other.  The exclusive weights, unlike
	 * inclusive ones, don't make every ancestor of an expensive node
	 * expensive too, and a cheap root, e.g. a Limit over a Seq Scan, doesn't
	 * inflate the weights of its subtree.
	 */
	if (ctx->has_timing)
	{
		ctx->twa_error += node_error * excl_time;
		ctx->twa_weight += excl_time;
	}
	ctx->wca_error += node_error * excl_cost;
	ctx->wca_weight += excl_cost;

	/*
	 * Track maximum filtered rows for JOIN nodes.
	 * JOIN nodes filter rows that don't match join conditions, and tracking
	 * the maximum across all JOINs helps identify queries with inefficient
	 * join strategies or missing indexes.
	 * Divide by nloops to get per-loop average, as with other metrics.
	 *
	 * The factor is weighted by the node's exclusive time share to prioritize
	 * nodes that consume significant query execution time. A high ratio of
	 * filtered/produced rows matters more when the node is expensive.
	 * Normalizing by real_rows gives us the relative overhead: how many rows
	 * we filter per row we produce. Thus, jf_factor represents the
	 * time-weighted filtering overhead, helping identify JOINs where excessive
	 * filtering significantly impacts overall query performance.
	 *
	 * The share is excl_time / twa_weight, but the sum is known only after
	 * the walk: keep the maximum of ratio * excl_time, plan_error() divides
	 * it.  A maximum commutes with a positive scale factor.
	 */
	if (IsA(pstate->plan, NestLoop) ||
		IsA(pstate->plan, HashJoin) ||
		IsA(pstate->plan, MergeJoin))
	{
		ctx->njoins++;

		/* The factor is time-weighted: meaningless without per-node timing */
		if (ctx->has_timing)
		{
			double jf_factor = ((pstate->instrument->nfiltered1 +
									 pstate->instrument->nfiltered2) / nloops);

			if (jf_factor > 0.)
				jf_factor *= excl_time / real_rows;

			if (jf_factor > ctx->f_join_filter)
				ctx->f_join_filter = jf_factor;
		}
	}

	/*
	 * Track maximum nfiltered1 for leaf nodes.
	 * Leaf nodes are scan nodes that directly access data sources.
	 * High nfiltered1 values indicate many rows were fetched but filtered out,
	 * suggesting potential for better indexes or more selective predicates.
	 * Divide by nloops to get per-loop average, as with other metrics.
	 *
	 * Similar to jf_factor, we weight by the exclusive time share (divided
	 * out in plan_error() as well) to emphasize leaf nodes
	 * where filtering overhead consumes substantial query time. Fetching 1000
	 * rows but using only 10 is problematic, but only actionable if this node
	 * takes significant time. Normalizing by real_rows gives the filtering
	 * ratio (filtered/produced), and multiplying by the time share yields a
	 * time-weighted filtering cost. This helps surface scans that would benefit
	 * most from better indexing or predicate pushdown.
	 */
	if (tmp_counter == ctx->counter && ctx->has_timing)
	{
		double	sf_factor = (pstate->instrument->nfiltered1 / nloops);

		if (sf_factor > 0.)
			sf_factor *= excl_time / real_rows;

		if (sf_factor > ctx->f_scan_filter)
			ctx->f_scan_filter = sf_factor;
	}

	ctx->nnodes++;
	return false;
}

/*
 * Assess planning quality.
 *
 * Compare execution state and the plan. Passing through the each node, compute
 * different types of relative error and save them in the context. Return
 * the estimated error that is proved as helpful in many cases.
 */
double
plan_error(QueryDesc *queryDesc, PlanEstimatorContext *ctx)
{
	PlanState  *pstate = queryDesc->planstate;

	/*
	 * Per-node timing is only collected at effort >= timing; the query-level
	 * instrumentation (totaltime, buffer usage) is always present.
	 */
	ctx->has_timing = (queryDesc->instrument_options & INSTRUMENT_TIMER) != 0;
	ctx->has_buffers = (queryDesc->instrument_options & INSTRUMENT_BUFFERS) != 0;

	/* Defined (>= 0) from the first parameterised scan with known relpages */
	ctx->f_reread = -1.;
	ctx->fixed_params = NULL;
	ctx->initplans = NIL;

	/* Defined (>= 0) from the first non-parameterised scan rescanned */
	ctx->f_rescan = -1.;
	ctx->rescan_base = 1.;
	ctx->boundary_roots = NIL;

	ctx->fraction_parent = NULL;
	ctx->parent_fraction = 1.;

	ctx->avg_error = 0.;
	ctx->rms_error = 0.;
	ctx->twa_error = 0.;
	ctx->wca_error = 0.;
#if PG_VERSION_NUM >= 190000
	ctx->totaltime = INSTR_TIME_GET_MILLISEC(queryDesc->query_instr->total);
#else
	ctx->totaltime = queryDesc->totaltime->total * 1000.;
#endif

	/*
	 * Guard for development and production cases
	 */
	Assert(ctx->totaltime > 0.);
	if (ctx->totaltime <= 0.0)
		return -1.0;

	ctx->subtree_time = ctx->subtree_cost = 0.;
	ctx->twa_weight = ctx->wca_weight = 0.;
#ifdef USE_ASSERT_CHECKING
	ctx->min_error = HUGE_VAL;
	ctx->max_error = 0.;
#endif
	ctx->nnodes = 0;
	ctx->counter = 0;
	ctx->njoins = 0;

	/*
	 * Collect buffer usage statistics from this execution (summarise permanent,
	 * local and temp tables blocks types).
	 * For the sake of optimisation preciseness we don't differ blocks found in
	 * memory and fetched from the disk - the optimiser doesn't predict that.
	 */
#if PG_VERSION_NUM >= 190000
	ctx->blks_accessed = queryDesc->query_instr->bufusage.shared_blks_hit +
						 queryDesc->query_instr->bufusage.shared_blks_read +
						 queryDesc->query_instr->bufusage.local_blks_hit +
						 queryDesc->query_instr->bufusage.local_blks_read +
						 queryDesc->query_instr->bufusage.temp_blks_read;
#else
	ctx->blks_accessed = queryDesc->totaltime->bufusage.shared_blks_hit +
						 queryDesc->totaltime->bufusage.shared_blks_read +
						 queryDesc->totaltime->bufusage.local_blks_hit +
						 queryDesc->totaltime->bufusage.local_blks_read +
						 queryDesc->totaltime->bufusage.temp_blks_read;
#endif

	/*
	 * Collect temp blocks written separately to help identify work_mem
	 * issues. Temp blocks written indicate sorts/hash joins spilling to disk,
	 * suggesting insufficient work_mem rather than optimization errors.
	 */
#if PG_VERSION_NUM >= 190000
	ctx->temp_blks = queryDesc->query_instr->bufusage.temp_blks_written;
#else
	ctx->temp_blks = queryDesc->totaltime->bufusage.temp_blks_written;
#endif

	/* Relation pages only (no temp blocks): the denominator of f_reread */
	{
#if PG_VERSION_NUM >= 190000
		BufferUsage *qbuf = &queryDesc->query_instr->bufusage;
#else
		BufferUsage *qbuf = &queryDesc->totaltime->bufusage;
#endif

		ctx->page_accesses = qbuf->shared_blks_hit + qbuf->shared_blks_read +
							 qbuf->local_blks_hit + qbuf->local_blks_read;
	}

	/*
	 * Initialize the time-weighted factors: to their running maxima when
	 * per-node timing is available, to the -1 'not collected' sentinel
	 * otherwise so that store_data() skips them.
	 */
	if (ctx->has_timing)
	{
		ctx->f_join_filter = 0.;
		ctx->f_scan_filter = 0.;
		ctx->f_worst_splan = 0.;
	}
	else
		ctx->f_join_filter = ctx->f_scan_filter = ctx->f_worst_splan = -1.;

	(void) prediction_walker(pstate, (void *) ctx);

	/*
	 * Every walked node's inclusive time is subtracted once: from its parent,
	 * or, for an InitPlan, from its evaluators and its owner.  Without the
	 * clamps at zero the exclusive times would sum to the root's inclusive
	 * time; the clamps only add to the sum.  A smaller sum means that a time
	 * was subtracted twice.
	 */
	Assert(!ctx->has_timing ||
		   ctx->twa_weight >= ctx->subtree_time * (1. - 1e-9) - 1e-9);

	/* Finally, average on the number of nodes */
	if (ctx->nnodes > 0)
	{
		ctx->avg_error /= ctx->nnodes;
		ctx->rms_error = sqrt(ctx->rms_error / ctx->nnodes);

		/*
		 * Weighted means, not divided by the number of nodes: the value stays
		 * within the range of the node errors, on the scale of avg_error,
		 * whatever the plan size.  If all the weights are zero there is
		 * nothing to average with.  The time-weighted filter factors get the
		 * deferred division by the sum of exclusive times here as well.
		 */
		if (ctx->has_timing && ctx->twa_weight > 0.)
		{
			ctx->twa_error /= ctx->twa_weight;
			ctx->f_join_filter /= ctx->twa_weight;
			ctx->f_scan_filter /= ctx->twa_weight;
		}
		else
			/* not collected at this effort level, or no time to weigh by */
			ctx->twa_error = ctx->f_join_filter = ctx->f_scan_filter = -1.;

		if (ctx->wca_weight > 0.)
			ctx->wca_error /= ctx->wca_weight;
		else
			ctx->wca_error = -1.;

		/*
		 * A weighted mean can't leave the range of the node errors.  Allow
		 * for the rounding of the sums.
		 */
		Assert(ctx->twa_error == -1. ||
			   (ctx->twa_error >= ctx->min_error * (1. - 1e-9) &&
				ctx->twa_error <= ctx->max_error * (1. + 1e-9)));
		Assert(ctx->wca_error == -1. ||
			   (ctx->wca_error >= ctx->min_error * (1. - 1e-9) &&
				ctx->wca_error <= ctx->max_error * (1. + 1e-9)));
	}
	else
		/* No nodes considered - no estimation can be made. */
		ctx->avg_error = ctx->rms_error = ctx->twa_error = ctx->wca_error = -1.;

	return ctx->avg_error;
}
