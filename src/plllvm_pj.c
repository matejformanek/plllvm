/*-------------------------------------------------------------------------
 *
 * plllvm_pj.c
 *
 *			  the call handler of LANGUAGE plpgsql_jit
 *
 * by Matěj Formánek 2026
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) The side entry of each function lives in our own hash table, because
 *    fn_extra belongs to PL/pgSQL: plpgsql_call_handler reads it back as a
 *    PLpgSQL_function.
 *
 * 2) funccache reuses the PLpgSQL_function of a replaced function in place,
 *    so the pointer alone does not identify an entry.  A reset callback on
 *    fn_cxt, which PL/pgSQL deletes when the function goes stale and only
 *    with no call running, marks the entry stale; the next lookup of that
 *    pointer starts a new one.
 *
 * 3) A declined function is sent back to PL/pgSQL by a route, found from
 *    the call by (function, collation, trigger) without a catalog lookup.  A
 *    route is a hint with an always-correct miss path: it is used only for
 *    the instance PL/pgSQL runs for this call, only while no PROCOID
 *    invalidation has come since it was made, and only while no compiled
 *    frame of the instance runs (the interpreter marks what those frames
 *    are evaluating).
 *
 * The rest is in docs/architecture.md.
 *
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_proc.h"
#include "commands/trigger.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "plpgsql.h"
#include "port/pg_bitutils.h"
#include "portability/instr_time.h"
#include "storage/proc.h"
#include "utils/acl.h"
#include "utils/datum.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/memutils.h"
#include "utils/syscache.h"

#include "plllvm.h"
#include "plllvm_pj.h"

/* invalidations of what EXECUTE depends on; see execute_allowed() */
static uint64 exec_epoch = 0;

/* of the compiled calls, for the levels of boxed expressions */
static uint64 call_serial = 0;

/* of PROCOID invalidations; a route is valid within one value */
static uint64 proc_epoch = 1;

/* compiled frames running in this backend, of any function */
static int	pj_frames_running = 0;

/*
 * The oracle, for builds with assertions: the suites that use it run on one.
 * Elsewhere the hot path does not test the GUC.
 */
#ifdef USE_ASSERT_CHECKING
#define PJ_ORACLE	unlikely(plllvm_debug_inject == PLLLVM_INJECT_PJ_VERIFY_ROUTE)
#else
#define PJ_ORACLE	false
#endif

/* guard misses before a function is declined as thrashing */
#define PJ_MAX_MISSES		8
/* compiled calls after which the misses are forgotten */
#define PJ_MISS_FORGET		1000

typedef PLpgSQL_function *(*plpgsql_compile_t) (FunctionCallInfo fcinfo,
												bool forValidator);
typedef Datum (*plpgsql_call_handler_t) (PG_FUNCTION_ARGS);
typedef const char *(*plpgsql_stmt_typename_t) (PLpgSQL_stmt *stmt);
typedef int (*plpgsql_recognize_err_condition_t) (const char *condname,
												  bool allow_sqlstate);
typedef PLpgSQL_type *(*plpgsql_build_datatype_t) (Oid typeOid, int32 typmod,
												   Oid collation,
												   TypeName *origtypname);

StaticAssertVariableIsOfType(&plpgsql_compile, plpgsql_compile_t);
StaticAssertVariableIsOfType(&plpgsql_stmt_typename, plpgsql_stmt_typename_t);
StaticAssertVariableIsOfType(&plpgsql_recognize_err_condition,
							 plpgsql_recognize_err_condition_t);
StaticAssertVariableIsOfType(&plpgsql_build_datatype,
							 plpgsql_build_datatype_t);

typedef enum PjState
{
	PJ_NEW,						/* compiled by PL/pgSQL, not called yet */
	PJ_SEEN,					/* called once, expressions planned */
	PJ_COMPILED,				/* has a harvest */
	PJ_DECLINED					/* runs in PL/pgSQL for good */
} PjState;

/* what an event of a trigger function decides, kept per event */
typedef struct PjEventFold
{
	struct PjEventFold *next;
	uint32		event;
	PjFold		fold;
} PjEventFold;

typedef struct PjEntry
{
	PLpgSQL_function *func;		/* hash key */
	int64		calls;			/* next to func: a route hit reads both */
	PjCtx	   *top;			/* innermost compiled frame */
	bool		stale;			/* true, when fn_cxt is gone */
	PjState		state;
	const char *reason;			/* when declined */
	const char *last_path;
	char	   *declined_path;	/* "declined:" and the reason */
	Oid			fn_oid;
	Oid			collation;
	char	   *signature;		/* in fn_cxt */
	int64		compiled_calls;
	int64		deopts;
	int64		guard_misses;
	int64		translations;
	PjHarvest  *harvest;
	int			frames;			/* compiled calls running */
	bool		waiting;		/* see translate_guarded() */
	bool		per_argtypes;	/* funccache has a struct per argument types,
								 * so a route proves the struct only through
								 * fn_extra */
	bool		retry;			/* translate again after this call, whose
								 * statements the interpreter plans */
	int			misses;			/* guard misses since the last reset */
	int64		since_translation;	/* compiled calls since the last
									 * translation */
	int			deopt_expr;		/* expression of the last deopt, or -1 */
	bool		no_restart;		/* see PjCtx */
	TransactionId fn_xmin;		/* only for an Assert */
	ItemPointerData fn_tid;
	PjEventFold *folds;			/* in fn_cxt, see entry_fold() */
} PjEntry;

typedef enum PjMay
{
	PJ_MAY,
	PJ_MAY_NOT,					/* a frame runs, or no subtransaction is
								 * possible */
	PJ_MAY_CAPPED
} PjMay;

/* what the error callback reads */
typedef struct PjErrArg
{
	PLpgSQL_function *func;
	PjHarvest  *harvest;
	PjCtx	   *ctx;
} PjErrArg;

/* where a call of a declined function is sent, see note 3 */
typedef struct PjRouteKey
{
	Oid			fn_oid;
	Oid			collation;
	Oid			trigger;		/* of a DML trigger call, else 0 */
} PjRouteKey;

typedef struct PjRoute
{
	PjRouteKey	key;
	char		status;
	bool		fresh;			/* made from a call with no fn_extra */
	uint64		epoch;			/* proc_epoch when made */
	PjEntry    *e;
} PjRoute;

/*
 * One multiply (by 2^32 over the golden ratio, Fibonacci hashing), as the
 * lookup is on the path of every call.  simplehash takes the low bits, so the
 * high ones are folded into them.  Collation and trigger are XORed, so (c, t)
 * and (c ^ t, 0) collide: that costs a probe, never a wrong route.
 */
static inline uint32
route_hash_key(PjRouteKey key)
{
	uint32		h;

	h = (key.fn_oid ^ pg_rotate_left32(key.collation ^ key.trigger, 16)) *
		0x9E3779B1U;
	return h ^ (h >> 15);
}

static inline bool
route_equal_key(PjRouteKey a, PjRouteKey b)
{
	return a.fn_oid == b.fn_oid && a.collation == b.collation &&
		a.trigger == b.trigger;
}

/* simplehash, not dynahash: the lookup is on the path of every call */
#define SH_PREFIX		route
#define SH_ELEMENT_TYPE	PjRoute
#define SH_KEY_TYPE		PjRouteKey
#define SH_KEY			key
#define SH_HASH_KEY(tb, key)	route_hash_key(key)
#define SH_EQUAL(tb, a, b)		route_equal_key(a, b)
#define SH_SCOPE		static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

plllvm_pj_counters plllvm_pj_count;

static HTAB *entries = NULL;
static route_hash *routes = NULL;

