// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * dcache_sb_lane.h -- the lane of a super block.
 *
 * -DDC_SB_LANE: a lock that a move takes only while somebody needs the moves
 * of this super block held still, and a flag that says so.  A struct dcache is
 * one super block, and has one of each.
 *
 * A move, which is a rename or an exchange, reads the flag once in each of its
 * attempts, ahead of its locks.  Down: it takes nothing and writes nothing
 * that another move reads.  Up: it takes the lock and commits under it.
 *
 * Who needs the moves held still raises the flag and waits for a grace period
 * (sb_lane_raise()).  A move reads the flag and commits in one read-side
 * section, so when that wait is over every move that read the flag down has
 * committed, and every other takes the lock.  From then on, and until it lets
 * go (sb_lane_lower()), whoever raised it has no move under way while it holds
 * the lock, and can tell from the sequence of the lock whether one was made.
 *
 * The flag comes down a grace period after the last who raised it let go, so
 * those who follow one another closely wait once between them.
 *
 * This is the kernel's struct rcu_sync (kernel/rcu/sync.c), state for state,
 * with a lock and a sequence next to it: there the lock is a seqlock of the
 * super block, which a move takes in the section that its d_lock's make.  The
 * wait is what tells this from the hold-off of the lookup (walk_hold_raise()),
 * which is a request: a commit that had read that count as zero still lands.
 *
 * A thread that raises the flag passes through a quiescent state: it holds
 * nothing that RCU protects across sb_lane_raise().  Nobody waits for a grace
 * period with the lock held, since a move waits for the lock on line.
 *
 * -DDC_SB_LANE_COUNT is the other arm: the same flag, the same lock, and no
 * grace period.  A move says that it is in flight, in a counter of its own,
 * before it reads the flag, and takes that back when it has committed.  Who
 * raises the flag then reads every such counter until each has been zero: a
 * move that read the flag down had its counter up by then, and the others
 * read the flag up.  The order is what counts, on both sides: write, then
 * read, with a full barrier between.  It is what mnt_want_write() and
 * mnt_hold_writers() do for a mount, and in the kernel the counter is one to
 * a CPU, held up for the section that the move's d_lock's make.
 *
 * So the flag goes up where one cannot sleep, the wait is for the moves in
 * flight and no more, and it comes down when the last who raised it lets go.
 * A thread does not pass through a quiescent state here.  What it costs is on
 * the other side: a move writes its counter twice, and raising reads one
 * counter a CPU (DC_LANE_SCAN_MIN, for a figure that a kernel would have).
 *
 * -DDC_WALK_HOLD, on the count arm: the hold of every move, for a walk
 * towards the root that renames keep getting in the way of, or that cannot
 * keep track of what it went through (dc_dentry_path()).  One flag and one
 * lock for every super block, beside the lane of each; and the counters of
 * moves in flight are one set for all of them, so that whoever raises either
 * flag waits for every move in flight, whatever its super block.
 *
 * A move is counted for as long as it moves.  It takes its counter back only
 * while it waits for a lock, which whoever raised a flag may hold while it
 * reads the counters; once it has the lock it counts itself again and reads
 * both flags again.  The lock of every move comes before the lock of a super
 * block: a move that holds the second and finds the first raised lets go of
 * the second before it waits.
 */
#ifndef DCACHE_SB_LANE_H
#define DCACHE_SB_LANE_H

enum {
	SBL_IDLE = 0,	/* down */
	SBL_ENTER,	/* raised, and the grace period is not over */
	SBL_PASSED,	/* raised, and every move takes the lock */
	SBL_EXIT,	/* let go: it comes down a grace period on */
	SBL_REPLAY,	/* raised and let go again meanwhile: one more */
};

/* A move in flight, to a thread: the kernel has one to a CPU. */
struct sb_lane_slot {
	unsigned long in_flight;
} __attribute__((aligned(128)));
#ifndef DC_LANE_SLOTS
#define DC_LANE_SLOTS	512
#endif
/* Counters that raising reads at the least, whoever has moved. */
#ifndef DC_LANE_SCAN_MIN
#define DC_LANE_SCAN_MIN	0
#endif

struct sb_lane {
	/* What a move reads, on a line that nothing else is written on. */
	int state __attribute__((aligned(64)));
	/* The lock, and its sequence: odd while a move holds it. */
	pthread_mutex_t lock __attribute__((aligned(64)));
	unsigned long seq;
	unsigned long slow;		/* attempts of moves that took it */
	/* The state, and who holds it up. */
	pthread_mutex_t st_lock __attribute__((aligned(64)));
	pthread_cond_t st_cond;
	int count;
	struct rcu_head cb;
	unsigned long raises;		/* sb_lane_raise() */
	unsigned long waited;		/* of those, for the moves in flight */
#ifdef DC_SB_LANE_COUNT
	struct sb_lane_slot *slots;
#endif
};

