// Linux DM_MEMSTAT / DM_THRCPU samplers (dm_diag_samplers_start): the /proc counterparts of memstat.m's
// Mach region walk. DM_MEMSTAT=<tsv path> gets one line a second: timestamp, resident and virtual totals
// (/proc/self/statm) and the virtual size of each class from /proc/self/maps (guest = the svc_guest_range
// block, code = the executable and shared-library mappings, malloc = [heap] and anonymous mappings, stack,
// file = other pathname-backed, other). NSO modules live inside the guest block, so they land in guest.
// DM_THRCPU=<path> gets the busiest threads by utime+stime delta over the same second. Diagnostics only;
// nothing here feeds the guest. (No dm.h here: this file builds in the platform library, which has no
// per-game profile header.)
#include <dirent.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void svc_guest_range(uint8_t **base, size_t *size);

enum { MC_GUEST, MC_CODE, MC_MALLOC, MC_STACK, MC_FILE, MC_OTHER, MC_N };
static const char *const k_mc[MC_N] = { "guest", "code", "malloc", "stack", "file", "other" };

static void memstat_write(FILE *f) {
    uint8_t *gb = NULL;
    size_t gs = 0;
    svc_guest_range(&gb, &gs);
    uint64_t cls[MC_N] = {0};
    FILE *m = fopen("/proc/self/maps", "r");
    if (m) {
        char line[600];
        while (fgets(line, sizeof line, m)) {
            uint64_t lo = 0, hi = 0;
            if (sscanf(line, "%llx-%llx", (unsigned long long *)&lo, (unsigned long long *)&hi) != 2) continue;
            int c = MC_OTHER;
            if (gb && (uint64_t)(uintptr_t)gb <= lo && lo < (uint64_t)(uintptr_t)gb + gs) {
                c = MC_GUEST;
            } else {
                static char exe[512];
                static int exe_done;
                if (!exe_done) { exe_done = 1; ssize_t r = readlink("/proc/self/exe", exe, sizeof exe - 1); if (r > 0) exe[r] = 0; }
                char *path = strchr(line, '/');
                size_t plen = path ? strlen(path) : 0;
                while (plen && (path[plen - 1] == '\n' || path[plen - 1] == ' ')) path[--plen] = 0;
                if (strstr(line, "[stack")) c = MC_STACK;
                else if (path && exe[0] && !strcmp(path, exe)) c = MC_CODE;
                else if (path && ((plen > 3 && !strcmp(path + plen - 3, ".so")) || strstr(path, ".so."))) c = MC_CODE;
                else if (path) c = MC_FILE;
                else c = MC_MALLOC;   // [heap] and anonymous mappings (the host heap lives there)
            }
            cls[c] += hi - lo;
        }
        fclose(m);
    }
    long rss = 0, vm = 0;
    FILE *st = fopen("/proc/self/statm", "r");
    if (st) {
        long a = 0, b = 0, c2 = 0, d = 0;
        if (fscanf(st, "%ld %ld %ld %ld", &a, &b, &c2, &d) == 4) { vm = a; rss = b; }
        fclose(st);
    }
    long page = sysconf(_SC_PAGESIZE) ?: 4096;
    fprintf(f, "%lld\t%ld\t%ld", (long long)time(NULL), rss * page / 1024, vm * page / 1024);
    for (int i = 0; i < MC_N; i++) fprintf(f, "\t%llu", (unsigned long long)(cls[i] / 1024));
    fprintf(f, "\n");
    fflush(f);
}

typedef struct { int tid; unsigned long long ticks; char name[64]; } thread_cpu;

