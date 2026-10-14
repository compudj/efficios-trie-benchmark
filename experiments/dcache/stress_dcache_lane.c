// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * stress_dcache_lane.c -- the lane of a super block going up under moves.
 *
 * With -DDC_MOUNT_LANE whoever changes a count of mountpoints raises the lane
 * (dcache_sb_lane.h) and waits, for a grace period or for the moves that say
 * they are in flight, according to the arm, so that no move is under way that
 * read the lane down; then it changes the counts with the moves held still.  repro_lane.c parks one move and looks.  stress_dcache_mount.c and
 * stress_dcache_sweep.c run the count and the sweep on the lane, but there the
 * lane is up most of the time.  This one is for the instant it goes up: every
 * mount here finds it down, with moves of the directories above the mountpoint
 * running flat out.
 *
 * The tree.  /t with D directories /t/d<i>, which do not move.  Each mover m
 * has a chain /t/d<i>/c<m>/s<m>/f<m>, two directories and a file, and a loose
 * file /t/d<i>/l<m>.  It takes c<m> to another /t/d<i>, renames s<m> where it
 * is, and takes l<m> to another directory, as fast as it can.  Nothing is
 * mounted below c<m> most of the time, so it takes no lock for any of it.
 *
 * One mounter goes round the chains: it waits for the lane to be down, mounts
 * f<m>, counts everything again (dc_mount_check()), leaves it for a moment,
 * unmounts it and counts again.  While f<m> is mounted its mover takes a count
 * along and raises the lane for each of its moves, and the others take the
 * lock.  A reader reads the count of /t throughout.
 *
 * What holds:
 *   WRONG   counted again from the mountpoints, every count is what is below
 *           its dentry: after each mount, after each unmount, and at rest;
 *   SHORT   /t counts at least one from the return of a mount to the call of
 *           the unmount;
 *   LEFT    nothing has a count when all is unmounted.
 * And what makes the run worth something: nearly every mount raised the lane
 * from down, moves took no lock most of the time, and some took a count along.
 *
 * A build that raises the lane and does not wait (-DDC_TEST_LANE_NO_GP) has
 * to fail it: a move that read no count on c<m> lands it in a directory that
 * the mount did not count it in.  Left to itself a move is through, from its
 * look at the lane to its commit, before a mount that began after that look
 * has resolved its path.  So with -DDC_TEST_HOOKS one move in four dawdles
 * there for a few microseconds, as one that was preempted would.
 *
 * Usage: ./stress_dcache_lane [movers [dirs [cycles [hold-us [dawdle]]]]]
 * Exit 0 = every count was right; 1 = not, or the run shows nothing.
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

static int M = 4;			/* movers, a chain each */
static int D = 6;			/* directories /t/d<i> */
static long CYCLES = 300;		/* mounts */
static long HOLD_US = 300;		/* a mount is left that long, at most */
static long DAWDLE = 4000;		/* spins of a move after its look, at most */

#define MAXM		64
#define T_ID		10ULL
#define DIR_ID		100ULL
#define C_ID		1000ULL
#define S_ID		2000ULL
#define F_ID		3000ULL
#define L_ID		4000ULL

static struct dcache *g_dc;
static int g_stop;

/* Where each chain is and how its s<m> is spelled, published after the fact. */
static int g_loc[MAXM];
static int g_alt[MAXM];

/*
 * For the reader.  g_on is set when a mount has returned and cleared before
 * the unmount is called, and g_mseq changes after the one and after the
 * other: a count read between two equal readings of g_mseq, with g_on found
 * set in between, was read with a file mounted.
 */
static unsigned long g_mseq;
static int g_on;

