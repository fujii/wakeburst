// SPDX-License-Identifier: MIT
//
// wakeburst: stress a CPU core with a "sleep briefly, then wake up and touch a
// lot of code and data for a short burst" pattern, many hundreds of times per
// second per core.
//
// This pattern resembles light, bursty workloads such as audio/video playback.
// On some marginal Zen 3 cores it quickly triggers uncorrectable machine check
// errors ("L2 Cache Response Poison Error", MCi_STATUS 0xbc800800060c0859 in
// the instruction fetch unit, or 0xbc00080001010135 in the load/store unit),
// while conventional stress tests (stress-ng, Prime95, memtest) do not.
//
// Usage: wakeburst -c CPU[,CPU...] [-t SECONDS] [-s MIN,MAX] [-b MIN,MAX]
//                  [-m MB] [-l LOGFILE]
//   -c  CPUs to run on, one thread pinned to each (required)
//   -t  duration in seconds, 0 = run forever (default 0)
//   -s  sleep length range in microseconds (default 50,2000)
//   -b  burst length range in microseconds (default 20,1500)
//   -m  data buffer size per thread in MiB (default 4)
//   -l  append progress to LOGFILE instead of stdout (fsync'ed every 10 s)
//
// Exit status: 0 on success, 1 if computed results did not match (silent data
// corruption), 135 if the kernel killed us with SIGBUS for a hardware memory
// error (the faulting CPU is printed first). A fatal machine check resets or
// panics the whole machine instead; see README.md for how to find the record.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

extern const int NFUNC;
extern uint64_t (*const FUNCS[])(const uint64_t *);

#define CHUNK_WORDS 64
#define NVERIFY 16
#define MAX_CPUS 1024

static int g_cpus[MAX_CPUS], g_ncpu;
static long g_smin = 50, g_smax = 2000, g_bmin = 20, g_bmax = 1500;
static size_t g_data_mb = 4;
static int g_logfd = STDOUT_FILENO;

struct stat {
    _Atomic uint64_t wakes, calls, mismatches;
} __attribute__((aligned(64)));
static struct stat g_stat[MAX_CPUS];

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint64_t xorshift(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}

// --- async-signal-safe helpers for the SIGBUS handler -----------------------

static size_t fmt_u(char *p, uint64_t v, int base) {
    char tmp[24];
    size_t n = 0, i;
    do { tmp[n++] = "0123456789abcdef"[v % (uint64_t)base]; v /= (uint64_t)base; } while (v);
    for (i = 0; i < n; i++) p[i] = tmp[n - 1 - i];
    return n;
}

static void on_sigbus(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)uc;
    char buf[160];
    size_t n = 0;
    // BUS_MCEERR_AR/AO: the kernel's memory-failure handler sent this signal.
    const char *a = (si->si_code == BUS_MCEERR_AR || si->si_code == BUS_MCEERR_AO)
                        ? "# SIGBUS (hardware memory error) on cpu "
                        : "# SIGBUS (not a hardware memory error) on cpu ";
    memcpy(buf + n, a, strlen(a)); n += strlen(a);
    n += fmt_u(buf + n, (uint64_t)sched_getcpu(), 10);
    const char *b = " si_code=";
    memcpy(buf + n, b, strlen(b)); n += strlen(b);
    n += fmt_u(buf + n, (uint64_t)si->si_code, 10);
    const char *c = " addr=0x";
    memcpy(buf + n, c, strlen(c)); n += strlen(c);
    n += fmt_u(buf + n, (uint64_t)(uintptr_t)si->si_addr, 16);
    buf[n++] = '\n';
    (void)!write(g_logfd, buf, n);
    fsync(g_logfd);
    if (g_logfd != STDERR_FILENO) (void)!write(STDERR_FILENO, buf, n);
    _exit(128 + SIGBUS);
}

// --- worker -----------------------------------------------------------------

