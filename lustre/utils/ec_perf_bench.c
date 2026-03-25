// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Ronnie Sahlberg, Whamcloud. All rights reserved.
 */
/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Author: Ronnie Sahlberg <rsahlberg@whamcloud.com>
 */

/*
 * - ec_perf_bench is a tool to benchmark the erasure code computation speed.
 */

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/lustre/erasure_code.h>

#ifdef LUSTRE_EC_GFNI
#include "gfni_dispatch.h"
#endif

enum {
	EC_OPT_EC = 256,
	EC_OPT_CPUS,
	EC_OPT_CORE_TYPE,
	EC_OPT_RT,
	EC_OPT_ERROR_ON,
};

enum core_type {
	CORE_BIG,
	CORE_LITTLE,
};

static const char * const core_type_names[] = {
	[CORE_BIG]	= "big",
	[CORE_LITTLE]	= "little",
};

/* CPUs the process may run on, with their core type and physical core */
static cpu_set_t allowed_cpus;
static unsigned char cpu_type[CPU_SETSIZE];
static int cpu_core[CPU_SETSIZE];
static bool cpu_hybrid;
static const char *cpu_type_source;

static atomic_int quit;	/* Flag to stop the computing threads */
static pthread_barrier_t start_barrier;

/* Command line options */
static struct option long_opts[] = {
	{ .val = EC_OPT_EC, .name = "ec",	.has_arg = required_argument },
	{ .val = EC_OPT_CPUS, .name = "cpus",	.has_arg = required_argument },
	{ .val = EC_OPT_CORE_TYPE, .name = "core-type",
	  .has_arg = required_argument },
	{ .val = EC_OPT_RT, .name = "rt",	.has_arg = no_argument },
	{ .val = EC_OPT_ERROR_ON, .name = "error-on",
	  .has_arg = required_argument },
	{ .val = 'a',	.name = "affinity",	.has_arg = no_argument },
	{ .val = 'h',	.name = "help",		.has_arg = no_argument },
	{ .val = 'i',	.name = "interval",	.has_arg = required_argument },
	{ .val = 'k',	.name = "dstripes",	.has_arg = required_argument },
	{ .val = 'p',	.name = "pstripes",	.has_arg = required_argument },
	{ .val = 'r',	.name = "runtime",	.has_arg = required_argument },
	{ .val = 's',	.name = "stripesize",	.has_arg = required_argument },
	{ .val = 't',	.name = "threads",	.has_arg = required_argument },
	{ .name = NULL }
};

/* Command line usage */
static void ec_bench_usage_short(void)
{
	fprintf(stdout,
		"Usage: ec_perf_bench [-h] [-a] [-t <threads>]\n"
			"\t[-k dstripes] [-p pstripes] [-s stripesize]\n"
			"\t[--ec dstripes+pstripes] [-r runtime] [-i interval]\n"
			"\t[--cpus cpulist | --core-type big|little] [--rt]\n"
			"\t[--error-on mbps]\n");
}

static void ec_bench_usage(void)
{
	ec_bench_usage_short();
	fprintf(stdout,
		"This simple benchmark measures performance/throughput for\n"
		"the EC parity computation (ec_encode_data()). Recovering a\n"
		"lost stripe is the same operation with a different matrix\n"
		"and is not separately measured here.\n"
		"Options:\n"
		" -h, --help               Displays this help message.\n"
		" -i, --interval <secs>    Report interval (default 1s)\n"
		" -a, --affinity           Pin each thread to a CPU, one per\n"
		"                          physical core before SMT siblings\n"
		"                          (--cpus and --core-type pin too).\n"
		"     --cpus <list>        Pin thread i to the i-th CPU of list\n"
		"                          (e.g. 0-3,8), cycling through it.\n"
		"     --core-type <type>   Pin each thread to its own CPU of\n"
		"                          type big or little.\n"
		"     --rt                 Run the threads SCHED_FIFO, at most\n"
		"                          half the CPUs they may use.\n"
		"     --error-on <mbps>    Fail (ERANGE) if any thread averages\n"
		"                          below this many MB/s.\n"
		" -k, --dstripes <count>   Number of data stripes (default 5)\n"
		" -p, --pstripes <count>   Number of parity stripes (default 2)\n"
		"     --ec <k>+<m>         Data and parity stripes (-k, -p)\n"
		" -r, --runtime <secs>     Runtime, may be fractional (default 5s)\n"
		" -s, --stripesize <bytes> Stripe size in bytes (default: the k+m\n"
		"                          stripes fit in the L1 data cache)\n"
		" -t, --threads <count>    Number of threads (default 1)\n");
}

static void termination_handler(int signum)
{
	atomic_store(&quit, 1);
}

