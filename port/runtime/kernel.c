/* PSP kernel HLE: threads, scheduler, semaphores, event flags, mutexes,
 * callbacks, sub-interrupts (vblank), time, sysmem calls.
 *
 * Thread model (after tkdr-recomp, MIT): every guest thread has its own host
 * thread, but only the holder of the big lock - the current guest thread
 * g_cur - runs guest code. Switches happen only when a thread blocks or
 * yields, or when an HLE call wakes a higher-priority thread (checked in
 * kernel_check after every import), matching the PSP's priority scheduler,
 * which has no time slicing. Timers and vblank are derived from the clock and
 * processed by whichever host thread is current (or idling).
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "runtime.h"
#include "gpu.h"

#define MAX_UID 4096
#define VBLANK_US 16683u          /* 59.94 Hz */
#define MIN_DELAY_US 200u

/* ------------------------------------------------------------------ uids */
static struct { int type; void *obj; } uids[MAX_UID];

int kernel_create_uid(int type, void *obj) {
    for (int i = 16; i < MAX_UID; i++)
        if (!uids[i].type) { uids[i].type = type; uids[i].obj = obj; return i; }
    rt_fatal("out of kernel UIDs");
}
void *kernel_get_uid(int uid, int type) {
    if (uid <= 0 || uid >= MAX_UID || uids[uid].type != type) return NULL;
    return uids[uid].obj;
}
void kernel_free_uid(int uid) {
    if (uid > 0 && uid < MAX_UID) { uids[uid].type = 0; uids[uid].obj = NULL; }
}

/* ------------------------------------------------------------------ threads */
enum { T_DORMANT, T_READY, T_RUNNING, T_WAITING };
enum { W_NONE, W_DELAY, W_SLEEP, W_VBLANK, W_THREADEND, W_SEMA, W_EVF, W_MUTEX };

typedef struct GThread {
    int uid;
    char name[32];
    Ctx ctx;
    int state, suspended, killed, host_running;
    int prio, init_prio;
    uint64_t ready_seq, wait_seq;
    uint32_t entry, attr, stack_size, stack_top;
    int stack_uid;
    PlatCond *cond;
    jmp_buf top;
    /* wait state */
    int wait_type, wait_id;
    uint64_t deadline;            /* 0 = no timeout */
    uint32_t timeout_ptr;
    uint32_t wait_result;
    uint32_t wa, wb, wc;          /* per-type wait arguments */
    int wakeups;
    uint32_t exit_status;
    uint64_t run_us;              /* time holding the baton since the last status line */
} GThread;

#define MAX_THREADS 64
static GThread *threads[MAX_THREADS];
static uint64_t switch_us, idle_us;            /* CPU accounting for the status line */
static void charge_current(void);
static GThread *g_cur;
static uint64_t seq_counter;
static uint64_t t0_us, next_event_us;
static uint32_t last_vcount;
static int in_interrupt;
static PlatCond *idle_cond;

uint64_t kernel_time_us(void) { return plat_time_us() - t0_us; }
uint32_t kernel_vcount(void) { return (uint32_t)(kernel_time_us() / VBLANK_US); }
uint32_t kernel_current_uid(void) { return g_cur ? (uint32_t)g_cur->uid : 0; }

static void make_ready(GThread *t) {
    t->state = T_READY;
    t->ready_seq = ++seq_counter;
}

static void wake(GThread *t, uint32_t result) {
    if (t->state != T_WAITING) return;
    t->wait_result = result;
    t->wait_type = W_NONE;
    t->deadline = 0;
    make_ready(t);
}

static GThread *pick_ready(void) {
    GThread *best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        GThread *t = threads[i];
        if (!t || t->suspended) continue;
        if (t->state != T_READY && !(t == g_cur && t->state == T_RUNNING)) continue;
        if (!best || t->prio < best->prio ||
            (t->prio == best->prio && t->state == T_RUNNING) ||
            (t->prio == best->prio && best->state != T_RUNNING && t->ready_seq < best->ready_seq))
            best = t;
    }
    return best;
}

/* ------------------------------------------------------------------ interrupts */
typedef struct { uint32_t handler, arg; int enabled; } SubIntr;
static SubIntr vblank_subs[16];
static Ctx intr_ctx;
static uint32_t intr_stack_top;

typedef struct { uint32_t handler, arg, sig; } PendingGe;
static PendingGe ge_queue[64];
static int ge_head, ge_tail;

void kernel_call_guest(uint32_t fn, int nargs, const uint32_t *args) {
    GuestFn f = find_func(fn);
    if (!f) { rt_log("interrupt handler %08X not found", (unsigned)fn); return; }
    Ctx saved = intr_ctx;
    intr_ctx.r[28] = g_gp;
    intr_ctx.r[29] = in_interrupt ? saved.r[29] - 0x400 : intr_stack_top;
    intr_ctx.r[31] = 0;
    for (int i = 0; i < nargs && i < 8; i++) intr_ctx.r[4 + i] = args[i];
    in_interrupt++;
    f(&intr_ctx);
    in_interrupt--;
    if (in_interrupt) intr_ctx = saved;
}

/* Call a guest function synchronously on the current thread's own context
 * (as firmware calls user callbacks, e.g. the MPEG ringbuffer reader).
 * Caller-visible registers are restored afterwards; returns the callee's v0. */
