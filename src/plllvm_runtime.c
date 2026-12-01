/*-------------------------------------------------------------------------
 *
 * plllvm_runtime.c
 *
 *			  host functions called from JIT-compiled PL/LLVM code
 *
 * by Matěj Formánek 2026
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) These are the cold paths of the host API, kept out of line so that the
 *    stock messages exist once.  The inline helpers are in plllvm_types.c;
 *    the out-of-line functions of call sites are in plllvm_sites.c, those
 *    of SQL statements in plllvm_spi.c.  The symbol table below lists all.
 *
 * 2) The library is built with -fvisibility=hidden, so the JIT cannot find
 *    these functions with dlsym().  It defines them from plllvm_host_symbols
 *    instead.
 *
 * 3) A body that uses a call, text or memory helper runs in a frame: a
 *    scratch context deleted after the call, as PL/pgSQL's eval context.
 *    The handler copies a by-reference result out into the caller's
 *    context, where kept values live too, as PL/pgSQL's datums.
 *
 */
#include "postgres.h"

#include "access/detoast.h"
#include "catalog/pg_type_d.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "varatt.h"

#include "plllvm.h"
#include "plllvm_pj.h"

const plllvm_host_symbol plllvm_host_symbols[] =
{
	{"plllvm_error", (void *) plllvm_error},
	{"plllvm_notice", (void *) plllvm_notice},
	{"plllvm_int_overflow", (void *) plllvm_int_overflow},
	{"plllvm_bigint_overflow", (void *) plllvm_bigint_overflow},
	{"plllvm_div_zero", (void *) plllvm_div_zero},
	{"plllvm_sqrt_negative", (void *) plllvm_sqrt_negative},
	{"plllvm_pj_no_return", (void *) plllvm_pj_no_return},
	{"plllvm_pj_not_null", (void *) plllvm_pj_not_null},
	{"plllvm_pj_for_error", (void *) plllvm_pj_for_error},
	{"plllvm_pj_case_not_found", (void *) plllvm_pj_case_not_found},
	{"plllvm_pj_params", (void *) plllvm_pj_params},
	{"plllvm_pj_elem_get_slow", (void *) plllvm_pj_elem_get_slow},
	{"plllvm_pj_elem_set_slow", (void *) plllvm_pj_elem_set_slow},
	{"plllvm_pj_subscript_null", (void *) plllvm_pj_subscript_null},
	{"plllvm_pj_boxed_eval", (void *) plllvm_pj_boxed_eval},
	{"plllvm_pj_boxed_reset", (void *) plllvm_pj_boxed_reset},
	{"plllvm_pj_assign", (void *) plllvm_pj_assign},
	{"plllvm_pj_assign_array", (void *) plllvm_pj_assign_array},
	{"plllvm_pj_arg_array", (void *) plllvm_pj_arg_array},
	{"plllvm_pj_ret_row", (void *) plllvm_pj_ret_row},
	{"plllvm_pj_ret_tuple", (void *) plllvm_pj_ret_tuple},
	{"plllvm_pj_param_ro", (void *) plllvm_pj_param_ro},
	{"plllvm_pj_param_rw", (void *) plllvm_pj_param_rw},
	{"plllvm_pj_raise_start", (void *) plllvm_pj_raise_start},
	{"plllvm_pj_raise_text", (void *) plllvm_pj_raise_text},
	{"plllvm_pj_raise_param", (void *) plllvm_pj_raise_param},
	{"plllvm_pj_raise", (void *) plllvm_pj_raise},
	{"plllvm_pj_raise_bare", (void *) plllvm_pj_raise_bare},
	{"plllvm_pj_site", (void *) plllvm_pj_site},
	{"plllvm_pj_invoke_track", (void *) plllvm_pj_invoke_track},
	{"plllvm_pj_io", (void *) plllvm_pj_io},
	{"plllvm_pj_site_done", (void *) plllvm_pj_site_done},
	{"plllvm_pj_sql_params", (void *) plllvm_pj_sql_params},
	{"plllvm_pj_sql", (void *) plllvm_pj_sql},
	{"plllvm_pj_sql_out", (void *) plllvm_pj_sql_out},
	{"plllvm_pj_sql_end", (void *) plllvm_pj_sql_end},
	{"plllvm_pj_fors_open", (void *) plllvm_pj_fors_open},
	{"plllvm_pj_fors_next", (void *) plllvm_pj_fors_next},
	{"plllvm_pj_fors_close", (void *) plllvm_pj_fors_close},
	{"plllvm_pj_datum", (void *) plllvm_pj_datum},
	{"plllvm_pj_rec_init", (void *) plllvm_pj_rec_init},
	{"plllvm_pj_rec_setfield", (void *) plllvm_pj_rec_setfield},
	{"plllvm_pj_trig_enter", (void *) plllvm_pj_trig_enter},
	{"plllvm_pj_trig_ret", (void *) plllvm_pj_trig_ret},
	{"plllvm_pj_trig_no_return", (void *) plllvm_pj_trig_no_return},
	{"plllvm_keep", (void *) plllvm_keep},
	{"plllvm_scratch_reset", (void *) plllvm_scratch_reset},
	{"plllvm_rt_site_call", (void *) plllvm_rt_site_call},
	{"plllvm_rt_site_null", (void *) plllvm_rt_site_null},
	{"plllvm_array_arg", (void *) plllvm_array_arg},
	{"plllvm_array_new", (void *) plllvm_array_new},
	{"plllvm_array_copy", (void *) plllvm_array_copy},
	{"plllvm_rt_array_access", (void *) plllvm_rt_array_access},
	{"plllvm_spi_prepare", (void *) plllvm_spi_prepare},
	{"plllvm_spi_select_into", (void *) plllvm_spi_select_into},
	{NULL, NULL}
};