/*
 * A copy of the route of the last hit, as a loop mostly calls one declined
 * function.  Not a pointer: simplehash moves its elements.  Epoch 0 matches
 * nothing (proc_epoch starts at 1).
 */
static PjRoute last_route;
static MemoryContext pj_cxt = NULL;
static plpgsql_compile_t compile_p = NULL;
static plpgsql_call_handler_t call_handler_p = NULL;
static plpgsql_stmt_typename_t stmt_typename_p = NULL;
static plpgsql_recognize_err_condition_t err_condition_p = NULL;
static plpgsql_build_datatype_t build_datatype_p = NULL;

PG_FUNCTION_INFO_V1(plllvm_pj_call_handler);

static void load_plpgsql(void);
static pg_noinline Datum slow(FunctionCallInfo fcinfo);
static inline Datum plain(FunctionCallInfo fcinfo);
static pg_noinline Datum plain_frames(FunctionCallInfo fcinfo);
static pg_noinline void plain_verify(FunctionCallInfo fcinfo);
static pg_noinline void route_verify(FunctionCallInfo fcinfo, PjEntry *e);
static inline PjRouteKey route_key(FunctionCallInfo fcinfo);
static void route_fill(PLpgSQL_function *func, PjEntry *e, bool fresh);
static bool decline_static(PLpgSQL_function *func, PjEntry *e);
static bool decline_trigger(FunctionCallInfo fcinfo, PjEntry *e);
static const PjFold *entry_fold(PjEntry *e, TriggerData *td);
static PjEntry *entry_get(PLpgSQL_function *func);
static void entry_reset_callback(void *arg);
static Datum fall_back(FunctionCallInfo fcinfo, PjEntry *e, const char *path);
static Datum fall_back_retry(FunctionCallInfo fcinfo, PjEntry *e,
							 const char *path);
static PjMay may_translate(PLpgSQL_function *func, PjEntry *e,
						   bool replacing);
static bool seen_step(PLpgSQL_function *func, PjEntry *e, TriggerData *td);
static bool translate_guarded(PLpgSQL_function *func, PjEntry *e,
							  PjScope *scope, TriggerData *td);
static bool variant_guarded(PLpgSQL_function *func, PjEntry *e,
							TriggerData *td);
static Datum run_compiled(PLpgSQL_function *func, FunctionCallInfo fcinfo,
						  PjEntry *e);
static Datum wait_step(PLpgSQL_function *func, FunctionCallInfo fcinfo,
					   PjEntry *e);
static Datum run(PLpgSQL_function *func, FunctionCallInfo fcinfo, PjEntry *e,
				 PjVariant *v);
static void activation_end(PLpgSQL_function *func, PjEntry *e,
						   MemoryContext entry_cxt);
static void exec_error_callback(void *arg);
static bool execute_allowed(PjEntry *e);
static void pj_mark(PLpgSQL_expr *expr, LocalTransactionId lxid);
static void pj_mark_busy(PjEntry *e);
static inline Datum interp(FunctionCallInfo fcinfo, PjEntry *e);
static pg_noinline Datum interp_marked(FunctionCallInfo fcinfo, PjEntry *e);
static void pj_mark_running(PjCtx *ctx);
static PLpgSQL_expr *pj_frame_expr(PjCtx *ctx);
static bool pj_outer_runs(PjCtx *ctx, PLpgSQL_expr *expr);
static bool pj_any_in_use(PjEntry *e);
static PjVariant *variant_find(PjHarvest *h, uint32 event);
static void decline(PjEntry *e, const char *reason);
static void decline_idle(PjEntry *e, const char *reason);
static void release_harvest(PjEntry *e);
static void pj_init(void);
static void exec_inval_callback(Datum arg, int cacheid, uint32 hashvalue);

/*
 * May calls of the entry go to PL/pgSQL on a route?  Anything else changes
 * what the entry is, and a frame running needs interp()'s marks.
 */
static inline bool
routable(PjEntry *e)
{
	return e->state == PJ_DECLINED && !e->stale && e->top == NULL;
}

/* the TriggerData of a call, or NULL */
static inline TriggerData *
trigger_data(FunctionCallInfo fcinfo)
{
	return CALLED_AS_TRIGGER(fcinfo) ? (TriggerData *) fcinfo->context : NULL;
}

/*
 * What a variant of a trigger function is made for: the timing and the level
 * and the operation of the event.  TG_OP, TG_WHEN and TG_LEVEL are constants
 * of it, so that the arms of a function that branches on them can be told
 * that no call of the variant will take.
 */
static inline uint32
trigger_event(TriggerData *td)
{
	return td == NULL ? 0 :
		td->tg_event & (TRIGGER_EVENT_OPMASK | TRIGGER_EVENT_ROW |
						TRIGGER_EVENT_TIMINGMASK);
}

Datum
plllvm_pj_call_handler(PG_FUNCTION_ARGS)
{
	PjRoute    *r;
	PjRouteKey	key;

	if (unlikely(call_handler_p == NULL))
		load_plpgsql();

	if (!plllvm_plpgsql_jit)
	{
		plllvm_pj_count.calls++;
		return plain(fcinfo);
	}

	/*
	 * A declined function skips our own plpgsql_compile(), which costs a
	 * pg_proc lookup.  fn_extra is only compared here, never followed: it may
	 * be a function that has been freed since.  PL/pgSQL runs the function in
	 * fn_extra if it is still valid, and else looks for the one funccache
	 * holds for the key (cached_function_compile), so the route is taken only
	 * when the function is in fn_extra, or there is none and the route was
	 * made from a call with none.
	 *
	 * The route is asked before the foreign plugin: a routed call goes to
	 * plpgsql_call_handler(), as it would with a plugin, whose callbacks run
	 * in there.
	 */
	Assert(routes != NULL);
	key = route_key(fcinfo);
	if (last_route.epoch == proc_epoch && route_equal_key(key, last_route.key))
		r = &last_route;
	else
	{
		r = route_lookup(routes, key);
		if (r != NULL && r->epoch == proc_epoch)
			last_route = *r;
	}
	if (r != NULL && r->epoch == proc_epoch)
	{
		PjEntry    *e = r->e;
		void	   *x = fcinfo->flinfo->fn_extra;

		if (x == e->func || (x == NULL && r->fresh))
		{
			/* the epoch and route_fill() cover these: docs/mutation-tests.md */
			Assert(routable(e));
			Assert(x != NULL || e->func->cfunc.fn_hashkey != NULL);
			if (PJ_ORACLE)
				route_verify(fcinfo, e);

			/* the other counters get it in plllvm_pj_read_counters() */
			plllvm_pj_count.routed++;
			e->calls++;
			return call_handler_p(fcinfo);
		}
	}

	plllvm_pj_count.calls++;
	if (plllvm_plpgsql_foreign_plugin())
	{
		plllvm_pj_count.plugin_fallbacks++;
		return plain(fcinfo);
	}

	return slow(fcinfo);
}

/*
 * The counters as plllvm_pj_stats() shows them.  A routed call is counted in
 * "routed" alone, to write one counter on its path; it is one of "calls",
 * "interpreted_calls" and "declines" too.
 */
void
plllvm_pj_read_counters(plllvm_pj_counters *c)
{
	*c = plllvm_pj_count;
	c->calls += c->routed;
	c->interpreted_calls += c->routed;
	c->declines += c->routed;
}

/*
 * The call that no route covers: PL/pgSQL's compile finds the function, and
 * a declined one gets a route for the next call.
 */
