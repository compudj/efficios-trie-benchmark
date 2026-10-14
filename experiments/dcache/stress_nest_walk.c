// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * stress_nest_walk.c -- walks that hold a parent and a child at once, against
 * moves that lock by address with nothing to serialize them (-DDC_NEST_WALK).
 *
 * Movers send directories of their own into one another's, theirs or any
 * other mover's, and rename files within a directory; a move into its own
 * subtree is refused (-EINVAL).  Walkers go through the whole tree with
 * dc_nest_walk(), a child's head taken with its parent's.  A watchdog ends the
 * run if no thread has made progress for a while: with -DDC_NEST_KERNEL,
 * where a walk takes a parent before its child, it is expected to.  A walk
 * that holds a child with a parent whose list the child has left is counted
 * as wrong.  At the end every directory and file is counted where it is,
 * once.
 *
 * Usage: ./stress_nest_walk [movers [walkers [seconds [chain]]]]
 * With no movers it times the walks; with @chain, of a tree where each
 * directory lies below its parent in memory, one in the other: the walk lets
 * go of every parent to take its child.
 * Needs -DDC_NEST_WALK -DDC_MARK_GEN.
 */
#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <urcu-qsbr.h>

#include "dcache.h"

#define MAXM		8
#define MAXW		8
#define DIRS		3	/* of each mover */
#define FILES		2	/* in each of them */
#define STALL_S		5	/* no progress for that long: stopped */

static struct dcache *g_dc;
static int g_stop, g_nm;
static const struct dentry *g_dir[MAXM][DIRS];
static unsigned long g_progress[MAXM + MAXW] __attribute__((aligned(128)));
static unsigned long g_moves, g_refused, g_lost, g_walks, g_again, g_wrong;
static struct dc_path g_w;

static uint32_t xs(uint32_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 17;
	*s ^= *s << 5;
	return *s;
}

/* The path of @h with @name below it, or -1 if it has none now. */
static int path_below(const struct dentry *h, const char *name,
		      struct dc_path *out)
{
	if (dc_dentry_path(g_dc, h, out))
		return -1;
	if (name && dc_path_push(out, name))
		return -1;
	return 0;
}

static void *mover(void *arg)
{
	long id = (long) arg;
	uint32_t rng = (uint32_t) id * 2654435761u + 1;
	unsigned long moves = 0, refused = 0, lost = 0;

	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		int k = (int) (xs(&rng) % DIRS);
		const struct dentry *h = g_dir[id][k];
		struct dc_path from, to;
		char name[DC_NAME_MAX];
		int ret;

		if (xs(&rng) % 4 == 0) {
			/* A file within its directory: one parent, a child. */
			int f = (int) (xs(&rng) % FILES), alt = xs(&rng) & 1;

			snprintf(name, sizeof(name), "f%ld_%d_%d%s", id, k, f,
				 alt ? "" : "x");
			if (path_below(h, name, &from)) {
				lost++;
				continue;
			}
			snprintf(name, sizeof(name), "f%ld_%d_%d%s", id, k, f,
				 alt ? "x" : "");
			if (path_below(h, name, &to)) {
				lost++;
				continue;
			}
		} else {
			/* The directory into another, or back to /w. */
			int m = (int) (xs(&rng) % (g_nm + 1));
			int j = (int) (xs(&rng) % DIRS);

			snprintf(name, sizeof(name), "d%ld_%d", id, k);
			if (path_below(h, NULL, &from)) {
				lost++;
				continue;
			}
			if (m == g_nm) {
				to = g_w;
				dc_path_push(&to, name);
			} else if (path_below(g_dir[m][j], name, &to)) {
				lost++;
				continue;
			}
		}
		ret = dc_rename(g_dc, &from, &to);
		if (!ret)
			moves++;
		else if (ret == -EINVAL)
			refused++;	/* into its own subtree */
		else
			lost++;		/* ENOENT, EEXIST: a path that changed */
		uatomic_inc(&g_progress[id]);
		dc_quiescent();
	}
	uatomic_add(&g_moves, moves);
	uatomic_add(&g_refused, refused);
	uatomic_add(&g_lost, lost);
	dc_unregister_thread();
	return NULL;
}

static void *walker(void *arg)
{
	long id = (long) arg;
	unsigned long walks = 0, again = 0, wrong = 0;

	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		struct dc_nest_stats st = { 0, 0, 0, 0 };

		if (dc_nest_walk(g_dc, &g_w, &st) >= 0)
			walks++;
		again += (unsigned long) st.again;
		wrong += (unsigned long) st.wrong;
		uatomic_inc(&g_progress[MAXM + id]);
		dc_quiescent();
	}
	uatomic_add(&g_walks, walks);
	uatomic_add(&g_again, again);
	uatomic_add(&g_wrong, wrong);
	dc_unregister_thread();
	return NULL;
}

