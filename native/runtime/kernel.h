/* HLE kernel for the recompiled game: handles, sync objects, threads, memory, IPC sessions. */
#ifndef PWR_KERNEL_H
#define PWR_KERNEL_H
#include "cpu.h"
#include <stddef.h>

/* guest memory map (old-3DS application layout) */
#define VA_HEAP        0x08000000u
#define VA_STACK_TOP   0x10000000u
#define VA_LINEAR      0x14000000u
#define VA_VRAM        0x1F000000u
#define VA_DSPRAM      0x1FF00000u
#define VA_CONFIG      0x1FF80000u   /* kernel config page (read-only on hardware) */
#define VA_SHARED      0x1FF81000u   /* shared page */
#define VA_TLS         0x1FF82000u   /* 0x200 per thread */
#define TLS_CMDBUF     0x80u

#define H_CUR_THREAD   0xFFFF8000u
#define H_CUR_PROCESS  0xFFFF8001u

#define RES_OK         0u
#define RES_TIMEOUT    0x09401BFEu
#define RES_BAD_HANDLE 0xD8E007F7u

typedef enum { KO_NONE, KO_EVENT, KO_SEMAPHORE, KO_MUTEX, KO_ARBITER, KO_THREAD, KO_SESSION, KO_SHMEM, KO_PROCESS, KO_RESLIMIT, KO_TIMER } KType;

struct Service;
typedef struct KObject {
    KType type;
    int refs;
    /* event / timer */
    int signaled, reset_type;               /* 0 one-shot, 1 sticky, 2 pulse */
    /* semaphore */
    int32_t count, max;
    /* mutex */
    struct KThread *owner; int lock_count;
    /* thread */
    struct KThread *thread;
    /* session */
    const struct Service *svc; void *svc_state;
    /* shared memory */
    uint32_t addr, size;
} KObject;

typedef struct KThread {
    CPU cpu;
    int index;
    uint32_t handle;      /* handle of its KO_THREAD object */
    KObject *obj;
    int finished;
    int prio;             /* 0 = highest, as on the 3DS */
    int beside;           /* a game mod's thread on the 3DS's other core: below every game thread (kernel.c sched_prio) */
    int ready;            /* runnable and waiting for the run token */
    int in_svc; uint32_t svc_num, svc_r[6], svc_lr, svc_cmd;   /* the svc it is in (k_hang_report) */
    const char *svc_ipc;          /* SendSyncRequest's service (k_frame_where) */
    const char *volatile outside; /* waiting outside the kernel (k_wait_outside_begin): for what */
    volatile int preempt; /* a higher-priority thread became ready while this one ran guest code (k_preempt_take) */
    /* save states (state.h): abandon = a state is loading, leave rt_run and park (thread_body); dead = the state has no such
       thread, end; parked = waiting for the new state; spawn = a new host thread is needed; nest = rt_run depth (a nested
       call is never stopped in); arb = its ArbWaiter while in an arbiter wait; resume_svc = after a load, the wait to issue
       again (svc number + 1) */
    volatile int abandon; int dead, parked, spawn, nest; void *arb; uint32_t resume_svc;
} KThread;

/* (#37) the frame thread's longest svc in one game frame (its time less its waits, the run token and its own GX commands):
   kernel.c fills the one for the frame under way, gsp.c reads the one of the frame that just ended */
typedef struct KFrameSvc { uint64_t ns; uint32_t num, cmd, lr; const char *ipc; unsigned frame; } KFrameSvc;
extern KFrameSvc g_k_frame_svc_max[2];

/* (#37, 2.5.4) what the frame thread is doing (g_k_frame_at, set by that thread alone; kernel.c's sampler reads it): its
   own work, or one of the waits the missed-VBlank lines count */
