// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * repro_sweep.c -- dc_sweep() against a directory that moves under it, one
 * interleaving at a time.
 *
 * dc_sweep() (dcache.h) is the kernel's d_walk() without rename_lock: it keeps
 * no stack, comes back from a directory through the parent which that
 * directory has by then, and stops if the directory wears a shell, since it
 * may then have been moved.  stress_dcache_sweep.c runs many against movers.
 * Here each case is one sweep, parked by a hook where the case wants it while
 * another thread makes one or two operations, from a tree at rest.
 *
 * The tree: /r, which is swept, with four directories that a first sweep
 * reads in an order called EARLY, MID, NEXT and LATE; and /o beside it, with
 * the file w in it, which no sweep may report unless it says that it stopped.
 * Unless a case says otherwise g is a directory in EARLY that holds h, x is
 * in EARLY behind g and y is in MID.  "At g" is the sweep about to read the
 * list of g; "leaving g" is the sweep that has read it, has seen no shell on
 * g, and is about to read where g is.
 *
 * Each case runs as it says: plain, with DC_SWEEP_SKIP, or both.
 *
 *   at-rest          nothing moves.  Everything, once each; no stop, no skip.
 *   moved-under      at g, g moves to LATE.  The sweep stops at g.
 *   moved-out        at g, g moves to /o.  It stops at g, and w is not
 *                    reported.
 *   renamed-under    at g, g is renamed where it is.  It stops at g: a shell
 *                    does not say which it was.
 *   exchanged-under  at g, g is exchanged with the file q of LATE.  It stops.
 *   moved-leaving    leaving g, g moves to /o.  It stops at g.
 *   above-moved      g holds the directory gg, which holds hh.  At gg, g
 *                    moves to /o.  The sweep leaves gg, which did not move,
 *                    reads the rest of g and stops at g.
 *   moved-ahead      g is in LATE.  At EARLY, it moves to MID: the sweep comes
 *                    to it after the move.  Plain, it goes in and stops when
 *                    it leaves; with the skip it stays out, and goes on.
 *   shelled-before   g moves from MID to EARLY before the sweep, whose thread
 *                    stays in its read-side section from before the move, so
 *                    g still wears its shell.  As moved-ahead.
 *   folded-before    the same move, and its fold has run.  No stop, no skip.
 *   fold-half        the same move, and its fold is parked where it has put g
 *                    itself in the lists and has not let go of the shell.  As
 *                    moved-ahead.
 *   fold-during      the same, and at g the fold is let go on to its end: g
 *                    had a shell when the sweep went in and has none when it
 *                    leaves.  No stop: a fold is no move.
 *   root-moved       at g, /r itself moves into /o.  No stop: the sweep
 *                    never leaves its root, wherever that is.
 *   removed-under    n is an empty directory in EARLY, before x.  At n, it is
 *                    removed.  No stop, and x is reported.
 *   moved-behind     g is in LATE.  At MID, it moves to EARLY, which is read.
 *                    No stop, and g and h are left out: this is what the
 *                    sweep does not promise, and dc_scan() does.
 *   stopped-outside  z is in /o.  At g, g moves to /o and z moves into g.
 *                    The sweep reports z, which was never below /r, and says
 *                    that it stopped: that is what the word is for.
 *
 * Which build fails which (make check-sweep runs them):
 *   -DDC_TEST_SWEEP_NO_CHECK      moved-out: no look at the shell, and up
 *                                 into /o, where w is
 *   -DDC_TEST_SWEEP_NO_RECHECK    moved-leaving: one look, before the parent
 *                                 is read
 *   -DDC_TEST_SWEEP_FOLD_AT_ONCE  moved-under: the fold does not wait for a
 *                                 grace period, so g wears no shell when the
 *                                 sweep leaves it
 *
 * Usage: ./repro_sweep [case]
 * Exit 0 = every case passed; with a case named, only that one runs and
 * 0 = it FAILED (the must-fail controls of the gate).
 */

