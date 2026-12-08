/*-------------------------------------------------------------------------
 *
 * plllvm_pj.h
 *
 *			  declarations of LANGUAGE plpgsql_jit (plllvm_pj.c,
 *			  plllvm_pj_translate.c)
 *
 * by Matěj Formánek 2026
 *
 *-------------------------------------------------------------------------
 */
#ifndef PLLLVM_PJ_H
#define PLLLVM_PJ_H

#include "access/xact.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "lib/ilist.h"
#include "lib/stringinfo.h"
#include "nodes/params.h"
#include "nodes/pg_list.h"
#include "nodes/primnodes.h"
#include "utils/plancache.h"
#include "utils/portal.h"

struct plllvm_path;

#include "plllvm_host.h"
#include "plllvm_jit.h"

struct PLpgSQL_function;
struct PLpgSQL_datum;
struct PLpgSQL_expr;
struct PLpgSQL_execstate;
struct PLpgSQL_plugin;

/*
 * Per backend; plllvm_pj_stats().  calls, interpreted_calls and declines
 * leave out the routed calls (routed itself includes them): read them through
 * plllvm_pj_read_counters().
 */
typedef struct plllvm_pj_counters
{
	int64		calls;
	int64		compiled_calls;
	int64		deopts;
	int64		interpreted_calls;
	int64		declines;
	int64		guard_misses;
	int64		null_args;
	int64		plugin_fallbacks;
	int64		capped;
	int64		translations;
	int64		attempts;
	int64		failures;
	int64		boxed_evals;
	int64		peak_tuple_bytes;
	int64		elem_slow;
	int64		sql_execs;
	int64		sql_stale;
	int64		sql_rewalks;
	int64		routed;
} plllvm_pj_counters;

/* one side entry of a function, for plllvm_pj_status() */
typedef struct plllvm_pj_info
{
	char	   *signature;
	Oid			collation;
	const char *state;
	const char *reason;			/* NULL unless declined */
	int64		calls;
	int64		compiled_calls;
	int64		deopts;
	int64		guard_misses;
	int64		translations;
	const char *last_path;		/* NULL before the first call */
	bool		has_harvest;	/* the rest is meaningful */
	int			exprs;
	int			unplanned;
	int			variants;
	bool		has_variant;	/* a variant for the session's GUCs exists */
	bool		native;
	bool		boxed;
	bool		restartable;
	double		translate_ms;
	char	   *symbol;			/* of the resident code, or NULL */
} plllvm_pj_info;

struct Trigger;
struct TriggerData;
struct PjVariant;
struct PjHarvest;
struct PjLevel;

/* the per-call state compiled code shares with the handler; pos is first */
typedef struct PjCtx
{
	int32		pos;			/* index into the harvest's position table */
	int32		deopt;			/* 1 + the expression to re-run interpreted */
	int32		level;			/* use_count - 1: unique among live frames */
	bool		evaluated;		/* the executor has run: no deopt any more; a
								 * site needs none, its variant has no deopt
								 * point */
	bool		spi;			/* SPI is connected, for the SQL statements */
	bool		xchecks;		/* the extra checks below are read */
	int			xrows;			/* too_many_rows: 0, WARNING or ERROR */
	int			xcols;			/* strict_multi_assignment, as above */
	bool		isnull;			/* of the last boxed evaluation */
	uint64		serial;			/* of the call; tells a level's next call */
	Oid			user;			/* the user and the state of the catalogs the */
	uint64		epoch;			/* functions were last checked for */
	struct PjVariant *variant;
	struct PjHarvest *harvest;
	struct PjLevel *lv;
	struct PjCtx *outer;		/* the frame of the same entry below */
	int32		fors_open;		/* portals of a FOR over a query not closed
								 * yet */
	bool		no_restart;		/* a conversion that runs user code gave the
								 * call back: no variant restarts again */
} PjCtx;