uint32_t kernel_call_guest_on(Ctx *c, uint32_t fn, int nargs, const uint32_t *args) {
    GuestFn f = find_func(fn);
    if (!f) { rt_log("guest callback %08X not found", (unsigned)fn); return 0; }
    uint32_t saved[32], hi = c->hi, lo = c->lo;
    memcpy(saved, c->r, sizeof saved);
    for (int i = 0; i < nargs && i < 8; i++) c->r[4 + i] = args[i];
    c->r[29] = (c->r[29] - 0x80) & ~15u;
    c->r[31] = 0;
    f(c);
    uint32_t ret = c->r[2];
    memcpy(c->r, saved, sizeof saved);
    c->hi = hi; c->lo = lo;
    return ret;
}

void kernel_wake_idle(void) { plat_cond_signal(idle_cond); }

void kernel_raise_ge_interrupt(uint32_t handler, uint32_t arg, uint32_t sig) {
    int n = (ge_tail + 1) % 64;
    if (n == ge_head) return;
    ge_queue[ge_tail] = (PendingGe){ handler, arg, sig };
    ge_tail = n;
    next_event_us = 0;
}

/* timeouts, vblank, queued GE callbacks */
static void process_events(void) {
    uint64_t now = kernel_time_us();
    uint64_t next = ((now / VBLANK_US) + 1) * VBLANK_US;
    for (int i = 0; i < MAX_THREADS; i++) {
        GThread *t = threads[i];
        if (!t || t->state != T_WAITING || !t->deadline) continue;
        if (now >= t->deadline) {
            if (t->wait_type == W_DELAY) wake(t, 0);
            else {
                if (t->timeout_ptr) mem_w32(t->timeout_ptr, 0);
                wake(t, SCE_KERNEL_ERROR_WAIT_TIMEOUT);
            }
        } else if (t->deadline < next) next = t->deadline;
    }
    uint32_t vc = (uint32_t)(now / VBLANK_US);
    if (vc != last_vcount) {
        if (vc / 300 != last_vcount / 300) {        /* status line every ~5 s */
            char top[256];
            hle_top_calls(top, sizeof top);
            rt_log("status: %us, thread '%s', %llu HLE calls, %llu GE lists, %llu draw cmds | top: %s",
                   (unsigned)(now / 1000000), g_cur ? g_cur->name : "-",
                   (unsigned long long)g_hle_calls, (unsigned long long)ge_list_count(),
                   (unsigned long long)ge_draw_count(), top);
            extern uint64_t g_prof_read_us, g_prof_jpeg_us, g_prof_frames, g_prof_fb_us, g_prof_framewait_us;
            {
                char cpu[320], tt[320];
                size_t u = 0;
                charge_current();
                for (int k = 0; k < 5; k++) {        /* busiest guest threads */
                    GThread *b = NULL;
                    for (int i = 0; i < MAX_THREADS; i++)
                        if (threads[i] && threads[i]->run_us >= 1000 && (!b || threads[i]->run_us > b->run_us)) b = threads[i];
                    if (!b) break;
                    u += (size_t)snprintf(cpu + u, sizeof cpu > u ? sizeof cpu - u : 0, "%s %llu, ", b->name,
                                          (unsigned long long)(b->run_us / 1000));
                    b->run_us = 0;
                }
                for (int i = 0; i < MAX_THREADS; i++) if (threads[i]) threads[i]->run_us = 0;
                snprintf(cpu + u, sizeof cpu > u ? sizeof cpu - u : 0, "idle %llu", (unsigned long long)(idle_us / 1000));
                idle_us = 0;
                hle_top_time(tt, sizeof tt);
                rt_log("  cpu ms per 5 s: %s | slowest calls: %s", cpu, tt);
            }
            extern uint64_t g_prof_draw_us, g_prof_tex_us, g_prof_bg_us, g_prof_verts, g_prof_ge_us, g_prof_tile_us, g_prof_tdec_us, g_prof_vtx_us, g_prof_ndraws, g_prof_thash_us, g_prof_tnew_us, g_prof_tnew_n, g_prof_gpuverts, g_prof_state_us, g_prof_mtx_us, g_prof_c3d_us, g_prof_c3dcpu_us;
            extern uint32_t gpu_frame_count(void);
            static uint32_t last_frames;
            uint32_t fr = gpu_frame_count();
            rt_log("  frames drawn: %u in 5 s (%u.%u fps)", fr - last_frames, (fr - last_frames) / 5, (fr - last_frames) * 2 % 10);
            last_frames = fr;
            {   /* CPU check: a fixed loop; slower than usual means this core is shared or slowed */
                uint64_t c0 = plat_time_us();
                volatile uint32_t acc = 0;
                for (uint32_t i = 0; i < 1000000; i++) acc += i;
                (void)acc;
                rt_log("  cpu check: 1M-step loop took %llu us", (unsigned long long)(plat_time_us() - c0));
            }
            rt_log("  gpu (ms per 5 s): GE lists %llu, draws %llu (frame-begin wait %llu, textures %llu [redecode %llu, tiling %llu, hash %llu, %llu new %llu], cpu-fb upload %llu, vertex loop %llu [matrix %llu, citro3d draw %llu], state %llu, citro3d on the CPU path %llu), %llu verts (%llu on the GPU path) in %llu draws",
                   (unsigned long long)(g_prof_ge_us / 1000), (unsigned long long)(g_prof_draw_us / 1000),
                   (unsigned long long)(g_prof_framewait_us / 1000), (unsigned long long)(g_prof_tex_us / 1000),
                   (unsigned long long)(g_prof_tdec_us / 1000), (unsigned long long)(g_prof_tile_us / 1000),
                   (unsigned long long)(g_prof_thash_us / 1000), (unsigned long long)g_prof_tnew_n, (unsigned long long)(g_prof_tnew_us / 1000),
                   (unsigned long long)(g_prof_bg_us / 1000), (unsigned long long)(g_prof_vtx_us / 1000), (unsigned long long)(g_prof_mtx_us / 1000),
                   (unsigned long long)(g_prof_c3d_us / 1000), (unsigned long long)(g_prof_state_us / 1000),
                   (unsigned long long)(g_prof_c3dcpu_us / 1000), (unsigned long long)g_prof_verts, (unsigned long long)g_prof_gpuverts, (unsigned long long)g_prof_ndraws);
            {
                extern uint64_t g_prof_rc_us, g_prof_copy_us, g_prof_unif_us, g_cpu_why[10];
                rt_log("  gpu path (ms per 5 s): range check %llu, copy %llu, uniforms %llu | CPU-path verts: format %llu, 16-bit colour %llu, buffer %llu, range %llu, clear %llu, 2D %llu, sprites %llu, morph %llu, other %llu",
                       (unsigned long long)(g_prof_rc_us / 1000), (unsigned long long)(g_prof_copy_us / 1000), (unsigned long long)(g_prof_unif_us / 1000),
                       (unsigned long long)g_cpu_why[1], (unsigned long long)g_cpu_why[2], (unsigned long long)g_cpu_why[3], (unsigned long long)g_cpu_why[4],
                       (unsigned long long)g_cpu_why[5], (unsigned long long)g_cpu_why[6], (unsigned long long)g_cpu_why[7], (unsigned long long)g_cpu_why[8], (unsigned long long)g_cpu_why[9]);
                g_prof_rc_us = g_prof_copy_us = g_prof_unif_us = 0;
                for (int i = 0; i < 10; i++) g_cpu_why[i] = 0;
            }
            ge_status();
            g_prof_framewait_us = g_prof_draw_us = g_prof_tex_us = g_prof_bg_us = g_prof_verts = g_prof_ge_us = g_prof_tile_us = g_prof_tdec_us = g_prof_vtx_us = g_prof_ndraws = g_prof_thash_us = g_prof_tnew_us = g_prof_tnew_n = g_prof_gpuverts = g_prof_state_us = g_prof_mtx_us = g_prof_c3d_us = g_prof_c3dcpu_us = 0;
            if (g_prof_frames) {
                extern void mpeg_debug_aus(uint32_t *v, uint32_t *a);
                uint32_t vau, aau;
                mpeg_debug_aus(&vau, &aau);
                extern uint64_t g_prof_pf_hits, g_prof_pf_us, g_prof_pf_n, g_prof_deferred, g_prof_waited;
                rt_log("  movie: %llu frames, %llu decoded ahead, %llu shown again, %llu waited for (worker: %llu in %llu ms) (video AUs so far %u, audio AUs %u), read %llu ms, jpeg %llu ms, fb upload %llu ms (per 5 s)",
                       (unsigned long long)g_prof_frames, (unsigned long long)g_prof_pf_hits, (unsigned long long)g_prof_deferred, (unsigned long long)g_prof_waited, (unsigned long long)g_prof_pf_n,
                       (unsigned long long)(g_prof_pf_us / 1000), (unsigned)vau, (unsigned)aau, (unsigned long long)(g_prof_read_us / 1000),
                       (unsigned long long)(g_prof_jpeg_us / 1000), (unsigned long long)(g_prof_fb_us / 1000));
                g_prof_frames = g_prof_read_us = g_prof_jpeg_us = g_prof_fb_us = g_prof_pf_hits = g_prof_pf_us = g_prof_pf_n = g_prof_deferred = g_prof_waited = 0;
            }
            extern uint32_t g_dbg_player, g_dbg_vpts, g_dbg_apts;
            if (g_dbg_player && guest_valid(g_dbg_player, 64))
                rt_log("  movie player %08X: +36=%d +40=%d +44=%d (clock %d) last vpts %d apts %d",
                       (unsigned)g_dbg_player, (int)mem_r32(g_dbg_player + 36), (int)mem_r32(g_dbg_player + 40),
                       (int)mem_r32(g_dbg_player + 44),
                       (int)(mem_r32(g_dbg_player + 44) - mem_r32(g_dbg_player + 40)), (int)g_dbg_vpts, (int)g_dbg_apts);
        }
        last_vcount = vc;
        if (!in_interrupt) gpu_vblank();
        for (int i = 0; i < MAX_THREADS; i++)
            if (threads[i] && threads[i]->state == T_WAITING && threads[i]->wait_type == W_VBLANK)
                wake(threads[i], 0);
        if (!in_interrupt)
            for (int i = 0; i < 16; i++)
                if (vblank_subs[i].enabled && vblank_subs[i].handler) {
                    uint32_t args[2] = { (uint32_t)i, vblank_subs[i].arg };
                    kernel_call_guest(vblank_subs[i].handler, 2, args);
                }
    }
    while (!in_interrupt && ge_head != ge_tail) {
        PendingGe g = ge_queue[ge_head];
        ge_head = (ge_head + 1) % 64;
        uint32_t args[3] = { g.sig, g.arg, 0 };
        kernel_call_guest(g.handler, 3, args);
    }
    if (!in_interrupt) ge_callbacks_ran();
    next_event_us = next;
}

