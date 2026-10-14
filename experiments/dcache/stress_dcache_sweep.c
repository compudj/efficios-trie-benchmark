// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * stress_dcache_sweep.c -- THE SWEEP vs MOVES: dc_sweep() of a directory while
 * renames and exchanges move directories around below it, into it and out.
 *
 * dc_sweep() (dcache.h) is the kernel's d_walk() without rename_lock.  It
 * keeps no stack: it comes back from a directory through the parent that the
 * directory has by then, and what keeps it from coming out somewhere else is
 * one look at the directory, for a shell.  repro_sweep.c has the cases, one
 * move at a time; this runs the sweep against movers at full speed, for the
 * windows that no hook stands in and for what the cases did not think of.
 *
 * The tree.  /r with D directories /r/d<i>; in each, ST files and a directory
 * p<i> that holds ST more.  /o beside it with E directories /o/e<j>, each with
 * ST files.  All of that is FIXED: nothing ever renames or moves it, and it is
 * made first, so that in every list it comes after what the movers bring.
 *
 * Each MOVER owns F files in the /r/d<i>, and two directories g<m> and j<m>,
 * each with GF files and a directory with one file in it.  It picks among:
 *   - a file to another /r/d<i>;
 *   - one of its directories to another directory on the same side;
 *   - one of its directories out of /r into some /o/e<j>, or back in;
 *   - one of its directories renamed where it is;
 *   - its two directories exchanged, wherever they are;
 *   - two of its files exchanged; a file renamed where it is.
 * Nothing else touches a mover's objects, so every one of its operations must
 * succeed.
 *
 * Moved that often, those two directories wear a shell all the time: a fold
 * comes a grace period after the move and the next move does not wait for it.
 * A sweep with the skip stays out of them, and a plain one stops when it
 * leaves the first.  So each mover also owns a BIG directory b<m>, with BIG
 * files, which it moves seldom and PATIENTLY: it waits for every callback
 * queued so far (rcu_barrier()), so that b<m> wears no shell, lets the sweeps
 * come to it, and moves it then, to another directory, out of /r or back.  A
 * sweep is in b<m> most of the time it runs, went in when no shell was there,
 * and has to find the one that the move put on.  The sixth argument is how
 * many operations in a thousand are of that kind.
 *
 * SWEEPERS call dc_sweep() in a loop, of /r or of one /r/d<i>, plain and with
 * DC_SWEEP_SKIP in turn.  What each sweep is held to:
 *
 *   LEFT ITS ROOT   no fixed object from outside the root is in it: not what
 *                   is in /o, not /r itself, and for a sweep of /r/d<i> not
 *                   what is in another /r/d<j>.  This holds of a sweep that
 *                   stopped as well, here: no mover puts anything fixed into
 *                   a directory that moves.
 *   MISSED          a sweep that does not say it stopped has every fixed
 *                   object of its root in it,
 *   TWICE           once each.
 * A sweep that stopped is held to the first only, and how much of its root it
 * had read is printed.  That a sweep ends is the gate's timeout.
 *
 * At rest, every fold done: one sweep of /r must not stop, must stay out of
 * nothing, and must report each object below /r once, by the movers' own
 * account of where they left theirs.
 *
 * WITH THE LANE (-DDC_SB_LANE, and the seventh argument): each sweeper asks
 * for DC_SWEEP_EXACT, which raises the lane of the super block, once in that
 * many microseconds on average.  Far enough apart, the lane comes down between
 * two of them and goes up again with moves under way that read it down.  A
 * sweep that says it is exact, whether it asked or found the lane up, is held
 * to more:
 *
 *   NOT EXACT       one that asked says so, and did not stop;
 *   MISSED          it has every fixed object of its root, and, of /r, every
 *                   file of every mover: those never leave /r, whatever moves
 *                   them from one directory to another meanwhile;
 *   TWICE           and nothing twice, fixed or not.
 * With -DDC_TEST_HOOKS as well, one move in four that read the lane down
 * dawdles for a few microseconds before it goes on, as one that was preempted
 * would: that is the move which a lane raised without its wait lets through.
 *
 * The gate (make check-sweep) also runs these, which must FAIL:
 *   -DDC_TEST_SWEEP_NO_CHECK     no look at the shell on the way out
 * The other two broken builds are out of this harness's reach, and
 * repro_sweep.c has a case for each: the look made once, before the parent is
 * read, is a window of two loads; and a fold that does not wait for a grace
 * period breaks the names under every lookup before it breaks a sweep.
 *
 * Usage: ./stress_dcache_sweep [movers [sweepers [dirs [files [moves
 *                               [patient/1000 [exact-every-us]]]]]]]
 * Exit 0 = no sweep left its root, missed or repeated; 1 = anomaly.
 */

