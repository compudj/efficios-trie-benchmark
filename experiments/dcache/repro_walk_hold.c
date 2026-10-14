// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * repro_walk_hold.c -- the walk towards the root without rename_lock, one
 * interleaving at a time.
 *
 * With -DDC_WALK_HOLD, dc_dentry_path() walks as the kernel can with no
 * rename_lock: it notes sixteen dentries on its stack, and moves its notes to
 * an array when they run out, mid-walk, which it may not get; after three
 * passes that renames got in the way of, or with no array, it holds every move
 * of every super block (dcache_sb_lane.h) and walks once more.  What the cases
 * are after:
 *
 *   - a walk takes one pass, short or deep, the deep one with an array; with
 *     no array the deep one holds the moves;
 *   - a walk that a rename gets in the way of at every pass ends holding the
 *     moves, at its fourth;
 *   - while it holds them no move begins, of its super block or another;
 *   - the hold waits for a move under way, and for one that the lane of its
 *     super block put behind its lock;
 *   - a deep walk checks its array: two renames on either side of where it is
 *     make it go again.
 *
 * Usage: ./repro_walk_hold [case]
 * With no argument every case runs, and the exit status is 0 if all hold.
 * With a case named only that one runs, and the status is 0 if it FAILED:
 * that is what the builds with a rule taken out are run for (make
 * check-walk-hold).
 *
 * Needs -DDC_WALK_HOLD -DDC_SB_LANE_COUNT -DDC_MARK_GEN -DDC_TEST_HOOKS.
 */
#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <urcu-qsbr.h>

#include "dcache.h"

extern void (*dc_test_lane_move_hook)(int slow);
extern void (*dc_test_walk_step_hook)(uint32_t n, int held);
extern int dc_test_walk_nomem;

#define WAIT_MS		150	/* how long "it has not come back" is watched */
#define DEEP		20	/* directories n00 .. n19 below /d */

static struct dcache *g_dc, *g_dc2;	/* two super blocks */
static int g_errs;

/* ---- the other threads ---- */

#define NHELPERS	2
struct helper {
	pthread_t th;
	sem_t go, done;
	void (*step)(void);
	int id;
	int joined;
};
static struct helper g_h[NHELPERS];
static int g_quit;
static __thread int t_who = -1;

static void sem_wait_offline(sem_t *s)
{
	rcu_thread_offline();
	sem_wait(s);
	rcu_thread_online();
}

static int sem_wait_ms(sem_t *s, int ms)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long) ms * 1000000L;
	ts.tv_sec += ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;
	return sem_timedwait(s, &ts) == 0;
}

static void *helper(void *arg)
{
	struct helper *h = arg;

	t_who = h->id;
	dc_register_thread();
	for (;;) {
		sem_wait_offline(&h->go);
		if (g_quit)
			break;
		h->step();
		dc_quiescent();
		sem_post(&h->done);
	}
	dc_unregister_thread();
	return NULL;
}

static void h_start(int i, void (*step)(void))
{
	g_h[i].step = step;
	g_h[i].joined = 0;
	sem_post(&g_h[i].go);
}

/* @on_line: the caller is in a read-side section, a walk's. */
static void h_join_how(int i, int on_line)
{
	if (g_h[i].joined)
		return;
	if (on_line)
		sem_wait(&g_h[i].done);
	else
		sem_wait_offline(&g_h[i].done);
	g_h[i].joined = 1;
}

static void h_join(int i)
{
	h_join_how(i, 0);
}

/* Has it come back within WAIT_MS?  If not, it is waiting for something. */
static int h_done_how(int i, int on_line)
{
	int done;

	if (!on_line)
		rcu_thread_offline();
	done = sem_wait_ms(&g_h[i].done, WAIT_MS);
	if (!on_line)
		rcu_thread_online();
	if (done)
		g_h[i].joined = 1;
	return done;
}

/* ---- where a move is parked ---- */

struct gate {
	int armed, who;
	sem_t parked, release;
};
static struct gate g_at_look;	/* a move has looked at the flags */
static int g_look_slow;		/* ... and has the lock of its super block */