struct thread_data {
	pthread_t		td_thread;
	int			td_id;
	int			td_k;
	int			td_m;
	int			td_n;
	size_t			td_len;
	int			td_cpu;
	bool			td_rt;
	int			td_rt_rc;
	/* where the thread ran at its start and at its end */
	int			td_cpu_start;
	int			td_cpu_end;
	/* source bytes done, and when the last call that added to
	 * them ended; td_seq is odd while they are updated
	 */
	_Atomic uint32_t	td_seq;
	_Atomic uint64_t	td_bytes;
	_Atomic uint64_t	td_ns;
	/* the thread's own result, read after pthread_join() */
	uint64_t		td_start_ns;
	uint64_t		td_end_ns;
	uint64_t		td_total_bytes;
	uint64_t		td_duration_ns;
	double			td_mbps;
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void td_publish(struct thread_data *td, uint64_t bytes, uint64_t ns)
{
	uint32_t seq = atomic_load_explicit(&td->td_seq,
					    memory_order_relaxed);

	atomic_store_explicit(&td->td_seq, seq + 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
	atomic_store_explicit(&td->td_bytes, bytes, memory_order_relaxed);
	atomic_store_explicit(&td->td_ns, ns, memory_order_relaxed);
	atomic_store_explicit(&td->td_seq, seq + 2, memory_order_release);
}

/* a consistent (bytes, time) pair of @td */
static void td_sample(struct thread_data *td, uint64_t *bytes, uint64_t *ns)
{
	uint32_t seq;

	for (;;) {
		seq = atomic_load_explicit(&td->td_seq, memory_order_acquire);
		if (seq & 1)
			continue;
		*bytes = atomic_load_explicit(&td->td_bytes,
					      memory_order_relaxed);
		*ns = atomic_load_explicit(&td->td_ns, memory_order_relaxed);
		atomic_thread_fence(memory_order_acquire);
		if (atomic_load_explicit(&td->td_seq,
					 memory_order_relaxed) == seq)
			return;
	}
}

static const struct ec_isa {
	const char	*ei_name;
	const char	*ei_flags[4];
	/*
	 * Rough per-cycle throughput of this ISA's GF(2^8) multiply
	 * primitive (vgf2p8affineqb), used only for a back-of-envelope
	 * theoretical-max estimate, not an authoritative CPU spec.
	 * The 512-bit form issues once per cycle on Intel and Zen 4.
	 */
	double		ei_ops_per_cycle;
	int		ei_vec_bytes;
} ec_isa_preference[] = {
	{ "AVX-512 GFNI", { "gfni", "avx512f", "avx512bw", NULL }, 1, 64 },
	{ "AVX2 GFNI", { "gfni", "avx2", "avx", NULL },	 2, 32 },
};

static double cpu_max_mhz(void)
{
	FILE *fp;
	double khz = 0;

	fp = fopen("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq",
		   "r");
	if (fp == NULL)
		return 0;
	if (fscanf(fp, "%lf", &khz) != 1)
		khz = 0;
	fclose(fp);

	return khz / 1000;
}

/* parse a cpulist such as "0-3,8,10-11" into @cpus, in order */
static int cpulist_parse(const char *list, int *cpus, int max)
{
	const char *p = list;
	int count = 0;

	while (*p && *p != '\n') {
		char *end;
		long first, last;

		errno = 0;
		first = strtol(p, &end, 10);
		if (errno || end == p || first < 0 || first >= CPU_SETSIZE)
			return -EINVAL;
		last = first;
		if (*end == '-') {
			p = end + 1;
			last = strtol(p, &end, 10);
			if (errno || end == p || last < first ||
			    last >= CPU_SETSIZE)
				return -EINVAL;
		}
		for (; first <= last; first++) {
			if (count == max)
				return -E2BIG;
			cpus[count++] = first;
		}
		if (*end == ',')
			end++;
		else if (*end && *end != '\n')
			return -EINVAL;
		p = end;
	}

	return count;
}

static int cpulist_read(const char *path, cpu_set_t *set)
{
	static int cpus[CPU_SETSIZE];
	char buf[4096];
	FILE *fp;
	int n, i;

	fp = fopen(path, "r");
	if (fp == NULL)
		return -errno;
	if (fgets(buf, sizeof(buf), fp) == NULL) {
		fclose(fp);
		return -EIO;
	}
	fclose(fp);

	n = cpulist_parse(buf, cpus, CPU_SETSIZE);
	if (n < 0)
		return n;
	CPU_ZERO(set);
	for (i = 0; i < n; i++)
		CPU_SET(cpus[i], set);

	return 0;
}

static long sysfs_long(const char *fmt, int cpu)
{
	char path[128], buf[64];
	FILE *fp;
	long val = -1;

	snprintf(path, sizeof(path), fmt, cpu);
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	if (fgets(buf, sizeof(buf), fp) != NULL)
		val = strtol(buf, NULL, 10);
	fclose(fp);

	return val;
}

/*
 * Core type of each allowed CPU: Intel hybrid parts list their P- and
 * E-cores under /sys/devices/cpu_core and cpu_atom, and other hybrid
 * parts (Arm big.LITTLE) give a lower cpu_capacity to the small cores.
 * The physical core of a CPU is the first of its SMT siblings.
 */
static void cpu_topology_init(void)
{
	cpu_set_t big, little, siblings;
	long cap, max_cap = 0;
	int cpu, c;

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		char path[128];

		cpu_type[cpu] = CORE_BIG;
		cpu_core[cpu] = cpu;
		if (!CPU_ISSET(cpu, &allowed_cpus))
			continue;
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
			 cpu);
		if (cpulist_read(path, &siblings) == 0) {
			for (c = 0; c < CPU_SETSIZE; c++) {
				if (CPU_ISSET(c, &siblings)) {
					cpu_core[cpu] = c;
					break;
				}
			}
		}
	}

