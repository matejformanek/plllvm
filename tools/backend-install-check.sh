#!/bin/sh
# What an installation of the bitcode can get wrong, on the staged one
# (make check-backend-install):
#   backend-install-check.sh PSQL PORT BC MODE
# BC is the staged plllvm_backend.bc, next to which plllvm_types.bc is.  MODE
# is bitcode (the build made the file) or none (PLLLVM_BACKEND_BC=none).
# bitcode: the file as built gives all operators and no WARNING; missing it
# gives one WARNING; with a bit flipped it gives one WARNING and a correct
# compile.  none: LOG only, and a file left in the installation is not read.
# Both: plllvm_types.bc with a bit flipped is an ERROR of the first statement
# that uses LLVM.  In every case the server must live.
#
# The bits flipped (bit 5 of byte $BB_FLIP_BYTE of the backend file, of bytes
# $BB_FLIP_TYPES of the types file) are ones that crash LLVM's bitcode reader
# with the files of this pin built on macOS, when it is not stopped by the
# sha256 check.  The test asserts the check, not the crash: any other flip is
# refused as well, and the crash itself is shown by removing the check.
# The files are put back at the end.
PSQL=$1 PORT=$2 BC=$3 MODE=$4
TY=`dirname "$BC"`/plllvm_types.bc
FLIP=${BB_FLIP_BYTE:-59630}
FLIP_TYPES=${BB_FLIP_TYPES:-15000 18944}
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
# flip FILE ORIGINAL BYTE: FILE is ORIGINAL with bit 5 of BYTE (mod size) flipped
flip() {
	python3 -I -c '
import sys
b = bytearray(open(sys.argv[1], "rb").read())
b[int(sys.argv[2]) % len(b)] ^= 0x20
open(sys.argv[3], "wb").write(b)' "$2" "$3" "$1"
}
cp "$BC" "$BC.orig" 2> /dev/null
cp "$TY" "$TY.orig"
restore() {
	if [ -f "$BC.orig" ]; then mv -f "$BC.orig" "$BC"; fi
	mv -f "$TY.orig" "$TY"
}
trap restore EXIT
types_cases() {
	for off in $FLIP_TYPES; do
		flip "$TY" "$TY.orig" "$off"
		expect "types bit flipped at $off" "`run`" 'ERROR:.*does not match this build of plllvm' 'sha256 differs' '!terminated|server closed|connection to server'
	done
	cp "$TY.orig" "$TY"
}
if [ "$MODE" = none ]; then
	expect "none build" "`run`" '^none: built with PLLLVM_BACKEND_BC=none' '!WARNING' 'compile t'
	types_cases
	exit $rc
fi
expect "installed" "`run`" '^plllvm: ([0-9]+)/\1 operators' '!WARNING' 'compile t'
rm -f "$BC"
expect "missing" "`run`" 'WARNING:.*missing from the installation' '^refused: plllvm_backend.bc is missing' 'compile t'
flip "$BC" "$BC.orig" "$FLIP"
expect "bit flipped" "`run`" 'WARNING:.*sha256 differs' '^refused: the installed file is not the one the build made' 'compile t' '!terminated|server closed|connection to server'
cp "$BC.orig" "$BC"
types_cases
exit $rc
