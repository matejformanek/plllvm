# plllvm architecture

One extension, `plllvm`, with no changes to PostgreSQL: the PL/LLVM
language (v0.1), expression JIT for PL/pgSQL (v0.2) and `LANGUAGE
plpgsql_jit` (v0.3).

## Files

| file | content |
|---|---|
| `src/plllvm.c` | module magic, `_PG_init` (GUCs, abort callbacks), call handler, validator |
| `src/plllvm.h` | internal declarations |
| `src/plllvm_host.h` | what JIT code shares with the server: version floor, layout probes, `plllvm_site`, the inline call protocol, out-of-line host functions; the only header of `plllvm_types.c`, hashed into the `.bc` version |
| `src/plllvm_jit.h` | the LLVM-facing API, the only header shared with C++ |
| `src/plllvm_error.cpp` | fatal-on-OOM sections (copy of core's `llvmjit_error.cpp`) |
| `src/plllvm_types.c` | inline host helpers and the version and layout constants, compiled to `plllvm_types.bc` only |
| `src/plllvm_runtime.c` | out-of-line host functions for errors, memory and arrays; frames; the JIT symbol table |
| `src/plllvm_jit.c` | LLVM session (checks `plllvm_types.bc`, target machine); LLJIT, compile pipeline, symbols, timings |
| `src/plllvm_compile.c` | funccache callbacks, signature and scope checks |
| `src/plllvm_spi.c` | read-only prepared statements: prepare into a slot, SELECT INTO, result checks (`plllvm_spi_*` host functions) |
| `src/plllvm_sites.c` | call sites and constants: resolution, rebuild, EXECUTE checks, invalidation callbacks (`plllvm_rt_site_*` host functions) |
| `src/plllvm_plpgsql.c` | the PL/pgSQL plugin: slot and chaining, `paramCompile` wrapper, trampolines on simple expressions, the Params of compiled code (`param_check`, `param_emit`), the pointers of the plugin struct for `plpgsql_jit`; includes `plpgsql.h` |
| `src/plllvm_pj.c`, `src/plllvm_pj.h` | `LANGUAGE plpgsql_jit`: the call handler, the side entry of each PL/pgSQL function, translation in a subtransaction, guards, the error context, the counters of `plllvm_pj_stats()`; includes `plpgsql.h` |
| `src/plllvm_pj_boxed.c` | `plpgsql_jit`: the expressions the compiler does not do, run by the executor on the translator's copy of the planned tree, and the per-transaction state they use; includes no `plpgsql.h` |
| `src/plllvm_pj_sites.c` | `plpgsql_jit`: the sites, the calls compiled code makes through fmgr and the I/O functions, built per level and transaction; includes no `plpgsql.h` |
| `src/plllvm_pj_rc.c` | `plpgsql_jit`: records and promises, on a stand-in for PL/pgSQL's execution state: its datums, the reads and writes of a record by PL/pgSQL's own functions, the executor's steps for it, the parameters of a statement that name its fields; the entry and the exit of a trigger function; includes `plpgsql.h` |
| `src/plllvm_pj_records.c` | `plpgsql_jit`: the result of a function with OUT parameters or a composite type, the conversion to the declared type at the exit of a call and the tools/pl-drift list of the PostgreSQL functions it takes that from; includes no `plpgsql.h` |
| `src/plllvm_pj_sql.c` | `plpgsql_jit`: the SQL statements of a function, run by SPI on PL/pgSQL's plans: the parameter lists, the execution and its result codes, the checks of a statement's plan; includes `plpgsql.h` |
| `src/plllvm_pj_translate.c` | `plpgsql_jit`: scope of a function, the planned trees of its expressions, the casts to their targets, the IR of a function (statements, loops, labels, positions); includes `plpgsql.h` |
| `src/plllvm_ir.c` | IR text builder: temporaries, blocks, declarations |
| `src/plllvm_expr.c` | planned expression tree to IR: the check (whole tree or nothing) and the emitter; knows neither LLVM nor PL/pgSQL |
| `src/plllvm_exprjit.c` | compiled expressions: key, stored tree and facts, cache, cap, the `ExprStateEvalFunc` wrapper, install |
| `src/plllvm_stats.c` | `plllvm_session_info()`, `plllvm_code_cache()`, `plllvm_call_sites()`, `plllvm_jit_test()`, `plllvm_function_status()`, `plllvm_expr_stats()`, `plllvm_pj_stats()`, `plllvm_pj_status()` |

Only `plllvm_jit.c` and `plllvm_error.cpp` include LLVM headers.

## Terms

* **module**, **compile**: the code of one successful compile
  (`plllvm_jit_module`, in `plllvm_jit.c` wrapped as `JitCode` with its
  resource tracker); one row of `plllvm_code_cache()`. Its `kind` is
  `function` (PL/LLVM) or `expr` (PL/pgSQL expression).
* **program**: a compiled expression in `plllvm_exprjit.c`'s cache: key,
  copy of the tree, facts and module, or no module for a failed build.
* **released** (counted as **retired**): no funccache entry points at the
  module any more; the next compile frees it.
* **refs**: the call sites and constants of one module (`plllvm_refs`).
* **site**: one call site, its FmgrInfo and fcinfo (`plllvm_site`).
* **frame**: the scratch context of a running call (`plllvm_frame`).

## Runtime (v0.1)

* One LLJIT per backend, created with the session, RTDyld object layer with
  reserved allocation, no compile threads. Server symbols resolve through a
  process generator; plllvm's own host functions are hidden from `dlsym` and
  defined as absolute symbols.
* Each compile gets a fresh `LLVMContext`: parse `plllvm_types.bc` (helpers
  become `linkonce_odr`), parse the user IR, check the entry `@f`, the size
  and the user's declarations against the helpers, add the interrupt and
  stack checks its loops and recursions lack (`plllvm.auto_checks`), link,
  rename the entry to
  `plllvm_<oid>_<gen>`, internalise, verify, resolve every declaration,
  optimise, add with its own resource tracker, look up.
* When its funccache entry lets go of a module (the entry is stale and no
  call runs it, or the last call of a forgotten entry ends),
  `plllvm_jit_release()` marks it and releases its call sites. The next
  compile frees it: its statements, its module data and its tracker (as
  llvmjit, `LLVMOrcResourceTrackerRemove`). `plllvm.max_resident_compiles`
  caps the compiles not released. A failed add or lookup removes its tracker
  at once. Why nothing can reach freed code: `src/plllvm_jit.c`, note 4.
* Every LLVM call runs inside a fatal-on-OOM section that never raises an
  ERROR; failures are returned and raised after leaving it. JIT-compiled code
  never runs inside a section.

## Language

* V1 entry `define i64 @f(ptr %fcinfo)`; the IR declares the host helpers it
  uses (`docs/host-api.ll`).
* Calls: a declared global named by `regprocedure` text is a call site, one
  named `'literal'::type` a constant. After verify, `build()` leaves its
  section and resolves them with PostgreSQL's own errors, under the
  function's `SET search_path` or `pg_catalog, <schema>, pg_temp`. A site
  global becomes the address of its record (FmgrInfo and fcinfo), each
  `plllvm_const` call the constant's Datum.
* A site follows its name, as a cached plan does: PROCOID and NAMESPACEOID
  invalidations make it rebuild, which resolves the signature again; role
  and database invalidations repeat the EXECUTE check. The executor's protocol is inline; recursion
  through a busy site gets a fresh FmgrInfo. Sites are released with their
  code.
* Memory: a body that declares a call, text or memory helper runs in a
  scratch context under the caller's context. Values kept with
  `plllvm_keep` live in the caller's context, as PL/pgSQL's datums.
* Handler order: take the caller's context; compile; SPI connect (a body
  that declares a `plllvm_spi_` function); push the frame; pin; run; copy
  a by-reference result out; pop; unpin; SPI finish. After an ERROR the
  abort pops the SPI level, as for PL/pgSQL.