static pg_noinline Datum
slow(FunctionCallInfo fcinfo)
{
	PLpgSQL_function *func;
	PjEntry    *e;

	bool		fresh = fcinfo->flinfo->fn_extra == NULL;

	check_stack_depth();
	func = compile_p(fcinfo, false);
	e = entry_get(func);

	switch (e->state)
	{
		case PJ_NEW:
			if (decline_static(func, e) || decline_trigger(fcinfo, e))
			{
				plllvm_pj_count.declines++;
				route_fill(func, e, fresh);
				return fall_back(fcinfo, e, e->declined_path);
			}
			e->state = PJ_SEEN;
			return fall_back(fcinfo, e, "interpreted:first call");
		case PJ_DECLINED:
			plllvm_pj_count.declines++;
			route_fill(func, e, fresh);
			return fall_back(fcinfo, e, e->declined_path);
		case PJ_SEEN:
			if (!seen_step(func, e, trigger_data(fcinfo)))
				return fall_back_retry(fcinfo, e, e->last_path);
			break;
		case PJ_COMPILED:
			break;
	}

	return run_compiled(func, fcinfo, e);
}

/*
 * PL/pgSQL, for a call that the function's own handler does not look at: the
 * switch is off, or another plugin is installed and the function has no route.
 * A compiled frame of the function may be running, though, and then its
 * expressions are marked as for any other call from inside it.
 */
static inline Datum
plain(FunctionCallInfo fcinfo)
{
	plllvm_pj_count.interpreted_calls++;
	if (unlikely(pj_frames_running > 0))
		return plain_frames(fcinfo);
	if (PJ_ORACLE)
		plain_verify(fcinfo);

	return call_handler_p(fcinfo);
}

static pg_noinline Datum
plain_frames(FunctionCallInfo fcinfo)
{
	PLpgSQL_function *func;

	check_stack_depth();
	func = compile_p(fcinfo, false);
	return interp(fcinfo, entry_get(func));
}

/*
 * The oracle of plain(): the function has no frame when plain() skips
 * interp().  The compile leaves fn_extra as it was, so that the call site
 * goes on to test the same arm.
 */
static pg_noinline void
plain_verify(FunctionCallInfo fcinfo)
{
	void	   *saved = fcinfo->flinfo->fn_extra;
	PLpgSQL_function *func = compile_p(fcinfo, false);
	bool		framed = entry_get(func)->top != NULL;

	fcinfo->flinfo->fn_extra = saved;
	if (framed)
		elog(ERROR, "plpgsql_jit: an interpreted call skipped the frames of its function");
}

/* the oracle of a route: PL/pgSQL's own compile must find the entry e */
static pg_noinline void
route_verify(FunctionCallInfo fcinfo, PjEntry *e)
{
	void	   *saved = fcinfo->flinfo->fn_extra;
	PLpgSQL_function *func = compile_p(fcinfo, false);
	PjEntry    *got = entry_get(func);

	fcinfo->flinfo->fn_extra = saved;
	/* not routable(): what is checked must not be what checks it */
	if (got != e || got->state != PJ_DECLINED || got->stale || got->top != NULL)
		elog(ERROR, "plpgsql_jit: a route led to another function than the one called");
}

static inline PjRouteKey
route_key(FunctionCallInfo fcinfo)
{
	PjRouteKey	key;

	key.fn_oid = fcinfo->flinfo->fn_oid;
	key.collation = fcinfo->fncollation;
	key.trigger = CALLED_AS_TRIGGER(fcinfo) ?
		((TriggerData *) fcinfo->context)->tg_trigger->tgoid : InvalidOid;
	return key;
}

/*
 * Route the next calls of a declined function to PL/pgSQL, under the key its
 * struct has in funccache.  Not one that funccache has dropped (it clears
 * fn_hashkey) or that has a frame running.  A call with no fn_extra gets the
 * struct funccache holds for the key, and only a route made from such a call
 * may serve one (fresh; never where funccache has a struct per argument
 * types): a struct that funccache rebuilt in place while an older call site
 * kept it can show a key that the hash holds another struct for.  Every entry
 * built (entry_get) or dropped (entry_reset_callback) moves proc_epoch, and a
 * struct that may run a frame of ours has an entry, so a route is older than
 * any rebuild of the struct it names.  Where several structs share the key
 * (per_argtypes), the route names the last one filled, and a call of another
 * one misses and fills it again.
 */
static void
route_fill(PLpgSQL_function *func, PjEntry *e, bool fresh)
{
	CachedFunctionHashKey *hk = func->cfunc.fn_hashkey;
	PjRouteKey	key;
	PjRoute    *r;
	bool		found;

	if (!routable(e) || hk == NULL)
		return;

	key.fn_oid = hk->funcOid;
	key.collation = hk->inputCollation;
	key.trigger = hk->trigOid;
	/* a refill in one epoch may change e or fresh of a key */
	last_route.epoch = 0;
	r = route_insert(routes, key, &found);
	r->epoch = proc_epoch;
	r->fresh = fresh && !e->per_argtypes;
	r->e = e;
}

/*
 * Decline at the first call a function that its parse tree puts out of scope
 * (what the settings it was compiled under left in the tree included).  No
 * plan changes that, so the second call need not tell.
 */
static bool
decline_static(PLpgSQL_function *func, PjEntry *e)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	MemoryContext tmp = AllocSetContextCreate(oldcxt,
											  "plllvm - pj static reason",
											  ALLOCSET_SMALL_SIZES);
	PjScope		scope;

	MemoryContextSwitchTo(tmp);
	plllvm_pj_scope(func, &scope);
	MemoryContextSwitchTo(oldcxt);

	if (scope.reason != NULL)
		decline_idle(e, scope.reason);
	MemoryContextDelete(tmp);

	return scope.reason != NULL;
}

/*
 * Decline at the first call a trigger that the definition puts out of scope:
 * what the trigger is, not what the function is
 */
static bool
decline_trigger(FunctionCallInfo fcinfo, PjEntry *e)
{
	const char *reason;

	if (!CALLED_AS_TRIGGER(fcinfo))
		return false;
	reason = plllvm_pj_trig_reason(((TriggerData *) fcinfo->context)->tg_trigger);
	if (reason == NULL)
		return false;
	decline_idle(e, psprintf("trigger:%s", reason));
	return true;
}

/*
 * plpgsql_compile() left the function in fn_extra, so the compile in
 * plpgsql_call_handler() finds it at once
 */
static Datum
fall_back(FunctionCallInfo fcinfo, PjEntry *e, const char *path)
{
	plllvm_pj_count.interpreted_calls++;
	e->calls++;
	e->last_path = path;

	return interp(fcinfo, e);
}

/*
 * A function whose tables are truncated and analysed before each call finds the
 * plans of its SQL statements stale at every call start, and only the
 * interpreter, which plans them again as it runs, makes them valid.  So such a
 * call is translated after the interpreter has run it, when the plans are
 * valid, instead of at the next start, when they are not.  The flag is read
 * before the call: a nested call of the function overwrites it (seen_step()
 * clears it for an entry that is busy).  The call may have replaced the
 * function (funccache then reuses the same struct, and entry_get() resets the
 * entry to NEW), which is then left alone, as is one the call declined.
 */
static Datum
fall_back_retry(FunctionCallInfo fcinfo, PjEntry *e, const char *path)
{
	bool		retry = e->retry;
	Datum		result;

	e->retry = false;
	result = fall_back(fcinfo, e, path);

	if (retry)
	{
		bool		isnull = fcinfo->isnull;
		PLpgSQL_function *func = compile_p(fcinfo, false);

		if (entry_get(func) == e &&
			(e->state == PJ_SEEN || e->state == PJ_COMPILED))
		{
			e->state = PJ_SEEN;
			seen_step(func, e, trigger_data(fcinfo));
		}
		fcinfo->isnull = isnull;
	}

	return result;
}

