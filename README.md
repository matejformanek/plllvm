<p align="center">
  <img src="docs/images/plllvm.jpeg" alt="PL/LLVM" width="360">
</p>

# PL/LLVM

An untrusted procedural language for PostgreSQL whose function bodies are
LLVM IR. The extension compiles them with its own ORC LLJIT and calls them
as version 1 C functions. It needs no changes to PostgreSQL.

Written for a master's thesis on JIT compilation of PL/pgSQL (FIT ČVUT,
supervisor Pavel Stěhule).

```sql
CREATE EXTENSION plllvm;

CREATE FUNCTION add1(x int4) RETURNS int4 LANGUAGE plllvm STRICT AS $$
declare i32 @plllvm_arg_i32(ptr, i32)

define i64 @f(ptr %fcinfo) {
  %x = call i32 @plllvm_arg_i32(ptr %fcinfo, i32 0)
  %r = add i32 %x, 1
  %d = sext i32 %r to i64
  ret i64 %d
}
$$;

SELECT add1(41);
```

## Install

```
make PG_CONFIG=/path/to/pg_config PG_SRC=/path/to/that/server's/source [LLVM=/opt/homebrew/opt/llvm@22]
make PG_CONFIG=/path/to/pg_config install
```

`LLVM` must be the LLVM the server was built with: the extension links the
same shared `libLLVM` as the server's `llvmjit`. `install` also writes
`plllvm/build-info.txt` (git head and checksums of the installed files).

