/*-------------------------------------------------------------------------
 *
 * plllvm_pj_translate.c
 *
 *			  plpgsql_jit: from the planned expressions of a PL/pgSQL
 *			  function to LLVM IR
 *
 * by Matěj Formánek 2026
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) The trees are those PL/pgSQL left in expr_simple_expr after its first
 *    run of the function.  We copy them and never point into the plan,
 *    which the next invalidation frees.
 *
 * 2) The value of an expression converts to its target as exec_cast_value()
 *    does, by a tree over a CaseTestExpr bound to the value.  Only a cast that
 *    cannot raise compiles, or is folded into a constant, so every cast
 *    error comes from PL/pgSQL.  The one exception is the typmod of a
 *    numeric(p,s): its error is raised by the code, at the position of the
 *    statement.
 *
 * 3) The statements are walked twice, in the same order and skipping the
 *    same unreachable ones: plllvm_pj_scope() collects the expressions and
 *    positions, emit_stmts() takes them back in that order.  An expression
 *    that PL/pgSQL has not planned yet becomes a deopt point.
 *
 * The rest is in docs/architecture.md.
 *
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/sysattr.h"
#include "catalog/heap.h"
#include "access/transam.h"
#include "catalog/pg_cast.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/supportnodes.h"
#include "optimizer/optimizer.h"
#include "parser/parse_coerce.h"
#include "plpgsql.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/plancache.h"
#include "utils/syscache.h"

#include "plllvm.h"
#include "plllvm_expr.h"
#include "plllvm_ir.h"
#include "plllvm_pj.h"

typedef struct PjEnv
{
	plllvm_expr_env base;
	PLpgSQL_function *func;
	PjHarvest  *h;
	/* reset for each expression checked */
	bool		need;
	int			ncalls;
	int			nfetch;			/* elements read */
	int			target;			/* the datum the expression assigns to, or -1 */
	/* the sites made so far by an emit */
	List	   *sites;
} PjEnv;

/* the datums a tree reads */
typedef struct PjParams
{
	PLpgSQL_function *func;
	PjHarvest  *h;
	Bitmapset  *ids;
} PjParams;

typedef struct PjCastKey
{
	Oid			srctype;
	int32		srctypmod;
	Oid			dsttype;
	int32		dsttypmod;
} PjCastKey;

typedef struct PjCastEntry
{
	PjCastKey	key;
	PjCast		cast;
} PjCastEntry;

/* a block or loop that EXIT and CONTINUE may name */
typedef struct PjFrame
{
	const char *label;
	bool		loop;
	bool		fori;
	bool		fors;			/* a FOR over a query, emit only ... */
	int			fors_idx;		/* ... and its expression */
	const char *exit_to;		/* emit only */
	const char *cont_to;
} PjFrame;

typedef struct PjScopeWalk
{
	PLpgSQL_function *func;
	PjScope    *scope;
	List	   *frames;			/* PjFrame, innermost first */
	int			cur_pos;		/* position of the statement or variable */
	Bitmapset  *case_vars;		/* the variables of the simple CASEs so far */
	List	   *guards;			/* of the arm being walked, see PjExpr */
} PjScopeWalk;

typedef struct PjEmit
{
	plllvm_ir  *ir;
	PjEnv		env;
	PLpgSQL_function *func;
	PjHarvest  *h;
	bool		nopos;
	bool		all_boxed;		/* pj_codegen = boxed */
	bool		restartable;	/* as the variant's */
	bool		in_return;		/* emitting the value of a RETURN */
	bool		open;			/* the current block has no terminator yet */
	bool		poll_pending;	/* poll after the next position store */
	bool		hold_reset;		/* the value of the expression is stored
								 * before the per-tuple memory is reset */
	bool		reset_held;		/* a reset was left for the store */
	int			nboxed;			/* boxed evaluations emitted so far */
	int			next_expr;
	int8	   *folds;			/* by expression: its condition's value under
								 * the event, or -1 */
	bool	   *dead;			/* by expression: in an arm that the event
								 * excludes */
	int			cur;			/* position stored in this block, or -1 */
	List	   *frames;
} PjEmit;

#define PJ_INIT_TEXT "during statement block local variable initialization"
#define PJ_EXIT_TEXT "while casting return value to function's return type"
#define PJ_TRIG_EXIT_TEXT "during function exit"

static HTAB *casts = NULL;

static const char *walk_stmts(PjScopeWalk *w, List *stmts);
static const char *walk_stmt(PjScopeWalk *w, PLpgSQL_stmt *stmt);
static const char *row_targets_reason(PjScopeWalk *w, PLpgSQL_function *func,
									  PLpgSQL_row *row);
static const char *walk_block(PjScopeWalk *w, PLpgSQL_stmt_block *block);
static const char *var_reason(PLpgSQL_function *func, int dno);
static const char *out_row_reason(PLpgSQL_function *func, int dno);
static void scope_pos(PjScopeWalk *w, PLpgSQL_stmt *stmt);
static void scope_expr(PjScopeWalk *w, const void *owner, PLpgSQL_expr *expr,
					   Oid dsttype, int32 dsttypmod);
static const char *scope_sql(PjScopeWalk *w, PLpgSQL_expr *expr,
							 PjSqlKind kind);
static bool stmt_terminal(PLpgSQL_stmt *stmt);
static bool raise_terminal(PLpgSQL_stmt_raise *stmt);
static bool raise_bare(PLpgSQL_stmt_raise *stmt);
static PjFrame *frame_push(List **frames, const char *label, bool loop,
						   bool fori);
static void frame_pop(List **frames);
static PjFrame *frame_find(List *frames, const char *label, bool loop_only,
						   bool *crossed_for);
static bool signature_polymorphic(PLpgSQL_function *func);
static void env_init(PjEnv *env, PLpgSQL_function *func, PjHarvest *h);
static bool record_param(PLpgSQL_function *func, const Param *p);
static bool datum_param(PLpgSQL_function *func, const Param *p);
static void record_value(plllvm_ir *ir, int dno, Oid expected,
						 const char **datum, const char **isnull);
static bool param_check(plllvm_expr_env *env, const Param *p,
						StringInfo facts);
static void param_emit(plllvm_expr_env *env, plllvm_ir *ir, const Param *p,
					   plllvm_value *out);
static bool subscript_check(plllvm_expr_env *env, const SubscriptingRef *sb,
							plllvm_repr *elem, StringInfo facts);
static void subscript_container(plllvm_expr_env *env, plllvm_ir *ir,
								const SubscriptingRef *sb, plllvm_value *out);
static void subscript_access(plllvm_expr_env *env, plllvm_ir *ir,
							 const SubscriptingRef *sb,
							 const plllvm_value *container,
							 const plllvm_value *sub, const plllvm_value *value,
							 plllvm_value *out);
static bool call_check(plllvm_expr_env *base, const Node *node);
static void call_emit(plllvm_expr_env *base, plllvm_ir *ir, const Node *node,
					  const plllvm_value *args, int nargs, plllvm_value *out);
static const char *bare_emit(plllvm_expr_env *base, plllvm_ir *ir, Oid funcid,
							 const char *const *args, int nargs);
static bool cast_pinned(Oid srctype, Oid dsttype);
static Const *cast_fold(Expr *cast_tree, const Const *src, Oid dsttype);
static bool cast_has_io(Node *node, void *context);
static Node *cast_bind(Node *node, void *context);
static bool funcs_walker(Node *node, List **funcs);
static bool params_walker(Node *node, PjParams *ctx);
static void unbox(plllvm_ir *ir, const char *datum, const char *isnull,
				  Oid type, plllvm_value *out);
static PjPath expr_path(PjEmit *em, const PjExpr *pe);
static void boxed_value(PjEmit *em, int index, const PjExpr *pe,
						const char **datum, const char **isnull);
static void spill_params(PjEmit *em, const char *params, const Bitmapset *set,
						 int rw);
static bool funcs_callback(Oid funcid, void *context);
static const char *harvest_expr(PLpgSQL_function *func, PjHarvest *h,
								PjEnv *env, PjExpr *pe, List **funcs);
static const char *harvest_sql(PLpgSQL_function *func, PjHarvest *h,
							   PjExpr *pe);
static PLpgSQL_var *arg_var(PLpgSQL_function *func, int dno);
static PLpgSQL_var *pj_var(PjHarvest *h, PLpgSQL_function *func, int dno);
static const char *case_view(PLpgSQL_function *func, PjHarvest *h,
							 const PjExpr *pe);
static bool case_param_walker(Node *node, Bitmapset **found);
static bool byref_type(Oid typid);
static bool user_walker(Node *node, void *context);
static Param *rw_param(PLpgSQL_expr *expr, Expr *tree, int paramid);
static bool fold_array_ok(PjExpr *pe);
static Const *fold_array_in(PjExpr *pe);
static bool cast_cannot_raise(Oid srctype, Oid dsttype);
static bool cast_numeric_typmod(const PjExpr *pe);

static void emit_stmts(PjEmit *em, List *stmts);
static void emit_stmt(PjEmit *em, PLpgSQL_stmt *stmt);
static void emit_block(PjEmit *em, PLpgSQL_stmt_block *block);
static void emit_assign(PjEmit *em, PLpgSQL_stmt_assign *stmt);
static void emit_assign_field(PjEmit *em, PLpgSQL_stmt_assign *stmt);
static const char *field_target_reason(PLpgSQL_function *func, int dno);
static void emit_assign_expr(PjEmit *em, PLpgSQL_var *var, int dno,
							 const void *owner);
static void emit_execsql(PjEmit *em, PLpgSQL_stmt_execsql *stmt);
static void emit_sql(PjEmit *em, PLpgSQL_expr *expr,
					 PLpgSQL_stmt_execsql *stmt);
static void emit_deopt(PjEmit *em, int index);
static void emit_case(PjEmit *em, PLpgSQL_stmt_case *stmt);
static void case_discard(PjEmit *em, PLpgSQL_var *var);
static void emit_if(PjEmit *em, PLpgSQL_stmt_if *stmt);
static void skip_dead(PjEmit *em);
static void emit_loop(PjEmit *em, PLpgSQL_stmt *stmt);
static void emit_fori(PjEmit *em, PLpgSQL_stmt_fori *stmt);
static void emit_fors(PjEmit *em, PLpgSQL_stmt_fors *stmt);
static void emit_into_store(PjEmit *em, PLpgSQL_row *row, int index);
static void fors_close_crossed(PjEmit *em, PjFrame *target);
static void emit_exit(PjEmit *em, PLpgSQL_stmt_exit *stmt);
static void emit_return(PjEmit *em, PLpgSQL_stmt_return *stmt);
static void return_row(PjEmit *em, const char **datum);
static void return_trigger(PjEmit *em, const char **datum, const char *isnull);
static void return_tuple(PjEmit *em, const char **datum, const char *isnull,
						 Oid type);
static void emit_raise(PjEmit *em, PLpgSQL_stmt_raise *stmt);
static const char *raise_string(PjEmit *em, const char *str);
static void raise_text(PjEmit *em, const char *text);
static void raise_param(PjEmit *em, PLpgSQL_expr *expr);
static void emit_body(PjEmit *em, List *body, int stmtid);
static bool cond_may_raise(PjEmit *em);
static bool may_raise(Node *node, void *context);
static void expr_value(PjEmit *em, const void *owner, const char **datum,
					   const char **isnull);
static const char *expr_taken(PjEmit *em, const void *owner);
static void store_var(PjEmit *em, int dno, const char *datum,
					  const char *isnull);
static void held_reset(PjEmit *em);
static void assign_var(PjEmit *em, PLpgSQL_var *var, const char *datum,
					   const char *isnull, bool evaluated);
static void check_not_null(PjEmit *em, PLpgSQL_var *var, const char *isnull);
static void for_check(PjEmit *em, const char *failed, PjForError what);
static void site_done(PjEmit *em, int index, const PjExpr *pe);
static void set_found(PjEmit *em, bool value);
static void set_pos(PjEmit *em, int index);
static void stmt_enter(PjEmit *em, PLpgSQL_stmt *stmt);
static void poll(PjEmit *em, int stmtid);
static void poll_if_boxed(PjEmit *em, int boxed0);
static void begin_block(PjEmit *em, const char *label);
static void branch(PjEmit *em, const char *label);
static void branch_if(PjEmit *em, const char *cond, const char *yes,
					  const char *no);
static void reopen(PjEmit *em);
static const char *field_ptr(plllvm_ir *ir, const char *base, size_t offset);


/* the variables of an INTO or a FOR are scalars we keep in a slot */
static const char *
row_targets_reason(PjScopeWalk *w, PLpgSQL_function *func, PLpgSQL_row *row)
{
	for (int i = 0; i < row->nfields; i++)
	{
		const char *reason = var_reason(func, row->varnos[i]);

		if (reason != NULL)
			return reason;
		if (bms_is_member(row->varnos[i], w->case_vars))
			return "datum:case variable";
	}
	return NULL;
}

/*
 * What the function does, as far as this translator goes
 *
 * scope->reason says why a function is out of scope.  exprs are those the
 * run can reach; their planned state is read by plllvm_pj_classify().
 */
void
plllvm_pj_scope(PLpgSQL_function *func, PjScope *scope)
{
	PjScopeWalk w = {func, scope, NIL, 0, NULL, NIL};

	memset(scope, 0, sizeof(PjScope));

	if (func->fn_is_trigger == PLPGSQL_EVENT_TRIGGER ||
		func->fn_prokind != PROKIND_FUNCTION ||
		func->fn_retset || signature_polymorphic(func) ||
		(func->fn_retistuple && func->fn_retisdomain))
	{
		scope->reason = "signature";
		return;
	}

	for (int i = 0; i < func->fn_nargs; i++)
	{
		PLpgSQL_datum *datum = func->datums[func->fn_argvarnos[i]];

		if (datum->dtype != PLPGSQL_DTYPE_VAR)
		{
			scope->reason = "datum:record";
			return;
		}
		if (!((PLpgSQL_var *) datum)->datatype->typbyval &&
			!byref_type(((PLpgSQL_var *) datum)->datatype->typoid))
		{
			scope->reason = psprintf("datum:%s",
									 ((PLpgSQL_var *) datum)->datatype->typname);
			return;
		}
	}

	scope->npos = func->nstatements + 1 + func->ndatums;
	scope->pos = palloc0_array(PjPos, scope->npos);
	for (int i = 0; i < scope->npos; i++)
		scope->pos[i].expr = -1;

	scope->reason = walk_stmt(&w, (PLpgSQL_stmt *) func->action);
}

static const char *
walk_stmts(PjScopeWalk *w, List *stmts)
{
	foreach_ptr(PLpgSQL_stmt, stmt, stmts)
	{
		const char *reason = walk_stmt(w, stmt);

		if (reason != NULL)
			return reason;
		if (stmt_terminal(stmt))
			break;
	}

	return NULL;
}