static void
load_plpgsql(void)
{
	const char *lib = "$libdir/plpgsql";

	if (call_handler_p != NULL)
		return;

	/*
	 * Before the first call into PL/pgSQL: it writes its helper pointers into
	 * the slot owner, which compiled code needs, and the foreign plugin test
	 * reads the slot.
	 */
	plllvm_plpgsql_take();

	/* the handler reads the route table without a test */
	if (entries == NULL)
		pj_init();

	compile_p = (plpgsql_compile_t)
		load_external_function(lib, "plpgsql_compile", true, NULL);
	stmt_typename_p = (plpgsql_stmt_typename_t)
		load_external_function(lib, "plpgsql_stmt_typename", true, NULL);
	err_condition_p = (plpgsql_recognize_err_condition_t)
		load_external_function(lib, "plpgsql_recognize_err_condition", true,
							   NULL);
	build_datatype_p = (plpgsql_build_datatype_t)
		load_external_function(lib, "plpgsql_build_datatype", true, NULL);
	call_handler_p = (plpgsql_call_handler_t)
		load_external_function(lib, "plpgsql_call_handler", true, NULL);
}

const char *
plllvm_pj_stmt_typename(void *stmt)
{
	return stmt_typename_p((PLpgSQL_stmt *) stmt);
}

/* the type of a value, as PL/pgSQL builds it for a variable */
PLpgSQL_type *
plllvm_pj_build_datatype(Oid typid, int32 typmod, Oid collation)
{
	return build_datatype_p(typid, typmod, collation, NULL);
}

/* the SQLSTATE of a condition name or of a SQLSTATE literal, as RAISE does */
int
plllvm_pj_err_condition(const char *condname)
{
	return err_condition_p(condname, true);
}

/*
 * Both tables are published together at the end: an error from the second
 * one leaves both unset, and the next call starts again.
 */
static void
pj_init(void)
{
	HASHCTL		ctl = {0};
	HTAB	   *e;
	route_hash *r;

	Assert(entries == NULL && routes == NULL);

	if (pj_cxt == NULL)
		pj_cxt = AllocSetContextCreate(TopMemoryContext,
									   "plllvm - pj entries context",
									   ALLOCSET_DEFAULT_SIZES);
	else
		MemoryContextReset(pj_cxt);
	ctl.keysize = sizeof(PLpgSQL_function *);
	ctl.entrysize = sizeof(PjEntry);
	ctl.hcxt = pj_cxt;
	e = hash_create("plllvm plpgsql_jit entries", 64, &ctl,
					HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	r = route_create(pj_cxt, 64, NULL);

	CacheRegisterSyscacheCallback(PROCOID, exec_inval_callback, (Datum) 0);
	CacheRegisterSyscacheCallback(AUTHMEMROLEMEM, exec_inval_callback,
								  (Datum) 0);
	CacheRegisterSyscacheCallback(AUTHOID, exec_inval_callback, (Datum) 0);
	CacheRegisterSyscacheCallback(DATABASEOID, exec_inval_callback, (Datum) 0);
	entries = e;
	routes = r;
}

static void
exec_inval_callback(Datum arg, int cacheid, uint32 hashvalue)
{
	exec_epoch++;
	if (cacheid == PROCOID)
		proc_epoch++;
}

/*
 * The entry of func, a new one if there is none or its function went stale
 */
static PjEntry *
entry_get(PLpgSQL_function *func)
{
	PjEntry    *e;
	bool		found;
	MemoryContextCallback *cb;

	if (entries == NULL)
		pj_init();

	e = hash_search(entries, &func, HASH_ENTER, &found);
	if (found && !e->stale)
	{
		Assert(e->fn_xmin == func->cfunc.fn_xmin &&
			   ItemPointerEquals(&e->fn_tid, &func->cfunc.fn_tid));
		return e;
	}

	/* a stale entry has no frames: fn_cxt goes only at use_count == 0 */
	if (found)
		release_harvest(e);

	memset(e, 0, sizeof(PjEntry));
	e->stale = true;			/* until it is complete and has its callback */

	/*
	 * An entry is built when PL/pgSQL has built or rebuilt a function: it may
	 * be one that funccache rebuilt in place, which runs no callback of ours,
	 * so that a route made before may name it by a key it no longer has.
	 */
	proc_epoch++;

	e->func = func;
	e->state = PJ_NEW;
	e->deopt_expr = -1;
	e->fn_oid = func->fn_oid;
	e->collation = func->fn_input_collation;
	e->signature = func->fn_signature;
	e->fn_xmin = func->cfunc.fn_xmin;
	e->fn_tid = func->cfunc.fn_tid;

	cb = MemoryContextAlloc(func->fn_cxt, sizeof(MemoryContextCallback));
	cb->func = entry_reset_callback;
	cb->arg = e;
	MemoryContextRegisterResetCallback(func->fn_cxt, cb);

	/* looks at pg_proc, and may fail */
	e->per_argtypes = plllvm_pj_per_argtypes(func);
	e->stale = false;

	return e;
}

/*
 * What the event of a call decides, NULL for a call that is no trigger's.
 * PL/pgSQL's functions are asked once for each event of the entry, as a
 * trigger function that waits is looked at every call.
 */
static const PjFold *
entry_fold(PjEntry *e, TriggerData *td)
{
	uint32		event = trigger_event(td);
	MemoryContext oldcxt;
	PjEventFold *f;

	if (td == NULL)
		return NULL;
	for (f = e->folds; f != NULL; f = f->next)
	{
		if (f->event == event)
			return &f->fold;
	}

	oldcxt = MemoryContextSwitchTo(e->func->fn_cxt);
	f = palloc_object(PjEventFold);
	f->event = event;
	plllvm_pj_trig_fold(e->func, td, &f->fold);
	MemoryContextSwitchTo(oldcxt);
	f->next = e->folds;
	e->folds = f;

	return &f->fold;
}

static void
entry_reset_callback(void *arg)
{
	((PjEntry *) arg)->stale = true;

	/* the function is going, or funccache rebuilds it in place */
	proc_epoch++;
}

/*
 * Translate, re-translate and release only with no frame of the function on
 * the stack, so that no code or tree is replaced under a running call.  Not
 * in parallel mode (the subtransaction's commit raises there), and not while
 * interrupts are held, as under a btree page lock, which a subtransaction
 * abort would release.  A translation that replaces the harvest of the entry
 * gives its code back, so that code does not count against the cap.
 */
static PjMay
may_translate(PLpgSQL_function *func, PjEntry *e, bool replacing)
{
	int64		own = 0;

	if (func->cfunc.use_count != 0 || IsInParallelMode() ||
		InterruptHoldoffCount != 0)
		return PJ_MAY_NOT;

	if (replacing && e->harvest != NULL)
	{
		for (PjVariant *v = e->harvest->variants; v != NULL; v = v->next)
			own += (v->mod != NULL);
	}

	if (plllvm_jit_pj_resident() - own >= plllvm_max_resident_compiles)
	{
		plllvm_pj_count.capped++;
		return PJ_MAY_CAPPED;
	}

	return PJ_MAY;
}

/*
 * The second call of a function: translate it if it is in scope and has
 * something to compile.  Returns true when the entry is COMPILED, else
 * e->last_path says why not.
 */
static bool
seen_step(PLpgSQL_function *func, PjEntry *e, TriggerData *td)
{
	PjScope		scope;

	e->retry = false;
	switch (may_translate(func, e, true))
	{
		case PJ_MAY_NOT:
			e->last_path = "interpreted:busy";
			return false;
		case PJ_MAY_CAPPED:
			e->last_path = "interpreted:capped";
			return false;
		case PJ_MAY:
			break;
	}

	plllvm_pj_scope(func, &scope);
	if (scope.reason != NULL)
	{
		decline_idle(e, scope.reason);
		return false;
	}

	plllvm_pj_classify(&scope, entry_fold(e, td));
	if (scope.nnotsimple > 0)
	{
		decline_idle(e, "not simple");
		return false;
	}
	e->retry = scope.nstale > 0 && scope.nunplanned == scope.nstale;

	/* planned on the interpreter's next run; waiting costs the pre-check */
	if (scope.nready == 0 && scope.nunplanned > 0)
	{
		e->last_path = "interpreted:unplanned";
		return false;
	}
	if (e->waiting && scope.nunplanned > 0)
	{
		e->last_path = "waiting";
		return false;
	}

	/*
	 * After a deopt, only once the expression is planned: a plan that fails
	 * would loop through LLVM.
	 */
	if (e->deopt_expr >= 0)
	{
		PjExpr	   *pe = list_nth(scope.exprs, e->deopt_expr);

		if (pe->h1 != PJ_H1_READY && pe->h1 != PJ_H1_SQL)
		{
			e->last_path = "interpreted:unplanned";
			return false;
		}
		e->deopt_expr = -1;
	}

	return translate_guarded(func, e, &scope, td);
}

/* what a translation builds, for build_in_subxact() */
typedef struct PjBuild
{
	PLpgSQL_function *func;
	PjEntry    *e;
	const PjScope *scope;		/* NULL: add the variant to the harvest */
	PjHarvest  *harvest;
	PjVariant  *variant;
	TriggerData *td;			/* of the call that translates, or NULL */
	MemoryContext tmp;			/* holds the harvest until it is published */
	const char *reason;			/* why the function is declined, or NULL */
	PjEmitResult emitted;
} PjBuild;

static void
build_run(PjBuild *b)
{
	if (plllvm_debug_inject == PLLLVM_INJECT_TRANSLATE_CANCEL)
		ereport(ERROR,
				(errcode(ERRCODE_QUERY_CANCELED),
				 errmsg("canceling statement due to user request")));

	if (b->scope != NULL)
	{
		MemoryContext cxt = AllocSetContextCreate(b->tmp,
												  "plllvm - pj harvest context",
												  ALLOCSET_DEFAULT_SIZES);

		b->harvest = MemoryContextAllocZero(cxt, sizeof(PjHarvest));
		b->harvest->cxt = cxt;
		b->reason = plllvm_pj_harvest(b->func, b->scope, b->harvest);
		if (b->reason != NULL)
			return;
		b->harvest->no_restart = b->e->no_restart;

		b->variant = MemoryContextAllocZero(cxt, sizeof(PjVariant));
		b->variant->opt_level = plllvm_pj_opt_level;
		b->variant->codegen = plllvm_pj_codegen;
		b->variant->event = trigger_event(b->td);
	}

	b->emitted = plllvm_pj_emit(b->func, b->harvest, b->variant,
								entry_fold(b->e, b->td));
}

/*
 * Run build_run() in a subtransaction: whatever goes wrong there is rolled
 * back, and returned as an ErrorData (a cancel is raised again).  b->tmp
 * is for the caller to delete, once it has taken what it keeps.
 */
static ErrorData *
build_in_subxact(PjBuild *b)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	ErrorData  *volatile edata = NULL;

	b->tmp = AllocSetContextCreate(oldcxt, "plllvm - pj translate",
								   ALLOCSET_DEFAULT_SIZES);

	PG_TRY();
	{
		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(b->tmp);
		build_run(b);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcxt);
		edata = CopyErrorData();
		FlushErrorState();

		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;

		if (b->variant != NULL && b->variant->mod != NULL)
		{
			plllvm_jit_release(b->variant->mod);
			b->variant->mod = NULL;
		}
		MemoryContextDelete(b->tmp);
		b->tmp = NULL;

		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED)
			ReThrowError(edata);
	}
	PG_END_TRY();

	return edata;
}