	if (cpulist_read("/sys/devices/cpu_core/cpus", &big) == 0 &&
	    cpulist_read("/sys/devices/cpu_atom/cpus", &little) == 0) {
		for (cpu = 0; cpu < CPU_SETSIZE; cpu++)
			if (CPU_ISSET(cpu, &little))
				cpu_type[cpu] = CORE_LITTLE;
		cpu_hybrid = true;
		cpu_type_source = "cpu_core/cpu_atom";
		return;
	}

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &allowed_cpus))
			continue;
		cap = sysfs_long("/sys/devices/system/cpu/cpu%d/cpu_capacity",
				 cpu);
		if (cap > max_cap)
			max_cap = cap;
	}
	if (max_cap <= 0)
		return;
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &allowed_cpus))
			continue;
		cap = sysfs_long("/sys/devices/system/cpu/cpu%d/cpu_capacity",
				 cpu);
		if (cap > 0 && cap < max_cap) {
			cpu_type[cpu] = CORE_LITTLE;
			cpu_hybrid = true;
		}
	}
	if (cpu_hybrid)
		cpu_type_source = "cpu_capacity";
}

/*
 * The allowed CPUs of @type (or of every type, big first, if @type is
 * negative), one per physical core first and then their SMT siblings.
 */
static int cpu_order(int type, int *order)
{
	static bool core_used[CPU_SETSIZE];
	bool picked[CPU_SETSIZE] = { false };
	int pass, t, cpu, n = 0;

	for (pass = 0; pass < 2; pass++) {
		for (t = CORE_BIG; t <= CORE_LITTLE; t++) {
			if (type >= 0 && t != type)
				continue;
			if (pass == 0)
				memset(core_used, 0, sizeof(core_used));
			for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
				if (!CPU_ISSET(cpu, &allowed_cpus) ||
				    cpu_type[cpu] != t || picked[cpu])
					continue;
				if (pass == 0 && core_used[cpu_core[cpu]])
					continue;
				core_used[cpu_core[cpu]] = true;
				picked[cpu] = true;
				order[n++] = cpu;
			}
		}
	}

	return n;
}

#define EC_DEFAULT_L1D		(32 * 1024)
#define EC_MIN_STRIPESIZE	1024

static int min_positive(int a, int b)
{
	if (a <= 0)
		return b;
	if (b <= 0)
		return a;
	return a < b ? a : b;
}

/* the first line of /sys/devices/system/cpu/cpu@cpu/cache/index@idx/@name */
static int cache_attr(int cpu, int idx, const char *name, char *buf, int len)
{
	char path[128];
	FILE *fp;
	int rc = 0;

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cache/index%d/%s",
		 cpu, idx, name);
	fp = fopen(path, "r");
	if (fp == NULL)
		return -errno;
	if (fgets(buf, len, fp) == NULL)
		rc = -EIO;
	fclose(fp);

	return rc;
}

/* size of the level 1 data cache of @cpu in bytes, or 0 if unknown */
static int cpu_l1d_size(int cpu)
{
	char buf[64];
	char *end;
	long size;
	int idx;

	for (idx = 0; cache_attr(cpu, idx, "level", buf, sizeof(buf)) == 0;
	     idx++) {
		if (atoi(buf) != 1 ||
		    cache_attr(cpu, idx, "type", buf, sizeof(buf)) ||
		    (strncmp(buf, "Data", 4) && strncmp(buf, "Unified", 7)) ||
		    cache_attr(cpu, idx, "size", buf, sizeof(buf)))
			continue;
		size = strtol(buf, &end, 10);
		if (*end == 'K')
			size *= 1024;
		else if (*end == 'M')
			size *= 1024 * 1024;
		return size > 0 && size <= INT_MAX ? size : 0;
	}

	return 0;
}

