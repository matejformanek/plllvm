/*-------------------------------------------------------------------------
 *
 * plllvm_host.h
 *
 *			  what JIT-compiled PL/LLVM code shares with the server
 *
 * by Matěj Formánek 2026
 *
 * plllvm_types.c includes only this header and plllvm_ops.h, and the
 * version of plllvm_types.bc is a checksum of the three files.  Whatever
 * the .bc does not need belongs in plllvm.h.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PLLLVM_HOST_H
#define PLLLVM_HOST_H

#include "fmgr.h"

/*
 * The language is built on funccache (cached_function_compile), which
 * appeared in PostgreSQL 18.  Only 20devel is checked (see PG_PIN).
 */
#if PG_VERSION_NUM < 180000
#error "plllvm requires PostgreSQL 18 or later"
#endif

#include "lib/ilist.h"
#include "utils/array.h"

/*
 * Probes of the fmgr ABI.  They are compiled into plllvm_types.bc by clang
 * and into the library by the server's compiler, and must agree.
 *
 * PLLLVM_TYPES_VERSION, the version stored next to them in the .bc, is not
 * defined here: the Makefile passes a checksum of plllvm_types.c, this
 * file and plllvm_ops.h to the .bc and to plllvm_jit.o.
 */
#define PLLLVM_LAYOUT \
	{ \
		sizeof(Datum), \
		sizeof(NullableDatum), \
		offsetof(NullableDatum, isnull), \
		offsetof(FunctionCallInfoBaseData, flinfo), \
		offsetof(FunctionCallInfoBaseData, isnull), \
		offsetof(FunctionCallInfoBaseData, nargs), \
		offsetof(FunctionCallInfoBaseData, args), \
		offsetof(plllvm_site, userid), \
		offsetof(plllvm_site, fcinfo), \
		offsetof(plllvm_site, flinfo), \
		offsetof(FmgrInfo, fn_addr), \
		offsetof(FmgrInfo, fn_strict), \
		sizeof(ArrayType), \
		ARR_OVERHEAD_NONULLS(1), \
		offsetof(ExpandedArrayHeader, ndims), \
		offsetof(ExpandedArrayHeader, dims), \
		offsetof(ExpandedArrayHeader, lbound), \
		offsetof(ExpandedArrayHeader, element_type), \
		offsetof(ExpandedArrayHeader, dvalues), \
		offsetof(ExpandedArrayHeader, dnulls), \
		offsetof(ExpandedArrayHeader, fvalue), \
		offsetof(ExpandedArrayHeader, flat_size) \
	}

/* a call site of JIT-compiled code (plllvm_sites.c); its address is in the code */
typedef struct plllvm_site
{
	bool		ready;			/* true, while flinfo matches pg_proc */
	bool		busy;			/* true, while a call through flinfo runs */
	Oid			userid;			/* user whose EXECUTE right was checked, or
								 * InvalidOid */
	FunctionCallInfo fcinfo;	/* nargs slots; fcinfo->flinfo = &flinfo */
	FmgrInfo	flinfo;
	Oid			fn_oid;
	uint32		hashvalue;		/* of fn_oid in PROCOID */
	int16		nargs;
	Oid			rettype;		/* with argtypes, to recognise another
								 * function under the same OID */
	Oid		   *argtypes;
	Oid			collation;
	MemoryContext mcxt;			/* fn_mcxt, replaced at each rebuild */
	const char *signature;		/* as written in the IR */
	const struct plllvm_path *path; /* the module's resolution path */
	int64		prepares;		/* for plllvm_call_sites() */
	int64		checks;
	int64		reentries;
	dlist_node	node;			/* in the list the callbacks walk */
} plllvm_site;

/* the errors of FOR over integers, for plllvm_pj_for_error() */
typedef enum PjForError
{
	PJ_FOR_LOWER_NULL,
	PJ_FOR_UPPER_NULL,
	PJ_FOR_BY_NULL,
	PJ_FOR_BY_NOT_POSITIVE
} PjForError;

