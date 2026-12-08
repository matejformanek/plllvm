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