* SQL: a statement is prepared on first use into a slot of the module and
  kept (`SPI_keepplan`) on the module's list, freed with the code. It runs
  read-only unless the function is VOLATILE; the result types are checked
  at every execution, as a saved plan may be replanned. Columns go to the
  caller's context.
* Arrays: `arg`, `new` and `copy` check the shape (flat, one dimension, no
  NULLs) once; the inline accessors check the element type and the
  subscript.
* The handler goes through core's funccache (`cached_function_compile`) and
  pins the entry during the call.
* The validator checks access, signature and scope, and (with
  `check_function_bodies`) parses, links and verifies the body without code
  generation.
* Out of scope for v0.1: other SQL than SELECT INTO, multi-dimensional
  arrays, sets, OUT parameters, records, polymorphic types,
  triggers, procedures, `DO`, trusted mode.

## PL/pgSQL plugin (v0.2)

* `_PG_init` looks up the `PLpgSQL_plugin` rendezvous slot, and takes it if
  `plllvm.expr_jit` was already on before the load. Otherwise the slot is
  taken, once and for the session, when `plllvm.expr_jit` is first set on (an
  assign hook). The previous occupant is kept; its `func_beg`, `func_end`,
  `stmt_beg` and `stmt_end` are forwarded only if it has them; before its
  `func_setup` it gets PL/pgSQL's helper pointers, which PL/pgSQL writes into
  the slot owner's struct only.
* `plpgsql_jit` needs those helper pointers and PL/pgSQL's `paramCompile`
  once. `load_plpgsql()` borrows an empty slot (`plllvm_plpgsql_borrow()`),
  and the first `func_setup` that comes through it gives the slot back after
  it has stored both. No take happens, so a backend that never turns
  `plllvm.expr_jit` on has no plugin in the slot after its first call. The
  helpers are addresses of static functions and `paramCompile` is always
  `plpgsql_param_compile`, so compiled code reads them from our struct while
  the slot is empty, but only after a `func_setup` has taught us: until then an
  empty slot counts as foreign (a plugin that took the slot first and left it
  would otherwise let compiled code read helpers that are not there). A slot
  with a plugin in it is not borrowed, and
  `plllvm_plpgsql_foreign_plugin()` reads it at each call: such a plugin
  is the reason the function is left to PL/pgSQL. The take by expression JIT
  ends a lend; the give-back is skipped when a plugin that chained us owns
  the slot.
* `func_setup` (with `plllvm.expr_jit` on, not in a parallel worker)
  replaces `paramLI->paramCompile` with a wrapper. The wrapper runs inside
  `ExecInitExprWithParams()`; on the ExprState of a simple expression
  (`parent == NULL`, `expr == expr_simple_expr`) it puts a trampoline on
  the first `PARAM_CALLBACK` step.
* The trampoline re-arms itself at the first evaluation and fires at the
  second, after restoring the original paramfunc. `plllvm.expr_eager`
  fires at the first. A fired trampoline checks `plllvm.expr_jit` again
  and that `evalfunc` is still the interpreter's, then hands the ExprState
  to `plllvm_exprjit_install()`.
* `plpgsql_param_eval_var` is learnt as the paramfunc of a non-varlena
  variable; a second value turns the plugin off (`declined:paramfunc`).

## Expression JIT (v0.2)

* The tree compiled is `state->expr`, the planned tree, not the steps.
  `plllvm_expr_check()` walks it once (at most 64 nodes, every node
  supported, a native operator only where no fmgr hook wants the
  function) and produces the key and, through `param_check`, the facts:
  per Param its type, datum kind and length. A Param is taken only if it
  is a PL/pgSQL variable passed by value (`int4`, `int8`, `float8`,
  `bool`).
* Cache: a hash of the key (opt level, eager flag, tags with their kind
  and arity, functions, types) leads to the programs with that key; one
  is taken when its tree is `equal()` to the ExprState's and its facts
  match. Otherwise the tree is compiled, and a failed build is kept too,
  so it is not tried again.
  Programs are never freed; `plllvm.expr_max_programs` caps them and
  beyond it expressions stay interpreted. Stack too deep, an unsupported
  tree or a failed build leave the expression interpreted; only the
  session setup may raise an ERROR.
* Code: `define i64 @f(ptr %state, ptr %econtext, ptr %isnull)`, an
  `ExprStateEvalFunc` set as `state->evalfunc`. It reads a variable as
  `plpgsql_param_eval_var()` does, through `econtext`, the paramLI's
  `paramFetchArg` (the estate) and `datums[paramid - 1]`, with offsets of
  this library's compile of `plpgsql.h`. Operators are the
  helpers of `plllvm_types.bc`, which call the server's own functions (below); the result is boxed as a
  Datum (an `int4` sign extended), 0 when NULL. `AND`, `OR`, `CASE` and
  `COALESCE` branch to a block that joins the results with phis, so an
  argument the interpreter skips is not evaluated; a `select` would
  evaluate it, and it may raise an error.
* `plllvm_jit_compile_expr()` is the PL/LLVM compile with the other entry
  type, no call sites and no interrupt checks (an expression has no
  loops). Expression modules do not count in `plllvm_session_info()` or
  `plllvm.max_resident_compiles`.

## LANGUAGE plpgsql_jit (v0.3)

* `plllvm--0.3.sql` creates the language with `plpgsql_jit_call_handler`
  (`plllvm_pj_call_handler`) and, as inline handler and validator, two
  `pg_proc` rows that point into `$libdir/plpgsql`
  (`plpgsql_inline_handler`, `plpgsql_validator`). Not `TRUSTED`.
* The handler looks up `plpgsql_compile` and `plpgsql_call_handler` in the
  plpgsql library at its first call. It compiles with `plpgsql_compile()`
  (no SPI connection needed, `pl_comp.c` has no `SPI_` call), keeps a side
  entry per `PLpgSQL_function` in its own hash table, and calls
  `plpgsql_call_handler()` with the same `fcinfo`; `fn_extra` stays
  PL/pgSQL's.
* An entry is stale when its function's `fn_cxt` has gone: a reset callback
  sets the flag, and the next lookup of the same pointer (funccache reuses a
  struct in place) starts a new entry.
* A declined function has a route: a record in an inline hash table
  (simplehash) keyed by function, input collation and trigger (hashed by one
  multiply and a fold of its high bits into the low ones), which lets the
  handler send the call to `plpgsql_call_handler()` without our own
  `plpgsql_compile()` and its `pg_proc` lookup. The route of the last hit is
  also kept as a copy (simplehash moves its elements, so not as a pointer),
  and a call of the same key finds it without hashing; the copy is dropped by
  `route_fill()` and ignored once the stamp below moves. Where the optimiser
  makes the call a tail call it is a branch (checked in the -O2 objdump). A hit reads
  the route and the entry's `func` and `calls`, which sit side by side, and
  nothing of the struct. A route is
  stamped with a counter that every `PROCOID` invalidation bumps, and is
  ignored when the stamp differs. One made after an invalidation, before
  PL/pgSQL has read `pg_proc` again, may name a struct that PL/pgSQL rebuilds
  in the call itself: the call is PL/pgSQL's either way, and the entry goes
  stale. A call takes a route only when it runs the struct the route was made
  for: `fn_extra` is that struct; or `fn_extra` is NULL, the route was made
  from a call with none too, and the struct still shows a funccache key. The
  counter moves whenever an entry is built or its function goes, which is
  also when funccache rebuilds a function in place that may run a compiled
  frame. `route_fill()` makes a route only for an entry that is declined with
  no compiled frame running; the hit does not test that again, and an
  assertion build does (and the oracle checks it in full).
  Where funccache has a struct per argument types (polymorphic functions,
  RECORD arguments) only the first of the two applies, so a call site that
  keeps its `fn_extra` is routed and a fresh one is not.
  `plllvm_pj_stats().routed` counts the calls that took a route. On such a
  call the handler writes only that counter and the entry's `calls`;
  `plllvm_pj_read_counters()` adds the routed calls to `calls`,
  `interpreted_calls` and `declines`.
