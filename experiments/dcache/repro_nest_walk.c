// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * repro_nest_walk.c -- locks nested parent before child, against moves that
 * lock by address, one interleaving at a time (-DDC_NEST_WALK).
 *
 * The kernel's d_walk() holds a directory's d_lock and takes a child's with
 * it.  Its d_move() locks the dentry it moves together with the parents it
 * moves it between, in an order found under rename_lock.  Moves that lock by
 * address with nothing to serialize them, as the model's do, deadlock with
 * such a walk when a child lies below its parent in memory: the move holds
 * the child and waits for the parent, the walk holds the parent and waits for
 * the child.  The way out, the user's: find the locks under RCU, take them by
 * address, and look again whether what was found still holds.
 *
 * dc_nest_walk() is the walk, with each directory's head for its d_lock.  The
 * cases:
 *
 *   - a walk of a tree at rest goes through every directory once;
 *   - a walk holding a directory and about to take a child below it in
 *     memory, against a rename between the two: with -DDC_NEST_KERNEL both
 *     stop for good;
 *   - the same against a rename of that child within the directory;
 *   - a walk that let go of the directory to take the child first, against a
 *     rename of the child out of it: it goes over the list again, and does
 *     not take the child for one of the directory's.
 *
 * Usage: ./repro_nest_walk [case]
 * With no argument every case runs, and the exit status is 0 if all hold.
 * With a case named only that one runs, and the status is 0 if it FAILED:
 * that is what the builds with a rule taken out are run for.  A case that
 * finds two threads stopped for good says so and ends the program there.
 *
 * Needs -DDC_NEST_WALK -DDC_MARK_GEN -DDC_TEST_HOOKS.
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
#include <unistd.h>

#include <urcu-qsbr.h>

#include "dcache.h"

extern void (*dc_test_nest_hook)(int where, uint64_t id);

#define WAIT_MS		300	/* how long "it has not come back" is watched */

static struct dcache *g_dc;
static int g_errs;
static const char *g_only;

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

static void h_join(int i)
{
	if (g_h[i].joined)
		return;
	sem_wait_offline(&g_h[i].done);
	g_h[i].joined = 1;
}

static int h_done(int i)
{
	int done;

	if (g_h[i].joined)
		return 1;
	rcu_thread_offline();
	done = sem_wait_ms(&g_h[i].done, WAIT_MS);
	rcu_thread_online();
	if (done)
		g_h[i].joined = 1;
	return done;
}

/* ---- where the walk is parked ---- */

static struct {
	int armed, where;
	uint64_t id;
	sem_t parked, release;
} g_park;

static void nest_hook(int where, uint64_t id)
{
	if (!g_park.armed || where != g_park.where || id != g_park.id)
		return;
	g_park.armed = 0;
	sem_post(&g_park.parked);
	sem_wait(&g_park.release);	/* in its read-side section */
}

static void park_at(int where, uint64_t id)
{
	g_park.where = where;
	g_park.id = id;
	g_park.armed = 1;
}

/* ---- operations ---- */