#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <urcu-qsbr.h>
#include <urcu/uatomic.h>

#include "dcache.h"
#include "dcache_bench_rand.h"

static int M = 3;			/* mover threads */
static int S = 2;			/* sweeper threads */
static int D = 6;			/* directories /r/d0../r/d(D-1) */
static int F = 4;			/* files per mover */
static long MOVES = 40000;		/* operations per mover */
static int PATIENT_PM = 2;		/* per mille on the big directory */
static long EXACT_US;			/* a sweeper asks for an exact one that often */

#define E		3		/* directories /o/e<j> */
#define ST		4		/* fixed files in a directory */
#define GF		6		/* files in a directory of a mover */
#define BIG		512		/* files in its big directory */

static struct dcache *g_dc;
static int g_stop;

#define ROOT_ID		1000000ULL
#define OUT_ID		1000001ULL
#define DIR_ID_BASE	2000000ULL	/* /r/d<i> */
#define FIX_ID_BASE	3000000ULL	/* what is fixed in /r/d<i>: a block each */
#define EDIR_ID_BASE	4000000ULL	/* /o/e<j> */
#define EFIX_ID_BASE	5000000ULL	/* the files in them */
#define MOV_ID_BASE	6000000ULL	/* what the movers own */
#define BIG_ID_BASE	7000000ULL	/* the files in their big directories */

/* Fixed in /r/d<i>: ST files, the directory p<i>, ST files in it. */
#define FIX_BLK		(2 * ST + 1)
#define NFIX		(D * FIX_BLK)
/*
 * Of a mover: F files, two directories, in each of them GF files, a directory
 * and a file; and the big directory.
 */
#define DIR_BLK		(GF + 2)
#define PER_MOVER	(F + 2 + 2 * DIR_BLK + 1)
#define NMOV		(M * PER_MOVER)

#define SWEEP_CAP	(1L << 16)