#define _GNU_SOURCE
#define _LGPL_SOURCE

#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <urcu-qsbr.h>

#include "dcache.h"

extern void (*dc_test_scan_dir_hook)(uint64_t dir_id);
extern void (*dc_test_sweep_up_hook)(uint64_t dir_id);
extern void (*dc_test_folded_hook)(void);

#define NDIRS		4
#define ROOT_ID		1ULL
#define OUT_ID		2ULL
#define W_ID		3ULL
#define DIR_ID_BASE	10ULL
#define N_ID		200ULL
#define G_ID		300ULL
#define H_ID		301ULL
#define GG_ID		302ULL
#define HH_ID		303ULL
#define Z_ID		400ULL
#define X_ID		600ULL
#define Y_ID		601ULL
#define Q_ID		602ULL

#define SWEEP_CAP	4096

static struct dcache *g_dc;
static struct dc_path g_root;
static int g_errs;			/* operations that failed */

/* /r/d<i> in the order a sweep reads them. */
static char EARLY[16], MID[16], NEXT[16], LATE[16];
static uint64_t early_id, mid_id, late_id;

/* ---- the other thread ---- */

static sem_t g_go, g_done;
static void (*g_step)(void);
static int g_quit;

/* Parked with nothing in hand: off line, or no grace period would end. */
static void sem_wait_quiescent(sem_t *s)
{
	rcu_thread_offline();
	sem_wait(s);
	rcu_thread_online();
}

static void *mover(void *arg)
{
	(void) arg;
	dc_register_thread();
	for (;;) {
		sem_wait_quiescent(&g_go);
		if (g_quit)
			break;
		g_step();
		dc_quiescent();
		sem_post(&g_done);
	}
	dc_unregister_thread();
	return NULL;
}

/*
 * Have the other thread make @step, and wait for it ON LINE: the caller is a
 * sweep, or is about to be one, and no grace period ends meanwhile.
 */
static void mover_do(void (*step)(void))
{
	g_step = step;
	sem_post(&g_go);
	sem_wait(&g_done);
}

/* ---- the hooks ---- */

static uint64_t g_order[NDIRS];
static int g_norder, g_probe;
static uint64_t g_dir_at, g_up_at;
static void (*g_dir_step)(void), (*g_up_step)(void);
static int g_dir_fired, g_up_fired;

static void dir_hook(uint64_t id)
{
	if (g_probe) {
		if (id >= DIR_ID_BASE && id < DIR_ID_BASE + NDIRS &&
		    g_norder < NDIRS)
			g_order[g_norder++] = id;
		return;
	}
	if (g_dir_step && id == g_dir_at) {
		void (*step)(void) = g_dir_step;

		g_dir_step = NULL;
		g_dir_fired = 1;
		mover_do(step);
	}
}

static void up_hook(uint64_t id)
{
	if (g_up_step && id == g_up_at) {
		void (*step)(void) = g_up_step;

		g_up_step = NULL;
		g_up_fired = 1;
		mover_do(step);
	}
}

/* ---- operations ---- */

static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static struct dc_path *P(struct dc_path *p, const char *fmt, ...)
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
	return p;
}

static void must(int ret, const char *what)
{
	if (ret) {
		fprintf(stderr, "  %s: %d\n", what, ret);
		g_errs++;
	}
}

#define MKDIR(id, ...)	do { struct dc_path p_;				\
		must(dc_add(g_dc, P(&p_, __VA_ARGS__), (id)), "mkdir"); } while (0)
#define MKFILE(id, ...)	do { struct dc_path p_;				\
		must(dc_add_file(g_dc, P(&p_, __VA_ARGS__), (id)), "create"); } while (0)
#define RM(...)		do { struct dc_path p_;				\
		must(dc_unlink(g_dc, P(&p_, __VA_ARGS__)), "unlink"); } while (0)

static void mv(const char *from, const char *to)
{
	struct dc_path a, b;

	must(dc_rename(g_dc, P(&a, "%s", from), P(&b, "%s", to)), "rename");
}

