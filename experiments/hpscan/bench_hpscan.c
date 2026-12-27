// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * bench_hpscan -- Bloom filter vs hash table vs sorted set, as the membership
 * structure that resolves a HAZARD-POINTER SCAN.
 *
 * The shape being measured
 * ------------------------
 * A hazard-pointer reclaimer periodically runs Michael's Scan(): it snapshots
 * every thread's hazard slots into a flat array H of n non-NULL pointers, then
 * walks its own retire batch of r candidate pointers and asks, for each, "is
 * this pointer in H?".  A candidate that answers yes stays retired; one that
 * answers no is freed.
 *
 * So the operation is: BUILD a membership structure over n pointers, then
 * QUERY it r times, and throw the structure away.  That is the whole subject
 * of this benchmark.  Two consequences drive the design:
 *
 *   1. The build is NOT amortized over many scans -- it is paid once per scan
 *      and reused only r times.  Michael's batch threshold is r ~= 2n, so the
 *      build can easily dominate.  A comparison that measures only query cost
 *      answers the wrong question.  Both halves are measured here, separately.
 *   2. The queries are MISS-dominated.  A retired node is rarely hazarded, so
 *      the hit rate is a swept axis whose realistic value is near zero -- and
 *      the miss is precisely where the three structures differ most (a Bloom
 *      filter exits on the first clear bit; a binary search pays its full
 *      log2(n) dependent loads; open addressing pays one probe).
 *
 * Why a Bloom filter is admissible here at all
 * --------------------------------------------
 * It is one-sided, and for this consumer the one side is the SAFE one.  A
 * false positive says "hazarded" for a node that is not, which merely defers
 * the free to a later scan; a false NEGATIVE would free a node under a live
 * reference, and the filter never produces one.  That is the same asymmetry
 * <urcu/rcu-txn-bloom.h> relies on for read-your-own-writes, pointed the other
 * way: there a false positive costs a write-set find, here it costs memory.
 * The bloom arm therefore prices an INEXACT answer, and its error is reported
 * as a first-class result column (fp), not hidden.
 *
 * The two error columns are not interchangeable.  fp is the per-query false
 * positive rate; what an implementation actually pays is fp * (freeable nodes),
 * i.e. nodes carried into the next scan.  Where the filter saturates -- too few
 * bits for n -- fp goes to 1 and NOTHING is ever freed: unbounded retention,
 * not a slow reclaim.  A fixed-width filter (the urcu default is 1024 bits) has
 * no defence against that as n grows, so bloom width here is sized per element
 * (--bloom-bpe) and the fixed-width case is reachable (--bloom-words) to show
 * exactly where it falls over.
 *
 * The arms
 * --------
 *   linear        control: no build at all, branchless scan of H per query.
 *                 Not a strawman -- for small n it is what several production
 *                 reclaimers actually do, and if none of the three structures
 *                 beats it at realistic n, that IS the answer.
 *   sorted-libc   Michael's original, exactly as perfbook's defer/hazptr.c
 *                 writes it: qsort() + bsearch() with a callback comparator.
 *   sorted-inline sorted set with the callback removed: inlined quicksort +
 *                 branchless binary search with prefetch.  Present so that a
 *                 "sorted loses" verdict cannot be blamed on qsort's callback.
 *   sorted-radix  sorted set built by 6-pass LSD radix sort (O(n), no
 *                 comparisons) -- the sort that should win at large n.
 *   hash          open addressing, linear probing, load factor 0.5, NULL
 *                 sentinel.  Clearing the table is counted as build cost.
 *   bloom         the filter, k bits, double hashed -- the hashing is bit-for-
 *                 bit the urcu one (gated below), only the width is runtime.
 *   bloom-sorted  bloom prefilter, binary search to confirm a positive: an
 *                 EXACT arm with a O(1) miss path.
 *   bloom-hash    bloom prefilter, hash probe to confirm.  Also exact.
 *
 * All arms share one avalanche (hp_mix64), so hash quality is a constant of the
 * experiment and not a confound between the hash and bloom arms.
 *
 * What keeps it honest (experiments/dcache/REVIEW.md section 4)
 * -------------------------------------------------------------
 * Rule 1, baseline fidelity: sorted-libc is the reference implementation, read
 * from perfbook/defer/hazptr.c, not from folklore -- same qsort/bsearch shape.
 * (Its comparator is written as a 3-way compare rather than perfbook's pointer
 * subtraction, which is undefined on overflow; this cannot favour the arm.)
 * The bloom arm is gated against <urcu/rcu-txn-bloom.h> itself: at the header's
 * own width and k, every answer must match urcu_txn__ryw_bloom_test() exactly,
 * so this is a measurement OF that code, not of a lookalike.
 *
 * Rule 2, gate every run on an invariant: every arm's answer set is compared
 * against a reference computed independently of all of them.  Exact arms must
 * agree exactly (count and xor-checksum); bloom arms must be a strict superset,
 * verified per candidate in an untimed validation pass.  A violation aborts the
 * run with a nonzero exit instead of printing a throughput.
 *
 * Rule 3, prove the harness can fail: --self-test drops elements from every
 * arm's build (--drop), which manufactures exactly the false negative the gate
 * exists to catch, and asserts that every arm's gate fires.  The per-config
 * "paid" line prints n, r, the number of candidates that are genuinely hazarded
 * and the sink, and the run aborts if a configuration asks for a nonzero hit
 * rate but generates no hits -- a vacuous panel cannot publish a null.
 *
 * Rule 5, strip harness ALU and interleave: nothing but build and query is
 * inside the timed region -- scenarios are materialized as flat pointer arrays
 * up front, so there is no index indirection, no RNG and no allocation in the
 * measured path.  Arms are measured INTERLEAVED, rep by rep, in one process, so
 * a machine that drifts mid-run drifts across all arms alike; the reported
 * number is the median over --reps with the spread printed beside it.
 *
 * And the scenario ring is not a sample size, it is a correctness property of
 * the harness: a real scan resolves an input it has never seen, so a ring short
 * enough for the branch predictor to memorize measures something that cannot
 * happen.  See the --scenarios check in main() for the measurement that fixed
 * the default at 16.
 *
 * Residency (--resident, three modes documented at enum residency) is a real
 * axis, not a knob: on a 32 KiB L1d the filter is the only structure whose
 * footprint does not grow with n, so how much cache the scan starts with
 * decides whether that matters at all.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <getopt.h>
#include <inttypes.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <urcu/rcu-txn-bloom.h>

/*
 * ---------------------------------------------------------------------------
 * Small utilities
 * ---------------------------------------------------------------------------
 */

static void die(const char *msg)
{
	fprintf(stderr, "bench_hpscan: %s\n", msg);
	exit(EXIT_FAILURE);
}

