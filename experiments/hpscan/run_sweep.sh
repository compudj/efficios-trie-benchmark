#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# The hpscan sweep.  Emits one TSV row per (panel, arm, configuration) on
# stdout; progress goes to stderr.  Each panel isolates ONE axis and holds the
# rest at the reference point, so a ranking that flips can be attributed to the
# axis that flipped it.
#
#   A  size        n, the number of hazard slots -- the primary axis
#   B  batch       r/n, callbacks per snapshot: how far the build amortizes.
#                  THE axis for a call_hazptr worker, and it inverts rankings
#   C  hit         fraction of candidates genuinely hazarded
#   D  filter      bloom bits-per-element and k, including the FIXED urcu width
#   E  address     pointer distribution: real malloc, slab, uniform control
#   F  residency   hot / batch / cold
#   G  storage     shared hazard-slot shape: K per record, chain order, occupancy
#
# Usage: ./run_sweep.sh > hpscan.tsv
#        ./run_sweep.sh A C > partial.tsv     # only the named panels

set -u

BENCH=${BENCH:-./bench_hpscan}
REPS=${REPS:-7}
CPU=${CPU:-}
PIN=""
[ -n "$CPU" ] && PIN="--cpu $CPU"

[ -x "$BENCH" ] || { echo "build first: make" >&2; exit 1; }

# The gate must be shown capable of failing before anything it certifies is
# published (experiments/dcache/REVIEW.md rule 3).
if ! "$BENCH" --self-test >/dev/null; then
	echo "self-test FAILED -- refusing to sweep" >&2
	exit 1
fi

want() {
	[ $# -eq 0 ] && return 0
	local p=$1; shift
	for a in "$@"; do [ "$p" = "$a" ] && return 0; done
	return 1
}

run() {
	local panel=$1; shift
	echo "  $panel: $*" >&2
	# shellcheck disable=SC2086
	"$BENCH" --tsv --reps "$REPS" $PIN "$@" | sed "s/^/$panel\t/" || exit 1
}

printf 'panel\tarm\tn\tr\thit\tdist\tresident\tlist_slots\tlist_order\tslot_fill\tbloom_bits\tbpe\tk\tbuild_ns\tbuild_ns_per_elem\tquery_ns\tns_per_cand\tbuild_share\tr_amort\tfp\tspread\n'

SEL=("$@")

# ---- A: size ---------------------------------------------------------------
# n = threads * hazard-slots-per-thread.  On this machine (384 hw threads) the
# realistic band is roughly 128 .. 3072; the tails are there to show where the
# curves cross, not because a reclaimer would run there.
if want A "${SEL[@]}"; then
	for n in 8 16 32 64 128 256 512 1024 2048 4096 8192; do
		run A --n $n --ratio 2 --hit 0.001
	done
fi

# ---- B: batch amortization -------------------------------------------------
# Michael's inline scan fixes r = 2H.  A call_hazptr worker does NOT: it takes
# one snapshot per batch and runs many callbacks against it, so r is a policy
# knob bounded by (retire rate * snapshot interval) and paid for in deferred
# memory.  Over that range the build-once arms cost build/r + query, decaying to
# their query cost, while the no-build arms sit flat at O(n) forever -- an
# asymptotic separation, not a tuning difference.
#
# This panel is where rankings invert, so it is the one to read first.  Measured
# already at n=512: sorted-inline is 1.7x WORSE than hash at r/n=2 and 1.4x
# BETTER by r/n=128, because the sort is all build and the table is all query.
#
# r is capped at 512Ki candidates: past that the pool dominates memory (the
# harness refuses the config rather than being OOM-killed mid-sweep).
if want B "${SEL[@]}"; then
	for n in 64 512 2048; do
		for ratio in 0.5 1 2 4 8 32 128 512 2048 8192; do
			r=$(python3 -c "print(int($n * $ratio))")
			[ "$r" -gt 524288 ] && continue
			[ "$r" -lt 1 ] && continue
			run B --n $n --ratio $ratio --hit 0.001
		done
	done
fi

# ---- C: hit rate -----------------------------------------------------------
# A hazarded retired node is rare, but the rate decides how often each arm
# leaves its fast miss path -- and for the two hybrids it decides everything.
if want C "${SEL[@]}"; then
	for hit in 0 0.001 0.01 0.1 0.5 1.0; do
		run C --n 512 --ratio 2 --hit $hit
	done
fi

# ---- D: filter sizing ------------------------------------------------------
# The knob that decides whether a filter is admissible at all: fp is retention,
# and a filter that saturates retains everything.  bpe 0 selects the FIXED
# 1024-bit urcu default, which is the shape a naive port would inherit.
#
# The range runs to 128 bits per element because the arms do not want the same
# width: a false positive costs bloom-hash one probe but costs bloom-list and
# bloom-padded a full O(n) walk of the shared storage, so the optima are far
# apart and a sweep stopping at the usual 16 would find only one of them.
if want D "${SEL[@]}"; then
	for n in 128 512 2048 8192; do
		for bpe in 2 4 8 16 32 64 128; do
			for k in 1 2 3 4; do
				run D --n $n --ratio 2 --hit 0.001 \
					--bloom-bpe $bpe --bloom-k $k \
					--arms bloom,bloom-hash,bloom-list,bloom-padded,bloom-padded
			done
		done
		run D --n $n --ratio 2 --hit 0.001 --bloom-bpe 0 \
			--bloom-words 16 --bloom-k 3 \
			--arms bloom,bloom-hash,bloom-list,bloom-padded
	done
fi

# ---- E: address distribution -----------------------------------------------
if want E "${SEL[@]}"; then
	for dist in malloc slab random; do
		for n in 128 2048; do
			run E --n $n --ratio 2 --hit 0.001 --dist $dist
		done
	done
fi

# ---- F: residency ----------------------------------------------------------
# The 4 MiB default pollution buffer evicts L1 and L2 but not this machine's
# 32 MiB L3 slice; the last row busts L3 too, for the pessimistic bound.
if want F "${SEL[@]}"; then
	for n in 128 2048; do
		for res in hot batch cold; do
			run F --n $n --ratio 2 --hit 0.001 --resident $res
		done
		run F --n $n --ratio 2 --hit 0.001 --resident cold \
			--pollute-kb 65536
	done
fi

# ---- G: shared hazard-slot storage -----------------------------------------
# Only the four no-snapshot arms (list, padded, bloom-list, bloom-padded) can
# move here; the rest read from the dense snapshot and are the standing "did the
# machine move" control for this panel.
#
#   --list-slots   K per record: the chain's walk-length divider (perfbook = 2)
#   --list-order   whether the prefetcher can follow the chain at all
#   --slot-fill    occupancy.  1.0 is the favourable default; a real hazard
#                  array is sized for the maximum thread count and is mostly
#                  NULL, and an in-place scan walks those lines for nothing --
#                  so this is the axis on which "just scan the shared slots"
#                  either survives contact with a real deployment or does not.
if want G "${SEL[@]}"; then
	for n in 128 2048; do
		for k in 1 2 4 8 16; do
			run G --n $n --ratio 2 --hit 0.001 --list-slots $k
		done
		for order in seq shuffled; do
			run G --n $n --ratio 2 --hit 0.001 --list-order $order
		done
		for fill in 1.0 0.5 0.25 0.1; do
			run G --n $n --ratio 2 --hit 0.001 --slot-fill $fill
		done
	done
fi

echo "sweep done" >&2