The operators of compiled code (`+`, `*`, the casts and comparisons of
`int4`, `int8` and `float8`) are the server's own functions, `int4pl`,
`float8mul` and the like. The build compiles `plllvm/plllvm_backend.bc`, the
bitcode of the server's `int.c`, `int8.c` and `float.c`, from the server's
source (`PG_SRC`, default the workspace's `code/`), and a compile inlines it.
The source must be that of the installed server: `make` compares its version
and catalog version with the installation's, and the sha256 of the three files
with the one in `PG_PIN`, in a git tree or a tarball. Where it cannot be built,
`make` stops with the reason. The build remembers `PG_SRC` with its choice in
`src/plllvm_backend.choice`, so `make install` after `make PG_SRC=...` needs
no `PG_SRC` again, and a failed check never removes a file already built.
A session checks the installed `plllvm_backend.bc` and `plllvm_types.bc` against
the sha256 the build made before LLVM reads them, as LLVM's reader crashes on
some damaged files; a file named by `plllvm.backend_bc_path` or
`plllvm.types_bc_path` is not checked.

* Without the source, `make PLLLVM_BACKEND_BC=none` and `make install` build
  without the bitcode: the operators then call the server's functions as
  they are, with the same results, errors and SQLSTATEs, but 1.7 to 5.4 times
  slower in arithmetic loops. The choice is remembered in
  `src/plllvm_backend.choice` until `make clean`; `PLLLVM_BACKEND_BC=bitcode`
  asks for the bitcode again.
* After an upgrade of the server that changes its version number (or of
  LLVM), the installed bitcode is refused: each backend that uses LLVM says so
  in a `WARNING` and runs the server's functions as they are, until plllvm is
  rebuilt against the new source with `PG_PIN` updated. A server rebuilt from
  another commit with the same version number is not noticed at run time; the
  build-time check is the guard. `plllvm.backend_bc_path = 'none'` acknowledges
  a refusal (a `LOG` line).
* Upgrading from builds that had `plllvm.ops`: the setting is gone. With
  `plllvm` in `shared_preload_libraries`, `-c plllvm.ops=...` in `PGOPTIONS` is
  a `FATAL` ("invalid configuration parameter name"), an `ALTER ROLE` or
  `ALTER DATABASE` entry gives a `WARNING` at every connection, and a line of
  `postgresql.conf` is an error at a reload. With `LOAD` or
  `session_preload_libraries`, a leftover gives a `WARNING` and is removed, a
  `SET` after `LOAD` is an `ERROR`, and a `SET` before `LOAD` succeeds
  silently, as a placeholder. Remove the entries.

`CREATE EXTENSION plllvm` needs a superuser. There is no upgrade script
yet: to move to a new version, `DROP EXTENSION plllvm CASCADE` and create it
again.

## Usage

The body is an LLVM IR module with the entry `define i64 @f(ptr %fcinfo)`.
`@f` returns the result Datum: integers sign-extended to `i64`, `float8` as
its bits (`bitcast`), `bool` as 0 or 1. A non-STRICT function handles NULL
arguments itself (`plllvm_arg_isnull`, `plllvm_return_null`).

* The validator parses and verifies the body at `CREATE FUNCTION`; with
  `check_function_bodies = off` the first call does. Parse errors give the
  line and column in the body.
* A function is compiled at its first call in a session; every backend
  compiles its own copy. Each input collation gets its own code, as in
  PL/pgSQL.
* Declarations of host API functions are checked against the extension's
  own; other external symbols resolve against the server process. Names
  starting with `plllvm_` cannot be defined.
* Only `@f` is visible outside the body. Module asm, aliases, ifuncs and
  `llvm.*` globals other than `llvm.used`, `llvm.compiler.used` and empty
  constructor lists are refused (constructors would never run).
* Loops and recursions without interrupt and stack depth checks get them
  added (`plllvm.auto_checks`).
* There is no inline handler, so `DO` is not supported.

### Calls and constants

A declared global named by a callee's `regprocedure` text is a call site,
passed to `plllvm_call0` ... `plllvm_call3` with each argument and its NULL
flag. A global named `'literal'::type` is a constant, read once per compile
by the type's immutable input function:

```sql
CREATE FUNCTION add_cent(x numeric) RETURNS numeric LANGUAGE plllvm STRICT AS $$
@"numeric_add(numeric,numeric)" = external global i8
@"'0.01'::numeric" = external global i8
declare i64 @plllvm_arg_i64(ptr, i32)
declare i64 @plllvm_const(ptr)
declare i64 @plllvm_call2(ptr, i64, i1, i64, i1, ptr)

define i64 @f(ptr %fcinfo) {
  %x = call i64 @plllvm_arg_i64(ptr %fcinfo, i32 0)
  %c = call i64 @plllvm_const(ptr @"'0.01'::numeric")
  %r = call i64 @plllvm_call2(ptr @"numeric_add(numeric,numeric)",
                              i64 %x, i1 false, i64 %c, i1 false, ptr null)
  ret i64 %r
}
$$;
```

* Names resolve under the function's own `SET search_path`, else under
  `pg_catalog, <its schema>, pg_temp`, never under the caller's path. An
  unqualified name without `SET search_path` follows a rename of the
  function's schema; a qualified one follows that schema's name.
* A site calls with the executor's protocol: a strict callee is not called
  with a NULL argument, `EXECUTE` is checked, and an `ALTER`, `GRANT` or
  role change is seen at the next call.
* Like a cached plan, a site follows its name: after a change of the callee
  or of a schema the signature is resolved again. A callee of other argument
  or result types is an ERROR.
* A body that uses calls, text or memory helpers runs in a scratch context;
  a by-reference result is copied out of it and must not be a null pointer.

### SQL and arrays

A body that declares `plllvm_spi_prepare` runs SQL: one plain SELECT per
statement (no `FOR UPDATE` or data-modifying `WITH` at the top level),
prepared into a slot (`internal global ptr null`) at its first use in a
backend and run as a non-STRICT `SELECT INTO`. Argument and column types are
type names without type modifiers (cast in the statement instead); a result
of other column types is an ERROR. It runs read-only unless the function is
VOLATILE, as in PL/pgSQL. A full example is the `spi` branch of
`docs/host-api.ll`; more are in `sql/plllvm_spi.sql`.

Arrays are flat, one-dimensional (or empty) `int4`, `int8` or `float8`
arrays without NULL elements. `plllvm_array_arg` makes a private copy of an
argument at each call, so call it once per argument and call.

## Host API

`docs/host-api.ll` declares every host function with its types and is
itself a valid body (`make check-host-api` keeps it complete).

| group | functions |
|---|---|
| arguments, result | `plllvm_arg_isnull`, `plllvm_arg_i32`/`_i64`/`_f64`/`_bool`, `plllvm_nargs`, `plllvm_return_null` |
| errors, interrupts | `plllvm_error`, `plllvm_notice`, `plllvm_int_overflow`, `plllvm_bigint_overflow`, `plllvm_div_zero`, `plllvm_cfi`, `plllvm_check_stack` |
| calls, constants | `plllvm_call0` ... `plllvm_call3`, `plllvm_const` |
| text, varlena | `plllvm_cstring_to_text`, `plllvm_text_to_cstring`, `plllvm_detoast`, `plllvm_vardata_any`, `plllvm_varsize_any_exhdr` |
| memory | `plllvm_keep`, `plllvm_free`, `plllvm_scratch_reset` |
| SQL | `plllvm_spi_prepare`, `plllvm_spi_select_into` |
| arrays | `plllvm_array_arg`, `_new`, `_copy`, `_length`, `_lower`, `_get_i32`/`_i64`/`_f64`, `_set_i32`/`_i64`/`_f64` |

### Inspection functions

All are superuser only and show the current backend.

| function | shows |
|---|---|
| `plllvm_session_info()` | LLVM version, triple, data layout, loaded `libLLVM` and `plllvm_types.bc`, setup time, compiles, failed and retired compiles, `rss_bytes` (macOS only), prepared SQL statements; sets the session up, so it also checks the installation |
| `plllvm_code_cache()` | compiled code, newest first, with the time of each stage (`parse_bc`, `parse`, `link`, `verify`, `resolve`, `optimize`, `emit`), whether it runs in a scratch context (`frame`) and its `kind`, `function` or `expr` |
| `plllvm_call_sites()` | call sites, their state and how often each was prepared, checked and re-entered |
| `plllvm_function_status(regprocedure)` | `not_compiled`, `live`, `stale` or `dropped`, with resident and retired compiles |
| `plllvm_expr_stats()` | expression JIT in PL/pgSQL (below): `state`; expressions `fired`, `installed` (given code), `compiled`, `declined`, failed (`failures`) and left interpreted at the cap (`capped`); `programs` kept; `compiled_evals`, evaluations of code compiled under `plllvm.expr_eager` |
| `plllvm_pj_stats()` | `LANGUAGE plpgsql_jit` (below): handler entries `calls` = `compiled_calls` + `deopts` + `interpreted_calls`, and among the interpreted `declines`, `guard_misses`, `null_args`, `plugin_fallbacks` (calls left to PL/pgSQL because another plugin holds its slot, except those of a function whose route is still current, which count as `routed`), `capped`; `translations`, `attempts`, `failures`, `boxed_evals`, `resident`, `peak_tuple_bytes`, `elem_slow` (reads and stores of an array element that the inline code gave to a function), `sql_execs` (SQL statements run through SPI by compiled code), `sql_rewalks` (SQL statements whose plan was walked at the entry of a compiled call), `sql_stale` (walks that found a statement no longer what it was admitted as), `routed` (declined calls sent to PL/pgSQL by a route, among the `declines`) |
| `plllvm_pj_status(regprocedure)` | one row per signature and input collation of a `plpgsql_jit` function: `state` (`new`, `seen`, `compiled`, `declined`), `reason`, call counts, `last_path`, and for the translation `exprs`, `unplanned`, `variants`, `native`, `boxed`, `restartable`, `translate_ms`, `symbol` (the name of the code in `plllvm_code_cache()` and in a profile) |
| `plllvm_pj_ir(regprocedure)` | the IR of that variant, for inspection |
| `plllvm_jit_test(ir, opt_level, codegen)` | compiles a body without calling it: `ok`, SQLSTATE, message, detail, line and column of a parse error, instruction and helper counts, checks added; `codegen => false` only checks the IR |

Retired code (replaced, no call running it) is listed until the next compile
frees it.

## PL/pgSQL expressions

`plllvm.expr_jit` compiles the simple expressions of `LANGUAGE plpgsql`
functions, at their second evaluation in a transaction. An expression is
compiled whole or not at all. This version takes:

* constants, and variables of type `int4`, `int8`, `float8` and `bool`;
* `+ - * /` and unary minus of `int4`, `int8` and the mixed `int4`/`int8`
  operators, `%` and `mod()` of `int4` and `int8`, and their six
  comparisons;
* `+ - * /`, unary minus and the comparisons of `float8`; `=` and `<>` of
  `bool`;
* `abs()` of `int4`, `int8` and `float8`, `sqrt()`;
* the casts `int8(int4)`, `int4(int8)`, `float8(int4)`, `float8(int8)`,
  `int4(float8)`, `int8(float8)`;
* `AND`, `OR`, `NOT`, `IS [NOT] NULL`, `IS [NOT] TRUE|FALSE|UNKNOWN`,
  `CASE`, `COALESCE` and `NULLIF` over these.

Anything else (`numeric`, `text`, other functions, arrays) stays
interpreted. Results and errors are those of PL/pgSQL; `AND`, `OR`, `CASE`
and `COALESCE` skip the arguments PL/pgSQL skips. Errors under `VERBOSITY
verbose` name another source location.

A compiled expression is kept for the session and found again by its
tree, so the next transaction pays only a lookup. The code is never freed:
`plllvm.expr_max_programs` caps it, and beyond the cap new expressions are
interpreted. Each takes some tens of KiB.

Loading the library does not touch PL/pgSQL's plugin slot (`PLpgSQL_plugin`),
the one that debuggers and profilers use, because an occupied slot costs
every PL/pgSQL call 59.7 to 65.0 arm64 instructions on a small function,
plus about 4 per executed statement (EXP-018, quiet window). plllvm takes it
the first time `plllvm.expr_jit` is set on, and keeps it for the session.
`plllvm.expr_jit` has to be on before the PL/pgSQL function starts; the
library may be loaded by `LOAD`, `session_preload_libraries` or
`shared_preload_libraries`.

A `LANGUAGE plpgsql_jit` function does not need the slot per call, only once,
to learn what PL/pgSQL gives to the slot owner. At its first call plllvm
borrows an empty slot and gives it back when PL/pgSQL starts the function,
or the next one if that call fails first. A slot with a plugin in it is not
borrowed: the function is left to PL/pgSQL, as below, also when that plugin
later leaves the slot empty before plllvm has learnt what it needs.

* A plugin loaded before the take is chained: its callbacks still run.
* A plugin loaded after the take that chains keeps both working. One that
  overwrites the slot turns expression JIT off without notice;
  `plllvm_expr_stats()` then shows `not_in_slot`.
* A plugin loaded after plllvm but before the take is chained, whatever it
  does, so pldebugger (`plugin_debugger`) no longer displaces plllvm in that
  window. After the take it does: list it before plllvm in
  `shared_preload_libraries` (or `LOAD` it first) when `plllvm.expr_jit` is on
  at the start. plpgsql_check chains and works in either order.
* A plugin loaded after the slot was given back finds it empty and does not
  chain plllvm. A `plllvm.expr_jit` turned on later takes the slot and
  chains it.
* `state` is `unused` until the slot is taken or lent, `free` after a lend
  that was given back, then `off`, `active`, or one of the states below.
* The take is never undone. A postmaster that took the slot
  (`shared_preload_libraries` with `plllvm.expr_jit = on`, or a reload that
  sets it) hands a taken slot to every backend it forks until it restarts,
  and a `SET LOCAL plllvm.expr_jit = on` that is rolled back still leaves the
  slot taken for the session. A backend in which `plllvm.expr_jit` was never
  turned on has no plugin in the slot after its first `plpgsql_jit` call.
* Until the take or the lend, a PL/pgSQL call pays nothing for the slot. The
  transaction and subtransaction callbacks stay registered from the load: a
  function with an `EXCEPTION` block, or a call that is a transaction of its
  own, still pays for them.
* `state` is `declined:paramfunc` when PL/pgSQL's parameter functions are
  not what plllvm expects; expression JIT is then off for the session.
* An expression evaluated once per transaction is never taken. Parallel
  workers leave their expressions alone.
* `SET plllvm.expr_jit = off` stops new expressions at once; those already
  compiled run compiled until the transaction ends.
* With `plllvm.expr_jit` on, a broken installation (no usable
  `plllvm_types.bc`) fails the first statement that would compile, as for
  PL/LLVM functions. After that ERROR the session compiles no more
  expressions until `plllvm.types_bc_path` is set.
* Loaded, every PL/pgSQL call goes through plllvm's `func_setup`, also with
  `plllvm.expr_jit` off.

## LANGUAGE plpgsql_jit

`CREATE EXTENSION plllvm` also creates `plpgsql_jit`: PL/pgSQL's syntax,
compiler, validator, `DO` handler and error messages, with a call handler of
its own. A function is created as with PL/pgSQL, with `LANGUAGE plpgsql_jit`.
The first call of a function runs in PL/pgSQL, which plans what it runs. The
second translates the function to LLVM IR if it is in scope, and later calls
run the code. A function that its syntax puts out of scope, an exception block
say, is declined at the first call: `plllvm_pj_status()` shows `declined` and
why, with `last_path` `declined:` and the reason, not `interpreted:first call`,
and the call counts in `declines`. Its later calls take a shorter way to
PL/pgSQL. In scope so far: blocks with `DECLARE` (defaults, `NOT NULL`,
`CONSTANT`), assignment to a variable, `IF`, `CASE` (searched and simple),
`LOOP`, `WHILE`, `FOR` over integers (`REVERSE`, `BY`), `EXIT` and `CONTINUE`
with labels, `RETURN`, `RAISE` without `USING`, and `SELECT` *expression*
`INTO` one variable, the form PL/pgSQL evaluates without SPI, `PERFORM`, a
statement with no `INTO` and `SELECT INTO` of scalar variables (one or several,
`STRICT` or not, the columns of the type of the variables; a record target is
declined), `FOR` over a query with scalar targets or into a `record` (the rows
from a portal on PL/pgSQL's plan, in batches as PL/pgSQL takes them; the fields
of such a variable in expressions and statements, see `docs/architecture.md`),
and `INSERT`, `UPDATE` and `DELETE`, with `RETURNING INTO` of scalar variables,
run by SPI on PL/pgSQL's own plan (no VOLATILE function but the built-in ones
that change no plan input, not under `#variable_conflict use_column` or
`#print_strict_params on`, and a table that is written has no trigger, rule,
cascading foreign-key action, VOLATILE check constraint that the query shows,
children, partitions or foreign wrapper; `MERGE` is declined), with arguments
and variables of a type passed by value that is no domain, or of a built-in
base type passed by reference (`text`, `varchar`, `numeric`, `name`, `uuid`,
`interval`, `bytea`, `jsonb`, ...), or an array of one, and a result of any
type that no variable holds, OUT parameters (one or several, `INOUT` of a
scalar) and a composite result from a row expression, with the conversion to
the declared type that PL/pgSQL makes (no composite or domain OUT parameter,
also among several, and no domain over a
composite type), and a trigger function (a DML trigger of any timing and
level; not one with a transition table, and not a statement that writes, which
declines as `trigger:dml`; NEW and OLD may be read, not assigned). An expression is a bare
variable or constant, or one of `bool`, `int4`, `int8` and `float8` as in the
expression JIT; any other expression that PL/pgSQL plans as simple, calls of
non-volatile functions included, is evaluated by the executor and costs what
that costs. Its value converts to
the type of its target only by a widening (`int4` to `int8` or `float8`,
`int8` to `float8`, `int4` and `int8` to `numeric`), a pinned relabeling
(`name` to `text` calls its function), or, for a constant, a conversion made
when the function is translated, or a `numeric(p,s)` from a `numeric`,
`int4` or `int8`, whose overflow is raised from compiled code with the
SQLSTATE and CONTEXT of PL/pgSQL; a `varchar(n)` or `char(n)` default
declines, while an assignment to such a variable runs the coercion inside
its own expression, so its error is raised from compiled code too. An
expression that PL/pgSQL has not planned yet, as the branch that a first call did not reach, sends the call
back to PL/pgSQL, and the function is translated again once it is planned;
if the function has expressions for the executor, it runs in PL/pgSQL until
all are planned.
Anything else is declined, and `plllvm_pj_status()` says why; the function
then runs in PL/pgSQL as before. The code runs only while the plans it was
made from are valid, and not for a call with a NULL argument. Counters of
`plllvm_pj_stats()` and `plllvm_pj_status()` show which way each call went
(`docs/architecture.md`).