static void *xmalloc(size_t sz)
{
	void *p = malloc(sz ? sz : 1);

	if (!p)
		die("out of memory");
	return p;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/*
 * Pin before anything is allocated.  Unpinned, this harness measured a
 * rep-to-rep spread of up to 0.8 of the median on an otherwise idle machine:
 * a 2-socket 24-NUMA-node box migrates the thread across CCDs mid-run, and
 * since the pool and the scenarios are placed by first touch, a migration
 * turns every structure access remote.  Pinning first also fixes that
 * placement local to the measuring cpu for the whole run, which is the
 * "keep NUMA placement stable across the sweep variable" rule.
 */
static int pin_to_cpu(int cpu)
{
	cpu_set_t set;

	if (cpu < 0) {
		cpu = sched_getcpu();
		if (cpu < 0)
			return -1;
	}
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		return -1;
	return cpu;
}

static uint64_t rng_state = 0x2545f4914f6cdd1dULL;

static uint64_t rng_next(void)
{
	uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

/* Uniform in [0, bound), rejection-free enough for a benchmark generator. */
static size_t rng_below(size_t bound)
{
	return (size_t) (rng_next() % (uint64_t) bound);
}

static size_t next_pow2(size_t x)
{
	size_t p = 1;

	while (p < x)
		p <<= 1;
	return p;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *) a, y = *(const double *) b;

	return (x > y) - (x < y);
}

/*
 * ---------------------------------------------------------------------------
 * The shared avalanche.
 *
 * Byte-identical to urcu_txn__ryw_bloom_h1h2(): the same >> 2 shift and the
 * same SplitMix64 finalizer.  Every arm derives its index from this one
 * function, so the hash and bloom arms cannot differ by hash quality -- only by
 * structure.  The equivalence with the urcu header is asserted at run time
 * (bloom_gate_vs_urcu), so a change on either side is a test failure rather
 * than a silent divergence between what is measured and what ships.
 * ---------------------------------------------------------------------------
 */
static inline uint64_t hp_mix64(const void *p)
{
	uint64_t x = (uint64_t) (uintptr_t) p >> 2;

	x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 27; x *= 0x94d049bb133111ebULL;
	x ^= x >> 31;
	return x;
}

/*
 * ---------------------------------------------------------------------------
 * The hazard slots, as the reclaimer actually stores them.
 *
 * Hazard pointers do not live in the dense array every other arm here is handed
 * -- that array is stage 1's OUTPUT, a thread-private snapshot.  The shared
 * storage has two real shapes, and both are modelled because they scan very
 * differently:
 *
 *   chain        Michael's 2004 paper: a lock-free list of per-thread records,
 *                each holding K hazard slots.  Dynamic thread counts need this.
 *                Scanning it is a pointer chase, K slots per step.
 *   padded-flat  perfbook's defer/hazptr.c: ONE flat array HP[K * NR_THREADS],
 *                every entry `__attribute__((aligned(CACHE_LINE_SIZE)))` so
 *                that threads writing their own slots do not false-share.  No
 *                chase, but one pointer per 64-byte line -- an eighth of the
 *                density of the snapshot, which is a large part of why stage 1
 *                compacts at all.
 *
 * A `list`/`padded` arm is therefore not "the slow way to search n pointers".
 * It is the only kind of arm that needs NO snapshot, no allocation and no
 * build, and that is the comparison it exists to make.
 *
 * Two choices are deliberately FAVOURABLE to these arms, so that a verdict
 * against them is not a verdict against a strawman: the storage is one aligned
 * block (a prefetcher-friendly layout where separate mallocs would scatter the
 * records), and by default every slot is occupied.  A real hazard array is
 * sized for the maximum thread count and is mostly NULL -- scanning it in place
 * walks those lines and matches nothing -- so --slot-fill moves it, and
 * --list-order shuffled links the records in random rather than address order.
 */
struct hp_rec {
	struct hp_rec	*next;
	unsigned int	nr;		/* slots, occupied or not */
	void		*slot[];
};

/* Mirrors perfbook's `hazard_pointer`: one pointer, one cacheline. */
struct hp_slot {
	void *p;
} __attribute__((aligned(64)));

/*
 * Miss walks it all; hit exits early, as the real one does.  Neither carries a
 * bounds counter: the drop mutation rebuilds the storage with fewer values
 * instead, so the scan the benchmark times is the scan a reclaimer would run.
 */
static inline int list_find(const struct hp_rec *rec, void *p)
{
	for (; rec; rec = rec->next) {
		unsigned int i;

		for (i = 0; i < rec->nr; i++)
			if (rec->slot[i] == p)
				return 1;
	}
	return 0;
}

static inline int padded_find(const struct hp_slot *slot, size_t nslots,
			void *p)
{
	size_t i;

	for (i = 0; i < nslots; i++)
		if (slot[i].p == p)
			return 1;
	return 0;
}

enum dist {
	DIST_MALLOC,	/* real malloc()ed objects: the realistic default */
	DIST_SLAB,	/* one contiguous slab at a fixed stride: clustered */
	DIST_RANDOM,	/* uniform 48-bit values: the hash-friendly control */
};

struct scen {
	void		**h;		/* n hazard pointers */
	void		**cand;		/* r candidates */
	unsigned char	*is_member;	/* r bytes: the reference answer */
	size_t		ref_keep;	/* popcount of is_member */
	uint64_t	ref_cs;		/* xor of the members */
	struct hp_rec	*list;		/* the same n pointers, as records */
	void		*list_block;	/* the one allocation they are carved from */
	struct hp_slot	*padded;	/* and as a cacheline-padded flat array */
	size_t		padded_slots;
};

/*
 * ---------------------------------------------------------------------------
 * Per-arm workspace.  Allocated once at the maximum size a run will use, so no
 * arm pays an allocation inside the timed region.  A real reclaimer keeps these
 * per-thread across scans for exactly the same reason.
 * ---------------------------------------------------------------------------
 */
struct ws {
	void		**sorted;	/* n slots: the sorted copy */
	void		**scratch;	/* n slots: radix ping-pong buffer */
	void		**htab;		/* hcap slots, NULL = empty */
	size_t		hcap;		/* power of two */
	uint64_t	*bloom;		/* bwords words */
	size_t		bwords;		/* power of two */
	size_t		bbits;		/* 64 * bwords */
	unsigned int	bk;		/* bits set per element */
	void *const	*lin_h;		/* the control arm's "structure" */
	const struct hp_rec *list;	/* the chain arms' "structure" */
	const struct hp_slot *padded;	/* the padded-flat arms' "structure" */
	size_t		padded_slots;
	size_t		lin_n;		/* elements the build accepted */
};

/*
 * ---------------------------------------------------------------------------
 * The membership structures.
 *
 * Each arm is a pair of noinline functions -- build over h[0..n), then answer r
 * queries -- which is the shape of the operation itself: a scan builds once and
 * queries r times.  Splitting them buys three things.  The build is timed
 * directly rather than inferred, the query loop holds no indirect call (the
 * function pointer is resolved once per phase, not per candidate), and the
 * answer gate can attribute a per-candidate answer by calling the SAME query
 * function on one-candidate slices without rebuilding r times.
 *
 * n == 0 and r == 0 are both legal.
 * ---------------------------------------------------------------------------
 */

#define NOINLINE	__attribute__((noinline))

/*
 * Control: no structure at all, scan the dense snapshot.
 *
 * Early exit, NOT a branchless OR-reduction.  The branchless form was written
 * first, reasoning that a miss scans everything anyway so the exit buys nothing
 * while vectorization buys a lot -- and that reasoning was wrong at this repo's
 * -O2: gcc does not auto-vectorize the reduction there (checked in the
 * disassembly -- scalar cmp/sete/or, no ymm), so "branchless" only added uops
 * to a loop whose branch is perfectly predicted at a 0.1% hit rate.  It
 * measured 67.6 ns/candidate at n=128 against 36.4 for the same scan with an
 * exit, i.e. the dense control was losing to the 64-byte-strided padded-flat
 * arm it should dominate.  Keeping all three no-build arms in ONE loop style
 * also leaves layout as the only variable between them, which is the point of
 * having all three.
 */
static inline int linear_find(void *const *h, size_t n, void *p)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (h[i] == p)
			return 1;
	return 0;
}

static NOINLINE void build_linear(struct ws *w, const struct scen *s, size_t n)
{
	w->lin_h = s->h;
	w->lin_n = n;
}