/* Every thread has to move on within STALL_S seconds. */
static void watch(int nm, int nw, int secs)
{
	unsigned long last[MAXM + MAXW] = { 0 };
	int still[MAXM + MAXW] = { 0 };
	int t, i;

	for (t = 0; t < secs; t++) {
		sleep(1);
		for (i = 0; i < MAXM + MAXW; i++) {
			unsigned long p;

			if ((i < MAXM && i >= nm) || (i >= MAXM && i - MAXM >= nw))
				continue;
			p = uatomic_load(&g_progress[i], CMM_RELAXED);
			still[i] = p == last[i] ? still[i] + 1 : 0;
			last[i] = p;
			if (still[i] >= STALL_S) {
				printf("STOPPED: %s %d has not moved on for %d s\n",
				       i < MAXM ? "mover" : "walker",
				       i < MAXM ? i : i - MAXM, STALL_S);
				printf("RESULT: FAIL (threads that wait for each other)\n");
				fflush(stdout);
				_exit(1);
			}
		}
	}
}

static long g_found;

static void count(uint64_t id, const struct dc_path *path, void *arg)
{
	(void) id;
	(void) path;
	(void) arg;
	g_found++;
}

int main(int argc, char **argv)
{
	int nm = argc > 1 ? atoi(argv[1]) : 4;
	int nw = argc > 2 ? atoi(argv[2]) : 2;
	int secs = argc > 3 ? atoi(argv[3]) : 10;
	int chain = argc > 4 ? atoi(argv[4]) : 0;
	pthread_t tm[MAXM], tw[MAXW];
	long want;
	int ok;
	int m, k, f, i;

	if (nm < 0 || nm > MAXM || nw < 0 || nw > MAXW)
		return 2;
	/* With no movers, the tree of four, still. */
	g_nm = nm ? nm : 4;
	dc_register_thread();
	g_dc = dc_create(64);
	if (dc_path_parse(&g_w, "/w") || dc_add(g_dc, &g_w, 1))
		return 1;
	for (m = 0; m < g_nm; m++) {
		for (k = 0; k < DIRS; k++) {
			struct dc_path p = g_w;
			char name[DC_NAME_MAX];

			snprintf(name, sizeof(name), "d%d_%d", m, k);
			dc_path_push(&p, name);
			if (dc_add(g_dc, &p, 100 + (uint64_t) (m * DIRS + k)))
				return 1;
			g_dir[m][k] = dc_lookup_dentry(g_dc, &p);
			for (f = 0; f < FILES; f++) {
				struct dc_path q = p;

				snprintf(name, sizeof(name), "f%d_%d_%d", m, k, f);
				dc_path_push(&q, name);
				if (dc_add_file(g_dc, &q,
						1000 + (uint64_t) ((m * DIRS + k) * FILES + f)))
					return 1;
			}
		}
	}
	/* Each directory into the one made after it: below its parent. */
	for (i = 0; chain && !nm && i + 1 < g_nm * DIRS; i++) {
		struct dc_path from, to;
		char name[DC_NAME_MAX];
		const struct dentry *h = g_dir[i / DIRS][i % DIRS];
		const struct dentry *p = g_dir[(i + 1) / DIRS][(i + 1) % DIRS];

		snprintf(name, sizeof(name), "d%d_%d", i / DIRS, i % DIRS);
		if (path_below(h, NULL, &from) || path_below(p, name, &to) ||
		    dc_rename(g_dc, &from, &to))
			return 1;
	}
	for (i = 0; i < nm; i++)
		pthread_create(&tm[i], NULL, mover, (void *) (long) i);
	for (i = 0; i < nw; i++)
		pthread_create(&tw[i], NULL, walker, (void *) (long) i);
	rcu_thread_offline();
	watch(nm, nw, secs);
	uatomic_set(&g_stop, 1);
	for (i = 0; i < nm; i++)
		pthread_join(tm[i], NULL);
	for (i = 0; i < nw; i++)
		pthread_join(tw[i], NULL);
	rcu_thread_online();

	dc_walk(g_dc, count, NULL);
	want = 1 + (long) g_nm * DIRS * (1 + FILES);
	printf("moves: %lu made, %lu refused (into their own subtree), %lu on a path that changed\n",
	       g_moves, g_refused, g_lost);
	printf("walks: %lu (%.0f a second), %lu lists gone over again, %lu children held with a parent they had left\n",
	       g_walks, (double) g_walks / secs, g_again, g_wrong);
	ok = g_found == want && (!nm || g_moves) && (!nw || g_walks) && !g_wrong;
	printf("RESULT: %s (%ld found where they are, %ld expected)\n",
	       ok ? "PASS" : "FAIL", g_found, want);
	dc_destroy(g_dc);
	dc_unregister_thread();
	return !ok;
}
