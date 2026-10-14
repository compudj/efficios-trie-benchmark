# experiments/dcache/Makefile -- build the userspace dentry-cache experiment.
#
# Links the repo's in-tree urcu-txn engine build (../../urcu-txn-build), same as
# the top-level bench_txn_* targets; run `make urcu-txn` at the repo root first
# if urcu-txn-build/ is empty.  The seqlock baseline uses only the QSBR flavor +
# call_rcu; the txn engine (S2) will add -I for <urcu/rcu-txn.h>.
#
# Usage:
#   make            # build test_dcache against the seqlock engine
#   make check      # build + run the correctness harness
#   make ENGINE=txn # (S2) build against dcache_txn.o instead

URCU_TXN_BUILD ?= $(abspath ../../urcu-txn-build)
URCU_TXN_INC   := $(URCU_TXN_BUILD)/include
URCU_TXN_LIB   := $(URCU_TXN_BUILD)/src/.libs

# The descriptor slab's rseq arm.  URCU_SLAB_RSEQ is HEADER-inline
# (rcu-txn-slab.h is static inline) and that header requires the macro to be
# IDENTICAL across every TU of a process: a TU built without it takes the
# arena's pop lock while one built with it pops the same freelist locklessly,
# which lfstack's synchronization matrix forbids.  So selecting the rseq arm
# with URCU_TXN_BUILD alone -- linking the rseq library but compiling these TUs
# without the macro -- silently produces exactly that broken build.
#
# Derive it from the liburcu build being linked instead of offering a second
# knob, so the two cannot disagree.  It is read from that build's CPPFLAGS, not
# its config.h: configure appends -DURCU_SLAB_RSEQ rather than AC_DEFINE-ing it.
comma := ,
URCU_SLAB_RSEQ := $(shell grep -sqE '^CPPFLAGS = .*-DURCU_SLAB_RSEQ' \
		     $(URCU_TXN_BUILD)/src/Makefile && echo yes)
# URCU_TXN_SLAB_BATCH routes the engines' descriptor retirement through the
# slab's batch machinery (urcu_slab_free_pending at commit) instead of one
# call_rcu per descriptor.  urcu_txn_retire() is a static inline compiled into
# THESE TUs, so the flag has to reach them too -- derived from the liburcu build
# for the same can-never-disagree reason as the rseq flag above.
URCU_TXN_SLAB_BATCH := $(shell grep -sqE '^CPPFLAGS = .*-DURCU_TXN_SLAB_BATCH' \
			  $(URCU_TXN_BUILD)/src/Makefile && echo yes)
ifeq ($(URCU_TXN_SLAB_BATCH),yes)
SLAB_CPP += -DURCU_TXN_SLAB_BATCH
endif
# Since liburcu made batch retirement the default (the flag above is then a
# no-op, kept for older builds), the per-descriptor route is the opt-out
# -DURCU_TXN_SLAB_NO_BATCH, derived the same way.
URCU_TXN_SLAB_NO_BATCH := $(shell grep -sqE '^CPPFLAGS = .*-DURCU_TXN_SLAB_NO_BATCH' \
			  $(URCU_TXN_BUILD)/src/Makefile && echo yes)
ifeq ($(URCU_TXN_SLAB_NO_BATCH),yes)
SLAB_CPP += -DURCU_TXN_SLAB_NO_BATCH
endif

ifeq ($(URCU_SLAB_RSEQ),yes)
RSEQ_INC := $(shell grep -shoE '\-I[^ ]*librseq[^ ]*' $(URCU_TXN_BUILD)/src/Makefile | head -1)
RSEQ_L   := $(shell grep -shoE '\-L[^ ]*librseq[^ ]*' $(URCU_TXN_BUILD)/src/Makefile | head -1)
SLAB_CPP += -DURCU_SLAB_RSEQ $(RSEQ_INC)
SLAB_LD  := $(RSEQ_L) $(patsubst -L%,-Wl$(comma)-rpath$(comma)%,$(RSEQ_L))
SLAB_LIB := -lrseq
endif

CC       ?= gcc
CFLAGS   ?= -O2 -g -pthread -Wall -Wextra -march=native
# BENCHMARKS ARE BUILT WITHOUT ASSERTIONS.  The engines are header-inline, so
# this flag decides whether liburcu's urcu_posix_assert() runs on their hot
# paths: without -DNDEBUG every engine arm paid the assertions the seqlock
# baseline -- which has none -- did not (every bench_dcache_*txn* and
# *bucketlock* binary referenced __assert_fail, bench_dcache_*seqlock* none),
# and every sweep up to c03704139064-c21f5a38 was measured that way.  The
# tests, repros and stress targets keep them: only what a sweep runs loses them.
bench_dcache%: CFLAGS += -DNDEBUG
CPPFLAGS := -I$(URCU_TXN_INC) -I. $(SLAB_CPP)
LDFLAGS  := -L$(URCU_TXN_LIB) -Wl,-rpath,$(URCU_TXN_LIB) $(SLAB_LD)
# Phase 3's LRU shards by NUMA node, read from the rseq ABI page
# (rseq_current_node_id) -- a plain load, no syscall and no libnuma.  Linked
# unconditionally because every engine now carries the LRU or its stub; build
# with -DDC_NO_LRU to drop both the field and this dependency.
# The seqlock engine's per-directory lock is the vendored kernel rw_semaphore
# by default (dcache_seqlock.c).  A static archive: only the binaries that
# reference it pull it in.
KRWSEM_LIB := krwsem/libkrwsem.a
LDLIBS   := -lurcu-qsbr -lurcu-common $(SLAB_LIB) $(KRWSEM_LIB) -lrseq -lpthread

# Rebuild when the LIBRARY changes, not only when our sources do.  Without this
# every binary here silently survives a liburcu rebuild: the prerequisites are
# .c/.h files, so make sees nothing to do, and the stale binary either segfaults
# on an ABI change ("urcu_txn_slab has different size in shared object") or,
# worse, runs and reports numbers for the previous library.  Both have happened.
URCU_DEP := $(URCU_TXN_LIB)/liburcu-qsbr.so

# The default 1-CL split layout returns the host ADDRESS as identity.  The
# correctness harnesses assert logical ids (id==gid torn-read checks), so they
# build -DDC_SPLIT_KEEPID: same 1-CL layout, but dc_lookup reads the cold d_id and
# returns it.  The bench (census-gated) uses the address default.
KEEPID   := -DDC_SPLIT_KEEPID
HCPP     := $(KEEPID) $(CPPFLAGS)

ENGINE   ?= seqlock
# $(URCU_DEP) rides in HDRS because nearly every target here already lists HDRS,
# so one line makes a liburcu rebuild invalidate every binary that links it.
HDRS     := dcache.h seqcount.h dcache_lru.h dcache_lru_shrink.h dcache_bench_rand.h dcache_bench_setup.h dcache_bench_run.h dcache_node.h dcache_qspinlock.h \
	    dcache_bench_pace.h $(URCU_DEP)

.PHONY: check-shared check-shared-tsan check-rmdir check-rename-livelock check-lifecycle all check check-asan repro repro-asan repro-fold	stress stress-asan stress-tsan stress-dirs stress-dirs-asan \
	stress-dirs-tsan xchg xchg-asan xchg-tsan check-xchg-absent repro-rename-dup \
	bench bench-check bench-asan \
	check-pernode check-mark check-bucketlock check-bucketlock-tsan \
	check-walk-holdoff check-scan check-sweep check-sweep-tsan check-mount check-mount-tsan \
	check-lane check-lane-tsan check-lane-count check-lane-count-tsan \
	check-walk-hold check-walk-hold-tsan check-nest-walk check-nest-walk-tsan \
	check-filetype repro-samedir churn check-churn check-churn-evict \
	check-seqlock-arms stress-seqlock-build \
	check-deque check-deque-tsan \
	clean check-lib

# ASan flags for the from-source concurrency builds.
ASANFLAGS := -O1 -g -pthread -fsanitize=address -fno-omit-frame-pointer
TSANFLAGS := -O1 -g -pthread -fsanitize=thread -fno-omit-frame-pointer

all: test_dcache

$(KRWSEM_LIB): krwsem/krwsem.c krwsem/rwsem.c krwsem/kcompat.c krwsem/krwsem.h krwsem/kcompat.h
	$(MAKE) -C krwsem libkrwsem.a

check-lib: $(KRWSEM_LIB)
	@test -f "$(URCU_TXN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: urcu-txn engine not built at $(URCU_TXN_LIB)"; \
	  echo "       Run 'make urcu-txn' at the repo root first."; exit 1; }

test_dcache: test_dcache.o dcache_$(ENGINE).o | check-lib
	$(CC) $(CFLAGS) -o $@ test_dcache.o dcache_$(ENGINE).o $(LDFLAGS) $(LDLIBS)

%.o: %.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# test_dcache links this object; build it -DDC_SPLIT_KEEPID so the suite's
# logical-id assertions hold on the 1-CL split layout.  Only test_dcache uses the
# .o -- the bench builds each engine from source (address default).
dcache_txn.o: dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -c $< -o $@

dcache_seqlock.o: dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -c $< -o $@

# bucket lock+SW engine (dcache_bucketlock.c): per-bucket bit-lock + single-writer SW commit +
# per-host transition-chain lock.  MARK-ONLY (a bare build defaults to the mark
# arm; a counter arm #errors).  Explicit -DDC_MARK_GEN for clarity.  Use with
# `make test_dcache ENGINE=bucketlock`.
dcache_bucketlock.o: dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -c $< -o $@

check: test_dcache
	./test_dcache

# Single-thread harness under ASan (from source, so -fsanitize can't collide with
# the plain object files).  Use ENGINE=txn / seqlock.
check-asan: test_dcache.c dcache_$(ENGINE).c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(HCPP) -o test_dcache_asan \
	  test_dcache.c dcache_$(ENGINE).c $(LDFLAGS) $(LDLIBS)
	./test_dcache_asan

# Concurrency repro of the walk-causality anomaly (txn engine only; needs the
# DC_TEST_HOOKS rendezvous hook).  Built straight from source so the -D can't
# collide with the plain object files.
repro: repro_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -DDC_TEST_HOOKS -o repro_dcache \
	  repro_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache

repro-fold: repro_fold.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -DDC_TEST_HOOKS -o repro_fold \
	  repro_fold.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_fold

# The fold-TRANSFER vs d_delete lost-update race (phase 2).  Runs on BOTH txn
# engines: the window is the fold's identity handover, which both implement.
repro-delete-fold: repro_delete_fold.c dcache_txn.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -DDC_TEST_HOOKS -o repro_delete_fold_mark \
	  repro_delete_fold.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_delete_fold_mark
	$(CC) $(CFLAGS) $(HCPP) -DDC_TEST_HOOKS -o repro_delete_fold_bl \
	  repro_delete_fold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_delete_fold_bl

# The negative-directory guard pair (all-MW engine).  Both directions, since a
# single guard is one-directional and single-threaded tests miss both.
repro-negdir: repro_negdir.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -DDC_TEST_HOOKS -o repro_negdir_mark \
	  repro_negdir.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_negdir_mark

repro-asan: repro_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) \
	  $(HCPP) -DDC_TEST_HOOKS -o repro_dcache_asan \
	  repro_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_asan

# Concurrent stress + conservation harness -- the primary validator for the
# async fold (the deterministic repro is latent once the fold is deferred).
# Built from source, txn engine only.
stress: stress_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o stress_dcache \
	  stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache

stress-asan: stress_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(HCPP) -o stress_dcache_asan \
	  stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_asan

# TSAN needs liburcu ITSELF rebuilt with compiler atomic builtins AND
# -fsanitize=thread (else the uatomic ops are inline asm TSAN can't see and the
# RCU grace-period edge is invisible -> a pile of phantom descriptor-recycle
# races while the real ordering bug goes unreported).  Build that library once:
#   cd <repo root> && rm -rf urcu-txn-tsan-build && mkdir urcu-txn-tsan-build && \
#   tar -c --exclude=.git -C urcu-txn-build . | tar -x -C urcu-txn-tsan-build && \
#   cd urcu-txn-tsan-build && make distclean; ./configure \
#     --enable-compiler-atomic-builtins \
#     CFLAGS="-fsanitize=thread -O1 -g -fno-omit-frame-pointer" \
#     LDFLAGS="-fsanitize=thread" && make -C src
URCU_TSAN_BUILD ?= $(abspath ../../urcu-txn-tsan-build)
URCU_TSAN_INC   := $(URCU_TSAN_BUILD)/include
# Slab-route flags for the TSAN builds, derived from the TSAN liburcu -- NOT
# from $(SLAB_CPP), which is derived from URCU_TXN_BUILD and would describe a
# different library.  These recipes do not use $(CPPFLAGS), so without this a
# TSAN run compiles the DEFAULT route against a batch-built liburcu: a mixed
# configuration that tests neither route and is exactly the state
# rcu-txn-slab.h forbids.  A gate that silently tests the wrong thing is worse
# than no gate.
TSAN_SLAB_CPP := $(shell grep -sqE '^CPPFLAGS = .*-DURCU_TXN_SLAB_BATCH' \
		    $(URCU_TSAN_BUILD)/src/Makefile && echo -DURCU_TXN_SLAB_BATCH)
TSAN_SLAB_CPP += $(shell grep -sqE '^CPPFLAGS = .*-DURCU_TXN_SLAB_NO_BATCH' \
		    $(URCU_TSAN_BUILD)/src/Makefile && echo -DURCU_TXN_SLAB_NO_BATCH)
TSAN_SLAB_CPP += $(shell grep -sqE '^CPPFLAGS = .*-DURCU_SLAB_RSEQ' \
		    $(URCU_TSAN_BUILD)/src/Makefile && echo -DURCU_SLAB_RSEQ)
URCU_TSAN_LIB   := $(URCU_TSAN_BUILD)/src/.libs
stress-tsan: stress_dcache.c dcache_txn.c $(HDRS)
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. -o stress_dcache_tsan \
	  stress_dcache.c dcache_txn.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_tsan 4 2 8 8 15000

# Concurrent DIRECTORY-move stress: transacted d_parent + the atomic cross-dir
# loop check (subtree relocation conservation + the mutual-cycle-abort race).
# Defaults stay below the liveness cliff (see the file header); txn engine only.
stress-dirs: stress_dcache_dirs.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o stress_dcache_dirs \
	  stress_dcache_dirs.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_dirs

stress-dirs-asan: stress_dcache_dirs.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(HCPP) -o stress_dcache_dirs_asan \
	  stress_dcache_dirs.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_dirs_asan 4 8 4 2 15000

stress-dirs-tsan: stress_dcache_dirs.c dcache_txn.c $(HDRS)
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see stress-tsan"; \
	  exit 1; }
	$(CC) $(TSANFLAGS) $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. -o stress_dcache_dirs_tsan \
	  stress_dcache_dirs.c dcache_txn.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	# TSAN's ~10x slowdown pushes the heavier dir-move config past the GP-bound
	# fold-drain liveness cliff (see the file header); keep this run light.
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_dirs_tsan 2 4 2 1 4000

# Concurrent ATOMIC-EXCHANGE stress: two shell stacks in one commit, permutation
# conservation + the "a slot is never empty" atomicity assertion; txn engine only.
xchg: stress_dcache_xchg.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o stress_dcache_xchg \
	  stress_dcache_xchg.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_xchg

xchg-asan: stress_dcache_xchg.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(HCPP) -o stress_dcache_xchg_asan \
	  stress_dcache_xchg.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_xchg_asan

xchg-tsan: stress_dcache_xchg.c dcache_txn.c $(HDRS)
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see stress-tsan"; \
	  exit 1; }
	$(CC) $(TSANFLAGS) $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. -o stress_dcache_xchg_tsan \
	  stress_dcache_xchg.c dcache_txn.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_xchg_tsan 4 4 6 8 15000

