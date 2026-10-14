/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * dcache.h -- engine-agnostic userspace dentry-cache interface.
 *
 * Both the faithful kernel-style baseline (dcache_seqlock) and the urcu-txn port
 * (dcache_txn, S2) satisfy exactly this interface, so the benchmark harness is
 * blind to which one it drives.  The interface is deliberately PATH-oriented:
 * the RCU/rename race only manifests across a multi-component walk (a walk holds
 * dentry k and dereferences its child k+1 after k was moved), so lookups take a
 * whole path and resolve it from the root inside one RCU read-side section --
 * exactly the kernel's LOOKUP_RCU fast path.
 *
 * Two bolt-on seams are baked in from phase 1 (see README "Locked decisions"):
 *   (a) dc_lookup() returns TRI-STATE (positive / negative / absent) so phase-2
 *       negative dentries slot in without changing the signature; phase 1 never
 *       returns DC_NEGATIVE.
 *   (b) unlink is specified as honest RCU-deferred reclaim, so the phase-3
 *       shrinker is just another caller of the same reclaim path.
 */

#ifndef DCACHE_H
#define DCACHE_H

#include <stdint.h>
#include <string.h>

/*
 * Max component name length (incl. NUL).  Sized to fill the 1-CL hot line
 * exactly, so it depends on what else that line has to carry:
 *
 *   default / seqlock: d_iparent(8) + d_iname(40) + d_seq(8) + d_hash.next(8)
 *                      => 32, which also matches the kernel's DNAME_INLINE_LEN.
 *   DC_MARK_GEN:       walk causality rides the d_hash.next deletion mark, so
 *                      d_seq is gone and its 8 bytes go to the name:
 *                      d_iparent(8) + d_iname(48) + d_hash.next(8) => 40.
 *
 * The larger budget is a straight density win rather than a fidelity break: the
 * kernel's 32 is a SPILL threshold (longer names go to an external buffer),
 * while ours is a hard limit (we reject them), so 40 inline represents strictly
 * more real names -- and the line spends those bytes on the compare the reader
 * actually does instead of on a version word.
 *
 * It also closes a real asymmetry.  Needing no PER-NODE version word was a cited
 * advantage of the GLOBAL arm -- it brackets on dc->rename_gen and carries d_seq
 * only "for a uniform offset" (see dcache_txn.c) -- so the wider name was
 * structurally available to global and not to per-node.  Localized walk
 * causality therefore cost 8 name bytes.  With the skip it does not: the skip
 * arm gets per-node localization AND the density, and that advantage of the
 * global arm is gone.
 *
 * Keep it conditional: the seqlock reference genuinely needs its d_seq (it IS
 * the seqlock), and moving its layout would break the mechanism-vs-mechanism
 * A/B.  Note the name budget is a CONSEQUENCE of the mechanism, not an
 * independent knob -- a mechanism that needs a per-node version word costs you
 * those bytes, and that cost is properly attributed to it.
 *
 * -DDC_NAME_MAX=N overrides it, for ONE purpose: the MATCHED-WIDTH CONTROL.
 * Because the mark arm's natural width differs from every other arm's, a
 * mark-vs-{seqlock,global,per-node} table confounds two changes -- the causality
 * mechanism AND the name field the mechanism paid for.  Building the mark arm at
 * the baseline's 32 separates them: mark@32 vs per-node@32 isolates the
 * mechanism, mark@40 vs mark@32 prices the density the mechanism bought.  The
 * DEFAULT stays the natural width: the control is a decomposition, not the
 * shipped configuration, and reporting only mark@32 would hide a real win.
 * Note the two also differ in node SIZE (mark@32 spends 8 fewer bytes than
 * mark@40), so the control moves the allocation footprint too -- which is the
 * point: it is the "is it the mechanism or the struct" question.
 */
#ifndef DC_NAME_MAX
#ifdef DC_MARK_GEN
#define DC_NAME_MAX 40
#else
#define DC_NAME_MAX 32
#endif
#endif

/*
 * DC_NAME_PAD=N: dead padding after d_iname, so a narrowed DC_NAME_MAX leaves
 * the dentry BYTE-IDENTICAL (same sizeof, same d_hash offset) to the arm it is
 * controlling for.  Same idea as DC_SWMW_PAD.
 *
 * It exists because DC_NAME_MAX is not only a dentry knob: `struct qstr` is
 * shared between the dentry's inline name and `struct dc_path`'s component
 * array, so the width also sets the HARNESS path object -- measured here:
 *
 *   arm                      sizeof(dentry)  d_hash@  sizeof(dc_path)
 *   txn global / per-node         168          56          964
 *   txn mark (DC_NAME_MAX 40)     168          56         1156   <- +20% path
 *   txn mark, NAME_MAX=32         160          48          964
 *   txn mark, NAME_MAX=32 PAD=8   168          56          964   <- the control
 *
 * So the dentry is NOT where the mark arm differs (the Makefile's "sizeof still
 * 168, d_hash still @56" holds) -- `struct dc_path` is: a 20% bigger per-lookup
 * stack object, a 48-byte instead of 40-byte struct copy per path component,
 * and a 20% bigger precomputed leaf-qstr table.  All three sit on the reader's
 * hot path and none of them are the mechanism under test, which is what makes a
 * mark-vs-{global,per-node,seqlock} reader table not apples-to-apples.
 *
 * Hence two controls, not one:
 *   NAME_MAX=32 PAD=8  -- dentry identical to the shipped mark arm, harness
 *                         path matched to the baselines.  Isolates the harness
 *                         co-footprint; this is the arm to publish alongside.
 *   NAME_MAX=32        -- both narrowed; prices what the freed 8 bytes buy.
 */
#ifdef DC_NAME_PAD
#define DC_DENTRY_NAME_PAD	char __d_name_pad[DC_NAME_PAD];
#else
#define DC_DENTRY_NAME_PAD
#endif