/* ------------------------------------------------------------------ switching */
static void host_thread_main(void *arg);

/* Hand the baton to `n` and, unless `self` is finished, sleep until it returns. */
static void charge_current(void) {           /* bill the time since the last switch */
    uint64_t now = plat_time_us();
    if (g_cur && switch_us) g_cur->run_us += now - switch_us;
    switch_us = now;
}

static void hand_over(GThread *self, GThread *n) {
    charge_current();
    g_cur = n;
    n->state = T_RUNNING;
    if (!n->host_running) {
        n->host_running = 1;
        if (!plat_thread_start(host_thread_main, n, 256 * 1024, n->prio))
            rt_fatal("cannot start host thread for %s", n->name);
    } else {
        plat_cond_signal(n->cond);
    }
    if (!self || self->state == T_DORMANT) return;
    while (g_cur != self && !self->killed) plat_cond_wait(self->cond);
    if (self->killed) longjmp(self->top, 1);
}

/* Current thread can't (or shouldn't) continue: run something else, idling if needed. */
static void reschedule(void) {
    GThread *self = g_cur;
    extern int g_ge_defer;
    extern void ge_flush(void);
    if (g_ge_defer) ge_flush();          /* deferred GE lists: the GE works while threads wait */
    for (;;) {
        process_events();
        GThread *n = pick_ready();
        if (n) {
            if (n == self) { self->state = T_RUNNING; return; }
            if (self && self->state == T_RUNNING) make_ready(self);
            hand_over(self, n);
            return;
        }
        uint64_t now = kernel_time_us();
        int64_t wait = next_event_us > now ? (int64_t)(next_event_us - now) : 0;
        if (wait > 0) {
            charge_current();
            plat_cond_wait_us(idle_cond, wait);
            uint64_t t = plat_time_us();
            idle_us += t - switch_us;
            switch_us = t;
        }
    }
}