typedef Datum (*PjCode) (FunctionCallInfo fcinfo, PjCtx *ctx);

/*
 * What plpgsql_exec_error_callback() reads from the estate.  A statement has
 * its stmtid for an index, a declared variable nstatements + 1 + its dno.
 */
typedef struct PjPos
{
	int			lineno;			/* 0: none */
	const char *stmt;			/* statement type name, or NULL */
	const char *text;			/* err_text, or NULL */
	int			expr;			/* the expression running there, or -1 */
	const char *sql;			/* the SQL statement an error context names
								 * while it runs, or NULL */
} PjPos;

#define PJ_POS_NONE		0

typedef enum PjH1
{
	PJ_H1_UNPLANNED,
	PJ_H1_NOT_SIMPLE,
	PJ_H1_READY,
	PJ_H1_SQL					/* a statement SPI runs, on PL/pgSQL's plan */
} PjH1;

/* the statements that run through SPI */
typedef enum PjSqlKind
{
	PJ_SQL_NONE,
	PJ_SQL_PERFORM,
	PJ_SQL_EXECSQL,
	PJ_SQL_FORS
} PjSqlKind;

/*
 * What the code of an SQL statement depends on.  The plan stays PL/pgSQL's:
 * expr->plan is read at each execution and never written.
 */
typedef struct PjSql
{
	struct PLpgSQL_expr *expr;
	PjSqlKind	kind;
	bool		into;			/* the statement has an INTO ... */
	bool		strict;			/* ... STRICT */
	bool		mod;			/* a command that writes: as STRICT */
	int			ntargets;		/* the variables of the INTO, by datum */
	int		   *targets;
	int			rec;			/* the record a FOR assigns its rows to, or -1 */
	bool		has_standin;	/* a datum of the stand-in is among paramnos */
	int			ncols;			/* the columns of the result when admitted */
	Oid		   *coltypes;
	int32	   *coltypmods;
	Bitmapset  *paramnos;		/* the datums its parameter list holds */
	CachedPlanSource *plansource;
	int			nfuncs;			/* the callees it was admitted with ... */
	Oid		   *funcs;
	char	   *volatility;		/* ... and their provolatile */
	bool		has_view;		/* a view is among the relations */
	bool		writes;			/* a command or a CTE of it writes */
} PjSql;

/* how to cast one type to another, as PL/pgSQL's cast_expr_hash */
typedef struct PjCast
{
	CachedExpression *cexpr;
	uint64		gen;			/* changes with cexpr */
	bool		user;			/* it may run code of a user's: a function, a
								 * domain's constraints, the input of a type */
} PjCast;

typedef enum PjPath
{
	PJ_PATH_MOVE,				/* copy the Datum of a variable or constant */
	PJ_PATH_NATIVE,				/* the expression compiler */
	PJ_PATH_FOLD,				/* a constant, cast when we translated */
	PJ_PATH_BOXED,				/* the executor, on a copy of PL/pgSQL's tree */
	PJ_PATH_DATUM				/* a record or a field of one, read from the
								 * stand-in */
} PjPath;

/*
 * An expression of the function, and what its value is converted to
 * (exec_cast_value).  expr is NULL for the variable of a RETURN.
 */