/*
 * -DDC_DEBUG_NAME_GUARD: make the fold TRANSFER's plain d_iname copy checkable.
 *
 * The fold's TRANSFER hands a shell's identity back to its content host with a
 * plain 40/48-byte struct copy.  It is safe for exactly one reason: the host
 * is UNINDEXED at that moment, and no reader reads a non-top node's name --
 * match and pos/neg come off the write-once top.  That reason is an invariant enforced by a comment,
 * and it is the last thing standing between the fold and a data race; it has
 * already had to be re-argued twice.  A new reader path that reaches a node by
 * any route other than an index scan -- d_host, d_fwd, a child pointer -- and
 * reads its name breaks it silently.
 *
 * So make the invariant say so out loud.  The TRANSFER brackets its copy in a
 * per-node odd/even counter and every reader-side name access validates it, in
 * the shape of a seqlock used as a detector rather than as a retry loop: an
 * overlap ABORTS with the offending node.  It cannot false-positive -- the
 * counter is odd only while a TRANSFER owns that node's name, which by the
 * invariant no reader may be looking at -- so a fire is a real violation.
 *
 * Why not just TSAN: TSAN sees this race only if its shadow cells still hold
 * the write when the read lands, and the review's own rule 4.6 records that a
 * TSAN-clean run is non-exhaustive (this engine's d_iparent race survived one).
 * The guard is deterministic given an overlap, and it runs in the ASan and
 * plain stress builds, which execute orders of magnitude more folds per second
 * than a TSAN build does.
 *
 * -DDC_DEBUG_NAME_GUARD_MUTATE additionally points dc_readdir at the HOST's
 * name instead of the top's -- a deliberate violation, since hosts are exactly
 * the nodes a TRANSFER writes.  The guard MUST fire under churn; if a run of
 * the mutated build passes, the guard is vacuous and proves nothing.
 */
#ifdef DC_DEBUG_NAME_GUARD
#define DC_DENTRY_NAME_GUARD	unsigned long __d_name_xfer;
#else
#define DC_DENTRY_NAME_GUARD
#endif
/* The guard's accessors live below dc_qstr_eq, which they wrap. */
#define DC_PATH_MAX 24		/* max components below the root */

/*
 * A path component name.  Mirrors the kernel's struct qstr {hash, len, name}:
 * the hash is precomputed once so the hot lookup path never rehashes.  The name
 * is stored inline (the kernel likewise inlines DNAME_INLINE_LEN and spills
 * longer names to an external buffer; we reject them -- no external names here).
 */
struct qstr {
	uint32_t hash;
	uint32_t len;			/* strlen(name), excludes NUL */
	char name[DC_NAME_MAX];
};

/*
 * A path expressed as its components below the root, e.g. "/a/b/c" -> ndepth 3,
 * comp = {a, b, c}.  ndepth 0 is the root itself.
 */
struct dc_path {
	uint32_t ndepth;
	struct qstr comp[DC_PATH_MAX];
};

/* Tri-state lookup outcome -- seam (a).  Phase 1 yields only ABSENT/POSITIVE. */
enum dc_result {
	DC_ABSENT = 0,			/* no dentry for this path */
	DC_POSITIVE,			/* dentry present, has an inode */
	DC_NEGATIVE,			/* dentry present, no inode (phase 2) */
};

struct dcache;				/* opaque; defined per engine */

/* ---- lifecycle ---------------------------------------------------------- */

struct dcache *dc_create(unsigned int nbuckets);
void dc_destroy(struct dcache *dc);

/* Name of the linked engine ("seqlock", "txn", ...) -- for harness banners. */
const char *dc_engine_name(void);

/* ---- RCU thread registration (engine wraps the liburcu flavor) ---------- */

void dc_register_thread(void);
void dc_unregister_thread(void);
void dc_quiescent(void);		/* QSBR: announce a quiescent state */

/* ---- operations --------------------------------------------------------- */

/*
 * Resolve p from the root and report the terminal state.  On DC_POSITIVE and a
 * non-NULL out_id, *out_id receives the leaf's stable id.  Runs inside its own
 * RCU read-side section; takes no long-lived reference (phase 1).
 */
enum dc_result dc_lookup(struct dcache *dc, const struct dc_path *p,
			 uint64_t *out_id);

/*
 * Create a positive dentry for path->comp[ndepth-1] under the directory named by
 * path->comp[0..ndepth-2] (which must already exist).  id is the caller's stable
 * identity for later verification.  0 on success, -EEXIST, -ENOENT (parent
 * missing), -ENAMETOOLONG.
 *
 * dc_add creates a DIRECTORY (a node that may have children); dc_add_file
 * creates a FILE (a leaf that never can).  A file is never an interior path
 * waypoint, so the txn engine skips its rename walk-causality bump -- which is
 * what lets the global arm stay competitive on file rename/move.  Adding a child
 * under a file returns -ENOTDIR, which enforces the invariant that skip relies
 * on.  The seqlock (kernel-faithful) engine tracks the type but bumps regardless,
 * as the kernel does.  Both return -ENOTDIR on a child-under-file.
 */
int dc_add(struct dcache *dc, const struct dc_path *path, uint64_t id);
int dc_add_file(struct dcache *dc, const struct dc_path *path, uint64_t id);