/* host functions called from JIT-compiled code (plllvm_runtime.c) */
pg_noreturn extern void plllvm_error(int32 sqlstate, const char *msg);
extern void plllvm_notice(const char *msg);
pg_noreturn extern void plllvm_int_overflow(void);
pg_noreturn extern void plllvm_bigint_overflow(void);
pg_noreturn extern void plllvm_div_zero(void);
pg_noreturn extern void plllvm_sqrt_negative(void);
pg_noreturn extern void plllvm_pj_no_return(void);
pg_noreturn extern void plllvm_pj_not_null(const char *name);
pg_noreturn extern void plllvm_pj_for_error(int32 what);
pg_noreturn extern void plllvm_pj_case_not_found(void);
struct PjCtx;
extern void *plllvm_pj_params(struct PjCtx *ctx);
extern Datum plllvm_pj_boxed_eval(struct PjCtx *ctx, int32 idx);
extern void plllvm_pj_boxed_reset(struct PjCtx *ctx);
extern Datum plllvm_pj_assign(struct PjCtx *ctx, Datum old, bool owned,
							  Datum value, bool isnull, int32 typlen);
extern Datum plllvm_pj_assign_array(struct PjCtx *ctx, Datum old, bool owned,
									Datum value, bool isnull);
extern Datum plllvm_pj_arg_array(struct PjCtx *ctx, Datum value);
extern Datum plllvm_pj_ret_row(struct PjCtx *ctx, Datum *values, bool *nulls);
extern Datum plllvm_pj_ret_tuple(struct PjCtx *ctx, FunctionCallInfo fcinfo,
								 Datum value, bool isnull, Oid valtype);
extern Datum plllvm_pj_param_ro(Datum value, bool isnull);
extern Datum plllvm_pj_param_rw(Datum value, bool isnull, bool owned);
extern void plllvm_pj_raise_start(struct PjCtx *ctx);
extern void plllvm_pj_raise_text(struct PjCtx *ctx, const char *text);
extern void plllvm_pj_raise_param(struct PjCtx *ctx, Datum value, bool isnull,
								  Oid type);
extern void plllvm_pj_raise(struct PjCtx *ctx, int32 level, int32 sqlstate,
							const char *msg);
pg_noreturn extern void plllvm_pj_raise_bare(void);

/*
 * Elements of an array in a variable of plpgsql_jit that the inline code
 * (plllvm_types.c) does not read or write: an array in no shape it can use,
 * and for a store also a NULL value or a subscript out of range
 */
extern NullableDatum plllvm_pj_elem_get_slow(Datum array, int32 sub,
											 Oid elemtype);
extern Datum plllvm_pj_elem_set_slow(struct PjCtx *ctx, Datum array,
									 bool isnull, int32 sub, Datum value,
									 bool valuenull, Oid elemtype);
pg_noreturn extern void plllvm_pj_subscript_null(void);

/*
 * A call of a function from compiled code, for plllvm_pj_invoke(): the
 * arguments are stored into fcinfo, which stays with the activation level
 * and the transaction, as PL/pgSQL's ExprState does
 */
typedef struct PjSite
{
	FunctionCallInfo fcinfo;
	bool		track;			/* count the call, as EEOP_FUNCEXPR_FUSAGE */
} PjSite;

extern PjSite *plllvm_pj_site(struct PjCtx *ctx, int32 idx);
extern Datum plllvm_pj_invoke_track(PjSite *site);
extern Datum plllvm_pj_io(struct PjCtx *ctx, int32 idx, Datum arg, int32 isnull);
extern void plllvm_pj_site_done(struct PjCtx *ctx, int32 idx, int32 flags);

/*
 * An SQL statement of the function, run by SPI on the plan of PL/pgSQL
 * (plllvm_pj_sql.c): its parameters, the execution, and the end of its tuples
 */