static const char *
walk_stmt(PjScopeWalk *w, PLpgSQL_stmt *stmt)
{
	PLpgSQL_function *func = w->func;
	const char *reason;

	scope_pos(w, stmt);

	switch (stmt->cmd_type)
	{
		case PLPGSQL_STMT_BLOCK:
			return walk_block(w, (PLpgSQL_stmt_block *) stmt);

		case PLPGSQL_STMT_ASSIGN:
			{
				PLpgSQL_stmt_assign *assign = (PLpgSQL_stmt_assign *) stmt;
				PLpgSQL_var *var;

				if (func->datums[assign->varno]->dtype == PLPGSQL_DTYPE_RECFIELD)
				{
					reason = field_target_reason(func, assign->varno);
					if (reason != NULL)
						return reason;
					scope_expr(w, assign->expr, assign->expr, InvalidOid, -1);
					return NULL;
				}
				reason = var_reason(func, assign->varno);
				if (reason != NULL)
					return reason;
				if (bms_is_member(assign->varno, w->case_vars))
					return "datum:case variable";
				var = (PLpgSQL_var *) func->datums[assign->varno];
				scope_expr(w, assign->expr, assign->expr, var->datatype->typoid,
						   var->datatype->atttypmod);
				return NULL;
			}

		case PLPGSQL_STMT_IF:
			{
				PLpgSQL_stmt_if *ifs = (PLpgSQL_stmt_if *) stmt;
				List	   *outer = w->guards;
				List	   *prior = outer;	/* and no condition so far is true */
				int			idx;

				idx = list_length(w->scope->exprs);
				scope_expr(w, ifs->cond, ifs->cond, BOOLOID, -1);
				w->guards = lappend_int(list_copy(prior), idx * 2 + 1);
				reason = walk_stmts(w, ifs->then_body);
				if (reason != NULL)
					return reason;
				prior = lappend_int(list_copy(prior), idx * 2);
				foreach_ptr(PLpgSQL_if_elsif, elif, ifs->elsif_list)
				{
					w->cur_pos = stmt->stmtid;
					w->guards = prior;
					idx = list_length(w->scope->exprs);
					scope_expr(w, elif->cond, elif->cond, BOOLOID, -1);
					w->guards = lappend_int(list_copy(prior), idx * 2 + 1);
					reason = walk_stmts(w, elif->stmts);
					if (reason != NULL)
						return reason;
					prior = lappend_int(list_copy(prior), idx * 2);
				}
				w->guards = prior;
				reason = walk_stmts(w, ifs->else_body);
				w->guards = outer;
				return reason;
			}

		case PLPGSQL_STMT_LOOP:
		case PLPGSQL_STMT_WHILE:
		case PLPGSQL_STMT_FORI:
			{
				const char *label;
				List	   *body;
				bool		fori = false;

				if (stmt->cmd_type == PLPGSQL_STMT_LOOP)
				{
					label = ((PLpgSQL_stmt_loop *) stmt)->label;
					body = ((PLpgSQL_stmt_loop *) stmt)->body;
				}
				else if (stmt->cmd_type == PLPGSQL_STMT_WHILE)
				{
					PLpgSQL_stmt_while *loop = (PLpgSQL_stmt_while *) stmt;

					label = loop->label;
					body = loop->body;
					scope_expr(w, loop->cond, loop->cond, BOOLOID, -1);
				}
				else
				{
					PLpgSQL_stmt_fori *loop = (PLpgSQL_stmt_fori *) stmt;

					label = loop->label;
					body = loop->body;
					fori = true;
					w->scope->fori = lappend_int(w->scope->fori, stmt->stmtid);
					scope_expr(w, loop->lower, loop->lower, INT4OID, -1);
					scope_expr(w, loop->upper, loop->upper, INT4OID, -1);
					if (loop->step != NULL)
						scope_expr(w, loop->step, loop->step, INT4OID, -1);
				}

				frame_push(&w->frames, label, true, fori);
				reason = walk_stmts(w, body);
				frame_pop(&w->frames);
				return reason;
			}

		case PLPGSQL_STMT_FORS:
			{
				PLpgSQL_stmt_fors *fs = (PLpgSQL_stmt_fors *) stmt;
				PjFrame    *frame;

				/* into scalars, or into a record declared record */
				if (fs->var->dtype == PLPGSQL_DTYPE_REC)
				{
					if (((PLpgSQL_rec *) fs->var)->rectypeid != RECORDOID)
						return "fors:target";
				}
				else
				{
					reason = row_targets_reason(w, func,
												(PLpgSQL_row *) fs->var);
					if (reason != NULL)
						return reason;
				}
				reason = scope_sql(w, fs->query, PJ_SQL_FORS);
				if (reason != NULL)
					return reason;
				((PjExpr *) llast(w->scope->exprs))->fors_stmt = fs;
				frame = frame_push(&w->frames, fs->label, true, false);
				frame->fors = true;
				reason = walk_stmts(w, fs->body);
				frame_pop(&w->frames);
				return reason;
			}

		case PLPGSQL_STMT_EXIT:
			{
				PLpgSQL_stmt_exit *ex = (PLpgSQL_stmt_exit *) stmt;

				if (ex->cond != NULL)
					scope_expr(w, ex->cond, ex->cond, BOOLOID, -1);
				if (frame_find(w->frames, ex->label, !ex->is_exit,
							   NULL) == NULL)
					return "label";
				return NULL;
			}

		case PLPGSQL_STMT_RETURN:
			{
				PLpgSQL_stmt_return *ret = (PLpgSQL_stmt_return *) stmt;

				if (ret->retvarno >= 0 &&
					func->datums[ret->retvarno]->dtype == PLPGSQL_DTYPE_ROW)
				{
					/* the several OUT parameters, the only row a RETURN names */
					if (ret->retvarno != func->out_param_varno)
						return "datum:record";
					return out_row_reason(func, ret->retvarno);
				}
				if (ret->retvarno >= 0 &&
					func->datums[ret->retvarno]->dtype == PLPGSQL_DTYPE_REC)
				{
					PLpgSQL_rec *rec = (PLpgSQL_rec *) func->datums[ret->retvarno];

					/* a record as a composite result, which has no expression */
					if (!func->fn_retistuple || rec->rectypeid != RECORDOID)
						return "datum:record";
					return NULL;
				}
				if (ret->retvarno >= 0)
				{
					PLpgSQL_var *var = arg_var(func, ret->retvarno);

					/* a variable is no row: PL/pgSQL raises that */
					if (var == NULL || bms_is_member(ret->retvarno, w->case_vars) ||
						func->fn_is_trigger == PLPGSQL_DML_TRIGGER)
						return "datum:record";
					scope_expr(w, ret, NULL, func->fn_rettype, -1);
					((PjExpr *) llast(w->scope->exprs))->retvarno =
						ret->retvarno;
				}
				else if (ret->expr != NULL)
				{
					/*
					 * A composite result is converted to the declared type
					 * after the evaluation, so the expression has no target
					 */
					scope_expr(w, ret->expr, ret->expr,
							   func->fn_retistuple ? InvalidOid : func->fn_rettype,
							   -1);
					((PjExpr *) llast(w->scope->exprs))->ret_tuple =
						func->fn_retistuple;
				}
				return NULL;
			}

		case PLPGSQL_STMT_RAISE:
			{
				PLpgSQL_stmt_raise *raise = (PLpgSQL_stmt_raise *) stmt;

				if (raise->options != NIL)
					return "statement:RAISE USING";
				/* the value of a parameter is printed as it is */
				foreach_ptr(PLpgSQL_expr, param, raise->params)
					scope_expr(w, param, param, InvalidOid, -1);

				/*
				 * A message is sent, or an output function ran before a later
				 * parameter that a deopt could run again; whether it is
				 * silent is not for us to say.
				 */
				if (!raise_terminal(raise) || list_length(raise->params) > 1)
					w->scope->has_notice = true;
				return NULL;
			}

		case PLPGSQL_STMT_CASE:
			{
				PLpgSQL_stmt_case *cs = (PLpgSQL_stmt_case *) stmt;
				int			sel = -1;

				/*
				 * A simple CASE keeps its value in a variable of the
				 * function, which has the type of the value (exec_stmt_case)
				 */
				if (cs->t_expr != NULL)
				{
					scope_expr(w, cs->t_expr, cs->t_expr, InvalidOid, -1);
					sel = list_length(w->scope->exprs) - 1;
					((PjExpr *) llast(w->scope->exprs))->case_var = cs->t_varno;
					w->case_vars = bms_add_member(w->case_vars, cs->t_varno);
				}
				{
					/* a searched CASE has arms as an IF has */
					List	   *outer = w->guards;
					List	   *prior = outer;

					foreach_ptr(PLpgSQL_case_when, cwt, cs->case_when_list)
					{
						int			idx = list_length(w->scope->exprs);

						w->cur_pos = stmt->stmtid;
						w->guards = prior;
						scope_expr(w, cwt->expr, cwt->expr, BOOLOID, -1);
						((PjExpr *) llast(w->scope->exprs))->case_sel = sel;
						if (sel < 0)
							w->guards = lappend_int(list_copy(prior), idx * 2 + 1);
						reason = walk_stmts(w, cwt->stmts);
						if (reason != NULL)
							return reason;
						if (sel < 0)
							prior = lappend_int(list_copy(prior), idx * 2);
					}
					w->guards = prior;
					reason = walk_stmts(w, cs->else_stmts);
					w->guards = outer;
					return reason;
				}
			}

		case PLPGSQL_STMT_PERFORM:
			{
				PLpgSQL_stmt_perform *perform = (PLpgSQL_stmt_perform *) stmt;

				return scope_sql(w, perform->expr, PJ_SQL_PERFORM);
			}

		case PLPGSQL_STMT_EXECSQL:
			{
				PLpgSQL_stmt_execsql *sql = (PLpgSQL_stmt_execsql *) stmt;
				PLpgSQL_row *row;
				PLpgSQL_var *var;

				/* a statement with no INTO is SPI's, as PERFORM is */
				if (!sql->into)
					return scope_sql(w, sql->sqlstmt, PJ_SQL_EXECSQL);

				/* the variables of an INTO are scalars we keep in a slot */
				if (sql->target == NULL ||
					sql->target->dtype != PLPGSQL_DTYPE_ROW)
					return "datum:record";
				row = (PLpgSQL_row *) sql->target;
				reason = row_targets_reason(w, func, row);
				if (reason != NULL)
					return reason;

				/*
				 * A query into one variable that PL/pgSQL evaluates as an
				 * expression, if its plan says it is one, runs without SPI;
				 * which it is, is for classify() to say.  The others are
				 * SPI's.
				 */
				if (row->nfields == 1)
				{
					var = (PLpgSQL_var *) func->datums[row->varnos[0]];
					scope_expr(w, sql->sqlstmt, sql->sqlstmt,
							   var->datatype->typoid, var->datatype->atttypmod);
					((PjExpr *) llast(w->scope->exprs))->into_sql = true;
				}
				else
				{
					reason = scope_sql(w, sql->sqlstmt, PJ_SQL_EXECSQL);
					if (reason != NULL)
						return reason;
				}
				((PjExpr *) llast(w->scope->exprs))->stmt = sql;
				return NULL;
			}

		default:
			return psprintf("statement:%s", plllvm_pj_stmt_typename(stmt));
	}
}

static const char *
walk_block(PjScopeWalk *w, PLpgSQL_stmt_block *block)
{
	PLpgSQL_function *func = w->func;
	const char *reason;

	if (block->exceptions != NULL)
		return "exception block";

	for (int i = 0; i < block->n_initvars; i++)
	{
		int			dno = block->initvarnos[i];
		PLpgSQL_var *var;
		PjPos	   *pos = &w->scope->pos[func->nstatements + 1 + dno];

		/* a record without a default starts as NULL, which cannot fail */
		if (func->datums[dno]->dtype == PLPGSQL_DTYPE_REC &&
			((PLpgSQL_rec *) func->datums[dno])->rectypeid == RECORDOID &&
			((PLpgSQL_rec *) func->datums[dno])->default_val == NULL)
			continue;

		reason = var_reason(func, dno);
		if (reason != NULL)
			return reason;

		var = (PLpgSQL_var *) func->datums[dno];
		pos->lineno = var->lineno;
		pos->text = PJ_INIT_TEXT;
		w->cur_pos = func->nstatements + 1 + dno;
		if (var->default_val != NULL)
			scope_expr(w, var->default_val, var->default_val,
					   var->datatype->typoid, var->datatype->atttypmod);
	}

	if (block->label != NULL)
		frame_push(&w->frames, block->label, false, false);
	reason = walk_stmts(w, block->body);
	if (block->label != NULL)
		frame_pop(&w->frames);

	return reason;
}

/*
 * Why the variable cannot be declared or assigned here: its Datum must be
 * one we can keep in a slot, and a domain checks its value at every
 * assignment.  Reading one is another matter (arg_var).
 */
static const char *
var_reason(PLpgSQL_function *func, int dno)
{
	PLpgSQL_var *var;

	if (dno < 0 || dno >= func->ndatums ||
		func->datums[dno]->dtype != PLPGSQL_DTYPE_VAR)
		return "datum:record";

	var = (PLpgSQL_var *) func->datums[dno];
	if ((!var->datatype->typbyval && !byref_type(var->datatype->typoid)) ||
		var->datatype->typtype == TYPTYPE_DOMAIN)
		return psprintf("datum:%s", var->datatype->typname);

	return NULL;
}

/*
 * Why a field of a record cannot be assigned: a record that is not declared
 * with a type has the fields of the row it holds, which the helper looks up
 * at each call, and a system column is no target
 */
static const char *
field_target_reason(PLpgSQL_function *func, int dno)
{
	PLpgSQL_recfield *field = (PLpgSQL_recfield *) func->datums[dno];
	PLpgSQL_rec *rec = (PLpgSQL_rec *) func->datums[field->recparentno];

	if (rec->rectypeid != RECORDOID)
		return "datum:record field";
	if (SystemAttributeByName(field->fieldname) != NULL)
		return "datum:system column";
	return NULL;
}

/*
 * Why the row of the OUT parameters cannot be the result: each of them must
 * be a variable that var_reason() accepts, since the result is formed from
 * their slots
 */
static const char *
out_row_reason(PLpgSQL_function *func, int dno)
{
	PLpgSQL_row *row = (PLpgSQL_row *) func->datums[dno];

	for (int i = 0; i < row->nfields; i++)
	{
		const char *reason = var_reason(func, row->varnos[i]);

		if (reason != NULL)
			return reason;
	}
	return NULL;
}

static void
scope_pos(PjScopeWalk *w, PLpgSQL_stmt *stmt)
{
	PjPos	   *pos = &w->scope->pos[stmt->stmtid];

	pos->lineno = stmt->lineno;
	pos->stmt = plllvm_pj_stmt_typename(stmt);
	w->cur_pos = stmt->stmtid;
}

static void
scope_expr(PjScopeWalk *w, const void *owner, PLpgSQL_expr *expr,
		   Oid dsttype, int32 dsttypmod)
{
	PjExpr	   *pe = palloc0_object(PjExpr);

	pe->expr = expr;
	pe->owner = owner;
	pe->retvarno = -1;
	pe->rw = -1;
	pe->dsttype = dsttype;
	pe->dsttypmod = dsttypmod;
	pe->pos = w->cur_pos;
	pe->case_var = -1;
	pe->case_sel = -1;
	pe->guards = w->guards;
	w->scope->exprs = lappend(w->scope->exprs, pe);
}

/*
 * A statement that SPI runs on the plan of PL/pgSQL.  Under use_column a
 * re-analysis can bind a name to a variable that was a column (pl_comp.c), so
 * the list of parameters we built could be one short.
 */
static const char *
scope_sql(PjScopeWalk *w, PLpgSQL_expr *expr, PjSqlKind kind)
{
	if (w->func->resolve_option == PLPGSQL_RESOLVE_COLUMN)
		return "variable_conflict";

	scope_expr(w, expr, expr, InvalidOid, -1);
	((PjExpr *) llast(w->scope->exprs))->sql_kind = kind;
	return NULL;
}

/*
 * Nothing after a RETURN, a RAISE that raises, or an EXIT or CONTINUE with no
 * condition, runs
 */
static bool
stmt_terminal(PLpgSQL_stmt *stmt)
{
	return stmt->cmd_type == PLPGSQL_STMT_RETURN ||
		(stmt->cmd_type == PLPGSQL_STMT_EXIT &&
		 ((PLpgSQL_stmt_exit *) stmt)->cond == NULL) ||
		(stmt->cmd_type == PLPGSQL_STMT_RAISE &&
		 raise_terminal((PLpgSQL_stmt_raise *) stmt));
}

/*
 * RAISE at ERROR does not return, and neither does one with nothing to raise,
 * which re-throws the error of a handler: a function with no EXCEPTION block
 * has none.
 */
static bool
raise_terminal(PLpgSQL_stmt_raise *stmt)
{
	return stmt->elog_level >= ERROR || raise_bare(stmt);
}

static bool
raise_bare(PLpgSQL_stmt_raise *stmt)
{
	return stmt->condname == NULL && stmt->message == NULL &&
		stmt->options == NIL;
}

/*
 * The frame an EXIT or CONTINUE names, as the loops and blocks of PL/pgSQL
 * find it: an unlabeled one belongs to the innermost loop, a labeled one to
 * the innermost with that label, but CONTINUE never stops at a block.
 * *crossed_for, if given, says whether a FOR over integers lies between,
 * which sets FOUND on the way out.
 */
static PjFrame *
frame_push(List **frames, const char *label, bool loop, bool fori)
{
	PjFrame    *frame = palloc0_object(PjFrame);

	frame->label = label;
	frame->loop = loop;
	frame->fori = fori;
	*frames = lcons(frame, *frames);
	return frame;
}

static void
frame_pop(List **frames)
{
	*frames = list_delete_first(*frames);
}

static PjFrame *
frame_find(List *frames, const char *label, bool loop_only, bool *crossed_for)
{
	if (crossed_for != NULL)
		*crossed_for = false;

	foreach_ptr(PjFrame, frame, frames)
	{
		if (label == NULL ? frame->loop :
			(frame->label != NULL && strcmp(frame->label, label) == 0 &&
			 (frame->loop || !loop_only)))
			return frame;
		if ((frame->fori || frame->fors) && crossed_for != NULL)
			*crossed_for = true;
	}

	return NULL;
}

/*
 * Is a type of the signature polymorphic?  plpgsql_compile() keeps one
 * struct per signature, so the actual types of a call would be fixed
 */
static bool
signature_polymorphic(PLpgSQL_function *func)
{
	Oid		   *argtypes;
	int			nargs;
	Oid			rettype = get_func_signature(func->fn_oid, &argtypes, &nargs);

	if (IsPolymorphicType(rettype))
		return true;
	for (int i = 0; i < nargs; i++)
	{
		if (IsPolymorphicType(argtypes[i]))
			return true;
	}
	return false;
}

/*
 * Does funccache keep a struct per argument types of the function?  It does
 * for a polymorphic one, and for RECORD arguments, which it replaces with the
 * type of the actual argument (cfunc_resolve_polymorphic_argtypes).
 */
bool
plllvm_pj_per_argtypes(PLpgSQL_function *func)
{
	Oid		   *argtypes;
	int			nargs;
	bool		per = IsPolymorphicType(get_func_signature(func->fn_oid,
														   &argtypes, &nargs));

	for (int i = 0; i < nargs; i++)
		per |= IsPolymorphicType(argtypes[i]) || argtypes[i] == RECORDOID ||
			argtypes[i] == RECORDARRAYOID;
	pfree(argtypes);
	return per;
}

/*
 * Does a tree have more than an event decides?  What it decides has TG_OP,
 * TG_WHEN and TG_LEVEL, and constants, in comparisons of text and the logic of
 * them, which cannot raise.
 */
static bool
fold_unfit(Node *node, const PjFold *fold)
{
	Oid			funcid = InvalidOid;

	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_Const:
		case T_BoolExpr:
		case T_RelabelType:
		case T_ArrayExpr:
			break;
		case T_Param:
			{
				Param	   *p = (Param *) node;

				if (p->paramkind != PARAM_EXTERN)
					return true;
				for (int k = 0; k < 3; k++)
					if (p->paramid - 1 == fold->dno[k])
						return false;
				return true;
			}
		case T_OpExpr:
			funcid = ((OpExpr *) node)->opfuncid;
			if (!OidIsValid(funcid))
				funcid = get_opcode(((OpExpr *) node)->opno);
			if (funcid != F_TEXTEQ && funcid != F_TEXTNE)
				return true;
			break;
		case T_ScalarArrayOpExpr:
			funcid = ((ScalarArrayOpExpr *) node)->opfuncid;
			if (!OidIsValid(funcid))
				funcid = get_opcode(((ScalarArrayOpExpr *) node)->opno);
			if (funcid != F_TEXTEQ && funcid != F_TEXTNE)
				return true;
			break;
		default:
			return true;
	}
	return expression_tree_walker(node, fold_unfit, (void *) fold);
}

static Node *
fold_bind(Node *node, const PjFold *fold)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Param))
	{
		Param	   *p = (Param *) node;

		for (int k = 0; k < 3; k++)
			if (p->paramid - 1 == fold->dno[k])
				return (Node *) makeConst(p->paramtype, p->paramtypmod,
										  p->paramcollid, -1, fold->val[k],
										  false, false);
	}
	return expression_tree_mutator(node, fold_bind, (void *) fold);
}

/*
 * What a boolean tree comes to under an event, or NULL where the event does
 * not decide it.  An AND or OR that has more than that in it is decided by an
 * argument that ends its evaluation (false for AND, true for OR) when every
 * argument before that one is decided as well: the executor takes them in
 * order, and one that may raise must not be passed over.
 */
static Const *
fold_value(Node *node, const PjFold *fold)
{
	BoolExpr   *b = (BoolExpr *) node;

	if (!fold_unfit(node, fold))
	{
		Node	   *result = eval_const_expressions(NULL, fold_bind(node, fold));

		return IsA(result, Const) ? (Const *) result : NULL;
	}
	if (!IsA(node, BoolExpr) || b->boolop == NOT_EXPR)
		return NULL;
	foreach_ptr(Node, arg, b->args)
	{
		Const	   *c = fold_value(arg, fold);

		if (c == NULL)
			break;
		if (!c->constisnull &&
			DatumGetBool(c->constvalue) == (b->boolop == OR_EXPR))
			return c;
	}
	return NULL;
}

/*
 * The value of a condition under an event, 1 or 0 (NULL is false, as IF
 * takes it), or -1 where it is not decided by the event
 */
static int8
fold_cond(Expr *tree, const PjFold *fold)
{
	Const	   *c;

	if (tree == NULL || exprType((Node *) tree) != BOOLOID)
		return -1;
	c = fold_value((Node *) tree, fold);
	if (c == NULL)
		return -1;
	return !c->constisnull && DatumGetBool(c->constvalue);
}

/* is the expression in an arm that a condition of the event excludes */
static bool
expr_dead(const PjExpr *pe, const int8 *folds)
{
	foreach_int(g, pe->guards)
	{
		if (folds[g / 2] >= 0 && folds[g / 2] != (g & 1))
			return true;
	}
	return false;
}

/*
 * An expression whose cached plan is stale counts as not planned: no tree is
 * read, and the interpreter replans it at its next evaluation.  The variable
 * of a RETURN has no plan to wait for.  In a trigger function an expression
 * in an arm that the event excludes (fold) is not counted as one.
 */
