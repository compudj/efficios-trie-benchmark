/*
 * LD_PRELOAD library which records the time of each round of bench_one_st,
 * and hardware counters over the same interval.
 *
 * bench_one_st calls clock_gettime(CLOCK_MONOTONIC) before and after each
 * round.  This library prints one line for each interval between two
 * successive calls of the main thread, if it is longer than 30 ms.  So it
 * also prints the build and the warmup.  It misses a round of 1M keys which
 * takes less than 30 ns per key.
 *
 * Environment:
 * - ROUNDOUT: path of the output file.  It must be set.
 * - ROUNDPMU=1: also read the counters.  By default, only the times.
 *
 * Fields of a line:
 *   <call number> <ns> [<group> <valid> <5 counters>] t<end time in ns>
 * <group> is an index in ev[].  Successive rounds use successive groups.
 * <valid> is 1 if the counters ran during the whole interval.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define G 4
#define E 5
/*
 * Raw events of AMD Zen 4 (EPYC 9654).  The codes mean something else on other
 * CPUs.  The first event of each group is the cycle count.
 */
static const uint64_t ev[G][E] = {
	/* Instructions; demand fills from L3, from local DRAM; L2 misses. */
	{ 0x76, 0xc0, 0x243, 0x843, 0x964 },
	/*
	 * L2 prefetches which missed the L2 and the L3, by type: stream, next
	 * line, burst, stride.
	 */
	{ 0x76, 0x172, 0x272, 0x872, 0x1072 },
	/* Same event: L1 stream, L1 stride, L1 region, L2 up/down. */
	{ 0x76, 0x2072, 0x4072, 0x8072, 0x472 },
	/*
	 * All hardware prefetches: missed the L3, hit the L3, hit the L2.
	 * Software prefetches filled from local DRAM.
	 */
	{ 0x76, 0xff72, 0xff71, 0xff70, 0x859 },
};
static int fd[G][E], on = -1, cur;
static unsigned int idx;
static int (*real)(clockid_t, struct timespec *);
static uint64_t last, b[3 + E];
static FILE *out;
int clock_gettime(clockid_t c, struct timespec *ts)
{
	if (!real)
		real = dlsym(RTLD_NEXT, "clock_gettime");
	if (syscall(SYS_gettid) != getpid() || c != CLOCK_MONOTONIC)
		return real(c, ts);
	if (on < 0) {
		on = getenv("ROUNDPMU") && atoi(getenv("ROUNDPMU"));
		out = fopen(getenv("ROUNDOUT"), "w");
		for (int g = 0; on && g < G; g++)
			for (int e = 0; e < E; e++) {
				struct perf_event_attr p = { .type = PERF_TYPE_RAW, .size = sizeof(p),
					.config = ev[g][e], .disabled = !e, .exclude_kernel = 1, .exclude_hv = 1,
					.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING };
				fd[g][e] = syscall(SYS_perf_event_open, &p, 0, -1, e ? fd[g][0] : -1, 0);
				if (fd[g][e] < 0) { perror("perf_event_open"); exit(9); }
			}
	}
	struct timespec n;
	real(c, &n);
	uint64_t now = n.tv_sec * 1000000000ULL + n.tv_nsec;
	if (on && idx) {
		ioctl(fd[cur][0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
		if (read(fd[cur][0], b, sizeof(b)) != sizeof(b)) exit(9);
	}
	if (idx && now - last > 30000000) {
		fprintf(out, "%u %lu", idx, now - last);
		if (on) {
			fprintf(out, " %d %d", cur, b[1] == b[2]);
			for (int e = 0; e < E; e++) fprintf(out, " %lu", b[3 + e]);
		}
		fprintf(out, " t%lu\n", now); fflush(out);
	}
	idx++;
	if (on) {
		cur = (idx / 2) % G;
		ioctl(fd[cur][0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
		ioctl(fd[cur][0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
	}
	real(c, ts);
	last = ts->tv_sec * 1000000000ULL + ts->tv_nsec;
	return 0;
}