typedef struct PjExpr
{
	struct PLpgSQL_expr *expr;
	const void *owner;			/* expr, or the statement when it is NULL */
	int			retvarno;
	Oid			dsttype;
	int32		dsttypmod;
	PjH1		h1;
	int			pos;			/* of its statement or variable */
	int			build_pos;		/* where an error of building its executor
								 * state is reported */
	int			case_var;		/* selector of a simple CASE: the datum of its
								 * variable, else -1 */
	int			case_sel;		/* WHEN of a simple CASE: index of the
								 * selector, else -1 */
	bool		into_sql;		/* true, when the expression is the query of a
								 * SELECT INTO */
	bool		ret_tuple;		/* the value of a RETURN in a function with a
								 * composite result */
	PjSqlKind	sql_kind;		/* not PJ_SQL_NONE: a statement for SPI */
	struct PLpgSQL_stmt_execsql *stmt;	/* its statement, if it has an INTO */
	struct PLpgSQL_stmt_fors *fors_stmt;	/* the FOR whose query it is */
	PjSql	   *sql;			/* PJ_H1_SQL only, in the harvest context */
	/* READY only, copies in the harvest context */
	Expr	   *tree;
	Oid			type;
	int32		typmod;
	CachedPlanSource *plansource;
	CachedPlan *plan;
	int			generation;
	PjPath		path;
	Bitmapset  *params;			/* datums the tree reads, if boxed */
	int			rw;				/* the datum its read/write Param is, or -1 */
	bool		need;			/* a snapshot of our own, if boxed */
	bool		elem_fetch;		/* the compiled code reads an element */
	bool		elem_store;		/* the tree is the store of an element */
	int			ncalls;			/* calls the compiled code makes, cast
								 * included */
	int			cast_calls;		/* those of the cast */
	Expr	   *cast_tree;		/* NULL: none, or no code */
	bool		cast_raises;	/* it may raise: numeric(p,s) */
	PjCast	   *cast;			/* guard of the cast, if there is one */
	uint64		cast_gen;
	Const	   *folded;
	List	   *guards;			/* what the arm it is in needs: for each
								 * condition 2 * its expression + whether it
								 * is to be true, outermost first */
} PjExpr;

/* what the translator found in a function, once per pre-check */
typedef struct PjScope
{
	const char *reason;			/* NULL when the function is in scope */
	List	   *exprs;			/* PjExpr, in walker order */
	PjPos	   *pos;
	int			npos;
	List	   *fori;			/* stmtid of each FOR over integers */
	int			nready;
	int			nunplanned;
	int			nnotsimple;
	int			nstale;			/* of those unplanned, SQL statements whose
								 * plan is stale and that the interpreter
								 * plans again at its next run */
	bool		has_notice;		/* a RAISE may have an effect a deopt would
								 * repeat */
} PjScope;

/*
 * What an event decides: the values of TG_OP, TG_WHEN and TG_LEVEL, and the
 * datums that hold them, so that a condition on them folds
 */
typedef struct PjFold
{
	int			dno[3];
	Datum		val[3];
} PjFold;

typedef enum PjSiteKind
{
	PJ_SITE_CALL,				/* a function, through fmgr */
	PJ_SITE_IO					/* the output and input functions of a
								 * CoerceViaIO */
} PjSiteKind;

/* a call the code of a variant makes, which a level builds when first used */
typedef struct PjSiteDesc
{
	PjSiteKind	kind;
	const Node *node;			/* in the harvest's copy of the tree */
	Oid			funcid;			/* a call's */
	int			nargs;
	Oid			collation;
} PjSiteDesc;

typedef struct PjVariant
{
	struct PjVariant *next;
	int			opt_level;
	int			codegen;
	uint32		event;			/* of a trigger function: the timing, the
								 * level and the operation, else 0 */
	plllvm_jit_module *mod;
	PjCode		code;
	bool		failed;
	bool		waiting;		/* not restartable with expressions unplanned */
	bool		native;
	bool		boxed;
	bool		restartable;
	double		translate_ms;
	char	   *ir;
	struct PjLevel **levels;	/* by ctx.level */
	int			nlevels;
	PjSiteDesc *sites;			/* by site */
	int			nsites;
} PjVariant;

/*
 * The rows of a FOR over a query, in batches fetched from its portal.  The
 * batch is the helper's own, never SPI_tuptable, which a statement of the loop
 * body replaces.
 */
typedef struct PjPortalState
{
	Portal		portal;
	SPITupleTable *tuptab;		/* the batch that is moved from */
	uint64		n;				/* its rows ... */
	uint64		i;				/* ... and the one moved last */
	uint64		prev_id;		/* of the descriptor of the record last made
								 * for a row (plllvm_pj_rec_store()) */
} PjPortalState;