/* Block the current thread; returns the wait result once woken. */
static uint32_t block(int type, int id, uint32_t timeout_ptr) {
    GThread *t = g_cur;
    t->state = T_WAITING;
    t->wait_type = type;
    t->wait_id = id;
    t->wait_seq = ++seq_counter;
    t->timeout_ptr = timeout_ptr;
    t->deadline = 0;
    if (timeout_ptr) {
        uint32_t us = mem_r32(timeout_ptr);
        t->deadline = kernel_time_us() + (us < MIN_DELAY_US ? MIN_DELAY_US : us);
    }
    if (in_interrupt) rt_fatal("blocking call inside an interrupt handler");
    reschedule();
    return t->wait_result;
}

void kernel_check(Ctx *c) {
    (void)c;
    if (in_interrupt || !g_cur) return;
    /* the clock is a system call (~2.5 us in Azahar): look at it every 4th import call;
     * games make tens of thousands of these a second, so timers stay well within 1 ms */
    static unsigned calls;
    if ((++calls & 3) == 0 && kernel_time_us() >= next_event_us) process_events();
    GThread *n = pick_ready();
    if (n && n != g_cur) reschedule();
}

void kernel_delay(Ctx *c, uint64_t us, int cb) {
    (void)c; (void)cb;
    GThread *t = g_cur;
    t->state = T_WAITING;
    t->wait_type = W_DELAY;
    t->timeout_ptr = 0;
    t->deadline = kernel_time_us() + (us < MIN_DELAY_US ? MIN_DELAY_US : us);
    reschedule();
}

void kernel_wait_vblank(Ctx *c, int cb) {
    (void)c; (void)cb;
    block(W_VBLANK, 0, 0);
}

/* thread finished (returned from entry or called exit): wake joiners */
static void thread_finish(GThread *t, uint32_t status) {
    t->exit_status = status;
    t->state = T_DORMANT;
    for (int i = 0; i < MAX_THREADS; i++) {
        GThread *w = threads[i];
        if (w && w->state == T_WAITING && w->wait_type == W_THREADEND && w->wait_id == t->uid)
            wake(w, status);
    }
}

static void host_thread_main(void *arg) {
    GThread *t = arg;
    plat_lock();
    while (g_cur != t && !t->killed) plat_cond_wait(t->cond);
    if (!t->killed && setjmp(t->top) == 0) {
        GuestFn fn = find_func(t->entry);
        if (!fn) rt_fatal("thread %s: no function at entry %08X", t->name, (unsigned)t->entry);
        fn(&t->ctx);
        thread_finish(t, t->ctx.r[2]);
    }
    t->host_running = 0;
    t->killed = 0;
    if (g_cur == t) {
        t->state = T_DORMANT;
        reschedule();          /* hands the baton on; returns immediately for a dormant self */
    }
    plat_unlock();
}

static GThread *thread_get(uint32_t uid) {
    if (uid == 0) return g_cur;
    return kernel_get_uid((int)uid, UID_THREAD);
}