static void print_cpu_types(void)
{
	int t, cpu;

	if (!cpu_hybrid) {
		printf("Core types: one (no hybrid topology found)\n");
		return;
	}

	printf("Core types (from %s):", cpu_type_source);
	for (t = CORE_BIG; t <= CORE_LITTLE; t++) {
		bool cores[CPU_SETSIZE] = { false };
		int ncpus = 0, ncores = 0;

		for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
			if (!CPU_ISSET(cpu, &allowed_cpus) ||
			    cpu_type[cpu] != t)
				continue;
			ncpus++;
			if (!cores[cpu_core[cpu]]) {
				cores[cpu_core[cpu]] = true;
				ncores++;
			}
		}
		printf(" %s %d CPU%s on %d core%s%s", core_type_names[t],
		       ncpus, ncpus == 1 ? "" : "s", ncores,
		       ncores == 1 ? "" : "s", t == CORE_BIG ? "," : "\n");
	}
}

static const char *cpu_type_label(int cpu)
{
	if (!cpu_hybrid || cpu < 0)
		return "";
	return cpu_type[cpu] == CORE_LITTLE ? " little" : " big";
}

static void print_cpu_info(void)
{
	const struct ec_isa *selected = NULL;
	FILE *fp;
	char line[4096];
	char model_name[256] = "unknown";
	char implementer[32] = "";
	char part[32] = "";
	char flags[4096] = "";
	double mhz = cpu_max_mhz();
	double theoretical_gbps = 0;
	long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
	int i, j;
	bool got_model = false, got_flags = false;
	bool got_mhz = mhz > 0;
	const char *mhz_source = got_mhz ? "max" : "current";

#ifdef LUSTRE_EC_GFNI
	if (isal_have_avx512_gfni())
		selected = &ec_isa_preference[0];
	else if (isal_have_gfni())
		selected = &ec_isa_preference[1];
#endif
	printf("EC library will use: %s\n",
	       selected ? selected->ei_name : "Base ISA-L");

	fp = fopen("/proc/cpuinfo", "r");
	if (fp == NULL) {
		fprintf(stderr, "warning: cannot open /proc/cpuinfo: %s\n",
			strerror(errno));
		return;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		char *val = strchr(line, ':');

		if (val == NULL)
			continue;
		val++;
		while (*val == ' ' || *val == '\t')
			val++;
		val[strcspn(val, "\n")] = '\0';

		if (!got_model && !strncmp(line, "model name", 10)) {
			snprintf(model_name, sizeof(model_name), "%s", val);
			got_model = true;
		} else if (!implementer[0] &&
			   !strncmp(line, "CPU implementer", 15)) {
			snprintf(implementer, sizeof(implementer), "%s", val);
		} else if (!part[0] && !strncmp(line, "CPU part", 8)) {
			snprintf(part, sizeof(part), "%s", val);
		} else if (!got_mhz && !strncmp(line, "cpu MHz", 7)) {
			mhz = atof(val);
			got_mhz = true;
		} else if (!got_flags &&
			   (!strncmp(line, "flags", 5) ||
			    !strncmp(line, "Features", 8))) {
			snprintf(flags, sizeof(flags), " %s ", val);
			got_flags = true;
		}

		if (got_model && got_mhz && got_flags)
			break;
	}
	fclose(fp);

	if (!got_model && implementer[0] && part[0])
		snprintf(model_name, sizeof(model_name),
			 "implementer %s part %s", implementer, part);
	printf("CPU: %s\n", model_name);
	if (mhz > 0)
		printf("Speed: %.0f MHz (%s)\n", mhz, mhz_source);
	else
		printf("Speed: unknown\n");
	printf("Online logical CPUs: %ld\n", ncpus);

	printf("Accelerated EC ISAs supported by this CPU:\n");
	for (i = 0; i < (int)(sizeof(ec_isa_preference) /
			      sizeof(ec_isa_preference[0])); i++) {
		const struct ec_isa *isa = &ec_isa_preference[i];
		bool have = true;
		char needle[32];

		for (j = 0; isa->ei_flags[j] != NULL; j++) {
			snprintf(needle, sizeof(needle), " %s ",
				 isa->ei_flags[j]);
			if (strstr(flags, needle) == NULL) {
				have = false;
				break;
			}
		}
		printf("  %-14s %s\n", isa->ei_name,
		       have ? "yes" : "no");
	}
	if (selected) {
		theoretical_gbps = selected->ei_ops_per_cycle *
				    selected->ei_vec_bytes * mhz / 1000;
		printf("Estimated GF multiply throughput per core: %.0f GB/s\n",
		       theoretical_gbps);
	}
}

/* MB/s over [start_ns, end_ns], or a negative value with no time to count */
static double rate_mbps(uint64_t bytes, uint64_t start_ns, uint64_t end_ns)
{
	if (end_ns <= start_ns)
		return -1;
	return bytes * 1e3 / (end_ns - start_ns);
}