static int scan_threads(thread_cpu *out, int max) {
    int n = 0;
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[128];
        snprintf(path, sizeof path, "/proc/self/task/%s/stat", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[1024];
        size_t r = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        if (!r) continue;
        buf[r] = 0;
        // stat: pid (comm) state ppid ... utime stime ...; comm may contain spaces/parens: parse after last ')'
        char *rp = strrchr(buf, ')');
        if (!rp || !rp[1] || !rp[2]) continue;
        char *p = rp + 2;   // fields from state (field 3) onward
        // tokens: state(3) ppid(4) pgrp(5) session(6) tty_nr(7) tpgid(8) flags(9) minflt(10) cminflt(11)
        // majflt(12) cmajflt(13) utime(14) stime(15)
        unsigned long long vals[13] = {0};
        for (int i = 0; i < 13 && p; i++) {
            char *end = NULL;
            vals[i] = strtoull(p, &end, 10);
            p = end && *end ? end + 1 : NULL;
        }
        thread_cpu *t = &out[n];
        t->tid = atoi(e->d_name);
        t->ticks = vals[11] + vals[12];
        const char *lp = strchr(buf, '(');
        size_t nl = lp && rp > lp ? (size_t)(rp - lp - 1) : 0;
        if (nl >= sizeof t->name) nl = sizeof t->name - 1;
        memcpy(t->name, lp ? lp + 1 : "?", nl);
        t->name[nl] = 0;
        n++;
    }
    closedir(d);
    return n;
}

static void *sampler_thread(void *arg) {
    (void)arg;
    const char *mem_path = getenv("DM_MEMSTAT");
    const char *cpu_path = getenv("DM_THRCPU");
    FILE *mf = mem_path && *mem_path ? fopen(mem_path, "a") : NULL;
    FILE *cf = cpu_path && *cpu_path ? fopen(cpu_path, "a") : NULL;
    if (mf) {
        fprintf(mf, "ts\trss_kb\tvm_kb");
        for (int i = 0; i < MC_N; i++) fprintf(mf, "\t%s_kb", k_mc[i]);
        fprintf(mf, "\n");
        fflush(mf);
    }
    thread_cpu prev[256];
    int nprev = 0;
    double prev_up = 0;
    long tps = sysconf(_SC_CLK_TCK) ?: 100;
    for (;;) {
        sleep(1);
        if (mf) memstat_write(mf);
        if (cf) {
            thread_cpu cur[256];
            int ncur = scan_threads(cur, 256);
            double up = 0;
            FILE *u = fopen("/proc/uptime", "r");
            if (u) { if (fscanf(u, "%lf", &up) != 1) up = 0; fclose(u); }
            if (nprev && up > prev_up) {
                struct { int tid; double pct; char name[64]; } rows[256];
                int nr = 0;
                for (int i = 0; i < ncur; i++) {
                    for (int j = 0; j < nprev; j++) if (cur[i].tid == prev[j].tid) {
                        rows[nr].tid = cur[i].tid;
                        rows[nr].pct = 100.0 * (double)(cur[i].ticks - prev[j].ticks) / ((up - prev_up) * (double)tps);
                        snprintf(rows[nr].name, sizeof rows[nr].name, "%s", cur[i].name);
                        nr++;
                        break;
                    }
                }
                for (int k = 0; k < nr && k < 8; k++) {
                    int best = k;
                    for (int i = k + 1; i < nr; i++) if (rows[i].pct > rows[best].pct) best = i;
                    if (best != k) { typeof(rows[0]) tmp = rows[k]; rows[k] = rows[best]; rows[best] = tmp; }
                }
                int shown = nr < 8 ? nr : 8;
                for (int k = 0; k < shown; k++)
                    fprintf(cf, "%lld\t%d\t%.1f\t%s\n", (long long)time(NULL), rows[k].tid, rows[k].pct, rows[k].name);
                fflush(cf);
            }
            memcpy(prev, cur, sizeof(thread_cpu) * (size_t)ncur);
            nprev = ncur;
            prev_up = up;
        }
    }
    return NULL;
}

static pthread_once_t g_sampler_once = PTHREAD_ONCE_INIT;
static void sampler_start_once(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, sampler_thread, NULL) == 0) pthread_detach(th);
}
void dm_diag_samplers_start(void) {
    const char *m = getenv("DM_MEMSTAT"), *c = getenv("DM_THRCPU");
    if ((!m || !*m) && (!c || !*c)) return;
    pthread_once(&g_sampler_once, sampler_start_once);
}
