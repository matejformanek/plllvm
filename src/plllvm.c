/*-------------------------------------------------------------------------
 *
 * plllvm.c
 *
 *			  module initialization, call handler and validator of
 *			  the PL/LLVM procedural language
 *
 * by Matěj Formánek 2026
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) A body is LLVM IR whose entry "i64 @f(ptr %fcinfo)" is called as a
 *    version 1 function.  The handler adds only the pin, the error context,
 *    the frame and the SPI connection; argument and NULL handling are the
 *    IR's.
 *
 * 2) There is no inline handler, so PostgreSQL itself rejects DO blocks.
 *
 * 3) A body that uses a call, text or memory helper runs in a frame
 *    (plllvm_runtime.c).  The steps of the handler keep a fixed order.
 *
 */
#include "postgres.h"

#include <limits.h>

#include "access/xact.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/datum.h"
#include "utils/guc.h"
#include "utils/syscache.h"

#include "plllvm.h"
#include "plllvm_jit.h"
#include "plllvm_pj.h"

#ifdef PG_MODULE_MAGIC_EXT

PG_MODULE_MAGIC_EXT(
					.name = "plllvm",
					.version = PLLLVM_VERSION
);

#else

PG_MODULE_MAGIC;

#endif

PG_FUNCTION_INFO_V1(plllvm_call_handler);
PG_FUNCTION_INFO_V1(plllvm_validator);

bool		plllvm_regress_test_mode = false;
char	   *plllvm_types_bc_path = NULL;
int			plllvm_ops = PLLLVM_OPS_COPIES;
char	   *plllvm_backend_bc_path = NULL;
int			plllvm_opt_level = 2;
bool		plllvm_dump_ir = false;
int			plllvm_max_resident_compiles = 2000;
int			plllvm_max_ir_instructions = 100000;
int			plllvm_debug_inject = PLLLVM_INJECT_NONE;
bool		plllvm_auto_checks = true;
bool		plllvm_expr_jit = false;
bool		plllvm_expr_eager = false;
int			plllvm_expr_opt_level = 2;
int			plllvm_expr_max_programs = 1000;
bool		plllvm_plpgsql_jit = true;
int			plllvm_pj_opt_level = 2;
int			plllvm_pj_codegen = PLLLVM_PJ_NATIVE;

static const struct config_enum_entry debug_inject_options[] = {
	{"none", PLLLVM_INJECT_NONE, false},
	{"llvm_fatal", PLLLVM_INJECT_LLVM_FATAL, false},
	{"bad_alloc", PLLLVM_INJECT_BAD_ALLOC, false},
	{"translate_cancel", PLLLVM_INJECT_TRANSLATE_CANCEL, false},
	{"foreign_plugin", PLLLVM_INJECT_FOREIGN_PLUGIN, false},
	{"pj_bad_signature", PLLLVM_INJECT_PJ_BAD_SIGNATURE, false},
	{"pj_bad_cast_repr", PLLLVM_INJECT_PJ_BAD_CAST_REPR, false},
	{"pj_sql_replan", PLLLVM_INJECT_PJ_SQL_REPLAN, false},
	{"pj_verify_route", PLLLVM_INJECT_PJ_VERIFY_ROUTE, false},
	{NULL, 0, false}
};

static const struct config_enum_entry ops_options[] = {
	{"copies", PLLLVM_OPS_COPIES, false},
	{"backend", PLLLVM_OPS_BACKEND, false},
	{NULL, 0, false}
};

static const struct config_enum_entry pj_codegen_options[] = {
	{"native", PLLLVM_PJ_NATIVE, false},
	{"nopos", PLLLVM_PJ_NOPOS, false},
	{"boxed", PLLLVM_PJ_BOXED, false},
	{"v1", PLLLVM_PJ_V1, false},
	{NULL, 0, false}
};

static void types_bc_path_assign(const char *newval, void *extra);
static void call_end(plllvm_function *func, plllvm_frame *frame);
static void exec_error_callback(void *arg);
static void plllvm_xact_callback(XactEvent event, void *arg);
static void plllvm_subxact_callback(SubXactEvent event,
									SubTransactionId mySubid,
									SubTransactionId parentSubid,
									void *arg);

/*
 * Module initialization
 */
