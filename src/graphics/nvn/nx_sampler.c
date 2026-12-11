// Optional sampling profiler for host threads (diagnostics only, off by default).
//
// NX_PROF_SAMPLE=<file>[:<hz>] writes one fixed-size record per sample of the
// threads that call nx_sampler_thread(): the thread's CPU-time clock fires
// SIGPROF in that thread, and the handler records the interrupted pc and the
// return addresses found by walking the frame-pointer chain. There is no perf
// on every Asahi install, and a per-thread CPU clock samples only while the
// thread runs, so waits do not dilute the profile. Symbolize offline with
// scripts/prof_report.py (needs a build with -g -fno-omit-frame-pointer).
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define NXS_DEPTH 10

typedef struct {
    uint64_t thread;          // 1-based index of the sampled thread
    uint64_t pc[NXS_DEPTH];   // interrupted pc, then return addresses
} nxs_rec;

static int g_fd = -1, g_hz = 1000, g_state;   // g_state: 0 unknown, 1 on, 2 off
static char g_path[512];

static void nxs_handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig;
    if (g_fd < 0) return;
    ucontext_t *uc = ctx;
    nxs_rec r;
    memset(&r, 0, sizeof r);
    r.thread = si && si->si_value.sival_ptr ? (uint64_t)(uintptr_t)si->si_value.sival_ptr : 0;
    r.pc[0] = uc->uc_mcontext.pc;
    r.pc[1] = uc->uc_mcontext.regs[30];
    uintptr_t fp = uc->uc_mcontext.regs[29];
    for (int i = 2; i < NXS_DEPTH; i++) {
        if (!fp || (fp & 7) || fp < 0x10000) break;
        uintptr_t *frame = (uintptr_t *)fp;
        uintptr_t next = frame[0], ret = frame[1];
        if (!ret) break;
        r.pc[i] = ret;
        if (next <= fp) break;
        fp = next;
    }
    ssize_t w = write(g_fd, &r, sizeof r);
    (void)w;
}

static int nxs_on(void) {
    if (g_state) return g_state == 1;
    const char *e = getenv("NX_PROF_SAMPLE");
    g_state = 2;
    if (!e || !*e) return 0;
    snprintf(g_path, sizeof g_path, "%s", e);
    char *c = strrchr(g_path, ':');
    if (c && c[1] >= '0' && c[1] <= '9') { g_hz = atoi(c + 1); *c = 0; }
    if (g_hz < 10) g_hz = 10;
    g_fd = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (g_fd < 0) return 0;
    char maps[600];
    snprintf(maps, sizeof maps, "%s.maps", g_path);
    FILE *in = fopen("/proc/self/maps", "r"), *out = fopen(maps, "w");
    if (in && out) { char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out); }
    if (in) fclose(in);
    if (out) fclose(out);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = nxs_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    g_state = 1;
    return 1;
}

// Call from a thread that should be sampled; `name` is logged to <file>.threads.
void nx_sampler_thread(const char *name) {
    if (!nxs_on()) return;
    static _Atomic int next = 1;
    int id = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
    clockid_t clk;
    if (pthread_getcpuclockid(pthread_self(), &clk)) return;
    struct sigevent ev;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGPROF;
    ev.sigev_value.sival_ptr = (void *)(uintptr_t)id;
    ev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    timer_t t;
    if (timer_create(clk, &ev, &t)) return;
    struct itimerspec its = {{0, 1000000000L / g_hz}, {0, 1000000000L / g_hz}};
    timer_settime(t, 0, &its, NULL);
    char path[600];
    snprintf(path, sizeof path, "%s.threads", g_path);
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%d\t%s\n", id, name); fclose(f); }
}