static NOINLINE size_t query_linear(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	void *const *h = w->lin_h;
	size_t i, n = w->lin_n, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (linear_find(h, n, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/*
 * Control 2: no build, no snapshot, no allocation -- walk the hazard-record
 * chain the reclaimer already maintains.  Every other arm in this benchmark is
 * handed a flat snapshot array; this one is what you pay if you never build
 * one.  A miss walks the whole chain, so its query is O(n) with a dependent
 * load per record on top -- but its build is exactly zero, which at Michael's
 * r = 2n is a third of what the others are amortizing.
 */
static NOINLINE void build_list(struct ws *w, const struct scen *s, size_t n)
{
	(void) n;
	w->list = s->list;
}

static NOINLINE size_t query_list(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	const struct hp_rec *head = w->list;
	size_t i, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (list_find(head, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/*
 * The same "never snapshot" idea over perfbook's storage: the shared array
 * scanned in place.  No chase, but a 64-byte stride, so it reads one useful
 * pointer per cacheline where the snapshot reads eight.
 */
static NOINLINE void build_padded(struct ws *w, const struct scen *s, size_t n)
{
	(void) n;
	w->padded = s->padded;
	w->padded_slots = s->padded_slots;
}

static NOINLINE size_t query_padded(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	const struct hp_slot *slot = w->padded;
	size_t i, nslots = w->padded_slots, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (padded_find(slot, nslots, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/* perfbook defer/hazptr.c: qsort() then bsearch(), callback comparator. */
static int cmp_ptr(const void *a, const void *b)
{
	uintptr_t x = (uintptr_t) *(void *const *) a;
	uintptr_t y = (uintptr_t) *(void *const *) b;

	return (x > y) - (x < y);
}

static NOINLINE void build_sorted_libc(struct ws *w, const struct scen *s, size_t n)
{
	memcpy(w->sorted, s->h, n * sizeof(*s->h));
	qsort(w->sorted, n, sizeof(*w->sorted), cmp_ptr);
	w->lin_n = n;
}

static NOINLINE size_t query_sorted_libc(struct ws *w, void *const *cand,
			size_t r, uint64_t *cs_out)
{
	size_t i, n = w->lin_n, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (bsearch(&p, w->sorted, n, sizeof(*w->sorted), cmp_ptr)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/* Inlined comparisons: median-of-3 quicksort with an insertion-sort tail. */
static void isort_ptr(void **a, size_t n)
{
	size_t i, j;

	for (i = 1; i < n; i++) {
		void *v = a[i];

		for (j = i; j > 0 && (uintptr_t) a[j - 1] > (uintptr_t) v; j--)
			a[j] = a[j - 1];
		a[j] = v;
	}
}

static void qsort_ptr(void **a, size_t n)
{
	while (n > 24) {
		void *pivot, *tmp;
		size_t lo = 0, hi = n - 1, mid = n / 2;

		/* Median of three, parked at a[0]. */
		if ((uintptr_t) a[mid] < (uintptr_t) a[0]) {
			tmp = a[mid]; a[mid] = a[0]; a[0] = tmp;
		}
		if ((uintptr_t) a[hi] < (uintptr_t) a[0]) {
			tmp = a[hi]; a[hi] = a[0]; a[0] = tmp;
		}
		if ((uintptr_t) a[mid] < (uintptr_t) a[hi]) {
			tmp = a[mid]; a[mid] = a[hi]; a[hi] = tmp;
		}
		pivot = a[0];

		lo = 0;
		hi = n;
		for (;;) {
			do {
				lo++;
			} while (lo < n && (uintptr_t) a[lo] < (uintptr_t) pivot);
			do {
				hi--;
			} while ((uintptr_t) a[hi] > (uintptr_t) pivot);
			if (lo >= hi)
				break;
			tmp = a[lo]; a[lo] = a[hi]; a[hi] = tmp;
		}
		a[0] = a[hi];
		a[hi] = pivot;

		/* Recurse on the smaller half, iterate on the larger. */
		if (hi < n - hi - 1) {
			qsort_ptr(a, hi);
			a += hi + 1;
			n -= hi + 1;
		} else {
			qsort_ptr(a + hi + 1, n - hi - 1);
			n = hi;
		}
	}
	isort_ptr(a, n);
}

/*
 * Branchless lower_bound: no data-dependent branch, so a search whose direction
 * is unpredictable (which it is, over random pointers) does not pay a
 * mispredict per level.  Both possible next probes are prefetched, which is
 * what turns log2(n) dependent loads into something closer to a pipeline.
 */
static inline int sorted_find(void *const *a, size_t n, void *key)
{
	void *const *base = a;
	size_t len = n;

	if (!n)
		return 0;
	while (len > 1) {
		size_t half = len >> 1;

		__builtin_prefetch(&base[half >> 1]);
		__builtin_prefetch(&base[half + (half >> 1)]);
		base += ((uintptr_t) base[half] < (uintptr_t) key) ? half : 0;
		len -= half;
	}
	base += ((uintptr_t) base[0] < (uintptr_t) key) ? 1 : 0;
	return base < a + n && *base == key;
}

static NOINLINE void build_sorted_inline(struct ws *w, const struct scen *s, size_t n)
{
	memcpy(w->sorted, s->h, n * sizeof(*s->h));
	qsort_ptr(w->sorted, n);
	w->lin_n = n;
}

static NOINLINE size_t query_sorted(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	size_t i, n = w->lin_n, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (sorted_find(w->sorted, n, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/*
 * LSD radix sort over the 6 low bytes.  Userspace pointers on x86-64 fit in 48
 * bits, so 6 passes sort them completely; the run asserts that assumption
 * rather than trusting it (radix_ok).  O(n) build, no comparisons -- the shape
 * that should overtake quicksort as n grows.
 */
static bool radix_ok(void *const *a, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if ((uint64_t) (uintptr_t) a[i] >> 48)
			return false;
	return true;
}

static void radix_sort_ptr(void **a, void **tmp, size_t n)
{
	unsigned int pass;
	size_t count[256];

	for (pass = 0; pass < 6; pass++) {
		size_t i, sum = 0;
		void **src = (pass & 1) ? tmp : a;
		void **dst = (pass & 1) ? a : tmp;

		memset(count, 0, sizeof(count));
		for (i = 0; i < n; i++)
			count[((uintptr_t) src[i] >> (pass * 8)) & 0xff]++;
		for (i = 0; i < 256; i++) {
			size_t c = count[i];

			count[i] = sum;
			sum += c;
		}
		for (i = 0; i < n; i++)
			dst[count[((uintptr_t) src[i] >> (pass * 8)) & 0xff]++] =
				src[i];
	}
	/* 6 passes is even: the sorted result is back in a[]. */
}

static NOINLINE void build_sorted_radix(struct ws *w, const struct scen *s, size_t n)
{
	memcpy(w->sorted, s->h, n * sizeof(*s->h));
	radix_sort_ptr(w->sorted, w->scratch, n);
	w->lin_n = n;
}

/*
 * Open addressing, linear probing, load factor 0.5, NULL as the empty
 * sentinel (no hazard pointer is ever NULL -- stage 1 of the scan drops those).
 * The memset that clears the table IS build cost and is timed as such: reusing
 * a dirty table between scans is a correctness bug, and clearing it lazily with
 * generation tags costs a word per slot, which is a different structure.
 */
static inline size_t hash_slot(size_t hcap, const void *p)
{
	return (size_t) hp_mix64(p) & (hcap - 1);
}

static NOINLINE void build_hash(struct ws *w, const struct scen *s, size_t n)
{
	void **t = w->htab;
	size_t i, mask = w->hcap - 1;

	memset(t, 0, w->hcap * sizeof(*t));
	for (i = 0; i < n; i++) {
		size_t sl = hash_slot(w->hcap, s->h[i]);

		while (t[sl])
			sl = (sl + 1) & mask;
		t[sl] = s->h[i];
	}
}

static NOINLINE size_t query_hash(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	size_t i, keep = 0;
	uint64_t cs = 0;
	void **t = w->htab;
	size_t mask = w->hcap - 1;

	for (i = 0; i < r; i++) {
		void *p = cand[i];
		size_t s = hash_slot(w->hcap, p);
		void *cur;

		while ((cur = t[s]) != NULL) {
			if (cur == p) {
				keep++;
				cs ^= (uint64_t) (uintptr_t) p;
				break;
			}
			s = (s + 1) & mask;
		}
	}
	*cs_out = cs;
	return keep;
}

/*
 * The filter.  Same double-hashed k-bit scheme as <urcu/rcu-txn-bloom.h>, with
 * the width promoted from a compile-time constant to a runtime power of two so
 * a scan can size it to n (bits per element) instead of hoping 1024 bits is
 * enough.  bloom_gate_vs_urcu() asserts the two agree answer for answer at the
 * header's own width and k.
 */
static inline void bloom_h1h2(const void *p, uint64_t *h1, uint64_t *h2)
{
	uint64_t x = hp_mix64(p);

	*h1 = x & 0xffffffffULL;
	*h2 = (x >> 32) | 1;
}

static inline void bloom_set(uint64_t *bl, size_t bits, unsigned int k,
			const void *p)
{
	uint64_t h1, h2;
	unsigned int i;

	bloom_h1h2(p, &h1, &h2);
	for (i = 0; i < k; i++) {
		uint64_t idx = (h1 + (uint64_t) i * h2) & (bits - 1);

		bl[idx >> 6] |= (uint64_t) 1 << (idx & 63);
	}
}

static inline int bloom_test(const uint64_t *bl, size_t bits, unsigned int k,
			const void *p)
{
	uint64_t h1, h2;
	unsigned int i;

	bloom_h1h2(p, &h1, &h2);
	for (i = 0; i < k; i++) {
		uint64_t idx = (h1 + (uint64_t) i * h2) & (bits - 1);

		if (!(bl[idx >> 6] & ((uint64_t) 1 << (idx & 63))))
			return 0;
	}
	return 1;
}

static inline void bloom_build(struct ws *w, void *const *h, size_t n)
{
	size_t i;

	memset(w->bloom, 0, w->bwords * sizeof(*w->bloom));
	for (i = 0; i < n; i++)
		bloom_set(w->bloom, w->bbits, w->bk, h[i]);
}

static NOINLINE void build_bloom(struct ws *w, const struct scen *s, size_t n)
{
	bloom_build(w, s->h, n);
}

static NOINLINE size_t query_bloom(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out)
{
	size_t i, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (bloom_test(w->bloom, w->bbits, w->bk, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

/* Exact, with the filter as the miss fast path. */
static NOINLINE void build_bloom_sorted(struct ws *w, const struct scen *s, size_t n)
{
	bloom_build(w, s->h, n);
	memcpy(w->sorted, s->h, n * sizeof(*s->h));
	qsort_ptr(w->sorted, n);
	w->lin_n = n;
}

static NOINLINE size_t query_bloom_sorted(struct ws *w, void *const *cand,
			size_t r, uint64_t *cs_out)
{
	size_t i, n = w->lin_n, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (bloom_test(w->bloom, w->bbits, w->bk, p) &&
		    sorted_find(w->sorted, n, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

static NOINLINE void build_bloom_hash(struct ws *w, const struct scen *s, size_t n)
{
	bloom_build(w, s->h, n);
	build_hash(w, s, n);
}

static NOINLINE size_t query_bloom_hash(struct ws *w, void *const *cand,
			size_t r, uint64_t *cs_out)
{
	size_t i, keep = 0;
	uint64_t cs = 0;
	void **t = w->htab;
	size_t mask = w->hcap - 1;

	for (i = 0; i < r; i++) {
		void *p = cand[i];
		size_t s;
		void *cur;

		if (!bloom_test(w->bloom, w->bbits, w->bk, p))
			continue;
		s = hash_slot(w->hcap, p);
		while ((cur = t[s]) != NULL) {
			if (cur == p) {
				keep++;
				cs ^= (uint64_t) (uintptr_t) p;
				break;
			}
			s = (s + 1) & mask;
		}
	}
	*cs_out = cs;
	return keep;
}

/*
 * Filter over the record chain: the design with NO second structure at all.
 * The filter is built by the one walk of the chain a scan must do anyway, and a
 * positive is confirmed against that same chain -- so it is EXACT, allocates
 * nothing per scan beyond the filter itself, and never materializes a snapshot.
 *
 * Its cost model differs from every other hybrid in one way that matters for
 * sizing the filter.  A false positive here costs a FULL O(n) chain walk, not a
 * log2(n) search or a single probe, so the expected extra work per query is
 * fp * n rather than fp * log(n).  Wanting that to stay O(1) pushes the filter
 * toward fp ~ 1/n -- i.e. this arm should want materially more bits per element
 * than the others, and panel D is where that is measured rather than argued.
 *
 * The build walks the LIST, not the flat array, because that is the point of
 * the arm.  It is therefore charged a traversal the array arms are handed for
 * free (their snapshot is stage 1's output, excluded as common cost) -- the
 * `bloom` arm is the same filter built from a flat array, so the two bracket
 * what the traversal costs.
 */
static NOINLINE void build_bloom_list(struct ws *w, const struct scen *s,
			size_t n)
{
	const struct hp_rec *rec;

	(void) n;
	memset(w->bloom, 0, w->bwords * sizeof(*w->bloom));
	for (rec = s->list; rec; rec = rec->next) {
		unsigned int i;

		for (i = 0; i < rec->nr; i++)
			if (rec->slot[i])	/* a real record has NULL slots */
				bloom_set(w->bloom, w->bbits, w->bk,
					rec->slot[i]);
	}
	w->list = s->list;
}

static NOINLINE size_t query_bloom_list(struct ws *w, void *const *cand,
			size_t r, uint64_t *cs_out)
{
	const struct hp_rec *head = w->list;
	size_t i, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (bloom_test(w->bloom, w->bbits, w->bk, p) &&
		    list_find(head, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

static NOINLINE void build_bloom_padded(struct ws *w, const struct scen *s,
			size_t n)
{
	size_t i;

	(void) n;
	memset(w->bloom, 0, w->bwords * sizeof(*w->bloom));
	for (i = 0; i < s->padded_slots; i++)
		if (s->padded[i].p)
			bloom_set(w->bloom, w->bbits, w->bk, s->padded[i].p);
	w->padded = s->padded;
	w->padded_slots = s->padded_slots;
}

static NOINLINE size_t query_bloom_padded(struct ws *w, void *const *cand,
			size_t r, uint64_t *cs_out)
{
	const struct hp_slot *slot = w->padded;
	size_t i, nslots = w->padded_slots, keep = 0;
	uint64_t cs = 0;

	for (i = 0; i < r; i++) {
		void *p = cand[i];

		if (bloom_test(w->bloom, w->bbits, w->bk, p) &&
		    padded_find(slot, nslots, p)) {
			keep++;
			cs ^= (uint64_t) (uintptr_t) p;
		}
	}
	*cs_out = cs;
	return keep;
}

typedef void (*build_fn)(struct ws *w, const struct scen *s, size_t n);
typedef size_t (*query_fn)(struct ws *w, void *const *cand, size_t r,
			uint64_t *cs_out);

enum {
	ARM_LINEAR,
	ARM_LIST,
	ARM_PADDED,
	ARM_SORTED_LIBC,
	ARM_SORTED_INLINE,
	ARM_SORTED_RADIX,
	ARM_HASH,
	ARM_BLOOM,
	ARM_BLOOM_SORTED,
	ARM_BLOOM_HASH,
	ARM_BLOOM_LIST,
	ARM_BLOOM_PADDED,
	NR_ARMS,
};

static const struct {
	const char	*name;
	build_fn	build;
	query_fn	query;
	bool		exact;		/* must match the reference exactly */
} arms[NR_ARMS] = {
	[ARM_LINEAR]		= { "linear",		build_linear,		query_linear,		true },
	[ARM_LIST]		= { "list",		build_list,		query_list,		true },
	[ARM_PADDED]		= { "padded",		build_padded,		query_padded,		true },
	[ARM_SORTED_LIBC]	= { "sorted-libc",	build_sorted_libc,	query_sorted_libc,	true },
	[ARM_SORTED_INLINE]	= { "sorted-inline",	build_sorted_inline,	query_sorted,		true },
	[ARM_SORTED_RADIX]	= { "sorted-radix",	build_sorted_radix,	query_sorted,		true },
	[ARM_HASH]		= { "hash",		build_hash,		query_hash,		true },
	[ARM_BLOOM]		= { "bloom",		build_bloom,		query_bloom,		false },
	[ARM_BLOOM_SORTED]	= { "bloom-sorted",	build_bloom_sorted,	query_bloom_sorted,	true },
	[ARM_BLOOM_HASH]	= { "bloom-hash",	build_bloom_hash,	query_bloom_hash,	true },
	[ARM_BLOOM_LIST]	= { "bloom-list",	build_bloom_list,	query_bloom_list,	true },
	[ARM_BLOOM_PADDED]	= { "bloom-padded",	build_bloom_padded,	query_bloom_padded,	true },
};

/*
 * ---------------------------------------------------------------------------
 * Scenarios.
 *
 * A scenario is one complete scan input, materialized as two FLAT arrays: the
 * hazard snapshot h[n] and the retire batch cand[r].  Everything else -- the
 * sampling, the RNG, the reference answer -- happens here, outside any timed
 * region, so the measured path contains only build and query.
 *
 * Several scenarios are generated and cycled, so a batch of timed rounds is not
 * simply re-reading one L1-resident input.  Both arrays are distinct pointer
 * sets drawn from a shared pool: hazard pointers are distinct (they are
 * distinct slots' values), and candidates are distinct too (a retired node is
 * retired once).
 * ---------------------------------------------------------------------------
 */
struct pool {
	void		**ptr;		/* nr distinct pointer values */
	size_t		nr;
	void		*backing;	/* slab arm: one allocation */
	void		**blocks;	/* malloc arm: the individual blocks */
	size_t		nr_blocks;
};

static void pool_free(struct pool *p)
{
	size_t i;

	for (i = 0; i < p->nr_blocks; i++)
		free(p->blocks[i]);
	free(p->blocks);
	free(p->backing);
	free(p->ptr);
	memset(p, 0, sizeof(*p));
}

static void pool_build(struct pool *p, enum dist d, size_t nr, size_t objsize)
{
	size_t i;

	memset(p, 0, sizeof(*p));
	p->nr = nr;
	p->ptr = xmalloc(nr * sizeof(*p->ptr));

	switch (d) {
	case DIST_MALLOC:
		/*
		 * Real allocator addresses, at the alignment and clustering a
		 * heap actually produces, pointing at an interior field the way
		 * a hazard pointer points into a node.
		 */
		p->blocks = xmalloc(nr * sizeof(*p->blocks));
		for (i = 0; i < nr; i++) {
			char *b = xmalloc(objsize);

			p->blocks[i] = b;
			p->ptr[i] = b + 8;
		}
		p->nr_blocks = nr;
		break;
	case DIST_SLAB:
		p->backing = xmalloc(nr * objsize);
		for (i = 0; i < nr; i++)
			p->ptr[i] = (char *) p->backing + i * objsize + 8;
		break;
	case DIST_RANDOM:
		/*
		 * Never dereferenced -- a scan only ever compares hazard values
		 * -- so these need not be mapped.  48 bits, 16-byte aligned,
		 * never NULL: the textbook uniform case, present as a control
		 * for how much the realistic clustering costs.
		 */
		for (i = 0; i < nr; i++)
			p->ptr[i] = (void *) (uintptr_t)
				(((rng_next() & 0x0000fffffffffff0ULL) | 0x10ULL));
		break;
	}
}

/*
 * Carve the record chain for one scenario out of a single aligned block.  See
 * the struct hp_rec comment for why the layout is the list's favourable case.
 * @shuffled links the records in random order instead of address order.
 */
static size_t g_list_slots = 2;		/* Michael's K; perfbook uses 2 */
static bool g_list_shuffled;
static double g_slot_fill = 1.0;	/* occupied fraction; 1.0 favours them */

static void layouts_free(struct scen *s)
{
	free(s->list_block);
	free(s->padded);
	s->list_block = NULL;
	s->list = NULL;
	s->padded = NULL;
	s->padded_slots = 0;
}

/*
 * Materialize both shared-storage layouts over s->h[0..n).  @g_slot_fill sets
 * how many physical slots those n values are spread across, so a hazard array
 * sized for more threads than are running can be modelled; the surplus slots
 * stay NULL, which is what a real one holds and what an in-place scan walks.
 * A NULL never equals a candidate, so the scans need no NULL check -- only the
 * filter builds skip them, exactly as stage 1 does.
 */
static void layouts_build(struct scen *s, size_t n)
{
	size_t k = g_list_slots;
	size_t nslots = (size_t) ((double) n / g_slot_fill + 0.5);
	size_t nrec, recsz, i, next = 0;
	size_t *order;
	char *block;

	layouts_free(s);
	if (!n)
		return;
	if (nslots < n)
		nslots = n;

	/* Which physical slots are occupied: the first n of a permutation. */
	order = xmalloc(nslots * sizeof(*order));
	for (i = 0; i < nslots; i++)
		order[i] = i;
	for (i = 0; i < n; i++) {
		size_t j = i + rng_below(nslots - i);
		size_t t = order[i];

		order[i] = order[j];
		order[j] = t;
	}

	/* padded-flat: perfbook's HP[], one pointer per cacheline. */
	if (posix_memalign((void **) &s->padded, 64,
			nslots * sizeof(*s->padded)))
		die("out of memory");
	memset(s->padded, 0, nslots * sizeof(*s->padded));
	for (i = 0; i < n; i++)
		s->padded[order[i]].p = s->h[i];
	s->padded_slots = nslots;

	/* chain: Michael's per-thread records, k slots each. */
	nrec = (nslots + k - 1) / k;
	recsz = sizeof(struct hp_rec) + k * sizeof(void *);
	recsz = (recsz + 63) & ~(size_t) 63;	/* records are cacheline-owned */
	if (posix_memalign((void **) &block, 64, nrec * recsz))
		die("out of memory");
	memset(block, 0, nrec * recsz);
	s->list_block = block;
	for (i = 0; i < nrec; i++) {
		struct hp_rec *rec = (struct hp_rec *) (block + i * recsz);
		unsigned int j;

		for (j = 0; j < k && next < nslots; j++, next++)
			rec->slot[j] = s->padded[next].p;
		rec->nr = j;
	}

	/* Link them, in address order or shuffled. */
	for (i = 0; i < nrec; i++)
		order[i] = i;
	if (g_list_shuffled) {
		for (i = nrec; i > 1; i--) {
			size_t j = rng_below(i);
			size_t t = order[i - 1];

			order[i - 1] = order[j];
			order[j] = t;
		}
	}
	for (i = 0; i < nrec; i++) {
		struct hp_rec *rec = (struct hp_rec *)
			(block + order[i] * recsz);

		rec->next = (i + 1 < nrec) ? (struct hp_rec *)
			(block + order[i + 1] * recsz) : NULL;
	}
	s->list = (struct hp_rec *) (block + order[0] * recsz);
	free(order);
}

/*
 * Draw one scenario: n distinct hazard values and r distinct candidates of
 * which about hit_pct% are hazarded.  A partial Fisher-Yates over an index
 * permutation gives distinctness on both sides without a membership test.
 */
static void scen_build(struct scen *s, const struct pool *p, size_t *perm,
		size_t n, size_t r, double hit_frac)
{
	size_t i, take, nonhaz, hits = 0;

	if (p->nr < n + r)
		die("pool too small for n + r (raise --pool-mult)");
	memset(s, 0, sizeof(*s));	/* layouts_build() frees the old layouts */

	for (i = 0; i < p->nr; i++)
		perm[i] = i;
	take = n + r;
	for (i = 0; i < take; i++) {
		size_t j = i + rng_below(p->nr - i);
		size_t t = perm[i];

		perm[i] = perm[j];
		perm[j] = t;
	}

	s->h = xmalloc(n * sizeof(*s->h));
	s->cand = xmalloc((r ? r : 1) * sizeof(*s->cand));
	s->is_member = xmalloc(r ? r : 1);
	for (i = 0; i < n; i++)
		s->h[i] = p->ptr[perm[i]];

	/* perm[n .. n+r) are the guaranteed non-hazarded draws. */
	nonhaz = n;
	s->ref_keep = 0;
	s->ref_cs = 0;
	for (i = 0; i < r; i++) {
		bool hit = (double) rng_below(1000000) / 1000000.0 < hit_frac;

		if (hit) {
			s->cand[i] = s->h[rng_below(n)];
			s->is_member[i] = 1;
			s->ref_keep++;
			s->ref_cs ^= (uint64_t) (uintptr_t) s->cand[i];
			hits++;
		} else {
			s->cand[i] = p->ptr[perm[nonhaz++]];
			s->is_member[i] = 0;
		}
	}
	/*
	 * A hit drawn twice would make the candidate list non-distinct and, far
	 * worse, would make ref_cs cancel a genuine keep against itself.  Fold
	 * duplicates out by re-drawing misses; with hit_frac * r << n this
	 * almost never runs, and it never runs at hit_frac == 0.
	 */
	if (hits > 1) {
		for (i = 0; i < r; i++) {
			size_t j;

			if (!s->is_member[i])
				continue;
			for (j = 0; j < i; j++) {
				if (s->cand[j] != s->cand[i])
					continue;
				s->ref_keep--;
				s->ref_cs ^= (uint64_t) (uintptr_t) s->cand[i];
				s->cand[i] = p->ptr[perm[nonhaz++]];
				s->is_member[i] = 0;
				break;
			}
		}
	}
	layouts_build(s, n);
}

/*
 * The self-test scenario: candidates ARE the hazard set, every one of them a
 * member, in a shuffled order.  Deterministic on purpose -- with a random
 * candidate draw, dropping element h[n-1] from the build only manufactures a
 * detectable false negative when h[n-1] happens to be among the candidates, so
 * the mutation test would pass or fail by luck (measured: it did, ~2 arms in 8
 * per seed).  Here EVERY dropped element is queried, so a gate that can fire
 * must fire.
 */
static void scen_build_exhaustive(struct scen *s, const struct pool *p,
			size_t *perm, size_t n)
{
	size_t i;

	if (p->nr < n)
		die("pool too small");
	memset(s, 0, sizeof(*s));	/* layouts_build() frees the old layouts */
	for (i = 0; i < p->nr; i++)
		perm[i] = i;
	for (i = 0; i < n; i++) {
		size_t j = i + rng_below(p->nr - i);
		size_t t = perm[i];

		perm[i] = perm[j];
		perm[j] = t;
	}

	s->h = xmalloc(n * sizeof(*s->h));
	s->cand = xmalloc(n * sizeof(*s->cand));
	s->is_member = xmalloc(n);
	s->ref_keep = n;
	s->ref_cs = 0;
	for (i = 0; i < n; i++) {
		s->h[i] = p->ptr[perm[i]];
		s->is_member[i] = 1;
		s->ref_cs ^= (uint64_t) (uintptr_t) s->h[i];
	}
	memcpy(s->cand, s->h, n * sizeof(*s->cand));
	for (i = n; i > 1; i--) {		/* shuffle the query order */
		size_t j = rng_below(i);
		void *t = s->cand[i - 1];

		s->cand[i - 1] = s->cand[j];
		s->cand[j] = t;
	}
	layouts_build(s, n);
}

static void scen_free(struct scen *s)
{
	free(s->h);
	free(s->cand);
	free(s->is_member);
	layouts_free(s);
	memset(s, 0, sizeof(*s));
}

/*
 * ---------------------------------------------------------------------------
 * Gates
 * ---------------------------------------------------------------------------
 */

/*
 * Fidelity gate (REVIEW.md rule 1): at the header's own width and k, this
 * harness's runtime-width filter must answer exactly what the shipping
 * <urcu/rcu-txn-bloom.h> answers, for every candidate.  Without this the bloom
 * column measures a lookalike.
 */
static bool bloom_gate_vs_urcu(const struct scen *s, size_t n, size_t r)
{
	uint64_t ref[URCU_TXN_BLOOM_WORDS];
	uint64_t *mine;
	size_t bits = 64 * URCU_TXN_BLOOM_WORDS;
	size_t i;
	bool ok = true;

	mine = xmalloc(URCU_TXN_BLOOM_WORDS * sizeof(*mine));
	memset(ref, 0, sizeof(ref));
	memset(mine, 0, URCU_TXN_BLOOM_WORDS * sizeof(*mine));
	for (i = 0; i < n; i++) {
		urcu_txn__ryw_bloom_set(ref, (void **) s->h[i]);
		bloom_set(mine, bits, URCU_TXN_BLOOM_K, s->h[i]);
	}
	if (memcmp(ref, mine, sizeof(ref)) != 0)
		ok = false;
	for (i = 0; ok && i < r; i++) {
		int a = urcu_txn__ryw_bloom_test(ref, (void **) s->cand[i]);
		int b = bloom_test(mine, bits, URCU_TXN_BLOOM_K, s->cand[i]);

		if (a != b)
			ok = false;
	}
	free(mine);
	return ok;
}

/*
 * Answer gate (REVIEW.md rule 2), run untimed once per (config, arm).  Exact
 * arms must reproduce the reference set exactly.  The bloom arm must be a
 * SUPERSET: every genuinely hazarded candidate must answer kept.  A false
 * negative here is the fault that would free a node under a live reference, so
 * it aborts the run rather than annotating a column.
 *
 * Returns the number of false positives (0 for an exact arm), or SIZE_MAX on a
 * gate violation.
 */
static size_t gate_arm(int arm, struct ws *w, const struct scen *s, size_t n,
		size_t r, size_t drop)
{
	size_t i, keep, fp = 0, nbuilt = n - (drop < n ? drop : n);
	uint64_t cs = 0;
	unsigned char *ans = xmalloc(r ? r : 1);

	/*
	 * One build, then per-candidate answers from the SAME query function
	 * the timed path uses, called on one-candidate slices so answer i is
	 * attributable to candidate i.  Untimed by design.
	 */
	arms[arm].build(w, s, nbuilt);
	keep = arms[arm].query(w, s->cand, r, &cs);
	for (i = 0; i < r; i++) {
		uint64_t one_cs = 0;
		size_t one = arms[arm].query(w, &s->cand[i], 1, &one_cs);

		ans[i] = one ? 1 : 0;
	}

	for (i = 0; i < r; i++) {
		if (s->is_member[i] && !ans[i]) {
			fprintf(stderr,
				"GATE: %s reported a FALSE NEGATIVE for a hazarded pointer %p (candidate %zu)\n",
				arms[arm].name, s->cand[i], i);
			free(ans);
			return SIZE_MAX;
		}
		if (!s->is_member[i] && ans[i]) {
			if (arms[arm].exact) {
				fprintf(stderr,
					"GATE: exact arm %s reported a FALSE POSITIVE for %p (candidate %zu)\n",
					arms[arm].name, s->cand[i], i);
				free(ans);
				return SIZE_MAX;
			}
			fp++;
		}
	}
	if (arms[arm].exact && (keep != s->ref_keep || cs != s->ref_cs)) {
		fprintf(stderr,
			"GATE: exact arm %s batch answer disagrees with reference (keep %zu vs %zu, cs %" PRIx64 " vs %" PRIx64 ")\n",
			arms[arm].name, keep, s->ref_keep, cs, s->ref_cs);
		free(ans);
		return SIZE_MAX;
	}
	if (!arms[arm].exact && keep != s->ref_keep + fp) {
		fprintf(stderr,
			"GATE: %s batch keep %zu != reference %zu + fp %zu\n",
			arms[arm].name, keep, s->ref_keep, fp);
		free(ans);
		return SIZE_MAX;
	}
	free(ans);
	return fp;
}

/*
 * ---------------------------------------------------------------------------
 * Timing
 * ---------------------------------------------------------------------------
 */
/*
 * Residency: what cache state the scan starts from.  This is a real axis, and
 * getting it wrong silently decides the winner, because the whole structural
 * argument for a filter is that it is 4 KiB where the alternatives are O(n).
 *
 *   hot    The faithful model, and the default.  Stage 1 of the scan has just
 *          written H, and the retire batch is this thread's own recently
 *          retired nodes, so both are warm -- but they are a FRESH input, never
 *          scanned before.  Each round pre-touches its scenario's two arrays
 *          outside the clock and is then timed on its own, so novelty and
 *          residency are both modelled.  Costs one clock pair per round, which
 *          is calibrated and subtracted.
 *   batch  A batch of rounds under one clock pair: no per-round instrument
 *          cost, so it is the right mode for very small n where a round is
 *          near the clock's own resolution.  The price is that residency is
 *          then whatever the whole scenario ring's footprint makes it, which
 *          past a few thousand hazard slots is colder than a real scan.
 *   cold   The pessimistic bound: the cache belongs to the rest of the program
 *          between scans.  Pollutes with a buffer larger than L2 before each
 *          round.  A scan that runs rarely enough really does start here.
 */
enum residency {
	RES_HOT,
	RES_BATCH,
	RES_COLD,
};

struct cfg {
	size_t		n;		/* hazard slots */
	size_t		r;		/* retire batch */
	double		hit_frac;
	enum dist	dist;
	size_t		objsize;
	size_t		pool_mult;
	unsigned int	bloom_bpe;	/* bits per element; 0 => fixed width */
	size_t		bloom_words;	/* used when bloom_bpe == 0 */
	unsigned int	bloom_k;
	int		reps;
	int		nr_scen;
	uint64_t	min_batch_ns;
	enum residency	res;
	size_t		pollute_kb;
	size_t		drop;
	size_t		fp_probes;	/* independent sample for the fp column */
	int		cpu;		/* -1: pin to wherever we started */
	size_t		max_mem_mb;	/* refuse a config that would exceed it */
	bool		dump_reps;	/* print every rep, not just the median */
	bool		tsv;
	bool		self_test;
	unsigned int	armmask;
};

struct result {
	double	build_ns;	/* per round */
	double	query_ns;	/* per candidate */
	double	scan_ns;	/* per candidate, build included: the headline */
	double	build_share;	/* build / (build + r*query) at THIS r */
	double	r_amort;	/* candidates at which build == total query cost */
	double	fp_rate;
	double	fill;
	size_t	keep;
	double	spread;		/* (max - min) / median of scan_ns over reps */
};

static volatile uint64_t g_sink;
static int g_cpu = -1;
static char *g_pollute;
static size_t g_pollute_sz;

static void pollute_cache(void)
{
	size_t i;
	uint64_t acc = 0;

	if (!g_pollute)
		return;
	/* Touch one byte per line, write so the lines land dirty in L1/L2. */
	for (i = 0; i < g_pollute_sz; i += 64)
		g_pollute[i]++;
	for (i = 0; i < g_pollute_sz; i += 64)
		acc += (uint64_t) g_pollute[i];
	g_sink += acc;
}

/*
 * One timed measurement: nr_rounds rounds of arm @arm over the scenario ring,
 * returning nanoseconds for the whole batch.  @with_query false measures the
 * build alone -- the build is a phase of the operation, so it is timed
 * directly rather than inferred by fitting.
 */
/*
 * Bring one scenario's input into cache without measuring the cost: one touch
 * per 64-byte line of both arrays.  This is stage 1 of the scan having just
 * written H, and the retire list having been appended to over the recent past.
 */
static void touch_scen(const struct scen *s, size_t n, size_t r)
{
	uint64_t acc = 0;
	size_t i;

	for (i = 0; i < n; i += 8)
		acc += (uint64_t) (uintptr_t) s->h[i];
	for (i = 0; i < r; i += 8)
		acc += (uint64_t) (uintptr_t) s->cand[i];
	g_sink += acc;
}

static uint64_t time_rounds(int arm, struct ws *w, struct scen *scen,
			int nr_scen, size_t n, size_t r, bool with_query,
			size_t nr_rounds, size_t start, enum residency res)
{
	build_fn build = arms[arm].build;
	query_fn query = arms[arm].query;
	uint64_t total = 0;
	size_t i;

	if (res != RES_BATCH) {
		for (i = 0; i < nr_rounds; i++) {
			struct scen *s = &scen[(start + i) % (size_t) nr_scen];
			uint64_t cs = 0, t0, t1;

			if (res == RES_COLD)
				pollute_cache();
			else
				touch_scen(s, n, with_query ? r : 0);
			t0 = now_ns();
			build(w, s, n);
			if (with_query)
				g_sink += query(w, s->cand, r, &cs);
			t1 = now_ns();
			g_sink += cs;
			total += t1 - t0;
		}
		return total;
	} else {
		uint64_t t0 = now_ns(), t1;

		for (i = 0; i < nr_rounds; i++) {
			struct scen *s = &scen[(start + i) % (size_t) nr_scen];
			uint64_t cs = 0;

			build(w, s, n);
			if (with_query)
				g_sink += query(w, s->cand, r, &cs);
			g_sink += cs;
		}
		t1 = now_ns();
		return t1 - t0;
	}
}

/*
 * Cold mode pays one clock_gettime() pair per round, and after a pollution pass
 * that pair is itself a cache miss.  Measure it against an empty round and
 * subtract, so the reported cost is the scan and not the instrument.
 */
static double clock_overhead_ns(struct scen *scen, int nr_scen, size_t n,
			size_t r, size_t nr_rounds, enum residency res)
{
	uint64_t total = 0;
	size_t i;

	if (res == RES_BATCH)
		return 0.0;
	for (i = 0; i < nr_rounds; i++) {
		struct scen *s = &scen[i % (size_t) nr_scen];
		uint64_t t0, t1;

		if (res == RES_COLD)
			pollute_cache();
		else
			touch_scen(s, n, r);
		t0 = now_ns();
		__asm__ __volatile__ ("" ::: "memory");
		t1 = now_ns();
		total += t1 - t0;
	}
	return (double) total / (double) nr_rounds;
}

static size_t calibrate_rounds(int arm, struct ws *w, struct scen *scen,
			int nr_scen, size_t n, size_t r, bool with_query,
			uint64_t target_ns)
{
	uint64_t t;
	size_t rounds = 1;

	if (target_ns == 0)
		return 1;
	for (;;) {
		t = time_rounds(arm, w, scen, nr_scen, n, r, with_query, rounds,
				0, RES_BATCH);
		if (t >= target_ns / 4 || rounds >= (size_t) 1 << 22)
			break;
		rounds *= 4;
	}
	if (t == 0)
		return rounds;
	rounds = (size_t) ((double) rounds * (double) target_ns / (double) t);
	/*
	 * The floor is the WHOLE SCENARIO RING, and it is not a rounding
	 * detail.  When one round already exceeds the target -- the no-build
	 * arms at large n, where a single round is milliseconds -- the
	 * calculation returns 1, and then each rep samples a different handful
	 * of scenarios.  Scenarios differ in cost (chains differ in layout), so
	 * reps then disagree for a reason that has nothing to do with the arm:
	 * measured, the chain arm read a 14% rep spread with a median stable to
	 * 0.06%.  Covering the ring every rep makes reps comparable, and it
	 * keeps every rep above the 8-input threshold below which the branch
	 * predictor starts memorizing the inputs.
	 */
	return rounds < (size_t) nr_scen ? (size_t) nr_scen : rounds;
}

static void ws_alloc(struct ws *w, const struct cfg *c, size_t n)
{
	size_t bwords;

	w->sorted = xmalloc(n * sizeof(*w->sorted));
	w->scratch = xmalloc(n * sizeof(*w->scratch));
	w->hcap = next_pow2(n * 2 > 16 ? n * 2 : 16);
	w->htab = xmalloc(w->hcap * sizeof(*w->htab));
	if (c->bloom_bpe) {
		size_t bits = next_pow2(n * c->bloom_bpe > 64 ?
					n * c->bloom_bpe : 64);

		bwords = bits / 64;
	} else {
		bwords = c->bloom_words;
	}
	w->bwords = next_pow2(bwords ? bwords : 1);
	w->bbits = w->bwords * 64;
	w->bk = c->bloom_k;
	w->bloom = xmalloc(w->bwords * sizeof(*w->bloom));
	memset(w->bloom, 0, w->bwords * sizeof(*w->bloom));
}

static void ws_free(struct ws *w)
{
	free(w->sorted);
	free(w->scratch);
	free(w->htab);
	free(w->bloom);
	memset(w, 0, sizeof(*w));
}

static double bloom_fill(const struct ws *w)
{
	size_t i, bits = 0;

	for (i = 0; i < w->bwords; i++)
		bits += (size_t) __builtin_popcountll(w->bloom[i]);
	return (double) bits / (double) w->bbits;
}

/*
 * ---------------------------------------------------------------------------
 * Driver
 * ---------------------------------------------------------------------------
 */
static const char *res_name(enum residency r)
{
	switch (r) {
	case RES_HOT:	return "hot";
	case RES_BATCH:	return "batch";
	default:	return "cold";
	}
}

static const char *dist_name(enum dist d)
{
	switch (d) {
	case DIST_MALLOC:	return "malloc";
	case DIST_SLAB:		return "slab";
	default:		return "random";
	}
}

static int run_config(const struct cfg *c)
{
	struct pool pool;
	struct scen *scen;
	struct scen probe;
	struct ws ws;
	size_t *perm;
	size_t pool_nr, nbuilt;
	size_t rounds_full[NR_ARMS], rounds_build[NR_ARMS];
	double *full_ns, *build_ns, cl_ov, filter_fp = 0.0;
	struct result res[NR_ARMS];
	size_t fp[NR_ARMS];
	size_t total_hits = 0;
	int i, rep, arm, rc = 0;

	memset(res, 0, sizeof(res));
	memset(fp, 0, sizeof(fp));

	pool_nr = c->pool_mult * (c->n + c->r);
	if (pool_nr < c->n + c->r + 64)
		pool_nr = c->n + c->r + 64;
	if (pool_nr < c->n + c->fp_probes + 64)
		pool_nr = c->n + c->fp_probes + 64;
	/*
	 * The batching regime (r/n in the thousands) makes the pool the
	 * dominant allocation, and a config that asks for more than the box
	 * has should say so rather than be killed by the OOM reaper halfway
	 * through a sweep.  Rough but conservative: pool blocks with their
	 * allocator overhead, the scenario ring, and the fp probe set.
	 */
	{
		double mb = ((double) pool_nr * (double) (c->objsize + 24) +
			(double) c->nr_scen * ((double) (c->n + c->r) * 8.0 +
				(double) c->r + (double) c->n * 128.0) +
			(double) (c->n + c->fp_probes) * 8.0) / (1024.0 * 1024.0);

		if (mb > (double) c->max_mem_mb) {
			fprintf(stderr,
				"config needs ~%.0f MiB > --max-mem-mb %zu (n=%zu r=%zu scenarios=%d): lower --pool-mult or --scenarios\n",
				mb, c->max_mem_mb, c->n, c->r, c->nr_scen);
			rc = 1;
			goto out_early;
		}
	}
	pool_build(&pool, c->dist, pool_nr, c->objsize);
	perm = xmalloc(pool_nr * sizeof(*perm));

	scen = xmalloc((size_t) c->nr_scen * sizeof(*scen));
	for (i = 0; i < c->nr_scen; i++) {
		scen_build(&scen[i], &pool, perm, c->n, c->r, c->hit_frac);
		total_hits += scen[i].ref_keep;
	}
	/*
	 * The false-positive rate needs its own sample.  Read off the measured
	 * batch it would be an estimate from r trials -- at the realistic
	 * r = 2n and a sub-percent rate that is a handful of events, i.e. a
	 * column that swings by a factor of three on Poisson noise alone.  This
	 * is an independent draw of fp_probes candidates, none of which is
	 * hazarded by construction, so every positive it counts IS a false one.
	 */
	scen_build(&probe, &pool, perm, c->n, c->fp_probes, 0.0);
	free(perm);

	/*
	 * REVIEW.md rule 3: a panel whose subject is the hit path cannot be
	 * allowed to publish a null because it generated no hits.
	 */
	if (c->hit_frac > 0.0 && total_hits == 0) {
		fprintf(stderr,
			"VACUOUS: hit rate %.4f but no candidate is hazarded (n=%zu r=%zu)\n",
			c->hit_frac, c->n, c->r);
		rc = 1;
		goto out_scen;
	}

	ws_alloc(&ws, c, c->n);
	nbuilt = c->n - (c->drop < c->n ? c->drop : c->n);
	/*
	 * The drop mutation removes values from the SHARED STORAGE, so the
	 * scan the benchmark times carries no bounds counter for the benefit
	 * of a test.  Rebuild the layouts to match what the array arms will
	 * build from.
	 */
	if (c->drop)
		for (i = 0; i < c->nr_scen; i++)
			layouts_build(&scen[i], nbuilt);

	{
		uint64_t cs = 0;
		size_t pos;

		arms[ARM_BLOOM].build(&ws, &probe, c->n);
		pos = arms[ARM_BLOOM].query(&ws, probe.cand, c->fp_probes, &cs);
		filter_fp = c->fp_probes ?
			(double) pos / (double) c->fp_probes : 0.0;
	}

	/* Fidelity gate: this filter IS the urcu filter at the urcu width. */
	if (!c->drop && !bloom_gate_vs_urcu(&scen[0], c->n, c->r)) {
		fprintf(stderr,
			"GATE: runtime bloom disagrees with <urcu/rcu-txn-bloom.h> at WORDS=%d K=%d\n",
			URCU_TXN_BLOOM_WORDS, URCU_TXN_BLOOM_K);
		rc = 1;
		goto out_ws;
	}

	/* Answer gate, per arm, untimed. */
	for (arm = 0; arm < NR_ARMS; arm++) {
		if (!(c->armmask & (1u << arm)))
			continue;
		if (arm == ARM_SORTED_RADIX && !radix_ok(scen[0].h, c->n)) {
			fprintf(stderr,
				"GATE: sorted-radix assumes 48-bit pointers, pool violates it\n");
			rc = 1;
			goto out_ws;
		}
		fp[arm] = gate_arm(arm, &ws, &scen[0], c->n, c->r, c->drop);
		if (fp[arm] == SIZE_MAX) {
			rc = 1;
			goto out_ws;
		}
	}

	full_ns = xmalloc((size_t) c->reps * NR_ARMS * sizeof(*full_ns));
	build_ns = xmalloc((size_t) c->reps * NR_ARMS * sizeof(*build_ns));

	/*
	 * Prime every arm over the WHOLE ring before any of them is timed.  Two
	 * rounds is not priming when the ring holds 16 scenarios: the chain arm
	 * showed a settling trend across its first reps (7.17, 7.01, then
	 * 6.2-6.8 ms) as the record blocks' pages worked their way into the
	 * TLB.  Priming the ring costs one rep's worth of time per arm and
	 * removes it.
	 */
	for (arm = 0; arm < NR_ARMS; arm++) {
		if (!(c->armmask & (1u << arm)))
			continue;
		(void) time_rounds(arm, &ws, scen, c->nr_scen, nbuilt, c->r,
				true, (size_t) c->nr_scen, 0, c->res);
	}

	cl_ov = clock_overhead_ns(scen, c->nr_scen, nbuilt, c->r, 64,
			c->res);

	/* Batch sizes first, so no arm's calibration lands inside another's
	 * measured window. */
	for (arm = 0; arm < NR_ARMS; arm++) {
		if (!(c->armmask & (1u << arm)))
			continue;
		rounds_full[arm] = calibrate_rounds(arm, &ws, scen,
				c->nr_scen, nbuilt, c->r, true,
				c->min_batch_ns);
		rounds_build[arm] = calibrate_rounds(arm, &ws, scen,
				c->nr_scen, nbuilt, c->r, false,
				c->min_batch_ns);
		/*
		 * A cold round pays a full cache pollution pass, so a batch
		 * sized for 2 ms of measured work would run for minutes.  Cap
		 * it: the per-round timing means the sample is the round count,
		 * not the batch duration.
		 */
		if (c->res == RES_COLD) {
			if (rounds_full[arm] > 64)
				rounds_full[arm] = 64;
			if (rounds_build[arm] > 64)
				rounds_build[arm] = 64;
		}
	}

	/*
	 * REVIEW.md rule 5: INTERLEAVED, rep by rep.  Arm-major ordering gives
	 * each arm its own contiguous window, so anything that drifts on the
	 * scale of a window -- boost residency, another tenant, a migration --
	 * lands on one arm and shows up as that arm being slow.  Measured on
	 * this harness: arm-major produced a rep spread of 0.86 of the median
	 * for bloom-sorted and 0.36 for sorted-inline while the arms beside
	 * them read 0.003, reproducibly across runs.  That is the artifact the
	 * rule exists for, and it is invisible unless the spread is printed.
	 */
	for (rep = 0; rep < c->reps; rep++) {
		for (arm = 0; arm < NR_ARMS; arm++) {
			uint64_t t;

			if (!(c->armmask & (1u << arm)))
				continue;
			t = time_rounds(arm, &ws, scen, c->nr_scen, nbuilt,
					c->r, true, rounds_full[arm],
					(size_t) rep, c->res);
			full_ns[arm * c->reps + rep] =
				(double) t / (double) rounds_full[arm] - cl_ov;
			t = time_rounds(arm, &ws, scen, c->nr_scen, nbuilt,
					c->r, false, rounds_build[arm],
					(size_t) rep, c->res);
			build_ns[arm * c->reps + rep] =
				(double) t / (double) rounds_build[arm] - cl_ov;
		}
	}

	for (arm = 0; arm < NR_ARMS; arm++) {
		double med_full, med_build, lo, hi;
		double *fv = &full_ns[arm * c->reps];
		double *bv = &build_ns[arm * c->reps];

		if (!(c->armmask & (1u << arm)))
			continue;

		if (c->dump_reps) {
			printf("# reps %-14s full:", arms[arm].name);
			for (rep = 0; rep < c->reps; rep++)
				printf(" %.0f", fv[rep]);
			printf("  build:");
			for (rep = 0; rep < c->reps; rep++)
				printf(" %.0f", bv[rep]);
			printf("\n");
		}
		qsort(fv, (size_t) c->reps, sizeof(*fv), cmp_double);
		qsort(bv, (size_t) c->reps, sizeof(*bv), cmp_double);
		med_full = fv[c->reps / 2];
		med_build = bv[c->reps / 2];
		lo = fv[0];
		hi = fv[c->reps - 1];

		/*
		 * The control arm has no build, so subtracting the calibrated
		 * clock overhead from it can land just below zero.  Report the
		 * floor rather than a negative time.
		 */
		res[arm].build_ns = med_build > 0.0 ? med_build : 0.0;
		res[arm].query_ns = c->r ?
			(med_full - med_build) / (double) c->r : 0.0;
		res[arm].scan_ns = c->r ? med_full / (double) c->r : med_full;
		/*
		 * The two amortization columns, for the call_hazptr shape: a
		 * worker takes ONE snapshot per batch and runs many callbacks
		 * against it, so the build is divided by the batch size rather
		 * than by Michael's fixed 2n.
		 *
		 * build_share says how much of THIS scan was build.  r_amort is
		 * the design number -- the batch size at which the build stops
		 * dominating (build cost == total query cost), i.e. "sorting is
		 * worth it once your batch exceeds this many callbacks".
		 *
		 * Read r_amort ONLY beside scan_ns.  It is a ratio of two costs,
		 * so an arm with a slow query flatters itself: sorted-libc's
		 * build looks well amortized at a small batch purely because
		 * its bsearch is expensive.  Small r_amort means "the build
		 * stops mattering early", never "this arm is fast".
		 */
		res[arm].build_share = (med_full > 0.0 && med_build > 0.0) ?
			med_build / med_full : 0.0;
		res[arm].r_amort = (res[arm].query_ns > 0.0 && med_build > 0.0) ?
			med_build / res[arm].query_ns : 0.0;
		res[arm].spread = med_full > 0.0 ? (hi - lo) / med_full : 0.0;
		/*
		 * Say so rather than leaving it in a column to be noticed.  A
		 * wide spread with a stable median is a transient on the box,
		 * not an unstable arm -- but either way the row should be
		 * re-run before it is quoted, and a sweep that flags its own
		 * suspect rows does not depend on anyone reading them.
		 */
		if (res[arm].spread > 0.25)
			fprintf(stderr,
				"WARNING: %s n=%zu r=%zu: rep spread %.2f of the median -- re-run before quoting\n",
				arms[arm].name, c->n, c->r, res[arm].spread);
		/*
		 * The filter's rate, attributed to every arm that consults it.
		 * For the bloom arm it is an ERROR -- nodes retained that were
		 * freeable.  For the two exact hybrids it is not an error at
		 * all: it is the fraction of queries that fall through to the
		 * confirm, i.e. what their query cost is made of.
		 */
		if (arm == ARM_BLOOM || arm == ARM_BLOOM_SORTED ||
		    arm == ARM_BLOOM_HASH || arm == ARM_BLOOM_LIST ||
		    arm == ARM_BLOOM_PADDED) {
			res[arm].fp_rate = filter_fp;
			arms[arm].build(&ws, &scen[0], nbuilt);
			res[arm].fill = bloom_fill(&ws);
		}
	}

	/*
	 * REVIEW.md rule 3, evidence line: what the timed path actually did.  A
	 * configuration that measured nothing is visible here rather than
	 * inferred from a suspiciously flat column.
	 */
	if (!c->tsv) {
		printf("\n# n=%zu r=%zu (r/n=%.2f) hit=%.4f dist=%s obj=%zu "
			"K=%zu/%s slot-fill=%.2f (%zu slots) "
			"bloom=%zub/%u k=%u fill=%.3f %s\n",
			c->n, c->r, (double) c->r / (double) c->n, c->hit_frac,
			dist_name(c->dist), c->objsize,
			g_list_slots, g_list_shuffled ? "shuffled" : "seq",
			g_slot_fill, scen[0].padded_slots, ws.bbits,
			c->bloom_bpe, c->bloom_k, res[ARM_BLOOM].fill,
			res_name(c->res));
		printf("# paid: built=%zu queried=%zu hazarded=%zu/%zu over "
			"%d scenarios, fp sample=%zu, reps=%d, cpu=%d, "
			"sink=%" PRIx64 "\n",
			nbuilt, c->r, total_hits,
			c->r * (size_t) c->nr_scen, c->nr_scen, c->fp_probes,
			c->reps, g_cpu, g_sink);
		printf("%-14s %10s %10s %10s %7s %9s %8s %8s\n", "arm",
			"build_ns", "query_ns", "ns/cand", "build%", "r_amort",
			"fp", "spread");
	}
	for (arm = 0; arm < NR_ARMS; arm++) {
		if (!(c->armmask & (1u << arm)))
			continue;
		if (c->tsv) {
			printf("%s\t%zu\t%zu\t%.4f\t%s\t%s\t%zu\t%s\t%.3f\t%zu\t%u\t%u\t%.3f\t%.1f\t%.3f\t%.3f\t%.5f\t%.0f\t%.5f\t%.3f\n",
				arms[arm].name, c->n, c->r, c->hit_frac,
				dist_name(c->dist), res_name(c->res),
				g_list_slots,
				g_list_shuffled ? "shuffled" : "seq",
				g_slot_fill,
				ws.bbits, c->bloom_bpe, c->bloom_k,
				res[arm].build_ns, res[arm].build_ns /
					(double) (nbuilt ? nbuilt : 1),
				res[arm].query_ns, res[arm].scan_ns,
				res[arm].build_share, res[arm].r_amort,
				res[arm].fp_rate, res[arm].spread);
		} else {
			printf("%-14s %10.1f %10.3f %10.3f %6.1f%% %9.0f %8.5f %8.3f\n",
				arms[arm].name, res[arm].build_ns,
				res[arm].query_ns, res[arm].scan_ns,
				100.0 * res[arm].build_share, res[arm].r_amort,
				res[arm].fp_rate, res[arm].spread);
		}
	}

	free(full_ns);
	free(build_ns);
out_ws:
	ws_free(&ws);
out_scen:
	for (i = 0; i < c->nr_scen; i++)
		scen_free(&scen[i]);
	scen_free(&probe);
	free(scen);
	pool_free(&pool);
	return rc;
out_early:
	return rc;
}

/*
 * REVIEW.md rule 3, the mutation: drop elements from every arm's build.  That
 * manufactures precisely the false negative the answer gate exists to catch, so
 * a gate that cannot fail shows up here as a mutation that survives.  Runs at
 * hit rate 1.0 so every dropped element is certain to be queried.
 */
static int self_test(struct cfg base)
{
	int arm, failures = 0;

	printf("# self-test: every arm's gate must FIRE when its build drops an element\n");
	base.n = 64;
	base.r = 64;
	base.hit_frac = 1.0;
	base.nr_scen = 1;
	base.reps = 1;
	/*
	 * Three, not one.  The bloom arm can MASK a single dropped element with
	 * a false positive -- at the default width that is ~0.6% of the time,
	 * which would make this test flake about once in 160 runs.  Dropping
	 * three makes masking all of them ~1e-7 while keeping the mutation
	 * minimal for the exact arms.
	 */
	base.drop = 3;
	base.min_batch_ns = 0;
	base.tsv = false;

	for (arm = 0; arm < NR_ARMS; arm++) {
		struct pool pool;
		struct scen s;
		struct ws ws;
		size_t *perm, pool_nr = 4 * (base.n + base.r) + 64, res;

		pool_build(&pool, base.dist, pool_nr, base.objsize);
		perm = xmalloc(pool_nr * sizeof(*perm));
		scen_build_exhaustive(&s, &pool, perm, base.n);
		layouts_build(&s, base.n - base.drop);	/* the mutation */
		free(perm);
		ws_alloc(&ws, &base, base.n);

		res = gate_arm(arm, &ws, &s, base.n, base.r, base.drop);
		if (res != SIZE_MAX) {
			printf("  %-14s MUTATION SURVIVED -- gate is vacuous\n",
				arms[arm].name);
			failures++;
		} else {
			printf("  %-14s gate fired (as required)\n",
				arms[arm].name);
		}

		ws_free(&ws);
		scen_free(&s);
		pool_free(&pool);
	}

	/* And the unmutated control must PASS, else the gate fires always. */
	{
		struct pool pool;
		struct scen s;
		struct ws ws;
		size_t *perm, pool_nr = 4 * (base.n + base.r) + 64;

		pool_build(&pool, base.dist, pool_nr, base.objsize);
		perm = xmalloc(pool_nr * sizeof(*perm));
		scen_build_exhaustive(&s, &pool, perm, base.n);
		free(perm);
		ws_alloc(&ws, &base, base.n);
		for (arm = 0; arm < NR_ARMS; arm++) {
			if (gate_arm(arm, &ws, &s, base.n, base.r, 0) ==
					SIZE_MAX) {
				printf("  %-14s CONTROL FAILED -- gate fires without a mutation\n",
					arms[arm].name);
				failures++;
			}
		}
		ws_free(&ws);
		scen_free(&s);
		pool_free(&pool);
	}

	printf("# self-test: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}

static void usage(void)
{
	fputs(
"bench_hpscan -- bloom vs hash vs sorted set for a hazard-pointer scan\n"
"\n"
"  --n N            hazard slots in the snapshot (default 512)\n"
"  --r R            retire batch size; overrides --ratio\n"
"  --ratio F        retire batch as a multiple of n (default 2, Michael's 2H)\n"
"  --hit F          fraction of candidates that are genuinely hazarded (0.001)\n"
"  --dist D         malloc | slab | random   (default malloc)\n"
"  --objsize S      object size for malloc/slab distributions (default 64)\n"
"  --pool-mult M    address pool size as a multiple of n+r (default 4)\n"
"  --bloom-bpe B    bloom bits per hazard slot (default 16); 0 = fixed width\n"
"  --bloom-words W  fixed bloom width in 64-bit words (urcu default 16)\n"
"  --bloom-k K      bits set per element (default 3, the urcu default)\n"
"  --resident R     hot | batch | cold  (default hot; see the header)\n"
"  --pollute-kb K   cold-mode cache pollution buffer (default 4096)\n"
"  --reps N         repetitions; the median is reported (default 7)\n"
"  --scenarios N    distinct scan inputs cycled through (default 16; below 8\n"
"                   the branch predictor memorizes the sort inputs)\n"
"  --min-batch-ns N hot-mode timed batch target (default 2000000)\n"
"  --arms LIST      comma-separated arm names, or 'all' (default all)\n"
"  --drop N         drop N elements from every build (mutation; expects abort)\n"
"  --fp-probes N    independent non-member sample for the fp column (65536)\n"
"  --cpu N          pin to cpu N (default: the cpu the process starts on)\n"
"  --max-mem-mb N   refuse a config needing more than this (default 8192)\n"
"  --list-slots K   hazard slots per record in the list arms (default 2, the\n"
"                   value perfbook defer/hazptr.c uses)\n"
"  --list-order O   seq | shuffled record chain order (default seq)\n"
"  --slot-fill F    occupied fraction of the shared hazard slots (default 1.0,\n"
"                   the favourable case; a real array is mostly NULL)\n"
"  --dump-reps      print every repetition, not just the median\n"
"  --seed S         RNG seed\n"
"  --tsv            machine-readable output for the sweep driver\n"
"  --self-test      run the gate mutation test and exit\n"
"  --list-arms      print arm names and exit\n",
	stdout);
}

int main(int argc, char **argv)
{
	struct cfg c = {
		.n = 512,
		.r = 0,
		.hit_frac = 0.001,
		.dist = DIST_MALLOC,
		.objsize = 64,
		.pool_mult = 4,
		.bloom_bpe = 16,
		.bloom_words = URCU_TXN_BLOOM_WORDS,
		.bloom_k = URCU_TXN_BLOOM_K,
		.reps = 7,
		.nr_scen = 16,
		.min_batch_ns = 2000000,
		.res = RES_HOT,
		.pollute_kb = 4096,
		.drop = 0,
		.fp_probes = 65536,
		.cpu = -1,
		.max_mem_mb = 8192,
		.dump_reps = false,
		.tsv = false,
		.self_test = false,
		.armmask = (1u << NR_ARMS) - 1,
	};
	double ratio = 2.0;
	int opt, i;

	static const struct option lo[] = {
		{ "n",		required_argument, NULL, 'n' },
		{ "r",		required_argument, NULL, 'r' },
		{ "ratio",	required_argument, NULL, 'R' },
		{ "hit",	required_argument, NULL, 'H' },
		{ "dist",	required_argument, NULL, 'd' },
		{ "objsize",	required_argument, NULL, 'o' },
		{ "pool-mult",	required_argument, NULL, 'P' },
		{ "bloom-bpe",	required_argument, NULL, 'b' },
		{ "bloom-words",required_argument, NULL, 'w' },
		{ "bloom-k",	required_argument, NULL, 'k' },
		{ "resident",	required_argument, NULL, 'e' },
		{ "pollute-kb",	required_argument, NULL, 'p' },
		{ "reps",	required_argument, NULL, 'x' },
		{ "scenarios",	required_argument, NULL, 's' },
		{ "min-batch-ns", required_argument, NULL, 'm' },
		{ "arms",	required_argument, NULL, 'a' },
		{ "drop",	required_argument, NULL, 'D' },
		{ "fp-probes",	required_argument, NULL, 'f' },
		{ "cpu",	required_argument, NULL, 'c' },
		{ "max-mem-mb",	required_argument, NULL, 'M' },
		{ "list-slots",	required_argument, NULL, 'K' },
		{ "list-order",	required_argument, NULL, 'O' },
		{ "slot-fill",	required_argument, NULL, 'F' },
		{ "dump-reps",	no_argument,	   NULL, 'U' },
		{ "seed",	required_argument, NULL, 'S' },
		{ "tsv",	no_argument,	   NULL, 't' },
		{ "self-test",	no_argument,	   NULL, 'T' },
		{ "list-arms",	no_argument,	   NULL, 'L' },
		{ "help",	no_argument,	   NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};

	while ((opt = getopt_long(argc, argv, "", lo, NULL)) != -1) {
		switch (opt) {
		case 'n': c.n = strtoul(optarg, NULL, 0); break;
		case 'r': c.r = strtoul(optarg, NULL, 0); break;
		case 'R': ratio = strtod(optarg, NULL); break;
		case 'H': c.hit_frac = strtod(optarg, NULL); break;
		case 'd':
			if (!strcmp(optarg, "malloc"))
				c.dist = DIST_MALLOC;
			else if (!strcmp(optarg, "slab"))
				c.dist = DIST_SLAB;
			else if (!strcmp(optarg, "random"))
				c.dist = DIST_RANDOM;
			else
				die("unknown --dist");
			break;
		case 'o': c.objsize = strtoul(optarg, NULL, 0); break;
		case 'P': c.pool_mult = strtoul(optarg, NULL, 0); break;
		case 'b': c.bloom_bpe = strtoul(optarg, NULL, 0); break;
		case 'w': c.bloom_words = strtoul(optarg, NULL, 0); break;
		case 'k': c.bloom_k = strtoul(optarg, NULL, 0); break;
		case 'e':
			if (!strcmp(optarg, "cold"))
				c.res = RES_COLD;
			else if (!strcmp(optarg, "hot"))
				c.res = RES_HOT;
			else if (!strcmp(optarg, "batch"))
				c.res = RES_BATCH;
			else
				die("unknown --resident");
			break;
		case 'p': c.pollute_kb = strtoul(optarg, NULL, 0); break;
		case 'x': c.reps = atoi(optarg); break;
		case 's': c.nr_scen = atoi(optarg); break;
		case 'm': c.min_batch_ns = strtoull(optarg, NULL, 0); break;
		case 'D': c.drop = strtoul(optarg, NULL, 0); break;
		case 'f': c.fp_probes = strtoul(optarg, NULL, 0); break;
		case 'c': c.cpu = atoi(optarg); break;
		case 'M': c.max_mem_mb = strtoul(optarg, NULL, 0); break;
		case 'K':
			g_list_slots = strtoul(optarg, NULL, 0);
			if (!g_list_slots)
				die("--list-slots must be >= 1");
			break;
		case 'F':
			g_slot_fill = strtod(optarg, NULL);
			if (g_slot_fill <= 0.0 || g_slot_fill > 1.0)
				die("--slot-fill must be in (0, 1]");
			break;
		case 'O':
			if (!strcmp(optarg, "shuffled"))
				g_list_shuffled = true;
			else if (!strcmp(optarg, "seq"))
				g_list_shuffled = false;
			else
				die("unknown --list-order");
			break;
		case 'U': c.dump_reps = true; break;
		case 'S': rng_state = strtoull(optarg, NULL, 0); break;
		case 't': c.tsv = true; break;
		case 'T': c.self_test = true; break;
		case 'L':
			for (i = 0; i < NR_ARMS; i++)
				printf("%s\n", arms[i].name);
			return 0;
		case 'a': {
			char *dup = strdup(optarg), *tok;

			if (!dup)
				die("out of memory");
			if (strcmp(dup, "all")) {
				c.armmask = 0;
				for (tok = strtok(dup, ","); tok;
				     tok = strtok(NULL, ",")) {
					int found = 0;

					for (i = 0; i < NR_ARMS; i++) {
						if (strcmp(tok, arms[i].name))
							continue;
						c.armmask |= 1u << i;
						found = 1;
					}
					if (!found)
						die("unknown arm in --arms");
				}
			}
			free(dup);
			break;
		}
		case 'h': usage(); return 0;
		default: usage(); return 1;
		}
	}

	if (c.reps < 1 || c.nr_scen < 1)
		die("--reps and --scenarios must be >= 1");
	/*
	 * A short scenario ring is not a small sample -- it is a WRONG one.  A
	 * real scan sorts an input it has never seen; a harness that re-sorts
	 * the same few arrays thousands of times lets the branch predictor
	 * learn their comparison outcomes.  Measured here at n=2048: 4
	 * scenarios put sorted-inline's build at 18.0 us, 16 put it at 56.6 us
	 * -- a 3.2x fictitious speedup -- and perf attributes it exactly:
	 * 689k branch-misses at 4 against 3.42M at 16, with L1-dcache misses
	 * flat (1.16M vs 1.42M).  It is flat from 8 scenarios up.  The
	 * branchless arms (radix, the binary search, the filter) never showed
	 * it, so the artifact silently favours precisely the structure the
	 * literature recommends.
	 */
	if (c.nr_scen < 8)
		fprintf(stderr,
			"WARNING: --scenarios %d < 8: comparison-sort arms are memorizable and will read fast\n",
			c.nr_scen);
	if (c.bloom_k < 1 || c.bloom_k > 16)
		die("--bloom-k out of range");
	if (!c.n)
		die("--n must be >= 1");
	if (!c.r)
		c.r = (size_t) ((double) c.n * ratio);
	if (!c.r)
		c.r = 1;

	g_cpu = pin_to_cpu(c.cpu);
	if (g_cpu < 0)
		die("cannot pin to a cpu");

	if (c.res == RES_COLD) {
		g_pollute_sz = c.pollute_kb * 1024;
		g_pollute = xmalloc(g_pollute_sz);
		memset(g_pollute, 1, g_pollute_sz);
	}

	if (c.self_test)
		return self_test(c);

	return run_config(&c);
}
