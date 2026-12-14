# plllvm/Makefile

MODULE_big = plllvm
# src/plllvm_types.c and src/plllvm_backend_bc.c are compiled to bitcode only
# (like llvmjit_types.c)
OBJS = $(patsubst %.c,%.o,$(filter-out src/plllvm_types.c src/plllvm_backend_bc.c,$(wildcard src/*.c))) \
	src/plllvm_error.o
EXTENSION = plllvm
DATA = plllvm--0.3.sql
PGFILEDESC = "plllvm - PL/LLVM procedural language"

# setup, features, kernels (examples/kernels/*.ll), fatal, teardown
REGRESS_FEATURES = plllvm_types \
		plllvm_jit \
		plllvm_basic \
		plllvm_validator \
		plllvm_errors \
		plllvm_lifecycle \
		plllvm_cache \
		plllvm_queryjit \
		plllvm_memory \
		plllvm_calls \
		plllvm_host_api \
		plllvm_ops \
		plllvm_spi \
		plllvm_array \
		plllvm_sessions
REGRESS_KERNELS = kernel_loop \
		kernel_fib \
		kernel_is_prime \
		kernel_mandelbrot \
		kernel_ledger \
		kernel_wordscan \
		kernel_lookup \
		kernel_nbody \
		kernel_revcomp \
		kernel_spectralnorm \
		kernel_rowudf \
		kernel_ispras
# PL/pgSQL only, with stock PL/pgSQL's output (installcheck-expr)
REGRESS_EXPR = expr_basic \
		expr_ops \
		expr_kernels \
		expr_collide \
		expr_bool
# the tests of the server's bitcode need it
REGRESS_BACKEND = $(if $(BACKEND_BC_WHY),,plllvm_backend plllvm_ops_state)
REGRESS = plllvm_setup $(REGRESS_FEATURES) $(REGRESS_BACKEND) $(REGRESS_KERNELS) expr_plugin \
	$(REGRESS_EXPR) expr_stats plllvm_fatal plllvm_teardown

# LANGUAGE plpgsql_jit, with PJ_LANG=plpgsql_jit (make installcheck-pj); the
# files run against stock PL/pgSQL's output.  REGRESS_PJ_ONCE runs in one
# variant only, REGRESS_PJ_OPT at opt level 3.
REGRESS_PJ = pj_language pj_basic pj_errors pj_guards pj_execute pj_casts pj_sessions \
		pj_control pj_kernels pj_ops pj_bounds pj_memory pj_boxed pj_abort pj_planfree pj_calls \
		pj_byref pj_udf pj_typmod pj_raise pj_array pj_case pj_into pj_elements pj_sql pj_sql_into pj_sql_dml pj_results pj_fors pj_records pj_trig pj_trig_events pj_trig_write
REGRESS_PJ_ONCE = pj_states pj_discard pj_execute_diff pj_arms pj_ctxraw pj_sql_once pj_fors_once \
		pj_sql_sessions pj_sessions_midcall pj_route
REGRESS_PJ_OPT = pj_kernels pj_ops

REGRESS_OPTS = --dbname=$(PL_TESTDB)

EXTRA_CLEAN = stage results-plpgsql src/plllvm_types.bc src/plllvm_types_stale.bc \
	src/plllvm_backend.bc src/plllvm_backend.d src/plllvm_backend.choice \
	src/plllvm_backend_stamp.h src/plllvm_types_backend.bc \
	src/plllvm_backend.info src/plllvm_backend_stale.bc src/plllvm_backend_corrupt.bc src/plllvm_backend_craft*.bc src/plllvm_backend_manifest*.bc src/plllvm_backend_mutant.bc

# PGXS of a meson-built server has empty LLVM_* variables
LLVM ?= /opt/homebrew/opt/llvm@22
LLVM_CONFIG ?= $(LLVM)/bin/llvm-config

PG_CPPFLAGS += $(shell $(LLVM_CONFIG) --cppflags)
PG_CXXFLAGS += $(shell $(LLVM_CONFIG) --cxxflags)

# the shared libLLVM, so that we and llvmjit use one LLVM image
SHLIB_LINK += -L$(LLVM)/lib -lLLVM -Wl,-rpath,$(LLVM)/lib

# no per-object bitcode for inlining (bitcode/plllvm/)
override with_llvm := no

ifdef NO_PGXS
# plllvm_fatal provokes FATAL errors in a second session
EXTRA_INSTALL = contrib/dblink
subdir = contrib/plllvm
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
PG_SRC ?= $(top_srcdir)
else
# in the thesis workspace, default to its PG 20devel build, not the first pg_config on PATH
THESIS_ROOT ?= $(abspath $(dir $(shell git rev-parse --path-format=absolute --git-common-dir 2>/dev/null))/..)
PG_CONFIG ?= $(firstword $(wildcard $(THESIS_ROOT)/code/install-jit/bin/pg_config) pg_config)
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
# the PG_SRC of the build that made the bitcode, so that make install after it
# needs no PG_SRC again
PG_SRC ?= $(or $(shell sed -n 2p src/plllvm_backend.choice 2>/dev/null),$(THESIS_ROOT)/code)
endif

# C++ code inside, link with the C++ compiler (as src/backend/jit/llvm)
override COMPILER = $(CXX) $(CXXFLAGS)

ifdef PG_SYSROOT
override CXXFLAGS += -isysroot $(PG_SYSROOT)
endif

#
# plllvm_types.bc, with core's flags for llvmjit_types.bc
# (src/backend/jit/llvm/meson.build).  PGXS's own %.bc rule would use the
# empty BITCODE_CFLAGS of a meson-built server.
#
PLLLVM_CLANG ?= $(LLVM)/bin/clang
# -fno-math-errno on every host: Darwin's clang has it by default, Linux's does
# not, and without it the bitcode of float.c keeps a call of libm's sqrt() (and
# of pow, exp, sin ...) where the Mac's has llvm.sqrt etc., so that bitcode
# of one source differs with the build host.  float.c does not depend on errno:
# dsqrt() and the others test the result (isinf, isnan, 0.0) and its input as
# well, as its comments say, because "some platforms do not set errno".
PLLLVM_BCFLAGS = -O2 -flto=thin -emit-llvm -fno-strict-aliasing -fwrapv \
	-fno-math-errno -ffp-contract=off -Wno-ignored-attributes -Wno-empty-body
ifdef PG_SYSROOT
PLLLVM_BCFLAGS += -isysroot $(PG_SYSROOT)
endif

# the .bc and plllvm_jit.o must come from the same sources (see plllvm_host.h)
PLLLVM_TYPES_SRCS = src/plllvm_types.c src/plllvm_host.h
PLLLVM_TYPES_VERSION := $(shell cat $(PLLLVM_TYPES_SRCS) | cksum | cut -d' ' -f1)

all: src/plllvm_types.bc

src/plllvm_types.bc: $(PLLLVM_TYPES_SRCS)
	$(PLLLVM_CLANG) $(PLLLVM_BCFLAGS) $(CPPFLAGS) \
		-DPLLLVM_TYPES_VERSION=$(PLLLVM_TYPES_VERSION)U -c -o $@ $<

#
# plllvm_backend.bc, the bitcode of the functions the operator helpers of
# plllvm_types.bc call: int.c, int8.c and float.c of the server's source,
# which PG_SRC must hold, as PG_PIN says (tools/backend-bc.sh), with
# PostgreSQL's flags and the stamp of plllvm_backend_bc.c.  Where it cannot be
# built, make stops with the reason and the way out: PLLLVM_BACKEND_BC=none
# builds without it, and the helpers call the server's own functions as they
# are (exact, slower; a session reports it).  The choice, and with the
# bitcode the PG_SRC it was built from, are remembered in
# src/plllvm_backend.choice until make clean, so that make install after
# make PLLLVM_BACKEND_BC=none, or after make PG_SRC=..., acts on the same.
# BACKEND_BC_WHY is empty when the bitcode can be built.
#
# src/plllvm_backend_stamp.h tells plllvm_jit.o whether the build expects the
# file, and the sha256 of it and of plllvm_types.bc: a session checks the
# installed files against them before LLVM reads them, as LLVM's reader
# crashes on some damaged files.  It is written only when its content changes,
# and plllvm_jit.o depends on it.  A tool for sha256 is required.
#
PLLLVM_BACKEND_SRCS = utils/adt/int.c utils/adt/int8.c utils/adt/float.c
BACKEND_PARTS = src/plllvm_backend.d
BACKEND_CHOICE_FILE = src/plllvm_backend.choice
ifdef PLLLVM_BACKEND_BC
BACKEND_CHOICE = $(PLLLVM_BACKEND_BC)
else
BACKEND_CHOICE := $(or $(shell sed -n 1p $(BACKEND_CHOICE_FILE) 2>/dev/null),bitcode)
endif
BACKEND_STAMP_H = src/plllvm_backend_stamp.h
# exported, so that no path needs quoting on a command line; in the server's
# own tree (NO_PGXS) there is no installation to compare version and catalog
# version with, and only the sha256 of the three files is checked
export BB_PG_SRC = $(PG_SRC)
export BB_PG_VER = $(shell $(PG_CONFIG) --version 2>/dev/null)
export BB_CATHDR = $(if $(NO_PGXS),,$(includedir_server)/catalog/catversion.h)
export BB_CLANG = $(PLLLVM_CLANG)
export BB_LLVM = $(LLVM)
export BB_BCFLAGS = $(PLLLVM_BCFLAGS)
export BB_CPPFLAGS = $(CPPFLAGS)
export BB_PARTS = $(BACKEND_PARTS)
export BB_SRCS = $(PLLLVM_BACKEND_SRCS)
ifeq ($(BACKEND_CHOICE),none)
BACKEND_BC_WHY = PLLLVM_BACKEND_BC=none
else
# make 3.81 does not pass exports to $(shell)
BACKEND_BC_WHY := $(shell BB_PG_SRC='$(subst ','\'',$(PG_SRC))' BB_PG_VER='$(BB_PG_VER)' BB_CATHDR='$(BB_CATHDR)' BB_SRCS='$(PLLLVM_BACKEND_SRCS)' ./tools/backend-bc.sh check 2>&1)
endif

all: src/plllvm_backend.bc $(BACKEND_STAMP_H)

ifeq ($(BACKEND_BC_WHY),)
src/plllvm_backend.bc: $(wildcard $(addprefix $(PG_SRC)/src/backend/,$(PLLLVM_BACKEND_SRCS))) \
		src/plllvm_backend_bc.c src/plllvm_host.h PG_PIN tools/backend-bc.sh Makefile
	./tools/backend-bc.sh build $@

# for the plllvm_backend test: another stamp, a truncated file, stamps with a
# constant of another type, and types files with such a list of operators
BACKEND_TEST_BCS = $(addprefix src/plllvm_backend_,$(addsuffix .bc,stale corrupt \
	craft1 craft2 craft3 craft4 craft5 craft6 craft7 craft8 craft9 craft10 \
	manifest1 manifest2 manifest3 manifest4 manifest5 manifest6))
$(BACKEND_TEST_BCS): src/plllvm_backend.bc src/plllvm_types.bc
	./tools/backend-bc.sh variant $@ $(patsubst src/plllvm_backend_%.bc,%,$@)

installcheck: $(BACKEND_TEST_BCS)
else
src/plllvm_backend.bc: FORCE
ifeq ($(BACKEND_CHOICE),none)
	@rm -f $@ src/plllvm_backend.info
	@echo "plllvm: no plllvm_backend.bc (PLLLVM_BACKEND_BC=none): the operators call the server's own functions as they are"
else ifeq ($(BACKEND_CHOICE),bitcode)
	@echo "plllvm: cannot build plllvm_backend.bc ($(BACKEND_BC_WHY)); give PG_SRC=<this server's source>, or PLLLVM_BACKEND_BC=none for slower operators (remembered until make clean)" >&2; exit 1
else
	@echo "plllvm: PLLLVM_BACKEND_BC is none or bitcode, not '$(BACKEND_CHOICE)'" >&2; exit 1
endif
endif

.PHONY: FORCE
FORCE:

# the choice (and PG_SRC with the bitcode), written when it changes, and
# checked here and not at parse time, so that make clean always works
$(BACKEND_CHOICE_FILE): FORCE
	@case '$(BACKEND_CHOICE)' in none|bitcode) ;; \
	  *) echo "plllvm: PLLLVM_BACKEND_BC is none or bitcode, not '$(BACKEND_CHOICE)'" >&2; exit 1;; esac
	@printf '%s\n%s\n' '$(BACKEND_CHOICE)' '$(if $(filter none,$(BACKEND_CHOICE)),,$(PG_SRC))' > $@.new; \
	  if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi

# 0 or 1, and the checksum of the file built; replaced only when it changes
SHA256SUM := $(shell if command -v shasum > /dev/null 2>&1; then echo 'shasum -a 256'; \
	elif command -v sha256sum > /dev/null 2>&1; then echo sha256sum; fi)

$(BACKEND_STAMP_H): src/plllvm_backend.bc src/plllvm_types.bc $(BACKEND_CHOICE_FILE)
	@[ -n '$(SHA256SUM)' ] || { echo "plllvm: neither shasum nor sha256sum is installed" >&2; exit 1; }
	@t=`$(SHA256SUM) < src/plllvm_types.bc | cut -d' ' -f1`; \
	if [ "`sed -n 1p $(BACKEND_CHOICE_FILE)`" = none ]; then e=0; s=; \
	else e=1; s=`$(SHA256SUM) < src/plllvm_backend.bc | cut -d' ' -f1`; fi; \
	[ -n "$$t" ] && { [ $$e = 0 ] || [ -n "$$s" ]; } || { echo "plllvm: no sha256 of the bitcode" >&2; exit 1; }; \
	printf '#define PLLLVM_BACKEND_EXPECTED %s\n#define PLLLVM_BACKEND_SHA256 "%s"\n#define PLLLVM_TYPES_SHA256 "%s"\n' $$e "$$s" "$$t" > $@.new; \
	if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi

# PGXS sets CPPFLAGS with override, so a plain += would be ignored
src/plllvm_jit.o: override CPPFLAGS += -DPLLLVM_TYPES_VERSION=$(PLLLVM_TYPES_VERSION)U
src/plllvm_jit.o: $(PLLLVM_TYPES_SRCS) $(BACKEND_STAMP_H)

# the .bc of slightly different sources, for the plllvm_types test
src/plllvm_types_stale.bc: $(PLLLVM_TYPES_SRCS)
	{ cat $<; echo '/* stale */'; } > $@.tmp
	$(PLLLVM_CLANG) $(PLLLVM_BCFLAGS) $(CPPFLAGS) -Isrc \
		-DPLLLVM_TYPES_VERSION=`cat $@.tmp src/plllvm_host.h | cksum | cut -d' ' -f1`U \
		-x c -c -o $@ $@.tmp
	rm -f $@.tmp

installcheck: src/plllvm_types_stale.bc

install: install-types install-build-info
uninstall: uninstall-types

.PHONY: install-types uninstall-types install-build-info

# the bitcode of the server's functions when it was built; an older installed
# one is removed otherwise, or a session would load it (and so is the types
# file of the copies of an older build).  A file is replaced by a rename, so
# that no session sees it missing or half written.
install-types install-build-info: src/plllvm_backend.bc
install-types: src/plllvm_types.bc
	$(MKDIR_P) '$(DESTDIR)$(pkglibdir)/plllvm'
	rm -f '$(DESTDIR)$(pkglibdir)/plllvm/'plllvm_types_*.bc
	$(INSTALL_DATA) src/plllvm_types.bc '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_types.bc.new'
	mv -f '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_types.bc.new' '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_types.bc'
	if [ -f src/plllvm_backend.bc ]; then \
	  $(INSTALL_DATA) src/plllvm_backend.bc '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc.new' && \
	  mv -f '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc.new' '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc'; \
	else rm -f '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc'; fi

# ties an installation to its sources, for the benchmarks
install-build-info: install-lib install-types
	{ echo "git_head=`git rev-parse HEAD`"; \
	  echo "git_dirty=`git status --porcelain --untracked-files=no | wc -l | tr -d ' '`"; \
	  echo "plllvm_sha256=`$(SHA256SUM) < '$(DESTDIR)$(pkglibdir)/$(MODULE_big)$(DLSUFFIX)' | cut -d' ' -f1`"; \
	  echo "types_bc_sha256=`$(SHA256SUM) < '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_types.bc' | cut -d' ' -f1`"; \
	  if [ -f src/plllvm_backend.bc ]; then \
	    echo "backend_bc_sha256=`$(SHA256SUM) < '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc' | cut -d' ' -f1`"; \
	    echo "backend_bc_source=`head -n 1 src/plllvm_backend.info`"; \
	  else echo "backend_bc_source=none"; fi; \
	} > '$(DESTDIR)$(pkglibdir)/plllvm/build-info.txt'

uninstall-types:
	rm -f '$(DESTDIR)$(pkglibdir)/plllvm/plllvm_types.bc' \
		'$(DESTDIR)$(pkglibdir)/plllvm/'plllvm_types_*.bc \
		'$(DESTDIR)$(pkglibdir)/plllvm/plllvm_backend.bc' \
		'$(DESTDIR)$(pkglibdir)/plllvm/build-info.txt'
	rmdir '$(DESTDIR)$(pkglibdir)/plllvm' 2>/dev/null || true

plllvm.typedefs: $(OBJS)
	./typedefs_gen.py

ifndef NO_PGXS

#
# Development in the thesis workspace: a cluster on PLLLVM_PORT that loads
# the extension from ./stage, so the PostgreSQL installation stays clean.
#
PLLLVM_PORT ?= 5447
PLLLVM_DATA ?= $(THESIS_ROOT)/scratch/plllvm/data-$(PLLLVM_PORT)
STAGE = $(CURDIR)/stage

# PLLLVM_PORT= (empty) leaves installcheck to PGHOST/PGPORT
ifneq ($(PLLLVM_PORT),)
REGRESS_OPTS += --host=/tmp --port=$(PLLLVM_PORT)
installcheck: port-ok
endif

# install-perf is for measurements only (workspace rule W4)
ifneq ($(findstring /install-perf/,$(bindir)/),)
ifneq ($(MEASURE),1)
$(error install-perf needs MEASURE=1)
endif
ifeq ($(wildcard $(THESIS_ROOT)/scratch/measure.lock),)
$(error MEASURE=1 needs $(THESIS_ROOT)/scratch/measure.lock)
endif
endif

.PHONY: port-ok doctor stage cluster-init cluster-start cluster-stop pgindent \
	installcheck-discard installcheck-opt installcheck-hazard installcheck-plpgsql \
	installcheck-expr installcheck-pj installcheck-pj-once installcheck-pj-opt installcheck-pj-fdw \
	installcheck-plpgsql-pj installcheck-ops check-pj-ir check-pj-cmodule pl-drift verify check-host-api kernels check-kernels

# 5432, 5433 belong to pg-claude, 5444 to the perf cluster
port-ok:
	@case "$(PLLLVM_PORT)" in 5432|5433|5444) \
	  echo "port $(PLLLVM_PORT) is reserved" >&2; exit 1;; esac

doctor: all
	@. ./PG_PIN; rc=0; \
	v=`$(PG_CONFIG) --version`; \
	[ "$$v" = "$$PG_VERSION" ] || { echo "pg_config is $$v, want $$PG_VERSION"; rc=1; }; \
	cv=`awk '/define CATALOG_VERSION_NO/ {print $$3}' '$(includedir_server)/catalog/catversion.h'`; \
	[ "$$cv" = "$$PG_CATVERSION" ] || { echo "catversion is $$cv, want $$PG_CATVERSION ($$PG_COMMIT)"; rc=1; }; \
	lv=`$(LLVM_CONFIG) --version`; \
	[ "$${lv%%.*}" = "$$LLVM_MAJOR" ] || { echo "llvm-config is $$lv, want $$LLVM_MAJOR"; rc=1; }; \
	brew list --pinned | grep -qx "$$LLVM_BREW" || { echo "$$LLVM_BREW is not pinned"; rc=1; }; \
	ours=`otool -L $(MODULE_big)$(DLSUFFIX) | awk '/libLLVM/ {print $$1}'`; \
	theirs=`otool -L '$(pkglibdir)/llvmjit$(DLSUFFIX)' | awk '/libLLVM/ {print $$1}'`; \
	[ -n "$$ours" -a "$$ours" = "$$theirs" ] || { echo "libLLVM is '$$ours', llvmjit has '$$theirs'"; rc=1; }; \
	[ $$rc = 0 ] && echo "doctor: $$v (catversion $$cv), LLVM $$lv (pinned), $$ours"; \
	if [ -f src/plllvm_backend.bc ]; then echo "doctor: backend bitcode, `head -n 1 src/plllvm_backend.info`"; \
	else echo "doctor: no backend bitcode: the operators call the server's own functions as they are"; fi; \
	exit $$rc

# rm first: overwriting a file that a backend has mapped can crash it
stage: all
	$(MKDIR_P) '$(STAGE)/share/extension' '$(STAGE)/lib/plllvm'
	cp $(EXTENSION).control $(DATA) '$(STAGE)/share/extension/'
	rm -f '$(STAGE)/lib/$(MODULE_big)$(DLSUFFIX)' '$(STAGE)/lib/plllvm/'plllvm_types_*.bc
	cp $(MODULE_big)$(DLSUFFIX) '$(STAGE)/lib/'
	cp src/plllvm_types.bc '$(STAGE)/lib/plllvm/plllvm_types.bc.new'
	mv -f '$(STAGE)/lib/plllvm/plllvm_types.bc.new' '$(STAGE)/lib/plllvm/plllvm_types.bc'
	if [ -f src/plllvm_backend.bc ]; then \
	  cp src/plllvm_backend.bc '$(STAGE)/lib/plllvm/plllvm_backend.bc.new' && \
	  mv -f '$(STAGE)/lib/plllvm/plllvm_backend.bc.new' '$(STAGE)/lib/plllvm/plllvm_backend.bc'; \
	else rm -f '$(STAGE)/lib/plllvm/plllvm_backend.bc'; fi

cluster-init: port-ok
	$(MKDIR_P) '$(dir $(PLLLVM_DATA))'
	'$(bindir)/initdb' -D '$(PLLLVM_DATA)' -A trust -E UTF8 --locale=C --no-sync --no-instructions
	printf "port = $(PLLLVM_PORT)\nunix_socket_directories = '/tmp'\nlisten_addresses = ''\njit = on\ninclude_if_exists = 'stage.conf'\n" \
	  >> '$(PLLLVM_DATA)/postgresql.conf'

# stage.conf is written at each start, so the cluster serves the ./stage of
# the checkout (or worktree) that started it.  The first hit wins in both
# paths, and the installation ($system) may hold an older plllvm.control.
cluster-start: port-ok
	printf "extension_control_path = '$(STAGE)/share:\$$system'\ndynamic_library_path = '$(STAGE)/lib:\$$libdir'\n" \
	  > '$(PLLLVM_DATA)/stage.conf'
	'$(bindir)/pg_ctl' -D '$(PLLLVM_DATA)' -l '$(PLLLVM_DATA).log' -w start

cluster-stop:
	'$(bindir)/pg_ctl' -D '$(PLLLVM_DATA)' -w -m fast stop

# call sites under cache flushes; plllvm_cache has an alternative output
installcheck-discard:
	$(MAKE) installcheck REGRESS='plllvm_setup plllvm_calls plllvm_cache' \
		PGOPTIONS='-c debug_discard_caches=1'

OPS_PGOPTIONS ?=

# the operators and the kernels at the other opt levels, against the same
# expected output
installcheck-opt:
	$(MAKE) installcheck REGRESS='plllvm_setup plllvm_ops $(REGRESS_KERNELS)' \
		PGOPTIONS='-c plllvm.opt_level=0'
	$(MAKE) installcheck REGRESS='plllvm_setup plllvm_ops $(REGRESS_KERNELS)' \
		PGOPTIONS='-c plllvm.opt_level=3'

#
# The expression tests against the same expected output, interpreted and
# compiled: at O0 and O2, and taken at the first evaluation.  expr_stats
# checks that compiled code ran where it should.  Under cache flushes every
# evaluation plans again (tens of ms each) and gets a new ExprState, which
# never reaches its second evaluation; so that variant runs only
# expr_stats, taken at the first evaluation.
#
EXPR_JIT = -c session_preload_libraries=plllvm -c plllvm.expr_jit=on

installcheck-expr:
	$(MAKE) installcheck REGRESS='plllvm_setup $(REGRESS_EXPR) expr_stats'
	$(MAKE) installcheck REGRESS='plllvm_setup $(REGRESS_EXPR) expr_stats' \
		PGOPTIONS='$(EXPR_JIT) -c plllvm.expr_opt_level=0'
	$(MAKE) installcheck REGRESS='plllvm_setup $(REGRESS_EXPR) expr_stats' \
		PGOPTIONS='$(EXPR_JIT) -c plllvm.expr_opt_level=2'
	$(MAKE) installcheck REGRESS='plllvm_setup $(REGRESS_EXPR) expr_stats' \
		PGOPTIONS='$(EXPR_JIT) -c plllvm.expr_opt_level=2 -c plllvm.expr_eager=on'
	$(MAKE) installcheck REGRESS='plllvm_setup expr_stats' \
		PGOPTIONS='$(EXPR_JIT) -c plllvm.expr_opt_level=2 -c plllvm.expr_eager=on -c debug_discard_caches=1'

# tests that crash the server when their fix regresses, so never part of
# installcheck: only on a throwaway cluster, with PLLLVM_PORT given
installcheck-hazard: port-ok
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "installcheck-hazard needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	$(MAKE) installcheck REGRESS='plllvm_setup plllvm_hazard'
	PJ_LANG=plpgsql_jit $(MAKE) installcheck REGRESS='plllvm_setup pj_setup pj_hazard' \
		PGOPTIONS='-c session_preload_libraries=plllvm'

#
# PostgreSQL's PL/pgSQL tests (src/pl/plpgsql and the core plpgsql test),
# without plllvm and then with it loaded: plllvm.expr_jit off, on, and on
# taken at the first evaluation.  No run of a full suite has the slot taken
# with plllvm.expr_jit off: plpgsql_jit lends the slot and gives it back, so
# installcheck-plpgsql-pj runs with it free.  That state is covered by
# expr_plugin (in installcheck), where expression JIT is set off after it took
# the slot ("off again", and the state after RESET).  Each run must give the
# output of the first, and with plllvm.expr_jit on a loop must have run
# compiled.  test_setup creates a tablespace, which outlives its database, so
# this is for a throwaway cluster only.  With plllvm in shared_preload_libraries
# the first run has it loaded too, and compares nothing against stock
# PL/pgSQL.
#
PG_BUILD ?= $(THESIS_ROOT)/code/build-jit
PLPGSQL_TESTS = plpgsql_array plpgsql_cache plpgsql_call plpgsql_control \
	plpgsql_copy plpgsql_domain plpgsql_misc plpgsql_record plpgsql_simple \
	plpgsql_transaction plpgsql_trap plpgsql_trigger plpgsql_varprops
PLPGSQL_LOAD = -c session_preload_libraries=plllvm

# the core tests of installcheck-plpgsql-pj: plpgsql, and those with trigger
# functions, which need test_setup and nothing else of the schedule
PJPL_CORE = plpgsql triggers generated_stored generated_virtual updatable_views

# $(call plpgsql_suite,name,PGOPTIONS)
plpgsql_suite = \
	export PGOPTIONS='$(2)' && \
	$(MKDIR_P) results-plpgsql/$(1)/pl results-plpgsql/$(1)/core && \
	$(pg_regress_installcheck) --host=/tmp --port=$(PLLLVM_PORT) \
		--inputdir=$(PG_SRC)/src/pl/plpgsql/src --outputdir=results-plpgsql/$(1)/pl \
		--dbname=pl_regression $(PLPGSQL_TESTS) && \
	'$(bindir)/psql' -X -q -h /tmp -p $(PLLLVM_PORT) -d postgres \
		-c 'DROP DATABASE IF EXISTS regression' \
		-c 'DROP DATABASE IF EXISTS regression_utf8' \
		-c 'DROP TABLESPACE IF EXISTS regress_tblspace' && \
	$(pg_regress_installcheck) --host=/tmp --port=$(PLLLVM_PORT) \
		--inputdir=$(PG_SRC)/src/test/regress --dlpath=$(PG_BUILD)/src/test/regress \
		--outputdir=results-plpgsql/$(1)/core --dbname=regression test_setup plpgsql

# $(call plpgsql_fired,PGOPTIONS), in pl_regression as the suite left it
plpgsql_fired = \
	r=`PGOPTIONS='$(1)' '$(bindir)/psql' -X -q -At -h /tmp -p $(PLLLVM_PORT) -d pl_regression \
		-c 'CREATE EXTENSION plllvm' \
		-c 'DO $$$$ DECLARE s int := 0; BEGIN FOR i IN 1..10 LOOP s := s + i; END LOOP; END $$$$' \
		-c "SELECT state = 'active' AND installed > 0 AND failures = 0 FROM plllvm_expr_stats()"` && \
	[ "$$r" = t ] || { echo 'plllvm did not compile with $(1)' >&2; exit 1; }

installcheck-plpgsql: port-ok
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "installcheck-plpgsql needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	rm -rf results-plpgsql
	$(call plpgsql_suite,base,)
	$(call plpgsql_suite,off,$(PLPGSQL_LOAD))
	$(call plpgsql_suite,on,$(PLPGSQL_LOAD) -c plllvm.expr_jit=on)
	$(call plpgsql_fired,$(PLPGSQL_LOAD) -c plllvm.expr_jit=on)
	$(call plpgsql_suite,eager,$(PLPGSQL_LOAD) -c plllvm.expr_jit=on -c plllvm.expr_eager=on)
	$(call plpgsql_fired,$(PLPGSQL_LOAD) -c plllvm.expr_jit=on -c plllvm.expr_eager=on)
	for m in off on eager; do \
	  diff -r results-plpgsql/base/pl/results results-plpgsql/$$m/pl/results && \
	  diff -r results-plpgsql/base/core/results results-plpgsql/$$m/core/results || exit 1; \
	done

#
# LANGUAGE plpgsql_jit: the pj_ files create their functions in the language
# of :pj_lang, plpgsql unless PJ_LANG says otherwise, so one expected output
# is stock PL/pgSQL's.  Every variant has plllvm preloaded: pj_expect takes a
# session without plllvm.plpgsql_jit for stock.  Under cache flushes only
# pj_guards, pj_array and pj_stats run, as installcheck-expr does with
# expr_stats.
#
PJ_FIXTURE = plllvm_setup pj_setup

# $(call pj_run,PGOPTIONS,files)
pj_run = PJ_LANG=plpgsql_jit $(MAKE) installcheck REGRESS='$(2)' PGOPTIONS='$(1)'

installcheck-pj: check-oracle
	$(call pj_run,$(PLPGSQL_LOAD) -c plllvm.plpgsql_jit=off,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)
	$(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_opt_level=0,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)
	$(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_opt_level=2,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)
	$(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_codegen=v1,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)
	$(call pj_run,$(EXPR_JIT) -c plllvm.expr_eager=on,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)
	$(call pj_run,$(PLPGSQL_LOAD) -c debug_discard_caches=1,$(PJ_FIXTURE) pj_guards pj_array pj_results pj_stats)
	$(call pj_run,$(PLPGSQL_LOAD) -c plllvm.debug_inject=pj_verify_route,$(PJ_FIXTURE) $(REGRESS_PJ) pj_stats)

# expected from plllvm, so not against stock
installcheck-pj-once: check-oracle
	@[ -z '$(REGRESS_PJ_ONCE)' ] || \
	  $(call pj_run,$(PLPGSQL_LOAD),$(PJ_FIXTURE) $(REGRESS_PJ_ONCE)) && \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.debug_inject=pj_verify_route,$(PJ_FIXTURE) pj_route)

# A foreign table of postgres_fdw (contrib), on a loopback server: skipped, with
# the reason, on an installation without it
installcheck-pj-fdw:
	@if [ -f '$(pkglibdir)/postgres_fdw$(DLSUFFIX)' ] && \
	    [ -f '$(datadir)/extension/postgres_fdw.control' ]; then \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.plpgsql_jit=off,$(PJ_FIXTURE) pj_sql_fdw) && \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_opt_level=0,$(PJ_FIXTURE) pj_sql_fdw) && \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_opt_level=2,$(PJ_FIXTURE) pj_sql_fdw) && \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_codegen=v1,$(PJ_FIXTURE) pj_sql_fdw) && \
	  $(call pj_run,$(EXPR_JIT) -c plllvm.expr_eager=on,$(PJ_FIXTURE) pj_sql_fdw); \
	else \
	  echo 'installcheck-pj-fdw: skipped, postgres_fdw is not installed (contrib)'; \
	fi

