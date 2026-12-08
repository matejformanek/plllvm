--
-- the operators call the server's own functions, inlined from bitcode: the
-- state, the fallback, the refusals and their WARNING, the reserved names, the
-- IR counters
--
-- Every state starts a session: the bitcode is read once, at the first use of
-- LLVM, and Stage 1 and plpgsql_jit programs are cached.
--
\getenv abs_builddir PG_ABS_BUILDDIR
\set stale :abs_builddir '/src/plllvm_backend_stale.bc'
\set corrupt :abs_builddir '/src/plllvm_backend_corrupt.bc'
\set dir :abs_builddir '/src'
\set craft1 :abs_builddir '/src/plllvm_backend_craft1.bc'
\set craft2 :abs_builddir '/src/plllvm_backend_craft2.bc'
\set craft3 :abs_builddir '/src/plllvm_backend_craft3.bc'
\set craft4 :abs_builddir '/src/plllvm_backend_craft4.bc'
\set craft5 :abs_builddir '/src/plllvm_backend_craft5.bc'
\set craft6 :abs_builddir '/src/plllvm_backend_craft6.bc'
\set craft7 :abs_builddir '/src/plllvm_backend_craft7.bc'
\set craft8 :abs_builddir '/src/plllvm_backend_craft8.bc'
\set craft9 :abs_builddir '/src/plllvm_backend_craft9.bc'
\set craft10 :abs_builddir '/src/plllvm_backend_craft10.bc'
\set manifest1 :abs_builddir '/src/plllvm_backend_manifest1.bc'
\set manifest2 :abs_builddir '/src/plllvm_backend_manifest2.bc'
\set manifest3 :abs_builddir '/src/plllvm_backend_manifest3.bc'
\set manifest4 :abs_builddir '/src/plllvm_backend_manifest4.bc'
\set manifest5 :abs_builddir '/src/plllvm_backend_manifest5.bc'
\set manifest6 :abs_builddir '/src/plllvm_backend_manifest6.bc'
\pset null '(null)'

-- the IR of a host API body that calls two operators; the argument is
-- unknown, so the operators cannot fold
SELECT $ir$
declare i64 @plllvm_arg_i64(ptr, i32)
declare i32 @plllvm_int4_pl(i32, i32)
declare double @plllvm_float8_mul(double, double)
define i64 @f(ptr %fcinfo) {
  %x = call i64 @plllvm_arg_i64(ptr %fcinfo, i32 0)
  %a = trunc i64 %x to i32
  %s = call i32 @plllvm_int4_pl(i32 %a, i32 %a)
  %d = sitofp i32 %s to double
  %m = call double @plllvm_float8_mul(double %d, double %d)
  %r = fptosi double %m to i64
  ret i64 %r
}
$ir$ AS ir \gset

-- the worst counters of the modules of a kind, and whether any has operators
CREATE FUNCTION be_counters(k text)
RETURNS TABLE(calls int4, allocas int4, ops bool) LANGUAGE sql AS $$
  SELECT max(be_calls_left), max(allocas_left), bool_or(helpers_linked > 0)
    FROM plllvm_code_cache() WHERE kind = k
$$;

-- the bitcode next to the library: all 38 operators
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SELECT backend_bc FROM plllvm_session_info();

-- no operator call and no local slot is left, at every level; the overflow
-- raises the server's own error
SELECT ok FROM plllvm_jit_test(:'ir', 0) UNION ALL
SELECT ok FROM plllvm_jit_test(:'ir', 2) UNION ALL
SELECT ok FROM plllvm_jit_test(:'ir', 3);
SELECT * FROM be_counters('function');

CREATE OR REPLACE FUNCTION be_host(x int4) RETURNS int8 LANGUAGE plllvm STRICT AS :'ir';
SELECT be_host(3);
SELECT sqlstate_of('SELECT be_host(1500000000)', true);

-- Stage 1, in PL/pgSQL: an int4 and a float8 operator
SET plllvm.expr_jit = on;
SET plllvm.expr_eager = on;
SET plllvm.expr_opt_level = 0;
CREATE FUNCTION be_x0(a int, b float8) RETURNS float8 LANGUAGE plpgsql AS
$$ DECLARE s float8 := 0; BEGIN FOR i IN 1..a LOOP s := s + (i + a) * b; END LOOP; RETURN s; END $$;
SELECT be_x0(3, 1.5);
SET plllvm.expr_opt_level = 2;
CREATE FUNCTION be_x2(a int, b float8) RETURNS float8 LANGUAGE plpgsql AS
$$ DECLARE s float8 := 0; BEGIN FOR i IN 1..a LOOP s := s + (i + a) * b; END LOOP; RETURN s; END $$;
SELECT be_x2(3, 1.5);
SELECT * FROM be_counters('expr');
SELECT sqlstate_of('SELECT be_x2(2147483647, 1)', true);
SET plllvm.expr_jit = off;

-- plpgsql_jit
CREATE FUNCTION be_pj(a int, b float8) RETURNS float8 LANGUAGE plpgsql_jit AS
$$ DECLARE s float8 := 0; i int := 0;
   BEGIN WHILE i < a LOOP i := i + 1; s := s + (i + a) * b; END LOOP; RETURN s; END $$;
