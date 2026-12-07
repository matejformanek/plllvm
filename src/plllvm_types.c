/*-------------------------------------------------------------------------
 *
 * plllvm_types.c
 *
 *			  host types and inline helpers for JIT-compiled PL/LLVM code
 *
 * by Matěj Formánek 2026
 *
 * NB: This file will not be linked into the library, it's only compiled to
 * plllvm_types.bc (as src/backend/jit/llvm/llvmjit_types.c).
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) The helpers are non-static, so that clang keeps them, and always
 *    inline, because at -O0 only always-inline functions get inlined.
 *
 * 2) plllvm_jit.c gives them linkonce_odr linkage when it loads the file,
 *    so linking user IR pulls in only the helpers the IR calls.
 *
 * 3) The version and the layout probes are checked against the library
 *    when a session loads the file.
 *
 * 4) Call sites: the executor's protocol (EEOP_FUNCEXPR) is inline, all
 *    that is rare is in plllvm_sites.c.
 *
 */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/float.h"
#include "utils/fmgrprotos.h"
#include "varatt.h"

#include "plllvm_host.h"
#ifndef PLLLVM_OPS_BACKEND
#include "plllvm_ops.h"
#endif

const uint32 plllvm_types_version = PLLLVM_TYPES_VERSION;
const uint32 plllvm_types_llvm_major = __clang_major__;
const uint64 plllvm_types_layout[] = PLLLVM_LAYOUT;

/*
 * The attributes of this function are copied to JIT-compiled functions, so
 * that the helpers can be inlined into them.
 */
extern Datum plllvm_attr_template(PG_FUNCTION_ARGS);
Datum
plllvm_attr_template(PG_FUNCTION_ARGS)
{
	PG_RETURN_NULL();
}

extern bool plllvm_arg_isnull(FunctionCallInfo fcinfo, int n);
extern int32 plllvm_arg_i32(FunctionCallInfo fcinfo, int n);
extern int64 plllvm_arg_i64(FunctionCallInfo fcinfo, int n);
extern float8 plllvm_arg_f64(FunctionCallInfo fcinfo, int n);
extern bool plllvm_arg_bool(FunctionCallInfo fcinfo, int n);
extern int32 plllvm_nargs(FunctionCallInfo fcinfo);
extern Datum plllvm_return_null(FunctionCallInfo fcinfo);
extern void plllvm_cfi(void);
extern void plllvm_pj_cfi(int32 *pos, int32 at);
extern Datum plllvm_pj_invoke(PjSite *site);
extern void plllvm_check_stack(void);
extern Datum plllvm_call0(plllvm_site *site, bool *isnull);
extern Datum plllvm_call1(plllvm_site *site, Datum a0, bool n0, bool *isnull);
extern Datum plllvm_call2(plllvm_site *site, Datum a0, bool n0,
						  Datum a1, bool n1, bool *isnull);
extern Datum plllvm_call3(plllvm_site *site, Datum a0, bool n0,
						  Datum a1, bool n1, Datum a2, bool n2,
						  bool *isnull);
extern Datum plllvm_const(const void *k);
extern Datum plllvm_cstring_to_text(const char *s);
extern char *plllvm_text_to_cstring(Datum t);
extern Datum plllvm_detoast(Datum v);
extern char *plllvm_vardata_any(Datum v);
extern int32 plllvm_varsize_any_exhdr(Datum v);
extern void plllvm_free(Datum v);
extern int32 plllvm_array_length(ArrayType *a);
extern int32 plllvm_array_lower(ArrayType *a);
extern int32 plllvm_array_get_i32(ArrayType *a, int32 i);
extern int64 plllvm_array_get_i64(ArrayType *a, int32 i);
extern float8 plllvm_array_get_f64(ArrayType *a, int32 i);
extern void plllvm_array_set_i32(ArrayType *a, int32 i, int32 v);
extern void plllvm_array_set_i64(ArrayType *a, int32 i, int64 v);
extern void plllvm_array_set_f64(ArrayType *a, int32 i, float8 v);
extern int32 plllvm_pj_elem_get_i32(Datum array, int32 sub, bool *isnull);
extern int64 plllvm_pj_elem_get_i64(Datum array, int32 sub, bool *isnull);
extern float8 plllvm_pj_elem_get_f64(Datum array, int32 sub, bool *isnull);
extern Datum plllvm_pj_elem_set_i32(struct PjCtx *ctx, Datum array, bool isnull,
									int32 sub, int32 value, bool valuenull);