static GThread *thread_new(const char *name, uint32_t entry, int prio, uint32_t stack, uint32_t attr) {
    int slot = -1;
    for (int i = 0; i < MAX_THREADS; i++) if (!threads[i]) { slot = i; break; }
    if (slot < 0) return NULL;
    GThread *t = calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->entry = entry;
    t->prio = t->init_prio = prio;
    t->attr = attr;
    t->stack_size = (stack + 0xFF) & ~0xFFu;
    uint32_t base = sysmem_alloc(t->stack_size, 1, 256, "stack", &t->stack_uid);
    if (!base) { free(t); return NULL; }
    memset(gptr(base), 0xFF, t->stack_size);
    t->stack_top = base + t->stack_size;
    t->cond = plat_cond_new();
    t->state = T_DORMANT;
    t->uid = kernel_create_uid(UID_THREAD, t);
    threads[slot] = t;
    return t;
}

static void thread_start(GThread *t, uint32_t argsize, uint32_t argp) {
    memset(&t->ctx, 0, sizeof t->ctx);
    t->ctx.thread = t;
    t->ctx.vfpu_ctrl[VFPU_SPFX] = t->ctx.vfpu_ctrl[VFPU_TPFX] = 0xE4;
    uint32_t sp = t->stack_top - 64;
    if (argp && argsize) {
        sp -= (argsize + 15) & ~15u;
        memcpy(gptr(sp), gptr(argp), argsize);
        t->ctx.r[5] = sp;
    }
    t->ctx.r[4] = argsize;
    t->ctx.r[29] = sp;
    t->ctx.r[28] = g_gp;
    t->ctx.r[27] = t->stack_top - 0x100;   /* k0: thread context pointer area */
    t->prio = t->init_prio;
    t->killed = 0;
    make_ready(t);
}

static void thread_delete(GThread *t) {
    for (int i = 0; i < MAX_THREADS; i++) if (threads[i] == t) threads[i] = NULL;
    sysmem_free_uid(t->stack_uid);
    kernel_free_uid(t->uid);
    /* host thread (if parked) unwinds via killed + longjmp; GThread leaks by design
     * because the host thread may still reference it briefly */
}

/* ------------------------------------------------------------------ boot */
void kernel_boot(void) {
    t0_us = plat_time_us();
    idle_cond = plat_cond_new();
    intr_stack_top = sysmem_alloc(0x10000, 1, 256, "intr stack", NULL) + 0x10000;
    GThread *root = thread_new("root", g_entry, 0x20, 0x40000, 0);
    if (!root) rt_fatal("cannot create root thread");
    /* module_start(argsize, argp): argp is the module path */
    static const char path[] = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
    uint32_t pa = sysmem_alloc(sizeof path, 0, 256, "argp", NULL);
    memcpy(gptr(pa), path, sizeof path);
    thread_start(root, sizeof path, pa);
    rt_log("boot: entry %08X gp %08X, root thread uid %d", (unsigned)g_entry, (unsigned)g_gp, root->uid);
    plat_lock();
    hand_over(NULL, root);
    plat_unlock();
}

/* ------------------------------------------------------------------ HLE: threads */
#define CUR (g_cur)

static void h_CreateThread(Ctx *c) {
    GThread *t = thread_new(gstr(A(0)), A(1), AS(2), A(3), A(4));
    RET(t ? (uint32_t)t->uid : SCE_KERNEL_ERROR_NO_MEMORY);
    if (t) rt_log("thread '%s' uid %d entry %08X prio %X stack %X", t->name, t->uid,
                  (unsigned)A(1), (unsigned)A(2), (unsigned)A(3));
}
static void h_StartThread(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    if (t->state != T_DORMANT) { RET(SCE_KERNEL_ERROR_NOT_DORMANT); return; }
    thread_start(t, A(1), A(2));
    RET(0);
}
static void h_ExitThread(Ctx *c) {
    GThread *t = CUR;
    thread_finish(t, A(0));
    longjmp(t->top, 1);
}
static void h_DeleteThread(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t || t == CUR) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    if (t->state != T_DORMANT) { RET(SCE_KERNEL_ERROR_NOT_DORMANT); return; }
    if (t->host_running) { t->killed = 1; plat_cond_signal(t->cond); }
    thread_delete(t);
    RET(0);
}
static void h_SuspendThread(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    t->suspended = 1;
    RET(0);
    if (t == CUR) reschedule();
}
static void h_ResumeThread(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    t->suspended = 0;
    RET(0);
}
static void h_GetThreadId(Ctx *c) { RET(CUR->uid); }
static void h_DelayThread(Ctx *c) { kernel_delay(c, A(0), 0); RET(0); }
static void h_DelayThreadCB(Ctx *c) { kernel_delay(c, A(0), 1); RET(0); }
static void h_SleepThread(Ctx *c) {
    if (CUR->wakeups > 0) { CUR->wakeups--; RET(0); return; }
    RET(block(W_SLEEP, 0, 0));
}
static void h_WakeupThread(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    if (t->state == T_WAITING && t->wait_type == W_SLEEP) wake(t, 0);
    else t->wakeups++;
    RET(0);
}
static void h_WaitThreadEnd(Ctx *c) {
    GThread *t = thread_get(A(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_THID); return; }
    if (t->state == T_DORMANT) { RET(t->exit_status); return; }
    RET(block(W_THREADEND, t->uid, A(1)));
}
static void h_GetSystemTimeLow(Ctx *c) { RET((uint32_t)kernel_time_us()); }
static void h_ReferGlobalProfiler(Ctx *c) { RET(0); }

