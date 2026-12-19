/* HLE kernel (from Woohoo! Flight School, adapted to Samus Returns' dispatcher: each guest thread is a host thread
 * running rt_run). All kernel state is guarded by one lock. A blocked guest thread sleeps on its own condition variable
 * and is woken only by what it waits for (wake_obj, wake_ready, its arbiter address): with one shared condition variable
 * every wake-up woke all ~13 threads, which went back to sleep one after the other under the lock (~35 us each time,
 * dozens of times a frame, which kept 144 FPS near 100). Guest threads are host pthreads. */
#define _GNU_SOURCE
#include "kernel.h"
#include "release.h"
#include "runtime.h"
#include "state.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __SWITCH__
#include "nx.h"
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#include <fcntl.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

#define MAX_HANDLES 4096
/* A guest thread's host stack: 64 MiB of address space, which Linux, macOS and Windows commit only as it is used. The
   Switch commits a thread's whole stack at once, and each of the game's ~14 threads took 64 MiB of the program's memory
   (the homebrew menu started from the album has ~200 MiB in all): 4 MiB there. */
#ifdef __SWITCH__
#define GUEST_HOST_STACK (4u << 20)
#else
#define GUEST_HOST_STACK (64u << 20)
#endif
#define MAX_THREADS 32
#define TICKS_PER_SEC 268111856ull

static pthread_mutex_t K = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  KC = PTHREAD_COND_INITIALIZER;
static KObject *handles[MAX_HANDLES];
static KThread *threads[MAX_THREADS];
static __thread KThread *cur;
static uint32_t heap_next = VA_HEAP, linear_next = VA_LINEAR;
static struct timespec t0;
int g_trace;

typedef struct { uint32_t addr; int wake; KThread *t; } ArbWaiter;
#define MAX_ARB 64
static ArbWaiter *arb_waiters[MAX_ARB];

/* per guest thread (by index): its condition variable, whether it sleeps on it, the objects it waits for */
static pthread_cond_t tcv[MAX_THREADS];
static uint8_t t_blocked[MAX_THREADS];
static KObject **t_wo[MAX_THREADS]; static int t_nwo[MAX_THREADS];
static pthread_cond_t TC = PTHREAD_COND_INITIALIZER;   /* the timer thread's */
static void wake_index(int i) { if (t_blocked[i]) pthread_cond_signal(&tcv[i]); }
static void wake_obj(KObject *o);
static void wake_ready(void);

void k_trace(const char *fmt, ...) {
    if (!g_trace) return;
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[k%d] ", cur ? cur->index : -1); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
}

KThread *k_current(void) { return cur; }
int k_abandoned(void) { return cur && cur->abandon; }
void k_nest(int d) { if (cur) cur->nest += d; }

/* PWR_EVTRACE=<seconds>: from that run time on, the next 256 Ki events (svc in/out, token, GX) to evtrace.txt, for
   finding where a frame's time goes; recording one costs ~20 ns, unlike the PWR_TRACE_* lines */
#define EV_CAP (1u << 18)
static struct { uint64_t t; int16_t who; uint16_t code; uint32_t a, b; } *evs;
static uint32_t ev_n; static int ev_on = -1; static uint64_t ev_from;
static uint64_t now_ns(void);
void k_ev(int code, uint32_t a, uint32_t b) {
    if (ev_on == 0) return;
    if (ev_on < 0) { const char *e = getenv("PWR_EVTRACE"); ev_on = e != NULL; if (!e) return;
                     ev_from = (uint64_t)(atof(e) * 1e9); evs = calloc(EV_CAP, sizeof *evs); }
    uint64_t t = now_ns();
    if (t < ev_from) return;
    uint32_t i = __atomic_fetch_add(&ev_n, 1, __ATOMIC_RELAXED);
    if (i < EV_CAP) { evs[i].t = t; evs[i].who = (int16_t)(cur ? cur->index : -1); evs[i].code = (uint16_t)code; evs[i].a = a; evs[i].b = b; }
    if (i == EV_CAP - 1) {
        FILE *f = fopen("evtrace.txt", "w");
        for (uint32_t k = 0; f && k < EV_CAP; k++) fprintf(f, "%.6f %d %x %x %x\n", evs[k].t / 1e9, evs[k].who, evs[k].code, evs[k].a, evs[k].b);
        if (f) fclose(f);
        fprintf(stderr, "kernel: evtrace.txt written\n");
        ev_on = 0;
    }
}
int k_preempt_take(void) { return cur && __atomic_exchange_n(&cur->preempt, 0, __ATOMIC_ACQ_REL); }
int k_current_index(void) { return cur ? cur->index : -1; }

KObject *k_alloc(KType t) { KObject *o = calloc(1, sizeof *o); o->type = t; o->refs = 1; return o; }

uint32_t k_new_handle(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) { handles[i] = o; return 0x1000u + (uint32_t)i; }
    fprintf(stderr, "kernel: out of handles\n"); abort();
}

KObject *k_obj(uint32_t h) {
    if (h == H_CUR_THREAD) return cur ? cur->obj : NULL;
    if (h < 0x1001u || h >= 0x1000u + MAX_HANDLES) return NULL;
    return handles[h - 0x1000u];
}

static uint64_t now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t.tv_nsec - t0.tv_nsec);
}
uint64_t k_ticks(void) { return (uint64_t)((__uint128_t)now_ns() * TICKS_PER_SEC / 1000000000ull); }

/* (#37, 2.5.4) The kernel's lock (K): the frame thread's waits for it, and who held it meanwhile. 2.5.3's log from a
   Galaxy S25+ (the game's threads at nice -8): in the late frames the game's thread was still off the processor ~8-11 ms
   more than in the others, outside the game's own waits and its waits for the run token and the GX thread; this lock
   and the GSP's (gsp.c g_lock) were the waits it could be in that nothing timed. k_holder: who took it last (k_who;
   racy reads, diagnostics only). */
extern int g_k_frame_thread;
volatile int g_k_frame_at;
int k_frame_at_set(int at) { const int was = g_k_frame_at; g_k_frame_at = at; return was; }
static __thread int k_host_id = K_HOST_OTHER;
void k_name_host_thread(int id) { k_host_id = id; }
int k_who(void) { return cur ? cur->index : -1 - k_host_id; }
static volatile int k_holder = -1 - K_HOST_OTHER;
static uint64_t lock_wait_by[2][MAX_THREADS + K_HOSTS];   /* [the kernel's, the GSP's][holder]: only the frame thread adds */
volatile uint64_t g_k_frame_klock_ns;
void k_lock_note(int lock, int holder, uint64_t ns) {
    const int i = holder >= 0 ? holder : MAX_THREADS + (-1 - holder);
    if (lock >= 0 && lock < 2 && i >= 0 && i < MAX_THREADS + K_HOSTS) lock_wait_by[lock][i] += ns;
}
static void k_held(void) { k_holder = k_who(); }
static void k_lock(void) {
    if (pthread_mutex_trylock(&K) == 0) { k_held(); return; }
    if (!cur || cur->index != g_k_frame_thread) { pthread_mutex_lock(&K); k_held(); return; }
    const int h = k_holder, was = k_frame_at_set(K_AT_KLOCK);
    const uint64_t w0 = now_ns();
    pthread_mutex_lock(&K);
    const uint64_t d = now_ns() - w0;
    g_k_frame_at = was;
    g_k_frame_klock_ns += d; k_lock_note(0, h, d);
    k_held();
}

/* (#37, 2.5.4; Linux, Android) the frame thread's counters, read by another thread: its time on a core and ready for one
   and how many times it was put on one (/proc/self/task/<tid>/schedstat), its page faults that read storage and its
   state (stat: R on a core or ready for one, S asleep, D waiting for storage). 2.5.3 read them as the thread reached its
   frame limiter's sleep, which a late frame skips: its late frames showed none of them, and the frame after both. */
volatile int g_k_frame_tid;
static void frame_tid_note(void);
int k_frame_proc(KProcFiles *f, KFrameProc *p) {
#ifdef __linux__
    const int tid = g_k_frame_tid;
    if (tid <= 0) return 0;
    if (f->tid != tid) {
        if (f->tid > 0) { if (f->sched >= 0) close(f->sched); if (f->stat >= 0) close(f->stat); }
        char path[64];
        snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", tid); f->sched = open(path, O_RDONLY | O_CLOEXEC);
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid); f->stat = open(path, O_RDONLY | O_CLOEXEC);
        f->tid = tid;
    }
    char b[512]; unsigned long long run, delay, slices;
    ssize_t n = f->sched >= 0 ? pread(f->sched, b, sizeof b - 1, 0) : -1;
    if (n <= 0) return 0;
    b[n] = 0;
    if (sscanf(b, "%llu %llu %llu", &run, &delay, &slices) != 3) return 0;
    p->run_ns = run; p->delay_ns = delay; p->slices = slices; p->majflt = 0; p->state = '?'; p->cpu = -1;
    n = f->stat >= 0 ? pread(f->stat, b, sizeof b - 1, 0) : -1;
    if (n > 0) {
        b[n] = 0;
        const char *e = strrchr(b, ')');   /* (after the thread's name, which may hold spaces) */
        unsigned long long mf; char st;
        if (e && sscanf(e + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %llu", &st, &mf) == 2) { p->state = st; p->majflt = mf; }
        if (e) {   /* (#37, 2.5.5) the core it last ran on: field 39 (its state is field 3, the first after the name) */
            const char *q = e + 1; int field = 2;
            while (*q) {
                while (*q == ' ') q++;
                if (!*q || ++field == 39) break;
                while (*q && *q != ' ') q++;
            }
            if (field == 39 && *q >= '0' && *q <= '9') p->cpu = atoi(q);
        }
    }
    return 1;
#else
    (void)f; (void)p; return 0;
#endif
}

/* (#37, 2.5.4; Android, or Linux with PWR_LATE_SAMPLER=1) Every 4 ms, while the frame thread is at its own work (in none
   of the waits the missed-VBlank lines count: g_k_frame_at), whether it is on a core or ready for one (R), asleep (S) or
   waiting for storage (D), and for S and D where in the system (its wchan, the kernel function it waits in, else its
   system call): tallied per game frame and added, as the frame ends, to the frames that missed their VBlank or to the
   others. The counters above say how long the thread was off the processor; this says in what. ~10 us a sample, on
   another core. */
#ifdef __linux__
#define LS_NAMES 8
#define LS_CPUS 32
#define IRQ_SOFT 12
/* (2.5.5) for the samples on a core or ready for one: which core (its run queue), and that core's clock (cpufreq);
   (2.5.6) per frame: the system's IRQ pressure (us) and the softirqs on the game's cores, per type (irq_frame) */
typedef struct { unsigned n[3]; struct { char name[48]; unsigned n; } w[LS_NAMES]; unsigned w_other;
                 unsigned cpu[LS_CPUS]; double khz; unsigned khz_n;
                 unsigned frames, psi_n, soft_n; double psi_us, soft[IRQ_SOFT]; } LateTally;
static LateTally ls_sum[2];   /* [the others, the missed] */
static pthread_mutex_t LS = PTHREAD_MUTEX_INITIALIZER;
static volatile int ls_on;
static void ls_name(LateTally *t, const char *name, unsigned n) {
    for (int i = 0; i < LS_NAMES; i++) {
        if (t->w[i].n && strcmp(t->w[i].name, name)) continue;
        if (!t->w[i].n) snprintf(t->w[i].name, sizeof t->w[i].name, "%s", name);
        t->w[i].n += n;
        return;
    }
    t->w_other += n;
}
static void ls_merge(LateTally *to, const LateTally *from) {
    for (int k = 0; k < 3; k++) to->n[k] += from->n[k];
    for (int i = 0; i < LS_NAMES && from->w[i].n; i++) ls_name(to, from->w[i].name, from->w[i].n);
    to->w_other += from->w_other;
    for (int c = 0; c < LS_CPUS; c++) to->cpu[c] += from->cpu[c];
    to->khz += from->khz; to->khz_n += from->khz_n;
    to->frames += from->frames; to->psi_n += from->psi_n; to->soft_n += from->soft_n; to->psi_us += from->psi_us;
    for (int k = 0; k < IRQ_SOFT; k++) to->soft[k] += from->soft[k];
}
/* a core's clock now, in kHz (0: not readable) */
static double ls_khz(int cpu) {
    static int fd[LS_CPUS], st[LS_CPUS];   /* st: 0 not opened yet, 1 open, -1 not readable */
    if (cpu < 0 || cpu >= LS_CPUS || st[cpu] < 0) return 0;
    if (!st[cpu]) {
        char path[80]; snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
        fd[cpu] = open(path, O_RDONLY | O_CLOEXEC);
        st[cpu] = fd[cpu] >= 0 ? 1 : -1;
        if (st[cpu] < 0) return 0;
    }
    char b[32]; const ssize_t r = pread(fd[cpu], b, sizeof b - 1, 0);
    if (r <= 0) return 0;
    b[r] = 0;
    return strtod(b, NULL);
}
/* ", on cores 6 55%, 7 45% at 3.91 GHz": the cores of a tally's samples on a core or ready for one, the busiest first */
static void ls_cores(const LateTally *t, char *out, size_t n) {
    out[0] = 0;
    unsigned all = 0; for (int c = 0; c < LS_CPUS; c++) all += t->cpu[c];
    if (!all) return;
    unsigned done[LS_CPUS] = { 0 }; size_t at = 0;
    for (int k = 0; k < 4 && at < n; k++) {
        int best = -1;
        for (int c = 0; c < LS_CPUS; c++) if (t->cpu[c] && !done[c] && (best < 0 || t->cpu[c] > t->cpu[best])) best = c;
        if (best < 0) break;
        done[best] = 1;
        at += (size_t)snprintf(out + at, n - at, "%s%d %.0f%%", k ? ", " : ", on cores ", best, 100.0 * t->cpu[best] / all);
    }
    if (t->khz_n && at < n) snprintf(out + at, n - at, " at %.2f GHz", t->khz / t->khz_n / 1e6);
}
static ssize_t ls_read(int tid, const char *what, char *b, size_t n) {
    char path[64]; snprintf(path, sizeof path, "/proc/self/task/%d/%s", tid, what);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    const ssize_t r = fd >= 0 ? read(fd, b, n - 1) : -1;
    if (fd >= 0) close(fd);
    b[r > 0 ? r : 0] = 0;
    return r;
}
static void ls_where(int tid, char *out, size_t n) {
    char b[160];
    if (ls_read(tid, "wchan", b, sizeof b) > 0) {
        b[strcspn(b, "\n")] = 0;
        if (b[0] && strcmp(b, "0")) { snprintf(out, n, "%.40s", b); return; }
    }
    if (ls_read(tid, "syscall", b, sizeof b) > 0) {   /* "<number> <its arguments> <sp> <pc>", "-1 <sp> <pc>" or "running" */
        long nr;
        if (sscanf(b, "%ld", &nr) == 1) {
            const char *name = NULL;
#ifdef __aarch64__
            switch (nr) {
            case 98: name = "futex"; break; case 101: name = "nanosleep"; break; case 115: name = "clock_nanosleep"; break;
            case 63: name = "read"; break; case 67: name = "pread64"; break; case 64: name = "write"; break;
            case 73: name = "ppoll"; break; case 22: name = "epoll_pwait"; break; case 29: name = "ioctl"; break;
            case 56: name = "openat"; break; case 222: name = "mmap"; break; case 215: name = "munmap"; break;
            case 226: name = "mprotect"; break; case 233: name = "madvise"; break; case 124: name = "sched_yield"; break;
            }
#endif
            if (nr < 0) snprintf(out, n, "outside a system call (a page fault)");
            else if (name) snprintf(out, n, "the system call %s", name);
            else snprintf(out, n, "system call %ld", nr);
            return;
        }
    }
    snprintf(out, n, "?");
}
/* (#37, 2.5.6) Interrupt counters for the late frames: what took the ~9 ms a late frame lost in 2.5.4's and 2.5.5's
   logs (S25+) while the game's thread ran, time the kernel counted neither as the thread's nor as waiting for a core:
   interrupts, or time a hypervisor took. Whichever of these the system lets an app read (the sampler says which as it
   starts): /proc/pressure/irq (the time tasks waited behind interrupts, all cores) and /proc/softirqs (on the game's
   cores) at each frame's end, for the late frames and the others; every 2 s /proc/stat (the game's cores' time in
   interrupts and softirqs, and taken by a hypervisor) and /proc/interrupts (which interrupts come to the game's cores,
   and how often). */
typedef unsigned long CoreMask;   /* bit c: core c (LS_CPUS of them at most) */
static CoreMask fc_want; static int fc_mode;   /* the game's cores (fast_cores_init); fc_mode 0: any core */
static int irq_core(int cpu) { return cpu >= 0 && cpu < LS_CPUS && (fc_mode <= 0 || (fc_want >> cpu & 1)); }
static ssize_t irq_file(const char *path, char *b, size_t n) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t at = 0; ssize_t r;
    while (at < n - 1 && (r = read(fd, b + at, n - 1 - at)) > 0) at += (size_t)r;
    close(fd);
    b[at] = 0;
    return (ssize_t)at;
}
static const char *irq_line_end(const char *p) { const char *e = strchr(p, '\n'); return e ? e + 1 : p + strlen(p); }
/* the CPU numbers of /proc/softirqs' or /proc/interrupts' columns, from its first line ("CPU0 CPU1 ..."); returns their
   count and moves *p past that line */