static double seconds_option(const char *arg)
{
	char *end;
	double value;

	errno = 0;
	value = strtod(arg, &end);
	if (errno || end == arg || *end || !isfinite(value) ||
	    value < 0.001 || value > 1e6) {
		fprintf(stderr,
			"error: invalid time in seconds (0.001 to 1000000): %s\n",
			arg);
		exit(EINVAL);
	}
	return value;
}

static int positive_option(const char *arg)
{
	char *end;
	long value;

	errno = 0;
	value = strtol(arg, &end, 10);
	if (errno || end == arg || *end || value <= 0 || value > INT_MAX) {
		fprintf(stderr, "error: invalid positive integer: %s\n", arg);
		exit(EINVAL);
	}
	return value;
}

static void ec_option(const char *arg, int *k, int *m)
{
	const char *plus = strchr(arg, '+');
	char data[16];

	if (plus == NULL || plus == arg ||
	    (size_t)(plus - arg) >= sizeof(data)) {
		fprintf(stderr, "error: --ec expects DATA+PARITY: %s\n", arg);
		exit(EINVAL);
	}
	snprintf(data, plus - arg + 1, "%s", arg);
	*k = positive_option(data);
	*m = positive_option(plus + 1);
}

static void *ec_thread(void *arg)
{
	struct thread_data *td = arg;
	uint8_t *encode_matrix, *g_tbls;
	uint8_t **frag_ptrs;
	uint64_t bytes;
	void *buf;
	size_t j;
	int i, rc;

	/* other tasks cannot preempt the thread; main() checked that they
	 * keep at least half the CPUs the threads may use
	 */
	if (td->td_rt) {
		struct sched_param sp = {
			.sched_priority = sched_get_priority_min(SCHED_FIFO),
		};

		td->td_rt_rc = pthread_setschedparam(pthread_self(),
						     SCHED_FIFO, &sp);
		if (td->td_rt_rc)
			fprintf(stderr,
				"warning: thread %d: cannot set SCHED_FIFO: %s\n",
				td->td_id, strerror(td->td_rt_rc));
	}

	if (td->td_cpu >= 0) {
		cpu_set_t cpuset;

		CPU_ZERO(&cpuset);
		CPU_SET(td->td_cpu, &cpuset);
		rc = pthread_setaffinity_np(pthread_self(), sizeof(cpuset),
					   &cpuset);
		if (rc)
			fprintf(stderr,
				"warning: thread %d: failed to pin to CPU %d: %s\n",
				td->td_id, td->td_cpu, strerror(rc));
	}

	encode_matrix = malloc(td->td_n * td->td_k);
	g_tbls = malloc(td->td_k * td->td_m * 32);

	frag_ptrs = malloc(sizeof(*frag_ptrs) * td->td_n);
	rc = posix_memalign(&buf, 64, td->td_len * td->td_n);

	if (encode_matrix == NULL || g_tbls == NULL ||
	    frag_ptrs == NULL || rc) {
		fprintf(stderr,
			"error: failed to allocate stripe data.\n");
		exit(1);
	}

	for (i = 0; i < td->td_n; i++)
		frag_ptrs[i] = (uint8_t *)buf + i * td->td_len;
	for (i = 0; i < td->td_k; i++)
		for (j = 0; j < td->td_len; j++)
			frag_ptrs[i][j] = (j * 17 + i * 29) % 255 + 1;
	memset(frag_ptrs[td->td_k], 0, (size_t)td->td_m * td->td_len);

	gf_gen_cauchy1_matrix(encode_matrix, td->td_n, td->td_k);
	ec_init_tables(td->td_k, td->td_m,
		       &encode_matrix[td->td_k * td->td_k], g_tbls);

	pthread_barrier_wait(&start_barrier);
	td->td_cpu_start = sched_getcpu();
	td->td_start_ns = now_ns();
	td_publish(td, 0, td->td_start_ns);
	/* rates are taken at call boundaries, so a sample is never off
	 * by a part of a call however large the stripes are
	 */
	for (bytes = 0; atomic_load(&quit) == 0; ) {
		ec_encode_data(td->td_len, td->td_k, td->td_m, g_tbls,
			       &frag_ptrs[0], &frag_ptrs[td->td_k]);
		bytes += (uint64_t)td->td_len * td->td_k;
		td->td_end_ns = now_ns();
		td_publish(td, bytes, td->td_end_ns);
	}
	if (bytes == 0)
		td->td_end_ns = td->td_start_ns;
	td->td_cpu_end = sched_getcpu();
	if (td->td_rt && !td->td_rt_rc) {
		struct sched_param sp = { .sched_priority = 0 };

		pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
	}
	td->td_total_bytes = bytes;
	td->td_duration_ns = td->td_end_ns - td->td_start_ns;

	free(encode_matrix);
	free(g_tbls);
	free(frag_ptrs);
	free(buf);

	return NULL;
}

