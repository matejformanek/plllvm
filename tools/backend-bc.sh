#!/bin/sh
# The bitcode of the server's operator functions, which plllvm_types.bc's helpers call.
#
#   backend-bc.sh check            print why plllvm_backend.bc cannot be built, or nothing
#   backend-bc.sh build OUT        build OUT (and src/plllvm_backend.info) from $BB_PG_SRC
#   backend-bc.sh variant OUT NAME a bad file for the plllvm_backend test, made from
#                                  the built ones: stale, corrupt, craft1..craft10,
#                                  manifest1..manifest6 (the types file)
#   backend-bc.sh mutant OUT NAME  OUT from sources with one fault, for make
#                                  check-backend-mutation (after a build)
#
# $BB_PG_SRC must be the source of the installed server: its version and catalog
# version are those of the installation, and int.c, int8.c and float.c are the
# files that PG_PIN names by their sha256, whether it is a git tree or a
# tarball.  The Makefile exports BB_PG_SRC, BB_PG_VER (the installation's
# version, empty in the server's own tree), BB_CATHDR (its catversion.h, empty
# likewise: then only the files are checked), BB_CLANG, BB_LLVM, BB_BCFLAGS,
# BB_CPPFLAGS, BB_PARTS and BB_SRCS (the source files, below src/backend/).
set -e
. ./PG_PIN
SRCS=$BB_SRCS
mode=$1
OUT=$2

sha256() {
	if command -v shasum > /dev/null 2>&1; then shasum -a 256
	elif command -v sha256sum > /dev/null 2>&1; then sha256sum
	else echo "neither shasum nor sha256sum is installed" >&2; return 1; fi | cut -d' ' -f1
}

check() {
	[ -f "$BB_PG_SRC/src/backend/utils/adt/float.c" ] || { echo "no PostgreSQL source at PG_SRC=$BB_PG_SRC"; return 1; }
	case $BB_PG_SRC in *[\ \'\"\\\$\`]*) echo "PG_SRC has a space or a quote in it"; return 1;; esac
	have=`sed -n 's/^AC_INIT(\[PostgreSQL\], \[\([^]]*\)\].*/\1/p' "$BB_PG_SRC/configure.ac"`
	BB_PG_VER=${BB_PG_VER#PostgreSQL }
	[ -z "$BB_PG_VER" -o "$BB_PG_VER" = "$have" ] || { echo "PG_SRC is PostgreSQL $have, the installation $BB_PG_VER"; return 1; }
	hc=`awk '/define CATALOG_VERSION_NO/ {print $3}' "$BB_PG_SRC/src/include/catalog/catversion.h"`
	[ -z "$BB_CATHDR" ] || [ "$hc" = "`awk '/define CATALOG_VERSION_NO/ {print $3}' "$BB_CATHDR"`" ] ||
		{ echo "PG_SRC has catversion $hc, the installation another"; return 1; }
	command -v shasum > /dev/null 2>&1 || command -v sha256sum > /dev/null 2>&1 ||
		{ echo "neither shasum nor sha256sum is installed"; return 1; }
	sum=`cd "$BB_PG_SRC/src/backend" && cat $SRCS | sha256`
	[ -n "$sum" ] && [ "$sum" = "$PG_BACKEND_SHA256" ] ||
		{ echo "`for f in $SRCS; do basename $f; done | tr '\n' ' '`of PG_SRC are not those of PG_PIN (sha256 ${sum:-unknown})"; return 1; }
	ID="postgresql $have files of $PG_COMMIT sha256 $sum"
}

compile() {	# compile SRC BC [extra flags]
	f=$1; o=$2; shift 2
	$BB_CLANG $BB_BCFLAGS $BB_CPPFLAGS "$@" -c -o "$o" "$f"
}

part() { echo "$BB_PARTS/$1.bc"; }
# the parts to link, in order: those of SRCS and the stamp; a file in over_<name>
# (int, float, stamp ...) replaces its part
parts() {
	for f in $SRCS plllvm_stamp.c; do b=`basename $f .c`; b=${b#plllvm_}
		eval "echo \${over_$b:-$BB_PARTS/$b.bc}"; done
}

case $mode in
check)
	check
	;;
build)
	check || exit 1
	rm -rf "$BB_PARTS"; mkdir -p "$BB_PARTS"
	for f in $SRCS; do compile "$BB_PG_SRC/src/backend/$f" "`part \`basename $f .c\``"; done
	compile src/plllvm_backend_bc.c "`part stamp`" -Isrc "-DPLLLVM_BACKEND_SOURCE=\"$ID\""
	"$BB_LLVM/bin/llvm-link" -o "$OUT" `parts`
	{ echo "$ID"; echo "sha256 `sha256 < "$OUT"`"; } > src/plllvm_backend.info
	;;
variant)
	# a constant of another type must be refused, not crash the reader
	in=src/plllvm_backend.bc
	dis() { "$BB_LLVM/bin/llvm-dis" -o - "$in"; }
	as() { "$BB_LLVM/bin/llvm-as" -o "$OUT"; }
	set_const() { dis | sed "s/^@$1 = .*/@$1 = constant $2/" | as; }
	dis_types() { "$BB_LLVM/bin/llvm-dis" -o - src/plllvm_types.bc; }
	manifest() { in=src/plllvm_types.bc; set_const plllvm_types_backend_entries "$1"; }
	case $3 in
	stale)
		compile src/plllvm_backend_bc.c "`part stale`" -Isrc -DPLLLVM_BACKEND_STALE '-DPLLLVM_BACKEND_SOURCE="stale"'
		over_stamp=`part stale`; "$BB_LLVM/bin/llvm-link" -o "$OUT" `parts`;;
	corrupt)	head -c 4000 src/plllvm_backend.bc > "$OUT";;
	craft1)		set_const plllvm_backend_source '[59 x i8] zeroinitializer';;
	craft2)		set_const plllvm_backend_source '[4 x i8] c"abcd"';;
	craft3)		set_const plllvm_backend_pg_version 'i128 18446744073709751616';;
	craft4)		set_const plllvm_backend_layout '[22 x ptr] zeroinitializer';;
	craft5)		dis | perl -pe 's/\@errcode\b/\@errcode_zz/g' | as;;	# a call the server cannot answer
	craft6)		set_const plllvm_backend_llvm_major 'i32 21';;
	craft7)		dis | perl -pe 's/^(\@plllvm_backend_layout = .*? \[i64 )(\d+)/$1.($2+1)/e' | as;;
	craft8)		dis | sed 's/^target triple = .*/target triple = "x86_64-unknown-linux-gnu"/' | as;;
	craft9)		dis | sed 's/^\(target datalayout = ".*\)-S128/\1-S64/' | as;;
	craft10)	dis | perl -pe 's/^(define [^\n]*\@int4pl\([^\n]*\) local_unnamed_addr) (\#\d+)/$1 $2 noinline/' | as;;	# one entry cannot be inlined
	manifest1)	manifest 'ptr null';;
	manifest2)	manifest '{ i64, i64 } zeroinitializer';;
	manifest3)	manifest 'i64 5';;
	manifest4)	manifest '[1 x ptr] zeroinitializer';;
	manifest5)	manifest '<1 x ptr> <ptr @int4pl>';;
	manifest6)	dis_types | grep -v -e '^@plllvm_types_backend_entries = ' -e '^^' | as;;	# no list at all
	*) echo "no variant $3" >&2; exit 1;;
	esac
	;;