void
plllvm_pj_classify(PjScope *scope, const PjFold *fold)
{
	int8	   *folds = palloc(sizeof(int8) * Max(list_length(scope->exprs), 1));

	scope->nstale = 0;
	foreach_ptr(PjExpr, pe, scope->exprs)
	{
		PLpgSQL_expr *expr = pe->expr;
		bool		dead = false;

		folds[foreach_current_index(pe)] = -1;
		if (fold != NULL)
			dead = expr_dead(pe, folds);

		if (expr == NULL)
		{
			pe->h1 = PJ_H1_READY;
			continue;
		}

		/*
		 * A query into one variable is an expression if its plan says so, and
		 * the interpreter's own SPI statement if not.  A query that is not
		 * simple stays so, but a simple one can become not simple when
		 * PL/pgSQL plans it again (exec_save_simple_expr() runs after each
		 * replan); the guard of its plan then misses and the function is
		 * translated again, with the statement for SPI.
		 */
		if (pe->into_sql && expr->plan != NULL && expr->expr_simple_expr == NULL)
		{
			pe->into_sql = false;
			pe->sql_kind = PJ_SQL_EXECSQL;
		}

		if (pe->sql_kind != PJ_SQL_NONE)
		{
			/*
			 * SPI analyses again by itself, but the trees of a plan that is
			 * stale are not ours to read
			 */
			if (expr->plan == NULL)
				pe->h1 = PJ_H1_UNPLANNED;
			else if (!((CachedPlanSource *)
					   linitial(SPI_plan_get_plan_sources(expr->plan)))->is_valid)
			{
				pe->h1 = PJ_H1_UNPLANNED;
				if (!dead)
					scope->nstale++;
			}
			else
				pe->h1 = PJ_H1_SQL;
		}
		else if (expr->plan == NULL)
			pe->h1 = PJ_H1_UNPLANNED;
		else if (expr->expr_simple_expr == NULL)
			pe->h1 = PJ_H1_NOT_SIMPLE;
		else if (expr->expr_simple_plan == NULL ||
				 !CachedPlanIsSimplyValid(expr->expr_simple_plansource,
										  expr->expr_simple_plan, NULL))
			pe->h1 = PJ_H1_UNPLANNED;
		else
			pe->h1 = PJ_H1_READY;

		/*
		 * A WHEN is read against the type of its selector's value, which only
		 * a selector that is planned has
		 */
		if (pe->h1 == PJ_H1_READY && pe->case_sel >= 0 &&
			((PjExpr *) list_nth(scope->exprs, pe->case_sel))->h1 != PJ_H1_READY)
			pe->h1 = PJ_H1_UNPLANNED;

		if (fold != NULL && pe->h1 == PJ_H1_READY)
			folds[foreach_current_index(pe)] = fold_cond(expr->expr_simple_expr, fold);

		switch (pe->h1)
		{
			case PJ_H1_READY:
			case PJ_H1_SQL:
				scope->nready++;
				break;
			case PJ_H1_UNPLANNED:
				if (!dead)
					scope->nunplanned++;
				break;
			case PJ_H1_NOT_SIMPLE:
				scope->nnotsimple++;
				break;
		}
	}
}

/*
 * Copy what the code depends on into h, and decide how the value of each
 * expression is computed.  Returns the reason to decline the function, or
 * NULL.  The caller is in a temporary context; h->cxt takes the copies.
 */
const char *
plllvm_pj_harvest(PLpgSQL_function *func, const PjScope *scope, PjHarvest *h)
{
	MemoryContext oldcxt;
	PjEnv		env;
	List	   *funcs = NIL;
	const char *reason = NULL;
	Bitmapset  *case_vars = NULL;
	int			nextra = 0;
	int		   *build_pos;
	int			nexpr = 0;

	env_init(&env, func, h);

	/* before anything reads a datum: a simple CASE's variable has its type */
	foreach_ptr(PjExpr, pe, scope->exprs)
	{
		if (pe->case_var < 0)
			continue;
		case_vars = bms_add_member(case_vars, pe->case_var);
		if (pe->h1 == PJ_H1_READY)
		{
			reason = case_view(func, h, pe);
			if (reason != NULL)
				return reason;
		}
	}

	oldcxt = MemoryContextSwitchTo(h->cxt);
	/* then a copy of its statement's for each expression, naming it */
	h->nbase = scope->npos;
	h->has_notice = scope->has_notice;
	foreach_ptr(PjExpr, pe, scope->exprs)
		nextra += pe->into_sql;
	h->npos = scope->npos + list_length(scope->exprs) + nextra + 1;
	h->pos = palloc_array(PjPos, h->npos);
	build_pos = palloc_array(int, list_length(scope->exprs));
	memcpy(h->pos, scope->pos, sizeof(PjPos) * scope->npos);
	nextra = 0;
	for (int i = 0; i < list_length(scope->exprs); i++)
	{
		PjExpr	   *pe = list_nth(scope->exprs, i);

		h->pos[scope->npos + i] = scope->pos[pe->pos];
		h->pos[scope->npos + i].expr = i;
		build_pos[i] = pe->pos;
		if (pe->into_sql)
		{
			/*
			 * The query is part of the context while the expression is
			 * evaluated, not at the cast or the assignment after it. Building
			 * the executor state belongs to the evaluation and names no
			 * expression.
			 */
			h->pos[scope->npos + i].sql = pstrdup(pe->expr->query);
			build_pos[i] = scope->npos + list_length(scope->exprs) + nextra;
			h->pos[build_pos[i]] = scope->pos[pe->pos];
			h->pos[build_pos[i]].expr = -1;
			h->pos[build_pos[i]].sql = h->pos[scope->npos + i].sql;
			nextra++;
		}
	}

	/*
	 * The exit of the function, last so that the positions of the other
	 * statements are those of a function that has no result to convert
	 */
	h->exit_pos = h->npos - 1;
	memset(&h->pos[h->exit_pos], 0, sizeof(PjPos));
	h->pos[h->exit_pos].text = func->fn_is_trigger == PLPGSQL_DML_TRIGGER ?
		PJ_TRIG_EXIT_TEXT : PJ_EXIT_TEXT;
	h->pos[h->exit_pos].expr = -1;
	h->fori = list_copy(scope->fori);
	h->rettype = func->fn_rettype;
	h->func = func;
	for (int dno = 0; dno < func->ndatums; dno++)
		h->has_rec |= func->datums[dno]->dtype == PLPGSQL_DTYPE_REC;
	h->trig = func->fn_is_trigger == PLPGSQL_DML_TRIGGER;
	if (func->out_param_varno >= 0 &&
		func->datums[func->out_param_varno]->dtype == PLPGSQL_DTYPE_ROW)
		h->rowdesc = CreateTupleDescCopy(((PLpgSQL_row *)
										  func->datums[func->out_param_varno])->rowtupdesc);
	h->ndatums = func->ndatums;
	h->nparams = 2 * func->ndatums;
	h->ptypes = palloc0_array(Oid, h->nparams);
	for (int dno = 0; dno < func->ndatums; dno++)
	{
		PLpgSQL_var *var = pj_var(h, func, dno);

		if (var != NULL)
			h->ptypes[dno] = h->ptypes[func->ndatums + dno] =
				var->datatype->typoid;
	}
	MemoryContextSwitchTo(oldcxt);

	foreach_ptr(PjExpr, pe, scope->exprs)
	{
		PjExpr	   *copy = MemoryContextAlloc(h->cxt, sizeof(PjExpr));

		*copy = *pe;
		copy->build_pos = build_pos[nexpr++];
		oldcxt = MemoryContextSwitchTo(h->cxt);
		copy->guards = list_copy(pe->guards);
		MemoryContextSwitchTo(oldcxt);
		if (pe->h1 == PJ_H1_READY)
		{
			oldcxt = MemoryContextSwitchTo(h->cxt);
			if (pe->expr != NULL)
			{
				PLpgSQL_expr *expr = pe->expr;

				copy->tree = copyObject(expr->expr_simple_expr);
				copy->type = expr->expr_simple_type;
				copy->typmod = expr->expr_simple_typmod;
				copy->plansource = expr->expr_simple_plansource;
				copy->plan = expr->expr_simple_plan;
				copy->generation = expr->expr_simple_plan->generation;
				copy->need = expr->expr_simple_mutable && !func->fn_readonly;
			}
			else
			{
				PLpgSQL_var *var = pj_var(h, func, pe->retvarno);
				Param	   *p = makeNode(Param);

				p->paramkind = PARAM_EXTERN;
				p->paramid = pe->retvarno + 1;
				p->paramtype = var->datatype->typoid;
				p->paramtypmod = -1;
				copy->tree = (Expr *) p;
				copy->type = p->paramtype;
				copy->typmod = -1;
			}
			MemoryContextSwitchTo(oldcxt);

			/* 0 is a datum: only rw_param() below may set this */
			copy->rw = -1;
			if (reason == NULL)
				reason = harvest_expr(func, h, &env, copy, &funcs);

			/*
			 * The variable of a simple CASE is read by its WHENs, with the
			 * type of the selector, and by nothing else
			 */
			if (reason == NULL && case_vars != NULL)
			{
				Bitmapset  *found = NULL;

				case_param_walker((Node *) copy->tree, &found);
				if (copy->case_sel >= 0)
				{
					PjExpr	   *sel = list_nth(scope->exprs, copy->case_sel);

					found = bms_del_member(found, sel->case_var);
				}
				if (bms_overlap(found, case_vars))
					reason = "datum:case variable";
			}

			/*
			 * The one Param that may change the target in place.  A compiled
			 * store has it too, though it is not given to the executor: the
			 * code of pj_codegen = boxed is the same tree, and without the
			 * twin it would copy the array at every store.
			 */
			if (reason == NULL && pe->expr != NULL &&
				(copy->path == PJ_PATH_BOXED || copy->path == PJ_PATH_NATIVE) &&
				pe->expr->target_param >= 0)
			{
				PLpgSQL_var *target = pj_var(h, func, pe->expr->target_param);
				Param	   *rw = NULL;

				if (target != NULL && target->datatype->typisarray)
					rw = rw_param(pe->expr, copy->tree,
								  pe->expr->target_param + 1);
				if (rw != NULL)
				{
					rw->paramid = func->ndatums + pe->expr->target_param + 1;
					copy->rw = pe->expr->target_param;
				}
			}
		}
		else if (pe->h1 == PJ_H1_SQL)
		{
			if (reason == NULL)
				reason = harvest_sql(func, h, copy);
		}
		else
			h->nunplanned++;

		oldcxt = MemoryContextSwitchTo(h->cxt);
		h->exprs = lappend(h->exprs, copy);
		MemoryContextSwitchTo(oldcxt);
	}

	oldcxt = MemoryContextSwitchTo(h->cxt);
	h->funcids = list_copy(funcs);
	MemoryContextSwitchTo(oldcxt);

	return reason;
}

/*
 * An SQL statement: the datums it names must be variables we keep in a slot,
 * or fields of records
 */
static const char *
harvest_sql(PLpgSQL_function *func, PjHarvest *h, PjExpr *pe)
{
	int			dno = -1;

	/* a query into one variable gets here without scope_sql() */
	if (func->resolve_option == PLPGSQL_RESOLVE_COLUMN)
		return "variable_conflict";

	while ((dno = bms_next_member(pe->expr->paramnos, dno)) >= 0)
	{
		PLpgSQL_datum *datum = func->datums[dno];

		/* a record as a whole is not admitted as a parameter yet */
		if (datum->dtype == PLPGSQL_DTYPE_RECFIELD ||
			datum->dtype == PLPGSQL_DTYPE_PROMISE)
			continue;
		if (pj_var(h, func, dno) == NULL)
		{
			if (datum->dtype == PLPGSQL_DTYPE_VAR)
				return psprintf("datum:%s",
								((PLpgSQL_var *) datum)->datatype->typname);
			return "datum:record";
		}
	}
	return plllvm_pj_sql_harvest(func, h, pe);
}

/*
 * How the value of one expression is computed and converted, decided
 * against the type of the value as exec_cast_value() is.  A conversion
 * compiles only if it cannot raise, or is the typmod of a numeric; the guard
 * of its cast is kept even when it needs no code.
 */
static const char *
harvest_expr(PLpgSQL_function *func, PjHarvest *h, PjEnv *env, PjExpr *pe,
			 List **funcs)
{
	Expr	   *tree = pe->tree;
	bool		move = false;
	bool		null_const = false;
	bool		dst_domain;
	bool		pinned;
	bool		typmod_cast;
	Expr	   *cast_tree;
	plllvm_repr repr;
	StringInfoData key;
	StringInfoData facts;
	const char *why = NULL;
	MemoryContext oldcxt;

	if (IsA(tree, Param))
	{
		Param	   *p = (Param *) tree;
		PLpgSQL_var *var = p->paramkind == PARAM_EXTERN ?
			pj_var(h, func, p->paramid - 1) : NULL;

		move = var != NULL && var->datatype->typoid == p->paramtype &&
			(!var->datatype->typisarray || pe->retvarno >= 0);
	}
	else if (IsA(tree, Const))
	{
		Const	   *c = (Const *) tree;

		/* a constant of a type passed by reference is copied at the store */
		move = c->constisnull || c->constbyval || byref_type(c->consttype);
		null_const = c->constisnull;
	}

	if (move)
		pe->path = PJ_PATH_MOVE;
	else if (IsA(tree, Param) && record_param(func, (Param *) tree))
		pe->path = PJ_PATH_DATUM;
	else
	{
		PjParams	params = {func, h, NULL};

		initStringInfo(&key);
		initStringInfo(&facts);
		env->need = pe->need;
		env->ncalls = 0;
		env->nfetch = 0;
		env->target = pe->expr != NULL ? pe->expr->target_param : -1;
		pe->path = plllvm_expr_check(tree, &env->base, &key, &facts, &why) ?
			PJ_PATH_NATIVE : PJ_PATH_BOXED;
		if (contain_volatile_functions((Node *) tree))
			return "volatile callee";
		if (pe->path == PJ_PATH_NATIVE)
		{
			pe->ncalls = env->ncalls;
			pe->elem_fetch = env->nfetch > 0;
			pe->elem_store = IsA(tree, SubscriptingRef) &&
				((SubscriptingRef *) tree)->refassgnexpr != NULL;
		}

		/* a tree for the executor reads the datums by number */
		if (params_walker((Node *) tree, &params))
			return "node";
		oldcxt = MemoryContextSwitchTo(h->cxt);
		pe->params = bms_copy(params.ids);
		MemoryContextSwitchTo(oldcxt);
	}
	funcs_walker((Node *) tree, funcs);

	/*
	 * A value that is no row is PL/pgSQL's error to raise, unless it is a
	 * NULL, which it returns as it is
	 */
	if (pe->ret_tuple && !null_const && !type_is_rowtype(pe->type))
		return "cast";

	/* a RAISE parameter has no target */
	if (pe->dsttype == InvalidOid)
		return NULL;

	if (pe->type == pe->dsttype &&
		(pe->typmod == pe->dsttypmod || pe->dsttypmod == -1))
		return NULL;

	if (fold_array_ok(pe))
	{
		/* the conversion is the I/O one, and a cast made later replaces it */
		pe->cast = plllvm_pj_cast_get(pe->type, pe->typmod, pe->dsttype, pe->dsttypmod,
									  &cast_tree);
		pe->cast_gen = pe->cast->gen;
		if (cast_tree != NULL && IsA(cast_tree, CoerceViaIO))
		{
			oldcxt = MemoryContextSwitchTo(h->cxt);
			pe->folded = copyObject(fold_array_in(pe));
			MemoryContextSwitchTo(oldcxt);
			pe->path = PJ_PATH_FOLD;
			return NULL;
		}
		pe->cast = NULL;
	}

	dst_domain = get_typtype(pe->dsttype) == TYPTYPE_DOMAIN;
	typmod_cast = cast_numeric_typmod(pe);
	pinned = pe->type == pe->dsttype || cast_pinned(pe->type, pe->dsttype);
	if (dst_domain || (pe->dsttypmod != -1 && !typmod_cast) ||
		(!pinned && !null_const))
		return "cast";

	pe->cast = plllvm_pj_cast_get(pe->type, pe->typmod, pe->dsttype, pe->dsttypmod,
								  &cast_tree);
	pe->cast_gen = pe->cast->gen;

	/* a mere relabeling needs no code: the value is the same Datum */
	if (cast_tree == NULL)
		return NULL;

	/*
	 * PL/pgSQL runs the cast of a NULL too.  Without a pg_cast row it is an
	 * I/O conversion, which does nothing for a NULL if the input function is
	 * strict; any other cast, and a user-made one, is its to run.
	 */
	if (!pinned)
	{
		Oid			input;
		Oid			ioparam;

		if (!IsA(cast_tree, CoerceViaIO))
			return "cast";
		getTypeInputInfo(pe->dsttype, &input, &ioparam);
		return func_strict(input) ? NULL : "cast";
	}
	funcs_walker((Node *) cast_tree, funcs);

	if (IsA(tree, Const))
	{
		Const	   *folded = cast_fold(cast_tree, (Const *) tree, pe->dsttype);

		if (folded != NULL)
		{
			oldcxt = MemoryContextSwitchTo(h->cxt);
			pe->folded = copyObject(folded);
			MemoryContextSwitchTo(oldcxt);
			pe->path = PJ_PATH_FOLD;
			return NULL;
		}
	}

	if (!plllvm_expr_type_repr(pe->type, &repr))
		repr = PLLLVM_DATUM;
	/* for the tests: a value of another representation than the placeholder */
	if (plllvm_debug_inject == PLLLVM_INJECT_PJ_BAD_CAST_REPR)
		repr = repr == PLLLVM_F64 ? PLLLVM_I64 : PLLLVM_F64;

	/*
	 * Only a cast that cannot fail, or the typmod of a numeric, whose failure
	 * is raised from the code at the position of the statement
	 */
	if (!typmod_cast && !cast_cannot_raise(pe->type, pe->dsttype))
		return "cast";
	pe->cast_raises = typmod_cast;

	initStringInfo(&key);
	initStringInfo(&facts);
	env->need = false;
	env->ncalls = 0;
	if (!plllvm_expr_check_cast(cast_tree, &env->base, repr, &key, &facts,
								&why))
		return "cast";
	pe->cast_calls = env->ncalls;
	pe->ncalls += env->ncalls;

	oldcxt = MemoryContextSwitchTo(h->cxt);
	pe->cast_tree = copyObject(cast_tree);
	MemoryContextSwitchTo(oldcxt);

	return NULL;
}

/*
 * The variable of a datum, if its Datum is one we can read: a variable of a
 * type passed by value
 */
static PLpgSQL_var *
arg_var(PLpgSQL_function *func, int dno)
{
	PLpgSQL_var *var;

	if (dno < 0 || dno >= func->ndatums)
		return NULL;
	var = (PLpgSQL_var *) func->datums[dno];
	if (var->dtype != PLPGSQL_DTYPE_VAR ||
		(!var->datatype->typbyval && !byref_type(var->datatype->typoid)))
		return NULL;
	return var;
}

/*
 * arg_var() as this harvest reads it: the variable of a simple CASE has the
 * type of its selector's value, which PL/pgSQL gives it at run time
 */
static PLpgSQL_var *
pj_var(PjHarvest *h, PLpgSQL_function *func, int dno)
{
	PLpgSQL_var *var = arg_var(func, dno);

	if (var != NULL && h->vars != NULL && h->vars[dno] != NULL)
		return h->vars[dno];
	return var;
}