/*
 * Translate a function whose expressions are planned.  Everything that stays
 * is built in a temporary context and published last.
 */
static bool
translate_guarded(PLpgSQL_function *func, PjEntry *e, PjScope *scope,
				  TriggerData *td)
{
	PjBuild		b = {func, e, scope};
	ErrorData  *edata;
	instr_time	start;
	instr_time	elapsed;

	b.td = td;
	plllvm_pj_count.attempts++;
	INSTR_TIME_SET_CURRENT(start);

	/*
	 * The old code goes first: it counts against the cap until released, and
	 * nothing runs it, as no frame of the function is on the stack.
	 */
	release_harvest(e);

	edata = build_in_subxact(&b);
	if (edata != NULL)
	{
		plllvm_pj_count.failures++;
		decline_idle(e, psprintf("%s: %s", unpack_sql_state(edata->sqlerrcode),
								 edata->message));
		FreeErrorData(edata);
		return false;
	}

	if (b.reason != NULL)
		decline_idle(e, b.reason);
	else if (b.emitted == PJ_EMIT_CAPPED)
	{
		plllvm_pj_count.capped++;
		e->last_path = "interpreted:capped";
	}
	else if (b.emitted == PJ_EMIT_WAITING)
	{
		/*
		 * Code that runs the executor cannot give a call back to the
		 * interpreter, and an unplanned expression is one it could not
		 * evaluate: the calls stay interpreted until all are planned.
		 */
		e->waiting = true;
		e->last_path = "waiting";
	}
	else
	{
		e->waiting = false;
		INSTR_TIME_SET_CURRENT(elapsed);
		INSTR_TIME_SUBTRACT(elapsed, start);
		b.variant->translate_ms = INSTR_TIME_GET_MILLISEC(elapsed);
		b.variant->mod->translate_ms = b.variant->translate_ms;

		/* nothing below raises an ERROR */
		b.variant->next = b.harvest->variants;
		b.harvest->variants = b.variant;
		MemoryContextSetParent(b.harvest->cxt, pj_cxt);
		e->harvest = b.harvest;
		e->state = PJ_COMPILED;
		e->translations++;
		e->since_translation = 0;
		plllvm_pj_count.translations++;
	}

	MemoryContextDelete(b.tmp);
	return e->state == PJ_COMPILED;
}

/*
 * A harvest without the variant the session's options ask for.  A failure
 * marks the variant, the others keep running.
 */
static bool
variant_guarded(PLpgSQL_function *func, PjEntry *e, TriggerData *td)
{
	PjHarvest  *h = e->harvest;
	PjVariant  *v = MemoryContextAllocZero(h->cxt, sizeof(PjVariant));
	PjBuild		b = {func, e, NULL, h, v};
	ErrorData  *edata;
	instr_time	start;
	instr_time	elapsed;

	b.td = td;
	v->opt_level = plllvm_pj_opt_level;
	v->codegen = plllvm_pj_codegen;
	v->event = trigger_event(td);
	plllvm_pj_count.attempts++;
	INSTR_TIME_SET_CURRENT(start);

	edata = build_in_subxact(&b);
	if (edata != NULL)
	{
		plllvm_pj_count.failures++;
		v->failed = true;
		v->next = h->variants;
		h->variants = v;
		e->last_path = "interpreted:failed";
		FreeErrorData(edata);
		return false;
	}

	MemoryContextDelete(b.tmp);

	if (b.emitted == PJ_EMIT_CAPPED)
	{
		/* not kept: retried at the next call */
		plllvm_pj_count.capped++;
		pfree(v);
		e->last_path = "interpreted:capped";
		return false;
	}
	if (b.emitted == PJ_EMIT_WAITING)
	{
		v->waiting = true;
		v->next = h->variants;
		h->variants = v;
		e->last_path = "waiting";
		return false;
	}

	INSTR_TIME_SET_CURRENT(elapsed);
	INSTR_TIME_SUBTRACT(elapsed, start);
	v->translate_ms = INSTR_TIME_GET_MILLISEC(elapsed);
	v->mod->translate_ms = v->translate_ms;
	v->next = h->variants;
	h->variants = v;
	e->translations++;
	plllvm_pj_count.translations++;

	return true;
}