SELECT be_pj(3, 1.5), be_pj(3, 1.5), be_pj(3, 1.5);
SELECT * FROM be_counters('pj');
CREATE FUNCTION be_pjov(a int) RETURNS int LANGUAGE plpgsql_jit AS
$$ BEGIN RETURN a * a; END $$;
SELECT be_pjov(7), be_pjov(7), be_pjov(7);
SELECT sqlstate_of('SELECT be_pjov(65536)', true);
-- a float8 cast rounds half to even
CREATE FUNCTION be_pjr(x float8) RETURNS int LANGUAGE plpgsql_jit AS
$$ BEGIN RETURN x::int; END $$;
SELECT be_pjr(1.5), be_pjr(2.5), be_pjr(1.5);

-- the names of the bitcode are reserved: a body that defines one would
-- capture the error path of an inlined operator
SELECT ok, message FROM plllvm_jit_test('
define void @errfinish() { ret void }
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);
SELECT ok, message FROM plllvm_jit_test('
define i32 @errcode(i32 %a) { ret i32 %a }
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);
SELECT ok, message FROM plllvm_jit_test('
define void @float_overflow_error_ext(ptr %c) { ret void }
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);
SELECT ok, message FROM plllvm_jit_test('
define i32 @int4pl(i32 %a) { ret i32 %a }
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);
SELECT ok, message FROM plllvm_jit_test('
declare i64 @int4pl(i32)
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);

-- no bitcode: the operators call the server's functions, with the same results
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = 'none';
SELECT backend_bc FROM plllvm_session_info();
CREATE OR REPLACE FUNCTION be_host(x int4) RETURNS int8 LANGUAGE plllvm STRICT AS :'ir';
SELECT be_host(3);
SELECT sqlstate_of('SELECT be_host(1500000000)', true);
SELECT ok FROM plllvm_jit_test(:'ir', 2);
SELECT calls > 0 AS calls_left, ops FROM be_counters('function');

-- a bitcode of another server, a truncated one, a missing file and a directory
-- are refused, and so are stamps whose constants are of another type (a string
-- of zeros, a 128-bit version, probes that are pointers) and a call of a
-- function the server does not have; a source without its NUL is read without
-- running past it.  The operators still work
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'stale';
SELECT backend_bc FROM plllvm_session_info();
CREATE OR REPLACE FUNCTION be_host(x int4) RETURNS int8 LANGUAGE plllvm STRICT AS :'ir';
SELECT be_host(3);
SELECT sqlstate_of('SELECT be_host(1500000000)', true);

\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'corrupt';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = '/nonexistent/plllvm_backend.bc';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'dir';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft1';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft2';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft3';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft4';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft5';
SELECT backend_bc FROM plllvm_session_info();
SELECT ok FROM plllvm_jit_test(:'ir', 2);

-- the names only the bitcode has are not reserved when there is none
SELECT ok FROM plllvm_jit_test('
define i32 @errcode(i32 %a) { ret i32 %a }
define i64 @f(ptr %fcinfo) { ret i64 0 }', 2);

-- a file built by another LLVM, with another fmgr ABI, for another target or
-- data layout is refused, and one whose entry cannot be inlined loads the
-- others, with a WARNING
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft6';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft7';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft8';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft9';
SELECT backend_bc FROM plllvm_session_info();
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.backend_bc_path = :'craft10';
SELECT backend_bc FROM plllvm_session_info();
SELECT ok FROM plllvm_jit_test(:'ir', 2);

-- a types file whose list of operator functions is missing, a pointer, a
-- struct, a scalar, a vector or an array of something else is not used at all
\c
LOAD 'plllvm';
SET plllvm.regress_test_mode = on;
SET plllvm.types_bc_path = :'manifest1';
SELECT backend_bc FROM plllvm_session_info();  -- fail
SET plllvm.types_bc_path = :'manifest2';
SELECT backend_bc FROM plllvm_session_info();  -- fail
SET plllvm.types_bc_path = :'manifest3';
SELECT backend_bc FROM plllvm_session_info();  -- fail
SET plllvm.types_bc_path = :'manifest4';
SELECT backend_bc FROM plllvm_session_info();  -- fail
SET plllvm.types_bc_path = :'manifest5';
SELECT backend_bc FROM plllvm_session_info();  -- fail
SET plllvm.types_bc_path = :'manifest6';
SELECT backend_bc FROM plllvm_session_info();  -- fail
RESET plllvm.types_bc_path;

-- only a superuser sets it
CREATE ROLE regress_plllvm_backend;
SET ROLE regress_plllvm_backend;
SET plllvm.backend_bc_path = 'none';  -- fail
RESET ROLE;
DROP ROLE regress_plllvm_backend;

DROP FUNCTION be_counters(text), be_host(int4), be_x0(int, float8), be_x2(int, float8),
  be_pj(int, float8), be_pjov(int), be_pjr(float8);