# no file needs it yet
installcheck-pj-opt:
	@[ -z '$(REGRESS_PJ_OPT)' ] || \
	  $(call pj_run,$(PLPGSQL_LOAD) -c plllvm.pj_opt_level=3,$(PJ_FIXTURE) $(REGRESS_PJ_OPT))

# The proof that the suites see a wrong operator: bitcode with one fault and
# the stamp of the real one must make the suites of the operators fail, and
# the real one must pass them.  For a throwaway cluster only: a wrong operator
# may fault
BACKEND_MUTANTS = int4mul float8pl dtoi4 errsave

.PHONY: check-backend-mutation check-backend-install

check-backend-mutation: port-ok src/plllvm_backend.bc
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "check-backend-mutation needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	@[ -z '$(BACKEND_BC_WHY)' ] || { echo "no backend bitcode: $(BACKEND_BC_WHY)" >&2; exit 1; }
	rc=0; for m in real $(BACKEND_MUTANTS); do \
	  bc=src/plllvm_backend.bc; killed=0; \
	  [ $$m = real ] || { ./tools/backend-bc.sh mutant src/plllvm_backend_mutant.bc $$m || exit 1; \
	    bc=src/plllvm_backend_mutant.bc; }; \
	  for t in plllvm_ops pj_ops expr_ops; do \
	    case $$t in \
	    pj_ops) env="$(PLPGSQL_LOAD)"; fix='$(PJ_FIXTURE)'; lang=plpgsql_jit;; \
	    expr_ops) env="$(EXPR_JIT) -c plllvm.expr_eager=on"; fix=plllvm_setup; lang=plpgsql;; \
	    *) env=; fix=plllvm_setup; lang=plpgsql;; esac; \
	    PJ_LANG=$$lang $(MAKE) installcheck REGRESS="$$fix $$t" \
	      PGOPTIONS="$$env -c plllvm.backend_bc_path=$(CURDIR)/$$bc" > /dev/null 2>&1; \
	    r=$$?; echo "$$m $$t: exit $$r"; \
	    [ $$r = 0 ] || killed=1; \
	    [ $$m != real ] || [ $$r = 0 ] || rc=1; \
	  done; \
	  [ $$m = real ] || [ $$killed = 1 ] || { echo "mutant $$m survives every suite"; rc=1; }; \
	done; exit $$rc