/* What sb_lane_stats() hands out, with what the engine counts beside it. */
struct sb_lane_counts {
	unsigned long restarts;		/* moves that raised it and began again */
	unsigned long sweeps_locked;	/* sweeps that went again under the lock */
	unsigned long finds_locked;	/* searches for a mountpoint that did */
};

#ifdef DC_WALK_HOLD
#ifndef DC_SB_LANE_COUNT
#error "-DDC_WALK_HOLD is on the count arm: add -DDC_SB_LANE_COUNT"
#endif
/* The hold of every move: one for all the super blocks. */
struct sb_lane_all {
	int up __attribute__((aligned(64)));	/* what every move reads */
	pthread_mutex_t lock __attribute__((aligned(64)));
	unsigned long holds;			/* sb_lane_hold_all() */
	unsigned long slow;			/* attempts of moves that took it */
};
static struct sb_lane_all sb_lane_all = { .lock = PTHREAD_MUTEX_INITIALIZER };
/* The counters of moves in flight, of every super block. */
static struct sb_lane_slot sb_lane_all_slots[DC_LANE_SLOTS];

static inline int sb_lane_all_up(void)
{
#ifdef DC_TEST_WALK_HOLD_MOVE_BLIND
	return 0;		/* mutation arm: a move that does not look */
#else
	return caa_unlikely(uatomic_load(&sb_lane_all.up, CMM_RELAXED));
#endif
}
#endif

static inline int sb_lane_state(const struct sb_lane *l)
{
	return uatomic_load(&l->state, CMM_RELAXED);
}

/* Does a move take the lock?  In the read-side section of its commit. */
static inline int sb_lane_up(const struct sb_lane *l)
{
#if defined(DC_TEST_LANE_MOVE_BLIND)
	(void) l;
	return 0;		/* mutation arm: a move that does not look */
#elif defined(DC_SB_LANE_ALWAYS)
	(void) l;
	return 1;		/* a lock that every move takes, to compare with */
#else
	return caa_unlikely(sb_lane_state(l) != SBL_IDLE);
#endif
}

/*
 * Is it up for every move?  Read at both ends of one read-side section, and
 * yes at both: every move committed in between took the lock.  It cannot come
 * down and be up for all again without a grace period of its own.
 */
static inline int sb_lane_passed(const struct sb_lane *l)
{
#ifdef DC_SB_LANE_ALWAYS
	(void) l;
	return 1;
#else
	return sb_lane_state(l) >= SBL_PASSED;
#endif
}

#ifdef DC_SB_LANE_COUNT
#ifdef DC_TEST_HOOKS
extern void (*dc_test_lane_move_hook)(int slow);
#endif
static __thread int sb_lane_tid = -1;
static int sb_lane_ntids;

static inline struct sb_lane_slot *sb_lane_my_slot(struct sb_lane *l)
{
	int id = sb_lane_tid;

	if (caa_unlikely(id < 0)) {
		id = uatomic_add_return(&sb_lane_ntids, 1) - 1;
		if (id >= DC_LANE_SLOTS)
			abort();
		sb_lane_tid = id;
	}
	return &l->slots[id];
}

/*
 * The flag is up.  When this returns, every move that read it down has
 * committed.  A thread that takes a counter after the barrier reads the flag
 * after it too.
 */
static void sb_lane_scan_slots(struct sb_lane_slot *slots)
{
	int i, n;

	cmm_smp_mb();			/* the flag, before the counters */
	n = uatomic_load(&sb_lane_ntids, CMM_RELAXED);
	if (n < DC_LANE_SCAN_MIN)
		n = DC_LANE_SCAN_MIN;
	if (n > DC_LANE_SLOTS)
		n = DC_LANE_SLOTS;
	for (i = 0; i < n; i++)
		while (uatomic_load(&slots[i].in_flight, CMM_RELAXED))
			caa_cpu_relax();
}

static void sb_lane_scan(struct sb_lane *l)
{
	sb_lane_scan_slots(l->slots);
}

