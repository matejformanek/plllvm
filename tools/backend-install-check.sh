#!/bin/sh
# What an installation of plllvm_backend.bc can get wrong, on the staged one
# (make check-backend-install):
#   backend-install-check.sh PSQL PORT BC MODE
# MODE is bitcode (the build made the file) or none (PLLLVM_BACKEND_BC=none).
# bitcode: the file as built gives all operators and no WARNING; missing it
# gives one WARNING; with a bit of it flipped (the one at byte
# $BB_FLIP_BYTE, bit 5, that crashed LLVM's reader before the checksum was
# checked) it gives one WARNING and a correct compile, and the server lives.
# none: LOG only, and a file left in the installation is not read.  BC is put
# back at the end.
PSQL=$1 PORT=$2 BC=$3 MODE=$4
FLIP=${BB_FLIP_BYTE:-59630}
rc=0
run() {
	"$PSQL" -X -q -At -h /tmp -p "$PORT" -d postgres \
		-c "CREATE EXTENSION IF NOT EXISTS plllvm" > /dev/null 2>&1
	"$PSQL" -X -q -At -h /tmp -p "$PORT" -d postgres -c "LOAD 'plllvm'" \
		-c "SELECT backend_bc FROM plllvm_session_info()" \
		-c "SELECT 'compile ' || ok FROM plllvm_jit_test('declare i32 @plllvm_int4_pl(i32, i32)
define i64 @f(ptr %p) { %s = call i32 @plllvm_int4_pl(i32 2, i32 3) %r = sext i32 %s to i64 ret i64 %r }', 2)" 2>&1
}
# expect NAME OUTPUT PATTERN...: every pattern must match, "!PAT" must not
expect() {
	name=$1 out=$2; shift 2
	for pat in "$@"; do
		case $pat in
		!*) printf '%s\n' "$out" | grep -q -E -e "${pat#!}" && { echo "FAIL $name: unexpected $pat"; rc=1; } ;;
		*) printf '%s\n' "$out" | grep -q -E -e "$pat" || { echo "FAIL $name: no $pat"; rc=1; } ;;
		esac
	done
	echo "$name: $(printf '%s\n' "$out" | tr '\n' '|' | cut -c1-150)"
}
cp "$BC" "$BC.orig" 2> /dev/null
restore() { if [ -f "$BC.orig" ]; then mv -f "$BC.orig" "$BC"; fi; }
trap restore EXIT
if [ "$MODE" = none ]; then
	expect "none build" "`run`" '^none: built with PLLLVM_BACKEND_BC=none' '!WARNING' 'compile t'
	exit $rc
fi
expect "installed" "`run`" '^plllvm: ([0-9]+)/\1 operators' '!WARNING' 'compile t'
rm -f "$BC"
expect "missing" "`run`" 'WARNING:.*missing from the installation' '^refused: plllvm_backend.bc is missing' 'compile t'
python3 -I -c '
import sys
p, off = sys.argv[1], int(sys.argv[2])
b = bytearray(open(p, "rb").read())
b[off % len(b)] ^= 0x20
open(sys.argv[3], "wb").write(b)' "$BC.orig" "$FLIP" "$BC"
expect "bit flipped" "`run`" 'WARNING:.*sha256 differs' '^refused: the installed file is not the one the build made' 'compile t' '!terminated|server closed|connection to server'
exit $rc