The language is untrusted: only a superuser creates functions in it
(`GRANT USAGE` on an untrusted language is refused). `SET
plllvm.plpgsql_jit = off` sends every call straight to PL/pgSQL. A
PL/pgSQL function and a `plpgsql_jit` one call each other freely.

A failed `numeric(p,s)` conversion in compiled code leaves no mark in the
state PL/pgSQL keeps for its casts, which a failed cast in PL/pgSQL does.
That state is shared by all PL/pgSQL functions. So after a caught compiled
overflow, a role without `EXECUTE` on `numeric(numeric, int4)` (lost, or never
held, as a SECURITY DEFINER owner) can pass any PL/pgSQL function's next reach
of that cast in the same transaction, plain `plpgsql` included, where PL/pgSQL
builds the cast again and raises 42501. The result is a stale privilege, never
a wrong value.

## Configuration

| GUC | type | default | set by | meaning |
|---|---|---|---|---|
| `plllvm.opt_level` | int 0–3 | 2 | superuser | LLVM optimization level of new compiles; at 0 only the always-inline host helpers are inlined |
| `plllvm.auto_checks` | bool | on | superuser | add interrupt and stack depth checks to loops and recursions that lack them; turn off only for measurements |
| `plllvm.max_resident_compiles` | int 1–1000000 | 2000 | superuser | compiles resident in a session, for PL/LLVM functions and for `plpgsql_jit` functions each; the next PL/LLVM compile fails with SQLSTATE 53400, a `plpgsql_jit` function stays in PL/pgSQL (`capped`) |
| `plllvm.max_ir_instructions` | int, 0 = no limit | 100000 | superuser | largest body accepted (SQLSTATE 54000) |
| `plllvm.dump_ir` | bool | off | superuser | log the optimized IR of every compile |
| `plllvm.types_bc_path` | string | empty | superuser | the `plllvm_types.bc` to use; empty means `plllvm/plllvm_types.bc` next to the library; read once per session |
| `plllvm.backend_bc_path` | string | empty | superuser | the `plllvm_backend.bc` of the server's operators; empty means `plllvm/plllvm_backend.bc` next to the library, `none` no bitcode; read once per session |
| `plllvm.expr_jit` | bool | off | superuser | expression JIT in PL/pgSQL functions (above); turning it off stops new expressions, code already installed runs until the transaction ends |
| `plllvm.expr_opt_level` | int 0–3 | 2 | superuser | LLVM optimization level of compiled expressions |
| `plllvm.plpgsql_jit` | bool | on | superuser | the handler of `LANGUAGE plpgsql_jit` (above); off sends every call to PL/pgSQL |
| `plllvm.pj_opt_level` | int 0–3 | 2 | superuser | LLVM optimization level of translated `plpgsql_jit` functions; another value builds another variant of the same translation at the next call |
| `plllvm.pj_codegen` | `native`, `nopos`, `boxed`, `v1` | native | superuser | not in `SHOW ALL`; `nopos` leaves out the stores of the statement position, so that an error says no line, and after an error marks every expression of the function, so it can return a wrong value or run a function PL/pgSQL would refuse (it is for measurements only); `boxed` gives every expression to the executor; `v1` calls the operators that are function calls (arithmetic, float comparisons) through an `fcinfo` instead of inline code |
| `plllvm.expr_max_programs` | int 1–1000000 | 1000 | superuser | compiled expressions (and failed builds) kept in a session; beyond it, new expressions are interpreted |
| `plllvm.expr_eager` | bool | off | superuser | tests only: take an expression at its first evaluation instead of the second |
| `plllvm.regress_test_mode` | bool | off | any user | reduce volatile output (times, addresses) in regression tests |
| `plllvm.debug_inject` | `none`, `llvm_fatal`, `bad_alloc`, `translate_cancel`, `foreign_plugin`, `pj_bad_signature`, `pj_bad_cast_repr`, `pj_sql_replan`, `pj_verify_route` | none | superuser | tests only: raise that LLVM error in the next compile, which ends the session with FATAL (the first two); cancel every translation of a `plpgsql_jit` function; behave as if another PL/pgSQL plugin were loaded; emit a wrong entry point or cast for the translation; reset every plan before each SQL statement of compiled code, so that SPI analyses it again; in a build with assertions, check every call that went to PL/pgSQL by a route or without looking at the function against the slow identification of its entry (no effect otherwise) |