/* Returns with every move of this super block behind the lock. */
static void sb_lane_raise(struct sb_lane *l)
{
	int st;

	pthread_mutex_lock(&l->st_lock);
	st = l->state;
	if (st == SBL_IDLE)
		uatomic_store(&l->state, SBL_ENTER, CMM_RELAXED);
	if (st < SBL_PASSED)
		l->waited++;
	l->count++;
	l->raises++;
	pthread_mutex_unlock(&l->st_lock);
	if (st >= SBL_PASSED)
		return;		/* up since somebody's wait was over */
#ifndef DC_TEST_LANE_NO_GP		/* mutation arm: up, and no wait */
	sb_lane_scan(l);
#endif
	pthread_mutex_lock(&l->st_lock);
	if (l->state == SBL_ENTER)
		uatomic_store(&l->state, SBL_PASSED, CMM_RELAXED);
	pthread_mutex_unlock(&l->st_lock);
}

/*
 * Down at once, if nobody else holds it up.  The sequence changes with it: a
 * pass that began with the lane up for all and ends with it up for all again
 * may have had it down in between, and moves made then took no lock.
 */
static void sb_lane_lower(struct sb_lane *l)
{
	pthread_mutex_lock(&l->st_lock);
	if (!--l->count) {
		uatomic_add(&l->seq, 2);
		uatomic_store(&l->state, SBL_IDLE, CMM_RELAXED);
	}
	pthread_mutex_unlock(&l->st_lock);
}

#else /* the flag raised by a grace period */
static void sb_lane_cb(struct rcu_head *rh);

/* A grace period after the flag went up, or after the last let go. */
static void sb_lane_gp_done(struct sb_lane *l)
{
	pthread_mutex_lock(&l->st_lock);
	if (l->count) {
		uatomic_store(&l->state, SBL_PASSED, CMM_RELAXED);
		pthread_cond_broadcast(&l->st_cond);
	} else if (l->state == SBL_REPLAY) {
		uatomic_store(&l->state, SBL_EXIT, CMM_RELAXED);
		call_rcu(&l->cb, sb_lane_cb);
	} else {
		uatomic_store(&l->state, SBL_IDLE, CMM_RELAXED);
	}
	pthread_mutex_unlock(&l->st_lock);
}

static void sb_lane_cb(struct rcu_head *rh)
{
	sb_lane_gp_done(caa_container_of(rh, struct sb_lane, cb));
}

/* Returns with every move of this super block behind the lock. */
static void sb_lane_raise(struct sb_lane *l)
{
	unsigned long was_online;
	int st;

	pthread_mutex_lock(&l->st_lock);
	st = l->state;
	if (st == SBL_IDLE) {
		uatomic_store(&l->state, SBL_ENTER, CMM_RELAXED);
		l->waited++;
	}
	l->count++;
	l->raises++;
	pthread_mutex_unlock(&l->st_lock);
	if (st == SBL_IDLE) {
#ifndef DC_TEST_LANE_NO_GP		/* mutation arm: up, and no wait */
		synchronize_rcu();
#endif
		sb_lane_gp_done(l);
		return;
	}
	if (st >= SBL_PASSED)
		return;
	/* Another is waiting for the grace period: for that one, off line. */
	was_online = rcu_read_ongoing();
	if (was_online)
		rcu_thread_offline();
	pthread_mutex_lock(&l->st_lock);
	while (l->state < SBL_PASSED)
		pthread_cond_wait(&l->st_cond, &l->st_lock);
	pthread_mutex_unlock(&l->st_lock);
	if (was_online)
		rcu_thread_online();
}

static void sb_lane_lower(struct sb_lane *l)
{
	pthread_mutex_lock(&l->st_lock);
	if (!--l->count) {
		if (l->state == SBL_PASSED) {
			uatomic_store(&l->state, SBL_EXIT, CMM_RELAXED);
			call_rcu(&l->cb, sb_lane_cb);
		} else if (l->state == SBL_EXIT) {
			uatomic_store(&l->state, SBL_REPLAY, CMM_RELAXED);
		}
	}
	pthread_mutex_unlock(&l->st_lock);
}

#endif /* DC_SB_LANE_COUNT */

/* The lock, for who moves nothing: the sequence is left alone. */
static inline void sb_lane_lock(struct sb_lane *l)
{
	pthread_mutex_lock(&l->lock);
}

static inline void sb_lane_unlock(struct sb_lane *l)
{
	pthread_mutex_unlock(&l->lock);
}

#if defined(DC_SB_LANE_COUNT) && defined(DC_WALK_HOLD)
/* One move, through its attempts. */
struct sb_lane_pass {
	int locked;		/* it holds the lock of the super block */
	int fast;		/* its counter is up */
	int all;		/* it holds the lock of every move */
};
#define SB_LANE_PASS_INIT	{ 0, 0, 0 }