/*
 * The variable of a simple CASE for the type of the value of its selector.
 * PL/pgSQL builds the type the same way, for the copy of the datum it
 * executes with (exec_stmt_case).  A type we would not keep in a slot, or
 * that checks its value at the assignment, declines.
 */
static const char *
case_view(PLpgSQL_function *func, PjHarvest *h, const PjExpr *pe)
{
	PLpgSQL_expr *expr = pe->expr;
	PLpgSQL_var *view;
	PLpgSQL_type *type;
	MemoryContext oldcxt = MemoryContextSwitchTo(h->cxt);

	if (h->vars == NULL)
		h->vars = palloc0_array(PLpgSQL_var *, func->ndatums);
	type = plllvm_pj_build_datatype(expr->expr_simple_type,
									expr->expr_simple_typmod,
									func->fn_input_collation);
	view = palloc_object(PLpgSQL_var);
	memcpy(view, func->datums[pe->case_var], sizeof(PLpgSQL_var));
	view->datatype = type;
	h->vars[pe->case_var] = view;
	MemoryContextSwitchTo(oldcxt);

	if (type->typtype == TYPTYPE_DOMAIN || type->typisarray ||
		(!type->typbyval && !byref_type(type->typoid)))
		return psprintf("datum:%s", type->typname);
	return NULL;
}

/* the datums the Params of a tree read */
static bool
case_param_walker(Node *node, Bitmapset **found)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXTERN)
	{
		*found = bms_add_member(*found, ((Param *) node)->paramid - 1);
		return false;
	}
	return expression_tree_walker(node, case_param_walker, found);
}

/*
 * Can a variable of this type hold a copy of ours?  A built-in base type of
 * the executor's ordinary datum, or an array of one, not a refcursor
 */
static bool
byref_type(Oid typid)
{
	Oid			elem;

	if (typid >= FirstNormalObjectId || typid == REFCURSOROID ||
		get_typtype(typid) != TYPTYPE_BASE)
		return false;
	elem = get_element_type(typid);
	return !OidIsValid(elem) ||
		(elem < FirstNormalObjectId && get_typtype(elem) == TYPTYPE_BASE);
}

/*
 * exec_check_rw_parameter() on our copy of the tree: the Param of the
 * assignment target that may be passed as read/write, or NULL.  Only its
 * in-place rule: the top-level function is trusted to change the object and
 * return it, never to keep or free it.  The other rule hands the object to
 * any function that has the only reference, which then owns it; our slot
 * keeps its array, so it is not ours to apply.
 */
static Param *
rw_param(PLpgSQL_expr *expr, Expr *tree, int paramid)
{
	Expr	   *sexpr = tree;
	Oid			funcid;
	List	   *fargs;
	Oid			prosupport;

	if (IsA(sexpr, RelabelType))
		sexpr = ((RelabelType *) sexpr)->arg;
	if (IsA(sexpr, FuncExpr))
	{
		funcid = ((FuncExpr *) sexpr)->funcid;
		fargs = ((FuncExpr *) sexpr)->args;
	}
	else if (IsA(sexpr, OpExpr))
	{
		funcid = ((OpExpr *) sexpr)->opfuncid;
		fargs = ((OpExpr *) sexpr)->args;
	}
	else if (IsA(sexpr, SubscriptingRef))
	{
		SubscriptingRef *sbsref = (SubscriptingRef *) sexpr;

		funcid = get_typsubscript(sbsref->refcontainertype, NULL);
		fargs = list_make2(sbsref->refexpr, sbsref->refassgnexpr);
	}
	else
		return NULL;

	prosupport = get_func_support(funcid);
	if (OidIsValid(prosupport))
	{
		SupportRequestModifyInPlace req;

		req.type = T_SupportRequestModifyInPlace;
		req.funcid = funcid;
		req.args = fargs;
		req.paramid = paramid;
		return (Param *) DatumGetPointer(OidFunctionCall1(prosupport,
														  PointerGetDatum(&req)));
	}
	return NULL;
}

/*
 * A constant text as an array of a built-in type, folded when the function is
 * translated: fold_array_ok() says whether it may be, fold_array_in() does
 * it.  Only types whose input function reads no setting (that of a
 * date reads DateStyle), so the value is the one every call would get; an
 * error declines the function, and PL/pgSQL raises it at the declaration.
 */
static bool
fold_array_ok(PjExpr *pe)
{
	Const	   *c = (Const *) pe->tree;
	Oid			elem;
	Oid			input;
	Oid			ioparam;

	if (!IsA(c, Const) || c->constisnull || pe->type != TEXTOID ||
		pe->dsttypmod != -1 || !byref_type(pe->dsttype) ||
		!type_is_array(pe->dsttype))
		return false;
	elem = get_element_type(pe->dsttype);
	if (elem != BOOLOID && elem != INT2OID && elem != INT4OID &&
		elem != INT8OID && elem != FLOAT4OID && elem != FLOAT8OID &&
		elem != NUMERICOID && elem != TEXTOID)
		return false;
	getTypeInputInfo(pe->dsttype, &input, &ioparam);
	return input == F_ARRAY_IN;
}

static Const *
fold_array_in(PjExpr *pe)
{
	Const	   *c = (Const *) pe->tree;
	Oid			input;
	Oid			ioparam;
	Datum		d;

	getTypeInputInfo(pe->dsttype, &input, &ioparam);
	d = OidInputFunctionCall(input, TextDatumGetCString(c->constvalue),
							 ioparam, -1);
	return makeConst(pe->dsttype, -1, get_typcollation(pe->dsttype), -1, d,
					 false, false);
}

/* a cast of a pinned row that raises nothing but out of memory */
static bool
cast_cannot_raise(Oid srctype, Oid dsttype)
{
	if (srctype == INT4OID)
		return dsttype == INT8OID || dsttype == FLOAT8OID ||
			dsttype == NUMERICOID;
	if (srctype == INT8OID)
		return dsttype == FLOAT8OID || dsttype == NUMERICOID;
	return srctype == NAMEOID && dsttype == TEXTOID;
}

/*
 * A numeric(p,s) target of a numeric or an integer, whose function can raise
 * an overflow; its source is converted by a cast that cannot
 */
static bool
cast_numeric_typmod(const PjExpr *pe)
{
	return pe->dsttype == NUMERICOID && pe->dsttypmod != -1 &&
		(pe->type == NUMERICOID || pe->type == INT4OID ||
		 pe->type == INT8OID);
}

static void
env_init(PjEnv *env, PLpgSQL_function *func, PjHarvest *h)
{
	memset(env, 0, sizeof(PjEnv));
	env->base.param_check = param_check;
	env->base.param_emit = param_emit;
	env->base.call_check = call_check;
	env->base.call_emit = call_emit;
	env->base.bare_emit = bare_emit;
	env->base.subscript_check = subscript_check;
	env->base.subscript_container = subscript_container;
	env->base.subscript_access = subscript_access;
	env->base.arg = env;
	env->func = func;
	env->h = h;
}

/*
 * A record or a field of one: read from the stand-in, not from a slot.  The
 * read/write twin of a variable is numbered past the datums.
 */
static bool
record_param(PLpgSQL_function *func, const Param *p)
{
	return p->paramkind == PARAM_EXTERN && p->paramid <= func->ndatums &&
		plllvm_pj_standin_datum(func->datums[p->paramid - 1]);
}

/*
 * The field of a record, which exec_eval_datum() may raise for, or a promise:
 * what plllvm_pj_datum() reads in the middle of a tree of ours
 */
static bool
datum_param(PLpgSQL_function *func, const Param *p)
{
	return record_param(func, p) &&
		func->datums[p->paramid - 1]->dtype != PLPGSQL_DTYPE_REC;
}

/*
 * A record or a field of one by plllvm_pj_datum(), with the type that is
 * expected of it, or InvalidOid
 */
static void
record_value(plllvm_ir *ir, int dno, Oid expected, const char **datum,
			 const char **isnull)
{
	const char *raw = plllvm_ir_tmp(ir);
	const char *flag = plllvm_ir_tmp(ir);
	const char *null = plllvm_ir_tmp(ir);

	plllvm_ir_declare(ir, "declare i64 @plllvm_pj_datum(ptr, i32, i32)");
	plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_datum(ptr %%ctx, i32 %d, i32 %u)",
				   raw, dno, expected);
	plllvm_ir_emit(ir, "%s = load i8, ptr %s", flag,
				   field_ptr(ir, "%ctx", offsetof(PjCtx, isnull)));
	plllvm_ir_emit(ir, "%s = icmp ne i8 %s, 0", null, flag);
	*datum = raw;
	*isnull = null;
}

/*
 * A Param is compilable when the interpreter would read one of our slots:
 * a variable of the type of the Param, not an array, which the executor must
 * be given read-only.  Or when it is the field of a record, whose type is
 * checked when it is read.
 */
static bool
param_check(plllvm_expr_env *base, const Param *p, StringInfo facts)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	PLpgSQL_var *var;

	if (p->paramkind != PARAM_EXTERN)
		return false;
	if (!datum_param(env->func, p))
	{
		var = pj_var(env->h, env->func, p->paramid - 1);
		if (var == NULL || var->datatype->typoid != p->paramtype ||
			var->datatype->typisarray)
			return false;
	}
	appendStringInfo(facts, "%d:%u ", p->paramid, p->paramtype);
	return true;
}

static void
param_emit(plllvm_expr_env *base, plllvm_ir *ir, const Param *p,
		   plllvm_value *out)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	const char *value;
	const char *isnull;

	if (datum_param(env->func, p))
		record_value(ir, p->paramid - 1, p->paramtype, &value, &isnull);
	else
	{
		value = plllvm_ir_tmp(ir);
		isnull = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", value, p->paramid - 1);
		plllvm_ir_emit(ir, "%s = load i1, ptr %%n%d", isnull, p->paramid - 1);
	}
	unbox(ir, value, isnull, p->paramtype, out);
}

/*
 * An element of a variable of one of the array types of the compiler, one
 * subscript, as the interpreter fetches it from the variable's Param
 */
static bool
subscript_check(plllvm_expr_env *base, const SubscriptingRef *sb,
				plllvm_repr *elem, StringInfo facts)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	const Param *p;
	PLpgSQL_var *var;
	Oid			elemtype;

	if (!IsA(sb->refexpr, Param))
		return false;
	p = (const Param *) sb->refexpr;
	if (p->paramkind != PARAM_EXTERN)
		return false;

	switch (p->paramtype)
	{
		case INT4ARRAYOID:
			elemtype = INT4OID;
			break;
		case INT8ARRAYOID:
			elemtype = INT8OID;
			break;
		case FLOAT8ARRAYOID:
			elemtype = FLOAT8OID;
			break;
		default:
			return false;
	}
	var = pj_var(env->h, env->func, p->paramid - 1);
	if (var == NULL || var->datatype->typoid != p->paramtype ||
		sb->refcontainertype != p->paramtype || sb->reftypmod != -1 ||
		!plllvm_expr_type_repr(elemtype, elem))
		return false;

	if (sb->refassgnexpr == NULL)
	{
		if (sb->refrestype != elemtype)
			return false;
		env->nfetch++;
	}
	else
	{
		/* the assignment's target, as the in-place rule has it */
		if (sb->refrestype != p->paramtype || p->paramid != env->target + 1)
			return false;
	}

	appendStringInfo(facts, "%d:%u ", p->paramid, p->paramtype);
	return true;
}

/*
 * The variable's Datum and its null flag.  The Param of a store has been
 * given the id of the read/write twin of the variable.
 */
static void
subscript_container(plllvm_expr_env *base, plllvm_ir *ir,
					const SubscriptingRef *sb, plllvm_value *out)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	const Param *p = (const Param *) sb->refexpr;
	int			dno = p->paramid - 1;

	if (dno >= env->func->ndatums)
		dno -= env->func->ndatums;

	out->v = plllvm_ir_tmp(ir);
	out->isnull = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", out->v, dno);
	plllvm_ir_emit(ir, "%s = load i1, ptr %%n%d", out->isnull, dno);
	out->repr = PLLLVM_DATUM;
	out->type = p->paramtype;
}

/*
 * The element, by the helper of the element type, or the store of a value,
 * which gives the array back.  The helper of a fetch writes the null flag of
 * the element to %en, a slot of the function that nothing but the helper,
 * once inlined, touches, so that it is not kept.
 */
static void
subscript_access(plllvm_expr_env *base, plllvm_ir *ir,
				 const SubscriptingRef *sb, const plllvm_value *container,
				 const plllvm_value *sub, const plllvm_value *value,
				 plllvm_value *out)
{
	const char *r = plllvm_ir_tmp(ir);
	const char *flag = plllvm_ir_tmp(ir);
	const char *byte = plllvm_ir_tmp(ir);
	const char *suffix;
	const char *rtype;

	switch (sb->refcontainertype)
	{
		case INT4ARRAYOID:
			suffix = "i32";
			rtype = "i32";
			break;
		case INT8ARRAYOID:
			suffix = "i64";
			rtype = "i64";
			break;
		default:
			Assert(sb->refcontainertype == FLOAT8ARRAYOID);
			suffix = "f64";
			rtype = "double";
	}

	if (value != NULL)
	{
		plllvm_ir_declare(ir, psprintf("declare i64 @plllvm_pj_elem_set_%s(ptr, i64, i1, i32, %s, i1)",
									   suffix, rtype));
		plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_elem_set_%s(ptr %%ctx, i64 %s, i1 %s, i32 %s, %s %s, i1 %s)",
					   r, suffix, container->v, container->isnull, sub->v,
					   rtype, value->v, value->isnull);
		out->v = r;
		out->isnull = "false";
		out->repr = PLLLVM_DATUM;
		out->type = sb->refcontainertype;
		return;
	}

	plllvm_ir_declare(ir, psprintf("declare %s @plllvm_pj_elem_get_%s(i64, i32, ptr)",
								   rtype, suffix));
	plllvm_ir_emit(ir, "%s = call %s @plllvm_pj_elem_get_%s(i64 %s, i32 %s, ptr %%en)",
				   r, rtype, suffix, container->v, sub->v);
	plllvm_ir_emit(ir, "%s = load i8, ptr %%en", byte);
	plllvm_ir_emit(ir, "%s = icmp ne i8 %s, 0", flag, byte);
	out->v = r;
	out->isnull = flag;
	plllvm_expr_type_repr(sb->refrestype, &out->repr);
	out->type = sb->refrestype;
}

/*
 * May the compiler call this function, or convert through the I/O functions,
 * as the executor would?  A volatile callee is refused by the caller
 * (admission), and an expression that needs a snapshot of its own is the
 * executor's.
 */
static bool
call_check(plllvm_expr_env *base, const Node *node)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	int			nargs;

	if (env->need)
		return false;

	switch (nodeTag(node))
	{
		case T_FuncExpr:
			nargs = list_length(((const FuncExpr *) node)->args);
			break;
		case T_OpExpr:
			nargs = list_length(((const OpExpr *) node)->args);
			break;
		case T_CoerceViaIO:
			{
				const CoerceViaIO *io = (const CoerceViaIO *) node;
				Oid			input;
				Oid			ioparam;

				/* a NULL is not passed on, and a domain checks it */
				if (get_typtype(io->resulttype) == TYPTYPE_DOMAIN)
					return false;
				getTypeInputInfo(io->resulttype, &input, &ioparam);
				if (!func_strict(input))
					return false;
				nargs = 1;
				break;
			}
		default:
			return false;
	}
	if (nargs > FUNC_MAX_ARGS)
		return false;

	env->ncalls++;
	return true;
}

/* a CoerceViaIO is one call of the host, a function a call of its site */
static void
call_emit(plllvm_expr_env *base, plllvm_ir *ir, const Node *node,
		  const plllvm_value *args, int nargs, plllvm_value *out)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	PjSiteDesc *desc = palloc0_object(PjSiteDesc);
	int			idx = list_length(env->sites);
	Oid			result;
	const char *datum;
	const char *flag;
	const char *byte = plllvm_ir_tmp(ir);

	desc->node = node;
	desc->nargs = nargs;
	switch (nodeTag(node))
	{
		case T_FuncExpr:
			desc->funcid = ((const FuncExpr *) node)->funcid;
			desc->collation = ((const FuncExpr *) node)->inputcollid;
			result = ((const FuncExpr *) node)->funcresulttype;
			break;
		case T_OpExpr:
			desc->funcid = ((const OpExpr *) node)->opfuncid;
			desc->collation = ((const OpExpr *) node)->inputcollid;
			result = ((const OpExpr *) node)->opresulttype;
			break;
		default:
			desc->kind = PJ_SITE_IO;
			result = ((const CoerceViaIO *) node)->resulttype;
			break;
	}
	env->sites = lappend(env->sites, desc);

	if (desc->kind == PJ_SITE_IO)
	{
		const char *z = plllvm_ir_tmp(ir);

		plllvm_ir_declare(ir, "declare i64 @plllvm_pj_io(ptr, i32, i64, i32)");
		plllvm_ir_emit(ir, "%s = zext i1 %s to i32", z, args[0].isnull);
		datum = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_io(ptr %%ctx, i32 %d, i64 %s, i32 %s)",
					   datum, idx, plllvm_expr_box(ir, &args[0]), z);
		flag = field_ptr(ir, "%ctx", offsetof(PjCtx, isnull));
	}
	else
	{
		const char *site = plllvm_ir_tmp(ir);
		const char *fcinfo = plllvm_ir_tmp(ir);

		plllvm_ir_declare(ir, "declare ptr @plllvm_pj_site(ptr, i32)");
		plllvm_ir_declare(ir, "declare i64 @plllvm_pj_invoke(ptr)");
		plllvm_ir_emit(ir, "%s = call ptr @plllvm_pj_site(ptr %%ctx, i32 %d)",
					   site, idx);
		plllvm_ir_emit(ir, "%s = load ptr, ptr %s", fcinfo, site);
		for (int i = 0; i < nargs; i++)
		{
			const char *z = plllvm_ir_tmp(ir);
			size_t		at = offsetof(FunctionCallInfoBaseData, args) +
				i * sizeof(NullableDatum);

			plllvm_ir_emit(ir, "store i64 %s, ptr %s", plllvm_expr_box(ir, &args[i]),
						   field_ptr(ir, fcinfo, at + offsetof(NullableDatum, value)));
			plllvm_ir_emit(ir, "%s = zext i1 %s to i8", z, args[i].isnull);
			plllvm_ir_emit(ir, "store i8 %s, ptr %s", z,
						   field_ptr(ir, fcinfo, at + offsetof(NullableDatum, isnull)));
		}
		datum = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_invoke(ptr %s)", datum, site);
		flag = field_ptr(ir, fcinfo, offsetof(FunctionCallInfoBaseData, isnull));
	}

	plllvm_ir_emit(ir, "%s = load i8, ptr %s", byte, flag);
	flag = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = icmp ne i8 %s, 0", flag, byte);
	unbox(ir, datum, flag, result, out);
}

/*
 * An operator of the table as a call of its function: one fcinfo of the
 * harvest, a constant address.  Only a function that cannot re-enter, never
 * runs code of a user and allocates nothing is called this way.
 */