enum { K_AT_WORK, K_AT_WAIT, K_AT_LIMITER, K_AT_TOKEN, K_AT_KLOCK, K_AT_GLOCK, K_AT_GX };
extern volatile int g_k_frame_at;
int  k_frame_at_set(int at);                  /* (the frame thread) returns the one before */
/* who holds a lock: a guest thread's index, or -1 less one of these (the host threads that take the kernel's lock) */
enum { K_HOST_MAIN, K_HOST_GX, K_HOST_TIMER, K_HOST_OTHER, K_HOSTS };
void k_name_host_thread(int id);              /* the calling host thread is one of those */
int  k_who(void);
void k_lock_note(int lock, int holder, uint64_t ns);   /* the frame thread waited ns for lock (0: the kernel's, 1: the GSP's) */
/* (Linux, Android) the frame thread's counters from /proc, read by another thread; each caller keeps its own files */
typedef struct KProcFiles { int tid, sched, stat; } KProcFiles;
typedef struct KFrameProc { uint64_t run_ns, delay_ns, slices, majflt; char state; int cpu; } KFrameProc;   /* cpu: the core it last ran on (-1: not known) */
int  k_frame_proc(KProcFiles *f, KFrameProc *p);      /* 0: not available */
/* gsp.c's per-frame sums (g_frame_split, main.c's missed-VBlank line), in ms unless said: 0 the frame thread's work,
   1 its waits for the run token, 2 its own GX commands and waits for the GX thread, 3 the GX commands, 4 the VBlank late,
   5 its processor time, 6 its svcs, 7 its game code (million ARM11 cycles), 8 ready for a core, 9 pages read from
   storage (count), 10 put on a core (count), 11 its waits for the kernel's lock, 12 for the GSP's lock */
#define FRAME_SPLIT 13

typedef struct Service {
    const char *name;
    void (*handle)(KThread *t, uint32_t *cmd, KObject *session);   /* cmd = host pointer to the TLS command buffer */
} Service;

void k_init(void);
void k_add_region(uint32_t base, uint32_t size, uint32_t perm, uint32_t state);   /* for svcQueryMemory */
uint32_t k_region_state(uint32_t addr);                                            /* 0: not in a region */
int k_region_list(uint32_t *base, uint32_t *size, uint32_t *state, int max);
extern int g_main_prio;                        /* from the exheader (ARM11 local caps) */
uint32_t k_new_handle(KObject *o);
KObject *k_obj(uint32_t h);
KObject *k_alloc(KType t);
KThread *k_current(void);
void k_signal(KObject *o);                    /* event signal (wakes waiters) */
uint32_t k_session_for(const char *name);     /* new session handle to a service, 0 if unknown */
int k_run_main(uint32_t entry);               /* run the main guest thread on this host thread */
volatile int *k_start_main(uint32_t entry);   /* ...or on a new host thread; returns its done flag */
void k_trace(const char *fmt, ...);
void k_hang_report(void);                     /* every guest thread and what it waits on (stderr) */
void k_frame_where(char *out, size_t n);      /* what the game's frame thread is doing now (main.c's long-frame lines) */
void k_wait_outside_begin(const char *what);  /* a guest thread waits outside the kernel: the others run meanwhile */
void k_wait_outside_end(void);
uint64_t k_ticks(void);                       /* ARM11 system ticks (268 MHz) since boot */
void k_vblank_mark(uint64_t period_ns, uint64_t late_ns);   /* main.c: a VBlank given to the game, its tick late_ns ago (the frame timer, #73) */
void k_sleep_ns(int64_t ns);                   /* sleep to within microseconds (svcSleepThread, the VBlank tick) */
void k_set_power_saving(int on);               /* k_sleep_ns waits on the timer alone, without its last-millisecond loop */
int  k_power_saving(void);
int  k_cpu_threads(void);                      /* the host's processor threads */
void k_background_thread(void);                /* lower the calling thread's priority: work no frame waits for */
void k_game_thread(void);                      /* the calling thread is one of the game's (a Mac: user-interactive) */
void k_late_line(int print, unsigned frames, const char *more);   /* main.c, after its missed-VBlank lines: the sampler's and the locks' */
extern int g_trace;

/* services.c */
const Service *svc_find(const char *name);
#endif
