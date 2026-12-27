# hpscan: Bloom filter vs hash table vs sorted set for a hazard-pointer scan

**Status: prepared, gated, pilot-run only. The sweep has NOT been run.**

## The question

`rcu-txn` resolves "is this slot already in my write set?" with a Bloom filter
(`<urcu/rcu-txn-bloom.h>`). A hazard-pointer reclaimer asks a structurally
identical question — "is this retired pointer in the hazard snapshot?" — and the
literature answers it with a sorted array plus binary search (Michael 2004; and
that is verbatim what `perfbook/defer/hazptr.c` does), or with a hash table.

This experiment measures which of the three actually wins, on this machine, with
the honest build cost included — for **two** consumers whose answers differ:
Michael's inline scan at a fixed `r = 2H`, and a `call_hazptr` worker that takes
one snapshot per batch of deferred callbacks and so amortizes the build over an
arbitrarily large batch. The batch size inverts rankings, so it is a headline
axis rather than a footnote.

It also compares both against the structure a reclaimer **already has** — the
chain of per-thread hazard records — both scanned directly and used as the
confirm path behind a Bloom filter, which yields an exact answer with no second
structure at all.

It is a **standalone microbenchmark**. Nothing here is wired into a reclaimer:
the subject is the membership structure, and what a real scan pays around it
(reading remote hazard slots, chasing the retire list) is common to every arm
and would only add noise.

## What is actually being measured

One scan round:

1. **build** a membership structure over `n` hazard pointers, then
2. **query** it `r` times, once per retired node, then
3. throw the structure away.

Two properties of that shape drive every design decision here:

- **The build is amortized over `r` queries and nothing else.** Michael's retire
  threshold is `r ≈ 2n`, so a build costing `O(n log n)` is spread over only
  `2n` lookups. Any comparison that reports query cost alone answers a different
  question. Build and query are timed **separately** and both are reported, plus
  the headline `ns_per_cand = (build + r·query) / r`.
- **Queries are miss-dominated.** A retired node is rarely hazarded. That is the
  regime where the three differ most: a filter exits on the first clear bit, a
  binary search always pays its full `log2(n)` dependent loads, open addressing
  pays one probe. Hit rate is nevertheless a swept axis (panel C), because the
  two hybrid arms live or die by it.

### Two consumers, and the batch size is what separates them

Michael's inline scan fixes `r = 2H`: a thread that hits its retire threshold
scans on the spot. A **`call_hazptr` worker** — a thread that batches deferred
callbacks and runs each once its node is no longer hazarded — does not. It takes
**one snapshot per batch** and tests many callbacks against it, so `r` becomes a
policy knob, and the build divides by it.

That is an asymptotic separation, not a tuning difference:

| | per callback |
|---|---|
| build-once (sorted, hash, bloom) | `build/r + query` → decays to `query` |
| scan-per-callback (`list`, `padded`) | `O(n)`, flat, forever |

`O(n log n + r)` against `O(n·r)`. **It also inverts rankings**, which is why
panel B is the one to read first — see the pilot below, where `sorted-inline`
goes from 1.7× worse than `hash` to 1.4× better as the batch grows, because the
sort is all build and the table is all query.

Two constraints bound how much amortization can actually be bought, and both
belong in any conclusion drawn from that panel:

- **A snapshot only licenses freeing nodes retired *before* it was taken.** A
  node retired afterwards may be held by a reader that acquired its reference
  before the retirement, so it must wait for the next snapshot — a `call_rcu`
  style eligible/too-new split. The eligible batch per round is therefore
  bounded by *retire rate × snapshot interval*.
- **A bigger batch is strictly more deferred memory.** `r` is bought with nodes
  held un-freed, so the useful output is a curve of cost against batch size with
  that memory stated beside it, not a single winner.

The harness reports two amortization columns for this: `build%` (how much of
*this* scan was build) and `r_amort` (the batch size at which the build stops
dominating — build cost equals total query cost). Read `r_amort` only beside
`ns_per_cand`: it is a ratio of two costs, so an arm with a slow query flatters
itself — `sorted-libc`'s build looks well amortized purely because its `bsearch`
is expensive. Small `r_amort` means "the build stops mattering early", never
"this arm is fast".