/* a boxed expression's executor state, per level of one frame's activation */
typedef struct PjSlot
{
	ExprState  *state;
	MemoryContext cxt;
	Oid			user;			/* the state was checked for ... */
	uint64		epoch;			/* ... at this state of the catalogs */
	ParamListInfo sql_params;	/* of an SQL statement: its members only */
	struct PjSqlOut *sql_out;	/* the values for its INTO targets */
	PjPortalState *portal;		/* of a FOR over a query, while it runs */
	bool		sql_converted;	/* a value was converted: per-tuple memory */
} PjSlot;

/*
 * A site of a level: its call, and for an IO site the input function's, whose
 * output function is the call's
 */
typedef struct PjSiteSlot
{
	PjSite		site;
	FunctionCallInfo fcinfo_in;
	bool		built;
} PjSiteSlot;

/*
 * What the boxed expressions and the sites of one activation level of a
 * variant use, in the transaction that made it
 */
typedef struct PjLevel
{
	PjVariant  *variant;
	dlist_node	node;			/* of the live levels */
	MemoryContext cxt;			/* NULL: none in this transaction */
	MemoryContext datum_cxt;	/* the copies in variables passed by
								 * reference, under cxt */
	MemoryContext raise_cxt;	/* the message of a RAISE, under cxt */
	StringInfoData raise_msg;
	ExprContext *econtext;
	ParamListInfo params;
	PjSlot	   *slots;			/* by expression */
	PjSiteSlot *sites;			/* by site */
	struct PLpgSQL_execstate *estate;	/* the stand-in, under cxt, or NULL */
	uint64		serial;			/* of the last call that used it */
} PjLevel;

/* one generation of a function's expressions, with the variants built on it */
typedef struct PjHarvest
{
	MemoryContext cxt;
	List	   *exprs;			/* PjExpr */
	int			nunplanned;
	PjPos	   *pos;
	int			npos;
	int			nbase;			/* then one per expression */
	bool		has_notice;		/* as in PjScope */
	bool		no_restart;		/* as in PjCtx, of a call before */
	const char *soft_miss;		/* path of the last guard miss that is no
								 * reason to translate again: a plan to be
								 * made again, a table that is locked */
	struct PLpgSQL_function *func;
	bool		has_rec;		/* true, when a datum of it is a record */
	bool		trig;			/* a DML trigger function */
	List	   *fori;
	int			exit_pos;		/* of the conversion of a composite result */
	Oid			rettype;		/* of the function */
	TupleDesc	rowdesc;		/* of the OUT parameters, if there are several */
	int			ndatums;
	int			nparams;		/* the datums, then a read/write twin of each */
	Oid		   *ptypes;			/* of the params a boxed tree may read */
	struct PLpgSQL_var **vars;	/* the variable of a datum as this harvest
								 * reads it, where that is not the function's:
								 * a simple CASE's; or NULL */
	List	   *funcids;		/* of the trees and the casts: EXECUTE is
								 * checked on them */
	LocalTransactionId key_lxid;	/* they were checked in this transaction
									 * ... */
	Oid			key_user;		/* ... for this user ... */
	uint64		key_epoch;		/* ... at this state of the catalogs */
	PjVariant  *variants;
} PjHarvest;

extern plllvm_pj_counters plllvm_pj_count;
extern void plllvm_pj_read_counters(plllvm_pj_counters *c);
extern int	plllvm_pj_infos(Oid fn, plllvm_pj_info **infos);
extern char *plllvm_pj_ir_text(Oid fn);
extern uint64 plllvm_pj_exec_epoch(void);
extern bool plllvm_pj_execute_check(PjHarvest *h, Oid user, uint64 epoch,
									Oid *denied);
extern bool plllvm_pj_guards_ok(PjHarvest *h, bool sql);