extern Datum plllvm_pj_elem_set_i64(struct PjCtx *ctx, Datum array, bool isnull,
									int32 sub, int64 value, bool valuenull);
extern Datum plllvm_pj_elem_set_f64(struct PjCtx *ctx, Datum array, bool isnull,
									int32 sub, float8 value, bool valuenull);
extern int32 plllvm_int4_pl(int32 val1, int32 val2);
extern int32 plllvm_int4_mi(int32 val1, int32 val2);
extern int32 plllvm_int4_mul(int32 val1, int32 val2);
extern int32 plllvm_int4_div(int32 val1, int32 val2);
extern int32 plllvm_int4_mod(int32 val1, int32 val2);
extern int32 plllvm_int4_um(int32 val);
extern int64 plllvm_int8_pl(int64 val1, int64 val2);
extern int64 plllvm_int8_mi(int64 val1, int64 val2);
extern int64 plllvm_int8_mul(int64 val1, int64 val2);
extern int64 plllvm_int8_div(int64 val1, int64 val2);
extern int64 plllvm_int8_mod(int64 val1, int64 val2);
extern int64 plllvm_int8_um(int64 val);
extern int64 plllvm_int48_pl(int32 val1, int64 val2);
extern int64 plllvm_int48_mi(int32 val1, int64 val2);
extern int64 plllvm_int48_mul(int32 val1, int64 val2);
extern int64 plllvm_int48_div(int32 val1, int64 val2);
extern int64 plllvm_int84_pl(int64 val1, int32 val2);
extern int64 plllvm_int84_mi(int64 val1, int32 val2);
extern int64 plllvm_int84_mul(int64 val1, int32 val2);
extern int64 plllvm_int84_div(int64 val1, int32 val2);
extern int32 plllvm_int4_from_int8(int64 val);
extern float8 plllvm_float8_pl(float8 val1, float8 val2);
extern float8 plllvm_float8_mi(float8 val1, float8 val2);
extern float8 plllvm_float8_mul(float8 val1, float8 val2);
extern float8 plllvm_float8_div(float8 val1, float8 val2);
extern float8 plllvm_float8_um(float8 val);
extern int32 plllvm_int4_abs(int32 val);
extern int64 plllvm_int8_abs(int64 val);
extern float8 plllvm_float8_abs(float8 val);
extern float8 plllvm_float8_sqrt(float8 val);
extern int32 plllvm_int4_from_float8(float8 val);
extern int64 plllvm_int8_from_float8(float8 val);
extern bool plllvm_float8_eq(float8 val1, float8 val2);
extern bool plllvm_float8_ne(float8 val1, float8 val2);
extern bool plllvm_float8_lt(float8 val1, float8 val2);
extern bool plllvm_float8_le(float8 val1, float8 val2);
extern bool plllvm_float8_gt(float8 val1, float8 val2);
extern bool plllvm_float8_ge(float8 val1, float8 val2);

/* no bounds checks, as PG_GETARG_* */
pg_always_inline bool
plllvm_arg_isnull(FunctionCallInfo fcinfo, int n)
{
	return fcinfo->args[n].isnull;
}

pg_always_inline int32
plllvm_arg_i32(FunctionCallInfo fcinfo, int n)
{
	return DatumGetInt32(fcinfo->args[n].value);
}

pg_always_inline int64
plllvm_arg_i64(FunctionCallInfo fcinfo, int n)
{
	return DatumGetInt64(fcinfo->args[n].value);
}

pg_always_inline float8
plllvm_arg_f64(FunctionCallInfo fcinfo, int n)
{
	return DatumGetFloat8(fcinfo->args[n].value);
}

pg_always_inline bool
plllvm_arg_bool(FunctionCallInfo fcinfo, int n)
{
	return DatumGetBool(fcinfo->args[n].value);
}

pg_always_inline int32
plllvm_nargs(FunctionCallInfo fcinfo)
{
	return fcinfo->nargs;
}

pg_always_inline Datum
plllvm_return_null(FunctionCallInfo fcinfo)
{
	PG_RETURN_NULL();
}

pg_always_inline void
plllvm_cfi(void)
{
	CHECK_FOR_INTERRUPTS();
}