There is also a second-order effect the static hit-rate axis cannot reproduce.
A batching worker **carries failures forward**: a node still hazarded stays in
the batch for the next round, so the batch is not a fresh sample of the retire
stream — it is enriched in *hot* nodes, and its hit rate is therefore higher
than the stream's. Panel C brackets the range; reproducing the steady state
itself would need a reader hold-time distribution, which would be invented
rather than measured, so it is deliberately out of scope.

### Why a Bloom filter is admissible here at all

It is one-sided, and for this consumer the one side is the safe one. A false
positive says "hazarded" for a node that is not, which defers the free to a
later scan. A false *negative* would free a node under a live reference — and
the filter never produces one. This is the same asymmetry the RYW filter relies
on, pointed the other way: there a false positive costs a write-set find, here
it costs **memory**.

So `fp` is a first-class result column, not a footnote, and it means:

| `fp` | consequence for a reclaimer |
|---|---|
| small | `fp × freeable` nodes carried to the next scan; bounded, cheap |
| → 1 | **nothing is ever freed** — unbounded retention, not slow reclaim |

The second row is why filter width is sized **per element** here (`--bloom-bpe`)
rather than fixed. A fixed 1024-bit filter — the urcu default, which is correct
for its own consumer — saturates as `n` grows: at `n = 8192, k = 3` the fill
factor is `1 - e^{-24} ≈ 1`. Panel D measures exactly that, because a port that
inherited the fixed width would inherit a memory leak, and it would not show up
as a slow benchmark.

## The arms

| arm | what it is | why it is here |
|---|---|---|
| `linear` | no build at all; branchless scan of the flat snapshot per query | the zero-build control. If nothing beats it at realistic `n`, that is the answer. Not a strawman — real reclaimers do this. |
| `list` | no build, no snapshot; walk the **record chain** per query | the shared storage a reclaimer already has, in Michael's shape. Every other arm is handed a flat snapshot; this is what you pay if you never build one. |
| `padded` | no build, no snapshot; scan the **padded flat array** in place | the same idea over perfbook's shape: no pointer chase, but one pointer per 64-byte line |
| `sorted-libc` | `qsort()` + `bsearch()`, callback comparator | Michael's original, exactly as `perfbook/defer/hazptr.c` writes it |
| `sorted-inline` | inlined quicksort + branchless binary search with prefetch | so a "sorted loses" verdict cannot be blamed on qsort's callback |
| `sorted-radix` | 6-pass LSD radix sort, `O(n)`, no comparisons | the sort that should overtake quicksort as `n` grows |
| `hash` | open addressing, linear probing, load 0.5, NULL sentinel | the other textbook answer. The clearing `memset` **is** counted as build. |
| `bloom` | the filter, `k` bits, double hashed | the subject. Inexact — `fp` is its error. |
| `bloom-sorted` | filter as prefilter, binary search confirms | **exact**, with an `O(1)` miss path |
| `bloom-hash` | filter as prefilter, hash probe confirms | **exact**, with an `O(1)` miss path |
| `bloom-list` | filter as prefilter, **chain walk** confirms | **exact** with *no second structure at all*: the filter is built by the one walk a scan must do anyway, and an FP is resolved against that same chain |
| `bloom-padded` | filter as prefilter, **in-place array scan** confirms | the same, over perfbook's storage |

Every arm derives its index from one shared avalanche (`hp_mix64`), so hash
quality is a constant of the experiment and cannot be confounded with structure.

### The shared storage has two real shapes, and both are modelled

Hazard pointers do not live in the dense array the other arms are handed — that
array is stage 1's *output*, a thread-private snapshot. The shared storage is
either:

- **chain** — Michael 2004: a lock-free list of per-thread records of `K` slots.
  Dynamic thread counts need this. Scanning it is a pointer chase.
- **padded-flat** — `perfbook/defer/hazptr.c`: one array `HP[K * NR_THREADS]`,
  every entry `__attribute__((aligned(CACHE_LINE_SIZE)))` so owners writing
  their own slots do not false-share. No chase, but **one pointer per 64-byte
  line** — an eighth of the snapshot's density, which is much of why stage 1
  compacts at all.