static const char *
bare_emit(plllvm_expr_env *base, plllvm_ir *ir, Oid funcid,
		  const char *const *args, int nargs)
{
	PjEnv	   *env = (PjEnv *) base->arg;
	FmgrInfo   *flinfo = MemoryContextAllocZero(env->h->cxt, sizeof(FmgrInfo));
	FunctionCallInfo fcinfo = MemoryContextAllocZero(env->h->cxt,
													 SizeForFunctionCallInfo(nargs));
	char	   *fc;
	const char *result = plllvm_ir_tmp(ir);

	fmgr_info_cxt(funcid, flinfo, env->h->cxt);
	InitFunctionCallInfoData(*fcinfo, flinfo, nargs, InvalidOid, NULL, NULL);
	fc = psprintf("inttoptr (i64 " UINT64_FORMAT " to ptr)",
				  (uint64) (uintptr_t) fcinfo);

	for (int i = 0; i < nargs; i++)
		plllvm_ir_emit(ir, "store i64 %s, ptr %s", args[i],
					   field_ptr(ir, fc,
								 offsetof(FunctionCallInfoBaseData, args) +
								 i * sizeof(NullableDatum) +
								 offsetof(NullableDatum, value)));
	plllvm_ir_emit(ir, "store i8 0, ptr %s",
				   field_ptr(ir, fc, offsetof(FunctionCallInfoBaseData, isnull)));
	plllvm_ir_emit(ir, "%s = call i64 inttoptr (i64 " UINT64_FORMAT " to ptr)(ptr %s)",
				   result, (uint64) (uintptr_t) flinfo->fn_addr, fc);

	return result;
}

/* a Datum of one of the types of the expression compiler, as its value */
static void
unbox(plllvm_ir *ir, const char *datum, const char *isnull, Oid type,
	  plllvm_value *out)
{
	const char *v = datum;

	switch (type)
	{
		case BOOLOID:
			out->repr = PLLLVM_I1;
			v = plllvm_ir_tmp(ir);
			plllvm_ir_emit(ir, "%s = icmp ne i64 %s, 0", v, datum);
			break;
		case INT4OID:
			out->repr = PLLLVM_I32;
			v = plllvm_ir_tmp(ir);
			plllvm_ir_emit(ir, "%s = trunc i64 %s to i32", v, datum);
			break;
		case INT8OID:
			out->repr = PLLLVM_I64;
			break;
		case FLOAT8OID:
			out->repr = PLLLVM_F64;
			v = plllvm_ir_tmp(ir);
			plllvm_ir_emit(ir, "%s = bitcast i64 %s to double", v, datum);
			break;
		default:
			out->repr = PLLLVM_DATUM;
	}

	out->v = v;
	out->isnull = isnull;
	out->type = type;
}

/*
 * Is there a pg_cast row for the pair that cannot be created or dropped?  A
 * cast made later than PL/pgSQL cached its own could differ from it, and
 * that cache cannot be read.
 */
static bool
cast_pinned(Oid srctype, Oid dsttype)
{
	HeapTuple	tup = SearchSysCache2(CASTSOURCETARGET,
									  ObjectIdGetDatum(srctype),
									  ObjectIdGetDatum(dsttype));
	bool		pinned = false;

	if (HeapTupleIsValid(tup))
	{
		pinned = ((Form_pg_cast) GETSTRUCT(tup))->oid < FirstUnpinnedObjectId;
		ReleaseSysCache(tup);
	}
	return pinned;
}

/*
 * The cast tree for (srctype, srctypmod) -> dsttype, built as
 * get_cast_hashentry() does (pl_exec.c) and rebuilt only when invalidated.
 * *tree is NULL for a relabeling.  May raise an ERROR, as the interpreter
 * would at the cast.
 */
PjCast *
plllvm_pj_cast_get(Oid srctype, int32 srctypmod, Oid dsttype, int32 dsttypmod,
				   Expr **tree)
{
	PjCastKey	key = {srctype, srctypmod, dsttype, dsttypmod};
	PjCastEntry *entry;
	bool		found;

	if (casts == NULL)
	{
		HASHCTL		ctl = {0};

		ctl.keysize = sizeof(PjCastKey);
		ctl.entrysize = sizeof(PjCastEntry);
		ctl.hcxt = AllocSetContextCreate(TopMemoryContext,
										 "plllvm - pj casts context",
										 ALLOCSET_DEFAULT_SIZES);
		casts = hash_create("plllvm plpgsql_jit casts", 16, &ctl,
							HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}

	entry = hash_search(casts, &key, HASH_ENTER, &found);
	if (!found)
		memset(&entry->cast, 0, sizeof(PjCast));

	if (entry->cast.cexpr == NULL || !entry->cast.cexpr->is_valid)
	{
		Node	   *cast_expr;
		CachedExpression *cexpr;
		CaseTestExpr *placeholder = makeNode(CaseTestExpr);

		placeholder->typeId = srctype;
		placeholder->typeMod = srctypmod;
		placeholder->collation = get_typcollation(srctype);

		cast_expr = coerce_to_target_type(NULL, (Node *) placeholder,
										  srctype, dsttype, dsttypmod,
										  COERCION_PLPGSQL,
										  COERCE_IMPLICIT_CAST, -1);
		if (cast_expr == NULL)
			elog(ERROR, "no cast from type %u to %u", srctype, dsttype);

		/* built first: the old one stays if building raised an ERROR */
		cexpr = GetCachedExpression(cast_expr);
		if (entry->cast.cexpr != NULL)
			FreeCachedExpression(entry->cast.cexpr);
		entry->cast.cexpr = cexpr;
		entry->cast.gen++;
		entry->cast.user = user_walker((Node *) cexpr->expr, NULL);
	}

	*tree = (Expr *) entry->cast.cexpr->expr;
	if (IsA(*tree, RelabelType) &&
		IsA(((RelabelType *) *tree)->arg, CaseTestExpr))
		*tree = NULL;

	return &entry->cast;
}

static bool
funcs_callback(Oid funcid, void *context)
{
	*(List **) context = list_append_unique_oid(*(List **) context, funcid);
	return false;
}

static bool
user_callback(Oid funcid, void *context)
{
	return funcid >= FirstNormalObjectId;
}

/*
 * Whether a cast may run a user's code: a function of a user, the
 * constraints of a domain, or the input of a type that is not a built-in one
 * (that of an array or a record runs the input of its elements or columns, a
 * domain's among them)
 */
static bool
user_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, CoerceToDomain) ||
		check_functions_in_node(node, user_callback, NULL) ||
		(IsA(node, CoerceViaIO) &&
		 !byref_type(((CoerceViaIO *) node)->resulttype)))
		return true;
	return expression_tree_walker(node, user_walker, context);
}

/*
 * The functions PL/pgSQL's executor checks EXECUTE for when it builds the
 * tree: not the I/O functions of a CoerceViaIO or the comparison functions of
 * a row comparison (execExpr.c), which check_functions_in_node() also reports
 */
static bool
funcs_walker(Node *node, List **funcs)
{
	if (node == NULL)
		return false;
	if (!IsA(node, CoerceViaIO) && !IsA(node, RowCompareExpr) &&
		check_functions_in_node(node, funcs_callback, funcs))
		return true;
	return expression_tree_walker(node, funcs_walker, funcs);
}

/*
 * Collect the datums of the Params of a tree that the compiled code keeps in a
 * slot; true if one is neither such a variable of the function nor a record or
 * a field of one, which the executor reads from the stand-in
 */
static bool
params_walker(Node *node, PjParams *ctx)
{
	if (node == NULL)
		return false;

	if (IsA(node, Param))
	{
		Param	   *p = (Param *) node;
		PLpgSQL_var *var = p->paramkind == PARAM_EXTERN ?
			pj_var(ctx->h, ctx->func, p->paramid - 1) : NULL;

		if (record_param(ctx->func, p))
			return false;
		if (var == NULL || var->datatype->typoid != p->paramtype)
			return true;
		ctx->ids = bms_add_member(ctx->ids, p->paramid - 1);
		return false;
	}

	return expression_tree_walker(node, params_walker, ctx);
}

/*
 * Fold the cast of a constant into a constant.  Only built-in, immutable
 * functions run, so no user code runs at translate time, and nothing that
 * reads a setting (the output of float8 reads extra_float_digits, date_in
 * is STABLE).  An ERROR from the evaluation declines the function, and
 * PL/pgSQL raises it at the cast.
 */
static Const *
cast_fold(Expr *cast_tree, const Const *src, Oid dsttype)
{
	List	   *funcs = NIL;
	Node	   *bound;
	Const	   *result;

	if (cast_has_io((Node *) cast_tree, NULL))
		return NULL;

	/* a function that is not strict runs for a NULL, whatever it does */
	funcs_walker((Node *) cast_tree, &funcs);
	foreach_oid(funcid, funcs)
	{
		if (funcid >= FirstUnpinnedObjectId ||
			(src->constisnull && !func_strict(funcid)))
			return NULL;
	}
	if (contain_mutable_functions((Node *) cast_tree))
		return NULL;

	bound = cast_bind((Node *) cast_tree, (void *) src);
	result = (Const *) eval_const_expressions(NULL, bound);

	if (!IsA(result, Const) || result->consttype != dsttype)
		return NULL;

	return result;
}

static bool
cast_has_io(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, CoerceViaIO) || IsA(node, ArrayCoerceExpr))
		return true;
	return expression_tree_walker(node, cast_has_io, context);
}

/* the cast tree with the constant in place of the CaseTestExpr */
static Node *
cast_bind(Node *node, void *context)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, CaseTestExpr))
		return (Node *) copyObject((Const *) context);
	return expression_tree_mutator(node, cast_bind, context);
}

/*
 * Emit the code of a variant for the harvest, and compile it
 *
 * Returns false when plllvm.max_resident_compiles is reached; any other
 * failure raises an ERROR.
 */