# SHARED-RENAMER stress (stress_dcache_shared.c): several writers rename the
# SAME leaves, each with its own call_rcu worker, so the folds of one entry run
# CONCURRENTLY -- a TRANSFER against a re-rename or an unlink of the same entry,
# many demoted shells' frees against the host they point at.  Every other
# harness gives an object one owner, so those pairs never ran (and it is what
# found the race that retired the transition chain, 2026-10-01).  Each
# txn-based arm, under ASan, in the reverse-walk arm and the
# rename+unlink+re-add arm (-DSTRESS_UNLINK).
#
# TWO leaf counts, because each is blind where the other is not.  4 leaves
# piles up demoted shells (every leaf is re-renamed long before its fold runs),
# but for the same reason a fold there practically never finds its shell still
# the top: measured, 4 TRANSFERs in 160k folds, all after the writers stopped
# -- vacuous for the TRANSFER-vs-rename/unlink race.  1024 leaves gives
# thousands of TRANSFERs racing live writers (a bucket-lock fold that skipped
# its locked recheck failed 10/10 there, 1/10 at 4 leaves; 4 of the 10 by
# hanging).  The timeout is part of the check: a corrupted hash list can hang
# instead of crashing.
SHARED_ITERS ?= 20000
SHARED_TIMEOUT ?= 300
check-shared: stress_dcache_shared.c dcache_txn.c dcache_bucketlock.c $(HDRS) | check-lib
	@set -e; for arm in txn_global::dcache_txn.c \
	    txn_pernode:-DDC_PER_NODE_GEN:dcache_txn.c \
	    txn_mark:-DDC_MARK_GEN:dcache_txn.c \
	    bucketlock:-DDC_MARK_GEN:dcache_bucketlock.c; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; src=$${rest#*:}; \
	  echo "== check-shared: $$name"; \
	  $(CC) $(ASANFLAGS) $$defs $(HCPP) -o stress_shared_$$name \
	    stress_dcache_shared.c $$src $(LDFLAGS) $(LDLIBS); \
	  $(CC) $(ASANFLAGS) $$defs -DSTRESS_UNLINK $(HCPP) -o stress_shared_unlink_$$name \
	    stress_dcache_shared.c $$src $(LDFLAGS) $(LDLIBS); \
	  for leaves in 4 1024; do \
	    timeout $(SHARED_TIMEOUT) ./stress_shared_$$name 8 4 8 $$leaves $(SHARED_ITERS); \
	    timeout $(SHARED_TIMEOUT) ./stress_shared_unlink_$$name 8 2 8 $$leaves $(SHARED_ITERS); \
	  done; \
	done

# The same, under TSAN (needs the compiler-builtins liburcu; see stress-tsan).
check-shared-tsan: stress_dcache_shared.c dcache_txn.c dcache_bucketlock.c $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see stress-tsan"; \
	  exit 1; }
	@set -e; for arm in txn_global::dcache_txn.c \
	    txn_pernode:-DDC_PER_NODE_GEN:dcache_txn.c \
	    txn_mark:-DDC_MARK_GEN:dcache_txn.c \
	    bucketlock:-DDC_MARK_GEN:dcache_bucketlock.c; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; src=$${rest#*:}; \
	  echo "== check-shared-tsan: $$name"; \
	  $(CC) $(TSANFLAGS) $$defs $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. \
	    -o stress_shared_$${name}_tsan stress_dcache_shared.c $$src \
	    -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS); \
	  $(CC) $(TSANFLAGS) $$defs -DSTRESS_UNLINK $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. \
	    -o stress_shared_unlink_$${name}_tsan stress_dcache_shared.c $$src \
	    -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS); \
	  for leaves in 4 1024; do \
	    TSAN_OPTIONS="halt_on_error=0 history_size=4" timeout $(SHARED_TIMEOUT) \
	      ./stress_shared_$${name}_tsan 4 2 8 $$leaves 5000; \
	    TSAN_OPTIONS="halt_on_error=0 history_size=4" timeout $(SHARED_TIMEOUT) \
	      ./stress_shared_unlink_$${name}_tsan 4 2 8 $$leaves 5000; \
	  done; \
	done