/*
 * PHASE 2 -- negative dentries.
 *
 * dc_add_negative creates a dentry that caches the ABSENCE of a name: hashed
 * under its parent, carrying a name, but with no inode.  dc_lookup reports it
 * DC_NEGATIVE and yields no id.  This is what a failed filesystem lookup
 * installs, so a second miss on the same name is a hash lookup rather than a
 * trip to the filesystem.
 *
 * dc_instantiate turns one positive: the kernel's d_instantiate, called when the
 * name is created.  The dentry keeps its address, its place in the bucket and
 * its children; only its state changes.  -ENOENT if absent, -EEXIST if already
 * positive.
 *
 * WHY THIS IS NOT A TRIVIAL ADDITION, and where the two engine families differ.
 * The seqlock baseline gets it nearly free: it has a per-dentry d_seq whose job
 * is exactly to make multi-field dentry state coherent to a lockless reader, and
 * instantiate is one more update inside that bracket -- which is what d_seq is
 * FOR.  The txn engines DELETED d_seq (the mark arm spends its 8 bytes on the
 * inline name), and paid for that by declaring pos/neg a write-once-per-identity
 * property so the reader could test it off the already-loaded d_iparent.
 * Instantiate is a node changing kind while live and reachable, which is the one
 * shape that assumption forbids.
 *
 * WHAT REPLACES d_seq IS AN ATOMIC RMW, NOT A TRANSACTION.  Publishing the flip
 * as a single-slot commit was tried first and is WRONG: urcu_txn_store_sw()
 * "parks it with a plain store that never fails", an SW-only commit never
 * contention-aborts, and SW asserts exclusion across EVERY writer of the slot --
 * which the fold's TRANSFER, another writer of that same word, breaks.  The two
 * plain read-modify-writes lose an update (see repro_delete_fold.c).  Both
 * writers use a cmpxchg on the word instead; the reader's load stays plain.
 *
 * The state is authoritative on the content HOST, not on the named top: an inode
 * is content, a rename replaces the name and must not disturb it, and keeping it
 * on the host is what makes rename correct for free rather than by copying the
 * bit into every shell.  Costs the reader one host-line load at the TERMINAL
 * component (never per hop).
 *
 * dc_delete is the inverse: the kernel's d_delete when the dentry still has
 * users, which makes it NEGATIVE in place instead of unhashing it.  This is the
 * larger source of negatives in a real dcache -- bigger than failed lookups --
 * and unlike dc_add_negative it puts a live, reachable, already-indexed node
 * through a state change on a COMMON operation.  -ENOENT if absent or already
 * negative, -EISDIR on a directory.
 *
 * dc_delete is FILES ONLY, and that is load-bearing rather than a simplifying
 * omission.  A negative must have no children and must not be able to GAIN any,
 * or a reader walking through it would find something beneath a name that does
 * not exist.  A children_empty check here would not establish that in the txn
 * engines: a concurrent dc_add commits to a different slot, so the two do not
 * conflict and the child can land after the check.  Enforcing it would cost
 * dc_add a read-set entry on the parent's state word -- a hot path taxed to
 * protect a rare call.  Files get it free and race-free: the type is write-once
 * at allocation and dc_add already rejects a child under a file with -ENOTDIR,
 * so EVERY negative is a file by construction.  It is also the faithful scope,
 * unlink(2) being the non-directory call; rmdir-to-negative would need the
 * atomic check and is deliberately out.
 *
 * WHAT dc_delete COST THE no-bump PROOF -- the reason it was not a rider on
 * phase 2.  dc_unlink owes no walk-causality bump because "unlink REMOVES, and
 * the removed node is EMPTY, hence a TERMINAL".  Neither clause survives here:
 * the node lives on, hashed, and a reader can hold it as an interior waypoint.
 * The proof still holds, but only once restated on the property the two
 * operations actually share -- THE NODE'S LOCATION DOES NOT CHANGE.  A bump is
 * owed when a reader's stale prefix can be combined with a node's NEW location
 * to name a path that never existed, which needs a RELOCATION.  A late reader
 * that finds something under a node still sitting where it always sat is
 * reporting a real path at a real time.  So the general rule is relocation, and
 * dc_unlink's terminal argument is a corollary of it (remove being relocation
 * to "nowhere"), not the other way round.
 *
 * The census (dc_walk) skips negatives: it counts OBJECTS, and a negative holds
 * a name without one.  Its id is stale by construction -- dc_delete cannot clear
 * it without racing a reader in one direction or the other -- so a conservation
 * gate must not read a cached absence as a surviving object.
 */
int dc_add_negative(struct dcache *dc, const struct dc_path *path);
int dc_instantiate(struct dcache *dc, const struct dc_path *path, uint64_t id);
int dc_delete(struct dcache *dc, const struct dc_path *path);

/*
 * Can dc_delete turn an empty DIRECTORY negative (rmdir-to-negative), or only a
 * file?  1 on the engines that can; 0 means dc_delete answers -ENOTSUP for a
 * directory.  This is a genuine engine difference, not a stub, and it is the
 * cleanest measurement rmdir-to-negative produced:
 *
 * A negative must not be able to GAIN a child.  For a FILE that is free on every
 * engine -- d_isdir is write-once and dc_add already answers -ENOTDIR.  A
 * DIRECTORY can legitimately take one, so children_empty has to still hold at
 * the instant the state flips, which means excluding a concurrent dc_add.
 *
 *   dcache_seqlock     FREE.  dc_add takes its parent's dir lock, so dc_delete
 *                      takes the VICTIM's -- which is that same lock.  Exactly
 *                      why the kernel's rmdir holds the victim's i_rwsem.
 *   dcache_bucketlock  FREE.  dc_add takes its parent's d_child_head bit-lock,
 *                      so dc_delete takes the victim's -- the same head, and one
 *                      it can pair with the bucket it already holds.
 *   dcache_txn         1 on the arms that already transact d_iparent (the MARK
 *                      arm), 0 otherwise.  No lock: a GUARD PAIR, which is the
 *                      lock-free answer to the same question --
 *
 *                          dc_add    WRITES parent->d_child_head
 *                                    GUARDS parent->d_iparent
 *                          d_delete  GUARDS host->d_child_head
 *                                    WRITES host->d_iparent
 *
 *                      Each side's write set hits the other's read set, so the
 *                      two cannot both commit, in EITHER order.  BOTH guards are
 *                      required: one alone is one-directional (dc_add's alone
 *                      lets a child land after emptiness was checked; d_delete's
 *                      alone lets a child land after the parent was read
 *                      positive).  repro_negdir.c drives both directions and is
 *                      mutation-verified -- removing either guard fails exactly
 *                      its own direction and leaves the other passing.
 *
 *                      Costs the READER nothing on that arm: iparent_raw()
 *                      already resolves the slot (DC_IPARENT_TXN), a resolve
 *                      that until now handled a proxy nobody installed.  It does
 *                      cost the WRITER one read-set entry, with one consequence
 *                      to measure: the guarded word also carries the parent
 *                      POINTER and the shell tag, so an add under a directory
 *                      now aborts when that directory is itself renamed or its
 *                      fold runs -- not only when it goes negative.  Sealing the
 *                      child-list head instead would avoid that (the seal exists
 *                      only while the directory IS negative) at the price of a
 *                      tag every child-list traversal must resolve.
 *
 * So the feature is free where a lock already covers the child list -- the
 * kernel's own arrangement, and one more thing the hybrid winner inherits by
 * ending on the bucket lock -- and costs a read-set entry where nothing does.
 */
extern const int dc_delete_dir_supported;