static int irq_columns(const char **p, int *cols, int max) {
    int n = 0; const char *s = *p, *e = irq_line_end(s);
    while (s < e && n < max) { const char *c = strstr(s, "CPU"); if (!c || c >= e) break; cols[n++] = atoi(c + 3); s = c + 3; }
    *p = e;
    return n;
}
/* a line's counts in the game's cores' columns, summed; *q is left after them */
static unsigned long long irq_counts(const char **q, const int *cols, int nc) {
    unsigned long long sum = 0;
    for (int c = 0; c < nc; c++) {
        char *x; const unsigned long long v = strtoull(*q, &x, 10);
        if (x == *q) break;
        *q = x;
        if (irq_core(cols[c])) sum += v;
    }
    return sum;
}
static char soft_names[IRQ_SOFT][12]; static int soft_types;
static int irq_softirqs(unsigned long long *v) {   /* per type; returns how many types */
    static char b[8192]; const char *p = b;
    if (irq_file("/proc/softirqs", b, sizeof b) <= 0) return 0;
    int cols[64]; const int nc = irq_columns(&p, cols, 64);
    int k = 0;
    while (*p && k < IRQ_SOFT) {
        const char *e = irq_line_end(p);
        while (*p == ' ') p++;
        const char *colon = strchr(p, ':');
        if (!colon || colon >= e) { p = e; continue; }
        if (k >= soft_types) { const int l = (int)(colon - p); snprintf(soft_names[k], sizeof soft_names[k], "%.*s", l < 11 ? l : 11, p); }
        const char *q = colon + 1;
        v[k++] = irq_counts(&q, cols, nc);
        p = e;
    }
    if (k > soft_types) soft_types = k;
    return k;
}
static int irq_pressure(unsigned long long *us) {   /* /proc/pressure/irq's total, in us */
    char b[256];
    if (irq_file("/proc/pressure/irq", b, sizeof b) <= 0) return 0;
    const char *t = strstr(b, "total=");
    if (!t) return 0;
    *us = strtoull(t + 6, NULL, 10);
    return 1;
}
static int irq_stat(unsigned long long v[3]) {   /* the game's cores: interrupts, softirqs, taken (steal), in clock ticks */
    static char b[16384];
    if (irq_file("/proc/stat", b, sizeof b) <= 0) return 0;
    v[0] = v[1] = v[2] = 0;
    int any = 0;
    for (const char *p = b; *p; p = irq_line_end(p)) {
        if (strncmp(p, "cpu", 3) || p[3] < '0' || p[3] > '9') continue;
        int cpu; unsigned long long f[8];   /* user nice system idle iowait irq softirq steal */
        if (sscanf(p, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu", &cpu, &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7]) == 9 && irq_core(cpu)) {
            v[0] += f[5]; v[1] += f[6]; v[2] += f[7]; any = 1;
        }
    }
    return any;
}
#define IRQ_LINES 1024
static struct { char label[12], name[44]; unsigned long long last, acc; } irq_tab[IRQ_LINES];
static int irq_tab_n;
static void irq_name(const char *q, const char *e, char *out, size_t n) {   /* the line's words after its counts, the last n-1 characters */
    char w[256]; size_t m = 0;
    for (; q < e && *q != '\n' && m < sizeof w - 1; q++) if (*q != ' ' || (m && w[m - 1] != ' ')) w[m++] = *q;
    while (m && w[m - 1] == ' ') m--;
    const size_t keep = m < n - 1 ? m : n - 1;   /* (the end: the device's name) */
    memcpy(out, w + m - keep, keep);
    out[keep] = 0;
}
static int irq_interrupts(void) {   /* (under LS) each line's count on the game's cores since the last call, added to its acc */
    static char b[262144]; const char *p = b;
    if (irq_file("/proc/interrupts", b, sizeof b) <= 0) return 0;
    int cols[64]; const int nc = irq_columns(&p, cols, 64);
    for (int i = 0; *p; i++) {
        const char *e = irq_line_end(p), *s = p;
        p = e;
        while (*s == ' ') s++;
        const char *colon = strchr(s, ':');
        if (!colon || colon >= e) continue;
        char label[12]; const int l = (int)(colon - s); snprintf(label, sizeof label, "%.*s", l < 11 ? l : 11, s);
        const char *q = colon + 1;
        const unsigned long long sum = irq_counts(&q, cols, nc);
        int k = i < irq_tab_n && !strcmp(irq_tab[i].label, label) ? i : -1;   /* (the lines keep their order) */
        for (int j = 0; k < 0 && j < irq_tab_n; j++) if (!strcmp(irq_tab[j].label, label)) k = j;
        if (k < 0) {
            if (irq_tab_n >= IRQ_LINES) continue;
            k = irq_tab_n++;
            snprintf(irq_tab[k].label, sizeof irq_tab[k].label, "%s", label);
            irq_name(q, e, irq_tab[k].name, sizeof irq_tab[k].name);
            irq_tab[k].last = sum; irq_tab[k].acc = 0;
            continue;
        }
        if (sum >= irq_tab[k].last) irq_tab[k].acc += sum - irq_tab[k].last;
        irq_tab[k].last = sum;
    }
    return 1;
}
/* what the system lets an app read (the sampler, as it starts), and the 2 s readings since the last stats line (under LS) */
static struct { int psi, soft, stat, irqs; unsigned long long stat_last[3], stat_acc[3]; double since; } irq_blk;
static double irq_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static void irq_block_read(int first) {   /* every 2 s, on the sampler */
    unsigned long long v[3];
    pthread_mutex_lock(&LS);
    if (irq_blk.stat && irq_stat(v)) {
        if (!first) for (int i = 0; i < 3; i++) if (v[i] >= irq_blk.stat_last[i]) irq_blk.stat_acc[i] += v[i] - irq_blk.stat_last[i];
        memcpy(irq_blk.stat_last, v, sizeof v);
    }
    if (irq_blk.irqs) irq_interrupts();
    if (first) {
        for (int k = 0; k < irq_tab_n; k++) irq_tab[k].acc = 0;
        irq_blk.since = irq_now();
    }
    pthread_mutex_unlock(&LS);
}
/* k_late_line: the interrupts line for a stats block with late frames (t: [the others, the late]); resets the block */
static void irq_line(const LateTally *t, int print) {
    char s[1200] = ""; size_t at = 0;
    pthread_mutex_lock(&LS);
    const double secs = irq_now() - irq_blk.since;
    if (print) {
        if (irq_blk.psi && t[1].psi_n && t[0].psi_n)
            at += (size_t)snprintf(s + at, sizeof s - at, "; the system's IRQ pressure %.2f / %.2f ms a frame", t[1].psi_us / 1e3 / t[1].psi_n, t[0].psi_us / 1e3 / t[0].psi_n);
        if (irq_blk.soft && t[1].soft_n && t[0].soft_n && at < sizeof s) {
            double a = 0, b = 0;
            for (int k = 0; k < soft_types; k++) { a += t[1].soft[k]; b += t[0].soft[k]; }
            at += (size_t)snprintf(s + at, sizeof s - at, "; softirqs %.1f / %.1f a frame", a / t[1].soft_n, b / t[0].soft_n);
            int done[IRQ_SOFT] = { 0 }, listed = 0;
            for (int r = 0; r < 4 && at < sizeof s; r++) {   /* the types that came most in the late frames */
                int best = -1;
                for (int k = 0; k < soft_types; k++) if (!done[k] && (best < 0 || t[1].soft[k] > t[1].soft[best])) best = k;
                if (best < 0 || t[1].soft[best] <= 0) break;
                done[best] = 1;
                at += (size_t)snprintf(s + at, sizeof s - at, "%s%s %.1f / %.1f", listed++ ? ", " : " (", soft_names[best],
                                       t[1].soft[best] / t[1].soft_n, t[0].soft[best] / t[0].soft_n);
            }
            if (listed && at < sizeof s) at += (size_t)snprintf(s + at, sizeof s - at, ")");
        }
        const double tick = (double)sysconf(_SC_CLK_TCK);
        if (irq_blk.stat && tick > 0 && secs > 0 && at < sizeof s)
            at += (size_t)snprintf(s + at, sizeof s - at, "; in the last %.0f s there: in interrupts %.0f ms, softirqs %.0f ms, taken by a hypervisor %.0f ms", secs,
                                   irq_blk.stat_acc[0] * 1e3 / tick, irq_blk.stat_acc[1] * 1e3 / tick, irq_blk.stat_acc[2] * 1e3 / tick);
        if (irq_blk.irqs && secs > 0 && at < sizeof s) {
            int done[IRQ_LINES]; memset(done, 0, sizeof done);
            for (int r = 0; r < 4 && at < sizeof s; r++) {
                int best = -1;
                for (int k = 0; k < irq_tab_n; k++) if (!done[k] && (best < 0 || irq_tab[k].acc > irq_tab[best].acc)) best = k;
                if (best < 0 || !irq_tab[best].acc) break;
                done[best] = 1;
                at += (size_t)snprintf(s + at, sizeof s - at, "%s%s %.0f/s (%s)", r ? ", " : "; the most frequent interrupts there: ",
                                       irq_tab[best].label, irq_tab[best].acc / secs, irq_tab[best].name);
            }
        }
    }
    memset(irq_blk.stat_acc, 0, sizeof irq_blk.stat_acc);
    for (int k = 0; k < irq_tab_n; k++) irq_tab[k].acc = 0;
    irq_blk.since = irq_now();
    pthread_mutex_unlock(&LS);
    if (print && s[0]) {
        char cores[160] = "all cores"; size_t c = 0;
        if (fc_mode > 0) for (int i = 0; i < LS_CPUS && c < sizeof cores; i++) if (fc_want >> i & 1) c += (size_t)snprintf(cores + c, sizeof cores - c, "%s%d", c ? ", " : "cores ", i);
        fprintf(stderr, "native: interrupts on the game's %s, in the late frames / the others%s\n", cores, s);
    }
}
static void *late_sampler(void *arg) {
    (void)arg;
    extern volatile double g_frame_last_ms; extern unsigned g_gsp_top_swaps; extern double g_gsp_frame_period_ms;
    KProcFiles pf = { 0, -1, -1 };
    LateTally frame; memset(&frame, 0, sizeof frame);
    unsigned swaps = g_gsp_top_swaps; double began = g_frame_last_ms;
    /* (2.5.6) the interrupt counters this system lets an app read, and their readings at the last frame's end */
    unsigned long long psi0 = 0, soft0[IRQ_SOFT] = { 0 }, v3[3];
    irq_blk.psi = irq_pressure(&psi0); irq_blk.soft = irq_softirqs(soft0) > 0; irq_blk.stat = irq_stat(v3); irq_blk.irqs = irq_file("/proc/interrupts", (char[2]){ 0 }, 2) >= 0;
    fprintf(stderr, "native: interrupt counters an app can read here: /proc/pressure/irq %s, /proc/softirqs %s, /proc/stat %s, /proc/interrupts %s\n",
            irq_blk.psi ? "yes" : "no", irq_blk.soft ? "yes" : "no", irq_blk.stat ? "yes" : "no", irq_blk.irqs ? "yes" : "no");
    irq_block_read(1);
    unsigned ticks = 0;
    struct timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += 4000000;
        if (next.tv_nsec >= 1000000000L) { next.tv_sec++; next.tv_nsec -= 1000000000L; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec + 1) next = now;   /* (the app was in the background) */
        if (++ticks % 500 == 0) irq_block_read(0);   /* (every 2 s) */
        const unsigned sw = g_gsp_top_swaps;
        if (sw != swaps) {   /* a frame ended: its tally to the frames that missed their VBlank, or to the others */
            const double end = g_frame_last_ms, d = end - began, p = g_gsp_frame_period_ms;
            unsigned long long psi1 = 0, soft1[IRQ_SOFT] = { 0 };   /* (2.5.6) this frame's interrupts */
            const int psi_ok = irq_blk.psi && irq_pressure(&psi1), soft_ok = irq_blk.soft && irq_softirqs(soft1) > 0;
            if (sw == swaps + 1 && began > 0 && p > 0 && d > 0 && d <= p * 3.5) {   /* (as gsp.c frame_split: not loading) */
                frame.frames = 1;
                if (psi_ok && psi1 >= psi0) { frame.psi_us = (double)(psi1 - psi0); frame.psi_n = 1; }
                if (soft_ok) { frame.soft_n = 1; for (int k = 0; k < IRQ_SOFT; k++) frame.soft[k] = soft1[k] >= soft0[k] ? (double)(soft1[k] - soft0[k]) : 0; }
                pthread_mutex_lock(&LS); ls_merge(&ls_sum[d > p * 1.5], &frame); pthread_mutex_unlock(&LS);
            }
            if (psi_ok) psi0 = psi1;
            if (soft_ok) memcpy(soft0, soft1, sizeof soft0);
            memset(&frame, 0, sizeof frame); swaps = sw; began = end;
        }
        if (g_k_frame_at != K_AT_WORK) continue;
        KFrameProc fp;
        if (!k_frame_proc(&pf, &fp)) continue;
        const int k = fp.state == 'S' ? 1 : fp.state == 'D' ? 2 : 0;
        frame.n[k]++;
        if (k) { char w[48]; ls_where(pf.tid, w, sizeof w); ls_name(&frame, w, 1); }
        else if (fp.cpu >= 0 && fp.cpu < LS_CPUS) {   /* (2.5.5) on which core, at what clock */
            frame.cpu[fp.cpu]++;
            const double khz = ls_khz(fp.cpu);
            if (khz > 0) { frame.khz += khz; frame.khz_n++; }
        }
    }
    return NULL;
}
/* (#37, 2.5.5; Android, or Linux with PWR_FAST_CORES=1) The frame thread on the phone's fastest cores. 2.5.4's log from a
   Galaxy S25+ (cores 0-5 at 3.5 GHz, 6-7 at 4.3): in the 0.43% of frames that missed their VBlank the game's thread was at
   work ~18 ms against ~7, but on a core only ~7.6 ms and ready for one ~0.4 (as in the others), and in ~8 ms of each it
   was running as far as /proc showed yet the kernel counted that time neither as its own nor as waiting: time its core
   spent on something else beneath it, most likely the hardware's interrupts, which phones give mostly to their lesser
   cores. The fastest tier (cpu_capacity, else cpuinfo_max_freq), with the next one when it has a single core; none when
   all cores are alike. Set again every 120 frames: before Linux 6.2 a move between Android's cpusets (the app to the
   background and back) dropped a thread's own affinity. PWR_NO_FAST_CORES=1: any core; PWR_GAME_CPUS=6,7 (or 4-7): those.
   A plain mask and the system call, not glibc's cpu_set_t: the Android build includes volk.h before this file's
   _GNU_SOURCE, so bionic's sched.h leaves out cpu_set_t and sched_setaffinity. (CoreMask, fc_want: above, irq_core) */