void
_PG_init(void)
{
	static bool inited = false;

	if (inited)
		return;

	DefineCustomBoolVariable("plllvm.regress_test_mode",
							 gettext_noop("Reduces volatile output (times, addresses) for regression tests."),
							 NULL,
							 &plllvm_regress_test_mode,
							 false,
							 PGC_USERSET, 0,
							 NULL, NULL, NULL);

	DefineCustomStringVariable("plllvm.types_bc_path",
							   gettext_noop("Sets the path of plllvm_types.bc."),
							   gettext_noop("Read when a session first uses LLVM. Empty means plllvm/plllvm_types.bc next to the plllvm library."),
							   &plllvm_types_bc_path,
							   "",
							   PGC_SUSET, GUC_NOT_IN_SAMPLE,
							   NULL, types_bc_path_assign, NULL);

	DefineCustomEnumVariable("plllvm.ops",
							 gettext_noop("Sets what the operators of compiled code are."),
							 gettext_noop("copies are plllvm's own bodies; backend is the server's own functions, inlined from bitcode where there is some. Read when a session first uses LLVM."),
							 &plllvm_ops,
							 PLLLVM_OPS_COPIES,
							 ops_options,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomStringVariable("plllvm.backend_bc_path",
							   gettext_noop("Sets the path of plllvm_backend.bc, the bitcode of the server's operator functions."),
							   gettext_noop("Read when a session first uses LLVM, with plllvm.ops = backend. Empty means plllvm/plllvm_backend.bc next to the plllvm library, none means no bitcode."),
							   &plllvm_backend_bc_path,
							   "",
							   PGC_SUSET, GUC_NOT_IN_SAMPLE,
							   NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.opt_level",
							gettext_noop("Sets the LLVM optimization level of compiled functions."),
							NULL,
							&plllvm_opt_level,
							2, 0, 3,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomBoolVariable("plllvm.dump_ir",
							 gettext_noop("Logs the optimized IR of every compiled function."),
							 NULL,
							 &plllvm_dump_ir,
							 false,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.max_resident_compiles",
							gettext_noop("Sets the maximum number of compiles kept in a session."),
							gettext_noop("The limit is per kind: PL/LLVM functions and plpgsql_jit functions each get this many. "
										 "Replaced code is freed when its function is next called with the same input collation; "
										 "code of dropped functions stays until the session ends."),
							&plllvm_max_resident_compiles,
							2000, 1, 1000000,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.max_ir_instructions",
							gettext_noop("Sets the maximum number of IR instructions of a function body."),
							gettext_noop("Zero turns the limit off."),
							&plllvm_max_ir_instructions,
							100000, 0, INT_MAX,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomEnumVariable("plllvm.debug_inject",
							 gettext_noop("Raises an LLVM error in the next compile, for testing."),
							 NULL,
							 &plllvm_debug_inject,
							 PLLLVM_INJECT_NONE,
							 debug_inject_options,
							 PGC_SUSET, GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plllvm.auto_checks",
							 gettext_noop("Inserts interrupt and stack depth checks into compiled loops and recursion."),
							 gettext_noop("Turn it off only for measurements."),
							 &plllvm_auto_checks,
							 true,
							 PGC_SUSET, GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plllvm.expr_jit",
							 gettext_noop("Enables JIT compilation of simple expressions in PL/pgSQL functions."),
							 NULL,
							 &plllvm_expr_jit,
							 false,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plllvm.expr_eager",
							 gettext_noop("Takes simple expressions at their first evaluation instead of the second, for testing."),
							 NULL,
							 &plllvm_expr_eager,
							 false,
							 PGC_SUSET, GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.expr_opt_level",
							gettext_noop("Sets the LLVM optimization level of compiled PL/pgSQL expressions."),
							NULL,
							&plllvm_expr_opt_level,
							2, 0, 3,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.expr_max_programs",
							gettext_noop("Sets the maximum number of compiled PL/pgSQL expressions kept in a session."),
							gettext_noop("They are never freed; beyond the limit, new expressions are interpreted."),
							&plllvm_expr_max_programs,
							1000, 1, 1000000,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomBoolVariable("plllvm.plpgsql_jit",
							 gettext_noop("Enables the handler of LANGUAGE plpgsql_jit."),
							 gettext_noop("Off sends every call of such a function straight to PL/pgSQL."),
							 &plllvm_plpgsql_jit,
							 true,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomIntVariable("plllvm.pj_opt_level",
							gettext_noop("Sets the LLVM optimization level of plpgsql_jit functions."),
							NULL,
							&plllvm_pj_opt_level,
							2, 0, 3,
							PGC_SUSET, 0,
							NULL, NULL, NULL);

	DefineCustomEnumVariable("plllvm.pj_codegen",
							 gettext_noop("Sets how plpgsql_jit functions are compiled."),
							 NULL,
							 &plllvm_pj_codegen,
							 PLLLVM_PJ_NATIVE,
							 pj_codegen_options,
							 PGC_SUSET, GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	plllvm_plpgsql_init();

	MarkGUCPrefixReserved("plllvm");

	RegisterXactCallback(plllvm_xact_callback, NULL);
	RegisterSubXactCallback(plllvm_subxact_callback, NULL);

	plllvm_sites_init();

	inited = true;
}

/*
 * A fixed path lets expression JIT try to build again (plllvm_exprjit.c)
 */
static void
types_bc_path_assign(const char *newval, void *extra)
{
	plllvm_expr_build_broken = false;
}

/*
 * An ERROR (e.g. out of memory in palloc) can leave a fatal-on-OOM section
 * open.  Core resets its own in PostgresMain(); an extension has to do it
 * at (sub)transaction abort.
 */
static void
plllvm_xact_callback(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
		plllvm_reset_after_error();
	plllvm_pj_xact_callback(event);
}

static void
plllvm_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
						SubTransactionId parentSubid, void *arg)
{
	if (event == SUBXACT_EVENT_ABORT_SUB)
		plllvm_reset_after_error();
}

/*
 * Call handler for PL/LLVM functions
 *
 * The order of the steps is fixed:
 * - the caller's context is taken first: the result and kept values live
 *   there, and an SPI_connect() before the frame must save that context;
 * - SPI is finished last; after an ERROR the abort pops the SPI level, as
 *   for PL/pgSQL;
 * - the frame is pushed before the pin, so that a failed push leaks no pin;
 * - the result is copied out inside the TRY, while what it points into
 *   still exists (a frame's scratch, or the module data of a constant),
 *   and the frame is popped before the unpin, so that nothing runs in a
 *   context about to be deleted;
 * - an ERROR that leaves this call while an outer call of the same code
 *   runs leaves the busy flags of its sites set; marking the sites unsure
 *   keeps the outer call's errcontext from naming one of them.
 */
Datum
plllvm_call_handler(PG_FUNCTION_ARGS)
{
	MemoryContext entry_cxt = CurrentMemoryContext;
	plllvm_function *func;
	plllvm_frame frame;
	ErrorContextCallback errcallback;
	volatile Datum retval = (Datum) 0;
	int			rc;

	/* PL/LLVM functions may call each other through fmgr alone */
	check_stack_depth();

	func = plllvm_compile_get(fcinfo);

	if (func->uses_spi && (rc = SPI_connect()) != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed: %s", SPI_result_code_string(rc));

	if (func->needs_frame)
		plllvm_frame_push(&frame, entry_cxt, &func->mod->stmts);

	/* pin entry, so that funccache cannot reuse it under this call */
	func->cfunc.use_count++;

	errcallback.callback = exec_error_callback;
	errcallback.arg = func;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	PG_TRY();
	{
		retval = func->addr(fcinfo);
		if (!func->rettypbyval && !fcinfo->isnull)
		{
			if (DatumGetPointer(retval) == NULL)
				ereport(ERROR,
						(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						 errmsg("PL/LLVM function returned a null pointer as its result"),
						 errhint("Return NULL with plllvm_return_null().")));
			retval = func->needs_frame ?
				plllvm_frame_copy_out(&frame, retval, func->rettyplen) :
				datumCopy(retval, false, func->rettyplen);
		}
	}
	PG_CATCH();
	{
		if (func->cfunc.use_count > 1 && func->mod != NULL &&
			func->mod->refs != NULL)
			plllvm_refs_unsure(func->mod->refs);
		call_end(func, &frame);
		PG_RE_THROW();
	}
	PG_END_TRY();

	call_end(func, &frame);

	/*
	 * Only the normal return needs this: PG_END_TRY restores the stack PG_TRY
	 * saw, which still has errcallback.  On ERROR, the catching caller
	 * restores its own.
	 */
	error_context_stack = errcallback.previous;

	if (func->uses_spi && (rc = SPI_finish()) != SPI_OK_FINISH)
		elog(ERROR, "SPI_finish failed: %s", SPI_result_code_string(rc));

	return retval;
}

/* ends a call, on success and on ERROR alike */
static void
call_end(plllvm_function *func, plllvm_frame *frame)
{
	if (func->needs_frame)
		plllvm_frame_pop(frame);
	plllvm_compile_unpin(func);
}

static void
exec_error_callback(void *arg)
{
	plllvm_function *func = (plllvm_function *) arg;
	const char *site = NULL;

	if (func->mod != NULL && func->mod->refs != NULL)
		site = plllvm_refs_running(func->mod->refs, func->cfunc.use_count);
	if (site != NULL)
		errcontext("PL/LLVM call site \"%s\"", site);
	errcontext("PL/LLVM function \"%s\"", NameStr(func->proname));
}

/*
 * Validator for PL/LLVM functions
 */
Datum
plllvm_validator(PG_FUNCTION_ARGS)
{
	Oid			funcoid = PG_GETARG_OID(0);
	HeapTuple	tuple;

	if (!CheckFunctionValidatorAccess(fcinfo->flinfo->fn_oid, funcoid))
		PG_RETURN_VOID();

	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcoid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for function %u", funcoid);

	plllvm_compile_check_scope(tuple);

	if (check_function_bodies)
		plllvm_compile_check_body(tuple);

	ReleaseSysCache(tuple);

	PG_RETURN_VOID();
}

/*
 * Path for messages: only its last component in regression tests
 */
const char *
plllvm_display_path(const char *path)
{
	const char *sep = last_dir_separator(path);

	if (plllvm_regress_test_mode && sep != NULL)
		return sep + 1;
	return path;
}