/*
 * PHASE 3 -- the LRU and its shrinker.
 *
 * A real dcache is BOUNDED: entries are evicted under memory pressure, and the
 * kernel picks victims from a per-(NUMA node x memcg) `struct list_lru` with a
 * CLOCK / second-chance policy.  Three properties of that design are load-bearing
 * and are reproduced here (see design/dcache-lru-txn.md for the derivation):
 *
 *   1. THE ORDER IS FUZZY, ON PURPOSE.  dentry_lru_isolate is a clock: in-use ->
 *      remove, REFERENCED -> clear the bit and rotate to the tail (second
 *      chance), otherwise evict.  A precise LRU is doubly disqualified -- it
 *      would write a shared list head on every access AND need reader-atomicity
 *      on the list.
 *   2. A LOOKUP TOUCHES THE LRU ZERO TIMES.  The kernel's RCU walk takes no
 *      reference, so it never dputs and never reaches the list; recency is a
 *      per-object bit set on the ref-taking paths.  This port is pure RCU walk,
 *      so the reader stays exactly as it was -- no new load, no new store, and
 *      the LRU fields sit off the 1-CL hot line.
 *   3. THE LRU WANTS NO SW TRANSACTION.  The SW txn's one product is a
 *      reader-atomic multi-word flip, and the LRU has no lockless reader to
 *      consume it -- only the shrinker walks the links.  So the links are plain
 *      stores under the shard lock.  (That is an argument against SW here, NOT
 *      against MW: an arbitrary mid-list splice is a genuine multi-writer
 *      problem, which is the second arm this phase is built to compare.)
 *
 * dc_shrink evicts up to @nr entries and returns how many it actually freed.
 * dc_lru_count reports the current population.  Eviction is a real unlink --
 * the same RCU-deferred reclaim path dc_unlink uses (interface seam (b)) -- so
 * an evicted name is ABSENT afterwards, not negative.
 *
 * ⚠ A NON-EMPTY DIRECTORY IS NEVER EVICTED.  In the kernel a child pins its
 * parent (the parent's refcount is non-zero while children are cached), so a
 * populated directory is never a candidate; here the shrinker skips it
 * explicitly.  Without that, eviction would orphan a live subtree -- and the
 * conservation census would be right to call it corruption.
 *
 * ⚠ dc_shrink DESTROYS NAMES BY DESIGN, so any harness with a conservation gate
 * must account for what it evicted.  It is never called implicitly: nothing
 * shrinks unless the caller asks.
 */
extern const int dc_lru_supported;
long dc_shrink(struct dcache *dc, long nr);
/*
 * Shrink only the CALLER'S OWN shard.  What an evict-on-insert bounded cache
 * wants: a continuous evictor calling dc_shrink() instead makes every producer
 * a consumer of every other producer's shard, destroying the isolation that
 * sharding exists for.  On the MCAS arm that is not a slowdown but a collapse.
 */
long dc_shrink_local(struct dcache *dc, long nr);
unsigned long dc_lru_count(struct dcache *dc);

/*
 * Which axis the LRU shards on -- "pernode" (default, what the kernel does),
 * "percpu", or "mm_cid" (rseq's dense per-process concurrency id).  A build arm,
 * because the trade is real and measurable: finer sharding trivially wins the
 * enqueue microbenchmark, and what it costs is eviction QUALITY -- N independent
 * clocks make the global order only as good as the shard balance -- plus a shard
 * array sized by the machine rather than by the workload.  Per-node keeps one
 * clock per node, which is why the kernel can still call the result an LRU.
 */
const char *dc_lru_arm(void);

/*
 * Does the shrinker REMOVE an in-use entry from the list (1), or MOVE it to the
 * tail (0)?  A mechanism-forced difference, not a policy choice.  The kernel and
 * the lock arm remove, and let a later retain_dentry re-add -- safe because
 * re-adding under the lock cannot race a traverser.  The MCAS arm cannot: a
 * removal there makes the following re-add a genuine insert, and an insert
 * rewrites `next` on a node a lockless traverser may still hold.  It moves
 * instead, which costs the same single commit and leaves nothing to re-arm.
 */
extern const int dc_lru_inuse_is_removed;

/*
 * -DDC_TXN_STATS: per-call-site transaction counters (attempts / contention
 * aborts / fallback-lane entries / aging depth).  Built to answer WHICH commit
 * site starves first, because escalation is domain-wide -- once any site
 * escalates, every site's begin() pays for it, so only per-site attribution
 * separates the initiator from the victims.  Off by default; see
 * dcache_txn_stats.h.  dc_txn_stats_supported is 0 in a normal build.
 */
extern const int dc_txn_stats_supported;
void dc_txn_stats_dump(void *stream);
void dc_txn_stats_last(void *stream);
/* Walk the LRU and report any MARKED-but-LINKED node (diagnostic). */
void dc_lru_validate(void *stream);
/*
 * Check the LRU at QUIESCENCE -- no operation in flight and every deferred
 * free drained: each listed dentry must be live (hashed) and say it is on the
 * list it is on, the links must agree both ways, and the counts must match.
 * Returns the number of anomalies, printing the first few to stderr; engines
 * and arms without a checker return 0.  Under ASan, a freed dentry still on a
 * list faults here.
 */
long dc_lru_check(struct dcache *dc);

/*
 * Unlink the leaf at path, RCU-deferring the free past a grace period (seam
 * (b)).  0 on success, -ENOENT, -ENOTEMPTY (still has children).
 */
int dc_unlink(struct dcache *dc, const struct dc_path *path);

/*
 * Move the node at `from` to `to`: its new parent is to's parent (must exist),
 * its new name is to's last component.  That name must not be held by a
 * POSITIVE entry (-EEXIST: no rename-over-positive in this model); a NEGATIVE
 * entry holding it is REPLACED -- dropped by the move itself, under its locks
 * or in its commit, as the kernel's d_move drops a negative target (a reader
 * may see the name ABSENT for that instant: the same answer as NEGATIVE) --
 * and the vacated source name is then absent.  Same-parent moves are a pure rename; cross-parent moves take
 * the cache rename mutex and reject moving a directory into its own descendant
 * (the s_vfs_rename_mutex / loop-prevention analog).  0 on success, -ENOENT,
 * -EEXIST, -EINVAL (loop).
 */
int dc_rename(struct dcache *dc, const struct dc_path *from,
	      const struct dc_path *to);

/* Atomically swap the two nodes' positions (RENAME_EXCHANGE); both must exist. */
int dc_rename_exchange(struct dcache *dc, const struct dc_path *a,
		       const struct dc_path *b);