static int cpu_list(const char *s, CoreMask *set, char *desc, size_t n) {
    *set = 0;
    int k = 0;
    while (*s) {
        char *e; long a = strtol(s, &e, 10), b = a;
        if (e == s) break;
        if (*e == '-') { const char *f = e + 1; b = strtol(f, &e, 10); if (e == f) b = a; }
        for (long c = a; c <= b && c >= 0 && c < LS_CPUS; c++) if (!(*set >> c & 1)) { *set |= 1UL << c; k++; }
        s = e; while (*s == ',' || *s == ' ') s++;
    }
    size_t at = 0; desc[0] = 0;
    for (int c = 0; c < LS_CPUS && at < n; c++) if (*set >> c & 1) at += (size_t)snprintf(desc + at, n - at, "%s%d", at ? ", " : "", c);
    return k;
}
static long core_speed(int cpu, int source) {   /* source 0: its capacity, 1: its highest clock (kHz); <= 0: not readable */
    char path[96]; long v = -1;
    snprintf(path, sizeof path, source ? "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq" : "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
    FILE *f = fopen(path, "r");
    if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); }
    return v;
}
static int fast_cores(CoreMask *set, char *desc, size_t n) {
    int ncpu = (int)sysconf(_SC_NPROCESSORS_CONF); if (ncpu > LS_CPUS) ncpu = LS_CPUS;
    if (ncpu < 2) { snprintf(desc, n, "a single core"); return 0; }
    long sp[LS_CPUS]; int source, ok = 0;
    for (source = 0; source < 2 && !ok; source++) { ok = 1; for (int c = 0; c < ncpu; c++) if ((sp[c] = core_speed(c, source)) <= 0) ok = 0; }
    source--;
    if (!ok) { snprintf(desc, n, "the cores' speeds are not readable"); return 0; }
    long top = 0; for (int c = 0; c < ncpu; c++) if (sp[c] > top) top = sp[c];
    int count = 0; for (int c = 0; c < ncpu; c++) count += sp[c] == top;
    long floor_ = top;
    if (count < 2) { long next = 0; for (int c = 0; c < ncpu; c++) if (sp[c] < top && sp[c] > next) next = sp[c]; if (next > 0) floor_ = next; }
    *set = 0;
    int k = 0; long rest = 0;
    for (int c = 0; c < ncpu; c++) { if (sp[c] >= floor_) { *set |= 1UL << c; k++; } else if (sp[c] > rest) rest = sp[c]; }
    if (!rest) { snprintf(desc, n, "all %d cores alike", ncpu); return 0; }
    size_t at = 0;
    for (int c = 0; c < ncpu && at < n; c++) if (*set >> c & 1) at += (size_t)snprintf(desc + at, n - at, "%s%d", at ? ", " : "cores ", c);
    if (at < n) {
        if (source) snprintf(desc + at, n - at, " of %d (up to %.2f GHz; the others up to %.2f)", ncpu, (double)top / 1e6, (double)rest / 1e6);
        else snprintf(desc + at, n - at, " of %d (capacity %ld; the others up to %ld)", ncpu, top, rest);
    }
    return k;
}
static pthread_once_t fc_once = PTHREAD_ONCE_INIT;   /* fc_mode: 0 any core, 1 fc_want */
static void fast_cores_init(void) {
    char desc[200] = "";
    const char *list = getenv("PWR_GAME_CPUS");
#ifdef __ANDROID__
    const int fast = 1;
#else
    const int fast = getenv("PWR_FAST_CORES") != NULL;
#endif
    if (getenv("PWR_NO_FAST_CORES")) { fc_mode = 0; fprintf(stderr, "native: the game's threads on any core (PWR_NO_FAST_CORES)\n"); }
    else if (list && *list) {
        fc_mode = cpu_list(list, &fc_want, desc, sizeof desc) > 0;
        fprintf(stderr, fc_mode ? "native: the game's threads on cores %s (PWR_GAME_CPUS)\n" : "native: PWR_GAME_CPUS names no core: %s\n", fc_mode ? desc : list);
    } else if (fast) {
        fc_mode = fast_cores(&fc_want, desc, sizeof desc) > 0;
        fprintf(stderr, fc_mode ? "native: the game's threads on the fastest cores, %s (#37; PWR_NO_FAST_CORES=1: any core)\n"
                                : "native: the game's threads on any core: %s\n", desc);
    }
}
static void fast_cores_place(int tid) {
    pthread_once(&fc_once, fast_cores_init);
    if (fc_mode <= 0) return;
    static int told;
    if (syscall(SYS_sched_setaffinity, tid, sizeof fc_want, &fc_want) && errno != ESRCH && !__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "native: the game's threads left on any core: %s\n", strerror(errno));
}
/* (#37, 2.5.6) every guest thread's host thread, not only the frame thread's: they take turns with it (one at a time),
   and 2.5.5's log from the S25+ had the late frames wait ~5.5 ms for their turn (~1.2 in the others) while the other
   guest threads ran on the slower cores. Each is placed as it starts and again every 120 frames (frame_tid_note), and
   leaves the table as its host thread ends (a key's destructor: ExitThread ends it with pthread_exit). On Android its
   performance hints move to the game's own session (android.c). */
#define GUEST_SLOTS 64
static volatile int guest_tids[GUEST_SLOTS];
static pthread_key_t guest_key; static pthread_once_t guest_once = PTHREAD_ONCE_INIT;
static void guest_gone(void *slot) {
    const int s = (int)(intptr_t)slot - 1;
    if (s >= 0 && s < GUEST_SLOTS) __atomic_store_n(&guest_tids[s], 0, __ATOMIC_RELEASE);
#ifdef __ANDROID__
    { extern void msr_android_perf_guest(int begin); msr_android_perf_guest(0); }
#endif
}
static void guest_key_make(void) { pthread_key_create(&guest_key, guest_gone); }
static void guests_place(void) {
    for (int s = 0; s < GUEST_SLOTS; s++) { const int tid = __atomic_load_n(&guest_tids[s], __ATOMIC_ACQUIRE); if (tid) fast_cores_place(tid); }
}
#endif
/* (2.5.6) the calling host thread runs a guest thread (thread_main, thread_resume_main, main_thread) */
static void guest_begin(void) {
#ifdef __linux__
    pthread_once(&guest_once, guest_key_make);
    const int tid = (int)syscall(SYS_gettid);
    for (int s = 0; s < GUEST_SLOTS; s++) {
        int free_ = 0;
        if (__atomic_compare_exchange_n(&guest_tids[s], &free_, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            pthread_setspecific(guest_key, (void *)(intptr_t)(s + 1));
            break;
        }
    }
    fast_cores_place(tid);
#ifdef __ANDROID__
    { extern void msr_android_perf_guest(int begin); msr_android_perf_guest(1); }
#endif
#endif
}
static void frame_tid_note(void) {
#ifdef __linux__
    static __thread int tid;
    static __thread unsigned placed;
    if (!tid) tid = (int)syscall(SYS_gettid);
    g_k_frame_tid = tid;
    if (placed++ % 120 == 0) guests_place();   /* (#37, 2.5.5; 2.5.6: every guest thread) */
    static int started;
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE) && !__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
#ifdef __ANDROID__
        const int want = 1;
#else
        const int want = getenv("PWR_LATE_SAMPLER") != NULL;
#endif
        pthread_t th;
        if (want && !pthread_create(&th, NULL, late_sampler, NULL)) { pthread_detach(th); ls_on = 1; }
    }
#endif
}
/* the holders' names for k_late_line */
static void who_name(int i, char *out, size_t n) {
    static const char *const host[K_HOSTS] = { "the main thread", "the GX thread", "the timer thread", "another of the port's threads" };
    if (i >= MAX_THREADS) { snprintf(out, n, "%s", host[i - MAX_THREADS]); return; }
    const KThread *t = threads[i];
    if (t) snprintf(out, n, "thread k%d (priority %d)", i, t->prio); else snprintf(out, n, "thread k%d", i);
}
static void holders(char *out, size_t n, int lock, const uint64_t *was, double frames) {
    double sum = 0; int order[MAX_THREADS + K_HOSTS], m = 0;
    for (int i = 0; i < MAX_THREADS + K_HOSTS; i++) if (lock_wait_by[lock][i] > was[i]) { sum += (double)(lock_wait_by[lock][i] - was[i]); order[m++] = i; }
    for (int a = 0; a < m; a++) for (int b = a + 1; b < m; b++)
        if (lock_wait_by[lock][order[b]] - was[order[b]] > lock_wait_by[lock][order[a]] - was[order[a]]) { const int s = order[a]; order[a] = order[b]; order[b] = s; }
    size_t at = (size_t)snprintf(out, n, "%.2f ms a frame", sum / 1e6 / frames);
    for (int k = 0; k < m && k < 3 && at < n; k++) {
        char w[48]; who_name(order[k], w, sizeof w);
        at += (size_t)snprintf(out + at, n - at, "%s %s %.0f%%", k ? "," : ", behind", w, 100.0 * (double)(lock_wait_by[lock][order[k]] - was[order[k]]) / sum);
    }
}
/* main.c, after its missed-VBlank lines, since the last call: the sampler's tallies (print: a block with a missed frame)
   and who held the locks the frame thread waited for (any block with frames, the others' waits being the comparison) */
void k_late_line(int print, unsigned frames, const char *more) {
    static uint64_t was[2][MAX_THREADS + K_HOSTS];
    char locks[2][200] = { "", "" };
    double any = 0;
    for (int l = 0; l < 2; l++) {
        for (int i = 0; i < MAX_THREADS + K_HOSTS; i++) any += (double)(lock_wait_by[l][i] - was[l][i]);
        holders(locks[l], sizeof locks[l], l, was[l], frames ? frames : 1);
    }
    char s[1400] = "";
#ifdef __linux__
    if (ls_on) {
        LateTally t[2];
        pthread_mutex_lock(&LS); memcpy(t, ls_sum, sizeof t); memset(ls_sum, 0, sizeof ls_sum); pthread_mutex_unlock(&LS);
        size_t at = 0;
        for (int m = 1; m >= 0 && at < sizeof s; m--) {
            const unsigned all = t[m].n[0] + t[m].n[1] + t[m].n[2];
            at += (size_t)snprintf(s + at, sizeof s - at, "%s%u samples: on a core or ready for one %.0f%%, asleep %.0f%%, waiting for storage %.0f%%",
                                   m ? "in the frames that missed their VBlank, " : "; in the others, ", all,
                                   all ? 100.0 * t[m].n[0] / all : 0, all ? 100.0 * t[m].n[1] / all : 0, all ? 100.0 * t[m].n[2] / all : 0);
            char cores[120]; ls_cores(&t[m], cores, sizeof cores);
            if (at < sizeof s) at += (size_t)snprintf(s + at, sizeof s - at, "%s", cores);
            for (int i = 0; i < LS_NAMES && t[m].w[i].n && at < sizeof s; i++)
                at += (size_t)snprintf(s + at, sizeof s - at, "%s%s %u", i ? ", " : " (in: ", t[m].w[i].name, t[m].w[i].n);
            if (t[m].w_other && at < sizeof s) at += (size_t)snprintf(s + at, sizeof s - at, ", elsewhere %u", t[m].w_other);
            if (t[m].w[0].n && at < sizeof s) at += (size_t)snprintf(s + at, sizeof s - at, ")");
        }
        if (print && s[0]) fprintf(stderr, "native: the game's thread at its own work, sampled every 4 ms, %s\n", s);
        s[0] = 0;
        irq_line(t, print && t[1].frames);   /* (2.5.6) and the interrupts in those frames */
    }
#endif
    if (print && s[0])
        fprintf(stderr, "native: the game's thread at its own work, sampled every 4 ms, %s\n", s);
    if (frames && any > 0)
        fprintf(stderr, "native: the game's thread's waits for the kernel's lock: %s; for the GSP's lock: %s%s\n", locks[0], locks[1], more ? more : "");
    memcpy(was, lock_wait_by, sizeof was);
}