pg_always_inline void
plllvm_pj_cfi(int32 *pos, int32 at)
{
	if (unlikely(InterruptPending))
	{
		int32		saved = *pos;

		*pos = at;
		ProcessInterrupts();
		*pos = saved;
	}
}

pg_always_inline void
plllvm_check_stack(void)
{
	check_stack_depth();
}

/*
 * The call of a site of plpgsql_jit, as EEOP_FUNCEXPR_STRICT: the arguments
 * are in fcinfo, and the result is NULL if the function is strict and one of
 * them is.  The null flag of the result is fcinfo's.
 */
pg_always_inline Datum
plllvm_pj_invoke(PjSite *site)
{
	FunctionCallInfo fcinfo = site->fcinfo;

	if (unlikely(site->track))
		return plllvm_pj_invoke_track(site);

	if (fcinfo->flinfo->fn_strict)
	{
		for (int i = 0; i < fcinfo->nargs; i++)
		{
			if (fcinfo->args[i].isnull)
			{
				fcinfo->isnull = true;
				return (Datum) 0;
			}
		}
	}
	fcinfo->isnull = false;
	return FunctionCallInvoke(fcinfo);
}

/* a busy site is never called again: an FmgrInfo carries one call at a time */
static pg_always_inline Datum
site_call(plllvm_site *site, NullableDatum *args, int nargs, bool *isnull)
{
	FunctionCallInfo fcinfo = site->fcinfo;

	if (unlikely(!site->ready || site->busy || site->userid != GetUserId()))
		return plllvm_rt_site_call(site, args, isnull);

	return plllvm_site_invoke(site, fcinfo, site->flinfo.fn_strict, true,
							  args, nargs, isnull);
}

pg_always_inline Datum
plllvm_call0(plllvm_site *site, bool *isnull)
{
	return site_call(site, NULL, 0, isnull);
}

pg_always_inline Datum
plllvm_call1(plllvm_site *site, Datum a0, bool n0, bool *isnull)
{
	NullableDatum args[1] = {{a0, n0}};

	return site_call(site, args, 1, isnull);
}

pg_always_inline Datum
plllvm_call2(plllvm_site *site, Datum a0, bool n0, Datum a1, bool n1,
			 bool *isnull)
{
	NullableDatum args[2] = {{a0, n0}, {a1, n1}};

	return site_call(site, args, 2, isnull);
}

pg_always_inline Datum
plllvm_call3(plllvm_site *site, Datum a0, bool n0, Datum a1, bool n1,
			 Datum a2, bool n2, bool *isnull)
{
	NullableDatum args[3] = {{a0, n0}, {a1, n1}, {a2, n2}};

	return site_call(site, args, 3, isnull);
}

/* never reached: the compile folds every call into the constant's Datum */
pg_always_inline Datum
plllvm_const(const void *k)
{
	return *(const Datum *) k;
}

/* unlike cstring_to_text(), checks the encoding: IR may build any bytes */
pg_always_inline Datum
plllvm_cstring_to_text(const char *s)
{
	int			len = strlen(s);

	(void) pg_verifymbstr(s, len, false);

	return PointerGetDatum(cstring_to_text_with_len(s, len));
}

pg_always_inline char *
plllvm_text_to_cstring(Datum t)
{
	return text_to_cstring((text *) DatumGetPointer(t));
}

pg_always_inline Datum
plllvm_detoast(Datum v)
{
	return PointerGetDatum(pg_detoast_datum_packed((struct varlena *) DatumGetPointer(v)));
}

/* data and size of a detoasted value, as plllvm_detoast() returns */
pg_always_inline char *
plllvm_vardata_any(Datum v)
{
	return VARDATA_ANY(DatumGetPointer(v));
}

pg_always_inline int32
plllvm_varsize_any_exhdr(Datum v)
{
	return (int32) VARSIZE_ANY_EXHDR(DatumGetPointer(v));
}

/* frees a value from plllvm_keep(); 0, a NULL column, is ignored */
pg_always_inline void
plllvm_free(Datum v)
{
	if (DatumGetPointer(v) != NULL)
		pfree(DatumGetPointer(v));
}

/*
 * Arrays from plllvm_array_arg, _new and _copy: flat, one-dimensional or
 * empty, without NULL elements.  The element type is compared on every
 * access, so that IR never reads an element as the wrong type.
 */
pg_always_inline int32
plllvm_array_length(ArrayType *a)
{
	return ARR_NDIM(a) == 0 ? 0 : ARR_DIMS(a)[0];
}