/*
 * List the directory at `path`: invoke `fn(id, name, arg)` once per child, in
 * unspecified order.  A reader fast path (served from the child index, not a
 * backing store), so it runs concurrently with mutators; consistency is POSIX-
 * soft -- a child added or removed by a concurrent rename may or may not appear,
 * but every reported child is a real one and the call never tears.  Returns the
 * number of children reported, or -ENOENT if `path` does not resolve, -ENOTDIR
 * reserved for phase 2.  fn may be NULL to just count.
 */
typedef void (*dc_dirent_fn)(uint64_t id, const struct qstr *name, void *arg);
long dc_readdir(struct dcache *dc, const struct dc_path *path,
		dc_dirent_fn fn, void *arg);

/*
 * ---- the reverse walk: the current path of an object the caller holds ----
 *
 * The kernel's dentry_path_raw() (fs/d_path.c, __dentry_path): given a dentry
 * the caller keeps alive, climb its parents to the root and report where it is
 * NOW.  The operation behind getcwd, readlink of /proc/PID/fd/N and audit/LSM
 * path reporting -- and the one place the kernel pays for a SNAPSHOT: the path
 * reported must have existed at one instant even with renames running, so the
 * kernel brackets the whole climb on rename_lock (read_seqbegin_or_lock: a
 * lockless pass, then a retry holding rename_lock).  Every engine must give the
 * same guarantee, each with its own mechanism.
 *
 * dc_lookup_dentry() resolves @p and returns the object as an opaque handle, or
 * NULL if absent or negative.  There is no refcounting in this port: the handle
 * stays valid for as long as the CALLER guarantees the object is not unlinked,
 * deleted or evicted, which stands in for the reference an open file or a cwd
 * holds.  Renames and exchanges do not invalidate it -- it names the OBJECT,
 * which keeps its handle wherever it moves (on the txn engines, the content
 * host, which a rename never relocates).
 *
 * dc_dentry_path() fills @out with the handle's current path from the root.
 * 0, or -ENAMETOOLONG if deeper than DC_PATH_MAX.
 */
struct dentry;				/* opaque; defined per engine */
struct dentry *dc_lookup_dentry(struct dcache *dc, const struct dc_path *p);
int dc_dentry_path(struct dcache *dc, const struct dentry *d,
		   struct dc_path *out);

/*
 * -DDC_WALK_HOLD (bucket-lock engine, on -DDC_SB_LANE_COUNT and -DDC_MARK_GEN):
 * the walk of dc_dentry_path() as the kernel can make it with no rename_lock.
 * Sixteen notes on the stack; for a deeper path, an array of its depth, which
 * may not be had; and after three passes that renames got in the way of, or
 * with no array, a hold of every move of every super block for one more pass.
 * dc_walk_stats() counts the walks, their passes, those that took an array
 * and those that held the moves.
 */
/*
 * -DDC_NEST_WALK (bucket-lock engine): a walk that holds the head of a
 * directory and, with it, the head of each child, as the kernel's d_walk()
 * holds a parent's d_lock and a child's; and moves that lock the head of a
 * directory they move.  -DDC_NEST_KERNEL takes a parent before its child, as
 * the kernel does; otherwise by address, the child looked at again in the
 * parent's list after.  dc_nest_walk() returns the children it went through
 * in the directory at @path and below, or -ENOENT.
 */
struct dc_nest_stats {
	long dirs;		/* directories whose list it went through */
	long entries;		/* entries of their children's lists */
	long again;		/* lists gone over again: a child had moved */
	long wrong;		/* children held with a parent whose list they had left */
};
long dc_nest_walk(struct dcache *dc, const struct dc_path *path,
		  struct dc_nest_stats *st);

struct dc_walk_stats {
	unsigned long walks;
	unsigned long passes;
	unsigned long deep;
	unsigned long holds;
};
void dc_walk_stats(struct dcache *dc, struct dc_walk_stats *st);
/* Test-only (-DDC_TEST_HOOKS): the hold of every move, as a walk takes it. */
void dc_test_hold_all_moves(void);
void dc_test_unhold_all_moves(void);

/* ---- verification ------------------------------------------------------- */

/*
 * Visit every reachable (id, full path) exactly once, in unspecified order.
 * Single-threaded / quiescent use only (namespace-conservation checks).
 */
typedef void (*dc_visit_fn)(uint64_t id, const struct dc_path *path, void *arg);
void dc_walk(struct dcache *dc, dc_visit_fn fn, void *arg);

/*
 * ---- the subtree scan: every object below a directory --------------------
 *
 * The kernel's d_walk() (fs/dcache.c), as shrink_dcache_parent(),
 * d_invalidate() and path_has_submounts() call it.  Those do not ask what a
 * name resolves to, nor where an object is.  They ask WHICH objects are below
 * a directory -- is there a mountpoint anywhere under this one, which dentries
 * under it are unused -- and part of the answer is "and there is nothing else".
 *
 * dc_scan() writes into @ids the id of every positive object below the
 * directory at @root (not @root itself), at most @cap of them, and returns how
 * many it wrote; -ENOENT if @root does not resolve, -ENOSPC if @cap is too
 * small.  It runs concurrently with every mutator, under RCU alone.
 *
 * THE GUARANTEE: an object that is below @root for the whole call is reported,
 * at least once.  One that arrives or leaves during the call may or may not
 * be, and one that a move takes ahead of the scan may be reported twice.
 *
 * That is a statement about what the scan did NOT reach, and it is what sets
 * this reader apart from dc_lookup() and dc_dentry_path().  A subtree that a
 * move takes from a directory the scan has yet to read into one it has already
 * read was never in the scan's hands: RCU kept every node it did read valid,
 * and re-testing those nodes proves nothing about the one it never saw.  The
 * kernel watches rename_lock for this.  The arms here (dc_scan_arm()):
 *
 *   soft   one pass, no validation.  The guarantee does NOT hold: this is the
 *          control the other arms are measured against.
 *   seq    every move that changes a parent, and every exchange, bumps one
 *          cache-wide sequence, and the scan goes again if it moved.
 *   mark   the scan marks each directory before it reads it.  A move bumps
 *          the sequence only when it inserts into a marked directory, whose
 *          mark it clears; a directory created in a marked one is born
 *          marked.  A move that crosses no scan writes nothing shared.
 *   linger an object that leaves a directory leaves a lingering entry in its
 *          place there, which is unlinked a grace period later: within one
 *          read-side section a child list never loses an object.  One pass,
 *          nothing to validate, and a move tells nobody anything.  What the
 *          scan reaches through a lingering entry it checks with the reverse
 *          walk, since an earlier move may have left that entry behind.  A
 *          scan goes through every lingering entry that is still linked: its
 *          cost grows with the moves of the last grace period, where the
 *          cost of the two arms above grows with the moves made during it.
 *   walk   the same lingering entries, scanned as the kernel's d_walk() would
 *          have to: with no stack.  The linger arm calls itself for each
 *          directory, and so remembers where it was in each list.  This one
 *          comes back from a directory through what that directory is now,
 *          and it may have moved: see scan_walk() in dcache_bucketlock.c for
 *          what it notes on the way in, what it reads on the way back, and
 *          when it gives up and falls back on the linger arm's scan.
 *
 * Only the bucket lock engine implements it, and only when asked: -DDC_SCAN
 * (soft), -DDC_SCAN_SEQ, -DDC_SCAN_MARK, -DDC_SCAN_LINGER, -DDC_SCAN_WALK.
 * repro_scan.c and stress_dcache_scan.c are its harnesses (make check-scan).
 */