static void gate_park(struct gate *g)
{
	if (!g->armed || g->who != t_who)
		return;
	g->armed = 0;
	sem_post(&g->parked);
	sem_wait(&g->release);
}

static void gate_arm(struct gate *g, int who)
{
	g->who = who;
	g->armed = 1;
}

static void gate_wait(struct gate *g)
{
	sem_wait_offline(&g->parked);
}

static void gate_release(struct gate *g)
{
	sem_post(&g->release);
}

static void lane_move_hook(int slow)
{
	if (g_at_look.armed && g_at_look.who == t_who)
		g_look_slow = slow;
	gate_park(&g_at_look);
}

/* ---- operations ---- */

static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
{
	char buf[DC_NAME_MAX * DC_PATH_MAX];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (dc_path_parse(p, buf) != 0) {
		fprintf(stderr, "bad path %s\n", buf);
		exit(2);
	}
	return p;
}

static void must(int ret, const char *what, const char *path)
{
	if (ret) {
		fprintf(stderr, "  %s %s: %d\n", what, path, ret);
		g_errs++;
	}
}

static void mkdir_in(struct dcache *dc, uint64_t id, const char *path)
{
	struct dc_path p;

	must(dc_add(dc, P(&p, "%s", path), id), "mkdir", path);
}

static void mkfile_in(struct dcache *dc, uint64_t id, const char *path)
{
	struct dc_path p;

	must(dc_add_file(dc, P(&p, "%s", path), id), "create", path);
}

static void mv_in(struct dcache *dc, const char *from, const char *to)
{
	struct dc_path a, b;

	must(dc_rename(dc, P(&a, "%s", from), P(&b, "%s", to)), "rename", from);
}

static const struct dentry *handle(const char *path)
{
	struct dc_path p;
	const struct dentry *h = dc_lookup_dentry(g_dc, P(&p, "%s", path));

	if (!h) {
		fprintf(stderr, "  no handle for %s\n", path);
		g_errs++;
	}
	return h;
}

static void path_str(const struct dc_path *p, char *buf, size_t len)
{
	size_t at = 0;
	uint32_t i;

	buf[0] = '\0';
	for (i = 0; i < p->ndepth && at + 2 < len; i++)
		at += snprintf(buf + at, len - at, "/%.*s",
			       (int) p->comp[i].len, p->comp[i].name);
	if (!p->ndepth)
		snprintf(buf, len, "/");
}

static char g_got[DC_NAME_MAX * DC_PATH_MAX];

/* The path of @h, in g_got; 0 or what dc_dentry_path() returned. */
static int walk(const struct dentry *h)
{
	struct dc_path out;
	int ret = dc_dentry_path(g_dc, h, &out);

	if (ret)
		snprintf(g_got, sizeof(g_got), "(%d)", ret);
	else
		path_str(&out, g_got, sizeof(g_got));
	return ret;
}

static struct dc_walk_stats walk_stats(void)
{
	struct dc_walk_stats st;

	dc_walk_stats(g_dc, &st);
	return st;
}

/* The deep path down to directory @k (n00 .. n<k>), with n05 named @n05. */
static const char *deep_dir(int k, const char *n05, const char *n18)
{
	static char buf[DC_NAME_MAX * DC_PATH_MAX];
	size_t at;
	int i;

	at = (size_t) snprintf(buf, sizeof(buf), "/d");
	for (i = 0; i <= k; i++) {
		if (i == 5 && n05)
			at += (size_t) snprintf(buf + at, sizeof(buf) - at,
						"/%s", n05);
		else if (i == 18 && n18)
			at += (size_t) snprintf(buf + at, sizeof(buf) - at,
						"/%s", n18);
		else
			at += (size_t) snprintf(buf + at, sizeof(buf) - at,
						"/n%02d", i);
	}
	return buf;
}

/*
 * The trees:
 *
 *   g_dc:   /a/b/f   /x/y   /d/n00/n01/../n19/g
 *   g_dc2:  /p/q
 *
 * f, y, g and q are files.  g's walk goes through 22 dentries: deeper than
 * the sixteen notes on the stack.
 */
