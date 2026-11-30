#!/usr/bin/env python3
"""
Does a bad bitcode file crash the server?  Not part of make verify.

Each global that plllvm_types.bc, plllvm_types_backend.bc and
plllvm_backend.bc define gets in turn an initializer of another type, or a
function that points at it, and each file once an invalid function.  A
session loads the file and compiles a body that calls two operators.  No
case may end the session, and a constant the library reads, or an invalid
module, must be refused (the backend file) or raise an ERROR (a types file).

    make stage cluster-start PLLLVM_PORT=<port> PLLLVM_DATA=<dir>
    python3 -I tools/bc_mutate.py --port <port> --log <dir>.log
"""
import argparse
import collections
import os
import re
import subprocess
import sys
import tempfile
import time

LLVM = "/opt/homebrew/opt/llvm@22/bin/"
GLOBAL = re.compile(r'^(@("[^"]*"|[\w.$-]+) = (?:\w+ )*?)(global|constant) ')
VALUES = {"ptr": "ptr null", "i64": "i64 5", "array": "[3 x i16] zeroinitializer",
          "struct": "{ i32, ptr } { i32 1, ptr null }"}
READ = re.compile(r"plllvm_(types_(version|llvm_major|layout|backend_entries)|"
                  r"backend_(pg_version|llvm_major|layout|source))$")
INVALID = """
define i32 @plllvm_zz_invalid() {
  %a = add i32 %b, 1
  %b = add i32 %a, 1
  ret i32 %a
}
"""
FILES = [("plllvm_types.bc", "copies", "types_bc_path"),
         ("plllvm_types_backend.bc", "backend", "types_bc_path"),
         ("plllvm_backend.bc", "backend", "backend_bc_path")]
SESSION = """LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.ops = {ops};
SET plllvm.{guc} = '{path}';
SELECT 'state ' || backend_bc FROM plllvm_session_info();
SELECT 'jit ' || ok FROM plllvm_jit_test($ir$
declare i64 @plllvm_arg_i64(ptr, i32)
declare i32 @plllvm_int4_pl(i32, i32)
declare double @plllvm_float8_mul(double, double)
define i64 @f(ptr %fcinfo) {{
  %x = call i64 @plllvm_arg_i64(ptr %fcinfo, i32 0)
  %a = trunc i64 %x to i32
  %s = call i32 @plllvm_int4_pl(i32 %a, i32 %a)
  %d = sitofp i32 %s to double
  %m = call double @plllvm_float8_mul(double %d, double %d)
  %r = fptosi double %m to i64
  ret i64 %r
}}
$ir$, 2);
"""


def mutants(ir):
    """(global, kind, text) of every mutant of a disassembled module"""
    lines = ir.split("\n")
    for i, line in enumerate(lines):
        m = GLOBAL.match(line)
        if not m or "external " in m[1] or m[2].startswith("llvm."):
            continue
        name = m[2].strip('"')
        for kind, value in VALUES.items():
            new = f"{m[1]}{m[3]} {value}"
            yield name, kind, "\n".join(lines[:i] + [new] + lines[i + 1:])
        use = f"define ptr @plllvm_zz_use() {{\n  ret ptr @{m[2]}\n}}"
        yield name, "ref", f"{ir}\n{use}\n"
    yield "-", "invalid", ir + INVALID


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port", required=True)
    p.add_argument("--log", required=True)
    p.add_argument("--bc-dir", default="stage/lib/plllvm")
    args = p.parse_args()
    psql = ["psql", "-X", "-q", "-At", "-h", "/tmp", "-p", args.port]

    def sql(db, text):
        return subprocess.run(psql + ["-d", db], input=text, text=True,
                              capture_output=True, timeout=120)

    for text in ("DROP DATABASE IF EXISTS bc_mutate", "CREATE DATABASE bc_mutate"):
        sql("postgres", text).check_returncode()
    sql("bc_mutate", "CREATE EXTENSION plllvm").check_returncode()

    count = collections.Counter()
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        for file, ops, guc in FILES:
            ir = subprocess.check_output(
                [LLVM + "llvm-dis", "-o", "-", os.path.join(args.bc_dir, file)], text=True)
            for n, (name, kind, text) in enumerate(mutants(ir)):
                path = os.path.join(tmp, f"{n}_{file}")
                asm = subprocess.run([LLVM + "llvm-as", "-disable-verify", "-o", path],
                                     input=text, text=True, capture_output=True)
                if asm.returncode:
                    count[file, "rejected by llvm-as"] += 1
                    continue
                start = os.path.getsize(args.log)
                r = sql("bc_mutate", SESSION.format(ops=ops, guc=guc, path=path))
                with open(args.log, errors="replace") as log:
                    log.seek(start)
                    died = "terminated by" in log.read()
                if died or r.returncode:
                    outcome = "CRASH"
                    while subprocess.run(["pg_isready", "-q", "-h", "/tmp", "-p", args.port]).returncode:
                        time.sleep(0.5)
                elif "state refused:" in r.stdout:
                    outcome = "refused"
                elif "state " not in r.stdout:
                    outcome = "ERROR"
                else:
                    outcome = "loaded" if "jit true" in r.stdout else "loaded, compile failed"
                count[file, outcome] += 1
                must = kind == "invalid" or (READ.match(name) and kind != "ref")
                if outcome == "CRASH" or (must and outcome not in ("refused", "ERROR")):
                    bad.append(f"{file} @{name} {kind}: {outcome}\n{r.stderr.strip()[:300]}")
                os.unlink(path)
    sql("postgres", "DROP DATABASE bc_mutate")

    for (file, outcome), n in sorted(count.items()):
        print(f"{file}: {n} {outcome}")
    print(f"{sum(count.values())} mutants, {len(bad)} failures")
    print("\n".join(bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