/* #73: the game's frame timer (0x13C608) reads its microsecond clock (0x19E1E8: svcGetSystemTick) as each frame starts,
   and the frame's time is the difference from the last. Its frame starts on the VBlank, but now and then 1-3 ms after it
   (the previous frame's GPU work; 1 frame in 20 at 120 FPS), and the game then advanced that frame by more and the next
   by less while the display showed each for one refresh: judder at 60-144 FPS that 30 FPS hid (the same jitter, a tenth
   of its frame). Its reading (the call returning to 0x13C660) is the time of the VBlank that started the frame, when
   that VBlank is less than a frame old and newer than the timer's last reading (a frame without a VBlank of its own, as
   while loading, keeps the real time): the game then advances by whole VBlanks. PWR_NO_FRAME_SNAP=1: the real time. */
#define FrameTimerReturn 0x13C660u   /* after its bl to the clock (0x19E1E8), whose svc 0x28 is at 0x19E1EC */
static volatile uint64_t vblank_ns, vblank_period_ns;   /* main.c's last VBlank (k_vblank_mark), on this clock */
void k_vblank_mark(uint64_t period_ns, uint64_t late_ns) {   /* its tick: the delivery less how late it was */
    const uint64_t now = now_ns();
    if (late_ns > period_ns / 2 || late_ns > now) late_ns = 0;
    vblank_period_ns = period_ns;
    vblank_ns = now - late_ns;
}
static uint64_t frame_stamp_ns(const CPU *c, uint64_t now) {
    static int on = -1; static uint32_t after_svc;
    if (on < 0) {   /* this game's code: the timer's bl to its clock, the clock's svc (the release's addresses: release.h) */
        const uint32_t ret = msr_addr(FrameTimerReturn), svc = msr_addr(0x19E1ECu);
        on = !getenv("PWR_NO_FRAME_SNAP") && ret && svc && rd32(ret - 4) == msr_word(FrameTimerReturn - 4, 0xEB0186E1u) &&
             rd32(svc) == 0xEF000028u;
        after_svc = svc + 4;
        fprintf(stderr, "native: the game's frame time %s\n", on ? "follows the VBlanks (whole refreshes, #73)" : "is the real time");
    }
    if (!on || c->r[15] != after_svc) return now;
    static struct { uint32_t timer; uint64_t last; } seen[8];   /* each timer object's (r4) last reading */
    const uint32_t timer = c->r[4];
    int i = 0;
    while (i < 8 && seen[i].timer && seen[i].timer != timer) i++;
    if (i == 8) return now;
    const uint64_t v = vblank_ns, period = vblank_period_ns;
    /* (a last reading ahead of now: a state loaded, the clock set back to the state's time) */
    const int newer = v > seen[i].last || seen[i].last > now;
    const uint64_t stamp = v && period && now >= v && now - v < period && newer ? v : now;
    seen[i].timer = timer;
    seen[i].last = stamp;
    return stamp;
}

/* wait until deadline (ns since t0; UINT64_MAX = forever) or a wake-up; returns 0 on timeout. A guest thread sleeps on its
   own condition variable (KC only for a caller that is not one) */
static void give_token(KThread *self);
void k_ev(int code, uint32_t a, uint32_t b);
extern int g_k_frame_thread; extern volatile uint64_t g_k_frame_idle_ns, g_k_frame_token_ns, g_k_frame_cpu_ns;
extern volatile int g_k_cpu_clock_ok;
/* (#37) this thread's processor time (0 where the system has no such clock) */
static uint64_t thread_cpu_ns(void) {
#ifdef __SWITCH__
    const uint64_t ns = msr_nx_thread_cpu_ns();
    if (ns) g_k_cpu_clock_ok = 1;
    return ns;
#else
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return 0;
    g_k_cpu_clock_ok = 1;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}
static int kwait_until_(uint64_t deadline);
static int kwait_until(uint64_t deadline) {   /* the frame thread's time in it: main.c's load line */
    if (!cur || cur->index != g_k_frame_thread) return kwait_until_(deadline);
    g_k_frame_cpu_ns = thread_cpu_ns();
    const int was = k_frame_at_set(K_AT_WAIT);
    const uint64_t w0 = now_ns(); const int r = kwait_until_(deadline);
    g_k_frame_idle_ns += now_ns() - w0;
    g_k_frame_at = was;
    return r;
}
static int kwait_until_(uint64_t deadline) {
    if (cur) give_token(cur);   /* blocking: let another guest thread run */
    if (cur && cur->abandon) return 0;   /* a save state is loading */
    k_ev(6, 0, 0);
    pthread_cond_t *cv = cur ? &tcv[cur->index] : &KC;
    if (cur) t_blocked[cur->index] = 1;
    int r;
    if (deadline == UINT64_MAX) { pthread_cond_wait(cv, &K); r = 1; }
    else {
        uint64_t n = now_ns();
        if (n >= deadline) r = 0;
        else {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t add = deadline - n;
            ts.tv_sec += (time_t)(add / 1000000000ull); ts.tv_nsec += (long)(add % 1000000000ull);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            r = pthread_cond_timedwait(cv, &K, &ts) != ETIMEDOUT || now_ns() < deadline;
        }
    }
    k_held();
    if (cur) t_blocked[cur->index] = 0;
    if (cur && cur->abandon) r = 0;
    return r;
}
static uint64_t deadline_from(int64_t ns) { return ns < 0 ? UINT64_MAX : now_ns() + (uint64_t)ns; }

void k_signal(KObject *o) {
    k_lock(); o->signaled = 1; wake_obj(o); pthread_mutex_unlock(&K);
}

/* ---- scheduling: one guest thread runs at a time (the 3DS app core), highest priority first ----
 * running = thread allowed to execute guest code. A thread gives up the token when it blocks, sleeps or exits, and
 * at any svc when a strictly higher-priority thread is ready. All under K. */
static KThread *running;
int g_main_prio = 0x30;

/* A thread a game mod adds on the 3DS's other core (svcCreateThread processor 1, its code not the game's) ran beside
   the game's threads there; here it comes after every one of them, so a loop of its that waits without a system call
   (Randovania's game connection, msr-remote-connector: its network thread waits so for the game thread to run the Lua
   it received) cannot keep them from running. It still runs whenever they all wait, as each frame they do. */
static int sched_prio(const KThread *t) { return t->beside ? 0x40 + t->prio : t->prio; }

static int best_ready(KThread *self) {
    for (int i = 0; i < MAX_THREADS; i++) { KThread *o = threads[i]; if (o && o != self && o->ready && sched_prio(o) < sched_prio(self)) return 0; }
    return 1;
}
static int freeze_req;
static void freeze_note(void);
static void give_token(KThread *self) { if (running == self) { running = NULL; wake_ready(); freeze_note(); } }
/* the threads waiting for the token (they sort out among themselves who takes it) */
static void wake_ready(void) { for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->ready) wake_index(i); }
/* the threads waiting for o */
static void wake_obj(KObject *o) {
    for (int i = 0; i < MAX_THREADS; i++) {
        if (!t_blocked[i] || !t_nwo[i]) continue;
        for (int k = 0; k < t_nwo[i]; k++) if (t_wo[i][k] == o) { pthread_cond_signal(&tcv[i]); break; }
    }
}
static uint64_t ks_wait_ns, ks_waits, ks_pre_ns, ks_pres;   /* PWR_GX_STATS: ready threads waiting for the token (k_stats) */
static void take_token(KThread *self) {
    if (running == self) return;
    self->ready = 1;
    /* a higher-priority thread that becomes ready (an interrupt's event, a timer) runs at the running thread's next loop
       head or function return, as on the 3DS, not only at its next svc or the end of its 1 ms slice */
    if (running && sched_prio(running) > sched_prio(self)) { running->preempt = 1; __atomic_store_n(&running->cpu.budget, 0, __ATOMIC_RELAXED); }
    uint64_t w0 = 0; int lower = 0;
    if (!(running == NULL && best_ready(self))) { w0 = now_ns(); lower = running && sched_prio(running) > sched_prio(self); }
    if (w0) k_ev(4, running ? (uint32_t)running->index : 0xff, 0);
    const int frame = w0 && self->index == g_k_frame_thread, was = frame ? k_frame_at_set(K_AT_TOKEN) : 0;
    while (!self->abandon && !(running == NULL && best_ready(self) && (!freeze_req || self->nest > 1))) {
        t_blocked[self->index] = 1; pthread_cond_wait(&tcv[self->index], &K); t_blocked[self->index] = 0;
        k_held();
    }
    if (frame) g_k_frame_at = was;
    if (w0) k_ev(5, 0, 0);
    if (w0) { uint64_t d = now_ns() - w0; if (lower) { ks_pre_ns += d; ks_pres++; } else { ks_wait_ns += d; ks_waits++; }
              if (self->index == g_k_frame_thread) g_k_frame_token_ns += d; }   /* (#37: gsp.c's frames that missed their VBlank) */
    self->ready = 0;
    if (!self->abandon) running = self;
}
/* a guest thread about to wait for something outside the kernel (gsp.c: room in the GX queue) lets the others run meanwhile */
void k_wait_outside_begin(const char *what) { if (!cur) return; cur->outside = what; k_lock(); give_token(cur); pthread_mutex_unlock(&K); }
void k_wait_outside_end(void) { if (!cur) return; cur->outside = NULL; k_lock(); take_token(cur); pthread_mutex_unlock(&K); }
void k_stats(void) {
    k_lock();
    fprintf(stderr, "kernel: token waits behind a lower-priority thread %llu x %.3f ms, others %llu x %.3f ms\n",
            (unsigned long long)ks_pres, ks_pres ? ks_pre_ns / 1e6 / ks_pres : 0., (unsigned long long)ks_waits, ks_waits ? ks_wait_ns / 1e6 / ks_waits : 0.);
    ks_wait_ns = ks_waits = ks_pre_ns = ks_pres = 0;
    pthread_mutex_unlock(&K);
}
/* svc boundary: re-acquire the token, or hand it to a strictly higher-priority ready thread */
static void sched_point(KThread *self) {
    k_lock();
    if (running == self) {
        if (freeze_req && self->nest <= 1) give_token(self);   /* a save state: stop here */
        else for (int i = 0; i < MAX_THREADS; i++) { KThread *o = threads[i];
            if (o && o != self && o->ready && sched_prio(o) < sched_prio(self)) { give_token(self); break; } }
    }
    take_token(self);
    pthread_mutex_unlock(&K);
}

/* dispatch.cpp: the running thread used up its time slice in guest code */
void k_slice_end(void) { if (cur) sched_point(cur); }

/* ---- waitable objects ---- */
static int ready(KObject *o, KThread *t) {
    switch (o->type) {
    case KO_EVENT: case KO_TIMER: return o->signaled;
    case KO_SEMAPHORE: return o->count > 0;
    case KO_MUTEX: return o->owner == NULL || o->owner == t;
    case KO_THREAD: return o->thread && o->thread->finished;
    default: return 0;
    }
}
static void acquire(KObject *o, KThread *t) {
    switch (o->type) {
    case KO_EVENT: case KO_TIMER: if (o->reset_type == 0) o->signaled = 0; break;
    case KO_SEMAPHORE: o->count--; break;
    case KO_MUTEX: o->owner = t; o->lock_count++; break;
    default: break;
    }
}

static uint32_t wait_n(KThread *t, uint32_t *hs, int n, int all, int64_t ns, int32_t *out_idx) {
    KObject *objs[64];
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) { objs[i] = k_obj(hs[i]); if (!objs[i]) return RES_BAD_HANDLE; }
    uint64_t dl = deadline_from(ns);
    uint32_t res = RES_TIMEOUT;
    if (t) { t_wo[t->index] = objs; t_nwo[t->index] = n; }   /* wake_obj finds this thread through them */
    for (;;) {
        if (all) {
            int ok = 1; for (int i = 0; i < n; i++) ok &= ready(objs[i], t);
            if (ok) { for (int i = 0; i < n; i++) acquire(objs[i], t); *out_idx = 0; res = RES_OK; break; }
        } else {
            int got = -1;
            for (int i = 0; i < n && got < 0; i++) if (ready(objs[i], t)) { acquire(objs[i], t); got = i; }
            if (got >= 0) { *out_idx = got; res = RES_OK; break; }
        }
        if (ns == 0 || !kwait_until(dl)) { *out_idx = -1; break; }
    }
    if (t) { t_nwo[t->index] = 0; t_wo[t->index] = NULL; }
    return res;
}

/* ---- threads ---- */
typedef struct { KThread *t; } ThreadStart;

/* A thread that has finished leaves its slot (its index: scheduling, its thread-local storage) to the next one, as on the
   3DS, where 32 is how many may live at once. Up to 2.5.7 each kept its slot for good, so a game that starts threads as
   it plays ended at the 33rd of a session (3DNewLand #22, entering a level). Samus Returns makes 13 as it boots and none
   seen since (a file loaded, the last save, a teleport). The finished one's KThread stays allocated (about 1 KB): handles to it, and its host thread on its way out, may
   still read it. PWR_THREAD_LOG=1 logs each thread made; PWR_TEST_THREADS=<n>: fewer slots, PWR_TEST_THREADS_KEPT=1:
   kept for good as before (tests). */