extern void *plllvm_pj_sql_params(struct PjCtx *ctx, int32 idx);
extern int32 plllvm_pj_sql(struct PjCtx *ctx, int32 idx);
extern void *plllvm_pj_sql_out(struct PjCtx *ctx, int32 idx);
extern void plllvm_pj_sql_end(struct PjCtx *ctx, int32 idx);
extern int32 plllvm_pj_fors_open(struct PjCtx *ctx, int32 idx);
extern int32 plllvm_pj_fors_next(struct PjCtx *ctx, int32 idx);
extern void plllvm_pj_fors_close(struct PjCtx *ctx, int32 idx);

/*
 * A record or a field of one, from the stand-in (plllvm_pj_rc.c), and the
 * start of a block for a record
 */
extern Datum plllvm_pj_datum(struct PjCtx *ctx, int32 dno, Oid expected);
extern void plllvm_pj_rec_init(struct PjCtx *ctx, int32 dno);
extern void plllvm_pj_rec_setfield(struct PjCtx *ctx, int32 dno, Datum value,
								   bool isnull, Oid vtype, int32 vtypmod);

/* the entry and the exit of a trigger function, and its end without RETURN */
extern void plllvm_pj_trig_enter(struct PjCtx *ctx, FunctionCallInfo fcinfo);
extern Datum plllvm_pj_trig_ret(struct PjCtx *ctx, FunctionCallInfo fcinfo,
								Datum value, bool isnull);
pg_noreturn extern void plllvm_pj_trig_no_return(void);

/* a value for an INTO target, as plllvm_pj_sql_out() has them */
typedef struct PjSqlOut
{
	Datum		value;
	bool		isnull;
} PjSqlOut;

/* what plllvm_pj_sql() says FOUND becomes */
#define PJ_FOUND_FALSE		0
#define PJ_FOUND_TRUE		1
#define PJ_FOUND_UNCHANGED	2

/* the flags of plllvm_pj_site_done() */
#define PJ_DONE_RECHECK		1
#define PJ_DONE_RESET		2
extern Datum plllvm_keep(Datum value);
extern void plllvm_scratch_reset(void);
extern Datum plllvm_rt_site_call(plllvm_site *site, NullableDatum *args,
								 bool *isnull);
pg_noreturn extern void plllvm_rt_site_null(plllvm_site *site);
extern ArrayType *plllvm_array_arg(FunctionCallInfo fcinfo, int32 argno,
								   Oid elemtype);
extern ArrayType *plllvm_array_new(Oid elemtype, int32 n);
extern ArrayType *plllvm_array_copy(ArrayType *a);
pg_noreturn extern void plllvm_rt_array_access(ArrayType *a, Oid elemtype);

/*
 * The executor's call protocol (EEOP_FUNCEXPR) for a site: inline in the
 * code (plllvm_types.c), out of line in plllvm_sites.c.  strict is the flag
 * of fcinfo's FmgrInfo, and only the site's own fcinfo (own) marks the site
 * busy.  The arguments come in by value and are stored right before the
 * call, so nothing can re-enter in between.
 */
static pg_always_inline Datum
plllvm_site_invoke(plllvm_site *site, FunctionCallInfo fcinfo, bool strict,
				   bool own, NullableDatum *args, int nargs, bool *isnull)
{
	Datum		result;

	if (strict)
	{
		for (int i = 0; i < nargs; i++)
		{
			if (args[i].isnull)
				goto null_result;
		}
	}
	for (int i = 0; i < nargs; i++)
		fcinfo->args[i] = args[i];
	fcinfo->isnull = false;
	if (own)
		site->busy = true;
	result = FunctionCallInvoke(fcinfo);
	if (own)
		site->busy = false;
	if (!fcinfo->isnull)
	{
		if (isnull)
			*isnull = false;
		return result;
	}

null_result:
	if (isnull == NULL)
		plllvm_rt_site_null(site);
	*isnull = true;
	return (Datum) 0;
}

/* plllvm_spi.c */
extern void *plllvm_spi_prepare(void **slot, const char *sql,
								const char *argtypes, const char *coltypes);
extern int32 plllvm_spi_select_into(FunctionCallInfo fcinfo, void *stmt,
									NullableDatum *args, NullableDatum *out);

#endif							/* PLLLVM_HOST_H */