int main(int argc, char *argv[])
{
	int numthreads = 1;
	double runtime = 5;
	double interval = 1;
	int stripesize = 0;
	int l1d = 0;
	int i, c, rc = 0;
	int k = 5, m = 2, n;
	const char *cpus_arg = NULL;
	int core_type = -1;
	int *order = NULL;
	int norder = 0;
	int nclass;
	bool affinity = false;
	bool rt = false;
	double error_on = 0;
	uint64_t common_start = 0, common_end = UINT64_MAX;
	double mbps, aggregate_mbps = 0, longest = 0;
	struct thread_data *td = NULL;

	while ((c = getopt_long(argc, argv, "ahi:k:p:r:s:t:",
				 long_opts, NULL)) >= 0) {
		switch (c) {
		case 'a':
			affinity = true;
			break;
		case EC_OPT_EC:
			ec_option(optarg, &k, &m);
			break;
		case EC_OPT_CPUS:
			cpus_arg = optarg;
			break;
		case EC_OPT_RT:
			rt = true;
			break;
		case EC_OPT_ERROR_ON: {
			char *end;

			errno = 0;
			error_on = strtod(optarg, &end);
			if (errno || end == optarg || *end ||
			    !isfinite(error_on) || error_on <= 0) {
				fprintf(stderr,
					"error: --error-on takes a positive MB/s: %s\n",
					optarg);
				return EINVAL;
			}
			break;
		}
		case EC_OPT_CORE_TYPE:
			if (!strcmp(optarg, "big")) {
				core_type = CORE_BIG;
			} else if (!strcmp(optarg, "little")) {
				core_type = CORE_LITTLE;
			} else {
				fprintf(stderr,
					"error: --core-type is big or little: %s\n",
					optarg);
				return EINVAL;
			}
			break;
		case 'k':
			k = positive_option(optarg);
			break;
		case 'p':
			m = positive_option(optarg);
			break;
		case 'i':
			interval = seconds_option(optarg);
			break;
		case 'r':
			runtime = seconds_option(optarg);
			break;
		case 's':
			stripesize = positive_option(optarg);
			break;
		case 't':
			numthreads = positive_option(optarg);
			break;
		case 'h':
			ec_bench_usage();
			return 0;
		default:
			ec_bench_usage_short();
			return EINVAL;
		}
	}

	if (optind != argc) {
		fprintf(stderr, "error: unexpected argument: %s\n",
			argv[optind]);
		ec_bench_usage_short();
		return EINVAL;
	}
	if (k > 255 || m > 255 || k > 256 - m) {
		fprintf(stderr, "error: k=%d m=%d: k+m must not exceed 256\n",
			k, m);
		return EINVAL;
	}
	n = k + m;
	if (stripesize && (size_t)stripesize > SIZE_MAX / n) {
		fprintf(stderr, "error: stripe allocation size overflow\n");
		return EINVAL;
	}

	if (cpus_arg && core_type >= 0) {
		fprintf(stderr,
			"error: --cpus and --core-type cannot be used together\n");
		return EINVAL;
	}
	if (sched_getaffinity(0, sizeof(allowed_cpus), &allowed_cpus) < 0) {
		rc = errno;
		fprintf(stderr, "error: cannot get CPU affinity: %s\n",
			strerror(rc));
		return rc;
	}
	cpu_topology_init();

	order = calloc(CPU_SETSIZE, sizeof(*order));
	if (order == NULL) {
		fprintf(stderr, "error: cannot allocate the CPU list\n");
		return ENOMEM;
	}
	if (cpus_arg) {
		norder = cpulist_parse(cpus_arg, order, CPU_SETSIZE);
		if (norder <= 0) {
			fprintf(stderr, "error: invalid CPU list: %s\n",
				cpus_arg);
			rc = EINVAL;
			goto out;
		}
		for (i = 0; i < norder; i++) {
			if (!CPU_ISSET(order[i], &allowed_cpus)) {
				fprintf(stderr,
					"error: CPU %d is not online or not allowed\n",
					order[i]);
				rc = EINVAL;
				goto out;
			}
		}
	} else if (core_type >= 0) {
		/* each thread has a CPU of its own */
		norder = cpu_order(core_type, order);
		if (norder < numthreads) {
			fprintf(stderr,
				"error: %d thread%s but %d %s CPU%s allowed\n",
				numthreads, numthreads == 1 ? "" : "s",
				norder, core_type_names[core_type],
				norder == 1 ? "" : "s");
			rc = EINVAL;
			goto out;
		}
	} else if (affinity) {
		norder = cpu_order(-1, order);
	}

	/* the CPUs the threads may use: of the core type, the listed ones,
	 * or every allowed CPU
	 */
	if (core_type >= 0) {
		nclass = norder;
	} else if (cpus_arg) {
		cpu_set_t listed;

		CPU_ZERO(&listed);
		for (i = 0; i < norder; i++)
			CPU_SET(order[i], &listed);
		nclass = CPU_COUNT(&listed);
	} else {
		nclass = CPU_COUNT(&allowed_cpus);
	}
	if (rt) {
		struct sched_param sp = {
			.sched_priority = sched_get_priority_min(SCHED_FIFO),
		};
		struct sched_param old_sp;
		int old_policy;

		/* a real-time thread that never sleeps owns its CPU */
		if (numthreads > nclass / 2) {
			fprintf(stderr,
				"error: --rt allows at most half of the %d CPU%s the threads may use, not %d thread%s\n",
				nclass, nclass == 1 ? "" : "s", numthreads,
				numthreads == 1 ? "" : "s");
			rc = EINVAL;
			goto out;
		}
		/* fail now rather than run without it */
		rc = pthread_getschedparam(pthread_self(), &old_policy,
					   &old_sp);
		if (!rc)
			rc = pthread_setschedparam(pthread_self(), SCHED_FIFO,
						   &sp);
		if (rc) {
			fprintf(stderr,
				"error: --rt: cannot use SCHED_FIFO: %s\n",
				strerror(rc));
			goto out;
		}
		pthread_setschedparam(pthread_self(), old_policy, &old_sp);
	}

	print_cpu_info();
	print_cpu_types();

	/* measure the computation, not the caches or memory: all k+m
	 * stripes of a call stay in the smallest L1 data cache of the CPUs
	 * the threads may use
	 */
	if (norder) {
		for (i = 0; i < norder; i++)
			l1d = min_positive(l1d, cpu_l1d_size(order[i]));
	} else {
		for (i = 0; i < CPU_SETSIZE; i++)
			if (CPU_ISSET(i, &allowed_cpus))
				l1d = min_positive(l1d, cpu_l1d_size(i));
	}
	if (!stripesize) {
		int cache = l1d > 0 ? l1d : EC_DEFAULT_L1D;

		stripesize = EC_MIN_STRIPESIZE;
		while ((size_t)stripesize * 2 * n <= (size_t)cache)
			stripesize *= 2;
		printf("Stripe size: %d bytes, so the %d stripes fit in %s%d KiB of L1 data cache\n",
		       stripesize, n, l1d > 0 ? "" : "an assumed ",
		       cache / 1024);
		printf("Note: the data is kept in the L1 cache on purpose, to measure the EC\n"
		       "computation itself and catch regressions in it. This is not a memory\n"
		       "or storage throughput figure; use -s to run with larger stripes.\n");
	} else {
		printf("Stripe size: %d bytes (%d stripes, %zu KiB per call)\n",
		       stripesize, n, (size_t)stripesize * n / 1024);
	}

	printf("Running ec_perf_bench for %g seconds, %d thread%s, k=%d m=%d\n",
	       runtime, numthreads, numthreads == 1 ? "" : "s", k, m);
	printf("Throughput per thread measures source (k) data processed per second\n"
	       "in MB/s (10^6 bytes) while computing the %d parity stripe%s.\n",
	       m, m == 1 ? "" : "s");

	td = calloc(numthreads, sizeof(struct thread_data));
	if (td == NULL) {
		fprintf(stderr,
			"error: failed to allocate %zu bytes thread data\n",
			numthreads * sizeof(struct thread_data));
		rc = ENOMEM;
		goto out;
	}

	rc = pthread_barrier_init(&start_barrier, NULL, numthreads + 1U);
	if (rc)
		goto out;

	signal(SIGINT, termination_handler);
	signal(SIGHUP, termination_handler);
	signal(SIGTERM, termination_handler);

	if (rt)
		printf("Threads run SCHED_FIFO at priority %d\n",
		       sched_get_priority_min(SCHED_FIFO));
	if (norder == 0)
		printf("Starting threads (placed by the scheduler)\n");
	else if (core_type >= 0)
		printf("Starting threads (each pinned to its own %s CPU)\n",
		       core_type_names[core_type]);
	else
		printf("Starting threads (pinned to %s)\n",
		       cpus_arg ? "the listed CPUs" :
		       "CPUs, one per physical core first");
	for (i = 0; i < numthreads; i++) {
		td[i].td_id = i;
		td[i].td_k = k;
		td[i].td_m = m;
		td[i].td_n = n;
		td[i].td_len = stripesize;
		td[i].td_cpu = norder ? order[i % norder] : -1;
		td[i].td_rt = rt;
		rc = pthread_create(&td[i].td_thread, NULL, ec_thread, &td[i]);
		if (rc) {
			fprintf(stderr, "error: failed to create thread: %s\n",
				strerror(rc));
			exit(rc);
		}
	}

	pthread_barrier_wait(&start_barrier);
	{
		uint64_t *last_bytes = calloc(numthreads, sizeof(*last_bytes));
		uint64_t *last_ns = calloc(numthreads, sizeof(*last_ns));
		uint64_t start, end, target, step;

		if (last_bytes == NULL || last_ns == NULL) {
			free(last_bytes);
			free(last_ns);
			rc = ENOMEM;
			atomic_fetch_add(&quit, 1);
			goto join;
		}

		start = now_ns();
		end = start + (uint64_t)(runtime * 1e9);
		step = (uint64_t)(interval * 1e9);

		for (i = 0; i < numthreads; i++)
			printf("%8d", td[i].td_id);
		printf("\n");
		for (i = 0; i < numthreads; i++)
			printf("--------");
		printf("\n");

		target = start;
		while (target < end && atomic_load(&quit) == 0) {
			struct timespec ts;

			target = target + step < end ? target + step : end;
			ts.tv_sec = target / 1000000000ULL;
			ts.tv_nsec = target % 1000000000ULL;
			while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
					       &ts, NULL) == EINTR &&
			       atomic_load(&quit) == 0)
				;
			if (atomic_load(&quit) != 0)
				break;

			/* each thread's rate over its own last calls */
			for (i = 0; i < numthreads; i++) {
				uint64_t bytes, ns;

				td_sample(&td[i], &bytes, &ns);
				/* the first figure is from the thread's own
				 * start; no call ended in the interval: "-"
				 */
				if (!last_ns[i] && ns)
					last_ns[i] = td[i].td_start_ns;
				mbps = bytes == last_bytes[i] ? -1 :
				       rate_mbps(bytes - last_bytes[i],
						 last_ns[i], ns);
				if (mbps < 0) {
					printf("%8s", "-");
					continue;
				}
				printf("%8.0f", mbps);
				last_bytes[i] = bytes;
				last_ns[i] = ns;
			}
			printf("\n");
			fflush(stdout);
		}
		free(last_bytes);
		free(last_ns);
	}

	atomic_fetch_add(&quit, 1);
