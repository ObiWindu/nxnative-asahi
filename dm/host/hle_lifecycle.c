// Host lifecycle: the graceful exit, for SIGTERM/SIGINT (a harness or `kill` ending a run) and oe::ExecuteProgram's
// hand-over to the next program (hle_oe.c). In order: stop the background threads that write state (hlecount, DM_REC,
// cheats), pause audio, stop the pipeline prewarm and start the archive's write, drain graphics (at most EXIT_DRAIN_MS),
// wait for the archive's write within DM_QUIT_ARCH_MS of the start, then the continuation (then: execve of the next
// program) or _exit(0). Linux port: the GCD deadline/drain/signal-source of the Mac version become pthreads and a
// self-pipe signal handler (the fork's nx_front.c already relied on that shape).
#include "hle.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <unistd.h>
void hlecount_flush(void); void dm_rec_finish(void);
__attribute__((weak)) void dm_session_events_end_quit(void) {}   // session_events.c provides the strong definition (t_pso_archive links hle_lifecycle.c alone)
// The drain waits for the NVN calls under way. One that compiles its pipeline can take seconds, and before, the exit
// waited for it and ended at a 1.5 s fallback with nothing written. The drain runs beside the rest now and is waited
// for EXIT_DRAIN_MS; the archive's write goes on either way
enum { EXIT_DRAIN_MS = 1500, EXIT_LATE_MS = 500 };
static _Atomic int g_exit_taken;   // the one path that ends the process: the exit itself, or the deadline if the exit is stuck
static void exit_end(void (*then)(void *), void *arg) {
    if (atomic_exchange(&g_exit_taken, 1)) for (;;) pause();   // the other path is ending the process (then may be execve under way: one runs it)
    dm_session_events_end_quit();
    if (then) then(arg);   // returns only if it failed (prog_exec logs why)
    _exit(0);
}
static int ms_left(uint64_t t0, int budget_ms) { int64_t left = budget_ms - (int64_t)((now_ns() - t0) / 1000000); return left > 0 ? (int)left : 0; }
struct exit_deadline { void (*then)(void *); void *arg; int ms; };
static void *exit_deadline_thread(void *arg) {
    struct exit_deadline *d = arg;
    struct timespec ts = {(time_t)(d->ms / 1000), (d->ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
    LOG("[RED] graceful exit not done in %.1f seconds, exiting at once", d->ms / 1e3);
    exit_end(d->then, d->arg);
    return NULL;
}
static pthread_mutex_t g_drained_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_drained_cv = PTHREAD_COND_INITIALIZER;
static int g_drained;
static void *drain_thread_signalling(void *arg) {
    (void)arg;
    dm_gfx_suspend(1);
    pthread_mutex_lock(&g_drained_mu); g_drained = 1; pthread_cond_broadcast(&g_drained_cv); pthread_mutex_unlock(&g_drained_mu);
    return NULL;
}
void dm_host_shutdown_then(const char *why, void (*then)(void *), void *arg) {
    static _Atomic int once; if (atomic_exchange(&once, 1)) return;
    uint64_t t0 = now_ns(); LOG("received %s: graceful exit", why);
    // Past every wait below (something else stuck): end the process all the same, and start the next program if the exit has not, so a hand-over does not become a quit
    static struct exit_deadline deadline;
    deadline = (struct exit_deadline){then, arg, DM_QUIT_ARCH_MS + EXIT_LATE_MS};
    { pthread_t th; if (!pthread_create(&th, NULL, exit_deadline_thread, &deadline)) pthread_detach(th); }
    hlecount_flush();                               // DM_HLECOUNT: _exit does not run atexit, write a copy here
    dm_rec_finish();                                // DM_REC: the held state and the buffered steps (hle_hid.c)
    dm_cheats_exit();                               // a clean exit: no safe mode for the cheats at the next launch (atexit does not run either)
    dm_audio_suspend(1);
    dm_gfx_quit_begin();                            // no more prewarm compiles; what the pipeline archive holds starts writing now, beside the drain
    g_drained = 0;
    { pthread_t th; if (!pthread_create(&th, NULL, drain_thread_signalling, NULL)) pthread_detach(th); else { pthread_mutex_lock(&g_drained_mu); g_drained = 1; pthread_mutex_unlock(&g_drained_mu); } }
    {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        int left = ms_left(t0, EXIT_DRAIN_MS);
        until.tv_sec += left / 1000; until.tv_nsec += (long)(left % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&g_drained_mu);
        while (!g_drained && pthread_cond_timedwait(&g_drained_cv, &g_drained_mu, &until) != ETIMEDOUT) {}
        int done = g_drained;
        pthread_mutex_unlock(&g_drained_mu);
        if (!done) LOG("[RED] graceful exit: graphics not suspended in %.1f seconds (a draw under way, most often one compiling its pipeline): the pipeline archive is written all the same", EXIT_DRAIN_MS / 1e3);
    }
    dm_gfx_quit(ms_left(t0, DM_QUIT_ARCH_MS));      // what the archive has not written yet, within the time a quit gives it
    LOG("graceful exit done (%.3f s)", (now_ns() - t0) / 1e9);
    exit_end(then, arg);
}
void dm_host_shutdown(const char *why) { dm_host_shutdown_then(why, NULL, NULL); }

static int term_pipe[2] = {-1, -1};
static void term_handler(int sig) {
    int saved_errno = errno;
    if (term_pipe[1] >= 0) { ssize_t written = write(term_pipe[1], &sig, sizeof sig); (void)written; }
    errno = saved_errno;
}
static void *term_worker(void *arg) {
    (void)arg;
    for (;;) {
        int sig = 0;
        ssize_t n;
        do { n = read(term_pipe[0], &sig, sizeof sig); } while ((n < 0 && errno == EINTR) || (n > 0 && n != (ssize_t)sizeof sig));
        if (n == (ssize_t)sizeof sig) dm_host_shutdown(sig == SIGINT ? "SIGINT" : "SIGTERM");
        if (n <= 0) return NULL;
    }
}
void dm_term_install(void) {
    if (pipe2(term_pipe, O_CLOEXEC) != 0) return;
    pthread_t thread;
    if (fcntl(term_pipe[1], F_SETFL, O_NONBLOCK) != 0 || pthread_create(&thread, NULL, term_worker, NULL) != 0 ||
        pthread_detach(thread) != 0) {
        close(term_pipe[0]); close(term_pipe[1]); term_pipe[0] = term_pipe[1] = -1;
        return;
    }
    struct sigaction sa = {.sa_handler = term_handler};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}