/* ------------------------------------------------------------------ semaphores */
typedef struct { char name[32]; uint32_t attr; int32_t count, max; } Sema;

static void h_CreateSema(Ctx *c) {
    Sema *s = calloc(1, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", gstr(A(0)));
    s->attr = A(1); s->count = AS(2); s->max = AS(3);
    RET(kernel_create_uid(UID_SEMA, s));
}
static void sema_release_waiters(int id, Sema *s) {
    for (;;) {
        GThread *best = NULL;
        for (int i = 0; i < MAX_THREADS; i++) {
            GThread *t = threads[i];
            if (!t || t->state != T_WAITING || t->wait_type != W_SEMA || t->wait_id != id) continue;
            int better = !best || ((s->attr & 0x100) ? t->prio < best->prio : t->wait_seq < best->wait_seq);
            if (better) best = t;
        }
        if (!best || (int32_t)best->wa > s->count) return;
        s->count -= (int32_t)best->wa;
        wake(best, 0);
    }
}
static void h_DeleteSema(Ctx *c) {
    int id = AS(0);
    if (!kernel_get_uid(id, UID_SEMA)) { RET(SCE_KERNEL_ERROR_UNKNOWN_SEMID); return; }
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i] && threads[i]->state == T_WAITING && threads[i]->wait_type == W_SEMA &&
            threads[i]->wait_id == id) wake(threads[i], SCE_KERNEL_ERROR_WAIT_DELETE);
    kernel_free_uid(id);
    RET(0);
}
static void h_SignalSema(Ctx *c) {
    Sema *s = kernel_get_uid(AS(0), UID_SEMA);
    if (!s) { RET(SCE_KERNEL_ERROR_UNKNOWN_SEMID); return; }
    if (s->count + AS(1) > s->max) { RET(SCE_KERNEL_ERROR_SEMA_OVF); return; }
    s->count += AS(1);
    sema_release_waiters(AS(0), s);
    RET(0);
}
static void h_WaitSema(Ctx *c) {
    Sema *s = kernel_get_uid(AS(0), UID_SEMA);
    if (!s) { RET(SCE_KERNEL_ERROR_UNKNOWN_SEMID); return; }
    if (s->count >= AS(1)) { s->count -= AS(1); RET(0); return; }
    CUR->wa = A(1);
    RET(block(W_SEMA, AS(0), A(2)));
}

/* ------------------------------------------------------------------ event flags */
typedef struct { char name[32]; uint32_t attr, bits; } Evf;

static int evf_match(Evf *e, uint32_t pattern, uint32_t mode) {
    return (mode & 1) ? (e->bits & pattern) != 0 : (e->bits & pattern) == pattern;
}
static void evf_consume(Evf *e, uint32_t pattern, uint32_t mode, uint32_t out) {
    if (out) mem_w32(out, e->bits);
    if (mode & 0x10) e->bits = 0;
    else if (mode & 0x20) e->bits &= ~pattern;
}
static void h_CreateEventFlag(Ctx *c) {
    Evf *e = calloc(1, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", gstr(A(0)));
    e->attr = A(1); e->bits = A(2);
    RET(kernel_create_uid(UID_EVF, e));
}
static void h_DeleteEventFlag(Ctx *c) {
    int id = AS(0);
    if (!kernel_get_uid(id, UID_EVF)) { RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID); return; }
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i] && threads[i]->state == T_WAITING && threads[i]->wait_type == W_EVF &&
            threads[i]->wait_id == id) wake(threads[i], SCE_KERNEL_ERROR_WAIT_DELETE);
    kernel_free_uid(id);
    RET(0);
}
static void h_SetEventFlag(Ctx *c) {
    int id = AS(0);
    Evf *e = kernel_get_uid(id, UID_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID); return; }
    e->bits |= A(1);
    for (int i = 0; i < MAX_THREADS; i++) {
        GThread *t = threads[i];
        if (!t || t->state != T_WAITING || t->wait_type != W_EVF || t->wait_id != id) continue;
        if (evf_match(e, t->wa, t->wb)) { evf_consume(e, t->wa, t->wb, t->wc); wake(t, 0); }
    }
    RET(0);
}
static void h_ClearEventFlag(Ctx *c) {
    Evf *e = kernel_get_uid(AS(0), UID_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID); return; }
    e->bits &= A(1);
    RET(0);
}
static void h_WaitEventFlag(Ctx *c) {
    Evf *e = kernel_get_uid(AS(0), UID_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID); return; }
    if (evf_match(e, A(1), A(2))) { evf_consume(e, A(1), A(2), A(3)); RET(0); return; }
    CUR->wa = A(1); CUR->wb = A(2); CUR->wc = A(3);
    RET(block(W_EVF, AS(0), A(4)));
}

/* ------------------------------------------------------------------ mutexes */
typedef struct { char name[32]; uint32_t attr; int32_t count; GThread *owner; } Mutex;