static void *worker(void *arg) {
    int idx = (int)(intptr_t)arg, cpu = g_cpus[idx];
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set)) {
        fprintf(stderr, "wakeburst: cannot pin a thread to cpu %d (offline?)\n", cpu);
        exit(2);
    }
    prctl(PR_SET_TIMERSLACK, 1);  // make the short sleeps precise

    size_t nwords = g_data_mb * 1024 * 1024 / 8;
    size_t nchunk = nwords / CHUNK_WORDS;
    uint64_t *data = aligned_alloc(4096, nwords * 8);
    uint64_t *expect = malloc(sizeof(uint64_t) * (size_t)NFUNC * NVERIFY);
    if (!data || !expect) { perror("wakeburst: malloc"); exit(2); }
    uint64_t seed = 0x9e3779b97f4a7c15ull ^ (uint64_t)cpu;
    for (size_t i = 0; i < nwords; i++) data[i] = xorshift(&seed);

    // Expected results for NVERIFY chunks per function, to detect silent
    // corruption (none has been observed so far; the hardware poisons lines).
    for (int i = 0; i < NFUNC; i++)
        for (int k = 0; k < NVERIFY; k++)
            expect[i * NVERIFY + k] =
                FUNCS[i](data + ((size_t)i * 7919 + (size_t)k * 104729) % nchunk * CHUNK_WORDS);

    struct stat *st = &g_stat[idx];
    for (;;) {
        long sl = g_smin + (long)(xorshift(&seed) % (uint64_t)(g_smax - g_smin + 1));
        struct timespec ts = {sl / 1000000, (sl % 1000000) * 1000};
        while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts)) {}
        atomic_fetch_add_explicit(&st->wakes, 1, memory_order_relaxed);

        long bu = g_bmin + (long)(xorshift(&seed) % (uint64_t)(g_bmax - g_bmin + 1));
        uint64_t end = now_ns() + (uint64_t)bu * 1000;
        uint64_t calls = 0, bad = 0;
        do {
            for (int r = 0; r < 8; r++) {
                uint64_t x = xorshift(&seed);
                int i = (int)(x % (uint64_t)NFUNC);
                if ((x >> 32) & 7) {
                    // Usual case: a random chunk, pulled in from L2/L3.
                    size_t c = (size_t)((x >> 35) % nchunk);
                    data[c * CHUNK_WORDS + 63] ^= 0;  // also dirty the line
                    (void)FUNCS[i](data + c * CHUNK_WORDS);
                } else {
                    int k = (int)((x >> 40) % NVERIFY);
                    size_t c = ((size_t)i * 7919 + (size_t)k * 104729) % nchunk;
                    if (FUNCS[i](data + c * CHUNK_WORDS) != expect[i * NVERIFY + k]) bad++;
                }
                calls++;
            }
        } while (now_ns() < end);
        atomic_fetch_add_explicit(&st->calls, calls, memory_order_relaxed);
        if (bad) atomic_fetch_add_explicit(&st->mismatches, bad, memory_order_relaxed);
    }
    return NULL;
}

// --- main -------------------------------------------------------------------

static void parse_pair(const char *s, long *a, long *b) {
    if (sscanf(s, "%ld,%ld", a, b) != 2 || *a < 0 || *b < *a) {
        fprintf(stderr, "wakeburst: bad range '%s' (expected MIN,MAX)\n", s);
        exit(2);
    }
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s -c CPU[,CPU...] [-t SECONDS] [-s MIN,MAX] [-b MIN,MAX] [-m MB] [-l LOGFILE]\n",
            argv0);
    exit(2);
}

static void logf_line(FILE *log, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_line(FILE *log, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log, fmt, ap);
    va_end(ap);
    fflush(log);
    fsync(fileno(log));
}

int main(int argc, char **argv) {
    long dur = 0;
    const char *logpath = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:t:s:b:m:l:h")) != -1) {
        switch (opt) {
        case 'c': {
            char *s = strdup(optarg), *tok, *save;
            for (tok = strtok_r(s, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                if (g_ncpu == MAX_CPUS) { fprintf(stderr, "wakeburst: too many CPUs\n"); return 2; }
                g_cpus[g_ncpu++] = atoi(tok);
            }
            free(s);
            break;
        }
        case 't': dur = atol(optarg); break;
        case 's': parse_pair(optarg, &g_smin, &g_smax); break;
        case 'b': parse_pair(optarg, &g_bmin, &g_bmax); break;
        case 'm': g_data_mb = (size_t)atol(optarg); break;
        case 'l': logpath = optarg; break;
        default: usage(argv[0]);
        }
    }
    if (!g_ncpu || !g_data_mb) usage(argv[0]);

    FILE *log = logpath ? fopen(logpath, "a") : stdout;
    if (!log) { perror(logpath); return 2; }
    g_logfd = fileno(log);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sigbus;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);

    char tbuf[32];
    time_t t0 = time(NULL);
    strftime(tbuf, sizeof tbuf, "%F %T", localtime(&t0));
    fprintf(log, "# start %s cpus=", tbuf);
    for (int i = 0; i < g_ncpu; i++) fprintf(log, "%s%d", i ? "," : "", g_cpus[i]);
    logf_line(log, " sleep=%ld-%ldus burst=%ld-%ldus data=%zuMiB nfunc=%d duration=%lds\n",
              g_smin, g_smax, g_bmin, g_bmax, g_data_mb, NFUNC, dur);

    pthread_t th;
    for (int i = 0; i < g_ncpu; i++)
        if (pthread_create(&th, NULL, worker, (void *)(intptr_t)i)) {
            perror("wakeburst: pthread_create");
            return 2;
        }

    uint64_t prev_w = 0, m = 0;
    for (long el = 0; !dur || el < dur; el += 10) {
        sleep(10);
        uint64_t w = 0, c = 0;
        m = 0;
        for (int i = 0; i < g_ncpu; i++) {
            w += g_stat[i].wakes; c += g_stat[i].calls; m += g_stat[i].mismatches;
        }
        time_t t = time(NULL);
        strftime(tbuf, sizeof tbuf, "%F %T", localtime(&t));
        logf_line(log, "%s elapsed=%lds wakes/s=%lu calls=%lu mismatches=%lu\n",
                  tbuf, (long)(t - t0), (unsigned long)((w - prev_w) / 10),
                  (unsigned long)c, (unsigned long)m);
        prev_w = w;
    }
    logf_line(log, "# done%s\n", m ? " (MISMATCHES DETECTED)" : "");
    return m ? 1 : 0;
}