static KThread *new_thread(void) {
    static int slots = 0, kept, made;
    if (!slots) {
        const char *e = getenv("PWR_TEST_THREADS");
        slots = e ? atoi(e) : MAX_THREADS; if (slots < 1 || slots > MAX_THREADS) slots = MAX_THREADS;
        kept = getenv("PWR_TEST_THREADS_KEPT") != NULL;
    }
    for (int i = 0; i < slots; i++) if (!threads[i] || (threads[i]->finished && !kept)) {
        const int again = threads[i] != NULL;
        KThread *t = calloc(1, sizeof *t); t->index = i; threads[i] = t;
        if (again) memset(g_mem + VA_TLS + 0x200u * (uint32_t)i, 0, 0x200u);   /* (a new thread's storage is clear) */
        t->obj = k_alloc(KO_THREAD); t->obj->thread = t; t->handle = k_new_handle(t->obj);
        made++;
        static int log_it = -1; if (log_it < 0) log_it = getenv("PWR_THREAD_LOG") != NULL;
        if (log_it) {
            int live = 0; for (int k = 0; k < MAX_THREADS; k++) live += threads[k] && !threads[k]->finished;
            fprintf(stderr, "kernel: thread %d of the session in slot %d%s, %d live\n", made, i, again ? " (used before)" : "", live);
        }
        return t;
    }
    fprintf(stderr, "kernel: too many threads (%d slots, %d threads made in this session)\n", slots, made);
    pthread_mutex_unlock(&K);   /* (the report takes it, and nothing after this needs it) */
    k_hang_report();            /* what each one is doing */
    abort();
}

static void thread_finish(KThread *t) {
    k_lock(); t->finished = 1; give_token(t); wake_obj(t->obj); pthread_mutex_unlock(&K);
}

/* a guest thread's host thread: runs it; when a save state is loaded, parks, then runs the thread's saved state (a wait
   it was in is issued again). Returns 1 when the guest thread returned, 0 when the state has no such thread. */
static int freeze_parked(KThread *t);
static int thread_body(KThread *t) {
    for (;;) {
        k_lock(); take_token(t); pthread_mutex_unlock(&K);
        if (!t->abandon && t->resume_svc) {
            uint32_t n = t->resume_svc - 1; t->resume_svc = 0;
            rt_svc(&t->cpu, n, t->cpu.r[15] - (t->cpu.thumb ? 2u : 4u));
        }
        if (!t->abandon) rt_run(&t->cpu);
        if (!t->abandon) return 1;
        if (!freeze_parked(t)) return 0;
    }
}

static void *thread_main(void *p) {
    ThreadStart s = *(ThreadStart *)p; free(p);
    k_game_thread(); guest_begin();
    cur = s.t;
    k_trace("thread start entry=%08x arg=%08x sp=%08x", s.t->cpu.r[15], s.t->cpu.r[0], s.t->cpu.r[13]);
    if (thread_body(s.t)) { k_trace("thread returned"); thread_finish(s.t); }
    return NULL;
}
static void *thread_resume_main(void *p) {   /* a thread of a loaded state that had no host thread here */
    KThread *t = p; cur = t;
    k_game_thread(); guest_begin();
    if (thread_body(t)) thread_finish(t);
    return NULL;
}

/* ---- memory map (svcQueryMemory): what the game allocated or was given, under K ---- */
typedef struct { uint32_t base, size, perm, state; } Region;
#define MAX_REGIONS 256
static Region regions[MAX_REGIONS];
static int nregions;
void k_add_region(uint32_t base, uint32_t size, uint32_t perm, uint32_t state) {
    size = (size + 0xfff) & ~0xfffu;
    if (!size) return;
#ifdef __SWITCH__
    rt_mem_commit(base, size);   /* (nothing is behind the 3DS's memory there until it is given: nx.c) */
#endif
    for (int i = 0; i < nregions; i++)          /* grow an allocation that continues one */
        if (regions[i].base + regions[i].size == base && regions[i].state == state && regions[i].perm == perm) { regions[i].size += size; return; }
    if (nregions < MAX_REGIONS) regions[nregions++] = (Region){ base, size, perm, state };
}
/* the map for Samus Returns' cheats (msr/cheats.cpp): a region's state at an address (0: none), the regions */
uint32_t k_region_state(uint32_t addr) {
    uint32_t st = 0;
    k_lock();
    for (int i = 0; i < nregions; i++) if (addr >= regions[i].base && addr - regions[i].base < regions[i].size) { st = regions[i].state; break; }
    pthread_mutex_unlock(&K);
    return st;
}
int k_region_list(uint32_t *base, uint32_t *size, uint32_t *state, int max) {
    k_lock();
    int n = nregions < max ? nregions : max;
    for (int i = 0; i < n; i++) { base[i] = regions[i].base; size[i] = regions[i].size; state[i] = regions[i].state; }
    pthread_mutex_unlock(&K);
    return n;
}
static void query_memory(uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *perm, uint32_t *state) {
    uint32_t lo = 0, hi = 0xFFFFFFFFu;
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->base && addr - r->base < r->size) { *base = r->base; *size = r->size; *perm = r->perm; *state = r->state; return; }
        if (r->base + r->size <= addr && r->base + r->size > lo) lo = r->base + r->size;
        if (r->base > addr && r->base - 1 < hi) hi = r->base - 1;
    }
    *base = lo; *size = hi - lo + 1; *perm = 0; *state = 0;   /* free */
}

/* ---- timers: one host thread fires them, under K ---- */
#define MAX_TIMERS 64
typedef struct { KObject *o; uint64_t due, interval; int armed; } Timer;
static Timer timers[MAX_TIMERS];
static pthread_t timer_thread;
static void *timer_main(void *arg) {
    (void)arg;
    k_game_thread();
    k_name_host_thread(K_HOST_TIMER);
    k_lock();
    for (;;) {
        k_held();   /* (back from its wait below) */
        uint64_t n = now_ns(), next = UINT64_MAX;
        for (int i = 0; i < MAX_TIMERS; i++) {
            Timer *tm = &timers[i];
            if (!tm->o || !tm->armed) continue;
            if (tm->due <= n) {
                tm->o->signaled = 1;
                if (tm->interval) { tm->due += tm->interval; if (tm->due < n) tm->due = n + tm->interval; }
                else tm->armed = 0;
                wake_obj(tm->o);
                if (tm->o->reset_type == 2) tm->o->signaled = 0;   /* pulse: wakes the current waiters only */
            }
            if (tm->armed && tm->due < next) next = tm->due;
        }
        /* not kwait_until: this host thread holds no run token */
        if (next == UINT64_MAX) { pthread_cond_wait(&TC, &K); continue; }
        uint64_t add = next - now_ns();
        if ((int64_t)add <= 0) continue;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(add / 1000000000ull); ts.tv_nsec += (long)(add % 1000000000ull);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&TC, &K, &ts);
    }
    return NULL;
}
static Timer *timer_for(KObject *o) {
    for (int i = 0; i < MAX_TIMERS; i++) if (timers[i].o == o) return &timers[i];
    return NULL;
}

/* A sleep to within microseconds. nanosleep on Windows wakes on the 1 ms system tick, often 1-2 ms late; the game's frame
   limiter sleeps until 16 ms (8, 6 ms) after a frame began, then waits for the VBlank at 16.7 ms (8.3, 6.9 ms): a late
   wake-up missed it and the frame took two (60 FPS ran at ~43). The bulk waits on a high-resolution timer, the last
   millisecond yields in a loop. Also the host's VBlank tick (main.c).
   Power-saving waits (k_set_power_saving): the whole wait is on the timer, which wakes within a few tenths of a
   millisecond; main.c gives the frame limit above 30 FPS a millisecond more to spare then, so the loop is not needed to
   meet the VBlank.
   On a processor with few threads the loop took them from the game's, and on a handheld or laptop the graphics' power. */
/* The game's frame thread, for main.c's 2 s load line: the guest thread whose svcSleepThread returns to the frame limiter
   (g_k_limiter_lr, main.c sets it), and its time blocked in a wait (kwait_until: the VBlank, the GPU, other threads) or
   asleep, the rest of each frame being its own work. Only that thread adds to it. */
uint32_t g_k_limiter_lr;
int g_k_frame_thread = -1;
volatile uint64_t g_k_frame_idle_ns;
volatile uint64_t g_k_frame_token_ns;   /* its waits for the run token (within its work) */
/* (#37) its processor time as it last began to wait or sleep (its work less this: the host stopped it, as when another
   program or thread had its core, it waited for a lock, or memory came back from storage), and its time in svcs less
   their waits, the run token and its own GX commands (file reads, the services' work), with the longest such svc of each
   game frame (by the parity of the top screen's swaps: gsp.c reads the frame that just ended while this one fills) */
volatile uint64_t g_k_frame_cpu_ns, g_k_frame_svc_ns;
volatile int g_k_cpu_clock_ok;
KFrameSvc g_k_frame_svc_max[2];
/* (#37) the ARM11 cycles the frame thread's game code ran (dispatch.cpp, each slice and before each svc): a slow frame
   with as many as the others ran as much of the game's code, on a slower or busier processor */
volatile uint64_t g_k_frame_ticks;
void k_ticks_note(uint64_t ticks) { if (ticks && cur && cur->index == g_k_frame_thread) g_k_frame_ticks += ticks; }
static void frame_svc_note(const KThread *t, uint32_t num, uint64_t span, uint64_t i0, uint64_t k0, uint64_t x0) {
    extern volatile uint64_t g_gsp_frame_gx_ns; extern unsigned g_gsp_top_swaps;
    const uint64_t other = (g_k_frame_idle_ns - i0) + (g_k_frame_token_ns - k0) + (g_gsp_frame_gx_ns - x0);
    const uint64_t ns = span > other ? span - other : 0;
    g_k_frame_svc_ns += ns;
    const unsigned f = g_gsp_top_swaps; KFrameSvc *m = &g_k_frame_svc_max[f & 1];
    if (m->frame != f) { m->ns = 0; m->frame = f; }
    if (ns > m->ns) { m->num = num; m->cmd = t->svc_cmd; m->lr = t->svc_lr; m->ipc = t->svc_ipc; m->ns = ns; }
}
static volatile int power_saving;
void k_set_power_saving(int on) { power_saving = on != 0; }
int k_power_saving(void) { return power_saving; }
void k_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    uint64_t end = now_ns() + (uint64_t)ns;
#ifdef _WIN32
    static __thread HANDLE timer; static __thread int tried;
    if (!tried) { tried = 1; timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS); }
    const int64_t loop = power_saving && timer ? 0 : 1000000;   /* without the high-resolution timer (before Windows 10 1803) Sleep is too coarse */
    if (ns > loop + 500000) {
        int64_t bulk = ns - loop;
        LARGE_INTEGER due; due.QuadPart = -(bulk / 100);
        if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
        else Sleep((DWORD)(bulk / 1000000));
    }
    while (now_ns() < end) SwitchToThread();
#else
    struct timespec ts = { (time_t)(ns / 1000000000), (long)(ns % 1000000000) };
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
    (void)end;
#endif
}

int k_cpu_threads(void) {
#ifdef _WIN32
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (int)n : 1;
#elif defined(__SWITCH__)
    return 3;   /* an application's cores (the fourth is the system's) */
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}

/* Below the game's threads (its guest threads, the GX worker, the VBlank loop, the DSP clock): work no frame waits for, such
   as shader and pipeline compiles (draws use the generic ones meanwhile), texture pack decodes (the game's texture shows
   meanwhile) and cache saves. On a processor with threads to spare this changes nothing; on one with few, the game's
   threads run first. */
void k_background_thread(void) {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 5);   /* a thread's own nice value on Linux */
#endif
}
/* The game's own threads (its guest threads, the GX worker and the decoders it waits for, the timers, the DSP clock), on
   a Mac: user-interactive, as the main thread (the VBlank loop) already is. Left at the default QoS (priority 31, every
   other program's), a busy Mac took their processor time and frames waited for them: on an M3 Max at 6x/120 FPS with 14
   busy threads of another program's (2026-11-18), 95 FPS on average with frames of 33-42 ms; user-interactive, 119 with
   none over 22 ms. Elsewhere unchanged. */
void k_game_thread(void) {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__ANDROID__)
    { extern void msr_android_perf_thread(void); msr_android_perf_thread(); }   /* its performance hints (#37, android.c) */
    /* (#37, 2.5.3) and Android's priority for urgent display work, above the app's other threads and other apps' ordinary
       ones (nice -8; Android lets an app raise its own threads so): in 2.5.2's log the late frames' thread was off the
       processor ~12 ms while it had work. Only one guest thread runs at a time; the GX thread is among these too. */
    {
        static int told;
        const int r = setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -8);
        if (!__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "native: the game's threads at Android's urgent display priority (nice -8)%s\n",
                    r == 0 ? "" : ": not allowed, left at 0");
    }
#endif
}

/* ---- svc ---- */
static uint32_t get_tick_lo, get_tick_hi;
static void svc_body(CPU *c, uint32_t num, uint32_t pc);

void rt_svc(CPU *c, uint32_t num, uint32_t pc) {
    KThread *t = cur;
    if (t) { t->svc_num = num; t->svc_lr = c->r[14]; memcpy(t->svc_r, c->r, sizeof t->svc_r);
             t->svc_cmd = num == 0x32 ? rd32(c->tls + TLS_CMDBUF) : 0;
             if (num == 0x32) { KObject *o = k_obj(c->r[0]); t->svc_ipc = o && o->svc ? o->svc->name : NULL; }
             t->in_svc = 1; }
    k_ev(1, num, c->r[14]);
    const int frame = t && t->index == g_k_frame_thread;
    uint64_t s0 = 0, i0 = 0, k0 = 0, x0 = 0;
    if (frame) { extern volatile uint64_t g_gsp_frame_gx_ns; s0 = now_ns(); i0 = g_k_frame_idle_ns; k0 = g_k_frame_token_ns; x0 = g_gsp_frame_gx_ns; }
    svc_body(c, num, pc);
    if (frame && t->index == g_k_frame_thread) frame_svc_note(t, num, now_ns() - s0, i0, k0, x0);
    if (t) t->in_svc = 0;
    k_ev(2, num, 0);
    sched_point(cur);
    k_ev(3, num, 0);
}

/* printed by main.c when the game stops presenting frames: each guest thread, the svc it is blocked in and the state
   of the objects it waits on (racy reads, diagnostics only) */