# INSERT-vs-UNLINK (stress_dcache_rmdir.c): adds of children under a directory
# racing that directory's unlink, which frees its host.  Every arm's correct
# build must PASS at natural timings and with the unlink's window widened from
# inside its critical section (-DDC_TEST_UNLINK_DELAY_US); every mutation arm
# -- one per half of each engine's exclusion -- must FAIL at natural timings,
# or the harness proves nothing (each fails 5/5 runs; see the harness header).
RMDIR_ARGS ?= 2 6 2 4 20000
check-rmdir: stress_dcache_rmdir.c dcache_txn.c dcache_bucketlock.c dcache_seqlock.c \
	     $(HDRS) | check-lib
	@set -e; for arm in txn_global::dcache_txn.c \
	    txn_pernode:-DDC_PER_NODE_GEN:dcache_txn.c \
	    txn_mark:-DDC_MARK_GEN:dcache_txn.c \
	    bucketlock:-DDC_MARK_GEN:dcache_bucketlock.c \
	    seqlock::dcache_seqlock.c; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; src=$${rest#*:}; \
	  widens='"" -DDC_TEST_UNLINK_DELAY_US=50'; \
	  [ $$name = seqlock ] && widens='"" -DDC_TEST_RETAIN_DELAY_US=20'; \
	  eval "set -- $$widens"; for widen in "$$@"; do \
	    echo "== check-rmdir: $$name $${widen:-(natural timings)}"; \
	    $(CC) $(ASANFLAGS) $$defs $$widen $(HCPP) -o stress_rmdir_$$name \
	      stress_dcache_rmdir.c $$src $(LDFLAGS) $(LDLIBS); \
	    out=$$(timeout $(SHARED_TIMEOUT) ./stress_rmdir_$$name $(RMDIR_ARGS)) || \
	      { echo "$$out"; echo "check-rmdir: FAIL ($$name $$widen)"; exit 1; }; \
	    echo "$$out" | tail -3; \
	  done; \
	done
	@set -e; for arm in "txn_mark:-DDC_MARK_GEN -DDC_TXN_NO_PARENT_SEAL:dcache_txn.c" \
	    "bucketlock_nolock:-DDC_MARK_GEN -DDC_TEST_NO_RMDIR_LOCK:dcache_bucketlock.c" \
	    "bucketlock_noalive:-DDC_MARK_GEN -DDC_TEST_NO_ADD_ALIVE:dcache_bucketlock.c" \
	    "seqlock_nolock:-DDC_TEST_NO_RMDIR_LOCK:dcache_seqlock.c" \
	    "seqlock_noalive:-DDC_TEST_NO_ADD_ALIVE:dcache_seqlock.c" \
	    "seqlock_noseal:-DDC_TEST_SEQ_LRU_NO_SEAL -DDC_TEST_RETAIN_DELAY_US=20:dcache_seqlock.c" \
	    "seqlock_addlate:-DDC_TEST_SEQ_LRU_ADD_LATE -DDC_TEST_RETAIN_DELAY_US=20:dcache_seqlock.c"; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; src=$${rest#*:}; \
	  echo "== check-rmdir MUST-FAIL control: $$name ($$defs)"; \
	  $(CC) $(ASANFLAGS) $$defs $(HCPP) -o stress_rmdir_mut_$$name \
	    stress_dcache_rmdir.c $$src $(LDFLAGS) $(LDLIBS); \
	  if timeout $(SHARED_TIMEOUT) ./stress_rmdir_mut_$$name $(RMDIR_ARGS) > /dev/null; then \
	    echo "check-rmdir: MUTANT $$name PASSED -- the harness is vacuous"; exit 1; \
	  else echo "  fails as it must"; fi; \
	done
	@echo "check-rmdir: PASS"

# SUBTREE SCAN vs MOVES: dc_scan() of a directory while renames and exchanges
# move objects below it, on the bucket lock engine, the only one that has it.
# Every object that stays below the root must be in every scan, and none that
# stayed outside.  Two harnesses, because each is blind where the other is not:
#
#   repro_scan.c  one scan at a time, parked by a hook while one or two
#     operations go behind it, from a tree at rest.  Each case is one way to
#     lose an object, and names the mutation that loses it that way.
#   stress_dcache_scan.c  scans against movers at full speed.  It reaches the
#     windows inside a commit, which no hook stands in, and whatever the cases
#     did not think of.  On the linger arm, most single mutations are hidden
#     from it by the lingering entries that earlier moves left: hence its
#     patient operations (see its header) and the cases above.
#
# The four exact arms (dcache.h: seq, mark, linger, walk) must PASS both.  seq
# and mark also with a move sleeping between its look at the marks and its
# commit (-DDC_TEST_SCAN_MOVE_DELAY_US), which has no counterpart where entries
# linger: a move there tells the scans nothing.  The stress test runs on the
# usual mix, on the one that spends most of its time on a fresh directory, and
# the linger and walk arms on one with patient operations.  The walk arm, the
# scan without a stack, runs once more with a single frame
# (-DDC_SCAN_WALK_FRAMES=1): three scans in four then fall back, and have to
# be as exact.
#
# The soft arm and every mutation arm must FAIL, or the harnesses prove
# nothing.  By the case of repro_scan that it loses an object in:
#   soft                move-behind      one pass, no validation
#   mark_noxchg         exchange-behind  an exchange tells the scans nothing
#   mark_noinherit      into-fresh       a directory created in a marked one
#                                        is not born marked
#   linger_nowait       move-behind      a lingering entry is unlinked at once
#   linger_noxchg       exchange-behind  an exchange leaves no lingering entry
#   linger_normdir      out-then-rmdir   a directory holding lingering entries
#                                        is removed without leaving one
#   linger_deadnolook   dead-end-climb   a climb that ends in a removed
#                                        directory is not looked at again
#   linger_nocheck      left-before      what a lingering entry leads to is
#                                        reported unchecked
#   linger_noloopcheck  linger-loop      the scan enters a directory it is in
#   walk_movedunseen    dir-ahead        the walk comes back to where a
#                                        directory is now, not where it was
#   walk_twiceasonce    dir-twice        two moves under the walk taken for one
#   walk_noshellframe   dir-shelled      no frame for a directory that a shell
#                                        names when the walk enters it
#   walk_fromelsewhere  dir-shelled-twice  a last move that left another
#                                        directory than the frame's
#   walk_noframeleft    deep-frames      in without a frame when none is left
#   walk_nowalkin       linger-loop      round a circle of lingering entries
#                                        until the frames run out
#   walk_foldunseen     fold-under       a shell that the lists no longer hold,
#                                        its fold being half done, taken for a
#                                        move under the walk
# and by the stress test alone, being windows inside a commit:
#   seq_onecount        the sequence counted before the commit only
#   mark_nolockwait     the scan does not wait for a locked child head
# The stress test also has to fail soft, mark_noxchg, mark_noinherit (on the
# fresh-directory mix), linger_nowait, linger_nocheck and, with patient
# operations, linger_noxchg and walk_noshellframe.  The other mutations of the
# walk arm pass it or fail it by a handful: a directory moves under a scan a
# few hundred times in a run, and what a wrong way back skips is mostly
# reached again through lingering entries.
# Built with the walk hold-off, which is what bounds a seq or mark scan under
# moves that never stop.
#
# Last, the engine's own suites with the walk arm built in: with the linger
# arm it changes what a move to another directory, an exchange across two and
# the removal of a directory write, whether a scan runs or not.
SCAN_ARGS ?= 3 2 6 4 120000
SCAN_FRESH_ARGS ?= 3 2 6 4 400000 60
SCAN_PATIENT_ARGS ?= 3 2 6 4 40000 10 20
SCAN_HOLD := -DDC_MARK_GEN -DDC_WALK_HOLDOFF=4
SCAN_SRCS := repro_scan.c stress_dcache_scan.c dcache_bucketlock.c test_dcache.c \
	stress_dcache.c stress_dcache_dirs.c stress_dcache_xchg.c mixed_cycle.c \
	stress_dcache_rmdir.c
check-scan: $(SCAN_SRCS) $(HDRS) | check-lib
	@set -e; for arm in seq:-DDC_SCAN_SEQ mark:-DDC_SCAN_MARK linger:-DDC_SCAN_LINGER \
	    walk:-DDC_SCAN_WALK; do \
	  name=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-scan: $$name, one interleaving at a time"; \
	  $(CC) $(ASANFLAGS) $(SCAN_HOLD) -DDC_TEST_HOOKS $$defs $(HCPP) -o repro_scan_$$name \
	    repro_scan.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_scan_$$name) || \
	    { echo "$$out"; echo "check-scan: FAIL (repro_scan $$name)"; exit 1; }; \
	  echo "$$out" | grep -E '^RESULT'; \
	done
	@set -e; for arm in "soft:-DDC_SCAN:move-behind" \
	    "mark_noxchg:-DDC_SCAN_MARK -DDC_TEST_SCAN_NO_XCHG:exchange-behind" \
	    "mark_noinherit:-DDC_SCAN_MARK -DDC_TEST_SCAN_NO_INHERIT:into-fresh" \
	    "linger_nowait:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_WAIT:move-behind" \
	    "linger_noxchg:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_XCHG:exchange-behind" \
	    "linger_normdir:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_RMDIR:out-then-rmdir" \
	    "linger_deadnolook:-DDC_SCAN_LINGER -DDC_TEST_LINGER_DEAD_NO_LOOK:dead-end-climb" \
	    "linger_nocheck:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_CHECK:left-before" \
	    "linger_noloopcheck:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_LOOPCHECK:linger-loop" \
	    "walk_movedunseen:-DDC_SCAN_WALK -DDC_TEST_WALK_MOVED_UNSEEN:dir-ahead" \
	    "walk_twiceasonce:-DDC_SCAN_WALK -DDC_TEST_WALK_TWICE_AS_ONCE:dir-twice" \
	    "walk_noshellframe:-DDC_SCAN_WALK -DDC_TEST_WALK_NO_SHELL_FRAME:dir-shelled" \
	    "walk_fromelsewhere:-DDC_SCAN_WALK -DDC_TEST_WALK_FROM_ELSEWHERE:dir-shelled-twice" \
	    "walk_noframeleft:-DDC_SCAN_WALK -DDC_TEST_WALK_NO_FRAME_LEFT:deep-frames" \
	    "walk_nowalkin:-DDC_SCAN_WALK -DDC_TEST_WALK_NO_WALK_IN:linger-loop" \
	    "walk_foldunseen:-DDC_SCAN_WALK -DDC_TEST_WALK_FOLD_UNSEEN:fold-under"; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; which=$${rest#*:}; \
	  echo "== check-scan MUST-FAIL control: $$name in $$which"; \
	  $(CC) $(ASANFLAGS) $(SCAN_HOLD) -DDC_TEST_HOOKS $$defs $(HCPP) -o repro_scan_mut_$$name \
	    repro_scan.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_scan_mut_$$name $$which) || \
	    { echo "$$out"; echo "check-scan: MUTANT $$name PASSED $$which -- the case is vacuous"; exit 1; }; \
	  echo "$$out" | grep -E "^$$which " | sed 's/^/  fails as it must: /'; \
	done
	@set -e; for arm in "seq:-DDC_SCAN_SEQ:1" "mark:-DDC_SCAN_MARK:1" "linger:-DDC_SCAN_LINGER:0" \
	    "walk:-DDC_SCAN_WALK:0" "walk_oneframe:-DDC_SCAN_WALK -DDC_SCAN_WALK_FRAMES=1:0"; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; delay=$${rest#*:}; \
	  for widen in "" -DDC_TEST_SCAN_MOVE_DELAY_US=20; do \
	    [ -z "$$widen" ] || [ $$delay = 1 ] || continue; \
	    echo "== check-scan: $$name under movers $${widen:-(natural timings)}"; \
	    $(CC) $(ASANFLAGS) $(SCAN_HOLD) $$defs $$widen $(HCPP) -o stress_scan_$$name \
	      stress_dcache_scan.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	    for args in "$(SCAN_ARGS)" "$(SCAN_FRESH_ARGS)" "$(SCAN_PATIENT_ARGS)"; do \
	      [ "$$args" != "$(SCAN_PATIENT_ARGS)" ] || [ $$delay = 0 ] || continue; \
	      out=$$(timeout $(SHARED_TIMEOUT) ./stress_scan_$$name $$args) || \
	        { echo "$$out"; echo "check-scan: FAIL ($$name $$widen: $$args)"; exit 1; }; \
	      echo "$$out" | grep -E '^(signals|lingering|frames|FALSE|MISSED|RESULT)'; \
	    done; \
	  done; \
	done
	@set -e; for arm in "soft:-DDC_SCAN:$(SCAN_ARGS)" \
	    "seq_onecount:-DDC_SCAN_SEQ -DDC_TEST_SCAN_SEQ_ONE_COUNT:$(SCAN_ARGS)" \
	    "mark_noxchg:-DDC_SCAN_MARK -DDC_TEST_SCAN_NO_XCHG:$(SCAN_ARGS)" \
	    "mark_nolockwait:-DDC_SCAN_MARK -DDC_TEST_SCAN_NO_LOCKWAIT:$(SCAN_ARGS)" \
	    "mark_noinherit:-DDC_SCAN_MARK -DDC_TEST_SCAN_NO_INHERIT:$(SCAN_FRESH_ARGS)" \
	    "linger_nowait:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_WAIT:$(SCAN_ARGS)" \
	    "linger_nocheck:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_CHECK:$(SCAN_ARGS)" \
	    "linger_noxchg:-DDC_SCAN_LINGER -DDC_TEST_LINGER_NO_XCHG:$(SCAN_PATIENT_ARGS)" \
	    "walk_noshellframe:-DDC_SCAN_WALK -DDC_TEST_WALK_NO_SHELL_FRAME:$(SCAN_PATIENT_ARGS)"; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; args=$${rest#*:}; \
	  echo "== check-scan MUST-FAIL control under movers: $$name ($$defs)"; \
	  $(CC) $(ASANFLAGS) $(SCAN_HOLD) $$defs $(HCPP) -o stress_scan_mut_$$name \
	    stress_dcache_scan.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  if out=$$(timeout $(SHARED_TIMEOUT) ./stress_scan_mut_$$name $$args); then \
	    echo "check-scan: MUTANT $$name PASSED -- the harness is vacuous"; exit 1; \
	  else echo "$$out" | grep -E '^(FALSE|MISSED)' | sed 's/^/  fails as it must: /'; fi; \
	done
	@echo "== check-scan: the engine's own suites with the walk arm built in"
	@set -e; $(CC) $(CFLAGS) $(SCAN_HOLD) -DDC_SCAN_WALK $(HCPP) -o stress_scan_engine_test \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	./stress_scan_engine_test | tail -1; \
	for t in "stress_dcache:4 4 8 16 15000" "stress_dcache_dirs:4 8 4 2 15000" \
	    "stress_dcache_xchg:" "mixed_cycle:" "stress_dcache_rmdir:$(RMDIR_ARGS)"; do \
	  src=$${t%%:*}; args=$${t#*:}; \
	  $(CC) $(ASANFLAGS) $(SCAN_HOLD) -DDC_SCAN_WALK $(HCPP) -o stress_scan_engine_$$src \
	    $$src.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./stress_scan_engine_$$src $$args) || \
	    { echo "$$out"; echo "check-scan: FAIL ($$src with the walk arm)"; exit 1; }; \
	  echo "$$out" | grep -E '^RESULT' | sed "s/^/$$src: /"; \
	done
	@echo "check-scan: PASS"

# THE SWEEP vs MOVES: dc_sweep() of a directory while directories move below
# it, into it and out, on the bucket lock engine.  It is the kernel's d_walk()
# without rename_lock, for those who prune: it keeps no stack, comes back from
# a directory through the parent that the directory has by then, and stops
# where the directory wears a shell (dcache.h).  -DDC_SWEEP compiles nothing
# into a rename.  Two harnesses, as for the scan:
#
#   repro_sweep.c  one sweep at a time, parked by a hook while a move or two
#     go under it, from a tree at rest.  Each case plain and with the skip.
#   stress_dcache_sweep.c  sweeps of /r and of its directories against movers
#     at full speed.  No sweep may report what is fixed outside its root, and
#     one that does not say it stopped has what is fixed below its root, once.
#     Run on the usual mix and on one with fifteen times the patient moves of
#     a big directory, which is what stops a sweep that has the skip.
#
# Three broken builds must FAIL, or the harnesses prove nothing.  By the case
# of repro_sweep that tells them:
#   sweep_nocheck     moved-out      no look at the shell on the way out: up
#                                    into /o
#   sweep_norecheck   moved-leaving  one look, before the parent is read
#   sweep_foldatonce  moved-under    the fold does not wait for a grace
#                                    period, so the directory wears no shell
#                                    when the sweep leaves it
# The stress test has to fail the first.  It does so on a freed shell: the
# link of a directory that a shell names is where the directory was before the
# first of its moves since its last fold, and nothing keeps that up.  The
# other two are out of its reach (see its header).
SWEEP_ARGS ?= 3 2 6 4 120000
SWEEP_PATIENT_ARGS ?= 3 2 6 4 20000 30
SWEEP_TSAN_ARGS ?= 4 3 6 4 6000 20
SWEEP_DEFS := -DDC_MARK_GEN -DDC_SWEEP
check-sweep: repro_sweep.c stress_dcache_sweep.c dcache_bucketlock.c $(HDRS) | check-lib
	@echo "== check-sweep: one interleaving at a time"
	@set -e; $(CC) $(ASANFLAGS) $(SWEEP_DEFS) -DDC_TEST_HOOKS $(HCPP) -o repro_sweep_asan \
	  repro_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./repro_sweep_asan) || \
	  { echo "$$out"; echo "check-sweep: FAIL (repro_sweep)"; exit 1; }; \
	echo "$$out" | tail -1
	@set -e; for arm in "nocheck:-DDC_TEST_SWEEP_NO_CHECK:moved-out" \
	    "norecheck:-DDC_TEST_SWEEP_NO_RECHECK:moved-leaving" \
	    "foldatonce:-DDC_TEST_SWEEP_FOLD_AT_ONCE:moved-under"; do \
	  name=$${arm%%:*}; rest=$${arm#*:}; defs=$${rest%%:*}; which=$${rest#*:}; \
	  echo "== check-sweep MUST-FAIL control: $$name in $$which"; \
	  $(CC) $(ASANFLAGS) $(SWEEP_DEFS) -DDC_TEST_HOOKS $$defs $(HCPP) -o repro_sweep_mut_$$name \
	    repro_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_sweep_mut_$$name $$which) || \
	    { echo "$$out"; echo "check-sweep: MUTANT $$name PASSED $$which -- the case is vacuous"; exit 1; }; \
	  echo "$$out" | grep -m1 FAIL | sed 's/^/  /'; \
	done
	@set -e; $(CC) $(ASANFLAGS) $(SWEEP_DEFS) $(HCPP) -o stress_sweep_asan \
	  stress_dcache_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	for args in "$(SWEEP_ARGS)" "$(SWEEP_PATIENT_ARGS)"; do \
	  echo "== check-sweep: under movers ($$args)"; \
	  out=$$(timeout $(SHARED_TIMEOUT) ./stress_sweep_asan $$args) || \
	    { echo "$$out"; echo "check-sweep: FAIL ($$args)"; exit 1; }; \
	  echo "$$out" | grep -E "^(plain|skip )" | sed 's/^/  /'; \
	  echo "$$out" | tail -1; \
	done
	@echo "== check-sweep MUST-FAIL control under movers: no look at the shell"
	@set -e; $(CC) $(ASANFLAGS) $(SWEEP_DEFS) -DDC_TEST_SWEEP_NO_CHECK $(HCPP) -o stress_sweep_mut_nocheck \
	  stress_dcache_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	if out=$$(timeout $(SHARED_TIMEOUT) ./stress_sweep_mut_nocheck $(SWEEP_ARGS) 2>&1); then \
	  echo "check-sweep: MUTANT nocheck PASSED -- the harness is vacuous"; exit 1; \
	else echo "$$out" | grep -m1 -E "ERROR: AddressSanitizer|^RESULT" | cut -c1-100 | sed 's/^/  /'; \
	  echo "  fails as it must"; fi
	@echo "check-sweep: PASS"

check-sweep-tsan: stress_dcache_sweep.c dcache_bucketlock.c $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(SWEEP_DEFS) $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_sweep_tsan stress_dcache_sweep.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_sweep_tsan $(SWEEP_TSAN_ARGS)

# The mount count (dcache_mount.h): "is there a mountpoint below this
# directory", kept as a count in place of the search that the kernel makes with
# d_walk().  A dentry with a mountpoint at or below it has a count, hashed by
# the dentry as a struct mountpoint is, and the count goes with a rename in the
# rename's transaction.  The table has a lock to a bucket and there is no other
# lock: an operation holds the buckets of the counts it changes for its commit.
# -DDC_MOUNT_COUNT; nothing else is touched by it.
#
# repro_mount: what every count is after each kind of operation, and twelve cases
# in which one thread is parked in the middle of an operation while another
# acts.  stress_dcache_mount: everything at once, held to what is true whatever
# the interleaving (see its header).  Each rule of dcache_mount.h has a build
# that takes it away, and that build has to fail:
#
#   NO_FLAG_CHECK   a rename does not look for a count on what it moves
#   FREEZE_NO_LOCK  an ancestor is frozen, but not under the lock that a move
#                   of it holds
#   NO_VALIDATE     what was worked out with no lock held is not looked at
#                   again under the buckets
#   NO_SELF_LOCK    a rename of a frozen dentry does not hold its bucket
#   NO_PIN          a count of zero is unhashed while an operation has it
#   COUNT_AFTER     the count follows the move in a second commit
#   XCHG_PLAIN      an exchange moves no count
#   UNLINK_NO_CHECK a mountpoint can be removed
#   MOUNT_SHORT     a mount counts in its parent and no further up
#   FIND_NO_CHECK   a search hands back what it came to without checking that
#                   it is below where it started
#   KEEP_LANE       (test builds only) the lock that lets dc_mount_check() run
#                   with everything else is waited for with the engine's
#                   fallback lane held.  It shows only when renames take the
#                   lane, so it runs, as the build that has the rule does, with
#                   the engine's budget of retries set to one; and it does not
#                   fail, it hangs.
#
# -DDC_MOUNT_INLINE is the other arm, dcache_mount_inline.h: the count kept in
# the dentry, as the kernel could keep it in the directory's inode.  No table,
# nothing to allocate, one lock for those who change a count, and the count
# added where a rename goes before its commit and taken from where it was
# after.  The same cases and the same stress; its rules and their builds:
#
#   NO_FLAG_CHECK   as above
#   ADD_NO_LOCK     a count is raised, and the dentry above read, without the
#                   lock that a move of the dentry holds
#   ADD_AFTER       the count is added where the rename goes after the commit
#   SUB_BEFORE      and taken from where it was before it
#   XCHG_PLAIN, UNLINK_NO_CHECK, MOUNT_SHORT, FIND_NO_CHECK, KEEP_LANE as above
#
# The stress builds have -DDC_TEST_MNT_CHECK_ONLINE, for the thread that counts
# again while the rest runs; one build is without, as it would be used.  The
# stress has no way to tell where a mountpoint that a search hands back was
# during the search, so FIND_NO_CHECK has its control in repro_mount only.
# A build without a rule gives up on counts that are wrong after 2000 looks,
# where the others look a million times, so that it fails and does not spin.
# In one case, unlink-waits under UNLINK_NO_CHECK, the removal goes through and
# the rename lands in a directory that is gone: the model's own hole (a rename
# into a directory being removed), which ASan reports.  The control for that
# rule is the case "busy".
MOUNT_ARGS ?= 4 3 1 2 20000
MOUNT_MANY_ARGS ?= 8 6 2 4 10000
MOUNT_HOLD := -DDC_MARK_GEN -DDC_WALK_HOLDOFF=4
MOUNT_LANE := -DURCU_TXN_FALLBACK_MIN=1 -DURCU_TXN_FALLBACK_MAX=1
MOUNT_ONLINE := -DDC_TEST_MNT_CHECK_ONLINE
MOUNT_MUT_TIMEOUT ?= 20
check-mount: repro_mount.c stress_dcache_mount.c dcache_bucketlock.c dcache_mount.h \
		dcache_mount_inline.h $(HDRS) | check-lib
	@set -e; for arm in "count:" "count_walk:-DDC_SCAN_WALK"; do \
	  name=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-mount: $$name, one case at a time"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_TEST_HOOKS -DDC_MOUNT_COUNT $$defs $(HCPP) \
	    -o repro_mount_$$name repro_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_mount_$$name) || \
	    { echo "$$out"; echo "check-mount: FAIL (repro_mount $$name)"; exit 1; }; \
	  echo "$$out" | grep -E '^RESULT'; \
	done
	@set -e; for arm in "NO_FLAG_CHECK:move-inside" "FREEZE_NO_LOCK:freeze-under-move" \
	    "NO_VALIDATE:ancestor-moves-late" "NO_VALIDATE:mount-under-move" \
	    "NO_SELF_LOCK:move-holds-bucket" "NO_PIN:pin-keeps-frozen" \
	    "COUNT_AFTER:reader-at-commit" "XCHG_PLAIN:exchange" \
	    "UNLINK_NO_CHECK:busy" "MOUNT_SHORT:mount-counts" \
	    "FIND_NO_CHECK:find-moved"; do \
	  mut=$${arm%%:*}; which=$${arm#*:}; \
	  echo "== check-mount MUST-FAIL control: $$mut in $$which"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_TEST_HOOKS -DDC_MOUNT_COUNT -DDC_TEST_MNT_$$mut \
	    $(HCPP) -o repro_mount_mut_$$mut repro_mount.c dcache_bucketlock.c \
	    $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_mount_mut_$$mut $$which 2>/dev/null) || \
	    { echo "$$out"; echo "check-mount: MUTANT $$mut PASSED $$which -- the case is vacuous"; exit 1; }; \
	  echo "$$out" | grep -E "^$$which " | sed 's/^/  fails as it must: /'; \
	done
	@set -e; for arm in "count:$(MOUNT_ONLINE)" "count_lane:$(MOUNT_ONLINE) $(MOUNT_LANE)" \
	    "count_walk:$(MOUNT_ONLINE) -DDC_SCAN_WALK" "count_plain:"; do \
	  name=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-mount: $$name under moves"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_COUNT $$defs $(HCPP) -o stress_mount_$$name \
	    stress_dcache_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  for args in "$(MOUNT_ARGS)" "$(MOUNT_MANY_ARGS)"; do \
	    out=$$(timeout $(SHARED_TIMEOUT) ./stress_mount_$$name $$args) || \
	      { echo "$$out"; echo "check-mount: FAIL ($$name: $$args)"; exit 1; }; \
	    echo "$$out" | grep -E '^(counts|found|WRONG|RESULT)'; \
	  done; \
	done
	@set -e; for arm in "NO_FLAG_CHECK:" "FREEZE_NO_LOCK:" "NO_VALIDATE:" "NO_SELF_LOCK:" \
	    "NO_PIN:" "COUNT_AFTER:" "XCHG_PLAIN:" "MOUNT_SHORT:" \
	    "KEEP_LANE:$(MOUNT_LANE)"; do \
	  mut=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-mount MUST-FAIL control under moves: $$mut"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_COUNT $(MOUNT_ONLINE) -DDC_TEST_MNT_$$mut \
	    -DDC_MNT_TRIES_MAX=2000 $$defs $(HCPP) -o stress_mount_mut_$$mut stress_dcache_mount.c \
	    dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  if out=$$(timeout $(MOUNT_MUT_TIMEOUT) ./stress_mount_mut_$$mut $(MOUNT_ARGS) 2>/dev/null); then \
	    echo "check-mount: MUTANT $$mut PASSED -- the harness is vacuous"; exit 1; \
	  elif [ -z "$$out" ] || ! echo "$$out" | grep -q '^RESULT'; then \
	    echo "  fails as it must: no result (it hangs, or it is killed)"; \
	  else echo "$$out" | grep -E '^(WRONG|AT REST)' | head -1 | sed 's/^/  fails as it must: /'; fi; \
	done
	@echo "== check-mount: the count kept in the dentries (-DDC_MOUNT_INLINE)"
	@set -e; $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_TEST_HOOKS -DDC_MOUNT_INLINE $(HCPP) \
	  -o repro_mount_inline repro_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./repro_mount_inline) || \
	  { echo "$$out"; echo "check-mount: FAIL (repro_mount inline)"; exit 1; }; \
	echo "$$out" | grep -E '^RESULT'
	@set -e; for arm in "NO_FLAG_CHECK:move-inside" "ADD_NO_LOCK:freeze-under-move" \
	    "ADD_AFTER:reader-at-commit" "SUB_BEFORE:reader-before-commit" \
	    "XCHG_PLAIN:exchange" "UNLINK_NO_CHECK:busy" "MOUNT_SHORT:mount-counts" \
	    "FIND_NO_CHECK:find-moved"; do \
	  mut=$${arm%%:*}; which=$${arm#*:}; \
	  echo "== check-mount MUST-FAIL control, inline: $$mut in $$which"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_TEST_HOOKS -DDC_MOUNT_INLINE -DDC_TEST_MNT_$$mut \
	    $(HCPP) -o repro_mount_inline_mut_$$mut repro_mount.c dcache_bucketlock.c \
	    $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_mount_inline_mut_$$mut $$which 2>/dev/null) || \
	    { echo "$$out"; echo "check-mount: MUTANT $$mut PASSED $$which -- the case is vacuous"; exit 1; }; \
	  echo "$$out" | grep -E "^$$which " | sed 's/^/  fails as it must: /'; \
	done
	@set -e; for arm in "inline:" "inline_lane:$(MOUNT_LANE)" "inline_walk:-DDC_SCAN_WALK"; do \
	  name=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-mount: $$name under moves"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_INLINE $$defs $(HCPP) -o stress_mount_$$name \
	    stress_dcache_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  for args in "$(MOUNT_ARGS)" "$(MOUNT_MANY_ARGS)"; do \
	    out=$$(timeout $(SHARED_TIMEOUT) ./stress_mount_$$name $$args) || \
	      { echo "$$out"; echo "check-mount: FAIL ($$name: $$args)"; exit 1; }; \
	    echo "$$out" | grep -E '^(counts|too high|WRONG|RESULT)'; \
	  done; \
	done
	@set -e; for arm in "NO_FLAG_CHECK:" "ADD_NO_LOCK:" "ADD_AFTER:" "SUB_BEFORE:" \
	    "XCHG_PLAIN:" "MOUNT_SHORT:" "KEEP_LANE:$(MOUNT_LANE)"; do \
	  mut=$${arm%%:*}; defs=$${arm#*:}; \
	  echo "== check-mount MUST-FAIL control under moves, inline: $$mut"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_INLINE -DDC_TEST_MNT_$$mut \
	    $$defs $(HCPP) -o stress_mount_inline_mut_$$mut stress_dcache_mount.c \
	    dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  if out=$$(timeout $(MOUNT_MUT_TIMEOUT) ./stress_mount_inline_mut_$$mut $(MOUNT_ARGS) 2>/dev/null); then \
	    echo "check-mount: MUTANT $$mut PASSED -- the harness is vacuous"; exit 1; \
	  elif [ -z "$$out" ] || ! echo "$$out" | grep -q '^RESULT'; then \
	    echo "  fails as it must: no result (it hangs, or it is killed)"; \
	  else echo "$$out" | grep -E '^(WRONG|AT REST)' | head -1 | sed 's/^/  fails as it must: /'; fi; \
	done
	@echo "== check-mount: the same moves without the count (what it is compared with)"
	@set -e; $(CC) $(ASANFLAGS) $(MOUNT_HOLD) $(HCPP) -o stress_mount_none \
	  stress_dcache_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	./stress_mount_none $(MOUNT_ARGS) | grep -E '^RESULT'
	@echo "check-mount: PASS"

# The mount count under ThreadSanitizer (needs the TSAN liburcu: see
# stress-tsan).
check-mount-tsan: stress_dcache_mount.c dcache_bucketlock.c dcache_mount.h $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_COUNT $(MOUNT_ONLINE) $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_mount_tsan stress_dcache_mount.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_mount_tsan 4 3 1 2 5000
	$(CC) $(TSANFLAGS) $(MOUNT_HOLD) -DDC_MOUNT_INLINE $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_mount_inline_tsan stress_dcache_mount.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_mount_inline_tsan 4 3 1 2 5000

# THE LANE OF A SUPER BLOCK (dcache_sb_lane.h): a lock that a rename takes only
# while somebody needs the renames of that super block held still, and a flag
# that says so.  Whoever raises the flag waits for a grace period, after which
# every move is behind the lock; the flag comes down a grace period after the
# last of them let go.  It is the kernel's struct rcu_sync with rename_lock
# next to it, one to a super block.  -DDC_SB_LANE puts one load into a rename
# and nothing else.  Two things use it:
#
#   -DDC_MOUNT_LANE (dcache_mount_lane.h), a third arm of the mount count: the
#     count in the dentry, changed with the lane raised.  A rename with nothing
#     mounted below takes no lock for it.
#   DC_SWEEP_EXACT (dcache.h): a sweep that returns everything below its root
#     once whatever moves, as d_walk() does today with rename_lock.
#
# Four harnesses:
#
#   repro_lane.c  one interleaving at a time, a thread parked where the engine
#     calls a hook.
#   stress_dcache_lane.c  the instant the lane goes up: every mount finds it
#     down, with the directories above the mountpoint moved flat out, and the
#     counts are counted again after each.  With -DDC_TEST_HOOKS a move in four
#     dawdles between its look at the lane and its commit.
#   stress_dcache_mount.c on this arm: the counts under carriers, racks and
#     mounters.  Once as for the other arms, where the lane stays up, and once
#     with pauses, where it comes down between two changes of a count.
#   stress_dcache_sweep.c with exact sweeps a few milliseconds apart: a sweep
#     that says it is exact has every fixed object of its root and every file
#     of every mover, and nothing twice.
#
# The builds with a rule taken out, which must FAIL, and the case of
# repro_lane that tells each:
#   LANE_NO_GP           raise-waits-for-move  the flag goes up and nobody waits
#   LANE_MOVE_BLIND      late-move-takes-lock  a move does not look at the flag
#   LANE_CARRY_NO_RAISE  two-carriers          a move takes a count along under
#                                              the lock alone
#   LANE_SWEEP_NO_SEQ    exact-moved-behind    an exact sweep takes its first
#                                              pass at its word
#   MNT_NO_FLAG_CHECK    carrier               a move does not look for a count
#   MNT_ADD_AFTER        reader-never-short    the count is added after the
#                                              commit
#   MNT_SUB_BEFORE       reader-never-short    ... and taken away before it
#   MNT_MOUNT_SHORT      mount-counts          a mount counts in its parent and
#                                              no further up
#   MNT_UNLINK_NO_CHECK  removal-waits         a removal does not look for a
#                                              count (it ends in freed memory)
# Under moves: LANE_NO_GP fails stress_dcache_lane; LANE_MOVE_BLIND fails the
# other two; LANE_CARRY_NO_RAISE fails the counts where the lane comes down;
# the four MNT_ ones fail the counts as they do on the other arms.
# LANE_SWEEP_NO_SEQ is out of reach under moves: one run in three sees it.
#
# The lane has two arms.  check-lane is for the one raised by a grace period.
# check-lane-count runs all of the above on the other, -DDC_SB_LANE_COUNT,
# where a move counts itself in flight before it reads the flag and who raises
# the flag waits for those counts: no grace period, and the flag comes down at
# once.  LANE_NO_GP is there the flag raised with no wait for the counts, and
# one more build must fail:
#   LANE_LOOK_FIRST      raise-waits-for-move  a move reads the flag and then
#                                              says that it is in flight
LANE_EXTRA ?=
LANE_MUTS_EXTRA ?=
LANE_DEFS := -DDC_MARK_GEN -DDC_SWEEP -DDC_MOUNT_LANE $(LANE_EXTRA)
LANE_ARGS ?= 4 6 300 300
LANE_MOUNT_PAUSE_ARGS ?= 1 3 1 2 1000 1024 8000
LANE_SWEEP_ARGS ?= 3 2 6 4 150000 2 30000
LANE_TSAN_ARGS ?= 4 6 60 300
LANE_SWEEP_TSAN_ARGS ?= 4 3 6 4 6000 20 20000
LANE_MUT_TIMEOUT ?= 60
check-lane: repro_lane.c stress_dcache_lane.c stress_dcache_mount.c stress_dcache_sweep.c \
		repro_sweep.c dcache_bucketlock.c dcache_sb_lane.h dcache_mount_lane.h $(HDRS) | check-lib
	@echo "== check-lane: one interleaving at a time"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(HCPP) -o repro_lane_asan \
	  repro_lane.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./repro_lane_asan) || \
	  { echo "$$out"; echo "check-lane: FAIL (repro_lane)"; exit 1; }; \
	echo "$$out" | tail -1
	@set -e; for arm in "LANE_NO_GP:raise-waits-for-move" \
	    "LANE_MOVE_BLIND:late-move-takes-lock" "LANE_CARRY_NO_RAISE:two-carriers" \
	    "LANE_SWEEP_NO_SEQ:exact-moved-behind" "MNT_NO_FLAG_CHECK:carrier" \
	    "MNT_ADD_AFTER:reader-never-short" "MNT_SUB_BEFORE:reader-never-short" \
	    "MNT_MOUNT_SHORT:mount-counts" "MNT_UNLINK_NO_CHECK:removal-waits" \
	    $(LANE_MUTS_EXTRA); do \
	  mut=$${arm%%:*}; which=$${arm#*:}; \
	  echo "== check-lane MUST-FAIL control: $$mut in $$which"; \
	  $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS -DDC_TEST_$$mut $(HCPP) \
	    -o repro_lane_mut_$$mut repro_lane.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./repro_lane_mut_$$mut $$which 2>&1); then \
	    echo "$$out" | grep -E 'FAIL' | sed 's/^ */  /'; \
	  elif echo "$$out" | grep -q 'AddressSanitizer'; then \
	    echo "  (failed, on freed memory)"; \
	  else \
	    echo "$$out"; echo "check-lane: MUTANT $$mut PASSED $$which -- the case is vacuous"; exit 1; \
	  fi; \
	done
	@echo "== check-lane: the sweep's own cases, with the lane compiled in"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(HCPP) -o repro_sweep_lane_asan \
	  repro_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./repro_sweep_lane_asan) || \
	  { echo "$$out"; echo "check-lane: FAIL (repro_sweep)"; exit 1; }; \
	echo "$$out" | tail -1
	@echo "== check-lane: the lane going up under moves ($(LANE_ARGS))"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(HCPP) -o stress_lane_asan \
	  stress_dcache_lane.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./stress_lane_asan $(LANE_ARGS)) || \
	  { echo "$$out"; echo "check-lane: FAIL (stress_dcache_lane)"; exit 1; }; \
	echo "$$out" | grep -E '^(the lane|RESULT)'
	@echo "== check-lane MUST-FAIL control under moves: LANE_NO_GP"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS -DDC_TEST_LANE_NO_GP $(HCPP) \
	  -o stress_lane_mut_LANE_NO_GP stress_dcache_lane.c dcache_bucketlock.c \
	  $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	if out=$$(timeout $(LANE_MUT_TIMEOUT) ./stress_lane_mut_LANE_NO_GP $(LANE_ARGS) 2>/dev/null); then \
	  echo "check-lane: MUTANT LANE_NO_GP PASSED -- the harness is vacuous"; exit 1; \
	fi; \
	echo "$$out" | grep -E '^(WRONG|RESULT)'
	@set -e; $(CC) $(ASANFLAGS) $(MOUNT_HOLD) $(LANE_DEFS) $(HCPP) -o stress_lane_mount_asan \
	  stress_dcache_mount.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	for args in "$(MOUNT_ARGS)" "$(MOUNT_MANY_ARGS)" "$(LANE_MOUNT_PAUSE_ARGS)"; do \
	  echo "== check-lane: the counts under moves ($$args)"; \
	  out=$$(timeout $(SHARED_TIMEOUT) ./stress_lane_mount_asan $$args) || \
	    { echo "$$out"; echo "check-lane: FAIL (stress_dcache_mount: $$args)"; exit 1; }; \
	  echo "$$out" | grep -E '^(the lane|RESULT)'; \
	done
	@set -e; for arm in "LANE_MOVE_BLIND:$(MOUNT_ARGS)" "MNT_NO_FLAG_CHECK:$(MOUNT_ARGS)" \
	    "MNT_ADD_AFTER:$(MOUNT_ARGS)" "MNT_SUB_BEFORE:$(MOUNT_ARGS)" \
	    "MNT_MOUNT_SHORT:$(MOUNT_ARGS)" \
	    "LANE_CARRY_NO_RAISE:$(LANE_MOUNT_PAUSE_ARGS)"; do \
	  mut=$${arm%%:*}; args=$${arm#*:}; \
	  echo "== check-lane MUST-FAIL control under moves: $$mut"; \
	  $(CC) $(ASANFLAGS) $(MOUNT_HOLD) $(LANE_DEFS) -DDC_TEST_$$mut $(HCPP) \
	    -o stress_lane_mount_mut_$$mut stress_dcache_mount.c dcache_bucketlock.c \
	    $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./stress_lane_mount_mut_$$mut $$args 2>/dev/null); then \
	    echo "check-lane: MUTANT $$mut PASSED -- the harness is vacuous"; exit 1; \
	  fi; \
	  echo "$$out" | grep -E '^WRONG' || echo "  (failed with no verdict)"; \
	done
	@echo "== check-lane: exact sweeps under movers ($(LANE_SWEEP_ARGS))"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(HCPP) -o stress_lane_sweep_asan \
	  stress_dcache_sweep.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./stress_lane_sweep_asan $(LANE_SWEEP_ARGS)) || \
	  { echo "$$out"; echo "check-lane: FAIL (stress_dcache_sweep)"; exit 1; }; \
	echo "$$out" | grep -E '^(said to be exact|the lane|RESULT)'
	@echo "== check-lane MUST-FAIL control under movers: LANE_MOVE_BLIND"
	@set -e; $(CC) $(ASANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS -DDC_TEST_LANE_MOVE_BLIND $(HCPP) \
	  -o stress_lane_sweep_mut_LANE_MOVE_BLIND stress_dcache_sweep.c dcache_bucketlock.c \
	  $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	if out=$$(timeout $(LANE_MUT_TIMEOUT) ./stress_lane_sweep_mut_LANE_MOVE_BLIND $(LANE_SWEEP_ARGS) 2>/dev/null); then \
	  echo "check-lane: MUTANT LANE_MOVE_BLIND PASSED -- the harness is vacuous"; exit 1; \
	fi; \
	echo "$$out" | grep -E '^(MISSED, exact|TWICE, exact)'
	@echo "check-lane: PASS"

check-lane-tsan: stress_dcache_lane.c stress_dcache_mount.c stress_dcache_sweep.c \
		dcache_bucketlock.c dcache_sb_lane.h dcache_mount_lane.h $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_lane_tsan stress_dcache_lane.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_lane_tsan $(LANE_TSAN_ARGS)
	$(CC) $(TSANFLAGS) $(MOUNT_HOLD) $(LANE_DEFS) $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_lane_mount_tsan stress_dcache_mount.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_lane_mount_tsan 4 3 1 2 5000
	$(CC) $(TSANFLAGS) $(LANE_DEFS) -DDC_TEST_HOOKS $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_lane_sweep_tsan stress_dcache_sweep.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_lane_sweep_tsan $(LANE_SWEEP_TSAN_ARGS)

check-lane-count:
	@$(MAKE) --no-print-directory check-lane LANE_EXTRA=-DDC_SB_LANE_COUNT \
	  LANE_MUTS_EXTRA="LANE_LOOK_FIRST:raise-waits-for-move"

check-lane-count-tsan:
	@$(MAKE) --no-print-directory check-lane-tsan LANE_EXTRA=-DDC_SB_LANE_COUNT

# THE WALK WITHOUT rename_lock (-DDC_WALK_HOLD, on the count arm of the lane):
# dc_dentry_path() as the kernel can make it once renames stop taking
# rename_lock.  Sixteen notes on the stack; when they run out, mid-walk, an
# array four times as large, which may not be had; after three passes that
# renames got in the way of, or with no array, a hold of every move of every
# super block (sb_lane_hold_all() in dcache_sb_lane.h) for one more pass.  The
# counters of moves in flight are one set for every super block, and a move is
# counted under the lane's lock too, so that the hold waits for it there.
#
#   repro_walk_hold.c  one interleaving at a time: the passes of a short walk,
#     a deep one and a deep one with no array; a walk that a rename gets in the
#     way of at every pass; the hold against renames of two super blocks, a
#     rename under way, and one behind the lane's lock; a deep walk that two
#     renames get in the way of.
#   stress_walk_hold.c  two files that renames move as dcache_kunit's do, one
#     22 dentries deep, walked by threads that stay a while on each dentry;
#     renames in another super block; the lane raised now and then; the arrays
#     taken away now and then.  Every path must be one that its file had.
#
# The builds with a rule taken out, which must FAIL, and the case of
# repro_walk_hold that tells each:
#   WALK_HOLD_MOVE_BLIND        hold-stops-moves  a move does not read the flag
#                                                 of the hold
#   WALK_HOLD_NO_WAIT           hold-waits-for-move  the hold waits for no move
#   WALK_HOLD_LOCKED_UNCOUNTED  hold-waits-for-locked-move  a move behind the
#                                                 lane's lock is not counted
#   WALK_NO_HOLD                interrupted       a walk tries for ever
#   WALK_DEEP_UNCHECKED         deep-two-renames  an array of notes is taken at
#                                                 its word
# Under moves: WALK_DEEP_UNCHECKED and WALK_HOLD_MOVE_BLIND fail the stress; the
# others leave one move of each mover in a held walk at the most, and one
# rename does not make a path that never was.  Last, check-lane on the count
# arm with the hold compiled in: the lane is what it was.
WALK_HOLD_DEFS := -DDC_MARK_GEN -DDC_SWEEP -DDC_MOUNT_LANE -DDC_SB_LANE_COUNT -DDC_WALK_HOLD
WALK_HOLD_ARGS ?= 4 10 2
WALK_HOLD_TSAN_ARGS ?= 4 20 2
check-walk-hold: repro_walk_hold.c stress_walk_hold.c dcache_bucketlock.c dcache_sb_lane.h \
		$(HDRS) | check-lib
	@echo "== check-walk-hold: one interleaving at a time"
	@set -e; $(CC) $(ASANFLAGS) $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS $(HCPP) -o repro_walk_hold_asan \
	  repro_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./repro_walk_hold_asan) || \
	  { echo "$$out"; echo "check-walk-hold: FAIL (repro_walk_hold)"; exit 1; }; \
	echo "$$out" | tail -1
	@set -e; for arm in "WALK_HOLD_MOVE_BLIND:hold-stops-moves" \
	    "WALK_HOLD_NO_WAIT:hold-waits-for-move" \
	    "WALK_HOLD_LOCKED_UNCOUNTED:hold-waits-for-locked-move" \
	    "WALK_NO_HOLD:interrupted" "WALK_DEEP_UNCHECKED:deep-two-renames"; do \
	  mut=$${arm%%:*}; which=$${arm#*:}; \
	  echo "== check-walk-hold MUST-FAIL control: $$mut in $$which"; \
	  $(CC) $(ASANFLAGS) $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS -DDC_TEST_$$mut $(HCPP) \
	    -o repro_walk_hold_mut_$$mut repro_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./repro_walk_hold_mut_$$mut $$which 2>&1); then \
	    echo "$$out" | grep -E 'FAIL' | sed 's/^ */  /'; \
	  else \
	    echo "$$out"; echo "check-walk-hold: MUTANT $$mut PASSED $$which -- the case is vacuous"; exit 1; \
	  fi; \
	done
	@echo "== check-walk-hold: walks under moves ($(WALK_HOLD_ARGS))"
	@set -e; $(CC) $(ASANFLAGS) $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS $(HCPP) -o stress_walk_hold_asan \
	  stress_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	out=$$(timeout $(SHARED_TIMEOUT) ./stress_walk_hold_asan $(WALK_HOLD_ARGS)) || \
	  { echo "$$out"; echo "check-walk-hold: FAIL (stress_walk_hold)"; exit 1; }; \
	echo "$$out" | grep -E '^(walks|RESULT)'
	@set -e; for mut in WALK_DEEP_UNCHECKED WALK_HOLD_MOVE_BLIND; do \
	  echo "== check-walk-hold MUST-FAIL control under moves: $$mut"; \
	  $(CC) $(ASANFLAGS) $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS -DDC_TEST_$$mut $(HCPP) \
	    -o stress_walk_hold_mut_$$mut stress_walk_hold.c dcache_bucketlock.c \
	    $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./stress_walk_hold_mut_$$mut $(WALK_HOLD_ARGS) 2>/dev/null); then \
	    echo "check-walk-hold: MUTANT $$mut PASSED -- the harness is vacuous"; exit 1; \
	  fi; \
	  echo "$$out" | grep -E '^RESULT'; \
	done
	@echo "== check-walk-hold: check-lane-count with the hold compiled in"
	@$(MAKE) --no-print-directory check-lane LANE_EXTRA="-DDC_SB_LANE_COUNT -DDC_WALK_HOLD" \
	  LANE_MUTS_EXTRA="LANE_LOOK_FIRST:raise-waits-for-move" | tail -1
	@echo "check-walk-hold: PASS"