static Datum
run_compiled(PLpgSQL_function *func, FunctionCallInfo fcinfo, PjEntry *e)
{
	PjHarvest  *h = e->harvest;
	PjVariant  *v;
	uint32		event;

	/* NULLs are what the interpreter does best, and nothing has run yet */
	for (int i = 0; i < fcinfo->nargs; i++)
	{
		if (fcinfo->args[i].isnull)
		{
			plllvm_pj_count.null_args++;
			return fall_back(fcinfo, e, "interpreted:null arg");
		}
	}

	/*
	 * CREATE OR REPLACE TRIGGER keeps the OID and so the function: the
	 * definition may have a transition table now
	 */
	if (h->trig &&
		plllvm_pj_trig_reason(((TriggerData *) fcinfo->context)->tg_trigger) != NULL)
		return fall_back(fcinfo, e, "interpreted:transition table");

	if (!plllvm_pj_guards_ok(h, true))
	{
		plllvm_pj_count.guard_misses++;
		e->guard_misses++;

		/*
		 * The plan of a statement that writes is stale, or its table is held
		 * by another session: the interpreter runs this call.  Nothing is
		 * translated, so it is not a miss that adds up to a decline.
		 */
		if (h->soft_miss != NULL)
			return fall_back(fcinfo, e, h->soft_miss);

		if (e->since_translation >= PJ_MISS_FORGET)
			e->misses = 0;
		if (++e->misses >= PJ_MAX_MISSES)
		{
			if (func->cfunc.use_count == 0)
				decline_idle(e, "thrash");
			else
				decline(e, "thrash");
		}
		else
			e->state = PJ_SEEN;
		return fall_back(fcinfo, e, e->state == PJ_DECLINED ?
						 e->declined_path : "interpreted:guard miss");
	}

	event = trigger_event(trigger_data(fcinfo));
	v = variant_find(h, event);
	if (v == NULL)
	{
		switch (may_translate(func, e, false))
		{
			case PJ_MAY_NOT:
				return fall_back(fcinfo, e, "interpreted:busy");
			case PJ_MAY_CAPPED:
				return fall_back(fcinfo, e, "interpreted:capped");
			case PJ_MAY:
				break;
		}
		if (!variant_guarded(func, e, trigger_data(fcinfo)))
			return fall_back(fcinfo, e, e->last_path);
		v = variant_find(h, event);
	}

	if (v->failed)
		return fall_back(fcinfo, e, "interpreted:failed");

	if (v->waiting)
		return wait_step(func, fcinfo, e);

	/*
	 * an expression in use takes PL/pgSQL's SPI path, which plans differently
	 */
	if (pj_any_in_use(e))
		return fall_back(fcinfo, e, "interpreted:in use");

	if (!execute_allowed(e))
		return fall_back(fcinfo, e, "interpreted:execute");

	return run(func, fcinfo, e, v);
}

/* a variant waiting for plans: translate again once none is missing */
static Datum
wait_step(PLpgSQL_function *func, FunctionCallInfo fcinfo, PjEntry *e)
{
	PjScope		scope;

	plllvm_pj_scope(func, &scope);
	plllvm_pj_classify(&scope, entry_fold(e, trigger_data(fcinfo)));
	if (scope.nunplanned == 0)
	{
		e->state = PJ_SEEN;
		return fall_back(fcinfo, e, "interpreted:replan");
	}

	e->retry = scope.nunplanned == scope.nstale;
	return fall_back_retry(fcinfo, e, "waiting");
}

/*
 * Run the code of a variant.  The activation holds use_count, as PL/pgSQL's
 * handler does: funccache then forgets a running function instead of
 * freeing it.
 */
static Datum
run(PLpgSQL_function *func, FunctionCallInfo fcinfo, PjEntry *e, PjVariant *v)
{
	MemoryContext entry_cxt = CurrentMemoryContext;
	PjCtx		ctx = {0};
	PjErrArg	arg;
	ErrorContextCallback errcallback;
	volatile Datum retval = (Datum) 0;

	arg.func = func;
	arg.harvest = e->harvest;
	arg.ctx = &ctx;

	func->cfunc.use_count++;
	e->frames++;
	pj_frames_running++;
	ctx.outer = e->top;
	e->top = &ctx;
	ctx.level = func->cfunc.use_count - 1;
	ctx.serial = ++call_serial;
	ctx.user = e->harvest->key_user;
	ctx.epoch = e->harvest->key_epoch;
	ctx.variant = v;
	ctx.harvest = e->harvest;
	errcallback.callback = exec_error_callback;
	errcallback.arg = &arg;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	PG_TRY();
	{
		retval = v->code(fcinfo, &ctx);

		/* code that ran the executor was not given a deopt point */
		if (ctx.deopt != 0 && ctx.evaluated)
			elog(ERROR, "plpgsql_jit: deopt after the executor ran");

		/* the result lives in memory of the code's own */
		MemoryContextSwitchTo(entry_cxt);
		if (ctx.deopt == 0 && e->harvest->trig)
		{
			/*
			 * a tuple, or none: the one that came in is not copied, as
			 * plpgsql_exec_trigger() does not
			 */
			TriggerData *trigdata = (TriggerData *) fcinfo->context;
			HeapTuple	rettup = (HeapTuple) DatumGetPointer(retval);

			if (rettup != NULL && rettup != trigdata->tg_trigtuple &&
				rettup != trigdata->tg_newtuple)
				retval = PointerGetDatum(heap_copytuple(rettup));
		}
		else if (ctx.deopt == 0 && !fcinfo->isnull && !func->fn_retbyval)
			retval = datumCopy(retval, false, func->fn_rettyplen);

		/*
		 * The memory of the statements goes now that the result is out.  A
		 * variant with a statement has no deopt point once one has run.
		 */
		Assert(!(ctx.spi && ctx.deopt != 0));
		plllvm_pj_sql_finish(&ctx);
		MemoryContextSwitchTo(entry_cxt);
	}
	PG_CATCH();
	{
		e->top = ctx.outer;
		plllvm_pj_count.compiled_calls++;
		e->compiled_calls++;
		e->calls++;
		e->last_path = "compiled";

		/*
		 * Leave the expression the error stopped as an interpreted failure
		 * would: its next evaluation takes the path that checks EXECUTE.
		 * Without positions, mark them all.  The cast of the code cannot
		 * fail, so PL/pgSQL's cast state needs no mark.
		 */
		MemoryContextSwitchTo(entry_cxt);
		plllvm_pj_level_abort(&ctx);
		if (v->codegen == PLLLVM_PJ_NOPOS)
			pj_mark_busy(e);
		else
			pj_mark_running(&ctx);
		activation_end(func, e, entry_cxt);
		PG_RE_THROW();
	}
	PG_END_TRY();

	/* the result is out of the arrays, and a deopt starts again without them */
	plllvm_pj_datums_release(&ctx);
	error_context_stack = errcallback.previous;
	e->top = ctx.outer;

	if (ctx.deopt != 0)
	{
		plllvm_pj_count.deopts++;
		e->deopts++;
		e->last_path = "deopt";
		e->deopt_expr = ctx.deopt - 1;
		e->no_restart |= ctx.no_restart;
		e->state = PJ_SEEN;
		e->calls++;
		activation_end(func, e, entry_cxt);
		return interp(fcinfo, e);
	}

	plllvm_pj_count.compiled_calls++;
	e->compiled_calls++;
	e->since_translation++;
	e->calls++;
	e->last_path = "compiled";
	activation_end(func, e, entry_cxt);

	return retval;
}

