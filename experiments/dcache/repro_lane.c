// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * repro_lane.c -- the lane of a super block, one interleaving at a time.
 *
 * The lane (dcache_sb_lane.h) is a lock that a rename takes only while
 * somebody needs the renames held still, and a flag that says so.  Whoever
 * raises the flag waits, for a grace period or, with -DDC_SB_LANE_COUNT, for
 * the moves that say they are in flight; after that every move is behind the
 * lock.  The cases are the same for both, but for when the flag comes down.  With -DDC_MOUNT_LANE the count of mountpoints is changed that way
 * (dcache_mount_lane.h), and with -DDC_SWEEP a sweep can ask for it
 * (DC_SWEEP_EXACT).
 *
 * Each case parks a thread where the engine calls a test hook, lets another
 * run, and says what has to be true then.  What the cases are after:
 *
 *   - a move with the lane down takes no lock, and one with it up takes it;
 *   - the lane is not up for all while a move that read it down is under way;
 *   - it comes down a grace period after the last who raised it, not before,
 *     or at once where it is raised by the count of moves in flight;
 *   - a move that finds a count on what it takes to another directory raises
 *     the lane itself, and waits like anybody for a move that is under way;
 *   - a count is never short for who reads it with no lock;
 *   - two such moves do not change counts at once;
 *   - a search for a mountpoint that meets such a move waits for it, and a
 *     removal of the directory it is about to land in does;
 *   - an exact sweep returns everything once whatever moves, goes again under
 *     the lock when a move went by or it had to stop, and holds the moves off
 *     for that pass; a sweep that asked for nothing is exact when the lane
 *     happened to be up and nothing moved.
 *
 * Usage: ./repro_lane [case]
 * With no argument every case runs, and the exit status is 0 if all hold.
 * With a case named only that one runs, and the status is 0 if it FAILED:
 * that is what the builds with a rule taken out are run for (make check-lane).
 *
 * Needs -DDC_MARK_GEN -DDC_SWEEP -DDC_MOUNT_LANE -DDC_TEST_HOOKS.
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
extern void (*dc_test_scan_move_hook)(int locked);
extern void (*dc_test_scan_dir_hook)(uint64_t dir_id);
extern void (*dc_test_mnt_locked_hook)(void);
extern void (*dc_test_mnt_frozen_hook)(uint64_t id);

#define WAIT_MS		150	/* how long "it has not come back" is watched */
#define NDIRS		4
#define SWEEP_CAP	256

static struct dcache *g_dc;
static int g_errs;			/* operations that failed */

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
static __thread int t_who = -1;		/* which helper; -1: the main thread */

/* Wait with nothing in hand: off line, or no grace period would end. */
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

/* The caller holds nothing: off line.  @on_line: it is in a sweep. */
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

static int h_done(int i)
{
	return h_done_how(i, 0);
}

/* ---- where a thread is parked ---- */

struct gate {
	int armed, who, offline;
	sem_t parked, release;
};
static struct gate g_at_look;	/* a move has looked at the lane */
static struct gate g_at_entry;	/* a move across directories has resolved its paths */
static struct gate g_at_commit;	/* ... holds its locks, and is about to commit */
static struct gate g_at_count;	/* a move is about to commit with a count */
static struct gate g_at_added;	/* ... has added it to g_added_id, no lock but the lane's */
static uint64_t g_added_id;

static void gate_park(struct gate *g)
{
	if (!g->armed || g->who != t_who)
		return;
	g->armed = 0;
	sem_post(&g->parked);
	if (g->offline)
		rcu_thread_offline();
	sem_wait(&g->release);
	if (g->offline)
		rcu_thread_online();
}

/*
 * @offline: the thread is parked as the kernel's would sleep with references
 * held, and grace periods end meanwhile.  Nothing it has in hand is freed by
 * the case.  Otherwise it is parked in its read-side section.
 */
