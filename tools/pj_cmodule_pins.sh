#!/bin/sh
# Pins that need a loaded C module, so they are not part of installcheck.
#
# raise: an output function that sends a message, in a RAISE whose later
#   parameter is not planned yet, runs once, as in PL/pgSQL, not again after
#   a deopt.
# t3: an object access hook that raises at a function's EXECUTE check.  The
#   entry check of plpgsql_jit runs the hook for every function of the
#   planned expressions, so a call that does not reach the function fails
#   where PL/pgSQL returns (T3, a stated difference).
# nzin: SELECT INTO a variable of a type whose input function is not strict.
#   With no row the variable takes the NULL that the function makes of a NULL,
#   and PL/pgSQL calls it, so its NOTICE is sent once; the function is declined
#   (cast) rather than given a NULL with no call.  The column has the type of
#   the variable, so that the strict input function is the only reason.
# slot: a PL/pgSQL plugin that is loaded when plpgsql_jit has lent the slot
#   back, before it borrows it, or after a first call that failed before
#   PL/pgSQL set it up (slot_probe.c).  It must get every callback, whether
#   it chains or overwrites.  One that leaves the slot empty before
#   plpgsql_jit has learnt from a func_setup must not let compiled code run
#   (it would call helpers that are not there).
#
# usage: pj_cmodule_pins.sh <pg bindir> <port> [opt level]
set -e
bin=$1 port=$2 opt=${3:-2}
here=$(dirname "$0")
cc=${CC:-cc}