/* a body declaring any of these runs in a frame */
const char *const plllvm_frame_helpers[] =
{
	"plllvm_call0",
	"plllvm_call1",
	"plllvm_call2",
	"plllvm_call3",
	"plllvm_cstring_to_text",
	"plllvm_text_to_cstring",
	"plllvm_detoast",
	"plllvm_keep",
	"plllvm_free",
	"plllvm_scratch_reset",
	"plllvm_spi_prepare",
	"plllvm_spi_select_into",
	NULL
};

/* innermost frame of the running PL/LLVM functions */
plllvm_frame *plllvm_cur_frame = NULL;

static int	array_elmlen(Oid elemtype);
static void array_check(ArrayType *a, Oid elemtype);
pg_noreturn static void array_elemtype_error(ArrayType *a, Oid elemtype);

/*
 * Raise an ERROR with the given SQLSTATE (packed by MAKE_SQLSTATE); 0 means
 * P0001, as for RAISE without ERRCODE (exec_stmt_raise)
 */
void
plllvm_error(int32 sqlstate, const char *msg)
{
	if (sqlstate == 0)
		sqlstate = ERRCODE_RAISE_EXCEPTION;

	ereport(ERROR,
			(errcode(sqlstate),
			 errmsg_internal("%s", msg)));
}

/* the error of array_subscript_check_subscripts() for a store */
void
plllvm_pj_subscript_null(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
			 errmsg("array subscript in assignment must not be null")));
}

void
plllvm_notice(const char *msg)
{
	ereport(NOTICE,
			(errmsg_internal("%s", msg)));
}

/* the messages of int4pl, int8pl and int4div */
void
plllvm_int_overflow(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			 errmsg("integer out of range")));
}

void
plllvm_bigint_overflow(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			 errmsg("bigint out of range")));
}

void
plllvm_div_zero(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_DIVISION_BY_ZERO),
			 errmsg("division by zero")));
}

/* the message of dsqrt */
void
plllvm_sqrt_negative(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_ARGUMENT_FOR_POWER_FUNCTION),
			 errmsg("cannot take square root of a negative number")));
}

/* the end of a plpgsql_jit function with no RETURN (plpgsql_exec_function) */
void
plllvm_pj_no_return(void)
{
	ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
				   (errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
					errmsg("control reached end of function without RETURN")));
}

/* the end of a trigger function with no RETURN (plpgsql_exec_trigger) */
void
plllvm_pj_trig_no_return(void)
{
	ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
				   (errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
					errmsg("control reached end of trigger procedure without RETURN")));
}

/* the NOT NULL check of an assignment (exec_assign_value) */
void
plllvm_pj_not_null(const char *name)
{
	ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
				   (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					errmsg("null value cannot be assigned to variable \"%s\" declared NOT NULL",
						   name)));
}

/* a CASE statement with no ELSE that matched nothing (exec_stmt_case) */
void
plllvm_pj_case_not_found(void)
{
	ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
				   (errcode(ERRCODE_CASE_NOT_FOUND),
					errmsg("case not found"),
					errhint("CASE statement is missing ELSE part.")));
}