/*
 * Must not fail: it runs while an ERROR is being handled
 */
static void
activation_end(PLpgSQL_function *func, PjEntry *e, MemoryContext entry_cxt)
{
	MemoryContextSwitchTo(entry_cxt);
	func->cfunc.use_count--;
	e->frames--;
	pj_frames_running--;
	Assert(pj_frames_running >= 0);

	/* funccache forgot a running function: its last frame lets go of us */
	if (func->cfunc.use_count == 0 && func->cfunc.fn_hashkey == NULL)
	{
		release_harvest(e);
		e->stale = true;
	}
}

/*
 * The context of the activity, as plpgsql_exec_error_callback() reports it
 */
static void
exec_error_callback(void *arg)
{
	PjErrArg   *a = (PjErrArg *) arg;
	const PjPos *pos = &a->harvest->pos[a->ctx->pos];
	const char *signature = a->func->fn_signature;

	set_errcontext_domain(PG_TEXTDOMAIN("plpgsql"));

	/*
	 * A query that PL/pgSQL evaluates itself, as
	 * plpgsql_execsql_error_callback does; an error with a position in the
	 * query is reported against it
	 */
	if (pos->sql != NULL)
	{
		int			position = geterrposition();

		if (position > 0)
		{
			errposition(0);
			internalerrposition(position);
			internalerrquery(pos->sql);
		}
		else
			errcontext("SQL statement \"%s\"", pos->sql);
	}

	if (pos->text != NULL && pos->lineno > 0)
		errcontext("PL/pgSQL function %s line %d %s", signature, pos->lineno,
				   dgettext(PG_TEXTDOMAIN("plpgsql"), pos->text));
	else if (pos->text != NULL)
		errcontext("PL/pgSQL function %s %s", signature,
				   dgettext(PG_TEXTDOMAIN("plpgsql"), pos->text));
	else if (pos->stmt != NULL && pos->lineno > 0)
		errcontext("PL/pgSQL function %s line %d at %s", signature,
				   pos->lineno, pos->stmt);
	else
		errcontext("PL/pgSQL function %s", signature);
}

/*
 * Are the plans the code was made from still the interpreter's?  A shared
 * plansource needs the generation too (plancache.c).  The cast trees are
 * ours: valid while the cached expression is.
 */
bool
plllvm_pj_guards_ok(PjHarvest *h, bool sql)
{
	h->soft_miss = NULL;

	/*
	 * The statements come first: the lock on the table of a write delivers
	 * the invalidations that the plans of the expressions below must see
	 */
	if (sql)
	{
		foreach_ptr(PjExpr, pe, h->exprs)
		{
			if (pe->h1 == PJ_H1_SQL &&
				!plllvm_pj_sql_guard(pe->sql, &h->soft_miss))
				return false;
		}
	}

	foreach_ptr(PjExpr, pe, h->exprs)
	{
		if (pe->h1 != PJ_H1_READY)
			continue;
		if (pe->expr != NULL &&
			(!CachedPlanIsSimplyValid(pe->plansource, pe->plan, NULL) ||
			 pe->plan->generation != pe->generation))
			return false;
		if (pe->cast != NULL &&
			(pe->cast->gen != pe->cast_gen || pe->cast->cexpr == NULL ||
			 !pe->cast->cexpr->is_valid))
			return false;
	}

	return true;
}

/*
 * May the user execute the functions in the code?  PL/pgSQL checks them when
 * it builds the ExprState of an expression, and again at every evaluation of
 * one that failed.  We check all of them whenever the transaction, the user
 * or the privileges changed since the last check, so no function runs that
 * PL/pgSQL would refuse, but for a privilege lost inside a transaction.  A
 * failure here sends the call to PL/pgSQL, which raises it at the right
 * expression, or not at all.
 */
static bool
execute_allowed(PjEntry *e)
{
	PjHarvest  *h = e->harvest;
	Oid			user = GetUserId();
	uint64		epoch = exec_epoch; /* before the checks, which may deliver
									 * one */

	if (h->key_lxid == MyProc->vxid.lxid && h->key_user == user &&
		h->key_epoch == epoch)
		return true;

	return plllvm_pj_execute_check(h, user, epoch, NULL);
}

/*
 * The check itself, for the call's entry and for a call that finds the user
 * or the privileges changed after the executor ran.  If a function is denied,
 * its OID goes to *denied.
 */
bool
plllvm_pj_execute_check(PjHarvest *h, Oid user, uint64 epoch, Oid *denied)
{
	/*
	 * A function dropped since the plan was made is not denied: the call that
	 * reaches it fails as PL/pgSQL's does, and one that does not, runs.
	 */
	foreach_oid(funcid, h->funcids)
	{
		bool		missing = false;

		if (object_aclcheck_ext(ProcedureRelationId, funcid, user,
								ACL_EXECUTE, &missing) != ACLCHECK_OK &&
			!missing)
		{
			if (denied != NULL)
				*denied = funcid;
			return false;
		}
	}
	foreach_oid(funcid, h->funcids)
	{
		if (SearchSysCacheExists1(PROCOID, ObjectIdGetDatum(funcid)))
			InvokeFunctionExecuteHook(funcid);
	}

	h->key_lxid = MyProc->vxid.lxid;
	h->key_user = user;
	h->key_epoch = epoch;
	return true;
}

uint64
plllvm_pj_exec_epoch(void)
{
	return exec_epoch;
}

/*
 * The state PL/pgSQL leaves an expression when it fails in it: built in this
 * transaction, and busy, so that its next evaluation takes the path that
 * checks EXECUTE again.  Compiled code fails without touching either.
 */
static void
pj_mark_busy(PjEntry *e)
{
	foreach_ptr(PjExpr, pe, e->harvest->exprs)
	{
		if (pe->h1 != PJ_H1_READY || pe->expr == NULL)
			continue;
		pj_mark(pe->expr, MyProc->vxid.lxid);
	}
}

/*
 * Mark expr busy in this transaction, as PL/pgSQL's own frame leaves it.  A
 * busy expression is run by SPI, which replans in place and frees the old
 * plan unless a refcount is held; PL/pgSQL holds one for the transaction
 * once it has used the plan, and a compiled frame never does.  So a plan
 * pointer without one is forgotten: PL/pgSQL then replans rather than
 * compare it with the address of a new plan that reused its memory.
 */
static void
pj_mark(PLpgSQL_expr *expr, LocalTransactionId lxid)
{
	if (expr->expr_simple_plan_lxid != lxid)
		expr->expr_simple_plan = NULL;
	expr->expr_simple_lxid = lxid;
	expr->expr_simple_in_use = true;
}

/*
 * pj_mark_busy() for the expression ctx->pos names, if it names one: PL/pgSQL
 * leaves the others as they were, and so does an error outside an expression
 * (exec_eval_simple_expr)
 */
static void
pj_mark_running(PjCtx *ctx)
{
	PLpgSQL_expr *expr = pj_frame_expr(ctx);

	if (expr == NULL || pj_outer_runs(ctx, expr))
		return;
	pj_mark(expr, MyProc->vxid.lxid);
}