long dc_scan(struct dcache *dc, const struct dc_path *root, uint64_t *ids,
	     long cap);
const char *dc_scan_arm(void);
int dc_scan_on_demand(void);	/* entries linger only while a scan is under way */
/*
 * How many scans, how many passes they took, how often the sequence moved
 * (seq, mark); how many lingering entries the scans went through and how many
 * objects they checked for it (linger, walk); how many frames the scans noted,
 * how many times a directory had moved when a scan came back from it, and how
 * many scans fell back (walk).
 */
struct dc_scan_stats {
	unsigned long scans, passes, signals, lingerers, checked;
	unsigned long frames, moved, fallbacks;
};
void dc_scan_stats(struct dcache *dc, struct dc_scan_stats *st);

/*
 * ---- the sweep: what is below a directory, as far as it can tell ----------
 *
 * The kernel's d_walk() once the search for a mountpoint has left it (the
 * mount count, below): the two passes of shrink_dcache_parent() and the check
 * of an unmount.  What it may not do is come out of a directory into another
 * one than it went in from, which is what d_walk() watches rename_lock for: it
 * keeps no stack, and goes back up through the parent that the directory has
 * when it leaves.
 *
 * dc_sweep() is that walk without the lock.  It writes into @ids the id of
 * each positive object it finds below the directory at @root, as dc_scan()
 * does, and returns how many; -ENOENT, -ENOSPC.  Under RCU alone, in one
 * read-side section; no move tells it anything, and it tells no move anything.
 *
 * THE RULE.  A directory that was moved wears a shell until its fold, and the
 * fold comes a grace period after the move.  So a directory that wears no
 * shell when the sweep leaves it was not moved since the sweep began: its
 * parent is the one the sweep came down from, and the sweep goes on.  One that
 * wears a shell may have been, and the sweep STOPS there: it returns what it
 * has, and says so in @res.
 *
 * WHAT IT PROMISES.
 *   - A sweep that did not stop never left the root: each object it reports
 *     was below the root at an instant during the call.
 *   - A sweep that did not stop, and went into every directory, reports each
 *     object whose path from the root no rename, move or exchange changed
 *     during the call.  With nothing else running and every fold done, that is
 *     every object below the root, once each.
 *   - It ends, whatever moves.
 * And what it does not: an object that is moved during the call may be left
 * out though it stayed below the root, as dc_scan()'s soft arm leaves it out.
 * A sweep that stopped may also have reported what was put, after it moved,
 * into the directory it stopped in.
 *
 * A shell says that the directory was moved or renamed within a grace period
 * or so, not that it was moved under this sweep: a sweep stops at a directory
 * that was renamed shortly before it began.  With DC_SWEEP_SKIP in @how it
 * does not go into a directory that wears a shell; what is below is left out,
 * the sweep goes on, and then it stops only where a directory was renamed or
 * moved while it was in it.
 *
 * This is the pass that d_walk() makes with no lock, and no more.  Where the
 * kernel's finds that a rename went by it goes again with rename_lock held;
 * a caller here that needs the whole of the subtree has the lane for that.
 *
 * WITH THE LANE (-DDC_SB_LANE, below).  DC_SWEEP_EXACT in @how raises the lane
 * of the super block for the call, so that every move takes its lock.  A pass
 * during which the sequence of that lock did not change met no move; failing
 * that the sweep goes again with the lock held, where nothing moves, and that
 * pass goes into every directory and does not stop.  What it returns then is
 * every object below the root at one instant, once each, as far as renames,
 * moves and exchanges go: what is created or removed meanwhile may be in it or
 * not.  @res says so in ->exact, also for a sweep that did not ask and found
 * the lane up from one end to the other.  The caller holds nothing that RCU
 * protects across it.  -ENOSYS without the lane.
 *
 * Only the bucket lock engine, with -DDC_SWEEP, which compiles nothing into a
 * rename.  repro_sweep.c and stress_dcache_sweep.c are its harnesses (make
 * check-sweep).
 */
#define DC_SWEEP_SKIP	1U	/* stay out of a directory that wears a shell */
#define DC_SWEEP_EXACT	2U	/* with the lane raised: every object, once */
struct dc_sweep_res {
	int stopped;		/* it left a directory that wore a shell */
	uint64_t stopped_at;	/* that directory, if so */
	unsigned long dirs;	/* directories whose list it read, the root too */
	unsigned long skipped;	/* directories it stayed out of */
	int exact;		/* no move was made below the root meanwhile */
	int passes;		/* 2: it went again under the lock of the lane */
};
long dc_sweep(struct dcache *dc, const struct dc_path *root, uint64_t *ids,
	      long cap, unsigned int how, struct dc_sweep_res *res);
/* Test-only (-DDC_TEST_HOOKS): does a shell name the object at @p?  -ENOENT. */
int dc_test_shelled(struct dcache *dc, const struct dc_path *p);