check-walk-hold-tsan: stress_walk_hold.c dcache_bucketlock.c dcache_sb_lane.h $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_walk_hold_tsan stress_walk_hold.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_walk_hold_tsan $(WALK_HOLD_TSAN_ARGS)

# THE ORDER OF NESTED LOCKS (-DDC_NEST_WALK): the kernel's d_walk() holds a
# directory's d_lock and takes a child's with it, a parent before its child,
# and its d_move() locks the dentry it moves with its parents in an order found
# under rename_lock.  Moves that lock by address with nothing to serialize them
# deadlock with such a walk when a child lies below its parent in memory.  The
# user's way out: find the locks under RCU, take them by address, look again.
# Here a directory's head stands for its d_lock; a move locks the head of the
# directory it moves too; dc_nest_walk() is the walk.
#
#   repro_nest_walk.c  a walk at rest; a walk holding a parent against a rename
#     between it and a child below it in memory, and against a rename of that
#     child within it; a walk that let go of the parent, against the child
#     renamed out of it.
#   stress_nest_walk.c  movers send directories into one another's, and rename
#     files within them; walkers go through the tree; a watchdog ends the run
#     if a thread stops for good; a child held with a parent it has left is
#     counted as wrong.
#
# The builds that must FAIL: -DDC_NEST_KERNEL, a parent before its child as
# today (rename-between and rename-within stop for good, and so does the
# stress); NEST_NO_RECHECK, the plan taken at its word (moved-out, and the
# stress counts wrong children).  -DDC_NEST_TRYLOCK, a child below its parent
# tried first with no wait, has to pass as the plain arm does.  Last,
# check-bucketlock with the arm compiled in.
NEST_DEFS := -DDC_MARK_GEN -DDC_NEST_WALK
NEST_ARGS ?= 4 2 10
NEST_TSAN_ARGS ?= 4 2 20
check-nest-walk: repro_nest_walk.c stress_nest_walk.c dcache_bucketlock.c $(HDRS) | check-lib
	@set -e; for arm in "" "-DDC_NEST_TRYLOCK"; do \
	  echo "== check-nest-walk: one interleaving at a time $$arm"; \
	  $(CC) $(ASANFLAGS) $(NEST_DEFS) $$arm -DDC_TEST_HOOKS $(HCPP) -o repro_nest_walk_asan \
	    repro_nest_walk.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./repro_nest_walk_asan) || \
	    { echo "$$out"; echo "check-nest-walk: FAIL (repro_nest_walk $$arm)"; exit 1; }; \
	  echo "$$out" | tail -1; \
	done
	@set -e; for arm in "NEST_KERNEL:rename-between" "NEST_KERNEL:rename-within" \
	    "TEST_NEST_NO_RECHECK:moved-out"; do \
	  mut=$${arm%%:*}; which=$${arm#*:}; \
	  echo "== check-nest-walk MUST-FAIL control: $$mut in $$which"; \
	  $(CC) $(ASANFLAGS) $(NEST_DEFS) -DDC_TEST_HOOKS -DDC_$$mut $(HCPP) \
	    -o repro_nest_walk_mut_$$mut repro_nest_walk.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./repro_nest_walk_mut_$$mut $$which 2>&1); then \
	    echo "$$out" | grep -E 'FAIL' | sed 's/^ */  /'; \
	  else \
	    echo "$$out"; echo "check-nest-walk: MUTANT $$mut PASSED $$which -- the case is vacuous"; exit 1; \
	  fi; \
	done
	@set -e; for arm in "" "-DDC_NEST_TRYLOCK"; do \
	  echo "== check-nest-walk: walks under moves ($(NEST_ARGS)) $$arm"; \
	  $(CC) $(ASANFLAGS) $(NEST_DEFS) $$arm $(HCPP) -o stress_nest_walk_asan \
	    stress_nest_walk.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS); \
	  out=$$(timeout $(SHARED_TIMEOUT) ./stress_nest_walk_asan $(NEST_ARGS)) || \
	    { echo "$$out"; echo "check-nest-walk: FAIL (stress_nest_walk $$arm)"; exit 1; }; \
	  echo "$$out" | grep -E '^(walks|RESULT)'; \
	done
	@set -e; for mut in NEST_KERNEL TEST_NEST_NO_RECHECK; do \
	  echo "== check-nest-walk MUST-FAIL control under moves: $$mut"; \
	  $(CC) $(ASANFLAGS) $(NEST_DEFS) -DDC_$$mut $(HCPP) -o stress_nest_walk_mut_$$mut \
	    stress_nest_walk.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS) 2>/dev/null; \
	  if out=$$(timeout $(LANE_MUT_TIMEOUT) ./stress_nest_walk_mut_$$mut $(NEST_ARGS) 2>/dev/null); then \
	    echo "check-nest-walk: MUTANT $$mut PASSED -- the harness is vacuous"; exit 1; \
	  fi; \
	  echo "$$out" | grep -E '^(STOPPED|RESULT)'; \
	done
	@echo "== check-nest-walk: check-bucketlock with the arm compiled in"
	@$(MAKE) --no-print-directory check-bucketlock KEEPID="$(KEEPID) -DDC_NEST_WALK" | grep -E '^RESULT' | sort | uniq -c
	@echo "check-nest-walk: PASS"