static void mkpath(struct dc_path *p, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void mkpath(struct dc_path *p, const char *fmt, ...)
{
	char buf[DC_NAME_MAX * 6];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (dc_path_parse(p, buf) != 0) {
		fprintf(stderr, "bad path %s\n", buf);
		exit(2);
	}
}

#ifdef DC_TEST_HOOKS
extern void (*dc_test_lane_move_hook)(int slow);
static __thread uint64_t t_dawdle;

/* In a move, after its look at the lane and before anything else. */
static void dawdle_hook(int slow)
{
	long n;

	if (slow || !t_dawdle)
		return;
	if (xrange(&t_dawdle, 4))
		return;
	for (n = (long) xrange(&t_dawdle, (uint32_t) DAWDLE + 1); n > 0; n--)
		caa_cpu_relax();
}
#endif

struct mover {
	int m;
	uint64_t rng;
	int loc, alt, lloc;
	long chain, inplace, loose, errs;
};

static void *mover(void *arg)
{
	struct mover *mv = arg;
	struct dc_path a, b;

	dc_register_thread();
#ifdef DC_TEST_HOOKS
	t_dawdle = mv->rng ^ 0xd1b54a32d192ed03ULL;
#endif
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		unsigned int op = xrange(&mv->rng, 100);
		int to, ret;

		if (op < 70) {			/* the chain, to another directory */
			to = (int) xrange(&mv->rng, (uint32_t) (D - 1));
			to += to >= mv->loc;
			mkpath(&a, "/t/d%d/c%d", mv->loc, mv->m);
			mkpath(&b, "/t/d%d/c%d", to, mv->m);
			ret = dc_rename(g_dc, &a, &b);
			if (!ret) {
				mv->loc = to;
				uatomic_store(&g_loc[mv->m], to, CMM_RELAXED);
			}
			mv->chain++;
		} else if (op < 85) {		/* s<m> renamed where it is */
			mkpath(&a, "/t/d%d/c%d/%c%d", mv->loc, mv->m,
			       mv->alt ? 'S' : 's', mv->m);
			mkpath(&b, "/t/d%d/c%d/%c%d", mv->loc, mv->m,
			       mv->alt ? 's' : 'S', mv->m);
			ret = dc_rename(g_dc, &a, &b);
			if (!ret) {
				mv->alt = !mv->alt;
				uatomic_store(&g_alt[mv->m], mv->alt, CMM_RELAXED);
			}
			mv->inplace++;
		} else {			/* the loose file */
			to = (int) xrange(&mv->rng, (uint32_t) (D - 1));
			to += to >= mv->lloc;
			mkpath(&a, "/t/d%d/l%d", mv->lloc, mv->m);
			mkpath(&b, "/t/d%d/l%d", to, mv->m);
			ret = dc_rename(g_dc, &a, &b);
			if (!ret)
				mv->lloc = to;
			mv->loose++;
		}
		if (ret)
			mv->errs++;	/* nobody else touches what it owns */
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

static void off_line_us(long us)
{
	rcu_thread_offline();
	usleep((useconds_t) us);
	rcu_thread_online();
}

struct mounter {
	uint64_t rng;
	long mounts, stale, wrong, from_down, never_down;
};

/* The file of chain @m, where its mover last said it was. */
static void f_path(struct dc_path *p, int m)
{
	mkpath(p, "/t/d%d/c%d/%c%d/f%d", uatomic_load(&g_loc[m], CMM_RELAXED), m,
	       uatomic_load(&g_alt[m], CMM_RELAXED) ? 'S' : 's', m, m);
}

/* @mount or unmount f<m>; the path may be a move behind. */
static void change(struct mounter *mt, int m, int mount)
{
	struct dc_path p;
	int ret;

	for (;;) {
		f_path(&p, m);
		ret = mount ? dc_mount(g_dc, &p) : dc_umount(g_dc, &p);
		if (ret != -ENOENT)
			break;
		mt->stale++;
		dc_quiescent();
	}
	if (ret) {
		fprintf(stderr, "%s f%d: %d\n", mount ? "mount" : "umount", m, ret);
		mt->wrong++;
	}
}

static void *mounter(void *arg)
{
	struct mounter *mt = arg;
	long c;

	dc_register_thread();
	for (c = 0; c < CYCLES; c++) {
		int m = (int) xrange(&mt->rng, (uint32_t) M);
		struct dc_sb_lane_stats ls;
		int i;

		/* The lane is down: the moves are taking no lock. */
		for (i = 0; i < 500; i++) {
			dc_sb_lane_stats(g_dc, &ls);
			if (!ls.up)
				break;
			off_line_us(500);
		}
		if (ls.up)
			mt->never_down++;
		else
			mt->from_down++;
		off_line_us((long) xrange(&mt->rng, 2000));

		change(mt, m, 1);
		uatomic_store(&g_on, 1, CMM_RELAXED);
		uatomic_inc(&g_mseq);
		mt->mounts++;
		if (dc_mount_check(g_dc, NULL)) {
			if (!mt->wrong++)
				(void) dc_mount_check(g_dc, stderr);
		}
		dc_quiescent();
		off_line_us((long) xrange(&mt->rng, (uint32_t) HOLD_US + 1));

		uatomic_store(&g_on, 0, CMM_RELAXED);
		uatomic_inc(&g_mseq);
		change(mt, m, 0);
		if (dc_mount_check(g_dc, NULL)) {
			if (!mt->wrong++)
				(void) dc_mount_check(g_dc, stderr);
		}
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

struct reader {
	long reads, held, is_short;
};

static void *reader(void *arg)
{
	struct reader *rd = arg;
	struct dc_path t;

	mkpath(&t, "/t");
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		unsigned long s0 = uatomic_load(&g_mseq, CMM_SEQ_CST);
		int on = uatomic_load(&g_on, CMM_SEQ_CST);
		long n = dc_mount_count(g_dc, &t);
		unsigned long s1 = uatomic_load(&g_mseq, CMM_SEQ_CST);

		rd->reads++;
		if (s0 == s1 && on) {
			rd->held++;
			if (n < 1)
				rd->is_short++;
		}
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

int main(int argc, char **argv)
{
	long chain = 0, inplace = 0, loose = 0, merrs = 0, total;
	struct mounter mt = { .rng = 0x9e3779b97f4a7c15ULL };
	struct reader rd = { 0, 0, 0 };
	struct dc_sb_lane_stats ls;
	struct dc_mount_stats ms;
	pthread_t tm[MAXM], tmount, tread;
	struct mover mv[MAXM];
	struct dc_path p;
	int i, err = 0, bad = 0;
	long rest_wrong, left;

	if (argc > 1)
		M = atoi(argv[1]);
	if (argc > 2)
		D = atoi(argv[2]);
	if (argc > 3)
		CYCLES = atol(argv[3]);
	if (argc > 4)
		HOLD_US = atol(argv[4]);
	if (argc > 5)
		DAWDLE = atol(argv[5]);
	if (M < 1 || M > MAXM || D < 2 || CYCLES < 1 || HOLD_US < 0 ||
	    DAWDLE < 0) {
		fprintf(stderr, "usage: %s [movers [dirs [cycles [hold-us"
			" [dawdle]]]]]\n", argv[0]);
		return 2;
	}
#ifdef DC_TEST_HOOKS
	if (DAWDLE)
		dc_test_lane_move_hook = dawdle_hook;
#else
	DAWDLE = 0;
#endif
	if (strcmp(dc_mount_arm(), "lane")) {
		fprintf(stderr, "built for the %s arm of the count\n", dc_mount_arm());
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	rcu_register_thread();
	g_dc = dc_create(4096);
	printf("== stress_dcache_lane (engine: %s, mount arm: %s) ==\n",
	       dc_engine_name(), dc_mount_arm());
	printf("movers=%d dirs=%d cycles=%ld hold<=%ld us dawdle<=%ld spins\n", M,
	       D, CYCLES, HOLD_US, DAWDLE);

	mkpath(&p, "/t");
	err |= dc_add(g_dc, &p, T_ID);
	for (i = 0; i < D; i++) {
		mkpath(&p, "/t/d%d", i);
		err |= dc_add(g_dc, &p, DIR_ID + (uint64_t) i);
	}
	for (i = 0; i < M; i++) {
		memset(&mv[i], 0, sizeof(mv[i]));
		mv[i].m = i;
		mv[i].rng = 0x2545f4914f6cdd1dULL ^ ((uint64_t) (i + 1) * 0x100000001b3ULL);
		mv[i].loc = i % D;
		mv[i].lloc = (i + 1) % D;
		g_loc[i] = mv[i].loc;
		mkpath(&p, "/t/d%d/c%d", mv[i].loc, i);
		err |= dc_add(g_dc, &p, C_ID + (uint64_t) i);
		mkpath(&p, "/t/d%d/c%d/s%d", mv[i].loc, i, i);
		err |= dc_add(g_dc, &p, S_ID + (uint64_t) i);
		mkpath(&p, "/t/d%d/c%d/s%d/f%d", mv[i].loc, i, i, i);
		err |= dc_add_file(g_dc, &p, F_ID + (uint64_t) i);
		mkpath(&p, "/t/d%d/l%d", mv[i].lloc, i);
		err |= dc_add_file(g_dc, &p, L_ID + (uint64_t) i);
	}
	if (err) {
		fprintf(stderr, "populating failed\n");
		return 2;
	}

	for (i = 0; i < M; i++)
		pthread_create(&tm[i], NULL, mover, &mv[i]);
	pthread_create(&tread, NULL, reader, &rd);
	pthread_create(&tmount, NULL, mounter, &mt);
	rcu_thread_offline();
	pthread_join(tmount, NULL);
	uatomic_store(&g_stop, 1, CMM_SEQ_CST);
	for (i = 0; i < M; i++)
		pthread_join(tm[i], NULL);
	pthread_join(tread, NULL);
	rcu_thread_online();

	for (i = 0; i < M; i++) {
		chain += mv[i].chain;
		inplace += mv[i].inplace;
		loose += mv[i].loose;
		merrs += mv[i].errs;
	}
	total = chain + inplace + loose;
	rest_wrong = dc_mount_check(g_dc, stderr);
	mkpath(&p, "/");
	left = dc_mount_count(g_dc, &p);
	dc_mount_stats(g_dc, &ms);
	dc_sb_lane_stats(g_dc, &ls);

	printf("moves                : %ld of a chain, %ld renames in place, %ld of"
	       " a loose file\n", chain, inplace, loose);
	printf("mounts               : %ld, %ld of them with the lane down;"
	       " %ld paths a move behind\n", mt.mounts, mt.from_down, mt.stale);
	printf("the lane             : raised %lu times, %lu of them from down;"
	       " %lu attempts of moves took its lock; %lu moves raised it and"
	       " began again\n", ls.raises, ls.waited, ls.slow, ls.restarts);
	printf("reads of /t          : %ld, %ld with a file mounted throughout\n",
	       rd.reads, rd.held);
	printf("WRONG                : %ld while it ran, %ld at rest (expect 0)\n",
	       mt.wrong, rest_wrong);
	printf("SHORT                : %ld (expect 0)\n", rd.is_short);
	printf("LEFT                 : / counts %ld, %lu dentries have a count"
	       " (expect 0, 0)\n", left, ms.counts);
	printf("errors               : %ld mover (expect 0)\n", merrs);

	bad = mt.wrong || rest_wrong || rd.is_short || left || ms.counts || merrs;
	rcu_quiescent_state();
	dc_destroy(g_dc);
	rcu_unregister_thread();
	if (bad) {
		printf("RESULT: FAIL\n");
		return 1;
	}
	if (mt.from_down * 10 < CYCLES * 8 || ls.waited * 10 < (unsigned long) CYCLES * 8 ||
	    !ls.restarts || ls.slow >= (unsigned long) total || !rd.held) {
		printf("RESULT: VACUOUS (the lane was not down for most mounts, no"
		       " move went without its lock, none took a count along, or"
		       " no read was made with a file mounted)\n");
		return 1;
	}
	printf("RESULT: PASS (every count was what was below its dentry)\n");
	return 0;
}