# What an installation can get wrong, on the staged one: the bitcode missing
# (a WARNING if the build made it, a LOG line if not) and, with it, one bit of
# it flipped (a WARNING, and no crash of LLVM's reader).  Throwaway cluster
# only: it changes ./stage for the length of the run.
check-backend-install: port-ok stage
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "check-backend-install needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	sh tools/backend-install-check.sh '$(bindir)/psql' $(PLLLVM_PORT) '$(STAGE)/lib/plllvm/plllvm_backend.bc' \
	  $(if $(BACKEND_BC_WHY),none,bitcode)

# The edge cases of the operators (host API, Stage 1, plpgsql_jit) at the opt
# levels 0, 2 and 3, with the server's own bitcode and without it
installcheck-ops:
	for ops in $(if $(BACKEND_BC_WHY),,'-c plllvm.backend_bc_path=') '-c plllvm.backend_bc_path=none'; do \
	  for o in 0 2 3; do \
	    $(MAKE) installcheck REGRESS='plllvm_setup plllvm_ops plllvm_ops_state' \
	      PGOPTIONS="$$ops -c plllvm.opt_level=$$o" || exit 1; \
	    $(MAKE) installcheck REGRESS='plllvm_setup expr_ops expr_stats plllvm_ops_state' \
	      PGOPTIONS="$(EXPR_JIT) $$ops -c plllvm.expr_eager=on -c plllvm.expr_opt_level=$$o" || exit 1; \
	    PJ_LANG=plpgsql_jit $(MAKE) installcheck REGRESS='$(PJ_FIXTURE) pj_ops plllvm_ops_state' \
	      PGOPTIONS="$(PLPGSQL_LOAD) $$ops -c plllvm.pj_opt_level=$$o" || exit 1; \
	  done; \
	done