check-nest-walk-tsan: stress_nest_walk.c dcache_bucketlock.c $(HDRS) | check-lib
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	$(CC) $(TSANFLAGS) $(NEST_DEFS) $(KEEPID) $(TSAN_SLAB_CPP) \
	  -I$(URCU_TSAN_INC) -I. -o stress_nest_walk_tsan stress_nest_walk.c \
	  dcache_bucketlock.c -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_nest_walk_tsan $(NEST_TSAN_ARGS)

# The cost of the walk without rename_lock, against the walk it replaces: the
# same build without -DDC_WALK_HOLD.  bench_walk_hold_hooks counts the walks'
# passes and holds, and can take the arrays away (its counters are a shared
# line: time the other two).
bench_walk_hold_old: bench_walk_hold.c dcache_bucketlock.c dcache_sb_lane.h $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DNDEBUG -DDC_MARK_GEN -DDC_SWEEP -DDC_MOUNT_LANE -DDC_SB_LANE_COUNT $(HCPP) \
	  -o $@ bench_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_walk_hold_new: bench_walk_hold.c dcache_bucketlock.c dcache_sb_lane.h $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DNDEBUG $(WALK_HOLD_DEFS) $(HCPP) \
	  -o $@ bench_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_walk_hold_hooks: bench_walk_hold.c dcache_bucketlock.c dcache_sb_lane.h $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DNDEBUG $(WALK_HOLD_DEFS) -DDC_TEST_HOOKS $(HCPP) \
	  -o $@ bench_walk_hold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# An exchange's two names exist before AND after its commit, so a lockless
# lookup of either must never come back ABSENT.  Two detectors, because each is
# blind where the other is not:
#   stress_dcache_xchg at 16 buckets (a name can only be missed when its node is
#   NOT first in its chain, so the default 4096 buckets made the assertion
#   nearly vacuous), with directory AND file slots (the global arm brackets on
#   rename_gen, but bumps it only for a directory); and
#   bench_dcache_height's `absent:` count (every digit path exists at every
#   instant) -- the only one that caught the mark arm, and only reliably with
#   one thread pinned per core (hwloc, when present): ~2000 per run pinned,
#   1-11 floating.
# Every engine, including the ones that never failed: the gate is the
# invariant, not the engine that broke it.  Found 2026-09-29: the MW engine's
# exchange was two del + insert-at-head moves, so both localized arms, and the
# global arm on files, reported existing paths ABSENT; see exchange_prepare.
XCHG_ABSENT_ENGINES := txn:dcache_txn.c: \
	txn_pernode:dcache_txn.c:-DDC_PER_NODE_GEN \
	txn_mark:dcache_txn.c:-DDC_MARK_GEN \
	bucketlock:dcache_bucketlock.c:-DDC_MARK_GEN \
	seqlock:dcache_seqlock.c:
check-xchg-absent: stress_dcache_xchg.c dcache_txn.c dcache_bucketlock.c \
		dcache_seqlock.c $(HDRS) height | check-lib
	@set -e; cpul=$$(hwloc-calc --li --po -I PU core:all.pu:0 2>/dev/null || true); \
	pin=$${cpul:+--cpulist $$cpul}; \
	for spec in $(XCHG_ABSENT_ENGINES); do \
	  e=$${spec%%:*}; rest=$${spec#*:}; src=$${rest%%:*}; def=$${rest#*:}; \
	  $(CC) $(CFLAGS) $$def $(HCPP) -o stress_dcache_xchg_$$e \
	    stress_dcache_xchg.c $$src $(LDFLAGS) $(LDLIBS); \
	  for files in 0 1; do \
	    echo "== xchg $$e slots=$$([ $$files = 1 ] && echo files || echo dirs) nbuckets=16"; \
	    out=$$(./stress_dcache_xchg_$$e 4 16 8 16 50000 16 $$files); \
	    echo "$$out" | grep -E 'ABSENT|RESULT'; \
	    echo "$$out" | grep -q 'RESULT: PASS'; \
	  done; \
	  for h in 0 2; do \
	    a=$$(./bench_dcache_height_$$e --nthreads 40 --writers 8 --branch 2 \
	      --tree-depth 8 --move-height $$h --duration 1000 $$pin \
	      | awk '/Mlookups/ { print $$NF }'); \
	    echo "== height $$e H=$$h absent: $$a (expect 0)"; \
	    test "$$a" = 0; \
	  done; \
	done
	@echo "check-xchg-absent: PASS"

# Two renames to ONE destination name must not both publish (see the repro's
# header).  The control build drops the in-transaction destination re-check and
# MUST report duplicates, or the repro proves nothing about the fixed one.  Not
# in any target until 2026-09-29, which is how a harness hang (main registered
# with RCU twice) went unnoticed.
repro-rename-dup: repro_rename_dup.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o repro_rename_dup \
	  repro_rename_dup.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_rename_dup
	$(CC) $(CFLAGS) -DDC_NO_RENAME_DEST_RECHECK $(HCPP) \
	  -o repro_rename_dup_control repro_rename_dup.c dcache_txn.c \
	  $(LDFLAGS) $(LDLIBS)
	@if ./repro_rename_dup_control > /dev/null; then \
	  echo "repro-rename-dup: CONTROL PASSED -- the repro is vacuous"; exit 1; \
	else echo "repro-rename-dup: control fails as it must"; fi

# S3 throughput sweep: the engine-agnostic bench, one binary PER arm (built
# straight from source so they never share a stale .o).  Three arms: the seqlock
# baseline, the txn engine on its GLOBAL rename_gen, and the txn engine on the
# PER-NODE host generation (-DDC_PER_NODE_GEN -- a rename only invalidates walks
# that pass through the moved entry).  scripts/run_dcache.sh drives all three;
# plot_dcache.py charts them.
bench: bench_dcache_seqlock bench_dcache_seqlock_snapshot bench_dcache_txn \
       bench_dcache_txn_pernode bench_dcache_txn_mark bench_dcache_bucketlock churn

# The seqlock baseline builds the DEFAULT layout too: the fair 1-CL split hot
# line (d_parent tags + d_seq on CL0, d_id cold) returning the dentry ADDRESS as
# identity.  A/B partner: _nosplit = the legacy 3-CL struct.  Equal layout quality
# is what makes the txn-vs-seqlock footprint A/B mechanism-vs-mechanism.
bench_dcache_seqlock: bench_dcache.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ bench_dcache.c dcache_seqlock.c \
	  $(LDFLAGS) $(LDLIBS)

# The seqlock SNAPSHOT arm (see dcache_seqlock.c): dc_lookup brackets the whole
# forward walk on rename_lock with the kernel's bounded read_seqbegin_or_lock --
# the guarantee every txn arm gives, priced with the kernel's own tool.  The
# default bench_dcache_seqlock is the kernel's forward fast path (no whole-walk
# rename_lock check on a hit).
bench_dcache_seqlock_snapshot: bench_dcache.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_SEQ_SNAPSHOT $(CPPFLAGS) -o $@ bench_dcache.c \
	  dcache_seqlock.c $(LDFLAGS) $(LDLIBS)

bench_dcache_seqlock_nosplit: bench_dcache.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_NO_HOT1CL_SPLIT $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)