static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
{
	char buf[DC_NAME_MAX * 8];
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

static void mkdir_(uint64_t id, const char *path)
{
	struct dc_path p;

	must(dc_add(g_dc, P(&p, "%s", path), id), "mkdir", path);
}

static void mkfile(uint64_t id, const char *path)
{
	struct dc_path p;

	must(dc_add_file(g_dc, P(&p, "%s", path), id), "create", path);
}

static void mv(const char *from, const char *to)
{
	struct dc_path a, b;

	must(dc_rename(g_dc, P(&a, "%s", from), P(&b, "%s", to)), "rename",
	     from);
}

static uintptr_t addr(const char *path)
{
	struct dc_path p;

	return (uintptr_t) dc_lookup_dentry(g_dc, P(&p, "%s", path));
}

/* ---- the verdict ---- */

struct verdict {
	int fail;
	char why[200];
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

/* Two threads stopped for good: say so, and end here. */
static void stopped(const char *name, const char *why)
{
	printf("  %-28s FAIL: %s\n", name, why);
	fflush(stdout);
	_exit(g_only ? 0 : 1);
}

/*
 * The tree: /w/x and /w/y, two directories, then one moved into the other so
 * that the child lies below the parent in memory: /w/P/C.  P holds a file f
 * and a second directory q; C holds a file g.
 */
enum { W = 10, X, Y, F, Q, G, E };
static char g_par[8], g_chi[8];

static void tree(void)
{
	char a[64], b[64];

	g_dc = dc_create(64);
	mkdir_(W, "/w");
	mkdir_(X, "/w/x");
	mkdir_(Y, "/w/y");
	mkdir_(E, "/w/e");
	if (addr("/w/x") > addr("/w/y")) {
		strcpy(g_par, "x");
		strcpy(g_chi, "y");
	} else {
		strcpy(g_par, "y");
		strcpy(g_chi, "x");
	}
	snprintf(a, sizeof(a), "/w/%s", g_chi);
	snprintf(b, sizeof(b), "/w/%s/%s", g_par, g_chi);
	mv(a, b);
	snprintf(a, sizeof(a), "/w/%s/f", g_par);
	mkfile(F, a);
	snprintf(a, sizeof(a), "/w/%s/q", g_par);
	mkdir_(Q, a);
	snprintf(a, sizeof(a), "/w/%s/%s/g", g_par, g_chi);
	mkfile(G, a);
}

static uint64_t chi_id(void)
{
	return g_chi[0] == 'x' ? X : Y;
}

static struct dc_nest_stats g_st;
static long g_seen;

static void step_walk_par(void)
{
	struct dc_path p;

	memset(&g_st, 0, sizeof(g_st));
	g_seen = dc_nest_walk(g_dc, P(&p, "/w/%s", g_par), &g_st);
}

/* ---- the cases ---- */

static void case_at_rest(struct verdict *v)
{
	struct dc_path p;

	memset(&g_st, 0, sizeof(g_st));
	g_seen = dc_nest_walk(g_dc, P(&p, "/w"), &g_st);
	/* /w: x, y, e; P: f, q, C; C: g. */
	if (g_seen != 6 || g_st.dirs != 7 || g_st.again || g_st.wrong)
		fail(v, "%ld children in %ld lists, %ld again; 6 in 7, 0 expected",
		     g_seen, g_st.dirs, g_st.again);
}

static void step_mv_g_up(void)
{
	char a[64], b[64];

	snprintf(a, sizeof(a), "/w/%s/%s/g", g_par, g_chi);
	snprintf(b, sizeof(b), "/w/%s/g", g_par);
	mv(a, b);
}

/*
 * The walk holds P and is about to take C; a rename from C to P comes, which
 * takes C first, then waits for P.
 */
static void case_rename_between(struct verdict *v, const char *name)
{
	int moved, walked;

	park_at(0, chi_id());
	h_start(0, step_walk_par);
	sem_wait_offline(&g_park.parked);
	h_start(1, step_mv_g_up);
	(void) h_done(1);	/* it waits for P, which the walk holds */
	sem_post(&g_park.release);
	walked = h_done(0);
	moved = h_done(1);
	if (!walked && !moved)
		stopped(name, "the walk and the rename wait for each other");
	h_join(0);
	h_join(1);
	if (!walked || !moved)
		fail(v, "the walk %s, the rename %s", walked ? "ended" : "did not end",
		     moved ? "ended" : "did not end");
}

static void case_between(struct verdict *v)
{
	case_rename_between(v, "rename-between");
}

static void step_mv_chi_within(void)
{
	char a[64], b[64];

	snprintf(a, sizeof(a), "/w/%s/%s", g_par, g_chi);
	snprintf(b, sizeof(b), "/w/%s/z", g_par);
	mv(a, b);
}

/* The same, with a rename of C within P, which locks C and P. */
static void case_within(struct verdict *v)
{
	int moved, walked;

	park_at(0, chi_id());
	h_start(0, step_walk_par);
	sem_wait_offline(&g_park.parked);
	h_start(1, step_mv_chi_within);
	(void) h_done(1);
	sem_post(&g_park.release);
	walked = h_done(0);
	moved = h_done(1);
	if (!walked && !moved)
		stopped("rename-within", "the walk and the rename wait for each other");
	h_join(0);
	h_join(1);
	if (!walked || !moved)
		fail(v, "the walk %s, the rename %s", walked ? "ended" : "did not end",
		     moved ? "ended" : "did not end");
}

#if !defined(DC_NEST_KERNEL) && !defined(DC_NEST_TRYLOCK)
static void step_mv_chi_out(void)
{
	char a[64];

	snprintf(a, sizeof(a), "/w/%s/%s", g_par, g_chi);
	mv(a, "/w/e/out");
}
#endif

/*
 * The walk let go of P to take C first; C is renamed out of P meanwhile.  It
 * has to find C gone from P's list, and go over the list again, without C.
 */
static void case_moved_out(struct verdict *v)
{
#if defined(DC_NEST_KERNEL) || defined(DC_NEST_TRYLOCK)
	(void) v;		/* a walk that does not let go of P here */
#else
	park_at(1, chi_id());
	h_start(0, step_walk_par);
	sem_wait_offline(&g_park.parked);
	h_start(1, step_mv_chi_out);
	h_join(1);
	sem_post(&g_park.release);
	h_join(0);
	if (g_st.again != 1)
		fail(v, "the list was gone over again %ld times, once expected",
		     g_st.again);
	/* The lists of f and q are empty: an entry is C's g. */
	if (g_st.entries)
		fail(v, "the walk went through the list of C, which had left P");
#endif
}

static const struct {
	const char *name;
	void (*fn)(struct verdict *v);
} cases[] = {
	{ "at-rest",		case_at_rest },
	{ "rename-between",	case_between },
	{ "rename-within",	case_within },
	{ "moved-out",		case_moved_out },
};
#define NCASES	(sizeof(cases) / sizeof(cases[0]))

int main(int argc, char **argv)
{
	unsigned int i, ran = 0, failed = 0;

	g_only = argc > 1 ? argv[1] : NULL;
	dc_register_thread();
	sem_init(&g_park.parked, 0, 0);
	sem_init(&g_park.release, 0, 0);
	for (i = 0; i < NHELPERS; i++) {
		g_h[i].id = (int) i;
		sem_init(&g_h[i].go, 0, 0);
		sem_init(&g_h[i].done, 0, 0);
		pthread_create(&g_h[i].th, NULL, helper, &g_h[i]);
	}
	dc_test_nest_hook = nest_hook;
	printf("repro_nest_walk: %s, a child taken %s\n", dc_engine_name(),
#if defined(DC_NEST_KERNEL)
	       "after its parent, as the kernel's d_walk() does"
#elif defined(DC_NEST_TRYLOCK)
	       "by address, tried first with no wait, looked at again"
#else
	       "by address, and looked at again"
#endif
	       );
	for (i = 0; i < NCASES; i++) {
		struct verdict v = { 0, "" };
		int errs;

		if (g_only && strcmp(g_only, cases[i].name))
			continue;
		ran++;
		g_errs = 0;
		tree();
		errs = g_errs;
		cases[i].fn(&v);
		if (g_errs != errs)
			fail(&v, "%d operations of the case failed", g_errs - errs);
		if (errs)
			fail(&v, "%d operations failed building the tree", errs);
		rcu_quiescent_state();
		dc_destroy(g_dc);
		g_dc = NULL;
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
	if (g_only) {
		if (!ran) {
			fprintf(stderr, "repro_nest_walk: no case named %s\n", g_only);
			return 2;
		}
		return failed ? 0 : 1;
	}
	printf("repro_nest_walk: %u of %u cases failed\n", failed, ran);
	return failed != 0;
}