mutant)
	# a fault in a copy of the source, with the real stamp
	t="$BB_PARTS/mut"; rm -rf "$t"; mkdir -p "$t"
	cp "$BB_PG_SRC/src/backend/utils/adt/int.c" "$BB_PG_SRC/src/backend/utils/adt/float.c" "$t/"
	cp src/plllvm_backend_bc.c "$t/"
	case $3 in
	int4mul)	# no overflow check
		sed -i.bak '/^int4mul(PG_FUNCTION_ARGS)/,/^}/ s/if (unlikely(pg_mul_s32_overflow(arg1, arg2, &result)))/result = (int32) ((uint32) arg1 * (uint32) arg2);\n\tif (0)/' "$t/int.c"; p=int;;
	float8pl)	# no overflow check
		sed -i.bak '/^float8pl(PG_FUNCTION_ARGS)/,/^}/ s/float8_pl(arg1, arg2)/arg1 + arg2/' "$t/float.c"; p=float;;
	dtoi4)		# truncates instead of rounding
		sed -i.bak '/^dtoi4(PG_FUNCTION_ARGS)/,/^}/ s/num = rint(num);/num = trunc(num);/' "$t/float.c"; p=float;;
	errsave)	# an error that is not reported
		sed -i.bak 's/if (!errstart_cold(ERROR, domain))/return false;\n\tif (0)/' "$t/plllvm_backend_bc.c"; p=stamp;;
	*) echo "no mutant $3" >&2; exit 1;;
	esac
	if cmp -s "$t/int.c" "$BB_PG_SRC/src/backend/utils/adt/int.c" && cmp -s "$t/float.c" "$BB_PG_SRC/src/backend/utils/adt/float.c" &&
	   cmp -s "$t/plllvm_backend_bc.c" src/plllvm_backend_bc.c; then echo "the mutation $3 did not apply" >&2; exit 1; fi
	read -r ID < src/plllvm_backend.info
	mi=`part int`; mf=`part float`; ms=`part stamp`
	case $p in
	int) compile "$t/int.c" "$t/int.bc"; mi=$t/int.bc;;
	float) compile "$t/float.c" "$t/float.bc"; mf=$t/float.bc;;
	stamp) compile "$t/plllvm_backend_bc.c" "$t/stamp.bc" -Isrc "-DPLLLVM_BACKEND_SOURCE=\"$ID\""; ms=$t/stamp.bc;;
	esac
	over_int=$mi over_float=$mf over_stamp=$ms
	"$BB_LLVM/bin/llvm-link" -o "$OUT" `parts`
	;;
*) echo "usage: backend-bc.sh check|build OUT|variant OUT NAME|mutant OUT NAME" >&2; exit 1;;
esac
