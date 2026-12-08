/*-------------------------------------------------------------------------
 *
 * plllvm_jit.h
 *
 *			  the LLVM-facing API of plllvm, shared by C and C++
 *
 * by Matěj Formánek 2026
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) The part shared with the C++ file may use only LLVM-C types (LLVM*Ref),
 *    as core's jit/llvmjit.h.  The rest is for C only.
 *
 */
#ifndef PLLLVM_JIT_H
#define PLLLVM_JIT_H

#ifdef __cplusplus
extern "C"
{
#endif

/* plllvm_error.cpp */
extern void plllvm_enter_fatal_on_oom(void);
extern void plllvm_leave_fatal_on_oom(void);
extern bool plllvm_in_fatal_on_oom(void);
extern void plllvm_reset_after_error(void);

/* values of plllvm.debug_inject */
#define PLLLVM_INJECT_NONE			0
#define PLLLVM_INJECT_LLVM_FATAL	1
#define PLLLVM_INJECT_BAD_ALLOC		2
#define PLLLVM_INJECT_TRANSLATE_CANCEL	3
#define PLLLVM_INJECT_FOREIGN_PLUGIN	4
#define PLLLVM_INJECT_PJ_BAD_SIGNATURE	5
#define PLLLVM_INJECT_PJ_BAD_CAST_REPR	6
#define PLLLVM_INJECT_PJ_SQL_REPLAN		7
#define PLLLVM_INJECT_PJ_VERIFY_ROUTE	8

extern void plllvm_inject_fault(int kind);

#ifdef __cplusplus
}								/* extern "C" */
#endif

#ifndef __cplusplus

#include "storage/itemptr.h"

/* what a module's entry point is */
typedef enum plllvm_jit_kind
{
	PLLLVM_JIT_FUNCTION,		/* a PL/LLVM function, i64 (ptr fcinfo) */
	PLLLVM_JIT_EXPR,			/* a PL/pgSQL expression, i64 (ptr state, ptr
								 * econtext, ptr isnull) */
	PLLLVM_JIT_PJ,				/* a plpgsql_jit function, i64 (ptr fcinfo,
								 * ptr ctx) */
} plllvm_jit_kind;

/*
 * compiled code, owned by plllvm_jit.c; freed at the next compile once
 * released (see the notes there)
 */
typedef struct plllvm_jit_module
{
	plllvm_jit_kind kind;
	Oid			owner_oid;		/* function, InvalidOid for plllvm_jit_test()
								 * and expressions */
	TransactionId owner_xmin;	/* pg_proc row compiled, set by the caller */
	ItemPointerData owner_tid;	/* likewise */
	uint64		gen;			/* backend-wide compile number */
	char		symbol[NAMEDATALEN];	/* plllvm_<owner_oid>_<gen>,
										 * plllvm_expr_<gen> or
										 * plllvm_pj_<gen> */
	int			opt_level;
	int			ir_instructions;	/* of the user IR, before linking */
	int			helpers_linked; /* host helper definitions pulled in */
	int			cfi_left;		/* calls of plllvm_cfi after optimisation */
	int			be_calls_left;	/* calls of the server's operator functions
								 * and local slots after optimisation, -1
								 * until counted */
	int			allocas_left;
	double		parse_bc_ms;
	double		parse_ms;
	double		link_ms;
	double		verify_ms;
	double		resolve_ms;		/* call sites, constants and symbols */
	double		optimize_ms;
	double		emit_ms;
	double		translate_ms;	/* of a plpgsql_jit function: everything */
	void	   *addr;			/* entry point */
	bool		needs_frame;	/* true, when the IR uses a frame helper */
	bool		released;		/* true, when no entry points at it any more;
								 * freed at the next compile */
	struct plllvm_refs *refs;	/* call sites and constants, or NULL */
	struct plllvm_spi_stmt *stmts;	/* statements prepared by the code */
	struct plllvm_jit_module *next;
} plllvm_jit_module;

typedef struct plllvm_jit_result
{
	plllvm_jit_module *mod;		/* NULL unless code was emitted */
	int			sqlerrcode;		/* 0 on success */
	char	   *errmsg;			/* palloc'd in the caller's context */
	char	   *errdetail;
	char	   *errhint;
	int			errline;		/* position in the IR, 0 if unknown */
	int			errcol;
	int			ir_instructions;
	int			helpers_linked;
	int			cfi_left;		/* -1 when not optimised */
	int			be_calls_left;	/* likewise, see plllvm_jit_module */
	int			allocas_left;
	int			checks_inserted;	/* plllvm.auto_checks calls added */
	bool		needs_frame;
	bool		uses_spi;
	bool		capped;			/* true, when a PJ compile was refused at
								 * plllvm.max_resident_compiles; no error is
								 * set */
} plllvm_jit_result;

typedef struct plllvm_jit_session_info
{
	char	   *llvm_version;
	char	   *triple;			/* of plllvm_types.bc */
	char	   *data_layout;
	char	   *libllvm;		/* file of the loaded libLLVM */
	char	   *types_bc;		/* file the session was set up from */
	char	   *backend_bc;		/* what the operators are, and why not the
								 * server's bitcode if they are not */
	double		init_ms;
	int64		compiles;		/* of functions, as the next two */
	int64		compile_failures;
	int64		retired;		/* compiles released, resident ones are
								 * compiles - retired */
	int64		pj_compiles;	/* the same for plpgsql_jit functions */
	int64		pj_compile_failures;
	int64		pj_retired;
	int64		pj_capped;		/* compiles refused at the cap */
} plllvm_jit_session_info;

/* plllvm_jit.c */
extern void plllvm_jit_session_ensure(void);
extern bool plllvm_jit_session_ready(void);
extern void plllvm_jit_get_session_info(plllvm_jit_session_info *info);
extern char *plllvm_state_first_field(const char *state);
extern bool plllvm_jit_compile(Oid owner_oid, Oid collation,
							   const struct plllvm_path *path, int nargs,
							   const char *ir, int opt_level,
							   plllvm_jit_result *result);
extern bool plllvm_jit_compile_expr(const char *ir, int opt_level,
									plllvm_jit_result *result);
extern bool plllvm_jit_compile_pj(const char *ir, int opt_level,
								  plllvm_jit_result *result);
extern int64 plllvm_jit_pj_resident(void);
extern bool plllvm_jit_check(const char *ir, const struct plllvm_path *path,
							 int nargs, plllvm_jit_result *result);
extern void plllvm_jit_release(plllvm_jit_module *mod);
extern plllvm_jit_module *plllvm_jit_modules(void);

#endif							/* !__cplusplus */

#endif							/* PLLLVM_JIT_H */