A session links the stamped bitcode only if it is for this server
(`server_version_num`), this LLVM, this target and this library's fmgr layout.
A file that is stale, truncated, damaged (its checksum is not the build's) or
not bitcode, one that loads only some of the operators of `BACKEND_OPS`, and a
missing one in a build that made it are reported once per backend at `WARNING`, with the reason in `plllvm_session_info().backend_bc`;
`plllvm.backend_bc_path = 'none'` and a build with `PLLLVM_BACKEND_BC=none`
give a `LOG` line. The operators then call the server's functions as they are:
the same results, errors and SQLSTATEs. A session reads it at its first use of
LLVM: `backend_bc` is what its operators are. A body may not define a name of
the bitcode (`errfinish`, `errcode`, `float_overflow_error_ext`, `int4pl`, ...)
unless the definition is `internal`, where there is bitcode.

A full load that is not inlined to the end (an operator left as a call after
optimization) gives no warning; `check-pj-ir` finds it.

Compile time with the bitcode is reported as `init_ms` of
`plllvm_session_info()` (once per session, with reading, checking and curating
the file) and `link_ms` of `plllvm_code_cache()` (per module, with linking the
curated module), next to `optimize_ms` and `emit_ms`; benchmarks of backend
mode report both.

Code already compiled keeps its `opt_level`; an expression compiled at
another `expr_opt_level` is compiled again. Retired code does not count
against `max_resident_compiles`; code of dropped functions and of each input
collation does. The prefix `plllvm.` is reserved.

## Limits

* Functions only: no procedures, window functions, triggers or set-returning
  functions; no OUT parameters; no composite, domain or pseudo-type results
  other than `void`, and no composite or pseudo-type arguments.
* Replaced code is freed once no call runs it; code of a dropped function
  stays until the session ends.
* A role that may call a function with a `text` argument and create
  temporary objects (`PUBLIC` by default) can fill
  `plllvm.max_resident_compiles` in a long-lived session with new temporary
  collations. `REVOKE EXECUTE ... FROM PUBLIC` on such functions, or
  `REVOKE TEMP`, prevents this.
* Call sites take at most 3 arguments. They cannot call procedures,
  set-returning functions, functions with polymorphic or `"any"` arguments
  or results, or functions returning `record` or a trigger. A callee dropped
  and created again with another result type is an ERROR until the caller
  is replaced.
* Calls through sites are not counted by `track_functions`. The function
  execute hook runs once per user and invalidation, not per query, and an
  fmgr hook's decision (`FmgrHookIsNeeded`, e.g. after `SECURITY LABEL`) is
  taken only when a site is rebuilt.
* SQL: `PERFORM`, `SELECT INTO`, `FOR` over a query, `INSERT`, `UPDATE` and
  `DELETE`; no cursors, no `FOR` over `EXECUTE` or into a record of a named
  type, `MERGE`, other commands or dynamic SQL. "Plain SELECT" is checked
  at the top level only, so a VOLATILE function may run `FOR UPDATE` in a
  subquery (a STABLE one is refused by SPI's read-only check).
* A compiled call locks the tables its `INSERT`, `UPDATE` and `DELETE`
  statements write at its entry, reached or not, and holds the lock to the end
  of the transaction (stock locks at the statement): another session's DDL on
  such a table waits for the caller, and a new deadlock edge is possible. The
  call never waits for the lock: a table that another session holds sends the
  call to PL/pgSQL.
* A function, type or schema changed by another session in the middle of a
  call can make SPI analyse a statement inside the call; what it shows runs
  once before the next call's entry checks it. So does a stale plan of a read,
  and so does a change of a role (membership, BYPASSRLS, the owner of the
  database) that decides which policies apply to a table that is read.
  A child added to a written table after the entry lock is the same, and so
  is a domain CHECK added with NOT VALID, and DDL on a table that the write
  only reads. Relations that the executor opens after planning (the indexes of
  a written table, the tables of its triggers and foreign-key checks) are not
  locked at the entry; a change to them cannot re-analyse the statement. A domain constraint that runs inside an input function
  (`record_in`, `array_in`, `jsonb_populate_record`) is not looked at.
* A statement is declined if any query of its plan, at any level, has a view
  or a relation with the lock of a write that is not that query's own result
  relation (`relation:view`, `relation:rule`): a write through a view, a
  rule's action, a table that a rule made a SELECT. So is a statement that a
  rule turned into nothing (`relation:none`), and a write to a table with row
  level security (`relation:rls`: which policies apply depends on the role,
  which no relation lock protects). The entry locks every relation that the
  statement writes (its result relations), without waiting.
* Arrays: one dimension, no NULL elements, `int4`, `int8` and `float8` only.
* Status and counters are per backend.

## Security

The language is untrusted, as C is: a body can declare and call any symbol
of the server process, so it can do whatever the server's operating system
user can. Only superusers create PL/LLVM functions.

* There is no memory safety. A value used after `plllvm_scratch_reset`, a
  value freed twice, a constant freed or a store out of bounds corrupts or
  crashes the backend, as a bug in a C function does.
* A body must not hand a pointer to its own functions or constants to
  anything that outlives the call (a memory context callback,
  `RegisterXactCallback`, a hook): replaced code is freed, unlike a C
  library, which is never unloaded.
* The added checks do not cover a blocking call (`pause`, `read` of a
  FIFO), a dynamic `alloca` inside a loop (the stack grows unchecked until
  the backend dies with SIGSEGV), a loop in inline assembly, or a
  `sigsetjmp`/`siglongjmp` loop through process symbols.
* The owner of a function may change its `SET search_path`, and with it
  what its call sites resolve to, as core lets an owner alter any function
  of an untrusted language. Keep such functions owned by superusers and
  write call-site signatures schema-qualified.
* SQL statements resolve names under the caller's `search_path`, as in
  PL/pgSQL; only call sites do not. A `SECURITY DEFINER` function should
  have `SET search_path = <its schema>, pg_temp`.
* Call sites and constants record no dependency, as SQL in PL/pgSQL does
  not: dropping a callee does not see its callers, and a dump restores only
  with `check_function_bodies = off`, which pg_dump's output sets.

## Status

v0.1, the PL/LLVM language, is done. v0.2 adds expression JIT for
PL/pgSQL, for integer and float expressions so far. `examples/kernels/` has the benchmark
kernels of the thesis in IR; `nbody` and `revcomp` are compiled from C
(`examples/kernels/src/`). The neword kernel (TPC-C New-Order) is not
ported: it needs `UPDATE` and `INSERT` through SPI, and its checksum does
not depend on these writes, so a port without them would skip the work it
measures.

v0.3 adds `LANGUAGE plpgsql_jit`. It compiles scalar statements and
locals, and runs the other simple expressions of such a function through the
executor. An element of a one-dimensional `int4[]`, `int8[]` or `float8[]`
variable is read and stored in the compiled code; a slice, a constructor and
the other array types are the executor's. `PERFORM`, statements with no
`INTO` and `SELECT INTO` of scalar variables run through SPI on PL/pgSQL's
plan, and so do `INSERT`, `UPDATE` and `DELETE` of a table with no code of its
own; exceptions follow.

## Building and testing

```
make PG_CONFIG=/path/to/pg_config installcheck PLLLVM_PORT=
```

Empty `PLLLVM_PORT` lets `installcheck` use `PGHOST`/`PGPORT`. The tests
need contrib `dblink` installed in the server.

In the thesis workspace the extension is staged instead of installed and
tested on its own cluster (port 5447 by default):

```
make cluster-init                                   # once
make stage cluster-start installcheck doctor cluster-stop
```

`PG_CONFIG` defaults to the workspace's `code/install-jit` build.

| target | does |
|---|---|
| `doctor` | checks pg_config, catalog version, LLVM and the `libLLVM` link against `PG_PIN`, and says which source the backend bitcode was built from |
| `check-host-api` | checks that `docs/host-api.ll` declares the whole host API (part of `installcheck`) |
| `installcheck-discard` | call-site and cache tests under `debug_discard_caches=1` |
| `installcheck-opt` | the kernel tests at `plllvm.opt_level` 0 and 3 |
| `installcheck-ops` | the operator tests (`plllvm_ops`, `expr_ops`, `pj_ops`) at each opt level 0, 2 and 3, with the bitcode and with `plllvm.backend_bc_path = none`; each run ends with `plllvm_ops_state`, which fails if the session did not run the operators it was asked for |
| `check-backend-install PLLLVM_PORT=<port>` | the staged `plllvm_backend.bc` removed (one `WARNING`, or one `LOG` line in a `PLLLVM_BACKEND_BC=none` build) and with a bit of it flipped (one `WARNING`, a correct compile, no crash), and `plllvm_types.bc` with a bit flipped (an `ERROR`, no crash); throwaway cluster only; in `verify` |
| `check-backend-mutation PLLLVM_PORT=<port>` | the bitcode of an `int.c` whose `int4mul` does not check for overflow must fail `plllvm_ops`, `expr_ops` and `pj_ops`, the real one must pass them; throwaway cluster only |
| `installcheck-hazard PLLLVM_PORT=<port>` | tests that crash the server if their fix regresses, among them `pj_hazard` (plans, a function and the options of translation changed under a recursion of compiled calls); throwaway cluster only |
| `installcheck-plpgsql PLLLVM_PORT=<port>` | PostgreSQL's PL/pgSQL tests without plllvm, then with it loaded and `plllvm.expr_jit` off, on, and on with `plllvm.expr_eager`; every output must match the first. `PG_SRC` and `PG_BUILD` are the server's source and build tree (the workspace's `code/` and `code/build-jit`) |
| `installcheck-pj` | the `pj_` tests, written for stock PL/pgSQL's output and run with `LANGUAGE plpgsql_jit` (`PJ_LANG`): the handler off and on, with `plllvm.expr_jit` and `plllvm.expr_eager`, and `pj_guards`, `pj_array` and `pj_stats` under cache flushes |
| `installcheck-pj-once`, `installcheck-pj-opt` | the `pj_` tests whose output comes from plllvm, in one variant, and at the highest opt level |
| `installcheck-pj-fdw` | `pj_sql_fdw`, a foreign table of `postgres_fdw` written by a `plpgsql_jit` function, in the variants of `installcheck-pj`; skipped, with the reason, where contrib is not installed |
| `check-pj-cmodule PLLLVM_PORT=<port>` | `tools/pj_cmodule_pins.sh`: pins that load a C module built on the spot, against `plpgsql` and `plpgsql_jit` (an output function with an effect in a `RAISE`; an object access hook that denies a function at the entry check, a stated difference; a PL/pgSQL plugin that chains or overwrites the slot around the lend of `plpgsql_jit`). Skipped with a printed reason where no module can be built (only macOS and Linux have a recipe) |
| `installcheck-plpgsql-pj PLLLVM_PORT=<port>` | the tests of `installcheck-plpgsql` without plllvm, then with `LANGUAGE plpgsql` changed to `plpgsql_jit` and the handler off and on; the results must match the first, but for the hunks of `tools/plpgsql_pj_allowed.diff` |
| `fuzz-pj PLLLVM_PORT=<port> N=<n> NREC=<m> NELEM=<e> NSQL=<q> SEED=<s>` | `tools/pj_fuzz.py`: `N` generated functions, `NREC` recursive ones, `NELEM` of element reads and stores of arrays and `NSQL` of `PERFORM`, `SELECT INTO` and statements for SPI, `NDML` of statements that write, with DDL between the calls, run as `plpgsql` and as `plpgsql_jit` at opt level 0 and 2, values, SQLSTATEs, messages and CONTEXT compared, with role switches and `REVOKE` inside transactions; the classes of a difference are in the script's docstring; reported by seed with its program in `results-fuzz/`; not part of `verify` |
| `check-oracle PLLLVM_PORT=<port>` | fails unless the server has assertions (`debug_assertions`), without which `plllvm.debug_inject = pj_verify_route` checks nothing; a prerequisite of `installcheck-pj`, `installcheck-pj-once` and `fuzz-pj`, which therefore need a server with assertions, not the perf profile; in `verify` |
| `check-pj-fuzz` | the classes of the fuzzer on two programs of known shape (seed 22:745 stale-privilege, 21:597 frame-mix, 33:129 history: a refused call replaced by an erroring one), a check that a wrong value is not a mix, and 150 programs of element reads and stores at opt level 0 and 2, which must compile without the executor, and deopt; in `verify` |
| `check-pj-ir PLLLVM_PORT=<port>` | `tools/pj_ircheck.py`: the optimized IR of `loop`, `is_prime`, `fib`, `mandelbrot`, `nbody` and `spectralnorm` against the hand-written kernels: no local slot, and in the innermost loop no call but the poll (and, in the array kernels, the slow functions of an element, which are as cold as the poll; so are the error reports of the server's operator functions); in `verify`. The operators must be all those of `BACKEND_OPS` (`plllvm: N/N`), with no call of one and no local slot left; it is skipped in a build without the bitcode. `OPS_PGOPTIONS` reaches `fuzz-pj` and `check-pj-fuzz` |
| `verify PLLLVM_PORT=<port>` | every suite of a PR in order, with the commit and the exit code of each in `results-verify.log` |
| `kernels`, `check-kernels` | compile `examples/kernels/src/*.c` to IR with the install-perf headers; check the committed `.ll` files are current |
| `pgindent` | format the C sources (`docs/style.md`) |

The layout of the sources is in `docs/architecture.md`.

Built and tested with PostgreSQL 20devel (`9510a826e4a`), LLVM 22.1.8: on
macOS 26 arm64 (`make verify`, `PG_PIN`) and on Linux x86-64 (Ubuntu 22.04,
LLVM 22 from apt, `LLVM=/usr/lib/llvm-22`; the suites without `doctor` and
`pgindent`, which are macOS only). The server must be built with LLVM.

## Licence

PostgreSQL Licence, see `LICENSE`; `src/plllvm_pj.c` and `src/plllvm_pj_translate.c` follow PL/pgSQL's call
handler (Portions Copyright PostgreSQL Global Development Group).

The kernels derived from the Computer
Language Benchmarks Game, in `examples/kernels/` and in the tests
(`sql/pj_kernels.sql`, `sql/kernel_*.sql`), are under
`LICENSES/BENCHMARKS-GAME-BSD-3.md`.

## Trademarks

PL/LLVM is an independent PostgreSQL extension. It is not affiliated with,
endorsed by or sponsored by the PostgreSQL Community Association or the LLVM
Foundation. Postgres and PostgreSQL are trademarks of the PostgreSQL
Community Association of Canada. LLVM is a trademark of the LLVM Foundation.