void k_hang_report(void) {
    static const char *tn[] = { "none", "event", "semaphore", "mutex", "arbiter", "thread", "session", "shmem", "process", "reslimit", "timer" };
    fprintf(stderr, "hang: guest threads\n");
    for (int i = 0; i < MAX_THREADS; i++) {
        KThread *t = threads[i];
        if (!t) continue;
        fprintf(stderr, "hang:  k%d prio %d%s%s%s", t->index, t->prio, t->beside ? " (beside the game's threads)" : "", t->ready ? " ready" : "",
                t->finished ? " finished" : "");
        uint32_t hs[8]; int n = 0;
        if (!t->in_svc) fprintf(stderr, " running guest code (or between svcs) pc %08x lr %08x", t->cpu.r[15], t->cpu.r[14]);
        else {
            fprintf(stderr, " in svc %02x lr %08x r0-r5 %08x %08x %08x %08x %08x %08x", t->svc_num, t->svc_lr,
                    t->svc_r[0], t->svc_r[1], t->svc_r[2], t->svc_r[3], t->svc_r[4], t->svc_r[5]);
            if (t->svc_num == 0x24) hs[n++] = t->svc_r[0];
            if (t->svc_num == 0x25) for (int k = 0; k < (int)t->svc_r[2] && k < 8; k++) hs[n++] = rd32(t->svc_r[1] + 4u * (uint32_t)k);
            if (t->svc_num == 0x32) { KObject *o = k_obj(t->svc_r[0]); fprintf(stderr, " ipc %s cmd %08x", o && o->svc ? o->svc->name : "?", t->svc_cmd); }
            if (t->svc_num == 0x22) fprintf(stderr, " arbiter *addr=%d", (int32_t)rd32(t->svc_r[1]));
            for (int k = 0; k < n; k++) { KObject *o = k_obj(hs[k]);
                if (!o) { fprintf(stderr, " [%x bad]", hs[k]); continue; }
                fprintf(stderr, " [%x %s sig %d count %d%s]", hs[k], o->type < 11 ? tn[o->type] : "?", o->signaled, o->count,
                        o->type == KO_MUTEX && o->owner ? (o->owner->index == 0 ? " owner k0" : " owned") : ""); }
        }
        {   /* the game's code addresses on its stack (return addresses, mostly): who waits, and for what */
            extern uint32_t g_text_lo, g_text_hi;
            const uint32_t sp = t->cpu.r[13]; int shown = 0;
            for (uint32_t a = sp; a < sp + 0x200 && shown < 10 && g_text_hi > g_text_lo; a += 4) {
                if (k_region_state(a) == 0) break;
                const uint32_t w = rd32(a);
                if (w >= g_text_lo && w < g_text_hi && (w & 3) == 0) { fprintf(stderr, "%s%08x", shown ? " " : " stack:", w); shown++; }
            }
        }
        fputc('\n', stderr);
    }
}

/* main.c's long-frame lines, sampled while a frame takes long: what a guest thread is doing (racy reads, diagnostics
   only). The frame thread's work in the load line includes its waits for the run token and outside the kernel, so these
   name the thread that holds the token too. */
static int thread_where(const KThread *t, char *out, size_t n) {
    const char *o = t->outside;
    if (o) return snprintf(out, n, "%s", o);
    if (t->ready) return snprintf(out, n, "waiting for its turn to run");
    if (!t->in_svc) return snprintf(out, n, "running the game's code");
    switch (t->svc_num) {
    case 0x0A: return snprintf(out, n, "%s", t->svc_lr == g_k_limiter_lr ? "asleep in its frame limit" : "asleep (svcSleepThread)");
    case 0x22: return snprintf(out, n, "waiting on an address arbiter");
    case 0x24: case 0x25: return snprintf(out, n, "waiting (svcWaitSynchronization: the VBlank, the GPU or another thread)");
    case 0x32: return snprintf(out, n, "in a request to %s (command %08x)", t->svc_ipc ? t->svc_ipc : "a service", t->svc_cmd);
    default: return snprintf(out, n, "in svc %02x", t->svc_num);
    }
}
void k_frame_where(char *out, size_t n) {
    const int fi = g_k_frame_thread;
    const KThread *t = fi >= 0 && fi < MAX_THREADS ? threads[fi] : NULL;
    if (!t) { snprintf(out, n, "not identified yet (the game has not reached its frame limit)"); return; }
    if (freeze_req) { snprintf(out, n, "stopped for a save state"); return; }
    const int k = thread_where(t, out, n);
    const KThread *r = running;
    if (t->ready && !t->outside && r && r != t && k > 0 && (size_t)k < n) {
        char w[112]; thread_where(r, w, sizeof w);
        snprintf(out + k, n - (size_t)k, " (thread k%d, priority %d, runs: %s)", r->index, r->prio, w);
    }
}