And in both, the sort is on the **private snapshot**, never in place: the shared
slots are concurrently written by their owners, so sorting them would mean the
scanner overwriting other threads' hazard pointers. `plist` is `static __thread`,
`malloc`ed once and reused across scans; `qsort` sorts that copy. The copy is
mandatory, not an optimization.

Both layouts are built **favourably**, so a verdict against them is not a
verdict against a strawman: one cacheline-aligned block (where separate
`malloc`s would scatter the records), and by default every slot occupied.
`--slot-fill` moves the last one, and it is the axis that matters most — a real
hazard array is sized for the maximum thread count and is mostly NULL, and an
in-place scan walks those lines for nothing.

### The confirm path decides the filter width

The four hybrids differ in what a false positive *costs*: one probe
(`bloom-hash`), a `log2(n)` search (`bloom-sorted`), or **a full `O(n)` walk of
the shared storage** (`bloom-list`, `bloom-padded`). So the expected extra work
per query is `fp·1`, `fp·log n`, and `fp·n` — and wanting that last one to stay
`O(1)` pushes the storage-confirm arms toward `fp ≈ 1/n`, i.e. materially more
bits per element than the others want. This is why panel D runs to 128 bits per
element: a sweep stopping at the usual 16 finds one optimum and misses the
other.

## Axes and the reference point

Reference point: `n = 512`, `r/n = 2`, `hit = 0.001`, `dist = malloc`,
`resident = hot`, `bpe = 16`, `k = 3`, 16 scenarios, 7 reps.

| panel | axis | values |
|---|---|---|
| A | `n`, hazard slots | 8 … 8192 (realistic band on this 384-thread box: ~128–3072) |
| B | `r/n`, retire batch per hazard slot | 0.5, 1, 2, 4, 8, 32, 128 |
| C | hit rate | 0, 0.001, 0.01, 0.1, 0.5, 1.0 |
| D | filter sizing | `bpe` ∈ {2,4,8,16,32,64,128} × `k` ∈ {1,2,3,4}, plus the **fixed** 1024-bit urcu width |
| E | address distribution | `malloc` (realistic), `slab` (clustered), `random` (uniform control) |
| F | residency | `hot`, `batch`, `cold` (and an L3-busting cold) |
| G | shared storage shape | `K` ∈ {1,2,4,8,16} per record; chain order `seq` / `shuffled`; occupancy `slot-fill` ∈ {1.0, 0.5, 0.25, 0.1} |

## Hypotheses, and what would falsify each

Written down before the sweep so the sweep can refute them.

1. **The scan is build-bound at realistic `r/n`.** The ranking at `r/n ≈ 2` is a
   ranking of build costs, not query costs.
   *Falsified if* `r · query` dominates `build` across panel A at `r/n = 2`.
2. ~~**The textbook sorted set is the worst of the three, everywhere in the
   realistic band.**~~ **Already falsified by a pilot point, before the sweep.**
   It holds at Michael's `r/n = 2`, but in the batching regime `sorted-inline`
   (8.29 ns) beats `hash` (11.34) at `r/n ≥ 128` — the sort is all build and
   amortizes away, the table is all query and does not. `bloom` still wins both.
   The surviving claim is narrower: *`sorted-libc`'s callback comparator makes
   it the worst arm at every point*, and that is what panels A and B now test.
3. **Bloom beats hash only above a crossover in `n`**, where the filter's fixed
   footprint stays cache-resident and the table does not.
   *Falsified if* one wins across all of panel A, i.e. there is no crossover.
4. **Exactness is nearly free**: a bloom hybrid costs little over bare `bloom`,
   so a reclaimer need not accept retention to get the filter's miss path.
   *Falsified if* the gap is large enough that retention is worth buying.
4b. **And exactness needs no second structure**: at a filter width sized for the
   chain-walk confirm cost, `bloom-list` catches `bloom-hash` — buying the
   hash table back with filter bits, which are ~4× cheaper per element.
   *Falsified if* `bloom-list` stays behind `bloom-hash` at every width in
   panel D.