pg_always_inline int32
plllvm_array_lower(ArrayType *a)
{
	return ARR_NDIM(a) == 0 ? 1 : ARR_LBOUND(a)[0];
}

static pg_always_inline int64
array_index(ArrayType *a, int32 i, Oid elemtype)
{
	int64		k = (int64) i - plllvm_array_lower(a);

	if (unlikely(ARR_ELEMTYPE(a) != elemtype ||
				 k < 0 || k >= plllvm_array_length(a)))
		plllvm_rt_array_access(a, elemtype);
	return k;
}

pg_always_inline int32
plllvm_array_get_i32(ArrayType *a, int32 i)
{
	return ((int32 *) ARR_DATA_PTR(a))[array_index(a, i, INT4OID)];
}

pg_always_inline int64
plllvm_array_get_i64(ArrayType *a, int32 i)
{
	return ((int64 *) ARR_DATA_PTR(a))[array_index(a, i, INT8OID)];
}

pg_always_inline float8
plllvm_array_get_f64(ArrayType *a, int32 i)
{
	return ((float8 *) ARR_DATA_PTR(a))[array_index(a, i, FLOAT8OID)];
}

pg_always_inline void
plllvm_array_set_i32(ArrayType *a, int32 i, int32 v)
{
	((int32 *) ARR_DATA_PTR(a))[array_index(a, i, INT4OID)] = v;
}

pg_always_inline void
plllvm_array_set_i64(ArrayType *a, int32 i, int64 v)
{
	((int64 *) ARR_DATA_PTR(a))[array_index(a, i, INT8OID)] = v;
}

pg_always_inline void
plllvm_array_set_f64(ArrayType *a, int32 i, float8 v)
{
	((float8 *) ARR_DATA_PTR(a))[array_index(a, i, FLOAT8OID)] = v;
}

/*
 * Elements of the arrays in the variables of plpgsql_jit, which are expanded
 * (array_expanded.c).  Only a one-dimensional array that has its Datums is
 * read here, with the answer of array_get_element() for it: NULL for a
 * subscript out of range or a NULL element.  Any other array, which includes
 * one whose Datums are not made yet, is the slow function's.
 */
static pg_always_inline ExpandedArrayHeader *
elem_header(Datum array)
{
	ExpandedObjectHeader *eoh;

	memcpy(&eoh, VARDATA_EXTERNAL(DatumGetPointer(array)), sizeof(eoh));
	return (ExpandedArrayHeader *) eoh;
}

static pg_always_inline bool
elem_shape(Datum array, Oid elemtype)
{
	ExpandedArrayHeader *eah;

	if (!VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(array)))
		return false;
	eah = elem_header(array);
	return eah->ndims == 1 && eah->dvalues != NULL &&
		eah->element_type == elemtype;
}

/* the Datum of element sub of an array of that shape, false for a NULL */
static pg_always_inline bool
elem_read(Datum array, int32 sub, Datum *value)
{
	ExpandedArrayHeader *eah = elem_header(array);
	int64		k = (int64) sub - eah->lbound[0];

	if (k < 0 || k >= eah->dims[0] || (eah->dnulls != NULL && eah->dnulls[k]))
		return false;
	*value = eah->dvalues[k];
	return true;
}

/* element sub of the array, NULL (isnull) as array_get_element() says */
pg_always_inline int32
plllvm_pj_elem_get_i32(Datum array, int32 sub, bool *isnull)
{
	Datum		value = (Datum) 0;

	if (likely(elem_shape(array, INT4OID)))
		*isnull = !elem_read(array, sub, &value);
	else
	{
		NullableDatum r = plllvm_pj_elem_get_slow(array, sub, INT4OID);

		*isnull = r.isnull;
		value = r.value;
	}
	return DatumGetInt32(value);
}

/* element sub of the array, NULL (isnull) as array_get_element() says */
pg_always_inline int64
plllvm_pj_elem_get_i64(Datum array, int32 sub, bool *isnull)
{
	Datum		value = (Datum) 0;

	if (likely(elem_shape(array, INT8OID)))
		*isnull = !elem_read(array, sub, &value);
	else
	{
		NullableDatum r = plllvm_pj_elem_get_slow(array, sub, INT8OID);

		*isnull = r.isnull;
		value = r.value;
	}
	return DatumGetInt64(value);
}