static void trees(void)
{
	char path[DC_NAME_MAX * DC_PATH_MAX];
	int i;

	g_dc = dc_create(64);
	g_dc2 = dc_create(64);
	mkdir_in(g_dc, 10, "/a");
	mkdir_in(g_dc, 11, "/a/b");
	mkfile_in(g_dc, 12, "/a/b/f");
	mkdir_in(g_dc, 13, "/x");
	mkfile_in(g_dc, 14, "/x/y");
	mkdir_in(g_dc, 20, "/d");
	for (i = 0; i < DEEP; i++)
		mkdir_in(g_dc, 100 + (uint64_t) i, deep_dir(i, NULL, NULL));
	snprintf(path, sizeof(path), "%s/g", deep_dir(DEEP - 1, NULL, NULL));
	mkfile_in(g_dc, 200, path);
	mkdir_in(g_dc2, 30, "/p");
	mkfile_in(g_dc2, 31, "/p/q");
}

/* ---- the verdict ---- */

struct verdict {
	int fail;
	char why[300];
};

static void fail(struct verdict *v, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void fail(struct verdict *v, const char *fmt, ...)
{
	va_list ap;

	if (v->fail++)
		return;
	va_start(ap, fmt);
	vsnprintf(v->why, sizeof(v->why), fmt, ap);
	va_end(ap);
}

static void want_path(struct verdict *v, const char *want)
{
	if (strcmp(g_got, want))
		fail(v, "the path is %s, %s expected", g_got, want);
}

static void want_stats(struct verdict *v, const struct dc_walk_stats *b,
		       unsigned long passes, unsigned long deep,
		       unsigned long holds)
{
	struct dc_walk_stats a = walk_stats();

	if (a.passes - b->passes != passes || a.deep - b->deep != deep ||
	    a.holds - b->holds != holds)
		fail(v, "%lu passes, %lu arrays, %lu holds; %lu, %lu, %lu expected",
		     a.passes - b->passes, a.deep - b->deep, a.holds - b->holds,
		     passes, deep, holds);
}

/* ---- the cases ---- */

static void case_shallow(struct verdict *v)
{
	const struct dentry *h = handle("/a/b/f");
	struct dc_walk_stats b = walk_stats();

	walk(h);
	want_path(v, "/a/b/f");
	want_stats(v, &b, 1, 0, 0);
}

static char g_deep_g[DC_NAME_MAX * DC_PATH_MAX];

static void case_deep(struct verdict *v)
{
	const struct dentry *h = handle(g_deep_g);
	struct dc_walk_stats b = walk_stats();

	walk(h);
	want_path(v, g_deep_g);
	want_stats(v, &b, 1, 1, 0);
}

static void case_deep_no_array(struct verdict *v)
{
	const struct dentry *h = handle(g_deep_g);
	struct dc_walk_stats b = walk_stats();

	uatomic_set(&dc_test_walk_nomem, 1);
	walk(h);
	uatomic_set(&dc_test_walk_nomem, 0);
	want_path(v, g_deep_g);
	want_stats(v, &b, 2, 0, 1);
}

/*
 * Each pass, once it has noted f, a helper renames f and back: the pass finds
 * f renamed at the end.  Ten renames at the most, whatever the walk does.
 */
static int g_renames, g_flip;

static void step_rename_f(void)
{
	if (g_flip)
		mv_in(g_dc, "/a/b/f2", "/a/b/f");
	else
		mv_in(g_dc, "/a/b/f", "/a/b/f2");
	g_flip = !g_flip;
}

static void hook_rename_noted(uint32_t n, int held)
{
	if (t_who != -1 || n != 1 || held || g_renames >= 10)
		return;
	g_renames++;
	h_start(0, step_rename_f);
	h_join_how(0, 1);		/* in the walk's read-side section */
}

static void case_interrupted(struct verdict *v)
{
	const struct dentry *h = handle("/a/b/f");
	struct dc_walk_stats b = walk_stats();

	g_renames = 0;
	g_flip = 0;
	dc_test_walk_step_hook = hook_rename_noted;
	walk(h);
	dc_test_walk_step_hook = NULL;
	if (g_renames != 3)
		fail(v, "%d renames got in the way, 3 expected", g_renames);
	want_path(v, g_flip ? "/a/b/f2" : "/a/b/f");
	want_stats(v, &b, 4, 0, 1);
}

/*
 * In the pass that holds every move, a helper renames in this super block and
 * another in the other: neither gets through until the walk is over.
 */
static int g_held_seen, g_done_in_hold[NHELPERS];

static void step_mv_y(void)
{
	mv_in(g_dc, "/x/y", "/x/y2");
}

static void step_mv_q(void)
{
	mv_in(g_dc2, "/p/q", "/p/q2");
}

static void hook_moves_in_hold(uint32_t n, int held)
{
	if (t_who != -1 || !held || n != 1 || g_held_seen++)
		return;
	h_start(0, step_mv_y);
	h_start(1, step_mv_q);
	g_done_in_hold[0] = h_done_how(0, 1);
	g_done_in_hold[1] = h_done_how(1, 1);
}

static void case_hold_stops_moves(struct verdict *v)
{
	const struct dentry *h = handle(g_deep_g);
	struct dc_path p;

	g_held_seen = 0;
	g_done_in_hold[0] = g_done_in_hold[1] = -1;
	uatomic_set(&dc_test_walk_nomem, 1);
	dc_test_walk_step_hook = hook_moves_in_hold;
	walk(h);
	dc_test_walk_step_hook = NULL;
	uatomic_set(&dc_test_walk_nomem, 0);
	h_join(0);
	h_join(1);
	if (!g_held_seen)
		fail(v, "the walk held no move");
	else if (g_done_in_hold[0])
		fail(v, "a rename of the same super block got through the hold");
	else if (g_done_in_hold[1])
		fail(v, "a rename of another super block got through the hold");
	want_path(v, g_deep_g);
	if (dc_lookup(g_dc, P(&p, "/x/y2"), NULL) != DC_POSITIVE ||
	    dc_lookup(g_dc2, P(&p, "/p/q2"), NULL) != DC_POSITIVE)
		fail(v, "a rename held off did not land after the walk");
}

static void step_hold_all(void)
{
	dc_test_hold_all_moves();
	dc_test_unhold_all_moves();
}

/* A rename parked after its look at the flags: the hold waits for it. */
static void case_hold_waits_for_move(struct verdict *v)
{
	int early;

	gate_arm(&g_at_look, 0);
	h_start(0, step_mv_y);
	gate_wait(&g_at_look);
	if (g_look_slow)
		fail(v, "a rename took a lock with nothing raised");
	h_start(1, step_hold_all);
	early = h_done_how(1, 0);
	gate_release(&g_at_look);
	h_join(0);
	h_join(1);
	if (early)
		fail(v, "the hold did not wait for the rename under way");
}

/*
 * The lane of the super block up: a rename takes its lock, counts itself
 * again, and is parked there.  The hold waits for it.
 */
static void case_hold_waits_for_locked_move(struct verdict *v)
{
	int early;

	dc_sb_lane_raise(g_dc);
	gate_arm(&g_at_look, 0);
	h_start(0, step_mv_y);
	gate_wait(&g_at_look);
	if (!g_look_slow)
		fail(v, "a rename took no lock with the lane up");
	h_start(1, step_hold_all);
	early = h_done_how(1, 0);
	gate_release(&g_at_look);
	h_join(0);
	h_join(1);
	dc_sb_lane_lower(g_dc);
	if (early)
		fail(v, "the hold did not wait for the rename behind the lane's lock");
}

/*
 * The deep walk's first pass: when it has gone through g, n19, n18, n17 and
 * n16, a helper renames n18, which it noted, and then n05, which it has yet to
 * read.  Its notes are in an array by the end of the pass.  A walk that took
 * its array at its word would write n05x above n18, which the file never had.
 */
static int g_passes_seen, g_two_renamed;

static void step_two_renames(void)
{
	char from[DC_NAME_MAX * DC_PATH_MAX];

	snprintf(from, sizeof(from), "%s", deep_dir(18, NULL, NULL));
	mv_in(g_dc, from, deep_dir(18, NULL, "n18x"));
	snprintf(from, sizeof(from), "%s", deep_dir(5, NULL, NULL));
	mv_in(g_dc, from, deep_dir(5, "n05x", NULL));
}

static void hook_two_renames(uint32_t n, int held)
{
	if (t_who != -1 || held)
		return;
	if (n == 1)
		g_passes_seen++;
	if (g_passes_seen == 1 && n == 5 && !g_two_renamed) {
		g_two_renamed = 1;
		h_start(0, step_two_renames);
		h_join_how(0, 1);
	}
}

static void case_deep_two_renames(struct verdict *v)
{
	const struct dentry *h = handle(g_deep_g);
	char want[DC_NAME_MAX * DC_PATH_MAX];
	struct dc_walk_stats b = walk_stats();

	g_passes_seen = 0;
	g_two_renamed = 0;
	dc_test_walk_step_hook = hook_two_renames;
	walk(h);
	dc_test_walk_step_hook = NULL;
	snprintf(want, sizeof(want), "%s/g", deep_dir(DEEP - 1, "n05x", "n18x"));
	if (!g_two_renamed)
		fail(v, "the renames were not made in the first pass");
	want_path(v, want);
	want_stats(v, &b, 2, 1, 0);
}

static const struct {
	const char *name;
	void (*fn)(struct verdict *v);
} cases[] = {
	{ "shallow",			case_shallow },
	{ "deep",			case_deep },
	{ "deep-no-array",		case_deep_no_array },
	{ "interrupted",		case_interrupted },
	{ "hold-stops-moves",		case_hold_stops_moves },
	{ "hold-waits-for-move",	case_hold_waits_for_move },
	{ "hold-waits-for-locked-move",	case_hold_waits_for_locked_move },
	{ "deep-two-renames",		case_deep_two_renames },
};
#define NCASES	(sizeof(cases) / sizeof(cases[0]))

int main(int argc, char **argv)
{
	const char *only = argc > 1 ? argv[1] : NULL;
	unsigned int i, ran = 0, failed = 0;

	dc_register_thread();
	sem_init(&g_at_look.parked, 0, 0);
	sem_init(&g_at_look.release, 0, 0);
	for (i = 0; i < NHELPERS; i++) {
		g_h[i].id = (int) i;
		sem_init(&g_h[i].go, 0, 0);
		sem_init(&g_h[i].done, 0, 0);
		pthread_create(&g_h[i].th, NULL, helper, &g_h[i]);
	}
	snprintf(g_deep_g, sizeof(g_deep_g), "%s/g",
		 deep_dir(DEEP - 1, NULL, NULL));

	printf("repro_walk_hold: %s, the lane raised by %s\n", dc_engine_name(),
	       strcmp(dc_sb_lane_arm(), "gp") ? "a count of moves in flight" :
						"a grace period");
	for (i = 0; i < NCASES; i++) {
		struct verdict v = { 0, "" };
		int errs;

		if (only && strcmp(only, cases[i].name))
			continue;
		ran++;
		g_errs = 0;
		dc_test_lane_move_hook = NULL;
		dc_test_walk_step_hook = NULL;
		trees();
		dc_test_lane_move_hook = lane_move_hook;
		errs = g_errs;
		cases[i].fn(&v);
		if (g_errs != errs)
			fail(&v, "%d operations of the case failed", g_errs - errs);
		if (errs)
			fail(&v, "%d operations failed building the trees", errs);
		dc_test_lane_move_hook = NULL;
		dc_test_walk_step_hook = NULL;
		rcu_quiescent_state();
		dc_destroy(g_dc);
		dc_destroy(g_dc2);
		g_dc = g_dc2 = NULL;
		printf("  %-28s %s%s%s\n", cases[i].name, v.fail ? "FAIL" : "ok",
		       v.fail ? ": " : "", v.fail ? v.why : "");
		failed += v.fail != 0;
	}
	g_quit = 1;
	for (i = 0; i < NHELPERS; i++) {
		sem_post(&g_h[i].go);
		pthread_join(g_h[i].th, NULL);
	}
	dc_unregister_thread();
	if (only) {
		if (!ran) {
			fprintf(stderr, "repro_walk_hold: no case named %s\n", only);
			return 2;
		}
		return failed ? 0 : 1;
	}
	printf("repro_walk_hold: %u of %u cases failed\n", failed, ran);
	return failed != 0;
}