5. **A fixed-width filter is a memory-safety bug, not a tuning choice**: `fp → 1`
   as `n` grows past the width.
   *Falsified if* `fp` stays bounded at `n = 8192` with 1024 bits.
6. **A zero-build control wins below some small `n`.**
   *Falsified if* none of `linear`, `list`, `padded` wins any point of panel A.
7. **The shared storage is a materially worse scan target than the snapshot it
   would produce** — the chain for its pointer chase, the padded array for its
   1-pointer-per-line density.
   *Falsified if* `list` or `padded` tracks `linear` within noise across panel A.
8. **Occupancy is what kills scanning in place.** At the realistic case of an
   array sized well above the running thread count, the in-place arms degrade
   in proportion to `1/slot_fill` while every snapshot arm is unaffected.
   *Falsified if* panel G's `slot-fill` sweep leaves them flat.

## Gates

Built to `experiments/dcache/REVIEW.md` §4. Every one of these can fail the run.

- **Fidelity (rule 1).** The runtime-width filter is asserted, per run, to answer
  bit-for-bit what the shipping `<urcu/rcu-txn-bloom.h>` answers at the header's
  own `WORDS`/`K` — so the bloom column measures *that code*, not a lookalike.
  `sorted-libc` is the reference implementation read from `perfbook`, with the
  one change of a 3-way comparator (perfbook's pointer subtraction is undefined
  on overflow); that cannot favour the arm.
- **Answer gate (rule 2).** Every arm's answer set is compared per candidate
  against a reference computed independently of all of them. Exact arms must
  agree exactly (count *and* xor-checksum); `bloom` must be a strict **superset**.
  A false negative aborts the run with a nonzero exit instead of printing a
  throughput.
- **Non-vacuity (rule 3).** `--self-test` drops elements from every arm's build,
  which manufactures precisely the false negative the gate exists to catch, and
  asserts that all 8 gates fire — and that the unmutated control passes. The
  scenario used is exhaustive (every hazard value is queried), because with a
  random candidate draw the mutation only fires by luck. `run_sweep.sh` refuses
  to sweep if the self-test fails. The per-config `# paid:` line prints what the
  timed path actually did, and a configuration that asks for a nonzero hit rate
  but generates no hits aborts rather than publishing a null.
- **Interleaving and spread (rule 5).** Arms are measured rep-by-rep in one
  process, and the `spread` column — `(max−min)/median` over reps — is printed
  for every number. Nothing but build and query is inside the timed region.
- **Pinning (rule 4).** The process pins before it allocates, so first-touch
  placement is local and stays that way.

## Two harness artifacts already found and closed

Both were found by the spread column, not by reading the results. Both would
have inverted a verdict.

1. **A short scenario ring lets the branch predictor memorize the sort inputs.**
   With 4 distinct scan inputs cycled, `sorted-inline`'s build read **18.0 µs**
   at `n = 2048`; with 16 it reads **56.6 µs** — a 3.2× fictitious speedup.
   `perf` attributes it exactly: 689 k branch-misses at 4 scenarios vs 3.42 M at
   16, with L1-dcache misses flat (1.16 M vs 1.42 M). It is flat from 8
   scenarios up. The branchless arms (radix, the binary search, the filter)
   never showed it — so the artifact silently favoured **precisely the structure
   the literature recommends**. Default is now 16, and below 8 the harness warns.
2. **Arm-major measurement order.** Measuring all reps of one arm before moving
   to the next gave each arm its own window and produced reproducible per-arm
   spreads of 0.86 and 0.36 of the median while neighbouring arms read 0.003.
   Interleaved, every spread is ≤ 0.09. This is rule 5's "the only reliable A/B
   is interleaved reps in one session", and it was invisible until the spread
   was printed.
3. **A "branchless so it vectorizes" control that did not vectorize.** `linear`
   was first written as a branchless OR-reduction on the reasoning that a miss
   scans everything anyway. At this repo's `-O2` gcc does **not** auto-vectorize
   that reduction — the disassembly is scalar `cmp/sete/or`, no `ymm` — so the
   form only added uops to a loop whose branch is perfectly predicted at a 0.1%
   hit rate. It cost the *dense* control 67.6 ns/candidate at n=128 where the
   same scan with an early exit costs 36.4, i.e. the control was losing to the
   64-byte-strided `padded` arm it should dominate by 8×. The tell was an
   ordering that made no physical sense; the fix was to read the generated code.