/* the errors of exec_stmt_fori */
void
plllvm_pj_for_error(int32 what)
{
	switch ((PjForError) what)
	{
		case PJ_FOR_LOWER_NULL:
			ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
						   (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							errmsg("lower bound of FOR loop cannot be null")));
			break;
		case PJ_FOR_UPPER_NULL:
			ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
						   (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							errmsg("upper bound of FOR loop cannot be null")));
			break;
		case PJ_FOR_BY_NULL:
			ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
						   (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							errmsg("BY value of FOR loop cannot be null")));
			break;
		case PJ_FOR_BY_NOT_POSITIVE:
			ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
						   (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("BY value of FOR loop must be greater than zero")));
			break;
	}
	pg_unreachable();
}

/*
 * RAISE of plpgsql_jit code (exec_stmt_raise), one call per step so that
 * each parameter is evaluated between them.  The message is built in a
 * context of the level, which is reset after the message is sent.
 */
void
plllvm_pj_raise_start(PjCtx *ctx)
{
	PjLevel    *lv = plllvm_pj_level(ctx);
	MemoryContext oldcxt;

	if (lv->raise_cxt == NULL)
		lv->raise_cxt = AllocSetContextCreate(lv->cxt, "plllvm - pj raise",
											  ALLOCSET_SMALL_SIZES);
	else
		MemoryContextReset(lv->raise_cxt);

	oldcxt = MemoryContextSwitchTo(lv->raise_cxt);
	initStringInfo(&lv->raise_msg);
	MemoryContextSwitchTo(oldcxt);
}

void
plllvm_pj_raise_text(PjCtx *ctx, const char *text)
{
	appendStringInfoString(&ctx->lv->raise_msg, text);
}

void
plllvm_pj_raise_param(PjCtx *ctx, Datum value, bool isnull, Oid type)
{
	PjLevel    *lv = ctx->lv;
	const char *str = "<NULL>";

	if (!isnull)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(lv->raise_cxt);
		Oid			output;
		bool		isvarlena;

		getTypeOutputInfo(type, &output, &isvarlena);
		str = OidOutputFunctionCall(output, value);
		MemoryContextSwitchTo(oldcxt);
	}
	appendStringInfoString(&lv->raise_msg, str);
}

/* msg is the whole message, or NULL for the one built */
void
plllvm_pj_raise(PjCtx *ctx, int32 level, int32 sqlstate, const char *msg)
{
	bool		built = msg == NULL;

	if (built)
		msg = ctx->lv->raise_msg.data;

	ereport(level,
			(sqlstate ? errcode(sqlstate) : 0,
			 errmsg_internal("%s", msg)));

	if (built)
		MemoryContextReset(ctx->lv->raise_cxt);
}

/* RAISE with nothing to raise, in a function that has no handler */
void
plllvm_pj_raise_bare(void)
{
	ereport_domain(ERROR, PG_TEXTDOMAIN("plpgsql"),
				   (errcode(ERRCODE_STACKED_DIAGNOSTICS_ACCESSED_WITHOUT_ACTIVE_HANDLER),
					errmsg("RAISE without parameters cannot be used outside an exception handler")));
}

/*
 * Enter a frame.  The caller's context is passed in, not taken from
 * CurrentMemoryContext, which SPI_connect() may have changed.  stmts is the
 * statement list of the module about to run.
 */
void
plllvm_frame_push(plllvm_frame *frame, MemoryContext caller,
				  struct plllvm_spi_stmt **stmts)
{
	frame->caller_cxt = caller;
	frame->stmts = stmts;
	frame->scratch = AllocSetContextCreate(caller, "PL/LLVM scratch",
										   ALLOCSET_DEFAULT_SIZES);
	frame->prev = plllvm_cur_frame;
	plllvm_cur_frame = frame;
	MemoryContextSwitchTo(frame->scratch);
}

/* the only copy of the result, made before the scratch goes */
Datum
plllvm_frame_copy_out(plllvm_frame *frame, Datum value, int16 typlen)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(frame->caller_cxt);

	value = datumCopy(value, false, typlen);
	MemoryContextSwitchTo(oldcxt);

	return value;
}

/* on success and on ERROR */
void
plllvm_frame_pop(plllvm_frame *frame)
{
	plllvm_cur_frame = frame->prev;
	MemoryContextSwitchTo(frame->caller_cxt);
	MemoryContextDelete(frame->scratch);
}