#
# PG's PL/pgSQL tests with every LANGUAGE plpgsql changed to plpgsql_jit
# (a generated copy of the inputs) against the unchanged run.  Allowed
# differences, with their reason: tools/plpgsql_pj_allowed.diff.  Throwaway
# cluster only: the tests create roles and a tablespace.
#
PJPL = results-plpgsql-pj
PJPL_SWAP = perl -pe 's/\b(language\s+)(["\x27]?)plpgsql\2\b/$$1plpgsql_jit/gi'
PJPL_BACK = perl -0pe 's/plpgsql_jit/plpgsql/g; s/-- pj compiled count\n.*?\\o\n//s'

# each generated file ends by appending the compiled calls of its session
# to $PJ_COMPILED; the comparison drops these lines
define PJPL_TAIL
-- pj compiled count
RESET SESSION AUTHORIZATION;
\o | cat >> "$$PJ_COMPILED"
SELECT compiled_calls FROM plllvm_pj_stats();
\o
endef
export PJPL_TAIL

# $(call pjpl_inputs,dir,source dir,tests)
pjpl_inputs = \
	rm -rf $(1) && $(MKDIR_P) $(1)/sql $(1)/expected && \
	{ [ ! -d $(2)/data ] || cp -R $(2)/data $(1); } && \
	for t in $(3); do \
	  $(PJPL_SWAP) $(2)/sql/$$t.sql > $(1)/sql/$$t.sql && \
	  $(PJPL_SWAP) $(2)/expected/$$t.out > $(1)/expected/$$t.out && \
	  { echo; echo "$$PJPL_TAIL"; } >> $(1)/sql/$$t.sql || exit 1; done