4. **Calibration collapsing to one round.** When a single round already exceeds
   the batch target — the no-build arms at large `n`, where one round is
   milliseconds — the round count came out as 1, so each rep was a single shot
   of one scenario: no averaging, no ring coverage, and rep spreads near 1.0
   that read as an unstable *arm* rather than an unsampled *measurement*. With
   a partial ring it was worse than noise: reps sampled different scenarios, and
   scenarios differ in cost, so the chain arm showed a 14% spread with a median
   stable to 0.06%. The floor is now the whole ring, which also keeps every rep
   above the 8-input memorization threshold from artifact 1. Priming is the
   whole ring too, which removed a visible settling trend across the first reps.

Because transients on a shared box are real, the harness now **flags its own
suspect rows**: any arm whose rep spread exceeds 0.25 prints a warning naming
the configuration, so a sweep identifies what to re-run without anyone reading
down a column.

## Running it

```sh
cd experiments/hpscan
make            # needs only <urcu/rcu-txn-bloom.h>; nothing links liburcu
make check      # the gate mutation test -- run this first, it must pass
make pilot      # two smoke points
./run_sweep.sh > hpscan.tsv          # the full sweep
./run_sweep.sh A D > partial.tsv     # named panels only
```

`./bench_hpscan --help` lists every knob. Useful ones: `--dump-reps` (print
every repetition, not just the median), `--arms` (comma-separated subset),
`--drop N` (mutate every build; the gate must then fire), `--cpu N`, and for
the shared storage `--list-slots K`, `--list-order seq|shuffled`,
`--slot-fill F`.

Reading a row: `build_ns` is per scan, `query_ns` is per candidate,
`ns_per_cand` is the headline (build amortized over the batch), `fp` is the
filter's false-positive rate from an independent 65536-probe sample — it needs
its own sample, since at `r = 2n` and a sub-percent rate the measured batch
contains a handful of events and the column would swing on Poisson noise alone.

## Preliminary pilot (a few points, not the sweep)

`ns_per_cand`, `dist=malloc`, `r/n=2`, `hit=0.001`, hot, `bpe=16`, `k=3`,
`slot-fill=1.0`, `K=2`:

| arm | n=128 | n=512 | n=2048 |
|---|---|---|---|
| `hash` | **3.41** | 6.77 | 14.71 |
| `bloom` (inexact) | 3.61 | **3.63** | **5.08** |
| `bloom-padded` | 4.13 | 5.15 | 12.52 |
| `bloom-hash` | 4.58 | 4.96 | 8.50 |
| `bloom-list` | 4.64 | 6.30 | 15.71 |
| `bloom-sorted` | 6.56 | 14.05 | 19.72 |
| `sorted-inline` | 9.28 | 17.64 | 24.84 |
| `sorted-radix` | 13.08 | 12.27 | 14.45 |
| `sorted-libc` | 29.51 | 72.48 | 88.21 |
| `linear` | 36.39 | 144.7 | 572.5 |
| `padded` | 37.64 | 147.8 | 1115.7 |
| `list` | 105.1 | 408.9 | 1660.1 |

The three no-build arms order exactly as their layouts predict, and the reason
is visible in *where* they separate: `padded` ties the dense `linear` scan while
both fit in L1 (n=128, n=512) and falls to 2× behind once the 64-byte stride
pushes it out (n=2048, 128 KiB vs 16 KiB). `list` pays its pointer chase
throughout, ~2.9×.

### Amortization, `n=512`, `ns_per_cand`

The `call_hazptr` axis, and the reason panel B is the one to read first:

| `r/n` | `bloom` | `bloom-hash` | `sorted-inline` | `hash` | `padded` | `list` |
|---|---|---|---|---|---|---|
| 2 | 3.61 | 4.67 | 16.95 | **9.70** | 151 | 373 |
| 16 | 4.03 | 4.41 | 9.69 | 11.73 | 151 | 411 |
| 128 | 3.94 | 4.06 | **8.44** | 11.42 | 147 | 406 |
| 1024 | 3.91 | 3.98 | **8.29** | 11.34 | 148 | 406 |

