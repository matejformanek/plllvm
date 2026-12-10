# Mutation proof of the guards of the server's operators

Each guard was disabled once, in a throwaway checkout, and the test named here
failed (run again after a change to the guard; there is no script for it).

| mutant | killed by |
|---|---|
| bitcode version compare off (`plllvm_jit.c`, `backend_load()`) | `plllvm_backend`, stale block |
| LLVM major compare off | `plllvm_backend`, craft6 |
| fmgr probe compare off | `plllvm_backend`, craft7 |
| target triple compare off | `plllvm_backend`, craft8 |
| data layout compare off | `plllvm_backend`, craft9 |
| WARNING changed to LOG | `plllvm_backend`, `check-backend-install` |
| the `exit 1` of the build rule changed to `true` | `make PG_SRC=/nonexistent` exits 0, not 2 |
| missing-manifest check returns NULL | `plllvm_backend`, manifest6 |
| the N < M WARNING dropped | `plllvm_backend`, craft10 |
| expected-state (`PLLLVM_BACKEND_EXPECTED`) ignored, bitcode build | `check-backend-install` (installed, missing) |
| same, none build reads a file | `check-backend-install` in a none build |
| sha256 check of `plllvm_backend.bc` removed | `check-backend-install`: the flipped bit crashes the backend |
| sha256 check of `plllvm_types.bc` removed | `check-backend-install`: the flipped bits crash the backend |

The bytes flipped by `check-backend-install` (byte 59630 of the backend file,
15000 and 18944 of the types file, bit 5) crash LLVM's reader on the macOS
files of this pin. The test asserts the checksum, not the crash: any other
flip is refused as well.

# Mutation proof of the guards of a route

As above, for the handler and `plllvm_pj_read_counters()` in `plllvm_pj.c`,
on a server with assertions. `pj_route` runs plain and under
`plllvm.debug_inject = pj_verify_route`; a mutant named here fails both.

| mutant | killed by |
|---|---|
| the route asked before `plllvm.plpgsql_jit` | `pj_route`, the switch off (`routed=0`) |
| the foreign plugin asked before the route | `pj_route`, `routed=10 plugin_fallbacks=0` |
| the `fn_extra` test of a hit dropped | `pj_route`, the `pr_row` count; the oracle also raises in the `pr_i` and `pr_self` blocks |
| the epoch test dropped | `pj_route`, the counts of two triggers and of two collations, `compiled_calls=1` of `pr_oth` |
| `+ routed` dropped from `calls`, `interpreted_calls` or `declines` | `pj_route`, `calls=10 declines=10 interpreted_calls=10 routed=10` |
| `calls++` dropped with the switch off | `pj_route`, `routed=0 calls=10` |
| `r->fresh` ignores `per_argtypes` | `pj_route` |
| `route_fill()` without `routable()` | `pj_route` |
| the `fn_hashkey` test of a fresh hit, an `Assert` | never fires in `verify`, the oracle and `fuzz-pj` runs included; inverted, it fails every test with a fresh route |
| `route_fill()` does not clear `last_route` | `pj_route`, the `pr_poly` block (two structs of one key, `declines=5 routed=0`) |
| the copy `last_route` used without its epoch test | `pj_route`, `routed>0` of the thrashing `pr_t` |
| `load_plpgsql()` without `pj_init()` | `Assert(routes != NULL)` in the handler: `installcheck-pj-once` |

The hit tests the epoch and the identity of the struct (`fn_extra`), and
asserts the rest. `routable()` and `fn_hashkey != NULL` are `Assert`s there,
because they follow from the epoch and from `route_fill()`, which tests
`routable()` before it makes a route. That test is not redundant: a function
may be declined while a compiled frame of it runs (`decline()` with
`use_count != 0`) and then deopt back to `PJ_SEEN` in that frame, and neither
moves the epoch. A declined entry otherwise starts no compiled frame, and its
state changes only when it is built again, which moves the epoch, as the reset
callback does when it marks one stale (`activation_end()` marks one stale
without that, but only one that had a frame, which has no route).

# Mutation proof of the lazy plugin slot