static void gate_arm(struct gate *g, int who, int offline)
{
	g->who = who;
	g->offline = offline;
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

static int g_slow_seen[NHELPERS];	/* the last look of each helper's move */
static unsigned long g_looks_slow;

static void lane_move_hook(int slow)
{
	if (t_who >= 0)
		g_slow_seen[t_who] = slow;
	if (slow)
		__atomic_add_fetch(&g_looks_slow, 1, __ATOMIC_RELAXED);
	gate_park(&g_at_look);
}

static void scan_move_hook(int locked)
{
	gate_park(locked ? &g_at_commit : &g_at_entry);
}

static void mnt_locked_hook(void)
{
	gate_park(&g_at_count);
}

static void mnt_frozen_hook(uint64_t id)
{
	if (id == g_added_id)
		gate_park(&g_at_added);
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

static int mv_ret(const char *from, const char *to)
{
	struct dc_path a, b;

	return dc_rename(g_dc, P(&a, "%s", from), P(&b, "%s", to));
}

static void mv(const char *from, const char *to)
{
	must(mv_ret(from, to), "rename", from);
}

static void xchg(const char *a, const char *b)
{
	struct dc_path pa, pb;

	must(dc_rename_exchange(g_dc, P(&pa, "%s", a), P(&pb, "%s", b)),
	     "exchange", a);
}

static void mount(const char *path)
{
	struct dc_path p;

	must(dc_mount(g_dc, P(&p, "%s", path)), "mount", path);
}

static void umount(const char *path)
{
	struct dc_path p;

	must(dc_umount(g_dc, P(&p, "%s", path)), "umount", path);
}

static long count(const char *path)
{
	struct dc_path p;

	return dc_mount_count(g_dc, P(&p, "%s", path));
}

static char *S(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *S(const char *fmt, ...)
{
	static __thread char buf[4][DC_NAME_MAX * 8];
	static __thread int k;
	char *s = buf[k++ & 3];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(s, sizeof(buf[0]), fmt, ap);
	va_end(ap);
	return s;
}

static struct dc_sb_lane_stats lane(void)
{
	struct dc_sb_lane_stats st;

	dc_sb_lane_stats(g_dc, &st);
	return st;
}

/* Every callback has run, and what those queued: the lane is down. */
static int lane_down(void)
{
	int i;

	for (i = 0; i < 20; i++) {
		rcu_quiescent_state();
		synchronize_rcu();
		rcu_barrier();
		if (i >= 2 && !lane().up)
			return 1;
	}
	return 0;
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

static void want(struct verdict *v, const char *path, long n)
{
	long got = count(path);

	if (got != n)
		fail(v, "%s counts %ld, %ld expected", path, got, n);
}

/* Counted again from the mountpoints, every count is right. */
static void sound(struct verdict *v)
{
	long bad = dc_mount_check(g_dc, NULL);

	if (bad) {
		fail(v, "%ld counts are not what is below them", bad);
		(void) dc_mount_check(g_dc, stderr);
	}
}

/*
 * The tree:
 *
 *   /a/x/k/h   /a/y/j   /a/f1   /b   /p/q   /p/f2   /z
 *   /r/d0 .. d3, read by a sweep as EARLY, MID, NEXT, LATE
 *   /r/EARLY/x   /r/MID/y   /r/LATE/g/h   /o/w
 *
 * h, f1, f2, x, y, w and g's h are files; h is where the cases mount.
 */
enum {
	A = 10, X, Y, B, PP, Q, Z, K = 100, H, J, F1, F2, F3,
	R = 200, O, G = 300, GH, FX, FY, FW, D0 = 1000,
};

static char EARLY[16], MID[16], NEXT[16], LATE[16];
static uint64_t early_id, mid_id, late_id;
static struct dc_path g_root;

/* A sweep, and what its hooks do on the way. */
static uint64_t g_ids[SWEEP_CAP];
static long g_n;
static struct dc_sweep_res g_res;
static uint64_t g_order[NDIRS];
static int g_norder, g_probe;
static uint64_t g_dir_at;
static void (*g_dir_step[2])(void);	/* at the first time there, and the next */
static int g_dir_times;

static void dir_hook(uint64_t id)
{
	void (*step)(void);

	if (g_probe) {
		if (id >= D0 && id < D0 + NDIRS && g_norder < NDIRS)
			g_order[g_norder++] = id;
		return;
	}
	if (id != g_dir_at || g_dir_times >= 2)
		return;
	step = g_dir_step[g_dir_times++];
	if (step)
		step();
}

static void sweep(unsigned int how, uint64_t dir_at, void (*first)(void),
		  void (*second)(void))
{
	g_dir_at = dir_at;
	g_dir_step[0] = first;
	g_dir_step[1] = second;
	g_dir_times = 0;
	g_n = dc_sweep(g_dc, &g_root, g_ids, SWEEP_CAP, how, &g_res);
	g_dir_at = 0;
}

static int times(uint64_t id)
{
	int t = 0;
	long i;

	for (i = 0; i < g_n; i++)
		t += g_ids[i] == id;
	return t;
}

/* Everything below /r, once each, and nothing else. */
static void whole(struct verdict *v)
{
	static const struct { uint64_t id; const char *name; } all[] = {
		{ G, "g" }, { GH, "g/h" }, { FX, "x" }, { FY, "y" },
		{ D0, "d0" }, { D0 + 1, "d1" }, { D0 + 2, "d2" }, { D0 + 3, "d3" },
	};
	unsigned int i;

	if (g_n < 0) {
		fail(v, "the sweep returned %ld", g_n);
		return;
	}
	for (i = 0; i < sizeof(all) / sizeof(all[0]); i++)
		if (times(all[i].id) != 1)
			fail(v, "%s is reported %d times", all[i].name,
			     times(all[i].id));
	if (g_n != (long) (sizeof(all) / sizeof(all[0])))
		fail(v, "%ld objects reported, %zu below the root", g_n,
		     sizeof(all) / sizeof(all[0]));
}

static void tree(void)
{
	int i;

	g_dc = dc_create(1024);
	mkdir_(A, "/a");
	mkdir_(X, "/a/x");
	mkdir_(Y, "/a/y");
	mkdir_(B, "/b");
	mkdir_(PP, "/p");
	mkdir_(Q, "/p/q");
	mkdir_(Z, "/z");
	mkdir_(K, "/a/x/k");
	mkfile(H, "/a/x/k/h");
	mkdir_(J, "/a/y/j");
	mkfile(F1, "/a/f1");
	mkfile(F2, "/p/f2");
	mkdir_(R, "/r");
	mkdir_(O, "/o");
	mkfile(FW, "/o/w");
	for (i = 0; i < NDIRS; i++)
		mkdir_(D0 + i, S("/r/d%d", i));

	/* The order in which a sweep reads the directories of /r. */
	P(&g_root, "/r");
	g_norder = 0;
	g_probe = 1;
	g_n = dc_sweep(g_dc, &g_root, g_ids, SWEEP_CAP, 0, &g_res);
	g_probe = 0;
	if (g_norder != NDIRS) {
		fprintf(stderr, "the probe read %d directories\n", g_norder);
		exit(2);
	}
	snprintf(EARLY, sizeof(EARLY), "d%d", (int) (g_order[0] - D0));
	snprintf(MID, sizeof(MID), "d%d", (int) (g_order[1] - D0));
	snprintf(NEXT, sizeof(NEXT), "d%d", (int) (g_order[2] - D0));
	snprintf(LATE, sizeof(LATE), "d%d", (int) (g_order[3] - D0));
	early_id = g_order[0];
	mid_id = g_order[1];
	late_id = g_order[3];
	(void) early_id;
	(void) late_id;

	mkfile(FX, S("/r/%s/x", EARLY));
	mkfile(FY, S("/r/%s/y", MID));
	mkdir_(G, S("/r/%s/g", LATE));
	mkfile(GH, S("/r/%s/g/h", LATE));
	(void) lane_down();
}

/* ---- what the helpers do ---- */

static int g_ret[NHELPERS];
static long g_find_ret;
static uint64_t g_find_id;

static void step_mv_f1(void)
{
	g_ret[t_who] = mv_ret("/a/f1", "/b/f1");
}

static void step_mv_k_b(void)
{
	g_ret[t_who] = mv_ret("/a/x/k", "/b/k");
}

static void step_mv_k_q(void)
{
	g_ret[t_who] = mv_ret("/a/x/k", "/p/q/k");
}

static void step_mv_p_z(void)
{
	g_ret[t_who] = mv_ret("/p", "/z/p");
}

static void step_mv_a_z(void)
{
	g_ret[t_who] = mv_ret("/a", "/z/a");
}

static void step_mount_h(void)
{
	struct dc_path p;

	g_ret[t_who] = dc_mount(g_dc, P(&p, "/a/x/k/h"));
}

static void step_find_b(void)
{
	struct dc_path p;

	g_find_id = 0;
	g_find_ret = dc_mount_find(g_dc, P(&p, "/b"), &g_find_id);
}

static void step_rm_q(void)
{
	struct dc_path p;

	g_ret[t_who] = dc_unlink(g_dc, P(&p, "/p/q"));
}

/* g, which the sweep has not come to, goes where it has been. */
static void step_g_behind(void)
{
	g_ret[t_who] = mv_ret(S("/r/%s/g", LATE), S("/r/%s/g", EARLY));
}

static void step_g_back(void)
{
	g_ret[t_who] = mv_ret(S("/r/%s/g", EARLY), S("/r/%s/g", LATE));
}

/* g is renamed where it is, with the sweep in it. */
static void step_g_renamed(void)
{
	g_ret[t_who] = mv_ret(S("/r/%s/g", LATE), S("/r/%s/g2", LATE));
}

/* ---- the lane itself ---- */

static void four_moves(void)
{
	mv("/a/f1", "/a/f1b");		/* within a directory */
	mv("/a/f1b", "/b/f1");		/* to another */
	mv("/a/y/j", "/z/j");		/* a directory */
	xchg("/a/y", "/p/q");		/* two directories */
}

static void case_down_takes_nothing(struct verdict *v)
{
	struct dc_sb_lane_stats s0 = lane(), s1;

	g_looks_slow = 0;
	four_moves();
	s1 = lane();
	if (s1.slow != s0.slow || g_looks_slow)
		fail(v, "%lu attempts of moves took the lock with the lane down",
		     s1.slow - s0.slow);
	if (s1.raises != s0.raises)
		fail(v, "moves with nothing mounted raised the lane %lu times",
		     s1.raises - s0.raises);
}

static void case_up_takes_lock(struct verdict *v)
{
	struct dc_sb_lane_stats s0, s1;

	dc_sb_lane_raise(g_dc);
	s0 = lane();
	four_moves();
	s1 = lane();
	dc_sb_lane_lower(g_dc);
	if (s1.slow - s0.slow < 4)
		fail(v, "%lu of 4 moves took the lock with the lane up",
		     s1.slow - s0.slow);
	if (!s0.up)
		fail(v, "the lane is not up for who raised it");
}

/*
 * A move has read the lane down and is about to go on.  A mount raises the
 * lane: it is not through until that move is.
 */
static void case_raise_waits_for_move(struct verdict *v)
{
	gate_arm(&g_at_look, 0, 0);
	h_start(0, step_mv_f1);
	gate_wait(&g_at_look);
	if (g_slow_seen[0])
		fail(v, "the move took the lock with the lane down");
	h_start(1, step_mount_h);
	if (h_done(1))
		fail(v, "the mount went through with a move under way that had read the lane down");
	if (count("/a"))
		fail(v, "a count changed with that move under way");
	gate_release(&g_at_look);
	h_join(0);
	h_join(1);
	if (g_ret[0] || g_ret[1])
		fail(v, "the rename returned %d, the mount %d", g_ret[0], g_ret[1]);
	want(v, "/", 1);
	want(v, "/a/x/k", 1);
	sound(v);
}

/* With the lane up, a move waits for whoever holds the lock. */
static void case_late_move_takes_lock(struct verdict *v)
{
	dc_sb_lane_raise(g_dc);
	dc_test_sb_lane_lock(g_dc);
	g_slow_seen[0] = 0;
	h_start(0, step_mv_f1);
	if (h_done(0))
		fail(v, "a move went through with the lane up and its lock held");
	dc_test_sb_lane_unlock(g_dc);
	h_join(0);
	if (!g_slow_seen[0])
		fail(v, "the move did not take the lock");
	if (g_ret[0])
		fail(v, "the rename returned %d", g_ret[0]);
	dc_sb_lane_lower(g_dc);
}

/*
 * When it comes down.  Raised by a grace period: a grace period after the
 * last let go, so that two who raise it one after the other wait once.
 * Raised by the count of moves in flight: at once, and each waits, for no
 * more than those moves.
 */
static void case_comes_down(struct verdict *v)
{
	struct dc_sb_lane_stats s0 = lane(), s1, s2, s3;
	int by_gp = !strcmp(dc_sb_lane_arm(), "gp");

	mount("/a/x/k/h");
	s1 = lane();
	if (by_gp && !s1.up)
		fail(v, "the lane is down as soon as the mount is over");
	if (!by_gp && s1.up)
		fail(v, "the lane is up still with the mount over");
	mount("/a/f1");
	s2 = lane();
	if (s2.raises - s0.raises != 2 ||
	    s2.waited - s0.waited != (by_gp ? 1UL : 2UL))
		fail(v, "%lu waits for %lu raises, %d for 2 expected",
		     s2.waited - s0.waited, s2.raises - s0.raises, by_gp ? 1 : 2);
	if (!lane_down())
		fail(v, "the lane stays up with nobody holding it");
	mount("/p/f2");
	s3 = lane();
	if (s3.waited - s2.waited != 1)
		fail(v, "a mount did not wait though the lane had come down");
	sound(v);
}

/* ---- the count on the lane ---- */

static void case_mount_counts(struct verdict *v)
{
	mount("/a/x/k/h");
	want(v, "/", 1);
	want(v, "/a", 1);
	want(v, "/a/x", 1);
	want(v, "/a/x/k", 1);
	want(v, "/a/x/k/h", 1);
	want(v, "/a/y", 0);
	want(v, "/b", 0);
	sound(v);
	umount("/a/x/k/h");
	want(v, "/", 0);
	want(v, "/a/x/k", 0);
	sound(v);
}

/* A move that takes a count to another directory raises the lane for it. */
static void case_carrier(struct verdict *v)
{
	struct dc_sb_lane_stats s0, s1, s2;

	mount("/a/x/k/h");
	(void) lane_down();
	s0 = lane();
	mv("/a/x/k", "/b/k");
	s1 = lane();
	want(v, "/", 1);
	want(v, "/b", 1);
	want(v, "/b/k", 1);
	want(v, "/b/k/h", 1);
	want(v, "/a", 0);
	want(v, "/a/x", 0);
	sound(v);
	if (s1.restarts - s0.restarts != 1 || s1.raises - s0.raises < 1)
		fail(v, "the move began again %lu times and raised the lane %lu times",
		     s1.restarts - s0.restarts, s1.raises - s0.raises);
	mv("/b/k", "/b/k2");		/* where it is: nothing to take along */
	s2 = lane();
	if (s2.restarts != s1.restarts)
		fail(v, "a rename within a directory began again for a count");
	want(v, "/b", 1);
	sound(v);
}

static void case_carrier_exchange(struct verdict *v)
{
	mount("/a/x/k/h");
	xchg("/a/x", "/p/q");		/* /p/q is what had the mountpoint */
	want(v, "/", 1);
	want(v, "/p", 1);
	want(v, "/p/q", 1);
	want(v, "/p/q/k/h", 1);
	want(v, "/a", 0);
	want(v, "/a/x", 0);
	sound(v);
}

/*
 * The kernel's rename gets ready, sleeps, and commits.  A mount lands below
 * what it moves in between: the rename finds the count when it commits, and
 * takes it along.
 */
static void case_count_lands_before_commit(struct verdict *v)
{
	struct dc_sb_lane_stats s0 = lane(), s1;

	gate_arm(&g_at_entry, 0, 1);
	h_start(0, step_mv_k_b);
	gate_wait(&g_at_entry);
	mount("/a/x/k/h");
	gate_release(&g_at_entry);
	h_join(0);
	s1 = lane();
	if (g_ret[0])
		fail(v, "the rename returned %d", g_ret[0]);
	want(v, "/", 1);
	want(v, "/b", 1);
	want(v, "/b/k", 1);
	want(v, "/a", 0);
	sound(v);
	if (s1.restarts - s0.restarts != 1)
		fail(v, "the rename began again %lu times, 1 expected",
		     s1.restarts - s0.restarts);
}

/*
 * A move of /p read the lane down and no count on /p, and holds its locks.
 * Another is to take a count into /p/q.  It does not go on with /p on the
 * move: here the check for a cycle keeps it out, which the kernel has
 * s_vfs_rename_mutex for.  Then it finds its count, raises the lane and begins
 * again, and /p/q is not where its path says.
 */
static void case_carrier_into_moving(struct verdict *v)
{
	mount("/a/x/k/h");
	(void) lane_down();
	gate_arm(&g_at_commit, 0, 0);
	h_start(0, step_mv_p_z);
	gate_wait(&g_at_commit);
	h_start(1, step_mv_k_q);
	if (h_done(1))
		fail(v, "a move took a count along with another under way that had read the lane down");
	gate_release(&g_at_commit);
	h_join(0);
	h_join(1);
	if (g_ret[0])
		fail(v, "the move of /p returned %d", g_ret[0]);
	if (g_ret[1] != -ENOENT)
		fail(v, "the move into /p/q, which had gone, returned %d", g_ret[1]);
	sound(v);
	want(v, "/z", count("/z/p"));
}

/*
 * Two moves that each take a count along.  The first has added its count
 * above where it goes and is about to commit; the second changes the counts
 * above where the first still is.  With the lane raised by each, the second
 * waits for the lock that the first holds.
 */
static void case_two_carriers(struct verdict *v)
{
	mount("/a/x/k/h");
	(void) lane_down();
	gate_arm(&g_at_count, 0, 0);
	h_start(0, step_mv_a_z);
	gate_wait(&g_at_count);
	h_start(1, step_mv_k_q);
	if (h_done(1))
		fail(v, "two moves changed counts at once (the second returned %d)",
		     g_ret[1]);
	gate_release(&g_at_count);
	h_join(0);
	h_join(1);
	if (g_ret[0])
		fail(v, "the move of /a returned %d", g_ret[0]);
	if (g_ret[1] != -ENOENT)
		fail(v, "the move out of /a/x, which had gone, returned %d", g_ret[1]);
	want(v, "/z", 1);
	want(v, "/z/a/x/k", 1);
	want(v, "/p", 0);
	sound(v);
}

/* Rule 3: never short, where it is and where it goes. */
static void case_reader_never_short(struct verdict *v)
{
	mount("/a/x/k/h");
	(void) lane_down();
	gate_arm(&g_at_count, 0, 0);
	h_start(0, step_mv_k_b);
	gate_wait(&g_at_count);
	if (count("/a") < 1 || count("/a/x") < 1)
		fail(v, "a count is short above the mountpoint, which has not moved yet");
	if (count("/b") < 1)
		fail(v, "the directory it is about to land in does not count it");
	gate_release(&g_at_count);
	h_join(0);
	want(v, "/a", 0);
	want(v, "/b", 1);
	sound(v);
}

/*
 * A search can only be put off by a move that holds the lock: one that takes
 * a count along.  Past its looks under RCU it waits for that lock.
 */
static void case_find_waits_for_move(struct verdict *v)
{
	struct dc_sb_lane_stats s0, s1;

	mount("/a/x/k/h");
	(void) lane_down();
	s0 = lane();
	gate_arm(&g_at_count, 0, 0);
	h_start(0, step_mv_k_b);
	gate_wait(&g_at_count);
	h_start(1, step_find_b);	/* /b counts one, and has nothing in it */
	if (h_done(1))
		fail(v, "the search returned %ld with the move it met not done",
		     g_find_ret);
	gate_release(&g_at_count);
	h_join(0);
	h_join(1);
	s1 = lane();
	if (g_find_ret != 1 || g_find_id != H)
		fail(v, "the search returned %ld, object %llu", g_find_ret,
		     (unsigned long long) g_find_id);
	if (s1.finds_locked - s0.finds_locked != 1)
		fail(v, "%lu searches went under the lock, 1 expected",
		     s1.finds_locked - s0.finds_locked);
}

/*
 * Rule 4.  The move has added its count to /p/q, which is empty, and holds
 * the lock of the lane and nothing else.
 */
static void case_removal_waits(struct verdict *v)
{
	mount("/a/x/k/h");
	(void) lane_down();
	g_added_id = Q;
	gate_arm(&g_at_added, 0, 0);
	h_start(0, step_mv_k_q);
	gate_wait(&g_at_added);
	h_start(1, step_rm_q);
	if (h_done(1))
		fail(v, "an empty directory that counts what is about to land in it was removed (%d)",
		     g_ret[1]);
	gate_release(&g_at_added);
	h_join(0);
	h_join(1);
	g_added_id = 0;
	if (g_ret[0])
		fail(v, "the rename returned %d", g_ret[0]);
	if (!g_ret[1])
		fail(v, "a directory was removed with something in it");
	want(v, "/p/q", 1);
	sound(v);
}

/* ---- the sweep on the lane ---- */

static void do_g_behind(void)
{
	h_start(0, step_g_behind);
	h_join_how(0, 1);
}

static void do_g_renamed(void)
{
	h_start(0, step_g_renamed);
	h_join_how(0, 1);
}

static int g_blocked;

/* In the pass under the lock: a move does not get through. */
static void do_g_back_blocked(void)
{
	h_start(1, step_g_back);
	g_blocked = !h_done_how(1, 1);
}

static void case_exact_at_rest(struct verdict *v)
{
	sweep(DC_SWEEP_EXACT, 0, NULL, NULL);
	whole(v);
	if (!g_res.exact || g_res.passes != 1)
		fail(v, "exact %d in %d passes, with nothing moving", g_res.exact,
		     g_res.passes);
}

/* What the sweep with no lock leaves out, and says nothing of. */
static void case_plain_moved_behind(struct verdict *v)
{
	sweep(0, mid_id, do_g_behind, NULL);
	if (g_n < 0)
		fail(v, "the sweep returned %ld", g_n);
	else if (times(G) || times(GH))
		fail(v, "g is reported: the case did not take it behind the sweep");
	if (g_res.exact)
		fail(v, "a sweep that a move went behind says it is exact");
}

static void case_exact_moved_behind(struct verdict *v)
{
	sweep(DC_SWEEP_EXACT, mid_id, do_g_behind, NULL);
	whole(v);
	if (!g_res.exact)
		fail(v, "the sweep does not say it is exact");
	if (g_res.passes != 2)
		fail(v, "%d passes with a move made during the first", g_res.passes);
}

/* The first pass stops where it is renamed under it; the second does not. */
static void case_exact_stopped_then_whole(struct verdict *v)
{
	sweep(DC_SWEEP_EXACT, G, do_g_renamed, NULL);
	whole(v);
	if (!g_res.exact || g_res.stopped || g_res.passes != 2)
		fail(v, "exact %d, stopped %d, %d passes", g_res.exact,
		     g_res.stopped, g_res.passes);
}

static void case_exact_holds_moves(struct verdict *v)
{
	g_blocked = -1;
	sweep(DC_SWEEP_EXACT, mid_id, do_g_behind, do_g_back_blocked);
	h_join(1);
	whole(v);
	if (g_blocked < 0)
		fail(v, "the sweep made one pass: nothing was tried under the lock");
	else if (!g_blocked)
		fail(v, "a move went through during the pass under the lock");
	if (g_ret[1])
		fail(v, "the move that waited returned %d", g_ret[1]);
}

/* A sweep that asks for nothing, with the lane up or not. */
static void case_exact_for_free(struct verdict *v)
{
	sweep(0, 0, NULL, NULL);
	if (g_res.exact)
		fail(v, "a sweep with the lane down says it is exact");
	dc_sb_lane_raise(g_dc);
	sweep(0, 0, NULL, NULL);
	whole(v);
	if (!g_res.exact)
		fail(v, "a sweep with the lane up and nothing moving is not exact");
	sweep(0, mid_id, do_g_behind, NULL);
	if (g_res.exact || g_res.passes != 1)
		fail(v, "exact %d in %d passes, with a move behind it and nothing asked",
		     g_res.exact, g_res.passes);
	dc_sb_lane_lower(g_dc);
}

/* ---- */

static const struct {
	const char *name;
	void (*fn)(struct verdict *v);
} cases[] = {
	{ "down-takes-nothing",		case_down_takes_nothing },
	{ "up-takes-lock",		case_up_takes_lock },
	{ "raise-waits-for-move",	case_raise_waits_for_move },
	{ "late-move-takes-lock",	case_late_move_takes_lock },
	{ "comes-down",			case_comes_down },
	{ "mount-counts",		case_mount_counts },
	{ "carrier",			case_carrier },
	{ "carrier-exchange",		case_carrier_exchange },
	{ "count-lands-before-commit",	case_count_lands_before_commit },
	{ "carrier-into-moving",	case_carrier_into_moving },
	{ "two-carriers",		case_two_carriers },
	{ "reader-never-short",		case_reader_never_short },
	{ "find-waits-for-move",	case_find_waits_for_move },
	{ "removal-waits",		case_removal_waits },
	{ "exact-at-rest",		case_exact_at_rest },
	{ "plain-moved-behind",		case_plain_moved_behind },
	{ "exact-moved-behind",		case_exact_moved_behind },
	{ "exact-stopped-then-whole",	case_exact_stopped_then_whole },
	{ "exact-holds-moves",		case_exact_holds_moves },
	{ "exact-for-free",		case_exact_for_free },
};
#define NCASES	(sizeof(cases) / sizeof(cases[0]))

static void gate_init(struct gate *g)
{
	sem_init(&g->parked, 0, 0);
	sem_init(&g->release, 0, 0);
}

int main(int argc, char **argv)
{
	const char *only = argc > 1 ? argv[1] : NULL;
	unsigned int i, ran = 0, failed = 0;

	if (strcmp(dc_mount_arm(), "lane")) {
		fprintf(stderr, "repro_lane: built for the %s arm of the count\n",
			dc_mount_arm());
		return 2;
	}
	dc_register_thread();
	gate_init(&g_at_look);
	gate_init(&g_at_entry);
	gate_init(&g_at_commit);
	gate_init(&g_at_count);
	gate_init(&g_at_added);
	for (i = 0; i < NHELPERS; i++) {
		g_h[i].id = (int) i;
		sem_init(&g_h[i].go, 0, 0);
		sem_init(&g_h[i].done, 0, 0);
		pthread_create(&g_h[i].th, NULL, helper, &g_h[i]);
	}
	dc_test_scan_dir_hook = dir_hook;

	printf("repro_lane: %s, the %s arm of the count, the lane raised by %s\n",
	       dc_engine_name(), dc_mount_arm(),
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
		dc_test_scan_move_hook = NULL;
		dc_test_mnt_locked_hook = NULL;
		dc_test_mnt_frozen_hook = NULL;
		tree();
		dc_test_lane_move_hook = lane_move_hook;
		dc_test_scan_move_hook = scan_move_hook;
		dc_test_mnt_locked_hook = mnt_locked_hook;
		dc_test_mnt_frozen_hook = mnt_frozen_hook;
		errs = g_errs;
		cases[i].fn(&v);
		if (g_errs != errs)
			fail(&v, "%d operations of the case failed", g_errs - errs);
		if (errs)
			fail(&v, "%d operations failed building the tree", errs);
		dc_test_lane_move_hook = NULL;
		dc_test_scan_move_hook = NULL;
		dc_test_mnt_locked_hook = NULL;
		dc_test_mnt_frozen_hook = NULL;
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
	if (only) {
		if (!ran) {
			fprintf(stderr, "repro_lane: no case named %s\n", only);
			return 2;
		}
		return failed ? 0 : 1;
	}
	printf("repro_lane: %u of %u cases failed\n", failed, ran);
	return failed != 0;
}