static inline void sb_lane_take(struct sb_lane *l, struct sb_lane_pass *p)
{
	pthread_mutex_lock(&l->lock);
	uatomic_store(&l->slow, l->slow + 1, CMM_RELAXED);
	uatomic_inc(&l->seq);
	cmm_smp_mb__after_uatomic_inc();
	p->locked = 1;
}

static inline void sb_lane_give(struct sb_lane *l, struct sb_lane_pass *p)
{
	uatomic_inc(&l->seq);
	cmm_smp_mb__after_uatomic_inc();
	pthread_mutex_unlock(&l->lock);
	p->locked = 0;
}

/*
 * At the head of an attempt, with no lock held and no transaction open.  The
 * counter is up whenever the move holds no lock it is waiting for: through the
 * attempts, and under the locks too, so that a hold of every move waits for a
 * move that the lane of its super block put behind its lock.  The flags are
 * read at each attempt, after the counter.
 */
static inline void sb_lane_move_enter(struct sb_lane *l, struct sb_lane_pass *p)
{
	struct sb_lane_slot *s = sb_lane_my_slot(l);

	for (;;) {
		int need_all, need_sb;

#ifdef DC_TEST_LANE_LOOK_FIRST		/* mutation arm: read, then write */
		need_all = !p->all && sb_lane_all_up();
		need_sb = !p->locked && sb_lane_up(l);
		if (!p->fast) {
#ifdef DC_TEST_HOOKS
			if (dc_test_lane_move_hook)
				dc_test_lane_move_hook(0);
#endif
			uatomic_store(&s->in_flight, 1, CMM_RELAXED);
			p->fast = 1;
		}
#else
		if (!p->fast) {
			uatomic_store(&s->in_flight, 1, CMM_RELAXED);
			cmm_smp_mb();	/* the counter, before the flags */
			p->fast = 1;
		}
		need_all = !p->all && sb_lane_all_up();
		need_sb = !p->locked && sb_lane_up(l);
#endif
		if (!need_all && !need_sb)
			return;
		/* Not counted while it waits: whoever raised may hold the lock. */
		uatomic_store(&s->in_flight, 0, CMM_RELEASE);
		p->fast = 0;
		if (need_all) {
			if (p->locked)	/* the lock of every move comes first */
				sb_lane_give(l, p);
			pthread_mutex_lock(&sb_lane_all.lock);
			uatomic_inc(&sb_lane_all.slow);
			p->all = 1;
		}
		if (!p->locked && sb_lane_up(l))
			sb_lane_take(l, p);
#ifdef DC_TEST_WALK_HOLD_LOCKED_UNCOUNTED
		return;		/* mutation arm: not counted under the locks */
#endif
	}
}

/* The move is over, committed or not. */
static inline void sb_lane_move_exit(struct sb_lane *l, struct sb_lane_pass *p)
{
	if (p->fast) {
		uatomic_store(&sb_lane_my_slot(l)->in_flight, 0, CMM_RELEASE);
		p->fast = 0;
	}
	if (p->locked)
		sb_lane_give(l, p);
	if (p->all) {
		pthread_mutex_unlock(&sb_lane_all.lock);
		p->all = 0;
	}
}

/*
 * Returns with no move in flight, of any super block, and none to begin
 * before sb_lane_unhold_all().  A walk calls it in its read-side section: it
 * waits for the moves in flight and no grace period.
 */
static void sb_lane_hold_all(void)
{
	pthread_mutex_lock(&sb_lane_all.lock);
	uatomic_store(&sb_lane_all.holds, sb_lane_all.holds + 1, CMM_RELAXED);
	uatomic_store(&sb_lane_all.up, 1, CMM_RELAXED);
#ifndef DC_TEST_WALK_HOLD_NO_WAIT	/* mutation arm: up, and no wait */
	sb_lane_scan_slots(sb_lane_all_slots);
#endif
	cmm_smp_mb();			/* what the moves did, before the walk */
}

static void sb_lane_unhold_all(void)
{
	uatomic_store(&sb_lane_all.up, 0, CMM_RELEASE);
	pthread_mutex_unlock(&sb_lane_all.lock);
}

#elif defined(DC_SB_LANE_COUNT)
/* One move, through its attempts. */
struct sb_lane_pass {
	int locked;		/* it holds the lock */
	int fast;		/* its counter is up */
};
#define SB_LANE_PASS_INIT	{ 0, 0 }

/*
 * At the head of an attempt, with no lock held and no transaction open.  The
 * counter goes up once and stays up through the attempts, and the flag is
 * read at each: who raises it waits for one attempt at the most.
 */