static void svc_body(CPU *c, uint32_t num, uint32_t pc) {
    KThread *t = cur;
    switch (num) {
    case 0x01: { /* ControlMemory: r0 op, r1 addr0, r2 addr1, r3 size, r4 perm -> r1 addr */
        uint32_t op = c->r[0], a0 = c->r[1], size = c->r[3];
        uint32_t base = op & 0xff, out = a0;
        k_lock();
        if (base == 3) {               /* ALLOC */
            if (op & 0x10000) { out = linear_next; linear_next += (size + 0xfff) & ~0xfffu; k_add_region(out, size, 3, 7); }
            else if (!a0) { out = heap_next; heap_next += (size + 0xfff) & ~0xfffu; k_add_region(out, size, 3, 5); }
            else { if (a0 + size > heap_next) heap_next = a0 + size; k_add_region(a0, size, 3, 5); }
        } else if (base == 1) {        /* FREE: memory stays mapped; zero it so reuse looks fresh */
            if (a0 && size) memset(g_mem + a0, 0, size);
        }
        pthread_mutex_unlock(&K);
        k_trace("ControlMemory op=%x addr0=%08x size=%x -> %08x", op, a0, size, out);
        c->r[0] = RES_OK; c->r[1] = out; return;
    }
    case 0x02: { /* QueryMemory: r2 addr -> r1 base, r2 size, r3 perm, r4 state, r5 page flags */
        uint32_t base, size, perm, state;
        k_lock(); query_memory(c->r[2], &base, &size, &perm, &state); pthread_mutex_unlock(&K);
        k_trace("QueryMemory %08x -> %08x+%x perm %x state %x", c->r[2], base, size, perm, state);
        c->r[0] = RES_OK; c->r[1] = base; c->r[2] = size; c->r[3] = perm; c->r[4] = state; c->r[5] = 0; return;
    }
    case 0x03: k_trace("ExitProcess"); exit(0);
    case 0x08: { /* CreateThread: r0 prio, r1 entry, r2 arg, r3 stacktop, r4 cpu -> r1 handle */
        /* code without recompiled code (a game mod's) runs on the fallback interpreter (dispatch.cpp) */
        const int added = !rt_has_code(c->r[1]), beside = added && (int)c->r[4] == 1;
        if (added) fprintf(stderr, "kernel: thread at %08x: no recompiled code there, interpreted%s\n", c->r[1],
                           beside ? "; beside the game's threads (it asked for the 3DS's other core)" : "");
        k_lock(); KThread *nt = new_thread(); pthread_mutex_unlock(&K);
        nt->prio = (int)c->r[0]; nt->beside = beside;
        rt_cpu_init(&nt->cpu, c->r[1]);
        nt->cpu.tls = VA_TLS + 0x200u * (uint32_t)nt->index;
        nt->cpu.r[0] = c->r[2]; nt->cpu.r[13] = c->r[3]; nt->cpu.r[14] = EXIT_MAGIC;
        ThreadStart *s = malloc(sizeof *s); s->t = nt;
        pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, GUEST_HOST_STACK);
        pthread_create(&th, &at, thread_main, s); pthread_detach(th);
        k_trace("CreateThread entry=%08x prio=%d cpu=%d lr=%08x -> %x", c->r[1], (int)c->r[0], (int)c->r[4], c->r[14], nt->handle);
        c->r[0] = RES_OK; c->r[1] = nt->handle; return;
    }
    case 0x09: k_trace("ExitThread"); thread_finish(t); pthread_exit(NULL);
    case 0x0A: { /* SleepThread(r0:r1 ns) */
        int64_t ns = (int64_t)(((uint64_t)c->r[1] << 32) | c->r[0]);
        static int sleep_trace = -1; if (sleep_trace < 0) sleep_trace = getenv("PWR_TRACE_SLEEP") != NULL;
        if (sleep_trace) fprintf(stderr, "sleep: [k%d] t=%.4f ns=%lld lr=%08x\n", t ? t->index : -1, k_ticks() / 268111856.0, (long long)ns, c->r[14]);
        const int limiter = t && g_k_limiter_lr && c->r[14] == g_k_limiter_lr;
        if (limiter) { g_k_frame_thread = t->index; frame_tid_note(); }   /* the load line's frame thread */
        const int frame = t && t->index == g_k_frame_thread;
        if (frame) g_k_frame_cpu_ns = thread_cpu_ns();
        const uint64_t s0 = now_ns();
        k_lock(); give_token(t); pthread_mutex_unlock(&K);   /* sleep(0) = yield; sched_point re-takes it */
        const int was = frame ? k_frame_at_set(limiter ? K_AT_LIMITER : K_AT_WAIT) : 0;
        if (ns <= 0) sched_yield();
        while (ns > 0 && !(t && t->abandon)) { int64_t piece = ns > 20000000 ? 20000000 : ns; k_sleep_ns(piece); ns -= piece; }   /* a load ends it */
        if (frame) { g_k_frame_idle_ns += now_ns() - s0; g_k_frame_at = was; }
        return;
    }
    case 0x0B: { /* GetThreadPriority: r1 handle -> r1 */
        KObject *o = k_obj(c->r[1]);
        c->r[0] = o && o->thread ? RES_OK : RES_BAD_HANDLE; c->r[1] = o && o->thread ? (uint32_t)o->thread->prio : 0; return;
    }
    case 0x0C: { /* SetThreadPriority: r0 handle, r1 prio */
        k_lock(); KObject *o = k_obj(c->r[0]);
        if (o && o->thread) o->thread->prio = (int)c->r[1];
        wake_ready(); pthread_mutex_unlock(&K);
        c->r[0] = o && o->thread ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x0D: case 0x0F: c->r[0] = RES_OK; c->r[1] = 0; return;   /* GetThreadAffinityMask / GetThreadIdealProcessor */
    case 0x0E: case 0x10: c->r[0] = RES_OK; return;                /* SetThreadAffinityMask / SetThreadIdealProcessor */
    case 0x11: c->r[0] = 0; return;                                /* GetCurrentProcessorNumber: the app core */
    case 0x13: { KObject *o = k_alloc(KO_MUTEX); k_lock(); if (c->r[1]) { o->owner = t; o->lock_count = 1; } c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x14: { /* ReleaseMutex */
        k_lock(); KObject *o = k_obj(c->r[0]);
        if (o && o->type == KO_MUTEX && o->owner == t && --o->lock_count == 0) { o->owner = NULL; wake_obj(o); }
        pthread_mutex_unlock(&K); c->r[0] = o ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x15: { KObject *o = k_alloc(KO_SEMAPHORE); o->count = (int32_t)c->r[1]; o->max = (int32_t)c->r[2];
        k_lock(); c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x16: { /* ReleaseSemaphore: r1 handle, r2 release -> r1 previous count */
        k_lock(); KObject *o = k_obj(c->r[1]); uint32_t prev = 0;
        if (o && o->type == KO_SEMAPHORE) { prev = (uint32_t)o->count; o->count += (int32_t)c->r[2]; if (o->count > o->max) o->count = o->max; wake_obj(o); }
        pthread_mutex_unlock(&K); c->r[0] = o ? RES_OK : RES_BAD_HANDLE; c->r[1] = prev; return;
    }
    case 0x17: { KObject *o = k_alloc(KO_EVENT); o->reset_type = (int)c->r[1];
        k_lock(); c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x18: case 0x19: { /* SignalEvent / ClearEvent */
        k_lock(); KObject *o = k_obj(c->r[0]);
        if (o) o->signaled = num == 0x18;
        if (o && num == 0x18) wake_obj(o);
        pthread_mutex_unlock(&K); c->r[0] = o ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x1A: { /* CreateTimer: r1 reset type -> r1 handle */
        KObject *o = k_alloc(KO_TIMER); o->reset_type = (int)c->r[1];
        k_lock();
        Timer *tm = timer_for(NULL);
        if (tm) { tm->o = o; tm->armed = 0; }
        if (!timer_thread) pthread_create(&timer_thread, NULL, timer_main, NULL);
        c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K);
        c->r[0] = tm ? RES_OK : 0xD8609013u; return;
    }
    case 0x1B: { /* SetTimer: r0 handle, initial ns r2:r3, interval ns r1:r4 */
        int64_t initial = (int64_t)(((uint64_t)c->r[3] << 32) | c->r[2]), interval = (int64_t)(((uint64_t)c->r[4] << 32) | c->r[1]);
        k_lock(); KObject *o = k_obj(c->r[0]); Timer *tm = o ? timer_for(o) : NULL;
        if (tm) { tm->due = now_ns() + (uint64_t)(initial > 0 ? initial : 0); tm->interval = interval > 0 ? (uint64_t)interval : 0; tm->armed = 1; o->signaled = 0; pthread_cond_signal(&TC); }
        pthread_mutex_unlock(&K);
        c->r[0] = tm ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x1C: case 0x1D: { /* CancelTimer / ClearTimer: r0 handle */
        k_lock(); KObject *o = k_obj(c->r[0]); Timer *tm = o ? timer_for(o) : NULL;
        if (tm && num == 0x1C) tm->armed = 0;
        if (o && num == 0x1D) o->signaled = 0;
        pthread_mutex_unlock(&K);
        c->r[0] = o ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x1E: { /* CreateMemoryBlock: r0 other perm, r1 addr, r2 size, r3 my perm -> r1 handle */
        KObject *o = k_alloc(KO_SHMEM); o->addr = c->r[1]; o->size = c->r[2];
        k_lock();
        if (!o->addr) { o->addr = 0x10000000u + 0x01000000u; }   /* not expected from an app; keep it out of the way */
        c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K);
        k_trace("CreateMemoryBlock addr=%08x size=%x -> %x", o->addr, o->size, c->r[1]);
        c->r[0] = RES_OK; return;
    }
    case 0x1F: { /* MapMemoryBlock: r0 handle, r1 addr, r2 myperm, r3 otherperm */
        k_lock(); KObject *o = k_obj(c->r[0]);
        if (o && o->type == KO_SHMEM) {
            if (c->r[1] && c->r[1] != o->addr) { memcpy(g_mem + c->r[1], g_mem + o->addr, o->size); o->addr = c->r[1]; }
        }
        pthread_mutex_unlock(&K);
        k_trace("MapMemoryBlock h=%x addr=%08x", c->r[0], c->r[1]);
        c->r[0] = o ? RES_OK : RES_BAD_HANDLE; return;
    }
    case 0x20: c->r[0] = RES_OK; return;   /* UnmapMemoryBlock */
    case 0x21: { KObject *o = k_alloc(KO_ARBITER); k_lock(); c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x22: { /* ArbitrateAddress: r0 handle, r1 addr, r2 type, r3 value, r4:r5 ns */
        uint32_t addr = c->r[1], type = c->r[2]; int32_t val = (int32_t)c->r[3];
        int64_t ns = (int64_t)(((uint64_t)c->r[5] << 32) | c->r[4]);
        static uint32_t arb_watch = 1; if (arb_watch == 1) { const char *e = getenv("PWR_TRACE_ARB"); arb_watch = e ? (uint32_t)strtoul(e, NULL, 16) : 0; }
        if (arb_watch && addr == arb_watch) fprintf(stderr, "arb: [k%d] type=%u value=%d *addr=%d count/ns=%lld lr=%08x\n", t ? t->index : -1, type, val, (int32_t)rd32(addr), (long long)ns, c->r[14]);
        static int ntrace; if (ntrace < 20) { ntrace++; k_trace("ArbitrateAddress h=%x addr=%08x type=%u value=%d *addr=%d lr=%08x", c->r[0], addr, type, val, (int32_t)rd32(addr), c->r[14]); }
        k_lock();
        uint32_t res = RES_OK;
        if (type == 0) {            /* signal: wake up to val waiters (val < 0: all) */
            int woken = 0;
            for (int i = 0; i < MAX_ARB && (val < 0 || woken < val); i++)
                if (arb_waiters[i] && arb_waiters[i]->addr == addr && !arb_waiters[i]->wake) {
                    arb_waiters[i]->wake = 1; woken++;
                    if (arb_waiters[i]->t) wake_index(arb_waiters[i]->t->index);
                }
        } else {
            int32_t cur_v = (int32_t)rd32(addr);
            if (cur_v < val) {
                if (type == 2 || type == 4) wr32(addr, (uint32_t)(cur_v - 1));
                ArbWaiter w = { addr, 0, t }; int slot = -1;
                for (int i = 0; i < MAX_ARB; i++) if (!arb_waiters[i]) { arb_waiters[i] = &w; slot = i; break; }
                if (slot < 0) { fprintf(stderr, "kernel: arbiter waiter table full\n"); abort(); }
                if (t) t->arb = &w;
                uint64_t dl = (type >= 3) ? deadline_from(ns) : UINT64_MAX;
                static int arb_trace = -1; if (arb_trace < 0) arb_trace = getenv("PWR_TRACE_SLEEP") != NULL;
                double t0 = arb_trace ? k_ticks() / 268111856.0 : 0;
                while (!w.wake) if (!kwait_until(dl)) { res = RES_TIMEOUT; break; }
                arb_waiters[slot] = NULL;
                if (t) t->arb = NULL;
                if (arb_trace) fprintf(stderr, "arbw: [k%d] t=%.4f waited=%.4f addr=%08x type=%u lr=%08x\n", t ? t->index : -1, t0, k_ticks() / 268111856.0 - t0, addr, type, c->r[14]);
            }
        }
        pthread_mutex_unlock(&K);
        c->r[0] = res; return;
    }
    case 0x23: { k_lock(); uint32_t h = c->r[0];
        if (h > 0x1000u && h < 0x1000u + MAX_HANDLES) handles[h - 0x1000u] = NULL;
        pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x24: { /* WaitSynchronization1: r0 handle, r2:r3 ns */
        int32_t idx; uint32_t h = c->r[0]; int64_t ns = (int64_t)(((uint64_t)c->r[3] << 32) | c->r[2]);
        static int wait_trace = -1; if (wait_trace < 0) wait_trace = getenv("PWR_TRACE_SLEEP") != NULL;
        double t0 = wait_trace ? k_ticks() / 268111856.0 : 0;
        k_lock(); c->r[0] = wait_n(t, &h, 1, 0, ns, &idx); pthread_mutex_unlock(&K);
        if (wait_trace) fprintf(stderr, "wait1: [k%d] t=%.4f waited=%.4f h=%x ns=%lld lr=%08x\n", t ? t->index : -1, t0, k_ticks() / 268111856.0 - t0, h, (long long)ns, c->r[14]);
        return;
    }
    case 0x25: { /* WaitSynchronizationN: r1 handles, r2 count, r3 waitAll, r0:r4 ns -> r1 index */
        int32_t idx; uint32_t hs[64]; int n = (int)c->r[2]; if (n > 64) n = 64;
        for (int i = 0; i < n; i++) hs[i] = rd32(c->r[1] + 4u * (uint32_t)i);
        int64_t ns = (int64_t)(((uint64_t)c->r[4] << 32) | c->r[0]);
        k_trace("WaitSynchronizationN n=%d all=%u h0=%x h1=%x ns=%lld lr=%08x", n, c->r[3], n > 0 ? hs[0] : 0, n > 1 ? hs[1] : 0, (long long)ns, c->r[14]);
        k_lock(); uint32_t r = wait_n(t, hs, n, (int)c->r[3], ns, &idx); pthread_mutex_unlock(&K);
        c->r[0] = r; c->r[1] = (uint32_t)idx; return;
    }
    case 0x27: { k_lock(); KObject *o = k_obj(c->r[1]); if (o) o->refs++; c->r[1] = o ? k_new_handle(o) : 0; pthread_mutex_unlock(&K); c->r[0] = o ? RES_OK : RES_BAD_HANDLE; return; }
    case 0x28: { uint64_t ns = now_ns();
        static _Atomic uint32_t timer_return;   /* (the release's: release.h; looked up at the first reading) */
        if (!timer_return) timer_return = msr_addr(FrameTimerReturn);
        if (c->r[14] == timer_return) ns = frame_stamp_ns(c, ns);   /* the game's frame timer: its frame's VBlank (#73) */
        const uint64_t ticks = (uint64_t)((__uint128_t)ns * TICKS_PER_SEC / 1000000000ull);
        c->r[0] = (uint32_t)ticks; c->r[1] = (uint32_t)(ticks >> 32); (void)get_tick_lo; (void)get_tick_hi; return; }
    case 0x2D: { /* ConnectToPort: r1 name -> r1 session */
        const char *name = (const char *)(g_mem + c->r[1]);
        k_lock(); uint32_t h = k_session_for(name); pthread_mutex_unlock(&K);
        k_trace("ConnectToPort(\"%s\") -> %x", name, h);
        c->r[0] = h ? RES_OK : 0xD88007FAu; c->r[1] = h; return;
    }
    case 0x32: { /* SendSyncRequest(r0 session) */
        KObject *o = k_obj(c->r[0]);
        if (!o || o->type != KO_SESSION) { fprintf(stderr, "kernel: SendSyncRequest on bad handle %x at %08x\n", c->r[0], pc); c->r[0] = RES_BAD_HANDLE; return; }
        uint32_t *cmd = (uint32_t *)(g_mem + c->tls + TLS_CMDBUF);
        k_trace("ipc %s cmd=%08x", o->svc->name, cmd[0]);
        o->svc->handle(t, cmd, o);
        c->r[0] = RES_OK; return;
    }
    case 0x35: c->r[0] = RES_OK; c->r[1] = 0x28; return;            /* GetProcessId */
    case 0x33: {   /* OpenProcess(r1 process id): this process (a game mod's loader, Randovania's, opens itself) */
        static uint32_t self;
        k_lock(); if (!self) self = k_new_handle(k_alloc(KO_PROCESS)); pthread_mutex_unlock(&K);
        c->r[0] = RES_OK; c->r[1] = self; return;
    }
    case 0x70:     /* ControlProcessMemory(process, addr0, addr1, size, type, permissions): every page here is readable,
                      writable and executable already, so a mod's loader making its code executable just succeeds */
        k_trace("ControlProcessMemory %08x %08x size %x type %u perm %u", c->r[1], c->r[2], c->r[3], c->r[0], c->r[4]);
        c->r[0] = RES_OK; return;
    case 0x37: { KObject *o = k_obj(c->r[1]); c->r[0] = RES_OK; c->r[1] = o && o->thread ? 0x100u + (uint32_t)o->thread->index : 0; return; }
    case 0x38: { KObject *o = k_alloc(KO_RESLIMIT); k_lock(); c->r[1] = k_new_handle(o); pthread_mutex_unlock(&K); c->r[0] = RES_OK; return; }
    case 0x3A: { /* GetResourceLimitCurrentValues: r0 values(s64*), r1 handle, r2 names, r3 count */
        for (uint32_t i = 0; i < c->r[3]; i++) {
            uint32_t name = rd32(c->r[2] + 4 * i); uint64_t v = 0;
            if (name == 1) v = heap_next - VA_HEAP + (linear_next - VA_LINEAR);   /* commit */
            wr32(c->r[0] + 8 * i, (uint32_t)v); wr32(c->r[0] + 8 * i + 4, (uint32_t)(v >> 32));
        }
        c->r[0] = RES_OK; return;
    }
    case 0x29: c->r[0] = RES_OK; c->r[1] = 0; c->r[2] = 0; return;   /* GetHandleInfo */
    case 0x2A: { /* GetSystemInfo: r1 type, r2 param -> r1:r2 */
        uint64_t v = 0;
        if (c->r[1] == 0 && c->r[2] == 1) v = heap_next - VA_HEAP + (linear_next - VA_LINEAR);   /* used application memory */
        c->r[0] = RES_OK; c->r[1] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32); return;
    }
    case 0x2B: { /* GetProcessInfo: r1 process, r2 type -> r1:r2 */
        uint64_t v = 0;
        if (c->r[2] == 0 || c->r[2] == 2) v = heap_next - VA_HEAP + (linear_next - VA_LINEAR);
        if (c->r[2] == 20) v = 0x20000000u - VA_LINEAR;   /* added to a linear heap address gives its physical address */
        k_trace("GetProcessInfo type %u -> %llx", c->r[2], (unsigned long long)v);
        c->r[0] = RES_OK; c->r[1] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32); return;
    }
    case 0x2C: c->r[0] = RES_OK; c->r[1] = 0; return;               /* GetThreadInfo */
    case 0x3C: fprintf(stderr, "kernel: svcBreak(%u) at %08x\n", c->r[0], pc); abort();
    case 0x3D: { /* OutputDebugString: r0 text, r1 length */
        uint32_t n = c->r[1] > 1024 ? 1024 : c->r[1];
        fprintf(stderr, "game: %.*s\n", (int)n, (const char *)(g_mem + c->r[0]));
        c->r[0] = RES_OK; return;
    }
    default:
        fprintf(stderr, "kernel: unimplemented svc 0x%02x at %08x\n", num, pc); abort();
    }
}

uint32_t k_session_for(const char *name) {
    const Service *s = svc_find(name);
    if (!s) return 0;
    KObject *o = k_alloc(KO_SESSION); o->svc = s;
    return k_new_handle(o);
}

static void init_config_pages(void) {
    /* kernel config page: values for an old-3DS retail unit, application memory type 0 (64 MiB) */
    wr8(VA_CONFIG + 0x02, 0x22);              /* KERNEL_VERSIONREVISION/minor (kernel 2.34) */
    wr8(VA_CONFIG + 0x03, 0x02);              /* KERNEL_VERSIONMAJOR */
    wr32(VA_CONFIG + 0x04, 2);                /* UPDATEFLAG */
    wr32(VA_CONFIG + 0x08, 0x00040130);       /* NS_TID low */
    wr32(VA_CONFIG + 0x10, 0x0000002B);       /* SYSCOREVER */
    wr8(VA_CONFIG + 0x14, 1);                 /* ENVINFO: retail */
    wr8(VA_CONFIG + 0x16, 1);                 /* UNITINFO */
    wr32(VA_CONFIG + 0x30, 0);                /* APPMEMTYPE */
    wr32(VA_CONFIG + 0x40, 0x04000000);       /* APPMEMALLOC */
    wr32(VA_CONFIG + 0x44, 0x02C00000);       /* SYSMEMALLOC */
    wr32(VA_CONFIG + 0x48, 0x01400000);       /* BASEMEMALLOC */
    wr32(VA_SHARED + 0x04, 1);                /* RUNNING_HW: product */
}

void k_init(void) {
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < MAX_THREADS; i++) pthread_cond_init(&tcv[i], NULL);
    g_trace = getenv("PWR_TRACE") != NULL;
    init_config_pages();
}

typedef struct { uint32_t entry; volatile int done; int ret; } MainStart;
static void *main_thread(void *p) { MainStart *m = p; k_game_thread(); guest_begin(); m->ret = k_run_main(m->entry); m->done = 1; return NULL; }

/* run the guest main thread on its own host thread (recompiled code nests deeply on the host stack) */
volatile int *k_start_main(uint32_t entry) {
    static MainStart m; m.entry = entry;
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, GUEST_HOST_STACK);
    pthread_create(&th, &at, main_thread, &m); pthread_detach(th);
    return &m.done;
}

int k_run_main(uint32_t entry) {
    k_lock(); KThread *t = new_thread(); pthread_mutex_unlock(&K);
    cur = t;
    t->prio = g_main_prio;
    rt_cpu_init(&t->cpu, entry);
    t->cpu.tls = VA_TLS + 0x200u * (uint32_t)t->index;
    t->cpu.r[13] = VA_STACK_TOP; t->cpu.r[14] = EXIT_MAGIC;
    k_trace("main thread start, tls=%08x", t->cpu.tls);
    thread_body(t);
    k_trace("main thread returned r0=%08x", t->cpu.r[0]);
    return (int)t->cpu.r[0];
}

/* ---- save states (state.h) ----
 * k_freeze: no thread takes the run token any more; the running one gives it up at its next svc, loop head or function
 * return. Then each thread is parked at a scheduling point (its registers are its state), blocked in a wait or a sleep
 * (saved as that svc, issued again on load), or finished. A thread inside a nested rt_run (msr_game_hook's calls) is not
 * stopped there: freezing waits for it to come out. */
static pthread_cond_t KF = PTHREAD_COND_INITIALIZER;   /* the freezer and the loader wait on it */
static int parked_n;

static void freeze_note(void) { if (freeze_req) pthread_cond_broadcast(&KF); }

int k_freeze(int timeout_ms) {
    k_lock();
    freeze_req = 1;
    uint64_t dl = now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        int nested = 0;
        for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && !threads[i]->finished && threads[i]->nest > 1) nested = 1;
        if (!running && !nested) break;
        if (running) { running->preempt = 1; __atomic_store_n(&running->cpu.budget, 0, __ATOMIC_RELAXED); }
        if (now_ns() >= dl) { freeze_req = 0; wake_ready(); pthread_mutex_unlock(&K); return -1; }
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&KF, &K, &ts); k_held();
    }
    pthread_mutex_unlock(&K);
    return 0;
}