# $(call pjpl_suite,name,PGOPTIONS,regress options,pl inputdir,core inputdir):
# the tests as installcheck-plpgsql's suites; a failed test shows in the diff
# against base, not here
pjpl_suite = \
	export PGOPTIONS='$(2)' && \
	$(MKDIR_P) $(PJPL)/$(1)/pl $(PJPL)/$(1)/core && \
	{ export PJ_COMPILED=$(CURDIR)/$(PJPL)/$(1)/compiled.txt; \
		$(pg_regress_installcheck) --host=/tmp --port=$(PLLLVM_PORT) $(3) \
		--inputdir=$(4) --outputdir=$(PJPL)/$(1)/pl --dbname=pl_regression \
		$(PLPGSQL_TESTS) || true; } && \
	'$(bindir)/psql' -X -q -h /tmp -p $(PLLLVM_PORT) -d postgres \
		-c 'DROP DATABASE IF EXISTS regression' \
		-c 'DROP DATABASE IF EXISTS regression_utf8' \
		-c 'DROP TABLESPACE IF EXISTS regress_tblspace' && \
	$(pg_regress_installcheck) --host=/tmp --port=$(PLLLVM_PORT) $(3) \
		--inputdir=$(PG_SRC)/src/test/regress --dlpath=$(PG_BUILD)/src/test/regress \
		--outputdir=$(PJPL)/$(1)/core --dbname=regression test_setup && \
	{ export PJ_COMPILED=$(CURDIR)/$(PJPL)/$(1)/compiled.txt; \
		$(pg_regress_installcheck) --host=/tmp --port=$(PLLLVM_PORT) --use-existing \
		--inputdir=$(5) --dlpath=$(PG_BUILD)/src/test/regress \
		--outputdir=$(PJPL)/$(1)/core --dbname=regression $(PJPL_CORE) || true; }