/* element sub of the array, NULL (isnull) as array_get_element() says */
pg_always_inline float8
plllvm_pj_elem_get_f64(Datum array, int32 sub, bool *isnull)
{
	Datum		value = (Datum) 0;

	if (likely(elem_shape(array, FLOAT8OID)))
		*isnull = !elem_read(array, sub, &value);
	else
	{
		NullableDatum r = plllvm_pj_elem_get_slow(array, sub, FLOAT8OID);

		*isnull = r.isnull;
		value = r.value;
	}
	return DatumGetFloat8(value);
}

/*
 * A store into an element in range of such an array, which the slot holds
 * as read/write: the four changes that array_set_element_expanded() makes
 * for it (the flat copy and its size are no longer the array), and the
 * object stays as it is.  Anything else, a NULL array or value included, is
 * the slow function's.
 */
static pg_always_inline bool
elem_write(Datum array, Oid elemtype, int32 sub, Datum value)
{
	ExpandedArrayHeader *eah;
	int64		k;

	if (!VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(array)) ||
		!elem_shape(array, elemtype))
		return false;
	eah = elem_header(array);
	k = (int64) sub - eah->lbound[0];
	if (k < 0 || k >= eah->dims[0])
		return false;

	eah->fvalue = NULL;
	eah->flat_size = 0;
	eah->dvalues[k] = value;
	if (eah->dnulls != NULL)
		eah->dnulls[k] = false;
	return true;
}

pg_always_inline Datum
plllvm_pj_elem_set_i32(struct PjCtx *ctx, Datum array, bool isnull, int32 sub,
					   int32 value, bool valuenull)
{
	if (likely(!isnull && !valuenull &&
			   elem_write(array, INT4OID, sub, Int32GetDatum(value))))
		return array;
	return plllvm_pj_elem_set_slow(ctx, array, isnull, sub,
								   Int32GetDatum(value), valuenull, INT4OID);
}

pg_always_inline Datum
plllvm_pj_elem_set_i64(struct PjCtx *ctx, Datum array, bool isnull, int32 sub,
					   int64 value, bool valuenull)
{
	if (likely(!isnull && !valuenull &&
			   elem_write(array, INT8OID, sub, Int64GetDatum(value))))
		return array;
	return plllvm_pj_elem_set_slow(ctx, array, isnull, sub,
								   Int64GetDatum(value), valuenull, INT8OID);
}

pg_always_inline Datum
plllvm_pj_elem_set_f64(struct PjCtx *ctx, Datum array, bool isnull, int32 sub,
					   float8 value, bool valuenull)
{
	if (likely(!isnull && !valuenull &&
			   elem_write(array, FLOAT8OID, sub, Float8GetDatum(value))))
		return array;
	return plllvm_pj_elem_set_slow(ctx, array, isnull, sub,
								   Float8GetDatum(value), valuenull,
								   FLOAT8OID);
}

#ifdef PLLLVM_OPS_BACKEND
/*
 * Operators: the server's own functions.  A helper calls int4pl() and the
 * like as DirectFunctionCall2Coll() does (fmgr.c:814), through a local
 * fcinfo; plllvm_jit.c links the body of the function from bitcode of the
 * server's source (plllvm_backend_bc.c), LLVM inlines it and SROA removes
 * the fcinfo.  Without that bitcode the call goes to the server itself.
 * BACKEND_OPS lists each helper once, with the function it calls.
 */
static pg_always_inline Datum
v1_call1(PGFunction fn, Datum a)
{
	LOCAL_FCINFO(fcinfo, 1);
	Datum		result;

	InitFunctionCallInfoData(*fcinfo, NULL, 1, InvalidOid, NULL, NULL);
	fcinfo->args[0].value = a;
	fcinfo->args[0].isnull = false;
	result = (*fn) (fcinfo);
	if (fcinfo->isnull)
		elog(ERROR, "function %p returned NULL", (void *) fn);
	return result;
}

static pg_always_inline Datum
v1_call2(PGFunction fn, Datum a, Datum b)
{
	LOCAL_FCINFO(fcinfo, 2);
	Datum		result;

	InitFunctionCallInfoData(*fcinfo, NULL, 2, InvalidOid, NULL, NULL);
	fcinfo->args[0].value = a;
	fcinfo->args[0].isnull = false;
	fcinfo->args[1].value = b;
	fcinfo->args[1].isnull = false;
	result = (*fn) (fcinfo);
	if (fcinfo->isnull)
		elog(ERROR, "function %p returned NULL", (void *) fn);
	return result;
}