/*
 * ---- the mount count: is there a mountpoint below this one ----------------
 *
 * What the kernel's d_invalidate() and path_has_submounts() ask of d_walk(),
 * answered without a walk: each dentry that has a mountpoint at or below it
 * has a count of them, and the count changes in the transaction of the rename
 * that takes it to another directory.  A rename inside a subtree does not
 * change the count of the subtree's top, so there is nothing for a reader to
 * detect.  The counts are in a table hashed by the dentry, a lock to a bucket;
 * an operation holds the buckets of the counts it changes for its commit, and
 * a rename with nothing mounted below takes none.  See dcache_mount.h.  Only the bucket lock engine, with
 * -DDC_MOUNT_COUNT; repro_mount.c and stress_dcache_mount.c are its harnesses
 * (make check-mount).
 *
 * dc_mount() makes the object at @path a mountpoint: 0, -ENOENT, -EBUSY if it
 * is one, -EINVAL for the root.  dc_umount() undoes it: 0, -ENOENT, -EINVAL if
 * it is none.  A mountpoint cannot be removed (-EBUSY from dc_unlink() and
 * dc_delete()) and is not evicted; it can be renamed, and so can what is
 * above it.
 *
 * dc_mount_count() is the reader: how many mountpoints are at or below @path,
 * or -ENOENT.  Under RCU alone: it takes no lock, waits for nothing and does
 * not go again.  THE GUARANTEE: the value was the count at an instant during
 * the call.
 *
 * dc_mount_find() hands back in *@id one mountpoint at or below @path and
 * returns 1, or returns 0 if there is none, -ENOENT.  Under RCU alone too; it
 * goes again when what it came down through moved under it.  What it hands
 * back was a mountpoint below @path at an instant during the call.
 *
 * dc_mount_check() counts again from the mountpoints and returns how many
 * counts are wrong, saying which on @stream (a FILE *, or NULL).  With nothing
 * else running, unless the engine is built with -DDC_TEST_MNT_CHECK_ONLINE.
 *
 * -DDC_MOUNT_INLINE is the other arm, dcache_mount_inline.h: the same
 * operations with the count kept in the dentry, where the kernel would have
 * it in the directory's inode.  No table and nothing to allocate; one lock
 * for those who change a count; and the count is added where a rename is
 * going before its commit and taken from where it was after, so that it is
 * never short and, for the length of one operation, may be too high.  There
 * dc_mount_count() returns a count that was not below the true one at an
 * instant during the call, and dc_mount_check() runs with everything else.
 *
 * -DDC_MOUNT_LANE is a third, dcache_mount_lane.h: the count in the dentry
 * again, and no lock of its own.  Who changes a count raises the lane of the
 * super block (below), so that nothing moves meanwhile.  dc_mount(),
 * dc_umount(), dc_mount_check(), and a rename or an exchange that takes a
 * count to another directory, may wait for a grace period: the caller holds
 * nothing that RCU protects across them.  So may dc_mount_find(), which looks
 * under RCU alone a few times first.
 */
#if (defined(DC_MOUNT_INLINE) || defined(DC_MOUNT_LANE)) && !defined(DC_MOUNT_COUNT)
# define DC_MOUNT_COUNT 1
#endif
int dc_mount(struct dcache *dc, const struct dc_path *path);
int dc_umount(struct dcache *dc, const struct dc_path *path);
long dc_mount_count(struct dcache *dc, const struct dc_path *path);
long dc_mount_find(struct dcache *dc, const struct dc_path *path, uint64_t *id);
long dc_mount_check(struct dcache *dc, void *stream);
const char *dc_mount_arm(void);
/*
 * Mounts and unmounts; moves and exchanges that took a count to another
 * directory; dentries that an operation froze for one; operations that worked
 * their counts out again because something had moved, and searches that went
 * again; looks of a removal that had to wait; counts that exist now.
 */
struct dc_mount_stats {
	unsigned long mounts, umounts, moves, frozen, again, find_again;
	unsigned long waits, counts;
};
void dc_mount_stats(struct dcache *dc, struct dc_mount_stats *st);

/*
 * ---- the lane of a super block: a lock that a move takes when asked -------
 *
 * What the kernel has rename_lock for, taken by a rename only while somebody
 * needs the renames of that super block held still.  A struct dcache is one
 * super block.  A rename or an exchange reads a flag, in the section of its
 * commit: down, it takes no lock; up, it takes the lock of the lane.  Who
 * needs the moves held still raises the flag and waits for a grace period,
 * after which every move is behind the lock; the flag comes down a grace
 * period after the last of them let go.  See dcache_sb_lane.h.  Only the
 * bucket lock engine, with -DDC_SB_LANE; -DDC_MOUNT_LANE and DC_SWEEP_EXACT
 * are what use it, and repro_lane.c and stress_dcache_lane.c its harnesses
 * (make check-lane).
 *
 * dc_sb_lane_raise() and dc_sb_lane_lower() are for the harnesses: the lane
 * raised as an operation raises it, and let go.  The caller holds nothing that
 * RCU protects across the first.
 *
 * Two arms, which dc_sb_lane_arm() names.  "gp": who raises the flag waits for
 * a grace period, and the flag comes down a grace period after the last let
 * go.  "count" (-DDC_SB_LANE_COUNT): a move counts itself in flight before it
 * reads the flag, who raises the flag waits for those counts to be zero, and
 * the flag comes down at once.  No grace period, so nothing above passes
 * through a quiescent state for the lane's sake, and the lane can be raised
 * where one cannot sleep; a move writes its own counter twice for it.
 */
#if (defined(DC_MOUNT_LANE) || defined(DC_SB_LANE_COUNT)) && !defined(DC_SB_LANE)
# define DC_SB_LANE 1
#endif
struct dc_sb_lane_stats {
	unsigned long raises;	/* times it was raised */
	unsigned long waited;	/* of those, how many waited for a grace period */
	unsigned long slow;	/* attempts of moves that took the lock */
	unsigned long restarts;	/* moves that raised it, and began again */
	unsigned long sweeps_locked;	/* sweeps that went again under the lock */
	unsigned long finds_locked;	/* searches for a mountpoint that did */
	int up;			/* it is up now */
};
const char *dc_sb_lane_arm(void);
void dc_sb_lane_raise(struct dcache *dc);
void dc_sb_lane_lower(struct dcache *dc);
void dc_sb_lane_stats(struct dcache *dc, struct dc_sb_lane_stats *st);
/* Test-only (-DDC_TEST_HOOKS): the lock of the lane, as an operation holds it. */
void dc_test_sb_lane_lock(struct dcache *dc);
void dc_test_sb_lane_unlock(struct dcache *dc);