static void mkpath(struct dc_path *p, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void mkpath(struct dc_path *p, const char *fmt, ...)
{
	char buf[DC_NAME_MAX * 4];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (dc_path_parse(p, buf) != 0) {
		fprintf(stderr, "bad path %s\n", buf);
		exit(2);
	}
}

#if defined(DC_TEST_HOOKS) && defined(DC_SB_LANE)
extern void (*dc_test_lane_move_hook)(int slow);
static __thread uint64_t t_dawdle;

/* In a move, after its look at the lane and before anything else. */
static void dawdle_hook(int slow)
{
	long n;

	if (slow || !t_dawdle || xrange(&t_dawdle, 4))
		return;
	for (n = (long) xrange(&t_dawdle, 4001); n > 0; n--)
		caa_cpu_relax();
}
#endif

struct mover {
	int m;
	uint64_t rng;
	int *loc;			/* where each file is: which /r/d<i> */
	unsigned char *alt;		/* which of its two names it has */
	/*
	 * The two names g<m> and j<m>: where each is, /r/d<i> for i >= 0 and
	 * /o/e<j> for -1 - j, and which spelling it has.  An exchange leaves
	 * the names where they are and swaps what they name.
	 */
	int dloc[2];
	unsigned char dalt[2];
	int swapped;
	int bloc;			/* where b<m> is, likewise */
	long moves, dirmoves, crossings, dirrenames, direxchanges, xchgs,
	     renames, patient, errs;
};

static void file_path(const struct mover *mv, int k, struct dc_path *p)
{
	mkpath(p, "/r/d%d/%c%d_%d", mv->loc[k], mv->alt[k] ? 'F' : 'f', mv->m, k);
}

static void dir_path(const struct mover *mv, int n, struct dc_path *p)
{
	char c = (char) ((n ? 'j' : 'g') - (mv->dalt[n] ? 'a' - 'A' : 0));

	if (mv->dloc[n] >= 0)
		mkpath(p, "/r/d%d/%c%d", mv->dloc[n], c, mv->m);
	else
		mkpath(p, "/o/e%d/%c%d", -1 - mv->dloc[n], c, mv->m);
}

static void big_path(const struct mover *mv, struct dc_path *p)
{
	if (mv->bloc >= 0)
		mkpath(p, "/r/d%d/b%d", mv->bloc, mv->m);
	else
		mkpath(p, "/o/e%d/b%d", -1 - mv->bloc, mv->m);
}

/* Somewhere else than @here among @n places. */
static int other(struct mover *mv, int here, int n)
{
	int j = (int) xrange(&mv->rng, (uint32_t) (n - 1));

	return j >= here ? j + 1 : j;
}

static void *mover(void *arg)
{
	struct mover *mv = arg;
	struct call_rcu_data *crdp;
	long it;

	dc_register_thread();
	crdp = create_call_rcu_data(0, -1);
	if (crdp)
		set_thread_call_rcu_data(crdp);
#if defined(DC_TEST_HOOKS) && defined(DC_SB_LANE)
	if (EXACT_US)
		t_dawdle = mv->rng ^ 0xd1b54a32d192ed03ULL;
#endif
	for (it = 0; it < MOVES; it++) {
		unsigned int op = xrange(&mv->rng, 100);
		int k = (int) xrange(&mv->rng, (uint32_t) F);
		int n = (int) xrange(&mv->rng, 2);
		struct dc_path a, b;
		int ret;

		if ((int) xrange(&mv->rng, 1000) < PATIENT_PM) {
			rcu_barrier();		/* b<m> wears no shell by now */
			rcu_thread_offline();
			usleep((useconds_t) xrange(&mv->rng, 300));
			rcu_thread_online();
			big_path(mv, &a);
			if (xrange(&mv->rng, 3) == 0)
				mv->bloc = mv->bloc >= 0 ?
					-1 - (int) xrange(&mv->rng, E) :
					(int) xrange(&mv->rng, (uint32_t) D);
			else if (mv->bloc >= 0)
				mv->bloc = other(mv, mv->bloc, D);
			else
				mv->bloc = -1 - other(mv, -1 - mv->bloc, E);
			big_path(mv, &b);
			if (dc_rename(g_dc, &a, &b))
				mv->errs++;
			mv->patient++;
			dc_quiescent();
			continue;
		}
		if (op < 35) {			/* a file to another directory */
			file_path(mv, k, &a);
			mv->loc[k] = other(mv, mv->loc[k], D);
			file_path(mv, k, &b);
			ret = dc_rename(g_dc, &a, &b);
			mv->moves++;
		} else if (op < 50) {		/* a directory, on the side it is */
			dir_path(mv, n, &a);
			if (mv->dloc[n] >= 0)
				mv->dloc[n] = other(mv, mv->dloc[n], D);
			else
				mv->dloc[n] = -1 - other(mv, -1 - mv->dloc[n], E);
			dir_path(mv, n, &b);
			ret = dc_rename(g_dc, &a, &b);
			mv->dirmoves++;
		} else if (op < 62) {		/* a directory out of /r, or back */
			dir_path(mv, n, &a);
			if (mv->dloc[n] >= 0)
				mv->dloc[n] = -1 - (int) xrange(&mv->rng, E);
			else
				mv->dloc[n] = (int) xrange(&mv->rng, (uint32_t) D);
			dir_path(mv, n, &b);
			ret = dc_rename(g_dc, &a, &b);
			mv->crossings++;
		} else if (op < 74) {		/* a directory renamed where it is */
			dir_path(mv, n, &a);
			mv->dalt[n] = !mv->dalt[n];
			dir_path(mv, n, &b);
			ret = dc_rename(g_dc, &a, &b);
			mv->dirrenames++;
		} else if (op < 84) {		/* its two directories exchanged */
			dir_path(mv, 0, &a);
			dir_path(mv, 1, &b);
			ret = dc_rename_exchange(g_dc, &a, &b);
			mv->swapped = !mv->swapped;
			mv->direxchanges++;
		} else if (op < 94) {		/* two files exchanged */
			int k2 = other(mv, k, F);

			file_path(mv, k, &a);
			file_path(mv, k2, &b);
			ret = dc_rename_exchange(g_dc, &a, &b);
			mv->xchgs++;
		} else {			/* a file renamed where it is */
			file_path(mv, k, &a);
			mv->alt[k] = !mv->alt[k];
			file_path(mv, k, &b);
			ret = dc_rename(g_dc, &a, &b);
			mv->renames++;
		}
		if (ret)
			mv->errs++;
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

/* One kind of sweep: plain, with the skip, or exact. */
struct tally {
	long sweeps, stopped, skipped, dirs;
	long left_root, missed, twice;
	long part_seen, part_of;	/* fixed objects, of the sweeps that stopped */
	long mov_seen;			/* of the movers' objects, in all of them */
	/* Of those that say they are exact. */
	long exact, locked;		/* and of those, under the lock */
	long not_exact;			/* asked, and does not say so */
	long ex_missed, ex_twice;
};
#define NKINDS	3

struct sweeper {
	uint64_t rng;
	struct tally t[NKINDS];
	long errs;
};

/*
 * A sweep that says it is exact: every file of every mover if it is of /r,
 * and no object of a mover twice.  @seen: NMOV + M * BIG bytes.
 */
static void check_exact(struct tally *t, int root, const uint64_t *ids, long n,
			const struct dc_sweep_res *res, unsigned char *seen)
{
	long i, twice = 0, missed = 0;
	int m, k;

	t->exact++;
	if (res->passes > 1)
		t->locked++;
	memset(seen, 0, (size_t) (NMOV + M * BIG));
	for (i = 0; i < n; i++) {
		uint64_t id = ids[i];
		long slot;

		if (id >= BIG_ID_BASE && id < BIG_ID_BASE + (uint64_t) (M * BIG))
			slot = NMOV + (long) (id - BIG_ID_BASE);
		else if (id >= MOV_ID_BASE && id < MOV_ID_BASE + (uint64_t) NMOV)
			slot = (long) (id - MOV_ID_BASE);
		else
			continue;
		twice += seen[slot];
		seen[slot] = 1;
	}
	if (root < 0)
		for (m = 0; m < M; m++)
			for (k = 0; k < F; k++)
				missed += !seen[m * PER_MOVER + k];
	if (missed)
		t->ex_missed++;
	if (twice)
		t->ex_twice++;
}

/*
 * Check one sweep of @root (-1: /r; else /r/d<root>).  @seen: NFIX bytes.
 */
static void check_sweep(struct tally *t, int root, const uint64_t *ids, long n,
			const struct dc_sweep_res *res, unsigned char *seen,
			unsigned char *seen_m, int asked)
{
	long i, outside = 0, twice = 0, have = 0, want;

	memset(seen, 0, (size_t) (NFIX + D));
	for (i = 0; i < n; i++) {
		uint64_t id = ids[i];
		long slot;

		if (id >= MOV_ID_BASE) {
			t->mov_seen++;
			continue;
		}
		if (id >= FIX_ID_BASE && id < FIX_ID_BASE + (uint64_t) NFIX) {
			slot = (long) (id - FIX_ID_BASE);
			if (root >= 0 && slot / FIX_BLK != root) {
				outside++;
				continue;
			}
		} else if (id >= DIR_ID_BASE && id < DIR_ID_BASE + (uint64_t) D &&
			   root < 0) {
			slot = NFIX + (long) (id - DIR_ID_BASE);
		} else {
			outside++;	/* /r, /o, what is in /o, another /r/d<j> */
			continue;
		}
		if (seen[slot])
			twice++;
		else
			have++;
		seen[slot] = 1;
	}
	want = root < 0 ? NFIX + D : FIX_BLK;
	t->sweeps++;
	t->skipped += (long) res->skipped;
	t->dirs += (long) res->dirs;
	if (outside)
		t->left_root++;
	if (asked && (!res->exact || res->stopped))
		t->not_exact++;
	if (res->exact)
		check_exact(t, root, ids, n, res, seen_m);
	if (res->stopped) {
		t->stopped++;
		t->part_seen += have;
		t->part_of += want;
		return;
	}
	if (have != want)
		t->missed++;
	if (twice)
		t->twice++;
}

static void *sweeper(void *arg)
{
	struct sweeper *sw = arg;
	uint64_t *ids = calloc((size_t) SWEEP_CAP, sizeof(*ids));
	unsigned char *seen = calloc((size_t) (NFIX + D), 1);
	unsigned char *seen_m = calloc((size_t) (NMOV + M * BIG), 1);
	unsigned int turn = 0;
	int64_t next_exact = 0;

	if (!ids || !seen || !seen_m) {
		sw->errs++;
		return NULL;
	}
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		int root = xrange(&sw->rng, 2) ? -1 : (int) xrange(&sw->rng, (uint32_t) D);
		unsigned int how = turn++ & 1 ? DC_SWEEP_SKIP : 0;
		struct dc_sweep_res res;
		struct dc_path p;
		long n;

		if (EXACT_US) {
			struct timespec ts;
			int64_t now;

			clock_gettime(CLOCK_MONOTONIC, &ts);
			now = (int64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
			if (now >= next_exact) {
				how = DC_SWEEP_EXACT;
				next_exact = now + (int64_t)
					xrange(&sw->rng, (uint32_t) (2 * EXACT_US));
			}
		}

		if (root < 0)
			mkpath(&p, "/r");
		else
			mkpath(&p, "/r/d%d", root);
		n = dc_sweep(g_dc, &p, ids, SWEEP_CAP, how, &res);
		if (n < 0)
			sw->errs++;
		else
			check_sweep(&sw->t[how == DC_SWEEP_EXACT ? 2 : how ? 1 : 0],
				    root, ids, n, &res, seen, seen_m,
				    how == DC_SWEEP_EXACT);
		dc_quiescent();
	}
	dc_unregister_thread();
	free(ids);
	free(seen);
	free(seen_m);
	return NULL;
}

/* Every callback has run, and what those queued. */
static void drain(void)
{
	int i;

	for (i = 0; i < 3; i++) {
		rcu_quiescent_state();
		synchronize_rcu();
		rcu_barrier();
	}
}

static int populate_fixed(void)
{
	struct dc_path p;
	int err = 0, i, k;

	for (i = 0; i < D; i++) {
		uint64_t base = FIX_ID_BASE + (uint64_t) (i * FIX_BLK);

		mkpath(&p, "/r/d%d", i);
		err |= dc_add(g_dc, &p, DIR_ID_BASE + (uint64_t) i);
		for (k = 0; k < ST; k++) {
			mkpath(&p, "/r/d%d/s%d", i, k);
			err |= dc_add_file(g_dc, &p, base + (uint64_t) k);
		}
		mkpath(&p, "/r/d%d/p%d", i, i);
		err |= dc_add(g_dc, &p, base + ST);
		for (k = 0; k < ST; k++) {
			mkpath(&p, "/r/d%d/p%d/s%d", i, i, k);
			err |= dc_add_file(g_dc, &p, base + ST + 1 + (uint64_t) k);
		}
	}
	for (i = 0; i < E; i++) {
		mkpath(&p, "/o/e%d", i);
		err |= dc_add(g_dc, &p, EDIR_ID_BASE + (uint64_t) i);
		for (k = 0; k < ST; k++) {
			mkpath(&p, "/o/e%d/w%d", i, k);
			err |= dc_add_file(g_dc, &p, EFIX_ID_BASE + (uint64_t) (i * ST + k));
		}
	}
	return err;
}

static int populate_mover(struct mover *mv)
{
	uint64_t base = MOV_ID_BASE + (uint64_t) (mv->m * PER_MOVER);
	struct dc_path p;
	int err = 0, k, n;

	for (k = 0; k < F; k++) {
		mv->loc[k] = (mv->m + k) % D;
		file_path(mv, k, &p);
		err |= dc_add_file(g_dc, &p, base + (uint64_t) k);
	}
	for (n = 0; n < 2; n++) {
		uint64_t dbase = base + (uint64_t) (F + 2 + n * DIR_BLK);
		char c = n ? 'j' : 'g';
		int at = (mv->m + n) % D;

		mv->dloc[n] = at;
		mkpath(&p, "/r/d%d/%c%d", at, c, mv->m);
		err |= dc_add(g_dc, &p, base + (uint64_t) (F + n));
		for (k = 0; k < GF; k++) {
			mkpath(&p, "/r/d%d/%c%d/h%d", at, c, mv->m, k);
			err |= dc_add_file(g_dc, &p, dbase + (uint64_t) k);
		}
		mkpath(&p, "/r/d%d/%c%d/k", at, c, mv->m);
		err |= dc_add(g_dc, &p, dbase + GF);
		mkpath(&p, "/r/d%d/%c%d/k/h", at, c, mv->m);
		err |= dc_add_file(g_dc, &p, dbase + GF + 1);
	}
	mv->bloc = (mv->m + 2) % D;
	big_path(mv, &p);
	err |= dc_add(g_dc, &p, base + (uint64_t) (PER_MOVER - 1));
	for (k = 0; k < BIG; k++) {
		mkpath(&p, "/r/d%d/b%d/h%d", mv->bloc, mv->m, k);
		err |= dc_add_file(g_dc, &p, BIG_ID_BASE +
				   (uint64_t) (mv->m * BIG + k));
	}
	return err;
}

static void print_tally(const char *name, const struct tally *t)
{
	printf("%s: %ld sweeps, %ld stopped (%.1f%%), having read %.0f%% of what"
	       " is fixed below the root;\n", name, t->sweeps, t->stopped,
	       t->sweeps ? 100.0 * (double) t->stopped / (double) t->sweeps : 0.0,
	       t->part_of ? 100.0 * (double) t->part_seen / (double) t->part_of : 0.0);
	printf("       %.1f lists read and %.2f directories stayed out of, a sweep;"
	       " %.1f of the movers' objects\n",
	       t->sweeps ? (double) t->dirs / (double) t->sweeps : 0.0,
	       t->sweeps ? (double) t->skipped / (double) t->sweeps : 0.0,
	       t->sweeps ? (double) t->mov_seen / (double) t->sweeps : 0.0);
}

int main(int argc, char **argv)
{
	long moves = 0, dirmoves = 0, crossings = 0, dirrenames = 0,
	     direxchanges = 0, xchgs = 0, renames = 0, patient = 0, merrs = 0,
	     serrs = 0;
	long left_root = 0, missed = 0, twice = 0, rest_n, want, i_l;
	long exact = 0, locked = 0, not_exact = 0, ex_missed = 0, ex_twice = 0;
	struct tally tot[NKINDS];
	struct dc_sweep_res rest;
	unsigned char *seen;
	struct sweeper *sw;
	struct mover *mv;
	struct dc_path root, p;
	pthread_t *mt, *st;
	uint64_t *ids;
	int anomaly = 0, lane_vacuous = 0, i, n;

	if (argc > 1)
		M = atoi(argv[1]);
	if (argc > 2)
		S = atoi(argv[2]);
	if (argc > 3)
		D = atoi(argv[3]);
	if (argc > 4)
		F = atoi(argv[4]);
	if (argc > 5)
		MOVES = atol(argv[5]);
	if (argc > 6)
		PATIENT_PM = atoi(argv[6]);
	if (argc > 7)
		EXACT_US = atol(argv[7]);
#ifndef DC_SB_LANE
	if (EXACT_US) {
		fprintf(stderr, "an exact sweep needs the lane (-DDC_SB_LANE)\n");
		return 2;
	}
#endif
	if (M < 1 || S < 1 || D < 2 || F < 2 || MOVES < 1 || PATIENT_PM < 0 ||
	    PATIENT_PM > 1000 || EXACT_US < 0 || EXACT_US > 100000000) {
		fprintf(stderr, "bad config\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
#if defined(DC_TEST_HOOKS) && defined(DC_SB_LANE)
	if (EXACT_US)
		dc_test_lane_move_hook = dawdle_hook;
#endif
	rcu_register_thread();
	g_dc = dc_create(4096);
	printf("== stress_dcache_sweep (engine: %s) ==\n", dc_engine_name());
	printf("movers=%d sweepers=%d dirs=%d files/mover=%d moves/mover=%ld"
	       " patient=%d/1000 exact every %ld us\n", M, S, D, F, MOVES,
	       PATIENT_PM, EXACT_US);

	mkpath(&root, "/r");
	mkpath(&p, "/o");
	if (dc_add(g_dc, &root, ROOT_ID) || dc_add(g_dc, &p, OUT_ID) ||
	    populate_fixed()) {
		fprintf(stderr, "populating what is fixed failed\n");
		return 2;
	}
	mv = calloc((size_t) M, sizeof(*mv));
	sw = calloc((size_t) S, sizeof(*sw));
	mt = calloc((size_t) M, sizeof(*mt));
	st = calloc((size_t) S, sizeof(*st));
	for (i = 0; i < M; i++) {
		mv[i].m = i;
		mv[i].rng = 0x9e3779b97f4a7c15ULL ^
			    ((uint64_t) (i + 1) * 0x100000001b3ULL);
		mv[i].loc = calloc((size_t) F, sizeof(*mv[i].loc));
		mv[i].alt = calloc((size_t) F, 1);
		if (populate_mover(&mv[i])) {
			fprintf(stderr, "populating mover %d failed\n", i);
			return 2;
		}
	}
	for (i = 0; i < S; i++)
		sw[i].rng = 0x2545f4914f6cdd1dULL ^
			    ((uint64_t) (i + 1) * 0x9e3779b97f4a7c15ULL);
	drain();

	for (i = 0; i < S; i++)
		pthread_create(&st[i], NULL, sweeper, &sw[i]);
	for (i = 0; i < M; i++)
		pthread_create(&mt[i], NULL, mover, &mv[i]);
	rcu_thread_offline();
	for (i = 0; i < M; i++)
		pthread_join(mt[i], NULL);
	uatomic_store(&g_stop, 1, CMM_SEQ_CST);
	for (i = 0; i < S; i++)
		pthread_join(st[i], NULL);
	rcu_thread_online();

	memset(tot, 0, sizeof(tot));
	for (i = 0; i < M; i++) {
		moves += mv[i].moves;
		dirmoves += mv[i].dirmoves;
		crossings += mv[i].crossings;
		dirrenames += mv[i].dirrenames;
		direxchanges += mv[i].direxchanges;
		xchgs += mv[i].xchgs;
		renames += mv[i].renames;
		patient += mv[i].patient;
		merrs += mv[i].errs;
	}
	for (i = 0; i < S; i++) {
		serrs += sw[i].errs;
		for (n = 0; n < NKINDS; n++) {
			const struct tally *t = &sw[i].t[n];

			tot[n].sweeps += t->sweeps;
			tot[n].stopped += t->stopped;
			tot[n].skipped += t->skipped;
			tot[n].dirs += t->dirs;
			tot[n].left_root += t->left_root;
			tot[n].missed += t->missed;
			tot[n].twice += t->twice;
			tot[n].part_seen += t->part_seen;
			tot[n].part_of += t->part_of;
			tot[n].mov_seen += t->mov_seen;
			tot[n].exact += t->exact;
			tot[n].locked += t->locked;
			tot[n].not_exact += t->not_exact;
			tot[n].ex_missed += t->ex_missed;
			tot[n].ex_twice += t->ex_twice;
		}
	}
	for (n = 0; n < NKINDS; n++) {
		left_root += tot[n].left_root;
		missed += tot[n].missed;
		twice += tot[n].twice;
		exact += tot[n].exact;
		locked += tot[n].locked;
		not_exact += tot[n].not_exact;
		ex_missed += tot[n].ex_missed;
		ex_twice += tot[n].ex_twice;
	}

	/*
	 * At rest: one sweep of /r, which must not stop, must stay out of
	 * nothing, and must have each object below /r once.
	 */
	drain();
	ids = calloc((size_t) SWEEP_CAP, sizeof(*ids));
	seen = calloc((size_t) NMOV, 1);
	want = NFIX + D;
	for (i = 0; i < M; i++) {
		want += F;
		for (n = 0; n < 2; n++)
			if (mv[i].dloc[n] >= 0)
				want += 1 + DIR_BLK;
		if (mv[i].bloc >= 0)
			want += 1 + BIG;
	}
	rest_n = dc_sweep(g_dc, &root, ids, SWEEP_CAP, 0, &rest);
	if (rest_n != want || rest.stopped || rest.skipped)
		anomaly++;
	for (i_l = 0; i_l < rest_n; i_l++) {
		uint64_t id = ids[i_l];

		if (id < MOV_ID_BASE || id >= MOV_ID_BASE + (uint64_t) NMOV)
			continue;
		if (seen[id - MOV_ID_BASE])
			anomaly++;		/* reported twice */
		seen[id - MOV_ID_BASE] = 1;
	}
	for (i = 0; i < M; i++) {
		for (n = 0; n < 2; n++) {
			/* The object that the name @n names by now. */
			int obj = n ^ mv[i].swapped;
			int in = mv[i].dloc[n] >= 0;

			if (seen[i * PER_MOVER + F + obj] != in)
				anomaly++;	/* in /r and not reported, or the reverse */
		}
		if (seen[i * PER_MOVER + PER_MOVER - 1] != (mv[i].bloc >= 0))
			anomaly++;
	}

	printf("file moves           : %ld; exchanges %ld; renames in place %ld\n",
	       moves, xchgs, renames);
	printf("directory moves      : %ld; across the root %ld; exchanges %ld;"
	       " renames in place %ld\n", dirmoves, crossings, direxchanges,
	       dirrenames);
	printf("patient moves        : %ld, of a big directory\n", patient);
	print_tally("plain", &tot[0]);
	print_tally("skip ", &tot[1]);
	if (EXACT_US)
		print_tally("exact", &tot[2]);
	printf("LEFT ITS ROOT        : %ld (expect 0)\n", left_root);
	printf("MISSED, not stopped  : %ld (expect 0)\n", missed);
	printf("TWICE, not stopped   : %ld (expect 0)\n", twice);
#ifdef DC_SB_LANE
	if (EXACT_US) {
		struct dc_sb_lane_stats ls;

		dc_sb_lane_stats(g_dc, &ls);
		printf("said to be exact     : %ld sweeps, %ld of them under the"
		       " lock; %ld that had not asked\n", exact, locked,
		       tot[0].exact + tot[1].exact);
		printf("NOT EXACT, asked     : %ld (expect 0)\n", not_exact);
		printf("MISSED, exact        : %ld (expect 0)\n", ex_missed);
		printf("TWICE, exact         : %ld (expect 0)\n", ex_twice);
		printf("the lane             : raised %lu times, %lu of them from"
		       " down; %lu attempts of moves took its lock\n",
		       ls.raises, ls.waited, ls.slow);
		lane_vacuous = !tot[2].exact || !locked || locked == exact ||
			       ls.waited < 3 || !ls.slow;
	}
#endif
	printf("errors               : %ld mover, %ld sweeper (expect 0)\n",
	       merrs, serrs);
	printf("at rest              : %ld ids, stopped %d, stayed out of %lu"
	       " (expect %ld, 0, 0)%s\n", rest_n, rest.stopped, rest.skipped,
	       want, anomaly ? "; ANOMALY" : "");
	free(ids);
	free(seen);
	for (i = 0; i < M; i++) {
		free(mv[i].loc);
		free(mv[i].alt);
	}
	free(mv);
	free(sw);
	free(mt);
	free(st);
	if (!tot[0].stopped || !tot[1].stopped || !tot[1].skipped ||
	    tot[0].stopped == tot[0].sweeps || tot[1].stopped == tot[1].sweeps ||
	    !moves || !dirmoves || !crossings || !dirrenames || !direxchanges ||
	    !xchgs || !renames || (PATIENT_PM && !patient)) {
		printf("RESULT: VACUOUS (no sweep stopped, or none did not, or a"
		       " kind of move never ran)\n");
		return 1;
	}
	if (lane_vacuous) {
		printf("RESULT: VACUOUS (no exact sweep, none or all under the"
		       " lock, or the lane did not come down between them)\n");
		return 1;
	}
	if (left_root || missed || twice || merrs || serrs || anomaly ||
	    not_exact || ex_missed || ex_twice) {
		printf("RESULT: FAIL\n");
		return 1;
	}
	printf("RESULT: PASS (no sweep left its root; none that did not stop"
	       " missed or repeated what is fixed)\n");
	return 0;
}
