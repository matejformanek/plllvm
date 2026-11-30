/*-------------------------------------------------------------------------
 *
 * plllvm_backend_bc.c
 *
 *			  the stamp and the error-path helpers of plllvm_backend.bc
 *
 * by Matěj Formánek 2026
 *
 * NB: This file will not be linked into the library.  The Makefile compiles
 * it to bitcode and links it with the server's own int.c, int8.c and float.c
 * into plllvm_backend.bc, which plllvm.ops = backend inlines (plllvm_jit.c).
 *
 *-------------------------------------------------------------------------
 *
 * Notes:
 *
 * 1) The stamp is read when a session loads the file, against the running
 *    server and LLVM and the library's layout probes; a file that does not
 *    match is not linked (plllvm_jit.c, backend_load()).  plllvm_backend_source
 *    names the source the Makefile compiled.
 *
 * 2) float8 + - * / and three casts end an error with ereturn(), which the
 *    compiler sees return: errsave_start() and errsave_finish() are not
 *    noreturn.  The operator helpers call every function with a NULL context,
 *    for which they are ereport(ERROR) (utils/elog.h:256), and the helpers
 *    below say so; plllvm_jit.c sends the calls of the inlined functions to
 *    them, so that the error block ends in pg_unreachable() and leaves the
 *    loop, as the copies' calls of the noreturn float_*_error() did.  The
 *    false edge of errstart_cold() must be closed too: the dummy result of
 *    ereturn() would otherwise merge back into the loop.  They are not
 *    pg_always_inline, which is static and dropped from the bitcode.
 *
 */
#include "postgres.h"

#include "fmgr.h"

#include "plllvm_host.h"

#ifdef PLLLVM_BACKEND_STALE
#define STAMP_SKEW 1
#else
#define STAMP_SKEW 0
#endif

const uint32 plllvm_backend_pg_version = PG_VERSION_NUM + STAMP_SKEW;
const uint32 plllvm_backend_llvm_major = __clang_major__;
const uint64 plllvm_backend_layout[] = PLLLVM_LAYOUT;
const char	plllvm_backend_source[] = PLLLVM_BACKEND_SOURCE;

extern bool plllvm_backend_errsave_start(struct Node *context,
										 const char *domain);
extern void plllvm_backend_errsave_finish(struct Node *context,
										  const char *filename, int lineno,
										  const char *funcname);

__attribute__((always_inline))
bool
plllvm_backend_errsave_start(struct Node *context, const char *domain)
{
	/* as ereport(ERROR, ...), utils/elog.h:146 */
	if (!errstart_cold(ERROR, domain))
		pg_unreachable();
	return true;
}

__attribute__((always_inline))
void
plllvm_backend_errsave_finish(struct Node *context, const char *filename,
							  int lineno, const char *funcname)
{
	errfinish(filename, lineno, funcname);
	pg_unreachable();
}
