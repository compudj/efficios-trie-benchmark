// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * stress_walk_hold.c -- the walk towards the root without rename_lock, under
 * moves (-DDC_WALK_HOLD).
 *
 * Two super blocks.  In the first, two files that renames take out and bring
 * back, each under one name in a directory under one name, under another in
 * it under the other, or outside of it, as the kernel's dcache_kunit has:
 *
 *   deep:     /d/n00/../n05/../n19/f0   /e/fx   /d/n00/../n05x/../n19/f1
 *   shallow:  /a/k0/h0                  /b/hx   /a/k1/h1
 *
 * A walk that read the name of a file, then the name of a directory two
 * renames later, would put together a path that the file never had.  The deep
 * one goes through 22 dentries: more than the sixteen notes on the stack.  In
 * the second super block a thread renames a file back and forth, which a hold
 * of every move holds off too.
 *
 * Walkers stay a while on each dentry (the step hook), for renames to come in
 * between.  One thread raises the lane of the first super block now and then,
 * so that moves go behind its lock and a hold has to wait for them there; one
 * takes the arrays of notes away now and then, so that deep walks hold the
 * moves.  Every path read must be one of the three of its file.
 *
 * Usage: ./stress_walk_hold [walkers [seconds [dawdle_us]]]
 * Needs -DDC_WALK_HOLD -DDC_SB_LANE_COUNT -DDC_MARK_GEN -DDC_TEST_HOOKS.
 */
#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <urcu-qsbr.h>

#include "dcache.h"

extern void (*dc_test_walk_step_hook)(uint32_t n, int held);
extern int dc_test_walk_nomem;

#define DEEP		20
#define MAXW		16

static struct dcache *g_dc, *g_dc2;
static int g_stop, g_dawdle_us;
static __thread int t_walker;

static char g_deep_ok[3][DC_NAME_MAX * DC_PATH_MAX];
static const char *g_shallow_ok[3] = { "/a/k0/h0", "/b/hx", "/a/k1/h1" };

struct counts {
	unsigned long walks, wrong, errs;
	char bad[DC_NAME_MAX * DC_PATH_MAX];
} __attribute__((aligned(128)));
static struct counts g_w[MAXW];
static unsigned long g_moves[3], g_raises, g_nomems, g_merrs;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

static void spin_us(int us)
{
	uint64_t end = now_ns() + (uint64_t) us * 1000;

	while (now_ns() < end)
		caa_cpu_relax();
}

static void dawdle(uint32_t n, int held)
{
	(void) n;
	(void) held;
	if (t_walker && g_dawdle_us)
		spin_us(g_dawdle_us);
}

static struct dc_path *P(struct dc_path *p, const char *s)
{
	if (dc_path_parse(p, s) != 0) {
		fprintf(stderr, "bad path %s\n", s);
		exit(2);
	}
	return p;
}

static void path_str(const struct dc_path *p, char *buf, size_t len)
{
	size_t at = 0;
	uint32_t i;

	buf[0] = '\0';
	for (i = 0; i < p->ndepth && at + 2 < len; i++)
		at += (size_t) snprintf(buf + at, len - at, "/%.*s",
					(int) p->comp[i].len, p->comp[i].name);
}

/* /d/n00/../n<k>, with n05 as @n05; and a file @leaf below it if any. */
static void deep_path(char *buf, size_t len, int k, const char *n05,
		      const char *leaf)
{
	size_t at = (size_t) snprintf(buf, len, "/d");
	int i;

	for (i = 0; i <= k; i++) {
		if (i == 5)
			at += (size_t) snprintf(buf + at, len - at, "/%s", n05);
		else
			at += (size_t) snprintf(buf + at, len - at, "/n%02d", i);
	}
	if (leaf)
		snprintf(buf + at, len - at, "/%s", leaf);
}

static int mv(struct dcache *dc, const char *from, const char *to)
{
	struct dc_path a, b;

	return dc_rename(dc, P(&a, from), P(&b, to));
}

/* ---- the threads ---- */