* The handler asks in this order: `plllvm.plpgsql_jit`, the route, a foreign
  plugin. Off sends the call to PL/pgSQL before any entry is looked at. A
  foreign plugin does so only for a call that takes no route: a routed one
  goes to `plpgsql_call_handler()` either way, where the plugin's callbacks
  run, and counts as `routed`, not `plugin_fallbacks`. It does so only while
  its route is current: an entry built (a new function, CREATE OR REPLACE)
  makes every older route stale, and under a plugin no new one is made, so
  those calls count as `plugin_fallbacks`. In both cases, if a
  compiled frame runs in the backend, the entry is identified, and the
  expressions its frames are running are marked busy, as for any call from
  inside them.
* The first call of a function is PL/pgSQL's, which plans what it runs. A
  function that its parse tree puts out of scope is declined at that call,
  with the reason: the call counts as a decline, and `last_path` is
  `declined:<reason>`, not `interpreted:first call`. This does not wait for
  the conditions of a translation (no running frame, no parallel mode). For
  another function, the second call reads the planned trees
  (`expr_simple_expr`) of the expressions the run can reach and translates it
  if it is in scope; one out of scope is declined with the reason. A declined
  function stays in PL/pgSQL until its entry is stale. The translation runs
  in a subtransaction with no frame of the function on the stack: an ERROR
  declines the function, a cancel is raised again.
* The code is `i64 (fcinfo, ctx)` with a slot (Datum and null flag) per
  variable. Before each step that can raise it stores an index of a position
  table in `ctx`, from which the handler writes the error context of
  `plpgsql_exec_error_callback`. A value is converted to the result type by
  the cast tree PL/pgSQL would build, cached per pair of types and typmods,
  but only by a cast that cannot raise: widening int4 to int8 or float8, int8
  to float8, int4 or int8 to numeric, name to text, or a relabeling through a
  pinned `pg_cast` row; or, for a constant, a
  conversion of built-in immutable functions that runs when the function is
  translated (an error there declines the function). The one that can raise
  is `numeric(numeric,int4)` of a `numeric(p,s)` target, from a numeric, int4
  or int8. The code stores the position of the statement or variable before
  it, naming no expression: PL/pgSQL fails in its cast after the expression is
  done, and leaves that expression idle. Any other cast declines (`cast`), so
  the cast of a default or a RETURN that fails is PL/pgSQL's own.
  The coercion of `:=` to `varchar(n)` or `numeric(p,s)` is a function in the
  assignment's own expression: it runs as a callee and raises from compiled
  code with PL/pgSQL's SQLSTATE and CONTEXT, and a caught error marks the
  expression as any. A domain
  is never a target: a variable of a domain type declines the function.