/* plllvm_pj_sql.c */
extern const char *plllvm_pj_sql_harvest(struct PLpgSQL_function *func,
										 PjHarvest *h, PjExpr *pe);
extern bool plllvm_pj_sql_guard(PjSql *sql, const char **soft);
extern void plllvm_pj_sql_finish(PjCtx *ctx);
extern int32 plllvm_pj_fors_open(PjCtx *ctx, int32 idx);
extern int32 plllvm_pj_fors_next(PjCtx *ctx, int32 idx);
extern void plllvm_pj_fors_close(PjCtx *ctx, int32 idx);
extern Datum plllvm_pj_convert(PjCtx *ctx, Datum value, bool *isnull,
							   Oid srctype, int32 srctypmod,
							   Oid dsttype, int32 dsttypmod);
extern bool plllvm_pj_convert_user(Oid srctype, int32 srctypmod,
								   Oid dsttype, int32 dsttypmod);

/* plllvm_pj_boxed.c */
extern PjLevel *plllvm_pj_level(PjCtx *ctx);
extern void plllvm_pj_levels_release(PjVariant *v);
extern void plllvm_pj_level_abort(PjCtx *ctx);
extern void plllvm_pj_datums_release(PjCtx *ctx);
extern void plllvm_pj_key_recheck(PjCtx *ctx, const PjExpr *pe);
extern void plllvm_pj_xact_callback(XactEvent event);

/* plllvm_pj_rc.c */
extern struct PLpgSQL_execstate *plllvm_pj_estate(PjLevel *lv, PjHarvest *h);
extern void plllvm_pj_estate_reset(PjLevel *lv, const PjHarvest *h);
extern bool plllvm_pj_standin_datum(const struct PLpgSQL_datum *datum);
extern void plllvm_pj_list_hook(ParamListInfo li,
								struct PLpgSQL_execstate *estate,
								struct PLpgSQL_expr *expr);
extern void plllvm_pj_rec_store(PjCtx *ctx, int dno, HeapTuple tup,
								TupleDesc desc, uint64 *prev_id);
extern const char *plllvm_pj_trig_reason(const struct Trigger *trigger);
extern void plllvm_pj_trig_fold(struct PLpgSQL_function *func,
								struct TriggerData *td, PjFold *fold);

/* plllvm_plpgsql.c */
extern struct PLpgSQL_plugin *plllvm_pj_plugin(void);
extern ParamCompileHook plllvm_pj_stock_compile(void);
extern ParamFetchHook plllvm_pj_stock_fetch(void);

/* plllvm_pj_translate.c */
extern void plllvm_pj_scope(struct PLpgSQL_function *func, PjScope *scope);
extern bool plllvm_pj_per_argtypes(struct PLpgSQL_function *func);
extern void plllvm_pj_classify(PjScope *scope, const PjFold *fold);
extern const char *plllvm_pj_harvest(struct PLpgSQL_function *func,
									 const PjScope *scope, PjHarvest *h);
typedef enum PjEmitResult
{
	PJ_EMIT_OK,
	PJ_EMIT_CAPPED,				/* plllvm.max_resident_compiles is reached */
	PJ_EMIT_WAITING				/* see PjVariant */
} PjEmitResult;

extern PjEmitResult plllvm_pj_emit(struct PLpgSQL_function *func, PjHarvest *h,
								   PjVariant *v, const PjFold *fold);
extern const char *plllvm_pj_stmt_typename(void *stmt);
extern struct PjCast *plllvm_pj_cast_get(Oid srctype, int32 srctypmod,
										 Oid dsttype, int32 dsttypmod,
										 Expr **tree);
extern int	plllvm_pj_err_condition(const char *condname);
extern struct PLpgSQL_type *plllvm_pj_build_datatype(Oid typid, int32 typmod,
													 Oid collation);

#endif							/* PLLLVM_PJ_H */