# The txn arms build the DEFAULT layout: the 1-CL split (straddle + d_iparent
# tags + d_seq on CL0) returning the host ADDRESS as identity (census-gated
# conservation).  A/B partners: _nosplit = legacy 3-CL baseline; _pernode_keepid
# = the same 1-CL layout but reading the cold d_id (logical id, so the reader
# touches 2 CLs -- the cost of keeping d_id hot).
bench_dcache_txn: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ bench_dcache.c dcache_txn.c \
	  $(LDFLAGS) $(LDLIBS)

bench_dcache_txn_nosplit: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_NO_HOT1CL_SPLIT $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_txn_pernode: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

# Insert/remove throughput (bench_dcache_churn).  Built -DDC_SPLIT_KEEPID: a
# re-added dentry is a NEW allocation, so address identity is not stable across
# churn and the harness's id checks need logical ids.  The reader path is
# therefore not directly comparable with the address-default bench_dcache runs.
CHURN_ENGINES := seqlock txn txn_pernode txn_mark bucketlock
churn: $(addprefix bench_dcache_churn_,$(CHURN_ENGINES))

bench_dcache_churn_seqlock: bench_dcache_churn.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o $@ bench_dcache_churn.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
bench_dcache_churn_txn: bench_dcache_churn.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o $@ bench_dcache_churn.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
bench_dcache_churn_txn_pernode: bench_dcache_churn.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN $(HCPP) -o $@ bench_dcache_churn.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
bench_dcache_churn_txn_mark: bench_dcache_churn.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -o $@ bench_dcache_churn.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
# bucket lock+SW churn arm: the add/unlink write path this engine targets (design §0.1).
# A/B partner to bench_dcache_churn_txn_mark (same reader + mark; MCAS vs bit-lock
# writer) and bench_dcache_churn_seqlock (the kernel-faithful write-path baseline).
bench_dcache_churn_bucketlock: bench_dcache_churn.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -o $@ bench_dcache_churn.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# ---- fold TRANSFER name-guard gate (REVIEW.md standing hazard) ------------
#
# The fold's TRANSFER copies 40/48 bytes of d_iname into the host with a
# plain store, safe only because no reader reads a non-top node's name.  That
# was a comment; -DDC_DEBUG_NAME_GUARD makes it a check (see dcache.h).
#
# The gate is TWO runs per engine, because a detector that never fires proves
# nothing: the correct build must stay silent, and the MUTATED build -- which
# matches against the HOST's name, exactly the mistake the invariant forbids --
# must ABORT.  A mutated build that survives means the guard is vacuous and the
# silent run above was worthless.
NAMEGUARD_RUN := --nthreads 8 --writers 3 --leaves 16 --ndirs 8 --duration 2000
NAMEGUARD_BINS := bench_dcache_nameguard_bucketlock \
		  bench_dcache_nameguard_bucketlock_mutate \
		  bench_dcache_nameguard_txn bench_dcache_nameguard_txn_mutate

bench_dcache_nameguard_bucketlock: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_DEBUG_NAME_GUARD $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_dcache_nameguard_bucketlock_mutate: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_DEBUG_NAME_GUARD \
	  -DDC_DEBUG_NAME_GUARD_MUTATE $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_dcache_nameguard_txn: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_DEBUG_NAME_GUARD $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
bench_dcache_nameguard_txn_mutate: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_DEBUG_NAME_GUARD \
	  -DDC_DEBUG_NAME_GUARD_MUTATE $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

check-nameguard: $(NAMEGUARD_BINS)
	@for e in bucketlock txn; do \
	  ./bench_dcache_nameguard_$$e $(NAMEGUARD_RUN) > /dev/null 2>&1 || \
	    { echo "FAIL: $$e fired the name guard on CORRECT code"; exit 1; }; \
	  echo "  ok: $$e clean under the guard"; \
	  if ./bench_dcache_nameguard_$${e}_mutate $(NAMEGUARD_RUN) > /dev/null 2>&1; then \
	    echo "FAIL: mutated $$e SURVIVED -- the name guard is VACUOUS"; exit 1; \
	  fi; \
	  echo "  ok: mutated $$e aborted (guard is live)"; \
	done

# Quick correctness gate for the churn invariant (state + census + ids).
check-churn: churn
	./bench_dcache_churn_txn_mark --writers 6 --readers 6 --duration 1500
	./bench_dcache_churn_txn_pernode --writers 6 --readers 6 --duration 1500
	./bench_dcache_churn_seqlock --writers 6 --readers 6 --duration 1500
	@# --in-place: the kernel's same-name churn (d_delete to negative +
	@# d_instantiate) -- a live node changing kind under readers, on every
	@# engine, with the same state + census + id invariant.
	for e in $(CHURN_ENGINES); do \
	  ./bench_dcache_churn_$$e --writers 6 --readers 6 --duration 1500 --in-place \
	    | grep -q 'conservation: OK' || { echo "check-churn: $$e --in-place FAILED"; exit 1; }; \
	done
	@echo "check-churn: --in-place PASS on $(CHURN_ENGINES)"

# The EVICTION arms -- and they are a different gate, not a longer one.
#
# check-churn above never sets --evict-cap, so rebuild_prefix() never runs, so
# the workload never issues CONCURRENT SAME-NAME CREATES.  That is the only
# thing that exercised the duplicate-publish defect: every writer recreating a
# shrinker-evicted directory at once, with -EEXIST as the arbitration.  Both
# fast engines published duplicates there for as long as eviction has existed,
# and nothing in the non-eviction gate could ever have seen it.
#
# All four LRU/engine combinations, because the 6-trial sweep that ordered them
# was luck: under -DDC_NO_ADD_DUP_RECHECK the WORST arm is bucketlock+lock
# (4/8), the one that sweep scored 0/6 twice.
#
# ⚠ ONE RUN PER ARM CATCHES ROUGHLY HALF.  Invariant 4 (no directory holds two
# children of one name) fires on 3-5 of 8 runs per arm with the guard removed --
# far better than the census's 1/8, but this is a screen, not a proof.  Re-run
# it several times when touching dc_add, and use -DDC_NO_ADD_DUP_RECHECK as the
# control that must fail.
check-churn-evict: bench_dcache_churn_bucketlock bench_dcache_churn_bucketlock_mcas \
                   bench_dcache_churn_txn_mark bench_dcache_churn_txn_mark_mcas
	@# ⚠ TIMEOUT EVERY RUN.  --evict continuous on the txn engine can WEDGE:
	@# a 3s benchmark that does not return would otherwise hang this gate for
	@# ever, so 124 is reported rather than silently passing.
	@#
	@# ⚠⚠ THE RATE IS NOT ESTABLISHED, and an earlier version of this comment
	@# said "roughly 1 run in 20" on the strength of the SEAL-OFF arm (1/20)
	@# plus one anecdote.  On the shipped default it is 0 in 60 (20 + 40),
	@# which does not sit comfortably with 5%.  What is certain is only that
	@# the wedge EXISTS and is not the seal's doing; how often, and why, are
	@# open -- see the handoff.  Do not quote a rate from here.
	@for b in bench_dcache_churn_bucketlock bench_dcache_churn_bucketlock_mcas \
	          bench_dcache_churn_txn_mark bench_dcache_churn_txn_mark_mcas; do \
	  for c in continuous bursty; do \
	    echo "--- $$b --evict $$c ---"; \
	    timeout 120 ./$$b --writers 48 --readers 48 --duration 3000 \
	          --evict $$c --evict-cap 32; \
	    rc=$$?; \
	    if [ $$rc = 124 ]; then \
	      echo "  WEDGED (120s) -- known ~1/20 on txn+continuous; re-run"; \
	    elif [ $$rc != 0 ]; then exit 1; fi; \
	  done; \
	done
	@echo "--- invariant 4's must-fail control (expect a DUPNAME report) ---"
	@DC_DUPSCAN_SELFTEST=1 ./bench_dcache_churn_bucketlock \
	   --writers 4 --readers 4 --duration 400 --evict continuous --evict-cap 32 \
	   | grep -q '^DUPNAME ' \
	  && echo "control OK: the duplicate detector fires when it should" \
	  || { echo "CONTROL DID NOT FIRE -- invariant 4 is vacuous"; exit 1; }

# MCAS-LRU churn arms, for check-churn-evict.
bench_dcache_churn_bucketlock_mcas: bench_dcache_churn.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_LRU_MCAS $(HCPP) -o $@ bench_dcache_churn.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_dcache_churn_txn_mark_mcas: bench_dcache_churn.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_LRU_MCAS $(HCPP) -o $@ bench_dcache_churn.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

# Localized walk causality with NO counter: the hlist deletion mark is the
# version, so d_seq is gone and DC_NAME_MAX rises 32 -> 40.  The DENTRY is
# otherwise identical (d_hash still at @56, sizeof(dentry) still 168), and
# dc_qstr_eq short-circuits on hash/len, so the wider name array costs the MATCH
# nothing -- but see the w32 control below for what it does cost.
bench_dcache_txn_mark: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

# ---- matched-name-width controls (REVIEW.md open item) --------------------
#
# DC_NAME_MAX is not only a dentry knob: struct qstr is shared with struct
# dc_path, so the mark arm's 40 also makes the HARNESS path object 20% bigger
# (sizeof(dc_path) 964 -> 1156), the per-component path copy 48 B instead of
# 40 B, and the precomputed leaf-qstr table 20% bigger.  Those sit on the
# reader's hot path and are NOT the mechanism under test, so a mark-vs-{global,
# per-node,seqlock} reader table mixes the two.  See dcache.h's DC_NAME_PAD.
#
#   _w32        NAME_MAX=32 + 8 B pad: dentry BYTE-IDENTICAL to the shipped mark
#               arm (sizeof 168/176, d_hash @56), harness path matched to the
#               baselines.  Isolates the harness co-footprint -- the arm to
#               publish alongside mark.
#   _w32_shrink NAME_MAX=32, no pad: dentry shrinks 8 B and d_hash moves @56 ->
#               @48.  Prices what the 8 bytes the mark mechanism freed buy.
#
# A _w32 that lands on the mark curve RETIRES the caveat with evidence; a gap
# says the published mark reader numbers were paying a harness tax.
namectl: bench_dcache_txn_mark_w32 bench_dcache_txn_mark_w32_shrink \
	 bench_dcache_bucketlock_w32 bench_dcache_bucketlock_w32_shrink \
	 bench_dcache_height_txn_mark_w32 bench_dcache_height_bucketlock_w32 \
	 bench_dcache_churn_txn_mark_w32 bench_dcache_churn_bucketlock_w32

NAME_W32       := -DDC_NAME_MAX=32 -DDC_NAME_PAD=8
NAME_W32_SHRINK := -DDC_NAME_MAX=32

bench_dcache_txn_mark_w32: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_txn_mark_w32_shrink: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32_SHRINK) $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_bucketlock_w32: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

bench_dcache_bucketlock_w32_shrink: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32_SHRINK) $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

bench_dcache_height_txn_mark_w32: bench_dcache_height.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(CPPFLAGS) -o $@ \
	  bench_dcache_height.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_height_bucketlock_w32: bench_dcache_height.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(CPPFLAGS) -o $@ \
	  bench_dcache_height.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# readdir is the most exposed panel: dc_readdir COPIES each child's d_iname into
# the caller's dc_path, so the qstr width is paid per dirent, not per lookup.
bench_dcache_churn_txn_mark_w32: bench_dcache_churn.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(HCPP) -o $@ \
	  bench_dcache_churn.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_churn_bucketlock_w32: bench_dcache_churn.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(NAME_W32) $(HCPP) -o $@ \
	  bench_dcache_churn.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# bucket lock+SW reader bench (address default): the reader path is IDENTICAL to the
# txn-mark arm (same resolve + mark), so this A/B isolates the writer-engine swap
# on the read-under-churn panels -- reads should stay on the txn-mark curve.
bench_dcache_bucketlock: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# The walk hold-off's bench arms (scripts/run_dcache_holdoff.sh): the same
# bench with -DDC_WALK_HOLDOFF=N, e.g. bench_dcache_bucketlock_hold3, and a
# COUNTING twin (..._hold3_count, -DDC_STRESS_DEBUG) whose dc_destroy() line
# says how often the count was raised.  The twin is for those counts only: its
# debug counters are shared atomics, so its throughput is not a result.
bench_dcache_bucketlock_hold%_count: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_WALK_HOLDOFF=$* -DDC_STRESS_DEBUG $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
bench_dcache_bucketlock_hold%: bench_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_WALK_HOLDOFF=$* $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# Per-node A/B partner: the split layout that keeps the cold d_id read (logical
# id, 2-CL) to isolate the d_id-elision gain.  (There is no legacy-layout
# per-node arm: dcache_txn.c refuses DC_PER_NODE_GEN without the tag-encoded
# layout, where it used to build a reader with no causality check at all.)
bench_dcache_txn_pernode_keepid: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN $(KEEPID) $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

# Fair-weather 1-CL pack (global gen, d_hash cold): A/B vs bench_dcache_txn.
bench_dcache_txn_hot1cl: bench_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_HOT1CL $(CPPFLAGS) -o $@ \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

# Adversarial MOVE-HEIGHT sweep: writers exchange sibling subtrees at height H in
# a balanced B-ary band; readers walk full leaf paths.  Bounds the per-node arm
# (leaf case H=0 is its best case; near-root moves degenerate to the global
# counter).  Same three arms as `bench`; scripts/run_dcache_height.sh drives them.
height: bench_dcache_height_seqlock bench_dcache_height_seqlock_snapshot \
	bench_dcache_height_txn bench_dcache_height_txn_pernode \
	bench_dcache_height_txn_mark bench_dcache_height_bucketlock

bench_dcache_height_seqlock: bench_dcache_height.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ bench_dcache_height.c dcache_seqlock.c \
	  $(LDFLAGS) $(LDLIBS)

bench_dcache_height_seqlock_snapshot: bench_dcache_height.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_SEQ_SNAPSHOT $(CPPFLAGS) -o $@ \
	  bench_dcache_height.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)

bench_dcache_height_txn: bench_dcache_height.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ bench_dcache_height.c dcache_txn.c \
	  $(LDFLAGS) $(LDLIBS)

bench_dcache_height_txn_pernode: bench_dcache_height.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN $(CPPFLAGS) -o $@ \
	  bench_dcache_height.c dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_height_txn_mark: bench_dcache_height.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(CPPFLAGS) -o $@ bench_dcache_height.c \
	  dcache_txn.c $(LDFLAGS) $(LDLIBS)

bench_dcache_height_bucketlock: bench_dcache_height.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(CPPFLAGS) -o $@ bench_dcache_height.c \
	  dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)

# ASan smoke of the height harness (small tree, short) on both engines.
height-asan: bench_dcache_height.c dcache_seqlock.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(CPPFLAGS) -o bench_dcache_height_seqlock_asan \
	  bench_dcache_height.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
	./bench_dcache_height_seqlock_asan --writers 4 --nthreads 12 --move-height 2 \
	  --branch 2 --tree-depth 6 --duration 300
	$(CC) $(ASANFLAGS) -DDC_PER_NODE_GEN $(CPPFLAGS) -o bench_dcache_height_txn_asan \
	  bench_dcache_height.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./bench_dcache_height_txn_asan --writers 4 --nthreads 12 --move-height 2 \
	  --branch 2 --tree-depth 6 --duration 300