/* the expression the position of a compiled frame names, or NULL */
static PLpgSQL_expr *
pj_frame_expr(PjCtx *ctx)
{
	PjHarvest  *h = ctx->harvest;
	int			idx;
	PjExpr	   *pe;

	if (ctx->pos < 0 || ctx->pos >= h->npos)
		return NULL;
	idx = h->pos[ctx->pos].expr;
	if (idx < 0)
		return NULL;
	pe = list_nth(h->exprs, idx);
	if (pe->h1 != PJ_H1_READY)
		return NULL;
	return pe->expr;
}

/*
 * Does a frame below this one run the expression?  Then that frame owns the
 * flag, as PL/pgSQL's outer frame does: a nested one writes nothing.
 */
static bool
pj_outer_runs(PjCtx *ctx, PLpgSQL_expr *expr)
{
	for (PjCtx *c = ctx->outer; c != NULL; c = c->outer)
	{
		if (pj_frame_expr(c) == expr)
			return true;
	}
	return false;
}

/*
 * Does an expression stand where PL/pgSQL would evaluate it through SPI?
 */
static bool
pj_any_in_use(PjEntry *e)
{
	LocalTransactionId lxid = MyProc->vxid.lxid;

	foreach_ptr(PjExpr, pe, e->harvest->exprs)
	{
		if (pe->h1 == PJ_H1_READY && pe->expr != NULL &&
			pe->expr->expr_simple_in_use && pe->expr->expr_simple_lxid == lxid)
			return true;
	}
	return false;
}

/*
 * What a compiled frame of the entry has saved of an expression while the
 * interpreter runs
 */
typedef struct PjSaved
{
	PLpgSQL_expr *expr;
	LocalTransactionId lxid;
	bool		in_use;
} PjSaved;

/*
 * The interpreter, with the expression each compiled frame of the entry is
 * running marked busy, as PL/pgSQL's own frames leave them while a nested call
 * runs.  They are given back afterwards, but only if no one has changed them.
 */
static pg_noinline Datum
interp_marked(FunctionCallInfo fcinfo, PjEntry *e)
{
	PjSaved    *saved;
	volatile int n = 0;
	volatile Datum result = (Datum) 0;
	LocalTransactionId lxid = MyProc->vxid.lxid;

	saved = palloc_array(PjSaved, e->frames);
	for (PjCtx *c = e->top; c != NULL; c = c->outer)
	{
		PLpgSQL_expr *expr = pj_frame_expr(c);

		if (expr == NULL)
			continue;
		saved[n].expr = expr;
		saved[n].lxid = expr->expr_simple_lxid;
		saved[n].in_use = expr->expr_simple_in_use;
		n++;
		pj_mark(expr, lxid);
	}

	PG_TRY();
	{
		result = call_handler_p(fcinfo);
	}
	PG_FINALLY();
	{
		for (int i = n - 1; i >= 0; i--)
		{
			PLpgSQL_expr *x = saved[i].expr;

			if (x->expr_simple_lxid == lxid && x->expr_simple_in_use)
			{
				x->expr_simple_lxid = saved[i].lxid;
				x->expr_simple_in_use = saved[i].in_use;
			}
		}
	}
	PG_END_TRY();

	return result;
}

static inline Datum
interp(FunctionCallInfo fcinfo, PjEntry *e)
{
	if (e == NULL || e->top == NULL)
		return call_handler_p(fcinfo);

	return interp_marked(fcinfo, e);
}

/*
 * The variant for the session's options and the event: the key has the
 * timing, the level and the operation, so that CREATE OR REPLACE TRIGGER,
 * which keeps the trigger and its function, finds the one it is for.
 * PJ_ANY_EVENT is for the views, which look for any.
 */
#define PJ_ANY_EVENT	PG_UINT32_MAX

static PjVariant *
variant_find(PjHarvest *h, uint32 event)
{
	for (PjVariant *v = h->variants; v != NULL; v = v->next)
	{
		if (v->opt_level == plllvm_pj_opt_level &&
			v->codegen == plllvm_pj_codegen &&
			(event == PJ_ANY_EVENT || v->event == event))
			return v;
	}
	return NULL;
}

/*
 * The function stays in PL/pgSQL until its entry goes stale
 */
static void
decline(PjEntry *e, const char *reason)
{
	e->state = PJ_DECLINED;
	e->reason = MemoryContextStrdup(pj_cxt, reason);
	e->declined_path = MemoryContextStrdup(pj_cxt,
										   psprintf("declined:%s", reason));
	e->last_path = e->declined_path;
}

static void
decline_idle(PjEntry *e, const char *reason)
{
	release_harvest(e);
	decline(e, reason);
}

/*
 * Let go of the code and trees of an entry; must not fail.  Only with no
 * frame of the function running.
 */
static void
release_harvest(PjEntry *e)
{
	PjHarvest  *h = e->harvest;

	if (h == NULL)
		return;
	for (PjVariant *v = h->variants; v != NULL; v = v->next)
	{
		plllvm_pj_levels_release(v);
		if (v->mod != NULL)
			plllvm_jit_release(v->mod);
	}
	MemoryContextDelete(h->cxt);
	e->harvest = NULL;
}

/*
 * The live entries of function fn, as plain records for plllvm_pj_status()
 */
int
plllvm_pj_infos(Oid fn, plllvm_pj_info **infos)
{
	HASH_SEQ_STATUS seq;
	PjEntry    *e;
	int			n = 0;

	*infos = NULL;
	if (entries == NULL)
		return 0;

	*infos = palloc(sizeof(plllvm_pj_info) * hash_get_num_entries(entries));

	hash_seq_init(&seq, entries);
	while ((e = hash_seq_search(&seq)) != NULL)
	{
		plllvm_pj_info *info = &(*infos)[n];
		PjHarvest  *h = e->harvest;

		if (e->stale || e->fn_oid != fn)
			continue;

		memset(info, 0, sizeof(plllvm_pj_info));
		info->signature = pstrdup(e->signature);
		info->collation = e->collation;
		info->state = e->state == PJ_NEW ? "new" :
			e->state == PJ_SEEN ? "seen" :
			e->state == PJ_COMPILED ? "compiled" : "declined";
		info->reason = e->reason;
		info->calls = e->calls;
		info->compiled_calls = e->compiled_calls;
		info->deopts = e->deopts;
		info->guard_misses = e->guard_misses;
		info->translations = e->translations;
		info->last_path = e->last_path;

		if (h != NULL)
		{
			PjVariant  *v = variant_find(h, PJ_ANY_EVENT);

			info->has_harvest = true;
			foreach_ptr(PjExpr, pe, h->exprs)
				info->exprs += (pe->expr != NULL);
			info->unplanned = h->nunplanned;
			for (PjVariant *w = h->variants; w != NULL; w = w->next)
				info->variants++;
			if (v != NULL && !v->failed && !v->waiting)
			{
				info->has_variant = true;
				info->native = v->native;
				info->boxed = v->boxed;
				info->restartable = v->restartable;
				info->translate_ms = v->translate_ms;
				info->symbol = pstrdup(v->mod->symbol);
			}
		}
		n++;
	}

	return n;
}

char *
plllvm_pj_ir_text(Oid fn)
{
	HASH_SEQ_STATUS seq;
	PjEntry    *e;

	if (entries == NULL)
		return NULL;

	hash_seq_init(&seq, entries);
	while ((e = hash_seq_search(&seq)) != NULL)
	{
		PjVariant  *v;

		if (e->stale || e->fn_oid != fn || e->harvest == NULL)
			continue;
		v = variant_find(e->harvest, PJ_ANY_EVENT);
		if (v != NULL && !v->failed && !v->waiting)
		{
			hash_seq_term(&seq);
			return pstrdup(v->ir);
		}
	}

	return NULL;
}