installcheck-plpgsql-pj: port-ok
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "installcheck-plpgsql-pj needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	rm -rf $(PJPL)
	$(call pjpl_inputs,$(PJPL)/in/pl,$(PG_SRC)/src/pl/plpgsql/src,$(PLPGSQL_TESTS))
	$(call pjpl_inputs,$(PJPL)/in/core,$(PG_SRC)/src/test/regress,$(PJPL_CORE))
	$(call pjpl_suite,base,,,$(PG_SRC)/src/pl/plpgsql/src,$(PG_SRC)/src/test/regress)
	$(call pjpl_suite,off,$(PLPGSQL_LOAD) -c plllvm.plpgsql_jit=off,--load-extension=plllvm,$(PJPL)/in/pl,$(PJPL)/in/core)
	$(call pjpl_suite,on,$(PLPGSQL_LOAD),--load-extension=plllvm,$(PJPL)/in/pl,$(PJPL)/in/core)
	rc=0; for m in off on; do \
	  n=`perl -ne '$$s += $$1 if /^\s*(\d+)\s*$$/; END {print $$s + 0}' $(PJPL)/$$m/compiled.txt`; \
	  echo "installcheck-plpgsql-pj: $$m ran $$n calls compiled (a lower bound: a reconnect starts a new session)"; \
	  [ $$m != off ] || [ $$n = 0 ] || { echo "installcheck-plpgsql-pj: compiled calls with the handler off" >&2; rc=1; }; \
	  [ $$m = off ] || [ $$n != 0 ] || { echo "installcheck-plpgsql-pj: nothing compiled with the handler on" >&2; rc=1; }; \
	  cp -r $(PJPL)/$$m $(PJPL)/$$m-back && \
	  for f in $(PJPL)/$$m-back/*/results/*.out; do $(PJPL_BACK) $$f > $$f.tmp && mv $$f.tmp $$f; done; \
	  diff -r -x regression.out -x regression.diffs -x compiled.txt -x '*.diff' $(PJPL)/base $(PJPL)/$$m-back \
	    | sed "s#$(PJPL)/##g; s#$$m-back#MODE#g; s#'\*\.diff'#*.diff#" > $(PJPL)/$$m.diff; \
	  grep -v '^#' tools/plpgsql_pj_allowed.diff | diff - $(PJPL)/$$m.diff > /dev/null || \
	    { echo "installcheck-plpgsql-pj: $$m differs from base, see $(PJPL)/$$m.diff" >&2; rc=1; }; \
	done; exit $$rc

# The optimized IR of plpgsql_jit loop and is_prime against the hand-written
# kernels: no local slot, no call but the poll, at most 1.5 times the
# instructions of the loop.  OPS_PGOPTIONS reaches the sessions of this and of
# the fuzzer.  The operators must be the server's own, inlined, and none may
# be left as a call, so there is nothing to check without the bitcode.
check-pj-ir: port-ok
	@if [ -n '$(BACKEND_BC_WHY)' ]; then \
	  echo 'check-pj-ir: skipped, no backend bitcode ($(BACKEND_BC_WHY))'; \
	else \
	  python3 -I tools/pj_ircheck.py --opt '$(LLVM)/bin/opt' --selftest && \
	  PGOPTIONS='$(OPS_PGOPTIONS)' python3 -I tools/pj_ircheck.py --psql '$(bindir)/psql' \
	    --host /tmp --port $(PLLLVM_PORT) --opt '$(LLVM)/bin/opt' --kernels examples/kernels \
	    --expect-backend; \
	fi

# Pins that load a C module (tools/pj_cmodule_pins.sh): skipped, with the
# reason printed, where no module can be built
check-pj-cmodule: port-ok
	sh tools/pj_cmodule_pins.sh '$(bindir)' $(PLLLVM_PORT)

# The functions of PostgreSQL that src/ re-implements still have the bodies
# they had when it was written (tools/pl-drift.txt)
pl-drift:
	python3 -I tools/pl-drift '$(PG_SRC)' tools/pl-drift.txt

# The differential fuzzer: N programs from SEED, as plpgsql and as plpgsql_jit
# at opt level 0 and 2, NREC recursive ones, NREF over text and numeric and
# NELEM of reads and stores of array elements, NSQL of PERFORM, SELECT INTO and
# statements for SPI, NDML of the same with INSERT, UPDATE and DELETE, NFORS of
# the same with FOR loops over a query, NTRIG of trigger functions, NROW of
# OUT parameters and composite results, in the throwaway database pj_fuzz.  A
# difference is reported by seed, with the program and both outputs in
# results-fuzz/.  Not part of installcheck or verify.  NCX programs of each of
# the flat and ref modes also have CASE and SELECT INTO (--cx).
PJ_FUZZ = python3 -I tools/pj_fuzz.py --pgoptions '$(OPS_PGOPTIONS)' --psql '$(bindir)/psql' --host /tmp --port $(PLLLVM_PORT)
N ?= 2000
NREC ?= 500
NREF ?= 500
NCX ?= 500
NELEM ?= 500
NSQL ?= 500
NDML ?= 500
NROW ?= 500
NFORS ?= 500
NTRIG ?= 500
SEED ?= 1

.PHONY: fuzz-pj check-pj-fuzz check-oracle

# plllvm.debug_inject = pj_verify_route acts only on a server with assertions
# (debug_assertions on); without them the oracle runs of the suites would pass
# without checking anything
check-oracle: port-ok
	@[ "`'$(bindir)/psql' -X -At -h /tmp -p $(PLLLVM_PORT) -d postgres -c 'SHOW debug_assertions'`" = on ] || \
	  { echo "check-oracle: the server has no assertions, so pj_verify_route checks nothing" >&2; exit 1; }

fuzz-pj: port-ok check-oracle
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "fuzz-pj needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	rm -rf results-fuzz
	rc=0; for o in 0 2; do \
	  $(PJ_FUZZ) \
	    --n $(N) --seed $(SEED) --opt-level $$o --out results-fuzz/O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode rec --n $(NREC) --seed $(SEED) --opt-level $$o --out results-fuzz/rec-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode ref --n $(NREF) --seed $(SEED) --opt-level $$o --out results-fuzz/ref-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --cx --floor 0.3 --n $(NCX) --seed $(SEED) --opt-level $$o --out results-fuzz/cx-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode ref --cx --floor 0.3 --n $(NCX) --seed $(SEED) --opt-level $$o --out results-fuzz/refcx-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode elem --n $(NELEM) --seed $(SEED) --opt-level $$o --out results-fuzz/elem-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode sql --n $(NSQL) --seed $(SEED) --opt-level $$o --out results-fuzz/sql-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode dml --n $(NDML) --seed $(SEED) --opt-level $$o --out results-fuzz/dml-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode fors --n $(NFORS) --seed $(SEED) --opt-level $$o --out results-fuzz/fors-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode trig --n $(NTRIG) --seed $(SEED) --opt-level $$o --out results-fuzz/trig-O$$o || rc=1; \
	  $(PJ_FUZZ) \
	    --mode row --n $(NROW) --seed $(SEED) --opt-level $$o --out results-fuzz/row-O$$o || rc=1; \
	done; \
	$(PJ_FUZZ) \
	  --n $(N) --seed $(SEED) --debug-inject pj_verify_route --out results-fuzz/route || rc=1; \
	exit $$rc

# The classes of the fuzzer on programs of known shape, and 300 programs with
# CASE and SELECT INTO, flat and ref, of which 15% of those that have the
# construct in the body must have run it compiled: seed 22:745 is
# stale-privilege (L2), seed 21:597 frame-mix ((g)); and frame_mix refuses a
# wrong value.  150 programs of element reads and stores must have no call
# of the executor in 90% of them, and deopt.  150 programs of statements for
# SPI must have run one in compiled code in 40% of them, and 30% of those that
# have SELECT INTO alone, and 150 programs of statements that write must have
# run one in 25% of them, and 150 programs with FOR loops over a query must
# have run SQL compiled in 40% of those that have one, and in 40% of those
# that have nothing but such loops, and 150 programs
# of OUT parameters and composite
# results must have compiled in 60% and deopted.  setup() drops and recreates
# the fuzz database, so the cluster must be a throwaway
check-pj-fuzz: port-ok
	@case "$(origin PLLLVM_PORT):$(PLLLVM_PORT)" in file:*|*:|*:544[2-5]) \
	  echo "check-pj-fuzz needs the PLLLVM_PORT of a throwaway cluster" >&2; \
	  exit 1;; esac
	python3 -I tools/pj_fuzz.py --selftest
	mkdir -p results-fuzz
	$(PJ_FUZZ) \
	  --seed 22 --start 745 --n 1 --opt-level 0 --out results-fuzz/unit > results-fuzz/unit.log; \
	  rc=$$?; cat results-fuzz/unit.log >&2; [ $$rc = 0 ] && \
	  grep -q 'stale-privilege=1 permissive=0 mismatch=0' results-fuzz/unit.log
	$(PJ_FUZZ) \
	  --mode rec --seed 21 --start 597 --n 1 --opt-level 2 --out results-fuzz/unit > results-fuzz/unit.log; \
	  rc=$$?; cat results-fuzz/unit.log >&2; [ $$rc = 0 ] && \
	  grep -q 'frame-mix=1 history=0 stale-privilege=0 permissive=0' results-fuzz/unit.log
	$(PJ_FUZZ) \
	  --mode rec --seed 33 --start 129 --n 1 --opt-level 0 --out results-fuzz/unit > results-fuzz/unit.log; \
	  rc=$$?; cat results-fuzz/unit.log >&2; [ $$rc = 0 ] && \
	  grep -q 'mismatch=0 frame-mix=0 history=1 ' results-fuzz/unit.log
	$(PJ_FUZZ) \
	  --cx --floor 0.3 --floor-cx 0.15 --seed 41 --n 300 --opt-level 0 --out results-fuzz/cx-flat > results-fuzz/cx-flat.log; \
	  rc=$$?; cat results-fuzz/cx-flat.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode ref --cx --floor 0.3 --floor-cx 0.15 --seed 41 --n 300 --opt-level 2 --out results-fuzz/cx-ref > results-fuzz/cx-ref.log; \
	  rc=$$?; cat results-fuzz/cx-ref.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode elem --seed 21 --n 150 --opt-level 0 --out results-fuzz/elem-O0 > results-fuzz/elem-O0.log; \
	  rc=$$?; cat results-fuzz/elem-O0.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode elem --seed 22 --n 150 --opt-level 2 --out results-fuzz/elem-O2 > results-fuzz/elem-O2.log; \
	  rc=$$?; cat results-fuzz/elem-O2.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode sql --seed 21 --n 150 --opt-level 0 --out results-fuzz/sql-O0 > results-fuzz/sql-O0.log; \
	  rc=$$?; cat results-fuzz/sql-O0.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode dml --seed 21 --n 150 --opt-level 0 --floor-dml 0.25 --out results-fuzz/dml-O0 > results-fuzz/dml-O0.log; \
	  rc=$$?; cat results-fuzz/dml-O0.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode fors --seed 21 --n 150 --opt-level 0 --out results-fuzz/fors-O0 > results-fuzz/fors-O0.log; \
	  rc=$$?; cat results-fuzz/fors-O0.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode trig --seed 21 --n 150 --opt-level 0 --out results-fuzz/trig-O0 > results-fuzz/trig-O0.log; \
	  rc=$$?; cat results-fuzz/trig-O0.log >&2; [ $$rc = 0 ]
	$(PJ_FUZZ) \
	  --mode row --seed 21 --n 150 --opt-level 0 --out results-fuzz/row-O0 > results-fuzz/row-O0.log; \
	  rc=$$?; cat results-fuzz/row-O0.log >&2; [ $$rc = 0 ]

#
# Every suite of a PR in order; the commit and each exit code go to
# results-verify.log, and a failure does not stop the rest.
#
VERIFY_LOG = results-verify.log

verify: port-ok
	@echo "plllvm `git rev-parse HEAD` dirty=`git status --porcelain --untracked-files=no | wc -l | tr -d ' '`" > $(VERIFY_LOG); \
	fail=0; \
	step() { echo "== $$*"; "$$@"; rc=$$?; echo "$$rc $$*" >> $(VERIFY_LOG); [ $$rc = 0 ] || fail=1; }; \
	step $(MAKE) all stage; \
	[ -d '$(PLLLVM_DATA)' ] || step $(MAKE) cluster-init; \
	'$(bindir)/pg_ctl' -D '$(PLLLVM_DATA)' status > /dev/null || step $(MAKE) cluster-start; \
	for t in installcheck installcheck-opt installcheck-ops installcheck-discard installcheck-hazard \
	  check-host-api pgindent doctor check-oracle installcheck-expr installcheck-plpgsql \
	  installcheck-pj installcheck-pj-once installcheck-pj-opt installcheck-pj-fdw installcheck-plpgsql-pj \
	  check-pj-ir check-pj-cmodule check-pj-fuzz pl-drift; do \
	  step $(MAKE) $$t; \
	  [ $$t != pgindent ] || step git diff --exit-code; \
	done; \
	$(if $(BACKEND_BC_WHY),,step $(MAKE) check-backend-mutation;) \
	step $(MAKE) check-backend-install; \
	step $(MAKE) cluster-stop; \
	exit $$fail

# runtime functions that only the inline helpers call
HOST_API_INTERNAL = plllvm_rt_site_call plllvm_rt_site_null plllvm_rt_array_access

# docs/host-api.ll declares every other plllvm_* name of plllvm_types.bc
check-host-api: src/plllvm_types.bc
	sed -n 's/^declare .*@\(plllvm_[a-z0-9_]*\)(.*/\1/p' docs/host-api.ll | sort -u > $@.ll
	rc=0; for t in $^; do \
	  $(LLVM)/bin/llvm-nm -j $$t | sed 's/^_//' | grep '^plllvm_' | \
	    grep -v -x -e plllvm_attr_template -e 'plllvm_types_.*' -e 'plllvm_pj_.*' $(addprefix -e ,$(HOST_API_INTERNAL)) | \
	    sort -u > $@.bc; \
	  diff $@.bc $@.ll || rc=1; \
	done; rm -f $@.bc $@.ll; exit $$rc