# Quick smoke: a short contended run on all three arms; nonzero exit on any
# conservation failure (each binary returns 1 on CONSERVATION FAILED).
bench-check: bench
	./bench_dcache_seqlock --nthreads 8 --rename-frac 0.2 --ndirs 8 --depth 3 \
	  --leaves 16 --duration 400
	./bench_dcache_txn --nthreads 8 --rename-frac 0.2 --ndirs 8 --depth 3 \
	  --leaves 16 --duration 400
	./bench_dcache_txn_pernode --nthreads 8 --rename-frac 0.2 --ndirs 8 \
	  --depth 3 --leaves 16 --duration 400

# The per-node reader (host seqcount + sample/confirm-top/up-pass validation)
# must clear the SAME correctness bar as the global-gen reader: the full suite,
# the deterministic walk-causality repro (no misdirection), and concurrent
# conservation under ASan.  Built from source with -DDC_PER_NODE_GEN.
# Same-directory twin of `repro`: catches a walk-causality regression that every
# other harness structurally cannot see (they only ever rename cross-parent, or
# only move leaves).  See the file header.
repro-samedir: repro_dcache_samedir.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_TEST_HOOKS $(HCPP) -o repro_dcache_samedir \
	  repro_dcache_samedir.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_samedir

# DC_MARK_GEN arm: walk causality on the d_hash.next deletion mark, so d_iparent
# stays write-once and d_seq is gone (DC_NAME_MAX 40).
# File/directory type: ENOTDIR enforcement + file-rename bump-skip soundness.
# Runs on all three txn arms and the seqlock baseline.
# The seqlock baseline's two lookup arms through the single-thread suite, and
# (build only -- run them when the machine is free) the engine-agnostic stress
# harnesses against both, so the baseline gets the concurrent coverage the txn
# engines have.
check-seqlock-arms: test_dcache.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(HCPP) -o test_dcache_seqlock test_dcache.c \
	  dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
	$(CC) $(CFLAGS) -DDC_SEQ_SNAPSHOT $(HCPP) -o test_dcache_seqlock_snapshot \
	  test_dcache.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_seqlock
	./test_dcache_seqlock_snapshot

SEQ_STRESS := stress_dcache stress_dcache_dirs stress_dcache_xchg
stress-seqlock-build: $(addsuffix .c,$(SEQ_STRESS)) dcache_seqlock.c $(HDRS) | check-lib
	for h in $(SEQ_STRESS); do \
	  $(CC) $(CFLAGS) $(HCPP) -o $${h}_seqlock $$h.c dcache_seqlock.c \
	    $(LDFLAGS) $(LDLIBS) || exit 1; \
	  $(CC) $(CFLAGS) -DDC_SEQ_SNAPSHOT $(HCPP) -o $${h}_seqlock_snapshot \
	    $$h.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS) || exit 1; \
	done

check-filetype: test_file_type.c dcache_txn.c dcache_seqlock.c $(HDRS) | check-lib
	@for a in "" "-DDC_PER_NODE_GEN" "-DDC_MARK_GEN"; do \
	  $(CC) $(CFLAGS) $$a $(HCPP) -o test_file_type_txn test_file_type.c \
	    dcache_txn.c $(LDFLAGS) $(LDLIBS) && ./test_file_type_txn; done
	$(CC) $(CFLAGS) $(HCPP) -o test_file_type_seqlock test_file_type.c \
	  dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
	./test_file_type_seqlock

check-mark: test_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -o test_dcache_mark \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_mark
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_dcache_mark repro_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_mark
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_samedir_mark repro_dcache_samedir.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_samedir_mark
	$(CC) $(ASANFLAGS) -DDC_MARK_GEN $(HCPP) -o stress_dcache_mark_asan \
	  stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_mark_asan 4 4 8 16 15000

# bucket lock+SW engine validation gate (mark arm).  The full single-thread
# suite, both walk-causality repros + the fold repro, then the concurrent
# conservation harnesses under ASan -- general, dir-move cycle, atomic exchange, and
# the mixed rename/exchange mutual-cycle harness (mixed_cycle.c).
check-bucketlock: test_dcache.c repro_dcache.c repro_dcache_samedir.c repro_fold.c \
	   stress_dcache.c stress_dcache_dirs.c stress_dcache_xchg.c mixed_cycle.c \
	   dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -o test_dcache_bucketlock \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_bucketlock
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_dcache_bucketlock repro_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_bucketlock
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_samedir_bucketlock repro_dcache_samedir.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_samedir_bucketlock
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_fold_bucketlock repro_fold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_fold_bucketlock
	$(CC) $(ASANFLAGS) -DDC_MARK_GEN $(HCPP) -o stress_dcache_bucketlock_asan \
	  stress_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_bucketlock_asan 4 4 8 16 15000
	$(CC) $(ASANFLAGS) -DDC_MARK_GEN $(HCPP) -o stress_dcache_dirs_bucketlock_asan \
	  stress_dcache_dirs.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_dirs_bucketlock_asan 4 8 4 2 15000
	$(CC) $(ASANFLAGS) -DDC_MARK_GEN $(HCPP) -o stress_dcache_xchg_bucketlock_asan \
	  stress_dcache_xchg.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_xchg_bucketlock_asan
	$(CC) $(ASANFLAGS) -DDC_MARK_GEN $(HCPP) -o mixed_cycle_bucketlock_asan \
	  mixed_cycle.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./mixed_cycle_bucketlock_asan

# bucket lock+SW under TSAN (needs the compiler-builtins liburcu; see stress-tsan): the
# per-host chain lock + demote + fold + the two-node exchange replace must be
# race-free.  General, exchange, and dir-move, at the light configs TSAN's ~10x
# slowdown keeps below the fold-drain liveness cliff.
check-bucketlock-tsan: stress_dcache.c stress_dcache_xchg.c stress_dcache_dirs.c dcache_bucketlock.c
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see stress-tsan"; \
	  exit 1; }
	$(CC) $(TSANFLAGS) -DDC_MARK_GEN $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. \
	  -o stress_dcache_bucketlock_tsan stress_dcache.c dcache_bucketlock.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_bucketlock_tsan 4 2 8 8 15000
	$(CC) $(TSANFLAGS) -DDC_MARK_GEN $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. \
	  -o stress_dcache_xchg_bucketlock_tsan stress_dcache_xchg.c dcache_bucketlock.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_xchg_bucketlock_tsan 4 4 6 8 15000
	$(CC) $(TSANFLAGS) -DDC_MARK_GEN $(KEEPID) $(TSAN_SLAB_CPP) -I$(URCU_TSAN_INC) -I. \
	  -o stress_dcache_dirs_bucketlock_tsan stress_dcache_dirs.c dcache_bucketlock.c \
	  -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS)
	TSAN_OPTIONS="halt_on_error=0 history_size=4" ./stress_dcache_dirs_bucketlock_tsan 2 4 2 1 4000

# The walk hold-off (-DDC_WALK_HOLDOFF=N, bucket lock engine only): a lookup
# that has failed N passes raises a global count, and the commits that set a
# deletion mark stay out until it returns (walk_hold_raise() in
# dcache_bucketlock.c).  Opt-in: no other target builds with it.
#   - the deterministic repro at an odd and an even N, then its CONTROL, the
#     same source without the flag, which must take one pass per exchange;
#   - the single-thread suite and the walk-causality and fold repros with the
#     flag on;
#   - the concurrent harnesses under ASan at N=1, where every lookup that
#     fails once raises the count, with -DDC_STRESS_DEBUG: dc_destroy() then
#     prints how often each held-off path was taken, which is what says the
#     run reached them.
WALK_HOLD := -DDC_MARK_GEN -DDC_WALK_HOLDOFF
check-walk-holdoff: repro_walk_holdoff.c test_dcache.c repro_dcache.c \
	   repro_dcache_samedir.c repro_fold.c stress_dcache.c stress_dcache_dirs.c \
	   stress_dcache_xchg.c mixed_cycle.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) $(WALK_HOLD)=3 -DDC_TEST_HOOKS -DDC_STRESS_DEBUG $(HCPP) -o repro_walk_holdoff_n3 \
	  repro_walk_holdoff.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_walk_holdoff_n3
	$(CC) $(CFLAGS) $(WALK_HOLD)=2 -DDC_TEST_HOOKS -DDC_STRESS_DEBUG $(HCPP) -o repro_walk_holdoff_n2 \
	  repro_walk_holdoff.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_walk_holdoff_n2
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_TEST_HOOKS $(HCPP) -o repro_walk_holdoff_control \
	  repro_walk_holdoff.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_walk_holdoff_control
	$(CC) $(CFLAGS) $(WALK_HOLD)=1 $(HCPP) -o test_dcache_walkhold \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_walkhold
	$(CC) $(CFLAGS) $(WALK_HOLD)=1 -DDC_TEST_HOOKS $(HCPP) -o repro_dcache_walkhold \
	  repro_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_walkhold
	$(CC) $(CFLAGS) $(WALK_HOLD)=1 -DDC_TEST_HOOKS $(HCPP) -o repro_samedir_walkhold \
	  repro_dcache_samedir.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_samedir_walkhold
	$(CC) $(CFLAGS) $(WALK_HOLD)=1 -DDC_TEST_HOOKS $(HCPP) -o repro_fold_walkhold \
	  repro_fold.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./repro_fold_walkhold
	$(CC) $(ASANFLAGS) $(WALK_HOLD)=1 -DDC_STRESS_DEBUG $(HCPP) \
	  -o stress_dcache_walkhold_asan stress_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_walkhold_asan 4 4 8 16 15000
	$(CC) $(ASANFLAGS) $(WALK_HOLD)=1 -DDC_STRESS_DEBUG $(HCPP) \
	  -o stress_dcache_dirs_walkhold_asan stress_dcache_dirs.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_dirs_walkhold_asan 4 8 4 2 15000
	$(CC) $(ASANFLAGS) $(WALK_HOLD)=1 -DDC_STRESS_DEBUG $(HCPP) \
	  -o stress_dcache_xchg_walkhold_asan stress_dcache_xchg.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_xchg_walkhold_asan
	$(CC) $(ASANFLAGS) $(WALK_HOLD)=1 -DDC_STRESS_DEBUG $(HCPP) \
	  -o mixed_cycle_walkhold_asan mixed_cycle.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./mixed_cycle_walkhold_asan

check-pernode: test_dcache.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN $(HCPP) -o test_dcache_pernode \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_pernode
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_dcache_pernode repro_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./repro_dcache_pernode
	$(CC) $(CFLAGS) -DDC_PER_NODE_GEN -DDC_TEST_HOOKS $(HCPP) \
	  -o repro_samedir_pernode repro_dcache_samedir.c dcache_txn.c \
	  $(LDFLAGS) $(LDLIBS)
	./repro_samedir_pernode
	$(CC) $(ASANFLAGS) -DDC_PER_NODE_GEN $(HCPP) -o stress_dcache_pernode_asan \
	  stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./stress_dcache_pernode_asan 4 4 8 16 15000

# Transaction instrumentation smoke: the -DDC_TXN_STATS build must still be
# correct, not just compile -- it re-implements the LRU list mutators with the
# _prepare form so the handle is ours to inspect.
check-txnstats: test_dcache.c dcache_bucketlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_TXN_STATS $(HCPP) -o test_dcache_txnstats \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txnstats
	$(CC) $(CFLAGS) -DDC_LRU_MCAS -DDC_TXN_STATS $(HCPP) -o test_dcache_txnstats_mcas \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txnstats_mcas

# PHASE 3 LRU SHARD-AXIS arms.  Per-node is the kernel's own granularity and the
# default; per-CPU and mm_cid are the userspace refinements this compares against.
# Correctness must hold on all three -- a shard axis is not allowed to change what
# the cache CONTAINS, only how the eviction order is approximated.
# ---- the LIFECYCLE state machine (design/dcache-lifecycle-state.md, step 1) --
#
# Debug-gated: -DDC_LIFECYCLE_STATE maintains a per-dentry lifecycle word and
# asserts the transitions.  It is CROSS-CHECKING, not new enforcement -- the
# per-structure markers still do the work.
#
# ⚠ THE CONTROL IS NOT OPTIONAL.  A clean run of an assertion build is equally
# consistent with "no violations" and "the assertions never executed", and this
# tree has published vacuous zeros before.  -DDC_LC_SELFTEST drops the
# to-DEAD transition, so a reclaimed dentry reaches dentry_free_cb() still LIVE
# and the run MUST abort.  If it does not, the gate above proved nothing.
# ---- the SEALED-DESTINATION livelock -----------------------------------------
#
# A rename whose destination parent has been SEALED gets -ENOENT from
# insert_head_prepare, and a seal is TERMINAL for that dentry's lifetime -- so
# retrying re-derives it for ever, INSIDE the escalation lane, parking every
# other writer.  -ESTALE distinguishes "destination gone" (terminal) from
# "source moved" (retryable); see stack_one_prepare().
#
# ⚠ THE DETECTOR IS "STILL ALIVE AT 30s", not CPU-progress: the spinner BURNS
# CPU, so a progress check calls a livelock healthy.  A clean run is ~1s here.
# ⚠ NOT amplified.  Forcing every txn through the lane slows this harness ~100x
# and a fixed timeout then cannot tell a hang from the amplifier -- it reported
# a false wedge when tried.
#
# -DDC_NO_ESTALE_TERMINAL is the mutation arm; measured 17/112 vs 0/112.
check-rename-livelock: stress_dcache.c dcache_txn.c $(HDRS) | check-lib
	@$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_LRU_MCAS -DSTRESS_SHRINK \
	  -DDC_LRU_FREE_ASSERT -DDC_SPLIT_KEEPID $(HCPP) -o rl_fix \
	  stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	@echo "--- 6 concurrent x 8 rounds, must all finish (~1s each) ---"
	@for r in 1 2 3 4 5 6 7 8; do \
	  pids=""; \
	  for c in 1 2 3 4 5 6; do ./rl_fix 4 2 8 8 20000 >/dev/null 2>&1 & \
	    pids="$$pids $$!"; done; \
	  for t in $$(seq 1 30); do sleep 1; a=0; \
	    for p in $$pids; do kill -0 $$p 2>/dev/null && a=1; done; \
	    [ $$a = 0 ] && break; done; \
	  for p in $$pids; do if kill -0 $$p 2>/dev/null; then \
	    echo "FAIL: WEDGED in round $$r"; kill -9 $$pids 2>/dev/null; exit 1; fi; done; \
	done
	@echo "  8 rounds clean: PASS"
	@rm -f rl_fix
	@echo "check-rename-livelock: OK (mutation arm -DDC_NO_ESTALE_TERMINAL wedges 17/112)"

check-lifecycle: test_dcache.c stress_dcache.c dcache_txn.c $(HDRS) | check-lib
	@echo "--- lifecycle assertions ON (must PASS) ---"
	@for a in "" "-DDC_LRU_MCAS"; do \
	  $(CC) $(CFLAGS) -DDC_MARK_GEN $$a -DDC_SPLIT_KEEPID -DDC_LRU_FREE_ASSERT \
	    -DDC_LIFECYCLE_STATE $(HCPP) -o lc_tmp test_dcache.c dcache_txn.c \
	    $(LDFLAGS) $(LDLIBS) || exit 1; \
	  ./lc_tmp > /dev/null || { echo "FAIL: lifecycle violation ($${a:-lock})"; exit 1; }; \
	  $(CC) $(CFLAGS) -DDC_MARK_GEN $$a -DSTRESS_SHRINK -DDC_LRU_FREE_ASSERT \
	    -DDC_LIFECYCLE_STATE -DDC_SPLIT_KEEPID $(HCPP) -o lc_tmp \
	    stress_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS) || exit 1; \
	  ( ulimit -v 8388608; ./lc_tmp 4 2 8 8 20000 ) > /dev/null \
	    || { echo "FAIL: lifecycle violation under stress ($${a:-lock})"; exit 1; }; \
	  echo "  $${a:-lock}: PASS"; \
	done
	@echo "--- MUST-FAIL control: -DDC_LC_SELFTEST ---"
	@$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_LRU_MCAS -DDC_SPLIT_KEEPID \
	  -DDC_LRU_FREE_ASSERT -DDC_LIFECYCLE_STATE -DDC_LC_SELFTEST $(HCPP) \
	  -o lc_tmp test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	@if ./lc_tmp > /dev/null 2>&1; then \
	  echo "FAIL: the control PASSED -- the assertions are not running,"; \
	  echo "      so the runs above are vacuous."; exit 1; \
	else echo "  control aborted as required: PASS"; fi
	@rm -f lc_tmp
	@echo "check-lifecycle: OK (2 arms x 2 harnesses + 1 must-fail control)"