PjEmitResult
plllvm_pj_emit(PLpgSQL_function *func, PjHarvest *h, PjVariant *v,
			   const PjFold *fold)
{
	MemoryContext cxt;
	MemoryContext oldcxt;
	PjEmit		em = {0};
	const char *entry;
	char	   *text;
	plllvm_jit_result result;
	bool		ok;
	bool		has_boxed = false;
	bool		has_compiled = false;
	bool		has_calls = false;
	bool		has_elem = false;
	bool		has_sql = false;
	int			nexprs;
	int			live_unplanned = 0;

	em.all_boxed = v->codegen == PLLLVM_PJ_BOXED;
	nexprs = list_length(h->exprs);
	em.folds = palloc(sizeof(int8) * Max(nexprs, 1));
	em.dead = palloc0(sizeof(bool) * Max(nexprs, 1));
	memset(em.folds, -1, sizeof(int8) * Max(nexprs, 1));
	foreach_ptr(PjExpr, pe, h->exprs)
	{
		int			i = foreach_current_index(pe);

		if (fold == NULL)
		{
			live_unplanned += pe->h1 == PJ_H1_UNPLANNED;
		}
		else
		{
			em.dead[i] = expr_dead(pe, em.folds);
			if (pe->h1 == PJ_H1_READY)
				em.folds[i] = fold_cond(pe->tree, fold);
			live_unplanned += pe->h1 == PJ_H1_UNPLANNED && !em.dead[i];
		}

		/* what an arm that does not run does is nothing the code does */
		if (em.dead[i])
			continue;
		if (pe->h1 == PJ_H1_SQL)
			has_sql = true;
		if (pe->h1 != PJ_H1_READY)
			continue;
		if (expr_path(&em, pe) == PJ_PATH_BOXED)
			has_boxed = true;
		else
		{
			has_compiled = true;
			has_calls |= pe->ncalls > 0;
			has_elem |= pe->elem_fetch;
		}
	}

	/*
	 * Once the executor, any callee or a message has run, a call cannot start
	 * again in the interpreter (a callee may send a message or run SQL,
	 * whatever it is), so code that runs them has no deopt point.  A SQL
	 * statement runs the executor, and whatever it calls.
	 */
	em.restartable = !has_boxed && !has_calls && !has_sql && !h->has_notice &&
		!h->no_restart;
	if (!em.restartable && live_unplanned > 0)
		return PJ_EMIT_WAITING;

	plllvm_jit_session_ensure();

	cxt = AllocSetContextCreate(CurrentMemoryContext,
								"plllvm - pj emit",
								ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(cxt);

	env_init(&em.env, func, h);
	em.env.base.no_native_ops = v->codegen == PLLLVM_PJ_V1;
	em.func = func;
	em.h = h;
	em.nopos = v->codegen == PLLLVM_PJ_NOPOS;
	em.ir = plllvm_ir_begin();

	plllvm_ir_declare(em.ir, "declare void @plllvm_cfi()");
	if (plllvm_debug_inject == PLLLVM_INJECT_PJ_BAD_SIGNATURE)
		plllvm_ir_emit(em.ir,
					   "define i64 @f(ptr %%fcinfo, ptr %%ctx, ptr %%extra) {");
	else
		plllvm_ir_emit(em.ir, "define i64 @f(ptr %%fcinfo, ptr %%ctx) {");
	entry = plllvm_ir_label(em.ir);
	begin_block(&em, entry);

	for (int dno = 0; dno < func->ndatums; dno++)
	{
		if (pj_var(h, func, dno) == NULL)
			continue;
		plllvm_ir_emit(em.ir, "%%v%d = alloca i64", dno);
		plllvm_ir_emit(em.ir, "%%n%d = alloca i1", dno);
		if (!pj_var(h, func, dno)->datatype->typbyval)
			plllvm_ir_emit(em.ir, "%%o%d = alloca i1", dno);
	}
	if (has_elem)
		plllvm_ir_emit(em.ir, "%%en = alloca i8");
	if (h->rowdesc != NULL)
	{
		/* the OUT parameters on their way to the result */
		plllvm_ir_emit(em.ir, "%%rv = alloca [%d x i64]", h->rowdesc->natts);
		plllvm_ir_emit(em.ir, "%%rn = alloca [%d x i8]", h->rowdesc->natts);
	}
	foreach_int(id, h->fori)
	{
		plllvm_ir_emit(em.ir, "%%fc%d = alloca i32", id);
		plllvm_ir_emit(em.ir, "%%fe%d = alloca i32", id);
		plllvm_ir_emit(em.ir, "%%fs%d = alloca i32", id);
	}

	for (int dno = 0; dno < func->ndatums; dno++)
	{
		if (pj_var(h, func, dno) == NULL)
			continue;
		/* FOUND is false, other variables NULL, arguments are stored below */
		plllvm_ir_emit(em.ir, "store i64 0, ptr %%v%d", dno);
		plllvm_ir_emit(em.ir, "store i1 %s, ptr %%n%d",
					   dno == func->found_varno ? "false" : "true", dno);
		if (!pj_var(h, func, dno)->datatype->typbyval)
			plllvm_ir_emit(em.ir, "store i1 false, ptr %%o%d", dno);

		for (int i = 0; i < func->fn_nargs; i++)
		{
			const char *slot;
			const char *value;

			if (func->fn_argvarnos[i] != dno)
				continue;

			slot = field_ptr(em.ir, "%fcinfo",
							 offsetof(FunctionCallInfoBaseData, args) +
							 i * sizeof(NullableDatum) +
							 offsetof(NullableDatum, value));
			value = plllvm_ir_tmp(em.ir);
			plllvm_ir_emit(em.ir, "%s = load i64, ptr %s", value, slot);
			/* an array is expanded once, and the copy is ours */
			if (pj_var(h, func, dno)->datatype->typisarray)
			{
				const char *expanded = plllvm_ir_tmp(em.ir);

				plllvm_ir_declare(em.ir, "declare i64 @plllvm_pj_arg_array(ptr, i64)");
				plllvm_ir_emit(em.ir,
							   "%s = call i64 @plllvm_pj_arg_array(ptr %%ctx, i64 %s)",
							   expanded, value);
				value = expanded;
				plllvm_ir_emit(em.ir, "store i1 true, ptr %%o%d", dno);
			}
			plllvm_ir_emit(em.ir, "store i64 %s, ptr %%v%d", value, dno);
			/* the handler dispatched NULL arguments to the interpreter */
			plllvm_ir_emit(em.ir, "store i1 false, ptr %%n%d", dno);
		}
	}

	/* NEW and OLD, from the event: the first thing a trigger function does */
	if (h->trig)
	{
		plllvm_ir_declare(em.ir, "declare void @plllvm_pj_trig_enter(ptr, ptr)");
		plllvm_ir_emit(em.ir, "call void @plllvm_pj_trig_enter(ptr %%ctx, ptr %%fcinfo)");
	}

	poll(&em, -1);
	emit_stmt(&em, (PLpgSQL_stmt *) func->action);

	if (em.open)
	{
		const char *name = h->trig ? "plllvm_pj_trig_no_return" :
			"plllvm_pj_no_return";

		plllvm_ir_declare(em.ir, psprintf("declare void @%s()", name));
		set_pos(&em, PJ_POS_NONE);
		plllvm_ir_emit(em.ir, "call void @%s()", name);
		plllvm_ir_emit(em.ir, "unreachable");
	}

	plllvm_ir_emit(em.ir, "}");
	text = plllvm_ir_end(em.ir);

	ok = plllvm_jit_compile_pj(text, v->opt_level, &result);

	MemoryContextSwitchTo(h->cxt);
	v->ir = pstrdup(text);
	MemoryContextSwitchTo(oldcxt);
	if (ok)
	{
		v->nsites = list_length(em.env.sites);
		v->sites = MemoryContextAlloc(h->cxt, sizeof(PjSiteDesc) * Max(v->nsites, 1));
		for (int i = 0; i < v->nsites; i++)
			v->sites[i] = *(PjSiteDesc *) list_nth(em.env.sites, i);
	}

	if (!ok)
	{
		if (result.capped)
		{
			MemoryContextDelete(cxt);
			return PJ_EMIT_CAPPED;
		}
		ereport(ERROR,
				(errcode(result.sqlerrcode),
				 errmsg_internal("%s", result.errmsg)));
	}

	MemoryContextDelete(cxt);

	v->mod = result.mod;
	v->code = (PjCode) result.mod->addr;
	v->native = has_compiled;
	v->boxed = has_boxed;
	v->restartable = em.restartable;
	return PJ_EMIT_OK;
}

static void
emit_stmts(PjEmit *em, List *stmts)
{
	foreach_ptr(PLpgSQL_stmt, stmt, stmts)
	{
		emit_stmt(em, stmt);
		if (stmt_terminal(stmt))
			break;
	}
}

/*
 * The statements of a loop body.  A poll comes once per iteration, after
 * the position of the first statement, which is where PL/pgSQL's
 * CHECK_FOR_INTERRUPTS reports a cancel; an empty body has no statement for
 * it (exec_stmts).
 */
static void
emit_body(PjEmit *em, List *body, int stmtid)
{
	if (body == NIL)
		poll(em, stmtid);
	else
		em->poll_pending = true;
	emit_stmts(em, body);
}

static void
emit_stmt(PjEmit *em, PLpgSQL_stmt *stmt)
{
	reopen(em);

	stmt_enter(em, stmt);

	switch (stmt->cmd_type)
	{
		case PLPGSQL_STMT_BLOCK:
			emit_block(em, (PLpgSQL_stmt_block *) stmt);
			break;
		case PLPGSQL_STMT_ASSIGN:
			emit_assign(em, (PLpgSQL_stmt_assign *) stmt);
			break;
		case PLPGSQL_STMT_IF:
			emit_if(em, (PLpgSQL_stmt_if *) stmt);
			break;
		case PLPGSQL_STMT_CASE:
			emit_case(em, (PLpgSQL_stmt_case *) stmt);
			break;
		case PLPGSQL_STMT_EXECSQL:
			if (((PLpgSQL_stmt_execsql *) stmt)->into &&
				((PjExpr *) list_nth(em->h->exprs, em->next_expr))->sql_kind ==
				PJ_SQL_NONE)
				emit_execsql(em, (PLpgSQL_stmt_execsql *) stmt);
			else
				emit_sql(em, ((PLpgSQL_stmt_execsql *) stmt)->sqlstmt,
						 (PLpgSQL_stmt_execsql *) stmt);
			break;
		case PLPGSQL_STMT_PERFORM:
			emit_sql(em, ((PLpgSQL_stmt_perform *) stmt)->expr, NULL);
			break;
		case PLPGSQL_STMT_LOOP:
		case PLPGSQL_STMT_WHILE:
			emit_loop(em, stmt);
			break;
		case PLPGSQL_STMT_FORI:
			emit_fori(em, (PLpgSQL_stmt_fori *) stmt);
			break;
		case PLPGSQL_STMT_FORS:
			emit_fors(em, (PLpgSQL_stmt_fors *) stmt);
			break;
		case PLPGSQL_STMT_EXIT:
			emit_exit(em, (PLpgSQL_stmt_exit *) stmt);
			break;
		case PLPGSQL_STMT_RETURN:
			emit_return(em, (PLpgSQL_stmt_return *) stmt);
			break;
		case PLPGSQL_STMT_RAISE:
			emit_raise(em, (PLpgSQL_stmt_raise *) stmt);
			break;
		default:
			elog(ERROR, "unexpected statement type: %d", (int) stmt->cmd_type);
	}
}

/*
 * The variables of the block start NULL at every entry, then take their
 * default (exec_stmt_block)
 */
static void
emit_block(PjEmit *em, PLpgSQL_stmt_block *block)
{
	PLpgSQL_function *func = em->func;
	const char *end = NULL;

	for (int i = 0; i < block->n_initvars; i++)
	{
		int			dno = block->initvarnos[i];
		PLpgSQL_var *var = (PLpgSQL_var *) func->datums[dno];

		if (func->datums[dno]->dtype == PLPGSQL_DTYPE_REC)
		{
			plllvm_ir_declare(em->ir, "declare void @plllvm_pj_rec_init(ptr, i32)");
			plllvm_ir_emit(em->ir, "call void @plllvm_pj_rec_init(ptr %%ctx, i32 %d)",
						   dno);
			continue;
		}
		set_pos(em, var->default_val != NULL ? em->h->nbase + em->next_expr :
				func->nstatements + 1 + dno);
		if (var->datatype->typbyval)
			store_var(em, dno, "0", "true");
		else
			assign_var(em, var, "0", "true", false);
		if (var->default_val != NULL)
		{
			const char *datum;
			const char *isnull;

			em->hold_reset = !var->datatype->typbyval;
			expr_value(em, var->default_val, &datum, &isnull);
			em->hold_reset = false;
			check_not_null(em, var, isnull);
			if (var->datatype->typbyval)
				store_var(em, dno, datum, isnull);
			else
				assign_var(em, var, datum, isnull, true);
		}
	}

	if (block->label != NULL)
	{
		end = plllvm_ir_label(em->ir);
		frame_push(&em->frames, block->label, false, false)->exit_to = end;
	}

	emit_stmts(em, block->body);

	if (end != NULL)
	{
		frame_pop(&em->frames);
		if (em->open)
			branch(em, end);
		begin_block(em, end);
	}
}

static void
emit_assign(PjEmit *em, PLpgSQL_stmt_assign *stmt)
{
	if (em->func->datums[stmt->varno]->dtype == PLPGSQL_DTYPE_RECFIELD)
	{
		emit_assign_field(em, stmt);
		return;
	}
	emit_assign_expr(em, (PLpgSQL_var *) em->func->datums[stmt->varno],
					 stmt->varno, stmt->expr);
}

/*
 * The next expression into a field of a record: the value, then the helper,
 * which casts it to the type of the field and stores it.  An error of that
 * names the statement, not the expression.  In code that may restart, the
 * helper may give the call back instead, to the interpreter at the statement.
 */
static void
emit_assign_field(PjEmit *em, PLpgSQL_stmt_assign *stmt)
{
	const char *datum;
	const char *isnull;
	const char *left;
	PjExpr	   *pe;

	em->hold_reset = true;
	expr_value(em, stmt->expr, &datum, &isnull);
	em->hold_reset = false;

	pe = list_nth(em->h->exprs, em->next_expr - 1);
	if (pe->h1 != PJ_H1_READY)
		return;

	if (em->cur != pe->pos)
		set_pos(em, pe->pos);
	plllvm_ir_declare(em->ir,
					  "declare i32 @plllvm_pj_rec_setfield(ptr, i32, i64, i1, i32, i32)");
	left = plllvm_ir_tmp(em->ir);
	plllvm_ir_emit(em->ir,
				   "%s = call i32 @plllvm_pj_rec_setfield(ptr %%ctx, i32 %d, i64 %s, i1 %s, i32 %u, i32 %d)",
				   left, stmt->varno, datum, isnull, pe->type, pe->typmod);
	if (em->restartable)
	{
		const char *gave = plllvm_ir_tmp(em->ir);
		const char *back = plllvm_ir_label(em->ir);
		const char *on = plllvm_ir_label(em->ir);

		plllvm_ir_emit(em->ir, "%s = icmp ne i32 %s, 0", gave, left);
		branch_if(em, gave, back, on);
		begin_block(em, back);
		plllvm_ir_emit(em->ir, "store i32 %d, ptr %s", em->next_expr,
					   field_ptr(em->ir, "%ctx", offsetof(PjCtx, deopt)));
		plllvm_ir_emit(em->ir, "ret i64 0");
		begin_block(em, on);
	}
	held_reset(em);
}

/* the next expression into a variable, as exec_assign_value() */
static void
emit_assign_expr(PjEmit *em, PLpgSQL_var *var, int dno, const void *owner)
{
	const char *datum;
	const char *isnull;
	PjExpr	   *pe;

	em->hold_reset = !var->datatype->typbyval;
	expr_value(em, owner, &datum, &isnull);
	em->hold_reset = false;

	/*
	 * The store of an element changed the array of the variable, or made it
	 * if it was NULL, and the slot keeps it: there is no copy to make and no
	 * old value to free, and the result is never NULL.  Anything the value
	 * allocated is reset now.
	 */
	pe = list_nth(em->h->exprs, em->next_expr - 1);
	if (pe->h1 == PJ_H1_READY && pe->elem_store &&
		expr_path(em, pe) == PJ_PATH_NATIVE)
	{
		store_var(em, dno, datum, "false");
		plllvm_ir_emit(em->ir, "store i1 true, ptr %%o%d", dno);
		held_reset(em);
		return;
	}

	check_not_null(em, var, isnull);
	if (var->datatype->typbyval)
		store_var(em, dno, datum, isnull);
	else
		assign_var(em, var, datum, isnull, true);
}

/*
 * exec_stmt_execsql() for a query that PL/pgSQL evaluates as an expression
 * (the INTO of one variable): the value is assigned, and FOUND is true.
 * Only the evaluation has the query in its context, so the cast and the
 * NOT NULL check, which come after, are the statement's.
 */
static void
emit_execsql(PjEmit *em, PLpgSQL_stmt_execsql *stmt)
{
	int			dno = ((PLpgSQL_row *) stmt->target)->varnos[0];

	emit_assign_expr(em, (PLpgSQL_var *) em->func->datums[dno], dno,
					 stmt->sqlstmt);
	set_found(em, true);
}

/*
 * A statement that SPI runs, PERFORM or one with or without an INTO: the
 * variables it names go to its parameter list, and the helper runs it and
 * says what FOUND becomes.  The targets of an INTO are stored from the values
 * the helper has left, after FOUND as in exec_stmt_execsql().  A statement not
 * planned yet leaves the call to the interpreter.
 */
static void
emit_sql(PjEmit *em, PLpgSQL_expr *expr, PLpgSQL_stmt_execsql *stmt)
{
	plllvm_ir  *ir = em->ir;
	int			index = em->next_expr++;
	const PjExpr *pe = list_nth(em->h->exprs, index);
	int			found = em->func->found_varno;
	const char *rc = plllvm_ir_tmp(ir);
	const char *set = plllvm_ir_tmp(ir);
	const char *wide = plllvm_ir_tmp(ir);
	const char *cur = plllvm_ir_tmp(ir);
	const char *next = plllvm_ir_tmp(ir);

	if (pe->owner != expr)
		elog(ERROR, "plpgsql_jit: expression %d out of order", index);
	if (pe->h1 != PJ_H1_SQL)
	{
		emit_deopt(em, index);
		return;
	}

	plllvm_ir_declare(ir, "declare ptr @plllvm_pj_sql_params(ptr, i32)");
	plllvm_ir_declare(ir, "declare i32 @plllvm_pj_sql(ptr, i32)");
	plllvm_ir_declare(ir, "declare void @plllvm_pj_sql_end(ptr, i32)");

	if (!bms_is_empty(pe->sql->paramnos))
	{
		const char *params = plllvm_ir_tmp(ir);

		plllvm_ir_emit(ir, "%s = call ptr @plllvm_pj_sql_params(ptr %%ctx, i32 %d)",
					   params, index);
		spill_params(em, params, pe->sql->paramnos, -1);
	}

	plllvm_ir_emit(ir, "%s = call i32 @plllvm_pj_sql(ptr %%ctx, i32 %d)", rc,
				   index);

	/* FOUND takes the answer unless it is "unchanged" */
	plllvm_ir_emit(ir, "%s = icmp ne i32 %s, %d", set, rc, PJ_FOUND_UNCHANGED);
	plllvm_ir_emit(ir, "%s = zext i32 %s to i64", wide, rc);
	plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", cur, found);
	plllvm_ir_emit(ir, "%s = select i1 %s, i64 %s, i64 %s", next, set, wide, cur);
	store_var(em, found, next, "false");

	/*
	 * then the targets of the INTO, which the helper has checked and
	 * converted
	 */
	if (stmt != NULL && stmt->into)
		emit_into_store(em, (PLpgSQL_row *) stmt->target, index);

	plllvm_ir_emit(ir, "call void @plllvm_pj_sql_end(ptr %%ctx, i32 %d)", index);

	/* the executor has run: a poll before the next statement */
	em->nboxed++;
	em->poll_pending = true;
}

/*
 * exec_stmt_case().  A simple CASE assigns the value of its selector to a
 * variable of that value's type, each WHEN tests it, and the variable is
 * NULL again before the arm runs, or the ELSE.  A CASE that matches nothing
 * and has no ELSE is an error of the statement, not of any expression.
 */
static void
emit_case(PjEmit *em, PLpgSQL_stmt_case *stmt)
{
	const char *done = plllvm_ir_label(em->ir);
	PLpgSQL_var *var = NULL;
	int			boxed0 = em->nboxed;
	bool		certain = false;

	if (stmt->t_expr != NULL)
	{
		const char *datum;
		const char *isnull;

		var = pj_var(em->h, em->func, stmt->t_varno);
		em->hold_reset = !var->datatype->typbyval;
		expr_value(em, stmt->t_expr, &datum, &isnull);
		em->hold_reset = false;
		if (var->datatype->typbyval)
			store_var(em, stmt->t_varno, datum, isnull);
		else
			assign_var(em, var, datum, isnull, true);
	}

	foreach_ptr(PLpgSQL_case_when, cwt, stmt->case_when_list)
	{
		const char *taken;
		const char *then = plllvm_ir_label(em->ir);
		const char *next = plllvm_ir_label(em->ir);
		bool		pending = em->poll_pending;
		int8		fold = -1;

		/* only a searched CASE has arms the event can decide */
		if (stmt->t_expr == NULL)
		{
			skip_dead(em);
			fold = em->folds[em->next_expr];
		}
		if (fold == 0)
		{
			em->next_expr++;
			skip_dead(em);
			continue;
		}
		if (fold == 1)
		{
			em->next_expr++;
			branch(em, then);
			begin_block(em, then);
			emit_stmts(em, cwt->stmts);
			if (em->open)
				branch(em, done);
			certain = true;
			break;
		}

		taken = expr_taken(em, cwt->expr);
		branch_if(em, taken, then, next);
		begin_block(em, then);
		case_discard(em, var);
		emit_stmts(em, cwt->stmts);
		if (em->open)
			branch(em, done);
		begin_block(em, next);
		em->poll_pending = pending;
	}

	case_discard(em, var);
	if (certain)
		skip_dead(em);
	else if (stmt->have_else)
	{
		skip_dead(em);
		emit_stmts(em, stmt->else_stmts);
	}
	else
	{
		plllvm_ir_declare(em->ir, "declare void @plllvm_pj_case_not_found()");
		set_pos(em, stmt->stmtid);
		plllvm_ir_emit(em->ir, "call void @plllvm_pj_case_not_found()");
		plllvm_ir_emit(em->ir, "unreachable");
		em->open = false;
	}
	if (em->open)
		branch(em, done);
	begin_block(em, done);

	poll_if_boxed(em, boxed0);
}

/* the variable of a simple CASE is NULL once the WHENs are done with it */
static void
case_discard(PjEmit *em, PLpgSQL_var *var)
{
	if (var == NULL)
		return;
	if (var->datatype->typbyval)
		store_var(em, var->dno, "0", "true");
	else
		assign_var(em, var, "0", "true", false);
}

static void
emit_if(PjEmit *em, PLpgSQL_stmt_if *stmt)
{
	const char *done = plllvm_ir_label(em->ir);
	List	   *conds = list_make1(stmt->cond);
	List	   *bodies = list_make1(stmt->then_body);
	int			boxed0 = em->nboxed;
	bool		certain = false;

	foreach_ptr(PLpgSQL_if_elsif, elif, stmt->elsif_list)
	{
		conds = lappend(conds, elif->cond);
		bodies = lappend(bodies, elif->stmts);
	}

	for (int i = 0; i < list_length(conds); i++)
	{
		PLpgSQL_expr *cond = list_nth(conds, i);
		const char *taken;
		const char *then = plllvm_ir_label(em->ir);
		const char *next = plllvm_ir_label(em->ir);
		bool		pending = em->poll_pending;
		int8		fold;

		/* what follows a condition that is true is not walked */
		skip_dead(em);
		fold = em->folds[em->next_expr];
		if (fold == 0)
		{
			/* the arm does not run, nor is its condition evaluated */
			em->next_expr++;
			skip_dead(em);
			continue;
		}
		if (fold == 1)
		{
			/* the arm runs, and no other */
			em->next_expr++;
			branch(em, then);
			begin_block(em, then);
			emit_stmts(em, list_nth(bodies, i));
			if (em->open)
				branch(em, done);
			certain = true;
			break;
		}

		taken = expr_taken(em, cond);
		branch_if(em, taken, then, next);
		begin_block(em, then);
		emit_stmts(em, list_nth(bodies, i));
		if (em->open)
			branch(em, done);
		begin_block(em, next);
		em->poll_pending = pending;
	}

	skip_dead(em);
	if (!certain)
	{
		emit_stmts(em, stmt->else_body);
		if (em->open)
			branch(em, done);
	}
	begin_block(em, done);

	poll_if_boxed(em, boxed0);
}

/* past the expressions of the arms that the event excludes */
static void
skip_dead(PjEmit *em)
{
	while (em->next_expr < list_length(em->h->exprs) &&
		   em->dead[em->next_expr])
		em->next_expr++;
}

/*
 * LOOP and WHILE: a head that EXIT leaves and CONTINUE returns to, the
 * condition of a WHILE at its head
 */
static void
emit_loop(PjEmit *em, PLpgSQL_stmt *stmt)
{
	bool		is_while = stmt->cmd_type == PLPGSQL_STMT_WHILE;
	PLpgSQL_stmt_while *wh = (PLpgSQL_stmt_while *) stmt;
	PLpgSQL_stmt_loop *lp = (PLpgSQL_stmt_loop *) stmt;
	const char *head = plllvm_ir_label(em->ir);
	const char *body = plllvm_ir_label(em->ir);
	const char *end = plllvm_ir_label(em->ir);
	int			boxed0 = em->nboxed;
	PjFrame    *frame;

	frame = frame_push(&em->frames, is_while ? wh->label : lp->label, true,
					   false);
	frame->exit_to = end;
	frame->cont_to = head;

	branch(em, head);
	begin_block(em, head);
	if (is_while)
	{
		/* an error after the body reports the WHILE again */
		if (cond_may_raise(em))
			set_pos(em, em->h->nbase + em->next_expr);
		branch_if(em, expr_taken(em, wh->cond), body, end);
		begin_block(em, body);
	}
	emit_body(em, is_while ? wh->body : lp->body, stmt->stmtid);
	if (em->open)
		branch(em, head);

	frame_pop(&em->frames);
	begin_block(em, end);
	poll_if_boxed(em, boxed0);
}

/*
 * Can the next expression raise?  The condition of a WHILE needs its
 * position stored again after the body, but not if all it does is compare:
 * the store is not dead to LLVM, which sees the poll after it.
 */
static bool
cond_may_raise(PjEmit *em)
{
	PjExpr	   *pe = list_nth(em->h->exprs, em->next_expr);

	if (pe->h1 != PJ_H1_READY)
		return false;
	return expr_path(em, pe) == PJ_PATH_BOXED ||
		((pe->path == PJ_PATH_NATIVE || pe->path == PJ_PATH_DATUM) &&
		 may_raise((Node *) pe->tree, em->func));
}

static bool
may_raise(Node *node, void *context)
{
	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_Param:
			/* a field is looked up, a promise is not */
			if (datum_param((PLpgSQL_function *) context, (Param *) node) &&
				((PLpgSQL_function *) context)->datums[((Param *) node)->paramid - 1]->dtype ==
				PLPGSQL_DTYPE_RECFIELD)
				return true;
			break;
		case T_Const:
		case T_BoolExpr:
		case T_NullTest:
		case T_BooleanTest:
			break;
		case T_SubscriptingRef:
			/* a store raises, a fetch only by its subscript */
			if (((SubscriptingRef *) node)->refassgnexpr != NULL)
				return true;
			break;
		case T_OpExpr:
			{
				Oid			opno = ((OpExpr *) node)->opno;
				Oid			negator = get_negator(opno);

				if (get_op_index_interpretation(opno) == NIL &&
					(!OidIsValid(negator) ||
					 get_op_index_interpretation(negator) == NIL))
					return true;
				break;
			}
		default:
			return true;
	}

	return expression_tree_walker(node, may_raise, context);
}

/*
 * exec_stmt_fori: the bounds once, then a counter of our own, so that the
 * body may assign the variable
 */