`sorted-inline`'s build share falls 21.6% → 0.1% across that range; `list` and
`padded` are flat to within noise, because there is nothing to amortize. The
`hash` column *rises* — at `r/n = 2` the candidate array is L1-resident, and by
`r/n = 1024` it is a 4 MiB stream, so random probing into the table competes
with it. That degradation is common to every arm (the filter's query doubles
too, 1.98 → 3.91); it is the batch itself, not the structure.

`r_amort` at this point — the batch size at which each build stops dominating —
is 85–110 candidates for `hash`, ~275–770 for `sorted-inline`, ~430 for `bloom`,
~700 for `bloom-hash`. So on this machine a worker batching even a few thousand
callbacks is already past every structure's build cost, and the ranking is
purely a query-cost ranking.

### Filter width at `n=2048`

The one thing here that already looks like a design answer:

| `bpe` | `fp` | `bloom` | `bloom-hash` | `bloom-list` |
|---|---|---|---|---|
| 8 | 3.0e-2 | 7.79 | 11.27 | 63.90 |
| 16 | 4.7e-3 | 5.02 | 8.05 | 15.51 |
| 32 | 8.1e-4 | 4.24 | 5.81 | 6.60 |
| 64 | 8e-5 | 3.90 | 4.93 | **5.05** |
| 128 | 3e-5 | 3.72 | 4.77 | 4.94 |

That column is the `fp·n` cost model made visible, and it is attributable: at
`bpe=16` the query sits 10.84 ns above bare `bloom`, and `10.84 / fp = 2210 ns`
≈ one full chain walk. Widen the filter and the term vanishes — by `bpe=64` an
exact answer with **no second structure** costs 5.05 against `bloom-hash`'s
4.93, on a 16 KiB filter where the hash arm needs a 32 KiB table plus a 16 KiB
snapshot.

And the occupancy axis, `n=2048`, `ns_per_cand`:

| `slot-fill` | `padded` | `list` | `bloom-padded` |
|---|---|---|---|
| 1.0 | 1116 | 1650 | 11.3 |
| 0.25 | 4540 | 6441 | 34.0 |
| 0.1 | 13722 | 16023 | 96.5 |

An array sized for 10× the running threads — an ordinary deployment — costs the
in-place arms 12×, and it reaches `bloom-padded` too, whose FP confirm walks
those empty lines. Any "just scan the shared slots" design has to answer this.

A few points on one machine is not a result. Do not quote these.

## What this deliberately does not measure

- **Stage 1** (reading other threads' hazard slots — remote, possibly
  contended) and **retire-list traversal** (a pointer chase over the retired
  nodes). Identical for every arm — with one asymmetry stated rather than
  hidden: the `list` arms do not need stage 1 at all, and `bloom-list`'s build
  walks the chain, so it is charged a traversal the array arms are handed for
  free. `bloom` is the same filter built from a flat array, so the pair brackets
  what that traversal costs (measured: ~1 µs at n=2048, 7.3 vs 8.3 µs).
- **Per-thread footprint**, which is arithmetic rather than measurement but is a
  real design input: at `n = 3072` the hash table is 64 KiB *per scanning
  thread*, the sorted copy 24 KiB, the filter at 16 bpe 6 KiB (at 64 bpe,
  24 KiB). Times 384 threads, that is 24 MiB vs 9 MiB vs 2.3 MiB. The list arms
  add nothing at all: the chain is not per-scanner.
- **Sort-both-and-merge**, the other classic sorted formulation: sort `H` *and*
  the retire batch, then merge in `O(n + r)` instead of `r` binary searches.
  Excluded on arithmetic — at `r = 2n` it must sort an array twice the size to
  avoid searches that cost `log2(n)` each, and the pilot's numbers put that
  well behind. Worth implementing only if the sorted family ever looks
  competitive at `r/n < 1`, where it is strongest.
- **Concurrency.** The scan is a thread-local operation; what threads share is
  cache and memory bandwidth, which this single-threaded harness does not model.