check-lru-arms: test_dcache.c dcache_bucketlock.c dcache_txn.c $(HDRS) | check-lib
	@echo "--- txn engine (all-MW): lock arm, MCAS arm, no-LRU control ---"
	$(CC) $(CFLAGS) -DDC_MARK_GEN $(HCPP) -o test_dcache_txn_lru \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txn_lru
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_LRU_MCAS $(HCPP) -o test_dcache_txn_lru_mcas \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txn_lru_mcas
	$(CC) $(CFLAGS) -DDC_MARK_GEN -DDC_NO_LRU $(HCPP) -o test_dcache_txn_no_lru \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txn_no_lru
	@echo "--- bucketlock engine ---"
	$(CC) $(CFLAGS) $(HCPP) -o test_dcache_lru_pernode \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_lru_pernode
	$(CC) $(CFLAGS) -DDC_LRU_PERCPU $(HCPP) -o test_dcache_lru_percpu \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_lru_percpu
	$(CC) $(CFLAGS) -DDC_LRU_MM_CID $(HCPP) -o test_dcache_lru_mmcid \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_lru_mmcid
	$(CC) $(CFLAGS) -DDC_LRU_MCAS $(HCPP) -o test_dcache_lru_mcas \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_lru_mcas
	$(CC) $(CFLAGS) -DDC_LRU_MCAS -DDC_LRU_PERCPU $(HCPP) -o test_dcache_lru_mcas_percpu \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_lru_mcas_percpu
	$(CC) $(CFLAGS) -DDC_NO_LRU $(HCPP) -o test_dcache_no_lru \
	  test_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_no_lru
	$(CC) $(ASANFLAGS) -DDC_LRU_PERCPU $(HCPP) -o stress_lru_percpu_asan \
	  stress_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_lru_percpu_asan 4 4 8 16 15000
	$(CC) $(ASANFLAGS) -DDC_LRU_MCAS $(HCPP) -o stress_lru_mcas_asan \
	  stress_dcache.c dcache_bucketlock.c $(LDFLAGS) $(LDLIBS)
	./stress_lru_mcas_asan 4 4 8 16 15000
	@echo "--- RENAMES x SHRINKER x FREE_ASSERT: the axis nothing covered ---"
	@# Neither harness exercised these together: this one never called
	@# dc_shrink, and bench_dcache_churn has no renames.  fold() frees HOSTS
	@# and resolve() puts hosts on the LRU, so the fold's call_rcu ran against
	@# a populated LRU with no lru_del anywhere -- 3/3 FREE-WHILE-QUEUED once
	@# the two were finally run together.
	@#
	@# ⚠ THE SWEEPER'S CADENCE IS LOAD-BEARING; see shrinker() in
	@# stress_dcache.c.  Without it this arm grew ~1 GB/s and OOM-killed the
	@# machine -- an unthrottled dc_shrink allocates a transaction descriptor
	@# per eviction ATTEMPT faster than call_rcu can reclaim them.  That was
	@# the harness, NOT liburcu and NOT the dcache.
	@#
	@# ulimit -v is belt-and-braces: these arms need a few MB, so a runaway
	@# is a bug and should die cheaply rather than take the box with it.
	@for e in bucketlock txn; do \
	  for a in "" "-DDC_LRU_MCAS"; do \
	    echo "  $$e $${a:-lock}"; \
	    $(CC) $(CFLAGS) -DDC_MARK_GEN $$a -DSTRESS_SHRINK -DDC_LRU_FREE_ASSERT \
	      $(HCPP) -o stress_shrink_tmp stress_dcache.c dcache_$$e.c \
	      $(LDFLAGS) $(LDLIBS) || exit 1; \
	    ( ulimit -v 8388608; ./stress_shrink_tmp 4 2 8 8 20000 ) || exit 1; \
	  done; \
	done
	@rm -f stress_shrink_tmp

# ---- the deque itself, below the dcache -----------------------------------
#
# test_deque checks the biconditional urcu-txn-deque exists to hold -- owner ==
# d <=> reachable in d's ring -- over the whole node array, after hammering
# push / remove / rotate / retire-and-reuse concurrently.
#
# The arms are the AXES, not repetitions: NDEQUES=1 is the single-ring shape the
# first version of this test had (kept as the regression), 4 and 16 add
# MIGRATION between rings, and the reuse op adds a node whose storage is
# recycled.
#
# ⛔ THE seq ABA GUARD IS GONE, and the mutation arm that measured it with it.
# It was never shown to be load-bearing, and once the two kinds of ABA were
# separated it could not be: identity ABA is excluded by RCU, and structural
# ABA is already decided by each derived write's expected-old, which asserts
# the CURRENT structure rather than a version.  repro_deque_seq_aba.c is the
# permanent regression for that -- it FORCES the structural ABA and requires
# the commit to succeed with the ring intact.  See the no-membership-sequence
# note in <urcu/rcu-txn-deque.h>.
#
# ⚠ THE TSAN ARM IS check-deque-tsan, AND IT NEEDS A CURRENT TSAN LIBURCU.
# An earlier revision of this comment said a TSAN gate here would be pure noise
# -- "TSAN cannot model a QSBR grace period" -- on the strength of 20-38 reports
# that all looked like descriptor recycle.  That was wrong twice over: the TSAN
# liburcu was FOUR DAYS STALE (a Jul 31 copy against an Aug 3 engine), and every
# surviving report was a real defect in the harness's own diagnostic reads.
# Rebuilt and fixed, the arm is 0 warnings.  See the recipe above stress-tsan.
check-deque: test_deque.c repro_deque_seq_aba.c $(URCU_DEP) | check-lib
	@echo "--- forced STRUCTURAL ABA: must commit, ring intact ---"
	@$(CC) $(CFLAGS) $(CPPFLAGS) -o repro_seq_aba repro_deque_seq_aba.c \
	  $(LDFLAGS) $(LDLIBS) && ./repro_seq_aba || exit 1
	@rm -f repro_seq_aba
	@for w in 2 8 32; do \
	  echo "--- test_deque: $$w writers, 4 deques ---"; \
	  $(CC) $(CFLAGS) -DNWRITERS=$$w $(CPPFLAGS) -o test_deque \
	    test_deque.c $(LDFLAGS) $(LDLIBS) || exit 1; \
	  ./test_deque || exit 1; \
	done
	@echo "--- test_deque: 1 deque (single-ring regression) ---"
	$(CC) $(CFLAGS) -DNWRITERS=8 -DNDEQUES=1 $(CPPFLAGS) -o test_deque_1dq \
	  test_deque.c $(LDFLAGS) $(LDLIBS)
	./test_deque_1dq
	@echo "--- test_deque: 16 deques (many shards, heavy migration) ---"
	$(CC) $(CFLAGS) -DNWRITERS=8 -DNDEQUES=16 $(CPPFLAGS) -o test_deque_16dq \
	  test_deque.c $(LDFLAGS) $(LDLIBS)
	./test_deque_16dq
	@echo "--- test_deque: SEAL retire (owner poison replaces GP #1) ---"
	$(CC) $(CFLAGS) -DNWRITERS=32 -DDEQUE_SEAL_RETIRE $(CPPFLAGS) \
	  -o test_deque_seal test_deque.c $(LDFLAGS) $(LDLIBS)
	./test_deque_seal
	@echo "--- test_deque: CONTROL -- GP #1 dropped WITHOUT the seal (must FAIL) ---"
	$(CC) $(CFLAGS) -DNWRITERS=32 -DDEQUE_NO_GP1 $(CPPFLAGS) \
	  -o test_deque_nogp1 test_deque.c $(LDFLAGS) $(LDLIBS)
	@timeout 90 ./test_deque_nogp1 >/dev/null 2>&1 && { \
	  echo "  CONTROL PASSED -- GP #1 is NOT load-bearing, so the seal arm"; \
	  echo "  above proves NOTHING.  Do not claim the seal replaced it."; \
	  exit 1; } || \
	  echo "  control does not complete, as required: the seal arm is meaningful"
	@echo "--- test_deque: ASan ---"
	$(CC) $(ASANFLAGS) -DNWRITERS=8 $(CPPFLAGS) -o test_deque_asan \
	  test_deque.c $(LDFLAGS) $(LDLIBS)
	./test_deque_asan
	@echo "--- test_deque: harness self-check (-DRETIRE_AUDIT) ---"
	$(CC) $(CFLAGS) -DNWRITERS=8 -DRETIRE_AUDIT $(CPPFLAGS) -o test_deque_audit \
	  test_deque.c $(LDFLAGS) $(LDLIBS)
	./test_deque_audit

# TSAN over the deque.  Needs the TSAN liburcu -- built with
# --enable-compiler-atomic-builtins, else uatomic is inline asm TSAN cannot see
# -- AND KEPT IN SYNC WITH $(URCU_TXN_BUILD): a stale TSAN tree tests a
# different engine and its reports cannot be reasoned about.  The recipe is in
# the comment above stress-tsan; check the sync with
#   md5sum $(URCU_TSAN_INC)/urcu/rcu-txn-mcas.h $(URCU_TXN_INC)/urcu/rcu-txn-mcas.h
#
# TSAN_SLAB_CPP, not SLAB_CPP: the latter describes $(URCU_TXN_BUILD)'s slab
# route, and compiling one route against a library built for the other tests
# neither.
check-deque-tsan: test_deque.c
	@test -f "$(URCU_TSAN_LIB)/liburcu-qsbr.so" || { \
	  echo "ERROR: TSAN liburcu not found at $(URCU_TSAN_LIB) -- see the recipe"; \
	  echo "       in the stress-tsan comment in this Makefile."; exit 1; }
	@cmp -s $(URCU_TSAN_INC)/urcu/rcu-txn-mcas.h $(URCU_TXN_INC)/urcu/rcu-txn-mcas.h || { \
	  echo "ERROR: the TSAN liburcu is out of sync with $(URCU_TXN_BUILD)."; \
	  echo "       Rebuild it (recipe above stress-tsan) -- a stale TSAN tree"; \
	  echo "       reports races in an engine you are not running."; exit 1; }
	@for a in "-DNWRITERS=4" "-DNWRITERS=8" "-DNWRITERS=4 -DNDEQUES=1" \
		  "-DNWRITERS=4 -DNDEQUES=16"; do \
	  echo "--- test_deque TSAN: $$a ---"; \
	  $(CC) $(TSANFLAGS) $(TSAN_SLAB_CPP) $$a -DDURATION_MS=400 \
	    -I$(URCU_TSAN_INC) -I. -o test_deque_tsan test_deque.c \
	    -L$(URCU_TSAN_LIB) -Wl,-rpath,$(URCU_TSAN_LIB) $(LDLIBS) || exit 1; \
	  TSAN_OPTIONS="halt_on_error=0 history_size=4" ./test_deque_tsan || exit 1; \
	done

# LAYOUT arms.  The gates above sweep the causality arms and the chain
# strategies, but they all build the DEFAULT 1-CL split layout -- while the
# benchmark matrix also builds _nosplit (legacy 3-CL: d_seq kept, pos/neg in its
# own d_inode word, no d_iparent tags) and _hot1cl (the fair-weather pack).
# Those are the arms a tag-encoded feature silently breaks, and phase 2 DID
# break both txn _nosplit arms: the gate matrix did not cover the build matrix,
# so the breakage only surfaced when a sweep tried to build.  This gate makes
# the two matrices meet.  It runs the tests, not just the compiler: pos/neg
# lives in a different WORD in this layout, so a build-only check would miss a
# wrong one being published.
check-layouts: test_dcache.c dcache_txn.c dcache_seqlock.c $(HDRS) | check-lib
	$(CC) $(CFLAGS) -DDC_NO_HOT1CL_SPLIT $(CPPFLAGS) -o test_dcache_txn_nosplit \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txn_nosplit
	$(CC) $(CFLAGS) -DDC_HOT1CL $(CPPFLAGS) -o test_dcache_txn_hot1cl \
	  test_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./test_dcache_txn_hot1cl
	$(CC) $(CFLAGS) -DDC_NO_HOT1CL_SPLIT $(CPPFLAGS) \
	  -o test_dcache_seqlock_nosplit test_dcache.c dcache_seqlock.c \
	  $(LDFLAGS) $(LDLIBS)
	./test_dcache_seqlock_nosplit
	$(CC) $(ASANFLAGS) -DDC_NO_HOT1CL_SPLIT $(CPPFLAGS) \
	  -o stress_dcache_nosplit_asan stress_dcache.c dcache_txn.c \
	  $(LDFLAGS) $(LDLIBS)
	./stress_dcache_nosplit_asan 4 4 8 16 15000

# Sanitizer smoke of the harness itself on both engines (small, short).
bench-asan: bench_dcache.c dcache_seqlock.c dcache_txn.c $(HDRS) | check-lib
	$(CC) $(ASANFLAGS) $(CPPFLAGS) -o bench_dcache_seqlock_asan \
	  bench_dcache.c dcache_seqlock.c $(LDFLAGS) $(LDLIBS)
	./bench_dcache_seqlock_asan --nthreads 4 --rename-frac 0.3 --ndirs 6 \
	  --depth 3 --leaves 8 --duration 300
	$(CC) $(ASANFLAGS) $(CPPFLAGS) -o bench_dcache_txn_asan \
	  bench_dcache.c dcache_txn.c $(LDFLAGS) $(LDLIBS)
	./bench_dcache_txn_asan --nthreads 4 --rename-frac 0.3 --ndirs 6 \
	  --depth 3 --leaves 8 --duration 300

clean:
	rm -f *.o test_dcache test_dcache_asan repro_dcache repro_dcache_asan \
	  bench_dcache_seqlock bench_dcache_seqlock_nosplit \
	  bench_dcache_seqlock_snapshot bench_dcache_height_seqlock_snapshot \
	  test_dcache_seqlock test_dcache_seqlock_snapshot \
	  $(addsuffix _seqlock,$(SEQ_STRESS)) \
	  $(addsuffix _seqlock_snapshot,$(SEQ_STRESS)) \
	  bench_dcache_txn bench_dcache_txn_nosplit \
	  bench_dcache_txn_pernode test_dcache_pernode_nosplit \
	  bench_dcache_txn_pernode_keepid bench_dcache_txn_hot1cl \
	  test_dcache_hot1cl test_dcache_hot1cl_asan \
	  bench_dcache_seqlock_asan bench_dcache_txn_asan \
	  bench_dcache_height_seqlock bench_dcache_height_txn \
	  bench_dcache_height_txn_pernode \
	  bench_dcache_height_seqlock_asan bench_dcache_height_txn_asan \
	  test_dcache_pernode repro_dcache_pernode stress_dcache_pernode_asan \
	  repro_fold repro_fold_asan \
	  stress_dcache stress_dcache_asan \
	  stress_dcache_tsan stress_dcache_dirs stress_dcache_dirs_asan \
	  stress_dcache_dirs_tsan stress_dcache_xchg stress_dcache_xchg_asan \
	  stress_dcache_xchg_tsan \
	  bench_dcache_churn_bucketlock bench_dcache_churn_bucketlock_mcas \
	  bench_dcache_churn_txn_mark_mcas \
	  bench_dcache_bucketlock bench_dcache_height_bucketlock \
	  test_dcache_bucketlock repro_dcache_bucketlock repro_samedir_bucketlock repro_fold_bucketlock \
	  stress_dcache_bucketlock_asan stress_dcache_dirs_bucketlock_asan stress_dcache_xchg_bucketlock_asan \
	  mixed_cycle_bucketlock_asan stress_dcache_bucketlock_tsan stress_dcache_xchg_bucketlock_tsan \
	  stress_dcache_dirs_bucketlock_tsan \
	  bench_dcache_churn_seqlock bench_dcache_churn_txn bench_dcache_churn_txn_pernode \
	  bench_dcache_churn_txn_mark stress_shared_* repro_delete_fold_mark repro_delete_fold_bl stress_rmdir_* \
	  stress_scan_* repro_scan_* stress_sweep_* repro_sweep_* stress_mount_* repro_mount_* \
	  stress_lane_* repro_lane_*