static char *S(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *S(const char *fmt, ...)
{
	static __thread char buf[4][DC_NAME_MAX * 4];
	static __thread int k;
	char *s = buf[k++ & 3];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(s, sizeof(buf[0]), fmt, ap);
	va_end(ap);
	return s;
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

static int shelled(const char *path)
{
	struct dc_path p;

	return dc_test_shelled(g_dc, P(&p, "%s", path));
}

/* ---- one sweep ---- */

static uint64_t g_ids[SWEEP_CAP];
static long g_n;
static struct dc_sweep_res g_res;

static void sweep(unsigned int how, uint64_t dir_at, void (*dir_step)(void),
		  uint64_t up_at, void (*up_step)(void))
{
	g_dir_at = dir_at;
	g_dir_step = dir_step;
	g_up_at = up_at;
	g_up_step = up_step;
	g_dir_fired = g_up_fired = 0;
	g_n = dc_sweep(g_dc, &g_root, g_ids, SWEEP_CAP, how, &g_res);
	g_dir_step = g_up_step = NULL;
}

static int times(uint64_t id)
{
	int t = 0;
	long i;

	for (i = 0; i < g_n; i++)
		t += g_ids[i] == id;
	return t;
}

/* ---- the verdict ---- */

struct verdict {
	int fail;
	char why[160];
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

static void expect(struct verdict *v, uint64_t id, const char *name)
{
	if (g_n < 0)
		fail(v, "the sweep returned %ld", g_n);
	else if (!times(id))
		fail(v, "%s is not reported", name);
}

static void expect_not(struct verdict *v, uint64_t id, const char *name)
{
	if (g_n >= 0 && times(id))
		fail(v, "%s is reported", name);
}

/*
 * What a sweep that does not say it stopped has promised, whatever the case:
 * it never left /r, and x and y, which nothing touches, are in it.  Looked at
 * first, so that a broken build is told by what it breaks.
 */
static void expect_promises(struct verdict *v)
{
	int before = v->fail;

	if (g_n < 0 || g_res.stopped)
		return;
	expect_not(v, W_ID, "w, which is in /o,");
	expect_not(v, OUT_ID, "/o");
	expect_not(v, ROOT_ID, "/r itself");
	expect(v, X_ID, "x");
	expect(v, Y_ID, "y");
	if (!before && v->fail) {
		size_t len = strlen(v->why);

		snprintf(v->why + len, sizeof(v->why) - len,
			 ", and the sweep does not say it stopped");
	}
}

/* It stopped at @at; or, with @at 0, did not stop.  And stayed out of @skipped. */
static void expect_end(struct verdict *v, uint64_t at, unsigned long skipped)
{
	expect_promises(v);
	if (g_n < 0)
		fail(v, "the sweep returned %ld", g_n);
	else if (at && !g_res.stopped)
		fail(v, "the sweep did not stop");
	else if (at && g_res.stopped_at != at)
		fail(v, "the sweep stopped at %llu, not at %llu",
		     (unsigned long long) g_res.stopped_at,
		     (unsigned long long) at);
	else if (!at && g_res.stopped)
		fail(v, "the sweep stopped, at %llu",
		     (unsigned long long) g_res.stopped_at);
	else if (g_res.skipped != skipped)
		fail(v, "the sweep stayed out of %lu directories, not %lu",
		     g_res.skipped, skipped);
}

/* Whatever else, w is outside. */
static void expect_inside(struct verdict *v)
{
	expect_not(v, W_ID, "w, which is in /o,");
	expect_not(v, OUT_ID, "/o");
}

/* ---- g, with h in it, in @dir; x behind g in EARLY; y in MID ---- */

static void setup_g(const char *dir)
{
	MKFILE(X_ID, "%s/x", EARLY);
	MKDIR(G_ID, "%s/g", dir);
	MKFILE(H_ID, "%s/g/h", dir);
	MKFILE(Y_ID, "%s/y", MID);
	drain();
}

/* g is at @where by now, under the name @name. */
static void cleanup_g(const char *where, const char *name)
{
	drain();
	RM("%s/%s/h", where, name);
	RM("%s/%s", where, name);
	RM("%s/x", EARLY);
	RM("%s/y", MID);
	drain();
}

static void expect_all(struct verdict *v)
{
	expect(v, G_ID, "g");
	expect(v, H_ID, "h");
	expect(v, X_ID, "x");
	expect(v, Y_ID, "y");
}

/* The sweep went into g and stopped when it left: it had h, and no more of EARLY. */
static void expect_stopped_at_g(struct verdict *v)
{
	expect_end(v, G_ID, 0);
	expect(v, G_ID, "g");
	expect(v, H_ID, "h");
	expect_inside(v);
}

/* The sweep stayed out of g, and went on. */
static void expect_skipped_g(struct verdict *v)
{
	expect_end(v, 0, 1);
	expect(v, G_ID, "g");
	expect_not(v, H_ID, "h, in a directory the sweep stayed out of,");
	expect(v, X_ID, "x");
	expect(v, Y_ID, "y");
	expect_inside(v);
}

/* ---- the cases ---- */

static void case_at_rest(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, 0, NULL, 0, NULL);
	expect_end(v, 0, 0);
	expect_all(v);
	expect_inside(v);
	if (g_n != NDIRS + 4)
		fail(v, "%ld ids for %d objects", g_n, NDIRS + 4);
	if (g_res.dirs != 1 + NDIRS + 1)
		fail(v, "it read %lu lists, not %d", g_res.dirs, 1 + NDIRS + 1);
	cleanup_g(EARLY, "g");
}

static void step_g_early_late(void)
{
	mv(S("%s/g", EARLY), S("%s/g", LATE));
}

static void case_moved_under(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, G_ID, step_g_early_late, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_stopped_at_g(v);
	cleanup_g(LATE, "g");
}

static void step_g_early_out(void)
{
	mv(S("%s/g", EARLY), "/o/g");
}

static void case_moved_out(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, G_ID, step_g_early_out, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_stopped_at_g(v);
	cleanup_g("/o", "g");
}

static void step_g_renamed(void)
{
	mv(S("%s/g", EARLY), S("%s/g2", EARLY));
}

static void case_renamed_under(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, G_ID, step_g_renamed, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_stopped_at_g(v);
	cleanup_g(EARLY, "g2");
}

static void step_g_exchanged(void)
{
	struct dc_path a, b;

	must(dc_rename_exchange(g_dc, P(&a, "%s/g", EARLY), P(&b, "%s/q", LATE)),
	     "exchange");
}

static void case_exchanged_under(struct verdict *v, unsigned int how)
{
	MKFILE(Q_ID, "%s/q", LATE);
	setup_g(EARLY);
	sweep(how, G_ID, step_g_exchanged, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_stopped_at_g(v);
	drain();
	RM("%s/g", EARLY);		/* the file q, under the name g */
	cleanup_g(LATE, "q");		/* the directory g, under the name q */
}

static void case_moved_leaving(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, 0, NULL, G_ID, step_g_early_out);
	if (!g_up_fired)
		fail(v, "the sweep never left g with no shell on it");
	expect_stopped_at_g(v);
	cleanup_g("/o", "g");
}

static void case_above_moved(struct verdict *v, unsigned int how)
{
	MKFILE(X_ID, "%s/x", EARLY);
	MKDIR(G_ID, "%s/g", EARLY);
	MKFILE(H_ID, "%s/g/h", EARLY);		/* behind gg in g */
	MKDIR(GG_ID, "%s/g/gg", EARLY);
	MKFILE(HH_ID, "%s/g/gg/hh", EARLY);
	MKFILE(Y_ID, "%s/y", MID);
	drain();
	sweep(how, GG_ID, step_g_early_out, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to gg");
	expect_stopped_at_g(v);
	expect(v, GG_ID, "gg");
	expect(v, HH_ID, "hh");
	drain();
	RM("/o/g/gg/hh");
	RM("/o/g/gg");
	cleanup_g("/o", "g");
}

static void step_g_late_mid(void)
{
	mv(S("%s/g", LATE), S("%s/g", MID));
}

static void case_moved_ahead(struct verdict *v, unsigned int how)
{
	setup_g(LATE);
	sweep(how, early_id, step_g_late_mid, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to EARLY");
	if (how & DC_SWEEP_SKIP)
		expect_skipped_g(v);
	else
		expect_stopped_at_g(v);
	cleanup_g(MID, "g");
}

static void step_g_mid_early(void)
{
	mv(S("%s/g", MID), S("%s/g", EARLY));
}

static void case_shelled_before(struct verdict *v, unsigned int how)
{
	setup_g(MID);
	mover_do(step_g_mid_early);	/* on line from here to the sweep's end */
	if (shelled(S("%s/g", EARLY)) != 1)
		fail(v, "g wears no shell before the sweep");
	sweep(how, 0, NULL, 0, NULL);
	if (how & DC_SWEEP_SKIP)
		expect_skipped_g(v);
	else
		expect_stopped_at_g(v);
	cleanup_g(EARLY, "g");
}

static void case_folded_before(struct verdict *v, unsigned int how)
{
	setup_g(MID);
	mover_do(step_g_mid_early);
	drain();
	if (shelled(S("%s/g", EARLY)) != 0)
		fail(v, "g still wears a shell after its fold");
	sweep(how, 0, NULL, 0, NULL);
	expect_end(v, 0, 0);
	expect_all(v);
	expect_inside(v);
	cleanup_g(EARLY, "g");
}

/* A fold parked between its commit and the rest. */
static sem_t g_folded, g_fold_go;
static int g_fold_parked;

static void folded_hook(void)
{
	if (g_fold_parked)
		return;
	g_fold_parked = 1;
	sem_post(&g_folded);
	sem_wait(&g_fold_go);		/* on line: no grace period meanwhile */
}

/* g moved from MID to EARLY, and its fold is parked half done. */
static void park_fold(struct verdict *v)
{
	setup_g(MID);
	g_fold_parked = 0;
	dc_test_folded_hook = folded_hook;
	mover_do(step_g_mid_early);
	sem_wait_quiescent(&g_folded);	/* a grace period, then the fold */
	if (shelled(S("%s/g", EARLY)) != 1)
		fail(v, "g has let go of its shell, and its fold is parked before that");
}

static void case_fold_half(struct verdict *v, unsigned int how)
{
	park_fold(v);
	sweep(how, 0, NULL, 0, NULL);
	sem_post(&g_fold_go);
	dc_test_folded_hook = NULL;
	if (how & DC_SWEEP_SKIP)
		expect_skipped_g(v);
	else
		expect_stopped_at_g(v);
	cleanup_g(EARLY, "g");
}

static void step_fold_on(void)
{
	sem_post(&g_fold_go);
	while (shelled(S("%s/g", EARLY)) == 1)
		sched_yield();
}

static void case_fold_during(struct verdict *v, unsigned int how)
{
	park_fold(v);
	sweep(how, G_ID, step_fold_on, 0, NULL);
	dc_test_folded_hook = NULL;
	if (!g_dir_fired) {
		fail(v, "the sweep never came to g");
		sem_post(&g_fold_go);
	}
	expect_end(v, 0, 0);
	expect_all(v);
	expect_inside(v);
	cleanup_g(EARLY, "g");
}

static void step_root_out(void)
{
	mv("/r", "/o/r");
}

static void case_root_moved(struct verdict *v, unsigned int how)
{
	setup_g(EARLY);
	sweep(how, G_ID, step_root_out, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_end(v, 0, 0);
	expect_all(v);
	expect_inside(v);
	drain();
	mv("/o/r", "/r");
	cleanup_g(EARLY, "g");
}

static void step_rm_n(void)
{
	RM("%s/n", EARLY);
}

static void case_removed_under(struct verdict *v, unsigned int how)
{
	MKFILE(X_ID, "%s/x", EARLY);
	MKDIR(N_ID, "%s/n", EARLY);
	MKFILE(Y_ID, "%s/y", MID);
	drain();
	sweep(how, N_ID, step_rm_n, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to n");
	expect_end(v, 0, 0);
	expect(v, X_ID, "x");
	expect(v, Y_ID, "y");
	expect_inside(v);
	drain();
	RM("%s/x", EARLY);
	RM("%s/y", MID);
	drain();
}

static void step_g_late_early(void)
{
	mv(S("%s/g", LATE), S("%s/g", EARLY));
}

static void case_moved_behind(struct verdict *v, unsigned int how)
{
	setup_g(LATE);
	sweep(how, mid_id, step_g_late_early, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to MID");
	expect_end(v, 0, 0);
	expect(v, X_ID, "x");
	expect(v, Y_ID, "y");
	expect_inside(v);
	/* What is not promised.  If this fails the header is wrong, not the sweep. */
	if (g_n >= 0 && (times(G_ID) || times(H_ID)))
		fail(v, "g and h are reported: the case does not show what it is for");
	cleanup_g(EARLY, "g");
}

static void step_g_out_z_in(void)
{
	mv(S("%s/g", EARLY), "/o/g");
	mv("/o/z", "/o/g/z");
}

static void case_stopped_outside(struct verdict *v, unsigned int how)
{
	struct dc_path p;

	must(dc_add_file(g_dc, P(&p, "/o/z"), Z_ID), "create");
	setup_g(EARLY);
	sweep(how, G_ID, step_g_out_z_in, 0, NULL);
	if (!g_dir_fired)
		fail(v, "the sweep never came to g");
	expect_stopped_at_g(v);
	/* As above: this is the header's word, kept honest. */
	if (g_n >= 0 && !times(Z_ID))
		fail(v, "z is not reported: the case does not show what it is for");
	drain();
	RM("/o/g/z");
	cleanup_g("/o", "g");
}

#define PLAIN	1
#define SKIP	2

static const struct {
	const char *name;
	void (*run)(struct verdict *v, unsigned int how);
	int modes;
} cases[] = {
	{ "at-rest", case_at_rest, PLAIN | SKIP },
	{ "moved-under", case_moved_under, PLAIN | SKIP },
	{ "moved-out", case_moved_out, PLAIN | SKIP },
	{ "renamed-under", case_renamed_under, PLAIN | SKIP },
	{ "exchanged-under", case_exchanged_under, PLAIN | SKIP },
	{ "moved-leaving", case_moved_leaving, PLAIN | SKIP },
	{ "above-moved", case_above_moved, PLAIN | SKIP },
	{ "moved-ahead", case_moved_ahead, PLAIN | SKIP },
	{ "shelled-before", case_shelled_before, PLAIN | SKIP },
	{ "folded-before", case_folded_before, PLAIN | SKIP },
	{ "fold-half", case_fold_half, PLAIN | SKIP },
	{ "fold-during", case_fold_during, PLAIN },
	{ "root-moved", case_root_moved, PLAIN | SKIP },
	{ "removed-under", case_removed_under, PLAIN | SKIP },
	{ "moved-behind", case_moved_behind, PLAIN | SKIP },
	{ "stopped-outside", case_stopped_outside, PLAIN | SKIP },
};
#define NCASES	((int) (sizeof(cases) / sizeof(cases[0])))

static const char *dir_name(char *buf, uint64_t id)
{
	snprintf(buf, 16, "/r/d%d", (int) (id - DIR_ID_BASE));
	return buf;
}

int main(int argc, char **argv)
{
	const char *must_fail = argc > 1 ? argv[1] : NULL;
	int failed = 0, wanted = 0, known = 0, runs = 0, i, m;
	struct dc_path p;
	pthread_t t;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 0; must_fail && i < NCASES; i++)
		known |= !strcmp(must_fail, cases[i].name);
	if (must_fail && !known) {
		fprintf(stderr, "no case named %s\n", must_fail);
		return 2;
	}
	rcu_register_thread();
	g_dc = dc_create(1024);
	printf("== repro_sweep (engine: %s) ==\n", dc_engine_name());

	must(dc_add(g_dc, P(&g_root, "/r"), ROOT_ID), "mkdir /r");
	must(dc_add(g_dc, P(&p, "/o"), OUT_ID), "mkdir /o");
	must(dc_add_file(g_dc, P(&p, "/o/w"), W_ID), "create /o/w");
	for (i = 0; i < NDIRS; i++)
		MKDIR(DIR_ID_BASE + (uint64_t) i, "/r/d%d", i);

	sem_init(&g_go, 0, 0);
	sem_init(&g_done, 0, 0);
	sem_init(&g_folded, 0, 0);
	sem_init(&g_fold_go, 0, 0);
	pthread_create(&t, NULL, mover, NULL);
	dc_test_scan_dir_hook = dir_hook;
	dc_test_sweep_up_hook = up_hook;

	drain();
	g_probe = 1;			/* the order a sweep reads /r in */
	sweep(0, 0, NULL, 0, NULL);
	g_probe = 0;
	if (g_norder != NDIRS || g_n != NDIRS || g_res.stopped) {
		printf("RESULT: FAIL (the sweep at rest read %d directories and"
		       " reported %ld ids, expected %d and %d)\n",
		       g_norder, g_n, NDIRS, NDIRS);
		return 1;
	}
	early_id = g_order[0];
	mid_id = g_order[1];
	late_id = g_order[3];
	dir_name(EARLY, early_id);
	dir_name(MID, mid_id);
	dir_name(NEXT, g_order[2]);
	dir_name(LATE, late_id);

	for (i = 0; i < NCASES; i++) {
		if (must_fail && strcmp(must_fail, cases[i].name))
			continue;
		for (m = PLAIN; m <= SKIP; m <<= 1) {
			struct verdict v = { 0, "" };

			if (!(cases[i].modes & m))
				continue;
			cases[i].run(&v, m == SKIP ? DC_SWEEP_SKIP : 0);
			printf("%-16s %-5s: %s%s%s\n", cases[i].name,
			       m == SKIP ? "skip" : "plain",
			       v.fail ? "FAIL" : "ok", v.fail ? " -- " : "", v.why);
			failed += v.fail != 0;
			wanted |= v.fail != 0;
			runs++;
		}
	}

	/* At rest again: the four directories, and nothing in the way. */
	drain();
	sweep(0, 0, NULL, 0, NULL);
	if (g_n != NDIRS || g_res.stopped || g_res.skipped) {
		printf("at rest               : FAIL -- %ld ids, stopped %d,"
		       " stayed out of %lu (expected %d, 0, 0)\n", g_n,
		       g_res.stopped, g_res.skipped, NDIRS);
		failed++;
	}

	dc_test_scan_dir_hook = NULL;
	dc_test_sweep_up_hook = NULL;
	g_quit = 1;
	sem_post(&g_go);
	rcu_thread_offline();
	pthread_join(t, NULL);
	rcu_thread_online();
	dc_destroy(g_dc);
	rcu_unregister_thread();

	if (g_errs && !must_fail) {
		printf("RESULT: FAIL (%d operations of the test failed)\n", g_errs);
		return 1;
	}
	if (must_fail) {
		printf("RESULT: %s (%s %s)\n", wanted ? "FAILS AS IT MUST" : "PASS",
		       must_fail, wanted ? "failed" : "passed, and must not");
		return wanted ? 0 : 1;
	}
	printf("RESULT: %s (%d of %d runs failed)\n", failed ? "FAIL" : "PASS",
	       failed, runs);
	return failed ? 1 : 0;
}
