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

As above, for the take in `plllvm_plpgsql.c` and `load_plpgsql()`, on a server
with assertions.

| mutant | killed by |
|---|---|
| `_PG_init` takes the slot again | `expr_plugin`, the state `unused` before and after `SET plllvm.expr_jit = off` |
| the assign hook takes nothing | `expr_plugin`, the fired counts after `SET plllvm.expr_jit = on` |
| the assign hook takes on `off` too | `expr_plugin`, the state after `SET plllvm.expr_jit = off` |
| `_PG_init` ignores a value of `plllvm.expr_jit` set before the library | `expr_stats` with `EXPR_JIT` (`installed_ok`, `state_ok`) |
| no take in `load_plpgsql()` | `pj_stats` (`compiled_ok`; nothing compiles with the slot empty) |
| `plllvm_plpgsql_foreign_plugin()` asked before `load_plpgsql()` in the handler | `Assert(taken)` in `plllvm_plpgsql_foreign_plugin()`: every `plpgsql_jit` test crashes |
| `_PG_init` writes the slot but not `taken` | `Assert(taken)` in `plugin_func_setup()`: every test that runs a PL/pgSQL function crashes |

With `plllvm.expr_jit` off, the "off" configuration of `installcheck-plpgsql`
no longer runs PL/pgSQL's tests with the slot taken; a taken slot with
`expr_jit` off, the state of a backend that has used either feature, is run by
`installcheck-plpgsql-pj` and the `plpgsql_jit` variants of `installcheck-pj`.
The transaction and subtransaction callbacks are registered at load as before.

Not built, as next asks: transaction and subtransaction callbacks registered
at the first take instead of the load (`plllvm.c`, `_PG_init`); a cheaper take
for backends with `plllvm.plpgsql_jit` off, which take at the first call of
the handler; giving the slot back, which is not recommended (a plugin loaded
later may hold our struct as its previous one).