static void h_CreateMutex(Ctx *c) {
    Mutex *m = calloc(1, sizeof *m);
    snprintf(m->name, sizeof m->name, "%s", gstr(A(0)));
    m->attr = A(1); m->count = AS(2);
    if (m->count > 0) m->owner = CUR;
    RET(kernel_create_uid(UID_MUTEX, m));
}
static void h_DeleteMutex(Ctx *c) {
    int id = AS(0);
    if (!kernel_get_uid(id, UID_MUTEX)) { RET(SCE_KERNEL_ERROR_UNKNOWN_MUTEXID); return; }
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i] && threads[i]->state == T_WAITING && threads[i]->wait_type == W_MUTEX &&
            threads[i]->wait_id == id) wake(threads[i], SCE_KERNEL_ERROR_WAIT_DELETE);
    kernel_free_uid(id);
    RET(0);
}
static void h_LockMutex(Ctx *c) {
    Mutex *m = kernel_get_uid(AS(0), UID_MUTEX);
    if (!m) { RET(SCE_KERNEL_ERROR_UNKNOWN_MUTEXID); return; }
    if (m->count == 0) { m->count = AS(1); m->owner = CUR; RET(0); return; }
    if (m->owner == CUR) {
        if (!(m->attr & 0x200)) { RET(SCE_KERNEL_ERROR_MUTEX_RECURSIVE); return; }
        m->count += AS(1); RET(0); return;
    }
    CUR->wa = A(1);
    RET(block(W_MUTEX, AS(0), A(2)));
}
static void h_UnlockMutex(Ctx *c) {
    int id = AS(0);
    Mutex *m = kernel_get_uid(id, UID_MUTEX);
    if (!m) { RET(SCE_KERNEL_ERROR_UNKNOWN_MUTEXID); return; }
    if (m->owner != CUR || m->count <= 0) { RET(SCE_KERNEL_ERROR_MUTEX_UNLOCKED); return; }
    m->count -= AS(1);
    if (m->count <= 0) {
        m->count = 0; m->owner = NULL;
        GThread *best = NULL;
        for (int i = 0; i < MAX_THREADS; i++) {
            GThread *t = threads[i];
            if (!t || t->state != T_WAITING || t->wait_type != W_MUTEX || t->wait_id != id) continue;
            if (!best || ((m->attr & 0x100) ? t->prio < best->prio : t->wait_seq < best->wait_seq)) best = t;
        }
        if (best) { m->owner = best; m->count = (int32_t)best->wa; wake(best, 0); }
    }
    RET(0);
}

/* ------------------------------------------------------------------ callbacks */
typedef struct { char name[32]; uint32_t func, arg; } Callback;
static void h_CreateCallback(Ctx *c) {
    Callback *cb = calloc(1, sizeof *cb);
    snprintf(cb->name, sizeof cb->name, "%s", gstr(A(0)));
    cb->func = A(1); cb->arg = A(2);
    RET(kernel_create_uid(UID_CALLBACK, cb));
}
static void h_CheckCallback(Ctx *c) { RET(0); }

/* ------------------------------------------------------------------ interrupts */
static void h_CpuSuspendIntr(Ctx *c) { RET(1); }
static void h_CpuResumeIntr(Ctx *c) { RET(0); }
static void h_RegisterSubIntrHandler(Ctx *c) {
    if (A(0) == 30 && A(1) < 16) { vblank_subs[A(1)].handler = A(2); vblank_subs[A(1)].arg = A(3); }
    else rt_log("sub-interrupt %u/%u registered but not delivered", (unsigned)A(0), (unsigned)A(1));
    RET(0);
}
static void h_EnableSubIntr(Ctx *c) {
    if (A(0) == 30 && A(1) < 16) vblank_subs[A(1)].enabled = 1;
    RET(0);
}
static void h_ReleaseSubIntrHandler(Ctx *c) {
    if (A(0) == 30 && A(1) < 16) memset(&vblank_subs[A(1)], 0, sizeof vblank_subs[0]);
    RET(0);
}

/* ------------------------------------------------------------------ sysmem + utils */
static void h_AllocPartitionMemory(Ctx *c) {
    int uid = 0;
    uint32_t type = A(2), size = A(3), addr = 0;
    if (type == 2) {
        rt_log("AllocPartitionMemory type 2 (fixed addr %08X) treated as low", (unsigned)A(4));
        type = 0;
    }
    addr = sysmem_alloc(size, type == 1, 256, gstr(A(1)), &uid);
    RET(addr ? (uint32_t)uid : SCE_KERNEL_ERROR_NO_MEMORY);
    rt_log("AllocPartitionMemory '%s' %X bytes -> %08X (free %X)", gstr(A(1)), (unsigned)size,
           (unsigned)addr, (unsigned)sysmem_free_total());
}
static void h_FreePartitionMemory(Ctx *c) { RET(sysmem_free_uid(AS(0)) ? SCE_KERNEL_ERROR_UNKNOWN_UID : 0); }
static void h_GetBlockHeadAddr(Ctx *c) { RET(sysmem_block_addr(AS(0))); }
static void h_Printf(Ctx *c) { rt_log("guest printf: %s", gstr(A(0))); RET(0); }
static void h_Zero(Ctx *c) { RET(0); }
static void h_Memcpy(Ctx *c) { if (A(2)) memmove(gptr(A(0)), gptr(A(1)), A(2)); RET(A(0)); }
static void h_Memset(Ctx *c) { if (A(2)) memset(gptr(A(0)), (int)(A(1) & 0xFF), A(2)); RET(A(0)); }
static void h_LibcClock(Ctx *c) { RET((uint32_t)kernel_time_us()); }
static void h_LibcTime(Ctx *c) {
    uint32_t t = (uint32_t)time(NULL);
    if (A(0)) mem_w32(A(0), t);
    RET(t);
}
static void h_LibcGettimeofday(Ctx *c) {
    uint64_t us = (uint64_t)time(NULL) * 1000000u + kernel_time_us() % 1000000u;
    if (A(0)) { mem_w32(A(0), (uint32_t)(us / 1000000u)); mem_w32(A(0) + 4, (uint32_t)(us % 1000000u)); }
    RET(0);
}
static void h_ExitGame(Ctx *c) { (void)c; rt_fatal("game called sceKernelExitGame"); }
static void h_GetModuleId(Ctx *c) { RET(1); }
static void h_SelfStopUnload(Ctx *c) { (void)c; rt_fatal("game unloaded itself (status %X)", (unsigned)A(1)); }
static void h_Stdin(Ctx *c) { RET(0); }
static void h_Stdout(Ctx *c) { RET(1); }
static void h_Stderr(Ctx *c) { RET(2); }

