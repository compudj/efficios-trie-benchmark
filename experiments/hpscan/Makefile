# experiments/hpscan/Makefile -- bloom vs hash vs sorted set for a hazard-
# pointer scan.
#
# The only dependency is the header under test, <urcu/rcu-txn-bloom.h>, which is
# standalone (stdint.h and nothing else).  Nothing links against liburcu, so
# this builds even if urcu-txn-build/ has never been configured -- but the
# header must exist, so run `make urcu-txn` at the repo root once if the include
# path below is empty.
#
# Usage:
#   make            # build bench_hpscan
#   make check      # build + run the gate mutation test (must pass)
#   make pilot      # a two-point smoke run at the default configuration
#   make sweep      # the full sweep -> hpscan.tsv (long)

URCU_TXN_BUILD ?= $(abspath ../../urcu-txn-build)
URCU_TXN_INC   := $(URCU_TXN_BUILD)/include

CC       ?= gcc
OPTFLAGS ?= -O2 -DNDEBUG -march=native
CFLAGS   := $(OPTFLAGS) -Wall -Wextra
CPPFLAGS := -I$(URCU_TXN_INC)

.PHONY: all check pilot sweep clean

all: bench_hpscan

bench_hpscan: bench_hpscan.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $<

# The gate must be shown to be able to fail before any number it certifies is
# worth reading (experiments/dcache/REVIEW.md rule 3).
check: bench_hpscan
	./bench_hpscan --self-test

pilot: bench_hpscan
	./bench_hpscan --n 128 --ratio 2 --hit 0.001
	./bench_hpscan --n 2048 --ratio 2 --hit 0.001

sweep: bench_hpscan
	./run_sweep.sh > hpscan.tsv

clean:
	rm -f bench_hpscan hpscan.tsv