#define BACKEND_OPS(OP1, OP2) \
	OP2(plllvm_int4_pl, int32, DatumGetInt32, int32, Int32GetDatum, int32, Int32GetDatum, int4pl) \
	OP2(plllvm_int4_mi, int32, DatumGetInt32, int32, Int32GetDatum, int32, Int32GetDatum, int4mi) \
	OP2(plllvm_int4_mul, int32, DatumGetInt32, int32, Int32GetDatum, int32, Int32GetDatum, int4mul) \
	OP2(plllvm_int4_div, int32, DatumGetInt32, int32, Int32GetDatum, int32, Int32GetDatum, int4div) \
	OP2(plllvm_int4_mod, int32, DatumGetInt32, int32, Int32GetDatum, int32, Int32GetDatum, int4mod) \
	OP1(plllvm_int4_um, int32, DatumGetInt32, int32, Int32GetDatum, int4um) \
	OP2(plllvm_int8_pl, int64, DatumGetInt64, int64, Int64GetDatum, int64, Int64GetDatum, int8pl) \
	OP2(plllvm_int8_mi, int64, DatumGetInt64, int64, Int64GetDatum, int64, Int64GetDatum, int8mi) \
	OP2(plllvm_int8_mul, int64, DatumGetInt64, int64, Int64GetDatum, int64, Int64GetDatum, int8mul) \
	OP2(plllvm_int8_div, int64, DatumGetInt64, int64, Int64GetDatum, int64, Int64GetDatum, int8div) \
	OP2(plllvm_int8_mod, int64, DatumGetInt64, int64, Int64GetDatum, int64, Int64GetDatum, int8mod) \
	OP1(plllvm_int8_um, int64, DatumGetInt64, int64, Int64GetDatum, int8um) \
	OP2(plllvm_int48_pl, int64, DatumGetInt64, int32, Int32GetDatum, int64, Int64GetDatum, int48pl) \
	OP2(plllvm_int48_mi, int64, DatumGetInt64, int32, Int32GetDatum, int64, Int64GetDatum, int48mi) \
	OP2(plllvm_int48_mul, int64, DatumGetInt64, int32, Int32GetDatum, int64, Int64GetDatum, int48mul) \
	OP2(plllvm_int48_div, int64, DatumGetInt64, int32, Int32GetDatum, int64, Int64GetDatum, int48div) \
	OP2(plllvm_int84_pl, int64, DatumGetInt64, int64, Int64GetDatum, int32, Int32GetDatum, int84pl) \
	OP2(plllvm_int84_mi, int64, DatumGetInt64, int64, Int64GetDatum, int32, Int32GetDatum, int84mi) \
	OP2(plllvm_int84_mul, int64, DatumGetInt64, int64, Int64GetDatum, int32, Int32GetDatum, int84mul) \
	OP2(plllvm_int84_div, int64, DatumGetInt64, int64, Int64GetDatum, int32, Int32GetDatum, int84div) \
	OP1(plllvm_int4_from_int8, int32, DatumGetInt32, int64, Int64GetDatum, int84) \
	OP2(plllvm_float8_pl, float8, DatumGetFloat8, float8, Float8GetDatum, float8, Float8GetDatum, float8pl) \
	OP2(plllvm_float8_mi, float8, DatumGetFloat8, float8, Float8GetDatum, float8, Float8GetDatum, float8mi) \
	OP2(plllvm_float8_mul, float8, DatumGetFloat8, float8, Float8GetDatum, float8, Float8GetDatum, float8mul) \
	OP2(plllvm_float8_div, float8, DatumGetFloat8, float8, Float8GetDatum, float8, Float8GetDatum, float8div) \
	OP1(plllvm_float8_um, float8, DatumGetFloat8, float8, Float8GetDatum, float8um) \
	OP1(plllvm_int4_abs, int32, DatumGetInt32, int32, Int32GetDatum, int4abs) \
	OP1(plllvm_int8_abs, int64, DatumGetInt64, int64, Int64GetDatum, int8abs) \
	OP1(plllvm_float8_abs, float8, DatumGetFloat8, float8, Float8GetDatum, float8abs) \
	OP1(plllvm_float8_sqrt, float8, DatumGetFloat8, float8, Float8GetDatum, dsqrt) \
	OP1(plllvm_int4_from_float8, int32, DatumGetInt32, float8, Float8GetDatum, dtoi4) \
	OP1(plllvm_int8_from_float8, int64, DatumGetInt64, float8, Float8GetDatum, dtoi8) \
	OP2(plllvm_float8_eq, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8eq) \
	OP2(plllvm_float8_ne, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8ne) \
	OP2(plllvm_float8_lt, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8lt) \
	OP2(plllvm_float8_le, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8le) \
	OP2(plllvm_float8_gt, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8gt) \
	OP2(plllvm_float8_ge, bool, DatumGetBool, float8, Float8GetDatum, float8, Float8GetDatum, float8ge)