case $(uname -s) in
Darwin) shlib="-bundle -undefined dynamic_lookup -isysroot $(xcrun --show-sdk-path 2>/dev/null)" ;;
Linux) shlib="-shared" ;;
*) echo "pj_cmodule_pins: skipped, no recipe to build a module on $(uname -s)"; exit 0 ;;
esac
command -v "$cc" >/dev/null 2>&1 ||
	{ echo "pj_cmodule_pins: skipped, no C compiler ($cc)"; exit 0; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for m in nout oat_deny nzin slot_probe; do
	$cc -fPIC -I"$("$bin/pg_config" --includedir-server)" $shlib \
		-o "$tmp/$m.so" "$here/$m.c" 2>"$tmp/cc.log" ||
		{ echo "pj_cmodule_pins: cannot build $m.c:" >&2; cat "$tmp/cc.log" >&2; exit 1; }
done

# $1 = extension to create, $2 = PGOPTIONS, $3 = the script
run() {
	"$bin/psql" -X -q -h /tmp -p "$port" -d postgres \
		-c "DROP DATABASE IF EXISTS pj_effect" -c "CREATE DATABASE pj_effect" 2>&1 |
		grep -v 'does not exist, skipping' || true
	PGOPTIONS="$2" "$bin/psql" -X -q -At -h /tmp -p "$port" -d pj_effect 2>&1 <<SQL | sed 's/^psql:[^ ]* //'
\\set SHOW_CONTEXT never
$1
$3
SQL
}

# $1 = language
raise_sql() {
	cat <<SQL
CREATE TYPE nint;
CREATE FUNCTION nint_in(cstring) RETURNS nint LANGUAGE internal IMMUTABLE STRICT AS 'int4in';
CREATE FUNCTION nint_out(nint) RETURNS cstring LANGUAGE c IMMUTABLE STRICT AS '$tmp/nout.so', 'nout';
CREATE TYPE nint (input = nint_in, output = nint_out, internallength = 4, passedbyvalue, alignment = int4);
CREATE FUNCTION d1(a nint, m int) RETURNS int LANGUAGE $1 AS \$\$
BEGIN
  RAISE EXCEPTION 'd1 % %', a, m + 1;
END \$\$;
SELECT d1('0', 1);
SELECT d1('0', 1);
SELECT d1('0', 1);
SELECT d1('1', 1);
SELECT d1('2', 1);
SQL
}

# $1 = language
t3_sql() {
	cat <<SQL
LOAD '$tmp/oat_deny.so';
CREATE FUNCTION t3_d(n int) RETURNS int LANGUAGE plpgsql STABLE AS \$\$
BEGIN RETURN n + 1; END \$\$;
CREATE FUNCTION t3(n int) RETURNS int LANGUAGE $1 STABLE AS \$\$
BEGIN
  IF n > 0 THEN RETURN n; END IF;
  RETURN t3_d(n);
END \$\$;
SELECT t3(0);
SELECT t3(0);
SELECT t3(1);
SET pj_oat.deny = 't3_d';
SELECT t3(1);
SELECT t3(0);
RESET pj_oat.deny;
SELECT t3(1);
SQL
}

# $1 = language
nzin_sql() {
	cat <<SQL
CREATE TYPE nzint;
CREATE FUNCTION nzint_in(cstring) RETURNS nzint LANGUAGE c IMMUTABLE AS '$tmp/nzin.so', 'nzin_in';
CREATE FUNCTION nzint_out(nzint) RETURNS cstring LANGUAGE c IMMUTABLE STRICT AS '$tmp/nzin.so', 'nzin_out';
CREATE TYPE nzint (input = nzint_in, output = nzint_out, internallength = 4, passedbyvalue, alignment = int4);
CREATE TABLE nz_t (a nzint);
INSERT INTO nz_t VALUES ('7');
CREATE FUNCTION nz(n int) RETURNS text LANGUAGE $1 AS \$\$
DECLARE x nzint;
BEGIN
  SELECT a INTO x FROM nz_t WHERE a::text = n::text;
  RETURN x::text;
END \$\$;
SELECT nz(7);
SELECT nz(8);
SELECT nz(7);
SELECT nz(8);
SELECT nz(9);
SQL
}

# The functions of the slot pins.  sp_bad fails in its compile (PL/pgSQL parses
# SQL statements only when it runs them), before PL/pgSQL sets it up.  The probe is loaded where the script says, so that its
# _PG_init runs then.
slot_sql() {
	cat <<SQL
\set VERBOSITY terse
CREATE FUNCTION sp_f(n int) RETURNS int LANGUAGE plpgsql_jit AS \$\$
BEGIN RETURN n + 1; END \$\$;
CREATE FUNCTION sp_g(n int) RETURNS int LANGUAGE plpgsql AS \$\$
DECLARE s int := 0;
BEGIN
  FOR i IN 1..n LOOP s := s + i; END LOOP;
  RETURN s;
END \$\$;
CREATE TABLE sp_t (a int);
INSERT INTO sp_t VALUES (1), (2);
CREATE FUNCTION sp_rec(n int) RETURNS int LANGUAGE plpgsql_jit AS \$\$
DECLARE r record; s int := 0;
BEGIN
  FOR r IN SELECT a FROM sp_t LOOP
    UPDATE sp_t SET a = a WHERE a = r.a + n - n;
    s := s + r.a;
  END LOOP;
  RETURN s;
END \$\$;
SET check_function_bodies = off;
CREATE FUNCTION sp_bad() RETURNS int LANGUAGE plpgsql_jit AS \$\$ DECLARE x no_such_type; BEGIN RETURN 1; END \$\$;
RESET check_function_bodies;
$1
SQL
}

probe_load="LOAD '$tmp/slot_probe.so';
CREATE FUNCTION slot_probe(text) RETURNS int8 LANGUAGE c STRICT AS '$tmp/slot_probe.so', 'slot_probe';"
# the probe saw every call: func_beg and func_end alike, and statements
probe_seen="slot_probe('beg') = slot_probe('end') AND slot_probe('beg') >= 2"

# $1 = name, $2 = the last line of the output, $3 = the SQL; one backend each,
# as plpgsql_jit borrows the slot once per backend
slot_pin() {
	got=$(run "CREATE EXTENSION plllvm;" "$jit" "$(slot_sql "$3")" | tail -1)
	if [ "$got" = "$2" ]; then
		echo "pj_cmodule_pins slot $1: $2"
	else
		echo "pj_cmodule_pins slot $1: $got, not $2" >&2
		rc=1
	fi
}

jit="-c session_preload_libraries=plllvm -c plllvm.pj_opt_level=$opt"
rc=0

run "" "" "$(raise_sql plpgsql)" >"$tmp/stock"
run "CREATE EXTENSION plllvm;" "$jit" "$(raise_sql plpgsql_jit)" >"$tmp/jit"
if diff "$tmp/stock" "$tmp/jit"; then
	echo "pj_cmodule_pins raise: same as PL/pgSQL"
else
	echo "pj_cmodule_pins raise: differs from PL/pgSQL" >&2
	rc=1
fi

run "" "" "$(nzin_sql plpgsql)" >"$tmp/nz_stock"
run "CREATE EXTENSION plllvm;" "$jit" "$(nzin_sql plpgsql_jit)" >"$tmp/nz_jit"
if diff "$tmp/nz_stock" "$tmp/nz_jit"; then
	echo "pj_cmodule_pins nzin: same as PL/pgSQL"
else
	echo "pj_cmodule_pins nzin: differs from PL/pgSQL" >&2
	rc=1
fi
run "CREATE EXTENSION plllvm;" "$jit" "$(nzin_sql plpgsql_jit)
SELECT last_path FROM plllvm_pj_status('nz(int)'::regprocedure);" | tail -1 >"$tmp/nz_path"
if [ "$(cat "$tmp/nz_path")" = "declined:cast" ]; then
	echo "pj_cmodule_pins nzin: declined (cast)"
else
	echo "pj_cmodule_pins nzin: path is $(cat "$tmp/nz_path"), not declined:cast" >&2
	rc=1
fi

# after the SET, t3(1) does not reach t3_d, t3(0) does
cat >"$tmp/t3_stock.want" <<'WANT'
1
1
1
1
ERROR:  hook denies execution of function "t3_d"
1
WANT
cat >"$tmp/t3_jit.want" <<'WANT'
1
1
1
ERROR:  hook denies execution of function "t3_d"
ERROR:  hook denies execution of function "t3_d"
1
WANT
run "" "" "$(t3_sql plpgsql)" >"$tmp/t3_stock"
run "CREATE EXTENSION plllvm;" "$jit" "$(t3_sql plpgsql_jit)" >"$tmp/t3_jit"
if diff "$tmp/t3_stock.want" "$tmp/t3_stock" &&
	diff "$tmp/t3_jit.want" "$tmp/t3_jit"; then
	echo "pj_cmodule_pins t3: PL/pgSQL returns, plpgsql_jit raises, as stated"
else
	echo "pj_cmodule_pins t3: not as stated" >&2
	rc=1
fi

# a probe that chains, after the first call has borrowed and given back the slot
slot_pin chained_after "free|t|t" "SELECT sp_f(1);
$probe_load
SELECT sp_f(1);
SELECT sp_f(1);
SELECT (SELECT state FROM plllvm_expr_stats()), $probe_seen,
  (SELECT plugin_fallbacks = 2 FROM plllvm_pj_stats());"

# a probe in the slot first: nothing is borrowed, and the probe sees every call
slot_pin occupied "unused|t|t" "$probe_load
SELECT sp_f(1);
SELECT sp_f(1);
SELECT (SELECT state FROM plllvm_expr_stats()), $probe_seen,
  (SELECT plugin_fallbacks = 2 FROM plllvm_pj_stats());"

# a first call that fails before the setup keeps the slot lent; the take by
# expression JIT ends the lend
slot_pin take_ends_lend "off" "SELECT sp_bad();
SET plllvm.expr_jit = on;
RESET plllvm.expr_jit;
SELECT sp_g(1);
SELECT state FROM plllvm_expr_stats();"

# the slot is lent, a probe chains plllvm, and the setup that reaches us through
# it must not clear the slot
slot_pin chained_while_lent "t" "SELECT sp_bad();
$probe_load
SELECT sp_g(1);
SELECT slot_probe('beg') = 1 AND slot_probe('end') = 1;"

# a probe that overwrites the empty slot, then plllvm takes it and chains it
slot_pin overwritten_then_taken "active|t|t" "SELECT sp_f(1);
SET slot_probe.overwrite = on;
$probe_load
SET plllvm.expr_jit = on;
SELECT sp_g(1000);
SELECT (SELECT state FROM plllvm_expr_stats()), (SELECT fired > 0 FROM plllvm_expr_stats()),
  slot_probe('beg') = 1 AND slot_probe('end') = 1;"

# the take chained a probe that overwrote the free slot: prev_plugin is set,
# the slot holds our struct, and plpgsql_jit steps aside (a debugger would
# never stop)
slot_pin taken_prev "t|t" "SELECT sp_f(1);
SET slot_probe.overwrite = on;
$probe_load
SET plllvm.expr_jit = on;
SELECT sp_f(1);
SELECT sp_f(1);
SELECT sp_f(1);
SELECT slot_probe('beg') = 3, (SELECT plugin_fallbacks >= 3 FROM plllvm_pj_stats());"

# a probe in the slot at the first call leaves it: nothing was learnt, so the
# calls that follow are left to PL/pgSQL (a crash otherwise)
slot_pin vacated "t|t" "$probe_load
SELECT sp_rec(1);
SELECT slot_probe('leave');
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1) = 3, (SELECT plugin_fallbacks >= 4 FROM plllvm_pj_stats());"

# the first call fails before the setup, so the slot stays lent; a probe that
# overwrites it leaves it, with nothing learnt
slot_pin vacated_lent "t|t" "SELECT sp_bad();
SET slot_probe.overwrite = on;
$probe_load
SELECT sp_g(3);
SELECT slot_probe('leave');
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1) = 3, (SELECT plugin_fallbacks >= 1 FROM plllvm_pj_stats());"

# the slot is lent, a probe chains plllvm, and it leaves: plllvm has learnt
# paramCompile through it, but the helpers went into the probe's struct, so
# the calls that follow are left to PL/pgSQL
slot_pin chained_lent_left "t|t" "SELECT sp_bad();
$probe_load
SELECT sp_g(1);
SELECT slot_probe('leave');
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1);
SELECT sp_rec(1) = 3, (SELECT plugin_fallbacks >= 4 FROM plllvm_pj_stats());"

exit $rc