static void
emit_fori(PjEmit *em, PLpgSQL_stmt_fori *stmt)
{
	plllvm_ir  *ir = em->ir;
	int			id = stmt->stmtid;
	const char *cmp = stmt->reverse ? "slt" : "sgt";
	const char *head = plllvm_ir_label(ir);
	const char *next = plllvm_ir_label(ir);
	const char *update = plllvm_ir_label(ir);
	const char *zero = plllvm_ir_label(ir);
	const char *more = plllvm_ir_label(ir);
	const char *done = plllvm_ir_label(ir);
	PjFrame    *frame;
	const char *datum;
	const char *isnull;
	const char *lo;
	const char *hi;
	const char *step;
	const char *c;
	const char *e;
	const char *out;
	int			boxed0 = em->nboxed;

	plllvm_ir_declare(ir, "declare void @plllvm_pj_for_error(i32)");

	expr_value(em, stmt->lower, &datum, &isnull);
	for_check(em, isnull, PJ_FOR_LOWER_NULL);
	lo = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = trunc i64 %s to i32", lo, datum);

	expr_value(em, stmt->upper, &datum, &isnull);
	for_check(em, isnull, PJ_FOR_UPPER_NULL);
	hi = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = trunc i64 %s to i32", hi, datum);

	if (stmt->step != NULL)
	{
		const char *bad = plllvm_ir_tmp(ir);

		expr_value(em, stmt->step, &datum, &isnull);
		for_check(em, isnull, PJ_FOR_BY_NULL);
		step = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = trunc i64 %s to i32", step, datum);
		plllvm_ir_emit(ir, "%s = icmp sle i32 %s, 0", bad, step);
		for_check(em, bad, PJ_FOR_BY_NOT_POSITIVE);
	}
	else
		step = "1";

	plllvm_ir_emit(ir, "store i32 %s, ptr %%fc%d", lo, id);
	plllvm_ir_emit(ir, "store i32 %s, ptr %%fe%d", hi, id);
	plllvm_ir_emit(ir, "store i32 %s, ptr %%fs%d", step, id);

	/* FOUND is false when the body never runs, true after any exit */
	out = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = icmp %s i32 %s, %s", out, cmp, lo, hi);
	branch_if(em, out, zero, head);

	frame = frame_push(&em->frames, stmt->label, true, true);
	frame->exit_to = more;
	frame->cont_to = next;

	begin_block(em, head);
	c = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = load i32, ptr %%fc%d", c, id);
	datum = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = sext i32 %s to i64", datum, c);
	store_var(em, stmt->var->dno, datum, "false");
	emit_body(em, stmt->body, stmt->stmtid);
	if (em->open)
		branch(em, next);

	frame_pop(&em->frames);

	/* step, unless it would overflow, in which case the loop ends */
	begin_block(em, next);
	{
		const char *s = plllvm_ir_tmp(ir);
		const char *lim = plllvm_ir_tmp(ir);
		const char *ov = plllvm_ir_tmp(ir);
		const char *nc = plllvm_ir_tmp(ir);

		c = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = load i32, ptr %%fc%d", c, id);
		plllvm_ir_emit(ir, "%s = load i32, ptr %%fs%d", s, id);
		if (stmt->reverse)
			plllvm_ir_emit(ir, "%s = add i32 %s, -2147483648", lim, s);
		else
			plllvm_ir_emit(ir, "%s = sub i32 2147483647, %s", lim, s);
		plllvm_ir_emit(ir, "%s = icmp %s i32 %s, %s",
					   ov, stmt->reverse ? "slt" : "sgt", c, lim);
		branch_if(em, ov, more, update);

		begin_block(em, update);
		plllvm_ir_emit(ir, "%s = %s i32 %s, %s", nc,
					   stmt->reverse ? "sub" : "add", c, s);
		plllvm_ir_emit(ir, "store i32 %s, ptr %%fc%d", nc, id);
		e = plllvm_ir_tmp(ir);
		out = plllvm_ir_tmp(ir);
		plllvm_ir_emit(ir, "%s = load i32, ptr %%fe%d", e, id);
		plllvm_ir_emit(ir, "%s = icmp %s i32 %s, %s", out, cmp, nc, e);
		branch_if(em, out, more, head);
	}

	begin_block(em, zero);
	set_found(em, false);
	branch(em, done);
	begin_block(em, more);
	set_found(em, true);
	branch(em, done);
	begin_block(em, done);
	poll_if_boxed(em, boxed0);
}

/* the values the helper left for the targets of statement index */
static void
emit_into_store(PjEmit *em, PLpgSQL_row *row, int index)
{
	plllvm_ir  *ir = em->ir;
	const char *out = plllvm_ir_tmp(ir);

	plllvm_ir_declare(ir, "declare ptr @plllvm_pj_sql_out(ptr, i32)");
	plllvm_ir_emit(ir, "%s = call ptr @plllvm_pj_sql_out(ptr %%ctx, i32 %d)",
				   out, index);
	for (int i = 0; i < row->nfields; i++)
	{
		PLpgSQL_var *var = (PLpgSQL_var *) em->func->datums[row->varnos[i]];
		const char *value = plllvm_ir_tmp(ir);
		const char *flag = plllvm_ir_tmp(ir);
		const char *isnull = plllvm_ir_tmp(ir);
		size_t		at = i * sizeof(PjSqlOut);

		plllvm_ir_emit(ir, "%s = load i64, ptr %s", value,
					   field_ptr(ir, out, at + offsetof(PjSqlOut, value)));
		plllvm_ir_emit(ir, "%s = load i8, ptr %s", flag,
					   field_ptr(ir, out, at + offsetof(PjSqlOut, isnull)));
		plllvm_ir_emit(ir, "%s = trunc i8 %s to i1", isnull, flag);
		if (var->datatype->typbyval)
			store_var(em, var->dno, value, isnull);
		else
			assign_var(em, var, value, isnull, false);
	}
}

/*
 * exec_stmt_fors() with scalar targets or a record.  plllvm_pj_fors_open()
 * opens the portal and moves the first row, _next() the next ones: to a record
 * by themselves, to scalars as values that the code stores.  Every edge out of
 * the loop calls _close().  FOUND is set before the close: the close of a
 * portal of a query that does not write cannot change it.
 */
static void
emit_fors(PjEmit *em, PLpgSQL_stmt_fors *stmt)
{
	plllvm_ir  *ir = em->ir;
	int			index = em->next_expr++;
	const PjExpr *pe = list_nth(em->h->exprs, index);
	PLpgSQL_row *row = stmt->var->dtype == PLPGSQL_DTYPE_ROW ?
		(PLpgSQL_row *) stmt->var : NULL;
	const char *body = plllvm_ir_label(ir);
	const char *next = plllvm_ir_label(ir);
	const char *more = plllvm_ir_label(ir);
	const char *zero = plllvm_ir_label(ir);
	const char *done_true = plllvm_ir_label(ir);
	const char *done = plllvm_ir_label(ir);
	const char *rc = plllvm_ir_tmp(ir);
	const char *taken = plllvm_ir_tmp(ir);
	int			boxed0 = em->nboxed;
	PjFrame    *frame;

	if (pe->owner != stmt->query)
		elog(ERROR, "plpgsql_jit: expression %d out of order", index);

	if (pe->h1 != PJ_H1_SQL)
	{
		emit_deopt(em, index);
		frame = frame_push(&em->frames, stmt->label, true, false);
		frame->exit_to = done;
		frame->cont_to = done;
		emit_stmts(em, stmt->body);
		frame_pop(&em->frames);
		if (em->open)
			branch(em, done);
		begin_block(em, done);
		return;
	}

	plllvm_ir_declare(ir, "declare ptr @plllvm_pj_sql_params(ptr, i32)");
	plllvm_ir_declare(ir, "declare i32 @plllvm_pj_fors_open(ptr, i32)");
	plllvm_ir_declare(ir, "declare i32 @plllvm_pj_fors_next(ptr, i32)");
	plllvm_ir_declare(ir, "declare void @plllvm_pj_fors_close(ptr, i32)");

	if (!bms_is_empty(pe->sql->paramnos))
	{
		const char *params = plllvm_ir_tmp(ir);

		plllvm_ir_emit(ir, "%s = call ptr @plllvm_pj_sql_params(ptr %%ctx, i32 %d)",
					   params, index);
		spill_params(em, params, pe->sql->paramnos, -1);
	}

	plllvm_ir_emit(ir, "%s = call i32 @plllvm_pj_fors_open(ptr %%ctx, i32 %d)",
				   rc, index);
	em->nboxed++;
	/* the targets: the first row, or NULLs for none */
	if (row != NULL)
		emit_into_store(em, row, index);
	plllvm_ir_emit(ir, "%s = icmp ne i32 %s, 0", taken, rc);
	branch_if(em, taken, body, zero);

	frame = frame_push(&em->frames, stmt->label, true, false);
	frame->fors = true;
	frame->fors_idx = index;
	frame->exit_to = done_true;
	frame->cont_to = next;

	begin_block(em, body);
	emit_body(em, stmt->body, stmt->stmtid);
	if (em->open)
		branch(em, next);
	frame_pop(&em->frames);

	begin_block(em, next);
	{
		const char *rc2 = plllvm_ir_tmp(ir);
		const char *taken2 = plllvm_ir_tmp(ir);

		set_pos(em, stmt->stmtid);
		plllvm_ir_emit(ir, "%s = call i32 @plllvm_pj_fors_next(ptr %%ctx, i32 %d)",
					   rc2, index);
		plllvm_ir_emit(ir, "%s = icmp ne i32 %s, 0", taken2, rc2);
		branch_if(em, taken2, more, done_true);
	}
	begin_block(em, more);
	if (row != NULL)
		emit_into_store(em, row, index);
	branch(em, body);

	begin_block(em, zero);
	set_found(em, false);
	plllvm_ir_emit(ir, "call void @plllvm_pj_fors_close(ptr %%ctx, i32 %d)", index);
	branch(em, done);
	begin_block(em, done_true);
	set_found(em, true);
	plllvm_ir_emit(ir, "call void @plllvm_pj_fors_close(ptr %%ctx, i32 %d)", index);
	branch(em, done);
	begin_block(em, done);
	em->poll_pending = true;
	poll_if_boxed(em, boxed0);
}

/*
 * Close the portals of the FORs over a query between here and target (all of
 * them for a RETURN), innermost first.  The value of a RETURN is out before.
 */
static void
fors_close_crossed(PjEmit *em, PjFrame *target)
{
	foreach_ptr(PjFrame, f, em->frames)
	{
		if (f == target)
			break;
		if (f->fors)
			plllvm_ir_emit(em->ir, "call void @plllvm_pj_fors_close(ptr %%ctx, i32 %d)",
						   f->fors_idx);
	}
}

static void
emit_exit(PjEmit *em, PLpgSQL_stmt_exit *stmt)
{
	PjFrame    *target;
	bool		crossed;
	const char *skip = NULL;

	if (stmt->cond != NULL)
	{
		const char *taken = expr_taken(em, stmt->cond);
		const char *go = plllvm_ir_label(em->ir);

		skip = plllvm_ir_label(em->ir);
		branch_if(em, taken, go, skip);
		begin_block(em, go);
	}

	target = frame_find(em->frames, stmt->label, !stmt->is_exit, &crossed);
	Assert(target != NULL);

	/* a FOR that is left sets FOUND (exec_stmt_fori), and closes its portal */
	if (crossed)
		set_found(em, true);
	fors_close_crossed(em, target);
	branch(em, stmt->is_exit ? target->exit_to : target->cont_to);

	if (skip != NULL)
		begin_block(em, skip);
}

static void
emit_return(PjEmit *em, PLpgSQL_stmt_return *stmt)
{
	plllvm_ir  *ir = em->ir;
	const char *datum = "0";
	const char *isnull = "false";
	const char *at;
	const char *z;

	/*
	 * the handler copies a result passed by reference before anything resets
	 * it
	 */
	em->in_return = true;
	if (stmt->retvarno >= 0 &&
		em->func->datums[stmt->retvarno]->dtype == PLPGSQL_DTYPE_ROW)
		return_row(em, &datum);
	else if (stmt->retvarno >= 0 &&
			 em->func->datums[stmt->retvarno]->dtype == PLPGSQL_DTYPE_REC)
	{
		record_value(ir, stmt->retvarno, InvalidOid, &datum, &isnull);
		if (!em->h->trig)
			return_tuple(em, &datum, isnull, RECORDOID);
	}
	else if (stmt->retvarno >= 0)
		expr_value(em, stmt, &datum, &isnull);
	else if (stmt->expr != NULL)
	{
		const PjExpr *pe = list_nth(em->h->exprs, em->next_expr);

		expr_value(em, stmt->expr, &datum, &isnull);
		if (pe->ret_tuple && pe->h1 == PJ_H1_READY && !em->h->trig)
			return_tuple(em, &datum, isnull, pe->type);
	}
	else if (em->func->fn_rettype != VOIDOID)
		isnull = "true";
	em->in_return = false;
	fors_close_crossed(em, NULL);

	/*
	 * A trigger's value is the tuple the trigger returns, formed after the
	 * loops are closed: the null flag of the context is not the value's by
	 * then, so it travels as an argument
	 */
	if (em->h->trig)
	{
		return_trigger(em, &datum, isnull);
		isnull = "false";
	}

	at = field_ptr(ir, "%fcinfo", offsetof(FunctionCallInfoBaseData, isnull));
	z = plllvm_ir_tmp(ir);
	plllvm_ir_emit(ir, "%s = zext i1 %s to i8", z, isnull);
	plllvm_ir_emit(ir, "store i8 %s, ptr %s", z, at);
	plllvm_ir_emit(ir, "ret i64 %s", datum);
	em->open = false;
}

/*
 * The result of a trigger function, as plpgsql_exec_trigger() returns it.  What
 * fails there is no expression: the position is the exit of the function.
 */
static void
return_trigger(PjEmit *em, const char **datum, const char *isnull)
{
	plllvm_ir  *ir = em->ir;
	const char *result = plllvm_ir_tmp(ir);

	set_pos(em, em->h->exit_pos);
	plllvm_ir_declare(ir, "declare i64 @plllvm_pj_trig_ret(ptr, ptr, i64, i1)");
	plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_trig_ret(ptr %%ctx, ptr %%fcinfo, i64 %s, i1 %s)",
				   result, *datum, isnull);
	*datum = result;
}

/*
 * The result of a function with several OUT parameters: a row of their
 * values, as exec_eval_datum() forms it, then converted as any composite
 * result is
 */
static void
return_row(PjEmit *em, const char **datum)
{
	plllvm_ir  *ir = em->ir;
	PLpgSQL_row *row = (PLpgSQL_row *) em->func->datums[em->func->out_param_varno];
	const char *formed = plllvm_ir_tmp(ir);

	for (int i = 0; i < row->nfields; i++)
	{
		int			dno = row->varnos[i];
		const char *value = plllvm_ir_tmp(ir);
		const char *n = plllvm_ir_tmp(ir);
		const char *z = plllvm_ir_tmp(ir);

		plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", value, dno);
		plllvm_ir_emit(ir, "%s = load i1, ptr %%n%d", n, dno);
		plllvm_ir_emit(ir, "%s = zext i1 %s to i8", z, n);
		plllvm_ir_emit(ir, "store i64 %s, ptr %s", value,
					   field_ptr(ir, "%rv", i * sizeof(Datum)));
		plllvm_ir_emit(ir, "store i8 %s, ptr %s", z,
					   field_ptr(ir, "%rn", i * sizeof(bool)));
	}

	/* the exit's error is the function's, as the interpreter's */
	set_pos(em, em->h->exit_pos);
	plllvm_ir_declare(ir, "declare i64 @plllvm_pj_ret_row(ptr, ptr, ptr)");
	plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_ret_row(ptr %%ctx, ptr %%rv, ptr %%rn)",
				   formed);
	*datum = formed;
	return_tuple(em, datum, "false", RECORDOID);
}

/*
 * The value of a RETURN of a function with a composite result, as
 * plpgsql_exec_function() converts it to the declared type.  What fails
 * there is no expression: the position is the exit of the function.
 */
static void
return_tuple(PjEmit *em, const char **datum, const char *isnull, Oid type)
{
	plllvm_ir  *ir = em->ir;
	const char *result = plllvm_ir_tmp(ir);

	if (em->cur != em->h->exit_pos)
		set_pos(em, em->h->exit_pos);
	plllvm_ir_declare(ir, "declare i64 @plllvm_pj_ret_tuple(ptr, ptr, i64, i1, i32)");
	plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_ret_tuple(ptr %%ctx, ptr %%fcinfo, i64 %s, i1 %s, i32 %u)",
				   result, *datum, isnull, type);
	*datum = result;
}

/*
 * exec_stmt_raise() without options.  The message is built as it does: for
 * each % in turn the parameter is evaluated, converted and its memory
 * released, so the effects of the parameters and of their output functions
 * come in its order, and the message is formatted whether anybody will
 * receive it or not.  An error of an expression names that expression; the
 * conversion and the message are the statement's, since the interpreter has
 * marked no expression by then.
 */
static void
emit_raise(PjEmit *em, PLpgSQL_stmt_raise *stmt)
{
	plllvm_ir  *ir = em->ir;
	int			sqlstate = 0;
	const char *fixed = "null";

	if (raise_bare(stmt))
	{
		plllvm_ir_declare(ir, "declare void @plllvm_pj_raise_bare()");
		plllvm_ir_emit(ir, "call void @plllvm_pj_raise_bare()");
		plllvm_ir_emit(ir, "unreachable");
		em->open = false;
		return;
	}

	if (stmt->condname != NULL)
		sqlstate = plllvm_pj_err_condition(stmt->condname);
	if (sqlstate == 0 && stmt->elog_level >= ERROR)
		sqlstate = ERRCODE_RAISE_EXCEPTION;

	if (stmt->message == NULL)
		fixed = raise_string(em, stmt->condname);
	else
	{
		ListCell   *param = list_head(stmt->params);
		StringInfoData lit;

		if (param != NULL)
		{
			plllvm_ir_declare(ir, "declare void @plllvm_pj_raise_start(ptr)");
			plllvm_ir_emit(ir, "call void @plllvm_pj_raise_start(ptr %%ctx)");
		}

		/* the text between the placeholders, with %% as % */
		initStringInfo(&lit);
		for (const char *cp = stmt->message; *cp; cp++)
		{
			if (cp[0] != '%')
				appendStringInfoChar(&lit, cp[0]);
			else if (cp[1] == '%')
			{
				appendStringInfoChar(&lit, '%');
				cp++;
			}
			else
			{
				raise_text(em, lit.data);
				resetStringInfo(&lit);
				raise_param(em, lfirst(param));
				param = lnext(stmt->params, param);
			}
		}
		if (stmt->params == NIL)
			fixed = raise_string(em, lit.data);
		else
			raise_text(em, lit.data);
	}

	plllvm_ir_declare(ir, "declare void @plllvm_pj_raise(ptr, i32, i32, ptr)");
	plllvm_ir_emit(ir,
				   "call void @plllvm_pj_raise(ptr %%ctx, i32 %d, i32 %d, ptr %s)",
				   stmt->elog_level, sqlstate, fixed);
	if (stmt->elog_level >= ERROR)
	{
		plllvm_ir_emit(ir, "unreachable");
		em->open = false;
	}
}

/* a string of the harvest, as an operand */
static const char *
raise_string(PjEmit *em, const char *str)
{
	return psprintf("inttoptr (i64 " UINT64_FORMAT " to ptr)",
					(uint64) (uintptr_t) MemoryContextStrdup(em->h->cxt, str));
}

static void
raise_text(PjEmit *em, const char *text)
{
	if (text[0] == '\0')
		return;
	plllvm_ir_declare(em->ir, "declare void @plllvm_pj_raise_text(ptr, ptr)");
	plllvm_ir_emit(em->ir, "call void @plllvm_pj_raise_text(ptr %%ctx, ptr %s)",
				   raise_string(em, text));
}

