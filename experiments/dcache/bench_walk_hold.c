// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * bench_walk_hold.c -- what the walk without rename_lock costs (-DDC_WALK_HOLD),
 * against the walk it replaces (the same build without it).
 *
 * Movers rename a file of their own back and forth between two directories,
 * each in its own pair; walkers ask for the path of one file, at a depth.  No
 * walk meets a rename of a dentry on its way unless @shared: then the movers
 * rename the directories above the walkers' file as well.  With @holds, a
 * walker holds every move once in @holds walks (the notes taken away, on a deep
 * path), which is what a hold costs the moves.
 *
 * Usage: ./bench_walk_hold movers walkers depth seconds [shared [holds]]
 * Prints moves and walks a second, and with -DDC_WALK_HOLD how the walks went.
 */
#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include <urcu-qsbr.h>

#include "dcache.h"

#if defined(DC_WALK_HOLD) && defined(DC_TEST_HOOKS)
#define BENCH_HOLDS	1	/* @holds needs the hook that takes the notes away */
extern int dc_test_walk_nomem;
#endif

#define MAXT	64

static struct dcache *g_dc;
static int g_stop, g_depth, g_shared, g_holds;
static const struct dentry *g_h;
static unsigned long g_moves[MAXT] __attribute__((aligned(128)));
static unsigned long g_walks[MAXT * 16] __attribute__((aligned(128)));

static struct dc_path *P(struct dc_path *p, const char *s)
{
	if (dc_path_parse(p, s) != 0) {
		fprintf(stderr, "bad path %s\n", s);
		exit(2);
	}
	return p;
}

static void dir_path(char *buf, size_t len, int k)
{
	size_t at = (size_t) snprintf(buf, len, "/w");
	int i;

	for (i = 0; i < k; i++)
		at += (size_t) snprintf(buf + at, len - at, "/n%02d", i);
}

static void *mover(void *arg)
{
	long id = (long) arg;
	char a[64], b[64], d[DC_NAME_MAX * DC_PATH_MAX];
	char dx[DC_NAME_MAX * DC_PATH_MAX + 2];
	struct dc_path pa, pb, pd, pdx;
	unsigned long n = 0;

	dc_register_thread();
	snprintf(a, sizeof(a), "/m%ld/a/f", id);
	snprintf(b, sizeof(b), "/m%ld/b/f", id);
	P(&pa, a);
	P(&pb, b);
	/* With @shared, mover 0 also renames a directory above the file. */
	dir_path(d, sizeof(d), g_depth > 2 ? 2 : 1);
	snprintf(dx, sizeof(dx), "%sx", d);
	P(&pd, d);
	P(&pdx, dx);
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		if (dc_rename(g_dc, &pa, &pb) || dc_rename(g_dc, &pb, &pa))
			abort();
		n += 2;
		if (g_shared && id == 0) {
			if (dc_rename(g_dc, &pd, &pdx) || dc_rename(g_dc, &pdx, &pd))
				abort();
			n += 2;
		}
		dc_quiescent();
	}
	g_moves[id] = n;
	dc_unregister_thread();
	return NULL;
}

static void *walker(void *arg)
{
	long id = (long) arg;
	unsigned long n = 0;
	struct dc_path out;

	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
#ifdef BENCH_HOLDS
		if (g_holds && !(n % (unsigned long) g_holds))
			uatomic_set(&dc_test_walk_nomem, 1);
#endif
		if (dc_dentry_path(g_dc, g_h, &out))
			abort();
#ifdef BENCH_HOLDS
		if (g_holds && !(n % (unsigned long) g_holds))
			uatomic_set(&dc_test_walk_nomem, 0);
#endif
		n++;
		dc_quiescent();
	}
	g_walks[id * 16] = n;
	dc_unregister_thread();
	return NULL;
}

int main(int argc, char **argv)
{
	int nm, nw, secs, i, k;
	char p[DC_NAME_MAX * DC_PATH_MAX];
	struct dc_path dp;
	pthread_t t[2 * MAXT];
	unsigned long moves = 0, walks = 0;

	if (argc < 5) {
		fprintf(stderr, "usage: %s movers walkers depth seconds [shared [holds]]\n",
			argv[0]);
		return 2;
	}
	nm = atoi(argv[1]);
	nw = atoi(argv[2]);
	g_depth = atoi(argv[3]);
	secs = atoi(argv[4]);
	g_shared = argc > 5 ? atoi(argv[5]) : 0;
	g_holds = argc > 6 ? atoi(argv[6]) : 0;
	if (nm > MAXT || nw > MAXT || g_depth < 1 || g_depth > DC_PATH_MAX - 2)
		return 2;
	prctl(PR_SET_THP_DISABLE, 0, 0, 0, 0);
	dc_register_thread();
	g_dc = dc_create(1 << 14);
	if (dc_add(g_dc, P(&dp, "/w"), 1))
		return 1;
	for (k = 1; k < g_depth; k++) {
		dir_path(p, sizeof(p), k);
		if (dc_add(g_dc, P(&dp, p), 10 + (uint64_t) k))
			return 1;
	}
	dir_path(p, sizeof(p), g_depth - 1);
	strcat(p, "/leaf");
	if (dc_add_file(g_dc, P(&dp, p), 100))
		return 1;
	g_h = dc_lookup_dentry(g_dc, &dp);
	for (i = 0; i < nm; i++) {
		char s[64];

		snprintf(s, sizeof(s), "/m%d", i);
		if (dc_add(g_dc, P(&dp, s), 1000 + 10 * (uint64_t) i))
			return 1;
		snprintf(s, sizeof(s), "/m%d/a", i);
		if (dc_add(g_dc, P(&dp, s), 1001 + 10 * (uint64_t) i))
			return 1;
		snprintf(s, sizeof(s), "/m%d/b", i);
		if (dc_add(g_dc, P(&dp, s), 1002 + 10 * (uint64_t) i))
			return 1;
		snprintf(s, sizeof(s), "/m%d/a/f", i);
		if (dc_add_file(g_dc, P(&dp, s), 1003 + 10 * (uint64_t) i))
			return 1;
	}
	for (i = 0; i < nm; i++)
		pthread_create(&t[i], NULL, mover, (void *) (long) i);
	for (i = 0; i < nw; i++)
		pthread_create(&t[nm + i], NULL, walker, (void *) (long) i);
	rcu_thread_offline();
	sleep((unsigned int) secs);
	uatomic_set(&g_stop, 1);
	for (i = 0; i < nm + nw; i++)
		pthread_join(t[i], NULL);
	rcu_thread_online();
	for (i = 0; i < nm; i++)
		moves += g_moves[i];
	for (i = 0; i < nw; i++)
		walks += g_walks[i * 16];
	printf("movers %d walkers %d depth %d shared %d holds %d: %.3f M moves/s %.3f M walks/s",
	       nm, nw, g_depth, g_shared, g_holds, moves / 1e6 / secs,
	       walks / 1e6 / secs);
#ifdef BENCH_HOLDS
	{
		struct dc_walk_stats st;

		dc_walk_stats(g_dc, &st);
		printf("  passes/walk %.3f arrays %lu holds %lu",
		       st.walks ? (double) st.passes / st.walks : 0.0, st.deep,
		       st.holds);
	}
#endif
	printf("\n");
	dc_destroy(g_dc);
	dc_unregister_thread();
	return 0;
}