static void *deep_mover(void *arg)
{
	char p0[DC_NAME_MAX * DC_PATH_MAX], p1[DC_NAME_MAX * DC_PATH_MAX];
	char d0[DC_NAME_MAX * DC_PATH_MAX], d1[DC_NAME_MAX * DC_PATH_MAX];

	(void) arg;
	dc_register_thread();
	deep_path(p0, sizeof(p0), DEEP - 1, "n05", "f0");
	deep_path(p1, sizeof(p1), DEEP - 1, "n05x", "f1");
	deep_path(d0, sizeof(d0), 5, "n05", NULL);
	deep_path(d1, sizeof(d1), 5, "n05x", NULL);
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		/* In this order: || is a sequence point, | is not. */
		int e = mv(g_dc, p0, "/e/fx") || mv(g_dc, d0, d1) ||
			mv(g_dc, "/e/fx", p1) || mv(g_dc, p1, "/e/fx") ||
			mv(g_dc, d1, d0) || mv(g_dc, "/e/fx", p0);

		if (e) {
			uatomic_inc(&g_merrs);
			break;
		}
		g_moves[0] += 6;
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

static void *shallow_mover(void *arg)
{
	(void) arg;
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		int e = mv(g_dc, "/a/k0/h0", "/b/hx") || mv(g_dc, "/a/k0", "/a/k1") ||
			mv(g_dc, "/b/hx", "/a/k1/h1") || mv(g_dc, "/a/k1/h1", "/b/hx") ||
			mv(g_dc, "/a/k1", "/a/k0") || mv(g_dc, "/b/hx", "/a/k0/h0");

		if (e) {
			uatomic_inc(&g_merrs);
			break;
		}
		g_moves[1] += 6;
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

static void *other_mover(void *arg)
{
	(void) arg;
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		if (mv(g_dc2, "/p/q", "/p/q2") || mv(g_dc2, "/p/q2", "/p/q")) {
			uatomic_inc(&g_merrs);
			break;
		}
		g_moves[2] += 2;
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

/* The lane of the first super block up for a while, now and then. */
static void *raiser(void *arg)
{
	(void) arg;
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		dc_sb_lane_raise(g_dc);
		spin_us(200);
		dc_sb_lane_lower(g_dc);
		g_raises++;
		dc_quiescent();
		rcu_thread_offline();
		usleep(500);
		rcu_thread_online();
	}
	dc_unregister_thread();
	return NULL;
}

/* No array for a deep walk, for a while, now and then. */
static void *nomem(void *arg)
{
	(void) arg;
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		uatomic_set(&dc_test_walk_nomem, 1);
		usleep(300);
		uatomic_set(&dc_test_walk_nomem, 0);
		g_nomems++;
		usleep(700);
	}
	return NULL;
}

static void check(struct counts *c, const struct dentry *h, const char *ok0,
		  const char *ok1, const char *ok2)
{
	char got[DC_NAME_MAX * DC_PATH_MAX];
	struct dc_path out;

	c->walks++;
	if (dc_dentry_path(g_dc, h, &out)) {
		c->errs++;
		return;
	}
	path_str(&out, got, sizeof(got));
	if (strcmp(got, ok0) && strcmp(got, ok1) && strcmp(got, ok2)) {
		if (!c->wrong++)
			snprintf(c->bad, sizeof(c->bad), "%s", got);
	}
}

static const struct dentry *g_deep_h, *g_shallow_h;

static void *walker(void *arg)
{
	struct counts *c = arg;

	t_walker = 1;
	dc_register_thread();
	while (!uatomic_load(&g_stop, CMM_RELAXED)) {
		check(c, g_deep_h, g_deep_ok[0], g_deep_ok[1], g_deep_ok[2]);
		check(c, g_shallow_h, g_shallow_ok[0], g_shallow_ok[1],
		      g_shallow_ok[2]);
		dc_quiescent();
	}
	dc_unregister_thread();
	return NULL;
}

static void build(void)
{
	char p[DC_NAME_MAX * DC_PATH_MAX];
	struct dc_path dp;
	int i, e = 0;

	g_dc = dc_create(64);
	g_dc2 = dc_create(64);
	e |= dc_add(g_dc, P(&dp, "/d"), 1);
	for (i = 0; i < DEEP; i++) {
		deep_path(p, sizeof(p), i, "n05", NULL);
		e |= dc_add(g_dc, P(&dp, p), 100 + (uint64_t) i);
	}
	deep_path(p, sizeof(p), DEEP - 1, "n05", "f0");
	e |= dc_add_file(g_dc, P(&dp, p), 200);
	e |= dc_add(g_dc, P(&dp, "/e"), 2);
	e |= dc_add(g_dc, P(&dp, "/a"), 3);
	e |= dc_add(g_dc, P(&dp, "/a/k0"), 4);
	e |= dc_add_file(g_dc, P(&dp, "/a/k0/h0"), 5);
	e |= dc_add(g_dc, P(&dp, "/b"), 6);
	e |= dc_add(g_dc2, P(&dp, "/p"), 7);
	e |= dc_add_file(g_dc2, P(&dp, "/p/q"), 8);
	if (e) {
		fprintf(stderr, "building the trees failed\n");
		exit(2);
	}
	deep_path(g_deep_ok[0], sizeof(g_deep_ok[0]), DEEP - 1, "n05", "f0");
	snprintf(g_deep_ok[1], sizeof(g_deep_ok[1]), "/e/fx");
	deep_path(g_deep_ok[2], sizeof(g_deep_ok[2]), DEEP - 1, "n05x", "f1");
	g_deep_h = dc_lookup_dentry(g_dc, P(&dp, g_deep_ok[0]));
	g_shallow_h = dc_lookup_dentry(g_dc, P(&dp, "/a/k0/h0"));
	if (!g_deep_h || !g_shallow_h) {
		fprintf(stderr, "no handle\n");
		exit(2);
	}
}

int main(int argc, char **argv)
{
	int nw = argc > 1 ? atoi(argv[1]) : 4;
	int secs = argc > 2 ? atoi(argv[2]) : 5;
	pthread_t tw[MAXW], tm[3], tr, tn;
	unsigned long walks = 0, wrong = 0, errs = 0;
	struct dc_walk_stats st;
	int i;

	g_dawdle_us = argc > 3 ? atoi(argv[3]) : 2;
	if (nw < 1 || nw > MAXW)
		nw = 4;
	dc_register_thread();
	build();
	dc_test_walk_step_hook = dawdle;
	for (i = 0; i < nw; i++)
		pthread_create(&tw[i], NULL, walker, &g_w[i]);
	pthread_create(&tm[0], NULL, deep_mover, NULL);
	pthread_create(&tm[1], NULL, shallow_mover, NULL);
	pthread_create(&tm[2], NULL, other_mover, NULL);
	pthread_create(&tr, NULL, raiser, NULL);
	pthread_create(&tn, NULL, nomem, NULL);
	rcu_thread_offline();
	sleep((unsigned int) secs);
	uatomic_set(&g_stop, 1);
	for (i = 0; i < nw; i++)
		pthread_join(tw[i], NULL);
	for (i = 0; i < 3; i++)
		pthread_join(tm[i], NULL);
	pthread_join(tr, NULL);
	pthread_join(tn, NULL);
	rcu_thread_online();
	dc_test_walk_step_hook = NULL;

	for (i = 0; i < nw; i++) {
		walks += g_w[i].walks;
		wrong += g_w[i].wrong;
		errs += g_w[i].errs;
		if (g_w[i].wrong)
			printf("WRONG: a path no file had: %s\n", g_w[i].bad);
	}
	dc_walk_stats(g_dc, &st);
	printf("moves: %lu deep, %lu shallow, %lu in the other super block; "
	       "%lu raises of the lane, %lu times without arrays\n",
	       g_moves[0], g_moves[1], g_moves[2], g_raises, g_nomems);
	printf("walks: %lu, passes %lu, with an array %lu, holding the moves %lu\n",
	       st.walks, st.passes, st.deep, st.holds);
	printf("RESULT: %s (%lu walks checked, %lu wrong, %lu errors, %lu moves failed)\n",
	       wrong || errs || g_merrs || !st.holds || !st.deep ? "FAIL" : "PASS",
	       walks, wrong, errs, g_merrs);
	dc_destroy(g_dc);
	dc_destroy(g_dc2);
	dc_unregister_thread();
	return wrong || errs || g_merrs || !st.holds || !st.deep;
}