installcheck: check-host-api

#
# examples/kernels/<k>.ll from examples/kernels/src/<k>.c: unoptimised IR,
# which plllvm.opt_level optimises.  install-perf headers, so that no
# Assert() code goes in (nothing is installed there).  A fixed target and
# SDK version, so that an OS update does not change the files; the compile
# sets the session's triple anyway.
#
KERNEL_SRCS = $(wildcard examples/kernels/src/*.c)
KERNEL_INCLUDEDIR ?= $(THESIS_ROOT)/code/install-perf/include/postgresql/server
KERNEL_FLAGS = --target=arm64-apple-macosx15.0 -Xclang -target-sdk-version=15.0 \
	-O2 -Xclang -disable-llvm-passes -S -emit-llvm \
	-fno-strict-aliasing -fwrapv -ffp-contract=off -I'$(KERNEL_INCLUDEDIR)'
ifdef PG_SYSROOT
KERNEL_FLAGS += -isysroot $(PG_SYSROOT)
endif

# $(call kernel_ll,source,output)
kernel_ll = { echo '; GENERATED by "make kernels" from '$(1)' -- do not edit'; \
	$(PLLLVM_CLANG) $(KERNEL_FLAGS) -o - $(1); } > $(2).tmp && mv $(2).tmp $(2)

kernels: $(KERNEL_SRCS:examples/kernels/src/%.c=examples/kernels/%.ll)

examples/kernels/%.ll: examples/kernels/src/%.c
	$(call kernel_ll,$<,$@)

check-kernels:
	@rc=0; for c in $(KERNEL_SRCS); do \
	  k=`basename $$c .c`; \
	  $(call kernel_ll,$$c,check-kernels-$$k.ll) || exit 1; \
	  diff -q examples/kernels/$$k.ll check-kernels-$$k.ll || rc=1; \
	  rm -f check-kernels-$$k.ll; \
	done; exit $$rc

# pgindent and pg_bsd_indent of the PostgreSQL tree in the workspace
PGINDENT ?= $(THESIS_ROOT)/code/src/tools/pgindent/pgindent
PG_BSD_INDENT ?= $(firstword $(wildcard $(THESIS_ROOT)/code/build-*/src/tools/pg_bsd_indent/pg_bsd_indent))

# plllvm_jit.h is skipped for its extern "C" block, as core skips llvmjit.h
pgindent: plllvm.typedefs
	'$(PGINDENT)' --indent='$(PG_BSD_INDENT)' --typedefs=plllvm.typedefs \
		$(filter-out src/plllvm_jit.h,$(wildcard src/*.c src/*.h))

endif # NO_PGXS