/*
 * Copy of a varlena in the caller's context, where it survives
 * plllvm_scratch_reset() and the call.  A toast pointer is fetched, as
 * PL/pgSQL does on assignment: the row it points into may go meanwhile.
 */
Datum
plllvm_keep(Datum value)
{
	MemoryContext oldcxt;

	Assert(plllvm_cur_frame != NULL);
	oldcxt = MemoryContextSwitchTo(plllvm_cur_frame->caller_cxt);
	if (VARATT_IS_EXTERNAL_NON_EXPANDED(DatumGetPointer(value)))
		value = PointerGetDatum(detoast_external_attr((struct varlena *) DatumGetPointer(value)));
	else
		value = datumCopy(value, false, -1);
	MemoryContextSwitchTo(oldcxt);

	return value;
}

void
plllvm_scratch_reset(void)
{
	Assert(plllvm_cur_frame != NULL);
	MemoryContextReset(plllvm_cur_frame->scratch);
}

/*
 * Argument argno as an array of elemtype.  The copy is private to the call,
 * so that plllvm_array_set_* never writes into the caller's datum, which
 * may point into a shared buffer.
 */
ArrayType *
plllvm_array_arg(FunctionCallInfo fcinfo, int32 argno, Oid elemtype)
{
	ArrayType  *a;

	if (fcinfo->args[argno].isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("argument %d read by \"plllvm_array_arg\" is null", argno),
				 errdetail("Arguments are numbered from 0.")));

	a = DatumGetArrayTypePCopy(fcinfo->args[argno].value);
	array_check(a, elemtype);

	return a;
}

/* n zeros, lower bound 1 */
ArrayType *
plllvm_array_new(Oid elemtype, int32 n)
{
	int			elmlen = array_elmlen(elemtype);
	Size		nbytes;
	ArrayType  *a;

	if (n < 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("PL/LLVM array length must not be negative")));
	if (n == 0)
		return construct_empty_array(elemtype);

	nbytes = ARR_OVERHEAD_NONULLS(1) + (Size) ArrayGetNItems(1, &n) * elmlen;
	a = palloc0(nbytes);
	SET_VARSIZE(a, nbytes);
	a->ndim = 1;
	a->elemtype = elemtype;
	ARR_DIMS(a)[0] = n;
	ARR_LBOUND(a)[0] = 1;

	return a;
}

/* copy of an array; it may come from a call and be toasted or expanded */
ArrayType *
plllvm_array_copy(ArrayType *a)
{
	a = DatumGetArrayTypePCopy(PointerGetDatum(a));
	array_check(a, ARR_ELEMTYPE(a));

	return a;
}

/* the failed check of an inline accessor */
void
plllvm_rt_array_access(ArrayType *a, Oid elemtype)
{
	if (ARR_ELEMTYPE(a) != elemtype)
		array_elemtype_error(a, elemtype);

	ereport(ERROR,
			(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
			 errmsg("array subscript out of range")));
}

static int
array_elmlen(Oid elemtype)
{
	switch (elemtype)
	{
		case INT4OID:
			return sizeof(int32);
		case INT8OID:
			return sizeof(int64);
		case FLOAT8OID:
			return sizeof(float8);
	}

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("PL/LLVM arrays of type %s are not supported",
					format_type_extended(elemtype, -1,
										 FORMAT_TYPE_ALLOW_INVALID))));
	return 0;					/* keep compiler quiet */
}

/*
 * What the inline accessors rely on.  Without NULL elements the data are
 * dense, also when a bitmap is present.
 */
static void
array_check(ArrayType *a, Oid elemtype)
{
	(void) array_elmlen(elemtype);

	if (ARR_NDIM(a) > 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("PL/LLVM supports only one-dimensional arrays")));

	if (array_contains_nulls(a))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("PL/LLVM arrays cannot contain null elements")));

	if (ARR_ELEMTYPE(a) != elemtype)
		array_elemtype_error(a, elemtype);
}

static void
array_elemtype_error(ArrayType *a, Oid elemtype)
{
	ereport(ERROR,
			(errcode(ERRCODE_DATATYPE_MISMATCH),
			 errmsg("array has element type %s, expected %s",
					format_type_be(ARR_ELEMTYPE(a)),
					format_type_be(elemtype))));
}