/* ---- engine-independent path/qstr helpers (pure, inline) ---------------- */

/* FNV-1a over the name; the engine mixes this with the parent ptr for a bucket. */
static inline void dc_qstr_init(struct qstr *q, const char *name)
{
	uint32_t h = 2166136261u;
	size_t i = 0;

	for (; name[i] != '\0' && i < DC_NAME_MAX - 1; i++) {
		h ^= (unsigned char) name[i];
		h *= 16777619u;
	}
	q->hash = h;
	q->len = (uint32_t) i;
	memcpy(q->name, name, i);
	q->name[i] = '\0';
}

static inline int dc_qstr_eq(const struct qstr *a, const struct qstr *b)
{
	return a->hash == b->hash && a->len == b->len &&
	       memcmp(a->name, b->name, a->len) == 0;
}

/* ---- fold TRANSFER name guard (see DC_DEBUG_NAME_GUARD above) ----------- */
#ifdef DC_DEBUG_NAME_GUARD
#include <stdio.h>
#include <stdlib.h>

/* TRANSFER brackets: __d_name_xfer is odd exactly while the copy is in flight. */
#define DC_NAME_XFER_BEGIN(d)	do {					\
	__atomic_add_fetch(&(d)->__d_name_xfer, 1, __ATOMIC_RELEASE);	\
} while (0)
#define DC_NAME_XFER_END(d)	do {					\
	__atomic_add_fetch(&(d)->__d_name_xfer, 1, __ATOMIC_RELEASE);	\
} while (0)

static inline void dc_name_guard_fail(const void *d, unsigned long s0,
				      unsigned long s1, const char *what)
{
	fprintf(stderr,
		"NAME GUARD: %s read dentry %p's name across a fold TRANSFER "
		"(xfer %lu -> %lu).\nA reader reached a node that was NOT the "
		"indexed top and read its name -- the invariant the TRANSFER's "
		"plain copy rests on is broken.\n", what, d, s0, s1);
	abort();
}

/* Bracket a name MATCH.  @xfer is the same node's counter. */
static inline int dc_name_guard_eq(const struct qstr *iname,
				   const unsigned long *xfer,
				   const struct qstr *name, const void *d)
{
	unsigned long s0 = __atomic_load_n(xfer, __ATOMIC_ACQUIRE);
	int r = dc_qstr_eq(iname, name);
	unsigned long s1 = __atomic_load_n(xfer, __ATOMIC_ACQUIRE);

	if ((s0 & 1UL) || s0 != s1)
		dc_name_guard_fail(d, s0, s1, "match");
	return r;
}

/* Bracket a name COPY-OUT (readdir / walk hand the name to a caller). */
static inline void dc_name_guard_copy(struct qstr *dst, const struct qstr *iname,
				      const unsigned long *xfer, const void *d)
{
	unsigned long s0 = __atomic_load_n(xfer, __ATOMIC_ACQUIRE);
	unsigned long s1;

	*dst = *iname;
	s1 = __atomic_load_n(xfer, __ATOMIC_ACQUIRE);
	if ((s0 & 1UL) || s0 != s1)
		dc_name_guard_fail(d, s0, s1, "copy-out");
}

#define DC_INAME_EQ(d, name)						\
	dc_name_guard_eq(&(d)->d_iname, &(d)->__d_name_xfer, (name), (d))
#define DC_INAME_COPY(dst, d)						\
	dc_name_guard_copy((dst), &(d)->d_iname, &(d)->__d_name_xfer, (d))

#else  /* the shipped build carries none of this */
#define DC_NAME_XFER_BEGIN(d)	do { } while (0)
#define DC_NAME_XFER_END(d)	do { } while (0)
#define DC_INAME_EQ(d, name)	dc_qstr_eq(&(d)->d_iname, (name))
#define DC_INAME_COPY(dst, d)	do { *(dst) = (d)->d_iname; } while (0)
#endif

/*
 * Non-vacuity hooks.  MUTATE points name reads at the HOST instead of the top,
 * and hosts are exactly the nodes a fold TRANSFER writes, so the guard must fire
 * under churn.  A mutated build that SURVIVES a stress run is the bug: it means
 * the guard cannot see the thing it exists to see.
 *
 * The mutation has to sit on a path the harnesses actually run.  The first
 * attempt mutated only dc_readdir's callback copy -- which bench_dcache calls
 * with fn == NULL, so the mutated line was DEAD CODE and a passing run would
 * have "proved" a guard that had never been exercised: rule 4.3's trap, caught
 * by mutation-testing the mutation.  So the bucket-scan MATCH carries it too --
 * that one runs on every component of every lookup in every harness, and
 * "resolve the host, then compare its name" is the realistic shape of the
 * mistake this guard exists to catch.
 *
 * Defined for every build (not just guarded ones) so the shipped sources
 * compile: outside a MUTATE build both are the identity.
 */
#ifdef DC_DEBUG_NAME_GUARD_MUTATE
#define DC_READDIR_NAME_SRC(top, host)	(host)
#define DC_MATCH_NAME_SRC(d)		host_of_rcu(d)
#else
#define DC_READDIR_NAME_SRC(top, host)	(top)
#define DC_MATCH_NAME_SRC(d)		(d)
#endif

static inline void dc_path_reset(struct dc_path *p)
{
	p->ndepth = 0;
}

/* Append a component; returns 0 or -1 if the path is full. */
static inline int dc_path_push(struct dc_path *p, const char *name)
{
	if (p->ndepth >= DC_PATH_MAX)
		return -1;
	dc_qstr_init(&p->comp[p->ndepth++], name);
	return 0;
}

/* Parse "/a/b/c" (leading slash optional, no "." / "..") into components. */
static inline int dc_path_parse(struct dc_path *p, const char *path)
{
	char comp[DC_NAME_MAX];
	size_t n = 0;

	dc_path_reset(p);
	for (;; path++) {
		char c = *path;

		if (c == '/' || c == '\0') {
			if (n > 0) {
				comp[n] = '\0';
				if (dc_path_push(p, comp) != 0)
					return -1;
				n = 0;
			}
			if (c == '\0')
				return 0;
			continue;
		}
		if (n >= DC_NAME_MAX - 1)
			return -1;
		comp[n++] = c;
	}
}

#endif /* DCACHE_H */