join:
	for (i = 0; i < numthreads; i++) {
		int join_rc;

		join_rc = pthread_join(td[i].td_thread, NULL);
		if (join_rc) {
			rc = join_rc;
			goto out;
		}
		/* bytes and duration as the thread measured them */
		mbps = rate_mbps(td[i].td_total_bytes, 0,
				 td[i].td_duration_ns);
		if (td[i].td_cpu_start == td[i].td_cpu_end)
			printf("Thread %d (cpu %d%s) average: %.0f MB/s over %.3f s (k=%d m=%d)\n",
			       td[i].td_id, td[i].td_cpu_start,
			       cpu_type_label(td[i].td_cpu_start),
			       mbps > 0 ? mbps : 0, td[i].td_duration_ns / 1e9,
			       td[i].td_k, td[i].td_m);
		else
			printf("Thread %d (cpu %d%s to %d%s) average: %.0f MB/s over %.3f s (k=%d m=%d)\n",
			       td[i].td_id, td[i].td_cpu_start,
			       cpu_type_label(td[i].td_cpu_start),
			       td[i].td_cpu_end,
			       cpu_type_label(td[i].td_cpu_end),
			       mbps > 0 ? mbps : 0, td[i].td_duration_ns / 1e9,
			       td[i].td_k, td[i].td_m);
		if (mbps > 0)
			aggregate_mbps += mbps;
		td[i].td_mbps = mbps > 0 ? mbps : 0;
		if (td[i].td_duration_ns / 1e9 > longest)
			longest = td[i].td_duration_ns / 1e9;
		if (td[i].td_start_ns > common_start)
			common_start = td[i].td_start_ns;
		if (td[i].td_end_ns < common_end)
			common_end = td[i].td_end_ns;
	}
	pthread_barrier_destroy(&start_barrier);
	/* each thread is measured over its own run, so a skew between
	 * thread starts does not change the sum
	 */
	printf("Observed aggregate throughput: %.2f GB/s across %d thread%s\n",
	       aggregate_mbps / 1000, numthreads, numthreads == 1 ? "" : "s");
	fflush(stdout);
	for (i = 0; error_on > 0 && i < numthreads; i++) {
		if (td[i].td_mbps >= error_on)
			continue;
		fprintf(stderr,
			"error: thread %d on cpu %d: %.0f MB/s is below --error-on %.0f MB/s\n",
			td[i].td_id, td[i].td_cpu_end, td[i].td_mbps, error_on);
		if (!rc)
			rc = ERANGE;
	}

	if (numthreads > 1 && (common_end <= common_start ||
	    (common_end - common_start) / 1e9 < 0.99 * longest))
		printf("note: the threads all ran together for only %.3f s of up to %.3f s\n",
		       common_end > common_start ?
		       (common_end - common_start) / 1e9 : 0, longest);
out:
	printf("Finished: rc = %d\n", rc);
	free(order);
	free(td);

	return rc;
}