static inline void sb_lane_move_enter(struct sb_lane *l, struct sb_lane_pass *p)
{
	struct sb_lane_slot *s;

	if (p->locked)
		return;
	s = sb_lane_my_slot(l);
#ifdef DC_TEST_LANE_LOOK_FIRST		/* mutation arm: read, then write */
	if (!p->fast) {
		int up = sb_lane_up(l);

#ifdef DC_TEST_HOOKS
		if (dc_test_lane_move_hook)
			dc_test_lane_move_hook(0);
#endif
		uatomic_store(&s->in_flight, 1, CMM_RELAXED);
		p->fast = 1;
		if (!up)
			return;
	}
#else
	if (!p->fast) {
		uatomic_store(&s->in_flight, 1, CMM_RELAXED);
		cmm_smp_mb();		/* the counter, before the flag */
		p->fast = 1;
	}
#endif
	if (!sb_lane_up(l))
		return;
	uatomic_store(&s->in_flight, 0, CMM_RELEASE);
	p->fast = 0;
	pthread_mutex_lock(&l->lock);
	uatomic_store(&l->slow, l->slow + 1, CMM_RELAXED);
	uatomic_inc(&l->seq);
	cmm_smp_mb__after_uatomic_inc();
	p->locked = 1;
}

/* The move is over, committed or not. */
static inline void sb_lane_move_exit(struct sb_lane *l, struct sb_lane_pass *p)
{
	if (p->locked) {
		uatomic_inc(&l->seq);
		cmm_smp_mb__after_uatomic_inc();
		pthread_mutex_unlock(&l->lock);
		p->locked = 0;
	} else if (p->fast) {
		uatomic_store(&sb_lane_my_slot(l)->in_flight, 0, CMM_RELEASE);
		p->fast = 0;
	}
}

#else
/* One move, through its attempts. */
struct sb_lane_pass {
	int locked;
};
#define SB_LANE_PASS_INIT	{ 0 }

/* At the head of an attempt, with no lock held and no transaction open. */
static inline void sb_lane_move_enter(struct sb_lane *l, struct sb_lane_pass *p)
{
	if (p->locked || !sb_lane_up(l))
		return;
	pthread_mutex_lock(&l->lock);
	uatomic_store(&l->slow, l->slow + 1, CMM_RELAXED);
	uatomic_inc(&l->seq);
	cmm_smp_mb__after_uatomic_inc();
	p->locked = 1;
}

/* The move is over, committed or not. */
static inline void sb_lane_move_exit(struct sb_lane *l, struct sb_lane_pass *p)
{
	if (!p->locked)
		return;
	uatomic_inc(&l->seq);
	cmm_smp_mb__after_uatomic_inc();
	pthread_mutex_unlock(&l->lock);
	p->locked = 0;
}

#endif /* DC_SB_LANE_COUNT */

/* The sequence, for who reads the tree with the lock not held. */
static inline unsigned long sb_lane_seq(const struct sb_lane *l)
{
	return uatomic_load(&l->seq, CMM_SEQ_CST_FENCE);
}

static void sb_lane_init(struct sb_lane *l)
{
	memset(l, 0, sizeof(*l));
	pthread_mutex_init(&l->lock, NULL);
	pthread_mutex_init(&l->st_lock, NULL);
	pthread_cond_init(&l->st_cond, NULL);
#if defined(DC_WALK_HOLD)
	l->slots = sb_lane_all_slots;	/* one set for every super block */
#elif defined(DC_SB_LANE_COUNT)
	if (posix_memalign((void **) &l->slots, 128,
			   sizeof(*l->slots) * DC_LANE_SLOTS) != 0)
		abort();
	memset(l->slots, 0, sizeof(*l->slots) * DC_LANE_SLOTS);
#endif
}

/* With nothing else running.  The flag may be on its way down still. */
static void sb_lane_destroy(struct sb_lane *l)
{
	while (sb_lane_state(l) != SBL_IDLE)
		rcu_barrier();
#if defined(DC_SB_LANE_COUNT) && !defined(DC_WALK_HOLD)
	free(l->slots);
#endif
	pthread_cond_destroy(&l->st_cond);
	pthread_mutex_destroy(&l->st_lock);
	pthread_mutex_destroy(&l->lock);
}

static inline const char *sb_lane_arm(void)
{
#ifdef DC_SB_LANE_COUNT
	return "count";
#else
	return "gp";
#endif
}

#endif /* DCACHE_SB_LANE_H */