As above, for the take and the lend in `plllvm_plpgsql.c` and
`load_plpgsql()`, on a server with assertions. `slot_probe.c` is the plugin of
the `check-pj-cmodule` pins: it chains the slot's occupant or overwrites it.

| mutant | killed by |
|---|---|
| `_PG_init` takes the slot again | `expr_plugin`, the state `unused` before and after `SET plllvm.expr_jit = off` |
| the assign hook takes nothing | `expr_plugin`, the fired counts after `SET plllvm.expr_jit = on` |
| the assign hook takes on `off` too | `expr_plugin`, the state after `SET plllvm.expr_jit = off` |
| `_PG_init` ignores a value of `plllvm.expr_jit` set before the library | `expr_stats` with `EXPR_JIT` (`installed_ok`, `state_ok`) |
| no borrow in `load_plpgsql()` | `pj_stats` (`slot_ok`, `compiled_ok`: nothing compiles without `paramCompile`), `check-pj-cmodule` |
| the slot given back before `paramCompile` is learnt | `pj_stats` (`slot_ok`), `check-pj-cmodule` |
| the slot not given back | `pj_stats` (`slot_ok`: `off`, not `free`), `check-pj-cmodule` |
| given back without the test that plllvm still owns the slot | `check-pj-cmodule`, `chained_while_lent` (the probe that chained plllvm loses its callbacks) |
| `plllvm_plpgsql_take()` does not end the lend | `check-pj-cmodule`, `take_ends_lend` (`free`, not `off`) |
| the borrow into an occupied slot | `check-pj-cmodule`, `occupied` (the probe gets no callback) |
| the borrow does not set `in_slot` | `check-pj-cmodule`: the take after it chains the struct to itself and the backend crashes in `func_setup` |
| `plllvm_plpgsql_foreign_plugin()` reads an empty slot as foreign | `pj_stats` (`compiled_ok`), `check-pj-cmodule` |
| `plllvm_plpgsql_foreign_plugin()` reads an empty, unlearnt slot as not foreign (the whole unlearnt test) | `check-pj-cmodule`, `vacated` and `vacated_lent` (`Assert` in `plllvm_pj_plugin()` on a cassert server, SIGSEGV without) |
| the `plugin.eval_datum == NULL` term dropped | `check-pj-cmodule`, `chained_lent_left` (`Assert` in `plllvm_pj_plugin()` on a cassert server, SIGSEGV without; `orig_compile` is learnt through a chaining probe, the helpers are not) |
| the `orig_compile == NULL` term dropped | equivalent: with no previous plugin, `func_setup` sets `orig_compile` first; with one, the `prev_plugin` term already reads the slot as foreign |
| the state of a returned slot is `unused` | `pj_stats` (`slot_ok`) |
| the give-back with expression JIT on | equivalent: a lend ends at the take, which the assign hook makes at once, and `Assert(!plllvm_expr_jit)` at the give-back never fires in `verify` |
| the `prev_plugin != NULL` term dropped | `check-pj-cmodule`, `taken_prev` (the pin reads false: `plugin_fallbacks` stays 0 and the probe is not stepped aside) |
| the take does not chain the occupant of the slot | `check-pj-cmodule`, `overwritten_then_taken` (the probe that overwrote the free slot loses its callbacks) |

With `plllvm.expr_jit` off, the "off" configuration of `installcheck-plpgsql`
runs with an untaken slot, and `installcheck-plpgsql-pj` with a free one. The
state taken and then off has no full-suite run: `expr_plugin` is its cover, in
the block "off again" and in the state after the `RESET`. The transaction and
subtransaction callbacks are registered at load as before.

Not tested: a library that is loaded while the first call of a `plpgsql_jit`
function is compiled, between the borrow and the first `func_setup`, and
chains plllvm there. Its later call into our `func_setup` finds the slot
empty or its own. No library of this build loads that way, and the give-back
tests that plllvm is still the owner. An empty slot counts as foreign until
the first `func_setup` has taught plpgsql_jit, so a plugin that leaves the
slot early costs the fallback, not a crash.

Not built, as next asks: transaction and subtransaction callbacks registered
at the first take instead of the load (`plllvm.c`, `_PG_init`); expression JIT
giving the slot back when it is turned off, which needs a guard against a
plugin that holds our struct as its previous one.