#define OP1_DEFINE(name, rt, rget, t1, a1, fn) \
	pg_always_inline rt name(t1 v1) \
	{ return rget(v1_call1(fn, a1(v1))); }
#define OP2_DEFINE(name, rt, rget, t1, a1, t2, a2, fn) \
	pg_always_inline rt name(t1 v1, t2 v2) \
	{ return rget(v1_call2(fn, a1(v1), a2(v2))); }
#define OP1_ENTRY(name, rt, rget, t1, a1, fn) fn,
#define OP2_ENTRY(name, rt, rget, t1, a1, t2, a2, fn) fn,

BACKEND_OPS(OP1_DEFINE, OP2_DEFINE)

/* the functions the helpers call, read by plllvm_jit.c */
PGFunction	plllvm_types_backend_entries[] =
{
	BACKEND_OPS(OP1_ENTRY, OP2_ENTRY)
};

#else							/* PLLLVM_OPS_BACKEND */

/*
 * Operators (plllvm_ops.h).  The int48 and int84 ones widen the int4
 * argument to use the int8 ones, except int48div.
 */
pg_always_inline int32
plllvm_int4_pl(int32 val1, int32 val2)
{
	return int4_pl(val1, val2);
}

pg_always_inline int32
plllvm_int4_mi(int32 val1, int32 val2)
{
	return int4_mi(val1, val2);
}

pg_always_inline int32
plllvm_int4_mul(int32 val1, int32 val2)
{
	return int4_mul(val1, val2);
}

pg_always_inline int32
plllvm_int4_div(int32 val1, int32 val2)
{
	return int4_div(val1, val2);
}

pg_always_inline int32
plllvm_int4_mod(int32 val1, int32 val2)
{
	return int4_mod(val1, val2);
}

pg_always_inline int32
plllvm_int4_um(int32 val)
{
	return int4_um(val);
}

pg_always_inline int64
plllvm_int8_pl(int64 val1, int64 val2)
{
	return int8_pl(val1, val2);
}

pg_always_inline int64
plllvm_int8_mi(int64 val1, int64 val2)
{
	return int8_mi(val1, val2);
}

pg_always_inline int64
plllvm_int8_mul(int64 val1, int64 val2)
{
	return int8_mul(val1, val2);
}

pg_always_inline int64
plllvm_int8_div(int64 val1, int64 val2)
{
	return int8_div(val1, val2);
}

pg_always_inline int64
plllvm_int8_mod(int64 val1, int64 val2)
{
	return int8_mod(val1, val2);
}

pg_always_inline int64
plllvm_int8_um(int64 val)
{
	return int8_um(val);
}

pg_always_inline int64
plllvm_int48_pl(int32 val1, int64 val2)
{
	return int8_pl((int64) val1, val2);
}

pg_always_inline int64
plllvm_int48_mi(int32 val1, int64 val2)
{
	return int8_mi((int64) val1, val2);
}

pg_always_inline int64
plllvm_int48_mul(int32 val1, int64 val2)
{
	return int8_mul((int64) val1, val2);
}

pg_always_inline int64
plllvm_int48_div(int32 val1, int64 val2)
{
	return int48_div(val1, val2);
}

pg_always_inline int64
plllvm_int84_pl(int64 val1, int32 val2)
{
	return int8_pl(val1, (int64) val2);
}

pg_always_inline int64
plllvm_int84_mi(int64 val1, int32 val2)
{
	return int8_mi(val1, (int64) val2);
}

pg_always_inline int64
plllvm_int84_mul(int64 val1, int32 val2)
{
	return int8_mul(val1, (int64) val2);
}

pg_always_inline int64
plllvm_int84_div(int64 val1, int32 val2)
{
	return int8_div(val1, (int64) val2);
}