const HleEntry hle_kernel[] = {
    { "sceKernelCreateThread", h_CreateThread },
    { "sceKernelStartThread", h_StartThread },
    { "sceKernelExitThread", h_ExitThread },
    { "sceKernelDeleteThread", h_DeleteThread },
    { "sceKernelSuspendThread", h_SuspendThread },
    { "sceKernelResumeThread", h_ResumeThread },
    { "sceKernelGetThreadId", h_GetThreadId },
    { "sceKernelDelayThread", h_DelayThread },
    { "sceKernelDelayThreadCB", h_DelayThreadCB },
    { "sceKernelSleepThread", h_SleepThread },
    { "sceKernelSleepThreadCB", h_SleepThread },
    { "sceKernelWakeupThread", h_WakeupThread },
    { "sceKernelWaitThreadEnd", h_WaitThreadEnd },
    { "sceKernelGetSystemTimeLow", h_GetSystemTimeLow },
    { "sceKernelReferGlobalProfiler", h_ReferGlobalProfiler },
    { "sceKernelCreateSema", h_CreateSema },
    { "sceKernelDeleteSema", h_DeleteSema },
    { "sceKernelSignalSema", h_SignalSema },
    { "sceKernelWaitSema", h_WaitSema },
    { "sceKernelWaitSemaCB", h_WaitSema },
    { "sceKernelCreateEventFlag", h_CreateEventFlag },
    { "sceKernelDeleteEventFlag", h_DeleteEventFlag },
    { "sceKernelSetEventFlag", h_SetEventFlag },
    { "sceKernelClearEventFlag", h_ClearEventFlag },
    { "sceKernelWaitEventFlag", h_WaitEventFlag },
    { "sceKernelWaitEventFlagCB", h_WaitEventFlag },
    { "sceKernelCreateMutex", h_CreateMutex },
    { "sceKernelDeleteMutex", h_DeleteMutex },
    { "sceKernelLockMutex", h_LockMutex },
    { "sceKernelLockMutexCB", h_LockMutex },
    { "sceKernelUnlockMutex", h_UnlockMutex },
    { "sceKernelCreateCallback", h_CreateCallback },
    { "sceKernelCheckCallback", h_CheckCallback },
    { "sceKernelCpuSuspendIntr", h_CpuSuspendIntr },
    { "sceKernelCpuResumeIntr", h_CpuResumeIntr },
    { "sceKernelRegisterSubIntrHandler", h_RegisterSubIntrHandler },
    { "sceKernelEnableSubIntr", h_EnableSubIntr },
    { "sceKernelReleaseSubIntrHandler", h_ReleaseSubIntrHandler },
    { "sceKernelAllocPartitionMemory", h_AllocPartitionMemory },
    { "sceKernelFreePartitionMemory", h_FreePartitionMemory },
    { "sceKernelGetBlockHeadAddr", h_GetBlockHeadAddr },
    { "sceKernelPrintf", h_Printf },
    { "sceKernelSetCompiledSdkVersion600_602", h_Zero },
    { "sceKernelSetCompilerVersion", h_Zero },
    { "sceKernelMemcpy", h_Memcpy },
    { "sceKernelMemset", h_Memset },
    { "sceKernelDcacheWritebackAll", h_Zero },
    { "sceKernelDcacheWritebackRange", h_Zero },
    { "sceKernelLibcClock", h_LibcClock },
    { "sceKernelLibcTime", h_LibcTime },
    { "sceKernelLibcGettimeofday", h_LibcGettimeofday },
    { "sceKernelExitGame", h_ExitGame },
    { "sceKernelRegisterExitCallback", h_Zero },
    { "sceKernelGetModuleId", h_GetModuleId },
    { "sceKernelGetModuleIdByAddress", h_GetModuleId },
    { "sceKernelStopModule", h_Zero },
    { "sceKernelUnloadModule", h_Zero },
    { "sceKernelStopUnloadSelfModuleWithStatus", h_SelfStopUnload },
    { "sceKernelStdin", h_Stdin },
    { "sceKernelStdout", h_Stdout },
    { "sceKernelStderr", h_Stderr },
    { "sceKernelPowerTick", h_Zero },
    { NULL, NULL }
};