* A variable of a built-in base type passed by reference, or an array of one
  (not composite, domain or `refcursor`), has a slot of three parts: the
  Datum, a null flag and a flag that the copy is ours. An argument is the caller's:
  the flag is false and it is never freed. An assignment copies the value
  into the datum context of the activation level (`datum_cxt`, under the
  level's context, reset when a call first uses the level), then frees the
  old copy if it is ours (`plllvm_pj_assign()`). What the evaluation allocated
  is reset only after that, as the value lives in it. A block frees its
  variables at entry and starts them NULL. A bare constant or variable is
  moved without the executor, and a constant cast to such a type is folded
  at translation and copied at the store. An ERROR deletes the level.
* An array is such a variable that is always kept in expanded form: the
  assignment (`plllvm_pj_assign_array()`) reparents an expanded object the
  executor returned and expands anything else, and an argument is expanded
  once at entry, as PL/pgSQL does, so that a compressed or external one is not
  detoasted at every subscript. The datum context is released when the call
  ends, after the result is copied out, and goes with the level on an ERROR.
* The read `a[i]` and the store `a[i] := e` of a variable of type `int4[]`,
  `int8[]` or `float8[]`, with one subscript, are compiled when the store is
  the whole expression of an assignment to that variable (the parameter is
  the assignment target, as the in-place rule has it).
  * The order is the interpreter's: a NULL array reads NULL without the
    subscript being evaluated, and a store checks its subscript, which must
    not be NULL (22004), before it computes the value.
  * The inline helpers of `plllvm_types.c` read and write an expanded
    one-dimensional array that has its Datums: bounds from the lower bound,
    the null bitmap, and for a store in range the four changes of
    `array_set_element_expanded()` (`fvalue` and `flat_size` cleared, the
    Datum set, the null flag cleared).
  * Any other array goes to `plllvm_pj_elem_get_slow()` or
    `plllvm_pj_elem_set_slow()`, which call `array_get_element()` and
    `array_set_element()`, and are counted in `elem_slow` of
    `plllvm_pj_stats()`: an array just expanded has no Datums until the first
    access makes them; a NULL array, an empty one, a two-dimensional one, a
    NULL value and a subscript past either end are always slow.
  * A NULL array that is stored into is replaced by an empty one and expanded
    into the datum context, and the flat arrays of that are reset at once.
  * The null flag of a read goes to one slot of the function (`%en`), which
    the inlined helper is the only user of; the slow function returns its
    answer by value, so that no pointer escapes.
  * The result of a store is the slot's own array, and the code keeps it
    without `plllvm_pj_assign_array()`, then runs the reset that a call in
    the value left.
* Any other expression that reads or writes an array stays with the executor,
  which is given the variable read-only: a slice, a second subscript, a
  constructor, an array function, a call or a conversion that is given the
  array, an element of another array type. The one Param that is passed
  read/write is that of the assignment target that the in-place rule of
  PL/pgSQL allows to be modified: the top-level function has a support
  function for `SupportRequestModifyInPlace` (a subscripted assignment,
  `array_append`). It is passed read/write through a twin of the parameter,
  with an id after the datums, which exists in the harvest's copy of the tree
  only; the slot keeps the array. The twin is made for every expression that
  is compiled or goes to the executor, as `pj_codegen = boxed` runs the same
  tree through the executor and would copy the array at every store otherwise;
  the code of a compiled store reads the datum of the twin's id. The rule that
  hands the object to any function that holds the only reference is not
  applied: a callee that takes it frees it, and the slot would hold a freed
  array.
* A variant whose only array work is compiled is restartable, as one with no
  array: its arguments are copies, a store lands in the arrays of the
  activation, which the handler gives up before it starts the interpreter
  again, and the code of an element runs no function of the user and never
  sets `evaluated`. One with an expression of the executor, or a call, has no
  deopt point. A deopt point is a whole expression, so none falls inside a
  store.
* A constant text assigned to an array of `bool`, `int2`, `int4`, `int8`,
  `float4`, `float8`, `numeric` or `text` (these eight only) is converted by
  `array_in` when the function is translated, if the cast is the I/O
  conversion (the input of other types reads a setting, a date's DateStyle);
  an error there declines the function. An array of a type of the user and a
  domain over an array decline the function, and so does an implicit
  conversion of an array in a DECLARE default or a RETURN; at an assignment
  the conversion is part of its expression and compiles. `int2vector` and
  `oidvector` from a constant text decline as `cast`.
* RAISE without `USING` is a few calls of the host: one starts the message in
  a context of the activation level, then for each `%` the code evaluates the
  parameter, prints it with the output function of its type
  (`plllvm_pj_raise_param()`) and releases what the evaluation allocated,
  as `exec_stmt_raise()` does, and the last call sends the message. The
  message is built whether or not the level would be sent, so a parameter is
  evaluated, and can fail, at any level. While the parameters run, the
  position is the expression's, so an error marks it as PL/pgSQL does; the
  conversion and the message are positioned at the statement, as nothing is
  marked by then. The condition name is turned into a SQLSTATE at
  translation, by PL/pgSQL's own function. A RAISE at ERROR, and one with
  nothing to raise (outside a handler, which these functions have none), end
  the function; one below ERROR has sent a message, so like a site it leaves
  no deopt point to a variant that has an expression unplanned, and the
  function waits.
* A simple CASE keeps its selector in a variable of the function, which
  PL/pgSQL declares `int4` and retypes to the type of the value when it
  runs. The harvest keeps a copy of that variable with the type of the
  selector's plan, built by PL/pgSQL's own function, and every reader of a
  datum (slots, parameters of the executor, entry stores, the assignment of
  a value passed by reference) goes through it, so the WHENs, which carry a
  Param of that type, are read right. A selector of a domain, an array or a
  type we keep in no slot declines the function, and so does a statement
  that names the variable outside its WHENs. A WHEN counts as not planned
  while its selector is not. The variable is NULL again before an arm runs
  and before the ELSE. A CASE without an ELSE that matches nothing raises
  from the statement, which names no expression, so the call after it is
  not sent to PL/pgSQL.
* `SELECT` *expression* `INTO` a variable is the one SQL statement that
  PL/pgSQL runs without SPI, when its query is a simple expression and the
  target is one variable (`exec_stmt_execsql`). It is an assignment whose
  value converts to the type of the target as a DECLARE default does, and
  sets FOUND. Whether the query is simple is for its plan to say: one that
  is not (a `FROM`, an aggregate, a set-returning function, or an error at
  plan time) declines the function as `not simple`, once it has been
  planned. The context lines are PL/pgSQL's: while the expression runs, and
  while its executor state is built, the query is part of the context
  (`SQL statement "..."`, from the position of the expression and of the
  build); the conversion, the NOT NULL check and the copy come after
  PL/pgSQL has left the query, so they are positioned at the statement.
* OUT parameters and composite results. One OUT parameter is a variable like
  any other and the function returns its type, as PL/pgSQL does: nothing new.
  Several OUT parameters are a row, formed at the RETURN from their slots over
  a copy of the descriptor that the harvest keeps (blessed on first use; PL/pgSQL
  blesses its own, and descriptors that agree get one typmod). A RETURN of a
  row expression, a call or a cast to the row type is evaluated by the executor
  with no conversion to the declared type of the function. Either value then
  goes through `plllvm_pj_ret_tuple()`, the end of `plpgsql_exec_function()`: a
  type that is not the declared one is converted by position (dropped columns,
  RECORD against a named type, the column list of the caller, `get_call_result_type()`
  at every call), and a RECORD descriptor gets its typmod, as
  `SPI_returntuple()` does. `get_call_result_type()` has assigned one by then
  for OUT parameters (`funcapi.c:471`) and for the `expectedDesc` of a caller
  (`funcapi.c:521-525`, blessed by `nodeFunctionscan.c:386`), so only a caller
  of a third kind reaches the step; it is kept as the copy of stock's. It is
  written again because those functions are `static` and a call that returns
  a row must not need an SPI connection; `tools/pl-drift` fails when a body it follows changes. What it makes lives in
  the datum context of the level, which the handler resets after it has copied
  the result. A conversion that fails is raised at the exit of the function,
  which PL/pgSQL names with the context "while casting return value to
  function's return type" and no expression, so no expression is marked and
  the next call is not sent to PL/pgSQL. A value that is no row, or a result
  that is a domain over a composite type (its CHECK is user code, which a
  helper must not run), is declined. A RETURN of a `record` variable or OUT
  parameter goes the same way. Not in scope: a composite OUT parameter, or a
  record of a named type.
* `PERFORM`, a statement with no `INTO` and a `SELECT INTO` that PL/pgSQL does
  not evaluate as an expression are run by SPI from compiled
  code, on `expr->plan`, the plan the interpreter prepared. PL/pgSQL's
  statement runners are `static` and its plugin hooks only observe, so the
  code does what `exec_stmt_perform()` and `exec_stmt_execsql()` do around
  `SPI_execute_plan_with_paramlist()` (`plllvm_pj_sql.c`). It never prepares a
  plan and never writes a `PLpgSQL_expr`, so a call of either path counts
  towards the same five custom plans of the plan source.
  * A statement is harvested when its plan exists and is valid. A function
    whose only unplanned statement is in a branch no call took waits, as one
    with a call does, since a statement that has run cannot run twice.
  * The parameter list is NULL exactly when `expr->paramnos` is empty
    (`setup_param_list()`: a list makes the planner build custom plans), and
    otherwise holds the variables of `paramnos` and "no such parameter" in
    every other slot, without hooks, which a parallel worker needs. Compiled
    code stores the variables into it as it does for the executor. Only the
    list of a statement that names a field of a record has hooks (see Records
    below), and its fetch hook is called to serialize it too.
  * An analysis of the statement inside the call runs the parser hooks of
    PL/pgSQL, which read `func->cur_estate`, and compiled code has none. A
    stand-in estate of the activation level (see Records below) takes its
    place while SPI runs, and `PG_FINALLY` puts back what `func->cur_estate`
    held before: an interpreted frame of the same function, below, may analyse
    a statement again after a caught error.
  * SPI is connected, atomically, by the first statement of a call and
    finished by `run()` after the result is copied out. FOUND takes the answer
    of the command code as PL/pgSQL gives it; a SELECT with no `INTO` raises
    its 42601 with PL/pgSQL's HINT; PERFORM has its two messages. The tuples
    are freed after each statement.
  * `SELECT INTO` of scalar variables, one or several, `STRICT` or not, is
    `exec_stmt_execsql()` after the call: two rows are asked for when the
    statement is `STRICT` or `plpgsql.extra_errors` or `extra_warnings` has
    `too_many_rows`, else one; no row or two rows under `STRICT` raise P0002
    and P0003 with PL/pgSQL's HINT; and the first row goes to the variables as
    `exec_move_row()` moves it into a row: dropped columns are skipped, a
    target with no column gets NULL, `strict_multi_assignment` finds the
    columns that are too few or too many, and a NOT NULL variable raises 22004.
    FOUND is stored before the targets, as there. The extra checks are read
    from the two settings once per call, at the first `INTO`, where PL/pgSQL
    reads them at each statement; they change in a call only through
    `set_config()`, which is not admitted, or through a function that is not
    what it says it is. A query into one variable that PL/pgSQL runs as an
    expression is still the expression of the previous bullets; one whose plan
    says it is not an expression is the statement of this one, decided from
    its plan at each translation.
  * The value of a column goes to its variable without a cast, so the code is
    admitted only if each column has the type of its variable (and its typmod,
    unless the variable has none); a cast that PL/pgSQL would run declines the
    function (`cast`), as does `#print_strict_params on`, whose DETAIL is not
    ported. A target takes a NULL for no row or a missing column without a
    cast; PL/pgSQL calls the input function of its type for it (a function
    that is not strict must return NULL for a NULL, but may have an effect),
    so the function is declined unless that input function is strict. A column whose type changed after the
    statement was admitted is still converted, by the cast PL/pgSQL would
    use (`plllvm_pj_convert()`); the plan is then no longer what it was
    admitted as (`sql_stale`), and the next call translates again, and is
    declined if the cast is no longer none. Where PL/pgSQL marks the cast
    state of the variable after a failure of that conversion, we do not. The
    conversion raises "no cast from type" for a column of type `unknown` or
    `record`, where PL/pgSQL falls back to an I/O coercion; no such column can
    appear after admission (a table has none, and a result column of those
    types has no variable of its type to be admitted for), so this is stated
    and not pinned.
  * `FOR` over a query with scalar targets (a list of variables, or one) runs
    on a portal that the code opens as `exec_run_select()` does, on
    `expr->plan` with the same parameter list as any statement, and takes the
    rows as `exec_for_query()` does: a batch of 10, then of 50 (a compiled call
    is atomic, so there is no other way), so that a query that raises does so
    after the same number of iterations as in PL/pgSQL. The batch is the
    helper's own (`PjPortalState` in the slot); `SPI_tuptable` is not read
    after a fetch, since a statement of the body replaces it. The row goes to
    the targets as for an `INTO` (`sql_move_row()`), with none of its
    cardinality checks, and with the NULLs of `exec_move_row()` and its NOT NULL
    check for no row. The portal is pinned while the loop runs and closed by
    every way out of it: the end, `EXIT`, a `CONTINUE` of a loop outside, and
    `RETURN` (after its value), innermost first, and FOUND is set before the
    close. An error leaves the portal to the abort, as in PL/pgSQL; a call
    that returns with one open raises an internal error. A plan that is stale
    at the entry is run, as for any read, and a column whose type changed is
    converted per row. A query that writes (`fors:writes`), `FOR` over
    `EXECUTE` or a cursor, and a record of a named type as the target
    (`fors:target`) are declined.
  * Records. A variable or OUT parameter declared `record` may be the target of
    a `FOR` over a query, and its fields and the whole of it may be read. It is
    PL/pgSQL's record, not one of ours: each activation level has a stand-in
    for `PLpgSQL_execstate` (`plllvm_pj_rc.c`), built on first use in a
    transaction, with copies of the variables and records
    (`copy_plpgsql_datums()`; the function's own datums are never handed out)
    and the fields PL/pgSQL reads on these paths (`func`, `ndatums`, `datums`,
    `datum_context`, `atomic`, `trigdata`, `evtrigdata`); under assertions
    every other byte is poison. The record is the expanded record of its copy.
    A row fills it as `exec_for_query()` does, reusing the expanded record while
    its descriptor is the one made for the row before, a query with no rows
    leaves a row of NULLs, and the start of its block sets it to NULL through
    `exec_assign_value()`. It is read through the `eval_datum` pointer of the
    plugin struct, so 55000, 42703 and the cache of a field's place are stock's:
    by a helper at the field's place in a native tree (with the type check of
    `plpgsql_param_eval_recfield()`), and for a bare record or field. In a tree
    for the executor, its parameters get PL/pgSQL's own steps
    (`plpgsql_param_compile()`, with the stand-in in `paramFetchArg`).
    `plllvm_pj_standin_datum()` says which datums the stand-in keeps. A field
    may be a parameter of any statement for SPI, the whole record of none. The
    parameter list of such a statement gets two hooks
    (`plllvm_pj_list_hook()`): for the field, `paramFetch` calls
    `plpgsql_param_fetch()` and `paramCompile` calls `plpgsql_param_compile()`,
    both on the stand-in; for a variable they take the parameter that the code
    has put into the list. So SPI reads a field when it does for PL/pgSQL: the
    planner of a custom plan passes over a field that the record lacks, the
    executor or the open of a loop raises, a statement that reads no row does
    not, and one that SPI analyses again takes the field's new type. A
    statement that names no field has a list without hooks. The list of a
    level, which trees for the executor read, gets only `paramCompile`, and
    only in a function with a record.
  * Trigger functions. A function that returns `trigger` (not an event
    trigger) is compiled, for BEFORE, AFTER and INSTEAD OF, row and
    statement, INSERT, UPDATE, DELETE and TRUNCATE triggers, partitions and
    constraint triggers included. The code starts with the entry of
    `plpgsql_exec_trigger()` written again over the stand-in
    (`plllvm_pj_trig_enter()`): NEW and OLD are built as PL/pgSQL builds them
    (both, so that a reference to the one the event lacks reads NULL), set
    from the tuples of the event without a copy, the generated columns of a
    BEFORE UPDATE NEW read NULL, and `trigdata` is set at every call. The
    promises (TG_OP, TG_NAME, TG_ARGV, ...) are datums of the stand-in too
    (`plllvm_pj_standin_datum()`): PL/pgSQL fills one when it is first read, by
    its own functions, and the end of the call gives the copies back as the
    function has them. The exit (`plllvm_pj_trig_ret()`) is the exit of
    `plpgsql_exec_trigger()`: a NULL, or the result of a statement trigger,
    is no tuple; the row that came in as NEW or OLD is returned as it is;
    another row is formed and converted in the memory of the level
    (42804 "during function exit" for a structure that does not match) and
    the handler copies it. The null flag is an argument, since the flag of
    the context is that of the last evaluation. The end of the body raises
    2F005 with the trigger's text. A trigger with a transition table is the
    interpreter's (`trigger:transition table` at the first call, and at every
    entry `interpreted:transition table`, since CREATE OR REPLACE TRIGGER
    keeps the function); a trigger declined for REFERENCING stays declined
    after OR REPLACE drops the clause, until the function is replaced. A
    statement that writes declines (`trigger:dml`).
    The funccache key has the trigger, so a partitioned table has one entry,
    and one translation, for each partition.
  * A variant of a trigger function is made for an event: the timing, the
    level and the operation (`PjVariant.event`). TG_OP, TG_WHEN and TG_LEVEL
    are constants of it, and an IF, ELSIF or searched CASE arm whose
    condition they decide (text comparisons and the logic of them, nothing
    else: it cannot raise) is not emitted if it does not run, nor is it
    waited for when its expressions are not planned. An AND or OR with other
    arguments is decided too, by a leading run of decided ones that ends its
    evaluation (`TG_OP = 'UPDATE' AND ...` for an INSERT). Such a function
    does not wait for the arms of the events it is not fired by. The values
    are asked of PL/pgSQL once for each event of an entry (`entry_fold()`).
  * An assignment to a field of a record declared `record` (`NEW.f := e`, a
    field of the record of a `FOR` loop) is compiled: the value is cast to
    the type of the field by `plllvm_pj_rec_setfield()` (domain checks
    included, since the cast is the one PL/pgSQL builds) and stored by
    `exec_assign_value()`, whose copy of it makes the value the record's own.
    A cast that may run a user's code (a domain, a cast or type input of a
    user's, after a column changed its type) is not run by code that may still
    deopt: the helper gives the call back before it, and the entry is
    translated from then on without restarts (`PjCtx.no_restart`).
    A record of a named type and a system column decline.
  * Not in scope: an assignment to a record as a whole, `SELECT INTO` a
    record, record arguments, a record with a default and a record as the result
    of a scalar function (all `datum:record`).
  * A function whose tables are truncated and analysed before every call (a
    benchmark's reset) finds the plans of its statements stale at each call
    start, so no translation could see them valid. A call that finds only SQL
    statements stale, or unplanned, is translated after the interpreter has
    run it, which plans them again as it goes (`fall_back_retry()`; the flag
    is read before the call, since a nested call of the function overwrites
    it); the next call runs compiled. A stale plan of a read is run: SPI
    analyses it again inside the call, unless the statement reads a view, when
    the entry check misses, and a function with a reset before every call then
    alternates translations with guard misses until it is declined as
    thrashing (about eight translations). A stale plan of a write is never
    run: that call goes to the interpreter (`interpreted:stale plan`, no
    translation, not counted towards thrashing), which plans it, and the next
    entry walks the new plan. A table that is truncated or analysed between
    rounds of calls (autovacuum included) therefore costs the interpreter one
    call per round and no LLVM work; a reset before every call, with none
    between, never runs compiled and is not declined (`psd_reset1`). A write
    in a branch that no call takes keeps a stale plan, so every call goes to
    the interpreter for the price of the guard. A statement in a branch that
    no call takes between two resets stays unplanned and keeps the function
    waiting; each of its calls then pays two walks of the function for the
    classification plus `plpgsql_compile()`.
  * Admission: every query of the plan, rewritten, is a SELECT, INSERT, UPDATE
    or DELETE (a data-modifying CTE is a query of its own, so the rule below
    applies to its result relation too; MERGE and every other command are
    PL/pgSQL's), calls no VOLATILE function but the built-in ones that change
    no input of a plan (`nextval`, `random`, the clocks, `pg_sleep`; not
    `set_config`), and the function is not `#variable_conflict use_column`,
    under which a new analysis could bind a name to a variable the list does
    not have. The trigger, rule and constraint code of a table that is written
    is code no walk of the query shows, so a table that is written must be a
    plain table with no trigger of a user, no rule, no foreign-key action that
    changes rows (cascade, SET NULL, SET DEFAULT), no children, no CHECK
    constraint of the table, or domain constraint that the query shows (a
    coercion to a domain, also inside a table's CHECK), that calls a VOLATILE
    function, and not a partition root or a foreign table (reasons
    `relation:trigger`, `rule`, `cascade`, `inheritance`, `partitioned`,
    `foreign table`, `check`, `kind`, `view`, `none`, `rls`). A domain
    constraint that runs inside an input function (`record_in`, `array_in`,
    `domain_in`, `jsonb_populate_record`) is a stated gap: those functions are
    STABLE, so the walk admits them. `pg_class` keeps `relhasrules` until a
    VACUUM and `relhassubclass` until an ANALYZE, so a table whose last rule
    or child was dropped is still declined until then. The checks of a foreign
    key (the insert side, NO ACTION and RESTRICT) and of a deferrable unique
    constraint are internal code that changes no row, so they pass. In every
    query of the plan, at every level (subqueries, CTEs, sublinks, SELECTs as
    well as commands), a relation, or a view in a subquery, that has the lock
    of a write and is not that query's own result relation is declined:
    `relation:view` for a view, `relation:rule` for the rest. A write whose
    plan depends on row level security is declined as `relation:rls`, at the
    harvest and at every entry. A write through a view leaves the view among
    the relations of the rewritten query with the lock of a write; a rule's
    action copies the original relations into its query or into the SELECT of
    an INSERT ... SELECT; the table of a command that a rule made a SELECT
    keeps it. None of them is a result relation, so no check looked at them,
    and SPI would lock them inside the call, where what other sessions
    committed is delivered. (The pseudo relation `excluded` of ON CONFLICT is
    its target again and does not count.) A statement that a rule turned into
    nothing has no result relation and is declined as `relation:none`; the
    walk fails at every entry for a command whose list has no result relation.
    A view whose INSTEAD OF trigger takes the write is declined as
    `relation:kind`. The walk reads the catalogs under the lock of the entry
    check (below). It is made at every entry, so a table with foreign-key
    triggers pays a scan of `pg_trigger` per call; the cost is small beside
    the planning of the statement it precedes (unmeasured, T1). For a write,
    `sql_check_volatile()` reads every CHECK of the table with `stringToNode`
    and scans `pg_constraint` once more for each coercion to a domain, at
    every entry, reached statement or not; a per-plan cache of the verdict,
    keyed on the lock-protected relcache state, is not cheap enough to do
    here, so it stays a cost. A command with INTO has a row limit of two, as
    in PL/pgSQL, whose error for a second row is P0003.
  * Entry check of a statement that writes: lock, then look. The check runs at
    the entry of the call because a statement has no deopt point, so only
    there can a miss still send the call to the interpreter. For each
    statement that writes, in this order: (1) a stale plan is a miss,
    `interpreted:stale plan`; (2) every relation of the plan with the lock of
    a write, in any query at any level, is locked without waiting
    (`ConditionalLockRelationOid`, in the mode of the entry, which is the mode
    SPI takes), and one that another session holds is a miss,
    `interpreted:lock` (the call never waits; the interpreter waits, if it
    reaches the statement, as stock does); this covers every relation that
    ScanQueryForLocks would lock with a write mode (it locks the entries of
    the rtable of every query, of its subqueries, CTEs and sublinks, in the
    mode of the entry), so none is locked first inside the call; (3) the plan
    is looked at again, since the lock delivered what other sessions
    committed, and a plan made stale by it is a miss, `interpreted:stale
    plan`; (4) `search_path`, role and `row_security` that the rewrite depends
    on, and `paramnos`, are compared; (5) the plan is walked. Triggers, FK
    actions, defaults, generated columns, CHECK and NOT NULL, rules, policies
    and the constraints of columns are changed by DDL whose lock conflicts
    with the RowExclusiveLock taken in (2), so what the walk reads stays true
    until the transaction ends, and what another session has not committed
    waits for it. Two kinds of change are not held back: CREATE TABLE ...
    INHERITS takes only ShareUpdateExclusiveLock on the parent, and ALTER
    DOMAIN ... ADD CONSTRAINT ... NOT VALID locks no table that uses the
    domain (the ShareLock is taken only when it validates).
  * Entry check of a statement that only reads: `search_path`, role,
    `row_security` and `paramnos` are compared, and a valid plan is walked; no
    lock is taken. A stale plan is run, since SPI analyses it again by itself:
    it is how a function whose table is truncated and analysed between calls
    stays compiled. It is a miss only if what the statement was admitted for
    may have changed: a callee whose `provolatile` changed or that is gone, or
    a view among the relations.
  * Every valid plan is walked at every entry (`sql_rewalks` counts the
    statements walked, `sql_stale` the walks that failed). No signal decides
    it, so it does not matter who made the query list: the interpreter, a
    nested call, SPI in an earlier call, or a planning that failed after the
    analysis and left the new list valid with the old `generation` of the plan
    source. A statement that is no longer admitted is an ordinary guard miss:
    the function translates again and is declined, with the reason. A function
    that only a CHECK or domain constraint calls is no dependency of the plan,
    but its volatility is read by the walk at each entry. Nothing is checked
    inside or after a statement.
  * Stated differences. (L5) A compiled call takes RowExclusiveLock at its
    entry on every table that the function's INSERT, UPDATE and DELETE
    statements write, reached or not, and holds it to the end of the
    transaction; stock takes it at the statement. CREATE INDEX, CREATE
    TRIGGER, ALTER TABLE, TRUNCATE and VACUUM FULL of such a table by another
    session wait for the caller's transaction, and a new deadlock edge is
    possible. The call itself never waits at its entry. It also accepts
    invalidations there, where stock accepts them at its first lock, so it
    sees a concurrent change earlier, never later. (Unlocked objects)
    PostgreSQL does not lock functions, types or schemas: a change to one,
    committed by another session and delivered in the middle of a call, can
    make SPI analyse a statement inside the call, and what that shows (a new
    callee, a new volatility, a table of the same name earlier in the
    search_path) runs once unchecked; the next entry walks it. The same holds
    for a stale plan of a read that SPI analyses again inside the call.
    (Domain) A domain CHECK added with NOT VALID locks no table, so one with a
    VOLATILE function that another session commits in the middle of a call
    runs inside the write; the next entry's walk sees it. (Reads of a write)
    The tables that a write only reads are not locked at the entry: DDL on
    them delivered in the middle of a call, such as an ALTER COLUMN TYPE that
    changes the overload resolution, is analysed by SPI inside the call and
    runs once unchecked. (Children) A child added to a written table after the
    entry lock can be planned into an UPDATE or DELETE inside the call, and
    its triggers then fire; the next entry declines `relation:inheritance`.
    (Roles) Which policies apply to a table that is only read depends on the
    role (membership, BYPASSRLS, the owner of the database): a change that
    another session commits in the middle of a call reaches the plans through
    no relation lock, so SPI analyses the statement inside the call and what
    it shows runs once unchecked. A write to a table with row level security
    is declined for this reason (`relation:rls`). (Executor-opened relations)
    The indexes of a written table and the tables of its triggers and
    foreign-key checks are opened and locked by the executor after planning;
    they are not locked at the entry, and a change to them cannot re-analyse
    the statement. (Own session) A callee that does DDL in the caller's own
    backend is not blocked by the caller's locks. (Parallel) A PARALLEL SAFE
    function with a write in a branch that no call takes ran without error in
    the workers of a parallel query (`psd_pw`); the lock in a worker is not
    observed apart from that.
  * `sql_stale` also counts a failed simple-expression guard after a
    statement, but only when `exec_epoch` moved during the statement (a
    function or privilege changed), not after every statement: a scan of the
    expressions after each SQL execution would be O(exprs) per statement.
  * Compiled SQL never runs under `debug_discard_caches`: every plan is stale
    there, so the code translates nothing. The stand-in estate under that
    setting was tried by the spike only; `pj_sql_replan` is what the tests use.
  * Differences: a function replaced by code a statement runs stales the plan
    of a later expression of the call, which goes on with its tree where
    PL/pgSQL plans it again; a privilege lost in a statement is raised at
    once (`key_recheck`), as after an expression of the executor.
* Statements are walked twice in the same order, skipping what a RETURN, EXIT,
  CONTINUE or RAISE that raises makes unreachable: the first walk collects the expressions and
  positions, the second emits code and takes the expressions back in that
  order. An expression PL/pgSQL has not planned becomes a deopt point: the code
  stores its index in `ctx` and returns, the handler runs the call in PL/pgSQL,
  and the function is translated again once that expression is planned. FOR
  over integers keeps its counter, end and step apart from the loop variable,
  and FOUND is set as `exec_stmt_fori` does at every way out. The code polls for interrupts
  at entry and once per loop iteration, after the position of the first
  statement of the body. A WHILE stores its position again at the head, only
  if its condition can raise.
* A compiled call checks, in this order: no NULL argument (PL/pgSQL runs
  it), every plan still simply valid with the generation it had, a variant
  for the session's `plllvm.pj_opt_level`, and the EXECUTE right on every
  function of the trees and the cast. The last is kept as a key of
  (transaction, user, epoch of the catalogs it depends on), read before the
  check; when the key differs all functions are checked again, and a denial
  sends the call to PL/pgSQL, which raises it. After a compiled error the
  expression it stopped is marked as an interpreted failure leaves it (see
  Marks below). A guard that misses sends the call to
  PL/pgSQL and the next call translates again; eight misses with fewer than
  1,000 compiled calls between decline the function (`thrash`).
* A call of a function the compiler has no operator for, an operator on another
  type, and a conversion through the I/O functions (`CoerceViaIO`, with a
  strict input function and no domain) are sites. A site is what the executor
  builds for the node, an `FmgrInfo` and a `FunctionCallInfo` with the node as
  `fn_expr`, owned by an activation level and the transaction, so that
  `track_functions` and the properties of the function are read when the
  transaction first reaches it. The code evaluates the arguments, stores them
  into the site's `fcinfo`, and `plllvm_pj_invoke()` (inline, `plllvm_types.c`)
  does the strict test and the call. A `Param` or `Const` of a type with no
  native representation is an argument as its Datum, and so is a result of one,
  so a `RETURN` of a type passed by reference needs no executor.
* A call through a site may do anything: send a message, run SQL, run code of a
  user. So after the first one the call cannot start again in PL/pgSQL, and a
  variant with a site has no deopt point; with an expression still unplanned
  the function waits in PL/pgSQL rather than compiling and deopting, as it
  does after the executor ran. The
  compiled code does not reason about which built-ins are silent. After the
  expression the code checks EXECUTE again, as the executor path does, and polls
  before the next statement. A pinned IMMUTABLE function can still run user code
  through a text search configuration with user dictionaries; such a call also
  gets no deopt and the recheck. The bare calls of `pj_codegen = v1`, which are
  built-in operators, keep their deopts. The first site of a call switches to the level's per-tuple
  memory, where the callee allocates; every expression with a call frees it once
  its value is out, the `RETURN`'s is the handler's to copy.
* An expression that needs a snapshot of its own (a stable or volatile function
  in a `VOLATILE` function) is the executor's; so is everything else the
  compiler refuses, evaluated as
  `exec_eval_simple_expr()` does: the code stores the variables the tree
  reads into a `ParamListInfo`, `plllvm_pj_boxed_eval()` runs the
  `ExprState` made from the tree copy, and the per-tuple memory is reset once
  the value is out. The `ExprState`s, parameters and expression context of one
  activation level of a variant (`use_count - 1`, so recursion has a level
  per frame) hang under an `EState` of the transaction and go with it; an
  ERROR deletes the level it crosses. A tree that calls a volatile function
  is declined. A result of a type passed by reference is copied out of the
  level by the handler.
* Once the executor has run, user code has run, and a call cannot start
  again in PL/pgSQL. A variant with such expressions has no deopt point, so
  with an expression still unplanned the function waits in PL/pgSQL until
  all are planned (`waiting`). After the executor ran, the code compares the
  user and the epoch of the catalogs with those of the call, checks the
  functions again if they differ and raises if one is denied; an
  `ExprState` made for another user is built again.
* Marks. PL/pgSQL evaluates an expression that is busy in this transaction
  through SPI, with its own plans. An error in a compiled frame marks the
  expression its position names, unless a frame below it runs the same
  expression: that frame owns the flag, as PL/pgSQL's outer frame does, and a
  nested one writes nothing. A call that goes to PL/pgSQL while compiled
  frames are on the stack marks the expression each of them runs for its
  duration, and gives them back afterwards if no one has changed them. A call
  finding any expression of the function busy goes to PL/pgSQL
  (`interpreted:in use`), so a compiled call starts only where PL/pgSQL
  takes its simple path. SPI runs on an expression only with its
  plan pointer null or refcounted: PL/pgSQL holds a refcount from its first
  use of the plan in a transaction, a compiled frame never does, so a mark
  forgets the plan pointer unless PL/pgSQL has one, and PL/pgSQL replans
  instead of trusting a pointer whose plan SPI may have freed. A refusal
  (the stricter 42501) leaves its expression busy like any error, so a later
  call in the transaction runs it through SPI with constant parameters, where
  the planner folds strict `x + NULL` and drops the other operand with its
  call; stock does the same after an ordinary error. The fuzzer files that
  under history (a refused call replaced by an erroring one), not mismatch.
* Differences from PL/pgSQL, kept: the check of `EXECUTE` at the entry of a
  call covers every function of the planned expressions, and runs the
  function execute hook for each, so a hook that raises for a function the
  call does not reach (an unreached branch) fails the call where PL/pgSQL
  returns. Pinned by `tools/pj_cmodule_pins.sh` (`make check-pj-cmodule`).
* Differences from PL/pgSQL, kept: a failed `numeric(p,s)` conversion of a
  compiled frame leaves no mark in the cast state of PL/pgSQL, which a failed
  cast there leaves to be built and checked again at its next use. That state
  is shared by all PL/pgSQL functions. After a caught compiled overflow, a
  role without `EXECUTE` on `numeric(numeric,int4)` (lost, or never held, as
  a SECURITY DEFINER owner) passes any PL/pgSQL function's next reach of the
  cast in the same transaction, plain `plpgsql` included, where PL/pgSQL
  raises 42501. The result is a stale privilege, never a wrong value.
* Differences from PL/pgSQL, kept: a compiled inner frame of a recursion
  through an expression evaluates it on the simple path, where PL/pgSQL's
  takes SPI, so values can follow the generic plan rather than the custom ones
  of its first runs. A later SPI run of such an expression lags on the plan
  count, so it can take a custom plan where PL/pgSQL takes the generic one;
  the call then returns, or raises 22012, where PL/pgSQL raises 42501, and the
  denied function does not run. A mark set in the middle of a call on an
  expression no outer frame runs is seen by the compiled frame as well.
  Compiled frames use less stack than PL/pgSQL's: a
  recursion deep enough for `stack depth limit exceeded` in PL/pgSQL may
  return a value, and a deeper one still raises.

## The server's operators

* In `plllvm_types.bc` each operator helper (all those of `BACKEND_OPS`) calls the server's
  function (`int4pl`, `float8mul`, ...) through a local `fcinfo`, as
  `DirectFunctionCall2Coll()` does, and `plllvm_types_backend_entries[]` lists
  those functions once. It is the only implementation of the operators: there
  are no copies of their bodies and no setting that chooses. A types file
  without the list is an incompatible types file.
* `plllvm_backend.bc` is `int.c`, `int8.c` and `float.c` of the server's
  source, compiled by the Makefile with the flags of the server's bitcode (and
  `-fno-math-errno` on every host, as Darwin's clang has it by default and
  Linux's has not: `sqrt` stays a call otherwise) and
  linked with `plllvm_backend_bc.c`, which holds the stamp (server version,
  LLVM major, the fmgr layout, the source) and two helpers for the error
  blocks (below). The build refuses a source that is not the installed
  version and catalog version, and the three files must be those `PG_PIN` pins by sha256.
  `PLLLVM_BACKEND_SRCS` is the one list of those files for the Makefile and
  `tools/backend-bc.sh`. It is built per host by `$(LLVM)/bin/clang` with
  `PLLLVM_BCFLAGS`: PostgreSQL's bitcode flags plus `-fno-math-errno
  -ffp-contract=off`, without `-fexcess-precision=standard`. The server is not
  built by that compiler (the Linux one by gcc 11.4), so equal checksums in
  EXP-021 are the evidence that the results are equal. A cassert server's
  headers give other bitcode than a release one's.
* When the bitcode cannot be built, `make` fails with the reason and the two
  ways out, unless `PLLLVM_BACKEND_BC=none` was given; the choice is remembered
  in `src/plllvm_backend.choice` until `make clean`, and the library is built
  with `PLLLVM_BACKEND_EXPECTED` 1 or 0 from it, in `src/plllvm_backend_stamp.h`.
* A session reads and checks the file once, when it first uses LLVM
  (`backend_load()`, in `init_ms`). The installed `plllvm_backend.bc` and
  `plllvm_types.bc` are hashed before LLVM parses them and must have the
  sha256 the build recorded in `src/plllvm_backend_stamp.h` (LLVM's reader
  crashes the process on some damaged files, such as one flipped bit in a
  function block; a damaged types file is an ERROR (SQLSTATE XX001), a damaged backend file a
  WARNING). A file named by `plllvm.types_bc_path` or `plllvm.backend_bc_path`
  is not hashed: the settings are superuser-only and the tests need them. The installation replaces the files
  by a rename, so no session sees one missing or half written. The file is
  then curated in memory: an entry becomes
  `linkonce_odr` and `alwaysinline`; every other external function loses its
  body, so it stays a call of the server's own, unless it is called, directly
  or not, from an entry and is not `noinline` (the error reports of
  `float.c` and the helpers); an entry that is `noinline` or has other target
  attributes is left a call and the file is still used (`N/M`, M the entries listed); external globals become declarations; the calls of
  `errsave_start()` and `errsave_finish()` go to the helpers, which for a
  `NULL` context (always) are `ereport(ERROR)` as `utils/elog.h` says, so that the
  error blocks of `float8 + - * /` and the casts end in `pg_unreachable()`;
  `hotcoldsplit` moves those blocks out of line. Anything but constants left
  over is a reason to refuse the file. The result is kept as bitcode.
* The calls of the entries have a NULL context, so the helpers of
  `plllvm_backend_bc.c` do not look at it. `tools/pl-drift.txt` also guards
  `pl_exec.c` and `spi.c`, which `plllvm_pj` copies, and stays whatever the
  operators are.
* A compile whose IR calls an entry links that module into the user module,
  after the helpers; LLVM inlines the entries and SROA removes the `fcinfo`.
  At opt level 0 the pipeline adds `always-inline`, `sroa`, `instcombine` and
  `simplifycfg` for the same. `plllvm_code_cache()` counts, after
  optimization, the calls of entries and the local slots left
  (`be_calls_left`, `allocas_left`): both are 0 when it worked.
* The names the curated module defines or declares are reserved for user
  bodies (`global_check()`), as those of the helpers module are: a body that
  defined `errfinish` would capture the error path of an inlined operator.
* Both bitcode files are data until checked: the module is verified after it
  is read, and every constant is read through one set of checked accessors
  (`const_int()`, `bc_array()`, `bc_string()`). A constant of another type is a
  refusal of the backend file, or an ERROR for the types file, not a crash.
  After the stamp, the function bodies are trusted as the file's code.
* Compile time of the backend mode is in `init_ms` of `plllvm_session_info()`
  (once per session; it includes reading, checking and curating the file; there
  is no column of its own) and in `link_ms` of `plllvm_code_cache()` (per
  module; it includes linking the curated module), next to `optimize_ms` and
  `emit_ms`. Benchmarks of backend mode report `init_ms` and `link_ms`.
* No file, a stale, truncated or foreign one, or `none`: the same helpers call
  the server's functions, and the state, with the reason, is in
  `plllvm_session_info().backend_bc`, reported once per backend:

  | state | level |
  |---|---|
  | `plllvm: N/N operators ...` | none |
  | `plllvm: N/M operators ...`, N < M (an entry `noinline` or with other target attributes) | `WARNING` |
  | `refused: ...` (stamp, parse, target, verifier, an explicit path that is missing) | `WARNING` |
  | `refused: plllvm_backend.bc is missing from the installation` (the build made one) | `WARNING` |
  | `none: plllvm.backend_bc_path is none` | `LOG` |
  | `none: built with PLLLVM_BACKEND_BC=none` | `LOG` |

  The cost is `init_ms` once per backend that uses LLVM and `link_ms` per
  compile that calls an operator, and nothing is cached across backends.
* A new operator touches six places: `BACKEND_OPS` and the `extern` block of
  `plllvm_types.c`, the OID table of `plllvm_expr.c`, `docs/host-api.ll`, the
  expected outputs (`plllvm: N/N`), and prose. One declaration per operator
  would remove most of it; it is a named residual, not done.
* Not guarded at run time: the source commit (every 20devel build has the same
  version number; the guard is the build-time pin), and codegen drift at a full
  N/N load. `check-pj-ir` checks the latter on the kernels.