pg_always_inline int32
plllvm_int4_from_int8(int64 val)
{
	return int4_from_int8(val);
}

pg_always_inline float8
plllvm_float8_pl(float8 val1, float8 val2)
{
	return float8_pl_noret(val1, val2);
}

pg_always_inline float8
plllvm_float8_mi(float8 val1, float8 val2)
{
	return float8_mi_noret(val1, val2);
}

pg_always_inline float8
plllvm_float8_mul(float8 val1, float8 val2)
{
	return float8_mul_noret(val1, val2);
}

pg_always_inline float8
plllvm_float8_div(float8 val1, float8 val2)
{
	return float8_div_noret(val1, val2);
}

pg_always_inline float8
plllvm_float8_um(float8 val)
{
	return float8_um(val);
}

pg_always_inline int32
plllvm_int4_abs(int32 val)
{
	return int4_abs(val);
}

pg_always_inline int64
plllvm_int8_abs(int64 val)
{
	return int8_abs(val);
}

pg_always_inline float8
plllvm_float8_abs(float8 val)
{
	return float8_abs(val);
}

pg_always_inline float8
plllvm_float8_sqrt(float8 val)
{
	return float8_sqrt(val);
}

pg_always_inline int32
plllvm_int4_from_float8(float8 val)
{
	return int4_from_float8(val);
}

pg_always_inline int64
plllvm_int8_from_float8(float8 val)
{
	return int8_from_float8(val);
}

pg_always_inline bool
plllvm_float8_eq(float8 val1, float8 val2)
{
	return float8_eq(val1, val2);
}

pg_always_inline bool
plllvm_float8_ne(float8 val1, float8 val2)
{
	return float8_ne(val1, val2);
}

pg_always_inline bool
plllvm_float8_lt(float8 val1, float8 val2)
{
	return float8_lt(val1, val2);
}

pg_always_inline bool
plllvm_float8_le(float8 val1, float8 val2)
{
	return float8_le(val1, val2);
}

pg_always_inline bool
plllvm_float8_gt(float8 val1, float8 val2)
{
	return float8_gt(val1, val2);
}

pg_always_inline bool
plllvm_float8_ge(float8 val1, float8 val2)
{
	return float8_ge(val1, val2);
}

#endif							/* PLLLVM_OPS_BACKEND */

/*
 * Forces the declarations of the out-of-line host functions into the .bc,
 * where declarations in user IR are checked against them.
 */
void	   *referenced_functions[] =
{
	plllvm_error,
	plllvm_notice,
	plllvm_int_overflow,
	plllvm_bigint_overflow,
	plllvm_div_zero,
	plllvm_sqrt_negative,
	plllvm_pj_no_return,
	plllvm_pj_not_null,
	plllvm_pj_for_error,
	plllvm_pj_case_not_found,
	plllvm_pj_params,
	plllvm_pj_elem_get_slow,
	plllvm_pj_elem_set_slow,
	plllvm_pj_subscript_null,
	plllvm_pj_boxed_eval,
	plllvm_pj_boxed_reset,
	plllvm_pj_assign,
	plllvm_pj_assign_array,
	plllvm_pj_arg_array,
	plllvm_pj_ret_row,
	plllvm_pj_ret_tuple,
	plllvm_pj_param_ro,
	plllvm_pj_param_rw,
	plllvm_pj_raise_start,
	plllvm_pj_raise_text,
	plllvm_pj_raise_param,
	plllvm_pj_raise,
	plllvm_pj_raise_bare,
	plllvm_pj_site,
	plllvm_pj_invoke_track,
	plllvm_pj_io,
	plllvm_pj_site_done,
	plllvm_pj_sql_params,
	plllvm_pj_sql,
	plllvm_pj_sql_out,
	plllvm_pj_sql_end,
	plllvm_pj_fors_open,
	plllvm_pj_fors_next,
	plllvm_pj_fors_close,
	plllvm_pj_datum,
	plllvm_pj_rec_init,
	plllvm_pj_rec_setfield,
	plllvm_pj_trig_enter,
	plllvm_pj_trig_ret,
	plllvm_pj_trig_no_return,
	plllvm_keep,
	plllvm_scratch_reset,
	plllvm_array_arg,
	plllvm_array_new,
	plllvm_array_copy,
	plllvm_spi_prepare,
	plllvm_spi_select_into,
	float_overflow_error,
	float_underflow_error,
	float_zero_divide_error,
};