/*
 * The next parameter of a RAISE: evaluate it, print it, and only then let the
 * memory of the evaluation go, since the value may live in it
 */
static void
raise_param(PjEmit *em, PLpgSQL_expr *expr)
{
	plllvm_ir  *ir = em->ir;
	PjExpr	   *pe = list_nth(em->h->exprs, em->next_expr);
	const char *datum;
	const char *isnull;

	em->hold_reset = true;
	expr_value(em, expr, &datum, &isnull);
	em->hold_reset = false;

	/* pe->pos is the statement's */
	if (em->cur != pe->pos)
		set_pos(em, pe->pos);
	plllvm_ir_declare(ir, "declare void @plllvm_pj_raise_param(ptr, i64, i1, i32)");
	plllvm_ir_emit(ir, "call void @plllvm_pj_raise_param(ptr %%ctx, i64 %s, i1 %s, i32 %d)",
				   datum, isnull, (int32) pe->type);

	if (em->reset_held)
	{
		plllvm_ir_declare(ir, "declare void @plllvm_pj_boxed_reset(ptr)");
		plllvm_ir_emit(ir, "call void @plllvm_pj_boxed_reset(ptr %%ctx)");
		em->reset_held = false;
	}
}

/*
 * The next expression of the walk, as a Datum and a null flag.  An
 * expression that is not planned yet leaves the call to the interpreter.
 */
static void
expr_value(PjEmit *em, const void *owner, const char **datum,
		   const char **isnull)
{
	plllvm_ir  *ir = em->ir;
	int			index = em->next_expr++;
	PjExpr	   *pe = list_nth(em->h->exprs, index);

	if (pe->owner != owner)
		elog(ERROR, "plpgsql_jit: expression %d out of order", index);

	if (pe->h1 != PJ_H1_READY)
	{
		emit_deopt(em, index);
		*datum = "0";
		*isnull = "true";
		return;
	}

	if (pe->path == PJ_PATH_FOLD)
	{
		*datum = psprintf(INT64_FORMAT, (int64) pe->folded->constvalue);
		*isnull = pe->folded->constisnull ? "true" : "false";
		return;
	}

	if (pe->path == PJ_PATH_MOVE && pe->cast_tree == NULL)
	{
		/* the Datum as it is, of any type passed by value */
		if (IsA(pe->tree, Const))
		{
			const Const *c = (const Const *) pe->tree;

			*datum = psprintf(INT64_FORMAT, (int64) c->constvalue);
			*isnull = c->constisnull ? "true" : "false";
		}
		else
		{
			int			dno = ((const Param *) pe->tree)->paramid - 1;

			*datum = plllvm_ir_tmp(ir);
			*isnull = plllvm_ir_tmp(ir);
			plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", *datum, dno);
			plllvm_ir_emit(ir, "%s = load i1, ptr %%n%d", *isnull, dno);
		}
		return;
	}

	{
		plllvm_value val;

		/* the position of an expression that can raise names it */
		if ((expr_path(em, pe) == PJ_PATH_BOXED ||
			 may_raise((Node *) pe->tree, em->func)) &&
			em->cur != em->h->nbase + index)
			set_pos(em, em->h->nbase + index);

		if (expr_path(em, pe) == PJ_PATH_BOXED)
		{
			boxed_value(em, index, pe, datum, isnull);
			if (pe->cast_tree == NULL)
				return;
			unbox(ir, *datum, *isnull, pe->type, &val);
		}
		else if (pe->path == PJ_PATH_DATUM)
		{
			Param	   *p = (Param *) pe->tree;

			record_value(ir, p->paramid - 1, p->paramtype, datum, isnull);
			if (pe->cast_tree == NULL)
				return;
			unbox(ir, *datum, *isnull, pe->type, &val);
		}
		else
		{
			plllvm_expr_emit(ir, pe->tree, &em->env.base, &val);
			if (pe->ncalls > pe->cast_calls)
				site_done(em, index, pe);
		}

		if (pe->cast_tree != NULL)
		{
			plllvm_value src = val;

			/* the expression is done: the error is the statement's */
			if (pe->cast_raises)
				set_pos(em, pe->pos);
			plllvm_expr_emit_cast(ir, pe->cast_tree, &em->env.base, &src, &val);
			if (pe->cast_calls > 0)
				site_done(em, index, pe);
		}
		*datum = plllvm_expr_box(ir, &val);
		*isnull = val.isnull;
	}
}

/*
 * An expression that is not planned yet: the call goes to the interpreter,
 * which plans it, and the code goes on in a block nothing reaches
 */
static void
emit_deopt(PjEmit *em, int index)
{
	plllvm_ir  *ir = em->ir;
	const char *at = field_ptr(ir, "%ctx", offsetof(PjCtx, deopt));

	plllvm_ir_emit(ir, "store i32 %d, ptr %s", index + 1, at);
	plllvm_ir_emit(ir, "ret i64 0");
	em->open = false;
	reopen(em);
}

/* what the code does with an expression: path, but for pj_codegen = boxed */
static PjPath
expr_path(PjEmit *em, const PjExpr *pe)
{
	if (pe->path == PJ_PATH_NATIVE && em->all_boxed)
		return PJ_PATH_BOXED;
	return pe->path;
}

/*
 * Run the expression in the executor: store the variables it reads into the
 * parameters, evaluate, and reset the memory the evaluation used once the
 * value is out (a RETURN is the handler's to copy)
 */
static void
boxed_value(PjEmit *em, int index, const PjExpr *pe, const char **datum,
			const char **isnull)
{
	plllvm_ir  *ir = em->ir;
	const char *raw = plllvm_ir_tmp(ir);
	const char *flag = plllvm_ir_tmp(ir);
	const char *null = plllvm_ir_tmp(ir);

	plllvm_ir_declare(ir, "declare ptr @plllvm_pj_params(ptr)");
	plllvm_ir_declare(ir, "declare i64 @plllvm_pj_boxed_eval(ptr, i32)");
	plllvm_ir_declare(ir, "declare void @plllvm_pj_boxed_reset(ptr)");

	if (pe->params != NULL)
	{
		const char *params = plllvm_ir_tmp(ir);

		plllvm_ir_emit(ir, "%s = call ptr @plllvm_pj_params(ptr %%ctx)",
					   params);
		spill_params(em, params, pe->params, pe->rw);
	}

	plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_boxed_eval(ptr %%ctx, i32 %d)",
				   raw, index);
	plllvm_ir_emit(ir, "%s = load i8, ptr %s", flag,
				   field_ptr(ir, "%ctx", offsetof(PjCtx, isnull)));
	plllvm_ir_emit(ir, "%s = icmp ne i8 %s, 0", null, flag);
	if (em->hold_reset)
		em->reset_held = true;
	else if (!em->in_return)
		plllvm_ir_emit(ir, "call void @plllvm_pj_boxed_reset(ptr %%ctx)");

	/* a poll before the next statement, as PL/pgSQL's */
	em->nboxed++;
	em->poll_pending = true;

	*datum = raw;
	*isnull = null;
}

/*
 * Store the variables of set into the parameters at params: the value and the
 * null flag of each.  An array goes read-only, but the one that an assignment
 * may change in place, rw, which has a twin that may be written.
 */
static void
spill_params(PjEmit *em, const char *params, const Bitmapset *set, int rw)
{
	plllvm_ir  *ir = em->ir;
	int			dno = -1;

	while ((dno = bms_next_member(set, dno)) >= 0)
	{
		const char *value;
		const char *n;
		const char *z;
		size_t		at = dno * sizeof(ParamExternData);

		/* a field of a record has no slot here: its readers fetch it */
		if (pj_var(em->h, em->func, dno) == NULL)
			continue;
		value = plllvm_ir_tmp(ir);
		n = plllvm_ir_tmp(ir);
		z = plllvm_ir_tmp(ir);

		plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", value, dno);
		plllvm_ir_emit(ir, "%s = load i1, ptr %%n%d", n, dno);
		plllvm_ir_emit(ir, "%s = zext i1 %s to i8", z, n);
		if (pj_var(em->h, em->func, dno)->datatype->typisarray)
		{
			const char *ro = plllvm_ir_tmp(ir);

			plllvm_ir_declare(ir, "declare i64 @plllvm_pj_param_ro(i64, i1)");
			plllvm_ir_emit(ir, "%s = call i64 @plllvm_pj_param_ro(i64 %s, i1 %s)",
						   ro, value, n);
			if (dno == rw)
			{
				const char *own = plllvm_ir_tmp(ir);
				const char *rwv = plllvm_ir_tmp(ir);
				size_t		twin = (em->func->ndatums + dno) *
					sizeof(ParamExternData);

				plllvm_ir_declare(ir, "declare i64 @plllvm_pj_param_rw(i64, i1, i1)");
				plllvm_ir_emit(ir, "%s = load i1, ptr %%o%d", own, dno);
				plllvm_ir_emit(ir,
							   "%s = call i64 @plllvm_pj_param_rw(i64 %s, i1 %s, i1 %s)",
							   rwv, value, n, own);
				plllvm_ir_emit(ir, "store i64 %s, ptr %s", rwv,
							   field_ptr(ir, params,
										 twin + offsetof(ParamExternData, value)));
				plllvm_ir_emit(ir, "store i8 %s, ptr %s", z,
							   field_ptr(ir, params,
										 twin + offsetof(ParamExternData, isnull)));
			}
			value = ro;
		}
		plllvm_ir_emit(ir, "store i64 %s, ptr %s", value,
					   field_ptr(ir, params,
								 at + offsetof(ParamExternData, value)));
		plllvm_ir_emit(ir, "store i8 %s, ptr %s", z,
					   field_ptr(ir, params,
								 at + offsetof(ParamExternData, isnull)));
	}
}

/*
 * After an expression with calls: what the evaluation of the executor does
 * once its value is out, but a RETURN's value is the handler's to copy, so
 * it is not freed.  The callee may have run user code, so EXECUTE is checked
 * again, and a poll comes before the next statement.
 */
static void
site_done(PjEmit *em, int index, const PjExpr *pe)
{
	int			flags = PJ_DONE_RECHECK;

	if (em->hold_reset)
		em->reset_held = true;
	else if (!em->in_return)
		flags |= PJ_DONE_RESET;

	em->nboxed++;
	em->poll_pending = true;

	plllvm_ir_declare(em->ir, "declare void @plllvm_pj_site_done(ptr, i32, i32)");
	plllvm_ir_emit(em->ir, "call void @plllvm_pj_site_done(ptr %%ctx, i32 %d, i32 %d)",
				   index, flags);
}

/* is the next expression true? NULL is not */
static const char *
expr_taken(PjEmit *em, const void *owner)
{
	plllvm_ir  *ir = em->ir;
	const char *datum;
	const char *isnull;
	const char *nz = plllvm_ir_tmp(ir);
	const char *nn = plllvm_ir_tmp(ir);
	const char *taken = plllvm_ir_tmp(ir);

	expr_value(em, owner, &datum, &isnull);
	plllvm_ir_emit(ir, "%s = icmp ne i64 %s, 0", nz, datum);
	plllvm_ir_emit(ir, "%s = xor i1 %s, true", nn, isnull);
	plllvm_ir_emit(ir, "%s = and i1 %s, %s", taken, nz, nn);
	return taken;
}

static void
store_var(PjEmit *em, int dno, const char *datum, const char *isnull)
{
	plllvm_ir_emit(em->ir, "store i64 %s, ptr %%v%d", datum, dno);
	plllvm_ir_emit(em->ir, "store i1 %s, ptr %%n%d", isnull, dno);
}

/*
 * The value of an expression into a variable passed by reference
 * (plllvm_pj_assign).  What the evaluation allocated is reset only now, as
 * the value lives there.
 */
static void
assign_var(PjEmit *em, PLpgSQL_var *var, const char *datum, const char *isnull,
		   bool evaluated)
{
	plllvm_ir  *ir = em->ir;
	int			dno = var->dno;
	const char *old = plllvm_ir_tmp(ir);
	const char *owned = plllvm_ir_tmp(ir);
	const char *value = plllvm_ir_tmp(ir);
	const char *kept = plllvm_ir_tmp(ir);

	/* the copy can fail: the error is the statement's, not the expression's */
	if (evaluated)
		set_pos(em, ((PjExpr *) list_nth(em->h->exprs, em->next_expr - 1))->pos);
	plllvm_ir_emit(ir, "%s = load i64, ptr %%v%d", old, dno);
	plllvm_ir_emit(ir, "%s = load i1, ptr %%o%d", owned, dno);
	if (var->datatype->typisarray)
	{
		plllvm_ir_declare(ir,
						  "declare i64 @plllvm_pj_assign_array(ptr, i64, i1, i64, i1)");
		plllvm_ir_emit(ir,
					   "%s = call i64 @plllvm_pj_assign_array(ptr %%ctx, i64 %s, i1 %s, i64 %s, i1 %s)",
					   value, old, owned, datum, isnull);
	}
	else
	{
		plllvm_ir_declare(ir,
						  "declare i64 @plllvm_pj_assign(ptr, i64, i1, i64, i1, i32)");
		plllvm_ir_emit(ir,
					   "%s = call i64 @plllvm_pj_assign(ptr %%ctx, i64 %s, i1 %s, i64 %s, i1 %s, i32 %d)",
					   value, old, owned, datum, isnull, var->datatype->typlen);
	}
	plllvm_ir_emit(ir, "store i64 %s, ptr %%v%d", value, dno);
	plllvm_ir_emit(ir, "store i1 %s, ptr %%n%d", isnull, dno);
	plllvm_ir_emit(ir, "%s = xor i1 %s, true", kept, isnull);
	plllvm_ir_emit(ir, "store i1 %s, ptr %%o%d", kept, dno);

	if (em->reset_held)
	{
		plllvm_ir_declare(ir, "declare void @plllvm_pj_boxed_reset(ptr)");
		plllvm_ir_emit(ir, "call void @plllvm_pj_boxed_reset(ptr %%ctx)");
		em->reset_held = false;
	}
}

/* what the evaluation of the value left for a reset, once it is stored */
static void
held_reset(PjEmit *em)
{
	if (!em->reset_held)
		return;
	plllvm_ir_declare(em->ir, "declare void @plllvm_pj_boxed_reset(ptr)");
	plllvm_ir_emit(em->ir, "call void @plllvm_pj_boxed_reset(ptr %%ctx)");
	em->reset_held = false;
}

/* a NOT NULL variable takes no NULL (exec_assign_value()) */
static void
check_not_null(PjEmit *em, PLpgSQL_var *var, const char *isnull)
{
	plllvm_ir  *ir = em->ir;
	const char *bad = plllvm_ir_label(ir);
	const char *ok = plllvm_ir_label(ir);
	char	   *name;

	if (!var->notnull)
		return;

	name = MemoryContextStrdup(em->h->cxt, var->refname);
	plllvm_ir_declare(ir, "declare void @plllvm_pj_not_null(ptr)");
	branch_if(em, isnull, bad, ok);
	begin_block(em, bad);
	/* the expression is done: the error is the statement's */
	if (!em->nopos)
	{
		PjExpr	   *last = list_nth(em->h->exprs, em->next_expr - 1);

		plllvm_ir_emit(ir, "store i32 %d, ptr %%ctx", last->pos);
	}
	plllvm_ir_emit(ir,
				   "call void @plllvm_pj_not_null(ptr inttoptr (i64 "
				   UINT64_FORMAT " to ptr))",
				   (uint64) (uintptr_t) name);
	plllvm_ir_emit(ir, "unreachable");
	em->open = false;
	begin_block(em, ok);
}

/* raise the error what of a FOR, if failed is true */
static void
for_check(PjEmit *em, const char *failed, PjForError what)
{
	plllvm_ir  *ir = em->ir;
	const char *bad = plllvm_ir_label(ir);
	const char *ok = plllvm_ir_label(ir);

	branch_if(em, failed, bad, ok);
	begin_block(em, bad);
	/* the bound is done: the error is the statement's */
	if (!em->nopos)
	{
		PjExpr	   *last = list_nth(em->h->exprs, em->next_expr - 1);

		plllvm_ir_emit(ir, "store i32 %d, ptr %%ctx", last->pos);
	}
	plllvm_ir_emit(ir, "call void @plllvm_pj_for_error(i32 %d)", (int) what);
	plllvm_ir_emit(ir, "unreachable");
	em->open = false;
	begin_block(em, ok);
}

static void
set_found(PjEmit *em, bool value)
{
	store_var(em, em->func->found_varno, value ? "1" : "0", "false");
}

static void
set_pos(PjEmit *em, int index)
{
	if (!em->nopos)
		plllvm_ir_emit(em->ir, "store i32 %d, ptr %%ctx", index);
	em->cur = index;
}

/*
 * The position of the statement, where PL/pgSQL's err_stmt is while it runs
 */
static void
stmt_enter(PjEmit *em, PLpgSQL_stmt *stmt)
{
	int			index = stmt->stmtid;

	/*
	 * The statement's first expression names the position of both, but not
	 * for a RAISE: its parameters are evaluated and printed one by one, and
	 * only an error of the expression itself names it.
	 */
	if (stmt->cmd_type != PLPGSQL_STMT_RAISE &&
		em->next_expr < list_length(em->h->exprs) &&
		((PjExpr *) list_nth(em->h->exprs, em->next_expr))->pos == stmt->stmtid)
		index = em->h->nbase + em->next_expr;
	set_pos(em, index);
	if (em->poll_pending)
	{
		em->poll_pending = false;
		poll(em, stmt->stmtid);
	}
}

/*
 * A cancel is no error of an expression: stmtid, or none, is the position
 * while the interrupt is processed
 */
static void
poll(PjEmit *em, int stmtid)
{
	if (em->nopos || stmtid < 0)
	{
		plllvm_ir_emit(em->ir, "call void @plllvm_cfi()");
		return;
	}
	plllvm_ir_declare(em->ir, "declare void @plllvm_pj_cfi(ptr, i32)");
	plllvm_ir_emit(em->ir, "call void @plllvm_pj_cfi(ptr %%ctx, i32 %d)",
				   stmtid);
}

/* some path to here may have run the executor since boxed0 */
static void
poll_if_boxed(PjEmit *em, int boxed0)
{
	if (em->nboxed != boxed0)
		em->poll_pending = true;
}

static void
begin_block(PjEmit *em, const char *label)
{
	plllvm_ir_block(em->ir, label);
	em->open = true;
	em->cur = -1;
}

static void
branch(PjEmit *em, const char *label)
{
	plllvm_ir_emit(em->ir, "br label %%%s", label);
	em->open = false;
}

static void
branch_if(PjEmit *em, const char *cond, const char *yes, const char *no)
{
	plllvm_ir_emit(em->ir, "br i1 %s, label %%%s, label %%%s", cond, yes, no);
	em->open = false;
}

/* code after a terminator goes to a block that nothing reaches */
static void
reopen(PjEmit *em)
{
	if (!em->open)
		begin_block(em, plllvm_ir_label(em->ir));
}

static const char *
field_ptr(plllvm_ir *ir, const char *base, size_t offset)
{
	const char *addr = plllvm_ir_tmp(ir);

	plllvm_ir_emit(ir, "%s = getelementptr inbounds i8, ptr %s, i64 %zu",
				   addr, base, offset);
	return addr;
}