void k_thaw(void) {
    k_lock(); freeze_req = 0; wake_ready(); pthread_mutex_unlock(&K);
}

/* every live guest thread leaves its wait, sleep or scheduling point and parks (thread_body); 0 when all have */
int k_abandon_all(int timeout_ms) {
    k_lock();
    int alive = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        KThread *t = threads[i];
        if (!t || t->finished) continue;
        alive++; t->abandon = 1;
        pthread_cond_signal(&tcv[i]);
    }
    uint64_t dl = now_ns() + (uint64_t)timeout_ms * 1000000ull;
    while (parked_n < alive) {
        if (now_ns() >= dl) { fprintf(stderr, "state: %d of %d threads stopped\n", parked_n, alive); pthread_mutex_unlock(&K); return -1; }
        for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->abandon && !threads[i]->parked) pthread_cond_signal(&tcv[i]);
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&KF, &K, &ts); k_held();
    }
    pthread_mutex_unlock(&K);
    return 0;
}

/* objects by number: while saving, the ones met so far; while loading, the ones made */
static KObject **ks_objs; static uint32_t ks_n, ks_cap;
uint32_t ks_id(KObject *o) {
    if (!o) return 0;
    for (uint32_t i = 0; i < ks_n; i++) if (ks_objs[i] == o) return i + 1;
    if (ks_n == ks_cap) { ks_cap = ks_cap ? ks_cap * 2 : 512; ks_objs = realloc(ks_objs, ks_cap * sizeof *ks_objs); }
    ks_objs[ks_n++] = o;
    return ks_n;
}
KObject *ks_obj(uint32_t id) { return id && id <= ks_n ? ks_objs[id - 1] : NULL; }

const char *k_session_name(KObject *o) { return o && o->svc ? o->svc->name : ""; }
const Service *fs_service_find(const char *name);   /* fs.c: its file and directory sessions */

typedef struct {   /* a thread in the state */
    int32_t index; uint32_t handle, obj, finished, prio, resume_svc;
    uint32_t r[16], n, z, cf, v, q, ge, cpsr_rest, thumb, s[32], fpscr, tls, tls_rw, excl_valid, excl_addr; uint64_t excl_value;
} ThreadRec;

static void cpu_to_rec(const CPU *c, ThreadRec *t) {
    memcpy(t->r, c->r, sizeof t->r); t->n = c->n; t->z = c->z; t->cf = c->cf; t->v = c->v; t->q = c->q; t->ge = c->ge;
    t->cpsr_rest = c->cpsr_rest; t->thumb = c->thumb; memcpy(t->s, c->s, sizeof t->s); t->fpscr = c->fpscr; t->tls = c->tls;
    t->tls_rw = c->tls_rw; t->excl_valid = 0; t->excl_addr = 0; t->excl_value = 0;
}
static void rec_to_cpu(const ThreadRec *t, CPU *c) {
    rt_cpu_init(c, (t->r[15] & ~1u) | t->thumb);   /* the dispatcher's page table and memory callbacks */
    memcpy(c->r, t->r, sizeof c->r); c->n = t->n; c->z = t->z; c->cf = t->cf; c->v = t->v; c->q = t->q; c->ge = t->ge;
    c->cpsr_rest = t->cpsr_rest; c->thumb = t->thumb; memcpy(c->s, t->s, sizeof c->s); c->fpscr = t->fpscr; c->tls = t->tls; c->tls_rw = t->tls_rw;
}

int k_state_mem_fixups(uint32_t *addr, int max) {
    int n = 0;
    for (int i = 0; i < MAX_THREADS && n < max; i++) {
        KThread *t = threads[i];
        if (!t || t->finished || !t->in_svc || t->svc_num != 0x22 || !t->arb) continue;
        ArbWaiter *w = t->arb;
        if (!w->wake && (t->svc_r[2] == 2 || t->svc_r[2] == 4)) addr[n++] = t->svc_r[1];   /* issued again, it decrements again */
    }
    return n;
}

void k_state_save(SBuf *b) {
    k_lock();
    ks_n = 0;
    uint64_t now = now_ns(); SB(b, now);
    sb_u32(b, heap_next); sb_u32(b, linear_next); sb_u32(b, (uint32_t)g_main_prio);
    sb_u32(b, (uint32_t)nregions); sb_put(b, regions, sizeof *regions * (size_t)nregions);
    uint32_t nh = 0; for (int i = 0; i < MAX_HANDLES; i++) nh += handles[i] != NULL;
    sb_u32(b, nh);
    for (int i = 0; i < MAX_HANDLES; i++) if (handles[i]) { sb_u32(b, (uint32_t)i); sb_u32(b, ks_id(handles[i])); }
    uint32_t nt = 0; for (int i = 0; i < MAX_THREADS; i++) nt += threads[i] != NULL;
    sb_u32(b, nt);
    for (int i = 0; i < MAX_THREADS; i++) {
        KThread *t = threads[i]; if (!t) continue;
        ThreadRec r; memset(&r, 0, sizeof r);
        r.index = t->index; r.handle = t->handle; r.obj = ks_id(t->obj); r.finished = (uint32_t)t->finished;
        r.prio = (uint32_t)t->prio | (t->beside ? 0x100u : 0u);   /* (bit 8: beside the game's threads; older states lack it) */
        cpu_to_rec(&t->cpu, &r);
        if (!t->finished && t->in_svc) {
            int woken = t->svc_num == 0x22 && t->arb && ((ArbWaiter *)t->arb)->wake;
            if (woken) { r.r[0] = RES_OK; }   /* the arbiter woke it: the svc is over */
            else { r.resume_svc = t->svc_num + 1; memcpy(r.r, t->svc_r, sizeof t->svc_r); }
        }
        SB(b, r);
    }
    uint32_t ntm = 0; for (int i = 0; i < MAX_TIMERS; i++) ntm += timers[i].o != NULL;
    sb_u32(b, ntm);
    for (int i = 0; i < MAX_TIMERS; i++) if (timers[i].o) {
        Timer *tm = &timers[i];
        sb_u32(b, ks_id(tm->o)); uint64_t rel = tm->due > now ? tm->due - now : 0; SB(b, rel); SB(b, tm->interval); sb_u32(b, (uint32_t)tm->armed);
    }
    pthread_mutex_unlock(&K);
}

typedef struct {   /* an object in the state */
    uint32_t type, refs, signaled, reset_type; int32_t count, max, owner, lock_count, thread; uint32_t addr, size;
} ObjRec;

/* the slot of the thread an object names: -1 none, -2 a finished one whose slot another thread has now (new_thread) */
static int32_t ks_slot(const KThread *t) { return !t ? -1 : threads[t->index] == t ? t->index : -2; }
void k_state_save_objects(SBuf *b) {
    k_lock();
    sb_u32(b, ks_n);
    for (uint32_t i = 0; i < ks_n; i++) {   /* fs_session_save may name no new objects: the count stays */
        KObject *o = ks_objs[i];
        ObjRec r = { (uint32_t)o->type, (uint32_t)o->refs, (uint32_t)o->signaled, (uint32_t)o->reset_type, o->count, o->max,
                     ks_slot(o->owner), o->lock_count, ks_slot(o->thread), o->addr, o->size };
        SB(b, r);
        const char *name = k_session_name(o); uint32_t len = (uint32_t)strlen(name);
        sb_u32(b, len); sb_put(b, name, len);
        SBuf extra = { 0 };
        if (o->svc_state && !fs_session_save(o, &extra)) {}
        sb_u32(b, (uint32_t)extra.n); if (extra.n) sb_put(b, extra.p, extra.n);
        free(extra.p);
    }
    pthread_mutex_unlock(&K);
}

static int32_t *ks_owner, *ks_thread;   /* loading: thread indices the objects name, set once the threads exist */
void k_state_load_objects(SRd *r) {
    uint32_t n = sr_u32(r);
    ks_n = 0;
    free(ks_owner); free(ks_thread);
    ks_owner = calloc(n + 1, sizeof *ks_owner); ks_thread = calloc(n + 1, sizeof *ks_thread);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        ObjRec rec; SR(r, rec);
        KObject *o = k_alloc((KType)rec.type);
        o->refs = (int)rec.refs; o->signaled = (int)rec.signaled; o->reset_type = (int)rec.reset_type; o->count = rec.count; o->max = rec.max;
        o->lock_count = rec.lock_count; o->addr = rec.addr; o->size = rec.size;
        ks_owner[i] = rec.owner; ks_thread[i] = rec.thread;
        char name[64] = { 0 }; uint32_t len = sr_u32(r); if (len >= sizeof name) { r->bad = 1; break; }
        sr_get(r, name, len);
        uint32_t extra = sr_u32(r);
        if (name[0]) { o->svc = svc_find(name); if (!o->svc) o->svc = fs_service_find(name); }
        if (extra) { SRd sub = { r->p + r->off, extra, 0, 0 }; fs_session_load(o, name, &sub); r->off += extra; if (r->off > r->n) r->bad = 1; }
        ks_id(o);
    }
}

static void *thread_resume_main(void *p);
int k_state_load(SRd *r) {
    k_lock();
    uint64_t saved_now; SR(r, saved_now);
    heap_next = sr_u32(r); linear_next = sr_u32(r); g_main_prio = (int)sr_u32(r);
    nregions = (int)sr_u32(r); if (nregions > MAX_REGIONS) { nregions = 0; r->bad = 1; }
    sr_get(r, regions, sizeof *regions * (size_t)nregions);
    memset(handles, 0, sizeof handles);
    uint32_t nh = sr_u32(r);
    for (uint32_t i = 0; i < nh && !r->bad; i++) { uint32_t slot = sr_u32(r), id = sr_u32(r); if (slot < MAX_HANDLES) handles[slot] = ks_obj(id); }
    /* the clock: guest time goes on from where the state left it */
    { struct timespec n; clock_gettime(CLOCK_MONOTONIC, &n);
      uint64_t nn = (uint64_t)n.tv_sec * 1000000000ull + (uint64_t)n.tv_nsec, base = nn > saved_now ? nn - saved_now : 0;
      t0.tv_sec = (time_t)(base / 1000000000ull); t0.tv_nsec = (long)(base % 1000000000ull); }
    uint32_t nt = sr_u32(r);
    ThreadRec recs[MAX_THREADS]; int have[MAX_THREADS] = { 0 };
    for (uint32_t i = 0; i < nt && !r->bad; i++) { ThreadRec rec; SR(r, rec); if (rec.index >= 0 && rec.index < MAX_THREADS) { recs[rec.index] = rec; have[rec.index] = 1; } }
    /* threads: a parked host thread takes the saved state of its index; one the state lacks (or has finished) ends; a saved
       thread without a host thread gets a new one (thread_resume_main), started by k_state_resume */
    for (int i = 0; i < MAX_THREADS; i++) {
        KThread *t = threads[i];
        if (!have[i]) {
            if (t && !t->finished) { t->dead = 1; t->abandon = 0; pthread_cond_signal(&tcv[i]); }
            threads[i] = NULL;
            continue;
        }
        const ThreadRec *rec = &recs[i];
        if (t && !t->finished && rec->finished) { t->dead = 1; t->abandon = 0; pthread_cond_signal(&tcv[i]); t = NULL; }
        if (!t || (t->finished && !rec->finished)) {   /* a new struct: an exited host thread's may still be read by nobody */
            KThread *nt2 = calloc(1, sizeof *nt2); nt2->index = i; nt2->spawn = !rec->finished; t = nt2;
        }
        threads[i] = t;
        t->handle = rec->handle; t->obj = ks_obj(rec->obj); t->finished = (int)rec->finished; t->prio = (int)(rec->prio & 0xFF);
        t->beside = (int)(rec->prio >> 8) & 1;
        t->ready = 0; t->in_svc = 0; t->preempt = 0; t->arb = NULL; t->nest = 0;
        t->resume_svc = rec->resume_svc;
        rec_to_cpu(rec, &t->cpu);
        if (t->obj) t->obj->thread = t;
        t_blocked[i] = 0; t_nwo[i] = 0; t_wo[i] = NULL;
    }
    for (uint32_t i = 0; i < ks_n; i++) {   /* the objects' threads */
        KObject *o = ks_objs[i];
        o->owner = ks_owner[i] >= 0 && ks_owner[i] < MAX_THREADS ? threads[ks_owner[i]] : NULL;
        static KThread gone = { .finished = 1 };   /* (ks_slot's -2: a wait for it is over at once) */
        if (ks_thread[i] >= 0 && ks_thread[i] < MAX_THREADS) o->thread = threads[ks_thread[i]];
        else if (ks_thread[i] == -2) o->thread = &gone;
    }
    memset(timers, 0, sizeof timers);
    uint32_t ntm = sr_u32(r);
    uint64_t now = now_ns();
    for (uint32_t i = 0; i < ntm && i < MAX_TIMERS && !r->bad; i++) {
        uint32_t id = sr_u32(r); uint64_t rel, interval; SR(r, rel); SR(r, interval); uint32_t armed = sr_u32(r);
        timers[i].o = ks_obj(id); timers[i].due = now + rel; timers[i].interval = interval; timers[i].armed = (int)armed;
    }
    if (ntm && !timer_thread) pthread_create(&timer_thread, NULL, timer_main, NULL);
    pthread_cond_signal(&TC);
    memset(arb_waiters, 0, sizeof arb_waiters);
    running = NULL;
    pthread_mutex_unlock(&K);
    return r->bad ? -1 : 0;
}

void k_state_resume(void) {
    k_lock();
    parked_n = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        KThread *t = threads[i];
        if (!t || t->finished) continue;
        if (t->spawn) {
            t->spawn = 0;
            pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, GUEST_HOST_STACK);
            pthread_create(&th, &at, thread_resume_main, t); pthread_detach(th);
        } else { t->abandon = 0; pthread_cond_signal(&tcv[i]); }
    }
    freeze_req = 0;
    wake_ready();
    pthread_mutex_unlock(&K);
}

/* thread_body: a load abandoned this thread; parked until k_state_load gives it its new state (0: ended) */
static int freeze_parked(KThread *t) {
    k_lock();
    t->parked = 1; parked_n++; pthread_cond_broadcast(&KF);
    while (t->abandon && !t->dead) { t_blocked[t->index] = 1; pthread_cond_wait(&tcv[t->index], &K); t_blocked[t->index] = 0; k_held(); }
    t->parked = 0;
    int dead = t->dead;
    pthread_mutex_unlock(&K);
    return !dead;
}
