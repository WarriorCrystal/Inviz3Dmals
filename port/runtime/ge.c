/* sceGe_user HLE + GE command processor.
 * Lists run on a worker thread on core 2 (see "Asynchronous GE" below), or when enqueued.
 * Every register write is recorded in g_ge.cmd[]; matrices, palettes, block
 * transfers and flow control are handled here, and PRIM goes to the renderer
 * backend (gpu_draw). FINISH/SIGNAL raise the game's GE callbacks. */
#include <stdio.h>
#include "runtime.h"
#include "gpu.h"

GeState g_ge;

typedef struct { uint32_t signal_func, signal_arg, finish_func, finish_arg; } GeCallbacks;
static GeCallbacks cbs[16];
static int cb_used[16];

typedef struct {
    int used, done;
    uint32_t pc, stall, base, offset;
    uint32_t stack[32]; int sp;
    int cbid;
    uint32_t arg;
} GeList;
static GeList lists[64];
static uint64_t draw_cmds, list_count;
static int mtx_world, mtx_view, mtx_proj, mtx_tgen, mtx_bone;

uint64_t ge_list_count(void) { return list_count; }
uint64_t ge_draw_count(void) { return draw_cmds; }

static float f24(uint32_t data) { FReg r; r.u = data << 8; return r.f; }

static uint32_t rel(GeList *l, uint32_t data) {
    return (((l->base << 8) & 0xFF000000u) | data) + l->offset;
}

/* GE block transfer (TRXKICK): rectangle copy in guest memory */
static void block_transfer(uint32_t data) {
    uint32_t *s = g_ge.cmd;
    uint32_t src = (s[0xB2] & 0xFFFFF0) | ((s[0xB3] & 0xFF0000) << 8);
    uint32_t dst = (s[0xB4] & 0xFFFFF0) | ((s[0xB5] & 0xFF0000) << 8);
    uint32_t sw = s[0xB3] & 0x7F8, dw = s[0xB5] & 0x7F8;
    uint32_t sx = s[0xEB] & 0x3FF, sy = (s[0xEB] >> 10) & 0x3FF;
    uint32_t dx = s[0xEC] & 0x3FF, dy = (s[0xEC] >> 10) & 0x3FF;
    uint32_t w = (s[0xEE] & 0x3FF) + 1, h = ((s[0xEE] >> 10) & 0x3FF) + 1;
    uint32_t bpp = (data & 1) ? 4 : 2;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t sa = src + ((sy + y) * sw + sx) * bpp, da = dst + ((dy + y) * dw + dx) * bpp;
        if (guest_valid(sa, w * bpp) && guest_valid(da, w * bpp))
            memmove(gptr(da), gptr(sa), w * bpp);
    }
}

/* SIGNAL/FINISH callbacks: raised at once, or (on the worker thread) kept until the
 * list ends and handed to the kernel under the big lock */
typedef struct { uint32_t f, a, s; } Irq;
static Irq irqs[32];
static int n_irq, buffering;
static void raise_irq(uint32_t f, uint32_t a, uint32_t s) {
    if (!buffering) { kernel_raise_ge_interrupt(f, a, s); return; }
    if (n_irq < 32) irqs[n_irq++] = (Irq){ f, a, s };
}

uint64_t g_prof_ge_us;
static void run_list_inner(GeList *l, int id);
static void run_list(GeList *l, int id) {
    uint64_t t0 = plat_time_us();
    run_list_inner(l, id);
    g_prof_ge_us += plat_time_us() - t0;
}
static void run_list_inner(GeList *l, int id) {
    int guard = 0;
    while (!l->done) {
        if (l->stall && (l->pc & 0x0FFFFFFF) == (l->stall & 0x0FFFFFFF)) return;
        if (++guard > 4000000) { rt_log("GE list %d: runaway, stopping", id); l->done = 1; return; }
        uint32_t w = mem_r32(l->pc);
        uint32_t cmd = w >> 24, data = w & 0xFFFFFF;
        l->pc += 4;
        switch (cmd) {
        case 0x01: g_ge.vaddr = rel(l, data) & 0x0FFFFFFF; break;              /* VADDR */
        case 0x02: g_ge.iaddr = rel(l, data) & 0x0FFFFFFF; break;              /* IADDR */
        case 0x04:                                                             /* PRIM */
            draw_cmds++;
            gpu_draw((data >> 16) & 7, data & 0xFFFF);
            break;
        case 0x05: case 0x06: draw_cmds++; break;                              /* BEZIER/SPLINE (unused) */
        case 0x08: l->pc = rel(l, data) & 0x0FFFFFFC; break;                   /* JUMP */
        case 0x09: break;                                                      /* BJUMP: not taken */
        case 0x0A:                                                             /* CALL */
            if (l->sp < 30) { l->stack[l->sp++] = l->pc; l->stack[l->sp++] = l->offset; }
            l->pc = rel(l, data) & 0x0FFFFFFC;
            break;
        case 0x0B:                                                             /* RET */
            if (l->sp >= 2) { l->offset = l->stack[--l->sp]; l->pc = l->stack[--l->sp]; }
            break;
        case 0x0C: l->done = 1; break;                                         /* END */
        case 0x0E: {                                                           /* SIGNAL */
            uint32_t behaviour = (data >> 16) & 0xFF;
            GeCallbacks *cb = l->cbid >= 0 && l->cbid < 16 ? &cbs[l->cbid] : NULL;
            if (behaviour < 0x10 && cb && cb->signal_func)
                raise_irq(cb->signal_func, cb->signal_arg, data & 0xFFFF);
            else if (behaviour >= 0x10)
                rt_log("GE SIGNAL behaviour %X not handled", (unsigned)behaviour);
            break;
        }
        case 0x0F: {                                                           /* FINISH */
            GeCallbacks *cb = l->cbid >= 0 && l->cbid < 16 ? &cbs[l->cbid] : NULL;
            if (cb && cb->finish_func)
                raise_irq(cb->finish_func, cb->finish_arg, data & 0xFFFF);
            break;
        }
        case 0x10: l->base = data; break;                                      /* BASE */
        case 0x13: l->offset = data << 8; break;                               /* OFFSETADDR */
        case 0x14: l->offset = l->pc - 4; break;                               /* ORIGIN */
        case 0x2A: mtx_bone = data & 0x7F; break;
        case 0x2B: if (mtx_bone < 96) g_ge.bone[mtx_bone] = f24(data); mtx_bone++; break;
        case 0x2C: case 0x2D: case 0x2E: case 0x2F:
        case 0x30: case 0x31: case 0x32: case 0x33: g_ge.morph[cmd - 0x2C] = f24(data); break;
        case 0x3A: mtx_world = data & 0xF; break;
        case 0x3B: if (mtx_world < 12) g_ge.world[mtx_world] = f24(data); mtx_world++; break;
        case 0x3C: mtx_view = data & 0xF; break;
        case 0x3D: if (mtx_view < 12) g_ge.view[mtx_view] = f24(data); mtx_view++; break;
        case 0x3E: mtx_proj = data & 0xF; break;
        case 0x3F: if (mtx_proj < 16) g_ge.proj[mtx_proj] = f24(data); mtx_proj++; break;
        case 0x40: mtx_tgen = data & 0xF; break;
        case 0x41: if (mtx_tgen < 12) g_ge.tgen[mtx_tgen] = f24(data); mtx_tgen++; break;
        case 0xC4: {                                                           /* LOADCLUT */
            uint32_t addr = (g_ge.cmd[GE_CLUTADDR] & 0xFFFFF0) | ((g_ge.cmd[GE_CLUTADDRUPPER] & 0xFF0000) << 8);
            uint32_t bytes = (data & 0x3F) * 32;
            if (bytes > sizeof g_ge.clut) bytes = sizeof g_ge.clut;
            if (bytes && guest_valid(addr, bytes)) memcpy(g_ge.clut, gptr(addr), bytes);
            g_ge.clut_bytes = bytes;
            /* identify the palette by content, so re-uploading the same palette
             * does not look like a new texture to the cache */
            uint32_t hsh = 2166136261u;
            for (uint32_t i = 0; i < bytes; i++) hsh = (hsh ^ g_ge.clut[i]) * 16777619u;
            g_ge.clut_version = hsh ^ bytes;
            break;
        }
        case 0xEA: block_transfer(data); break;                                /* TRXKICK */
        default: break;
        }
        g_ge.cmd[cmd] = data;
    }
}

static void h_EdramGetAddr(Ctx *c) { RET(0x04000000); }
static void h_EdramGetSize(Ctx *c) { RET(0x00200000); }

/* Deferred mode (debug.txt "gedefer 1"): the PSP GE runs lists asynchronously, so a
 * game may still be writing vertex data for queued draws until it syncs. Queued
 * lists run in order at the game's sync points instead of at once. */
int g_ge_defer;
static int fifo[64], fifo_n;
static void defer_flush(void) {
    int k = 0;
    for (; k < fifo_n; k++) {
        GeList *l = &lists[fifo[k]];
        if (!l->done) run_list(l, fifo[k]);
        if (!l->done) break;              /* stalled: later lists wait, as on the GE */
    }
    memmove(fifo, fifo + k, (size_t)(fifo_n - k) * sizeof fifo[0]);
    fifo_n -= k;
}

/* Asynchronous GE (New 3DS core 2; debug.txt "geasync 0" turns it off).
 * The PSP GE works through a list while the CPU goes on; this game only waits for it in
 * its FINISH callback (which flips the buffers and sets an event flag). Lists without a
 * stall address therefore run on a worker thread on core 2, so drawing a frame overlaps
 * the game's work on the next one. Everything else stays as when lists ran at once:
 *  - lists run one at a time, in order (fifo[0] is the one being drawn);
 *  - SIGNAL/FINISH callbacks are handed to the kernel when the list ends, under the big
 *    lock (so while no guest code runs), and the worker starts nothing new until the
 *    game has run them: the callback flips buffers, which ends the renderer's frame on
 *    the game's thread, so the worker must be still then;
 *  - whatever needs the GE done (sync calls, flips, stall-address lists, the keyboard
 *    applet) waits until the queue is empty, as it always was before;
 *  - HOME, sleep and exit stop the worker between lists. */
int g_ge_async = 1;
static int async_on;
static PlatMutex *gq;                 /* fifo, w_hold, w_susp, w_drawing */
static PlatEvent *wev;                /* wakes the worker */
static PlatCond *done_cv;             /* big-lock cond: a list finished */
static volatile int w_drawing, w_hold, w_susp;
static uint64_t async_lists, async_held, async_waits, async_wait_us;

static void ge_worker(void *arg) {
    (void)arg;
    for (;;) {
        plat_mutex_lock(gq);
        while (!fifo_n || w_hold || w_susp) {
            plat_mutex_unlock(gq);
            plat_event_wait(wev);
            plat_mutex_lock(gq);
        }
        int id = fifo[0];
        w_drawing = 1;
        plat_mutex_unlock(gq);
        GeList *l = &lists[id];
        buffering = 1; n_irq = 0;
        run_list(l, id);
        l->done = 1;                      /* no stall address: run_list ran it to the end */
        buffering = 0;
        plat_mutex_lock(gq);
        w_drawing = 0;
        plat_mutex_unlock(gq);
        plat_lock();                      /* no guest code runs now */
        for (int i = 0; i < n_irq; i++) kernel_raise_ge_interrupt(irqs[i].f, irqs[i].a, irqs[i].s);
        plat_mutex_lock(gq);
        memmove(fifo, fifo + 1, (size_t)(fifo_n - 1) * sizeof fifo[0]);
        fifo_n--;
        if (n_irq) { w_hold = 1; async_held++; }
        plat_mutex_unlock(gq);
        async_lists++;
        plat_cond_signal(done_cv);
        kernel_wake_idle();
        plat_unlock();
    }
}

static void async_start(void) {
    static int tried;
    if (tried) return;
    tried = 1;
    if (!g_ge_async || g_ge_defer) { rt_log("ge: lists run when enqueued (geasync off)"); return; }
    gq = plat_mutex_new();
    wev = plat_event_new();
    done_cv = plat_cond_new();
    async_on = plat_core2_start(ge_worker, NULL, 256 * 1024, 0x2F);
    rt_log("ge: lists run %s", async_on ? "on a worker thread on core 2, alongside the game" : "when enqueued (no core 2)");
}

/* game side, big lock held: wait until every enqueued list has been drawn */
void ge_flush(void) {
    if (!async_on) { defer_flush(); return; }
    uint64_t t0 = 0;
    for (;;) {
        plat_mutex_lock(gq);
        int busy = fifo_n > 0;
        /* lists queued behind callbacks the game has not run yet: let them go (the
         * game would wait for them, and they for the game) */
        if (busy && w_hold) { w_hold = 0; plat_event_signal(wev); }
        plat_mutex_unlock(gq);
        if (!busy) break;
        if (!t0) t0 = plat_time_us();
        plat_cond_wait(done_cv);
    }
    if (t0) { async_waits++; async_wait_us += plat_time_us() - t0; }
}
/* kernel, big lock held, after it ran the queued GE callbacks */
void ge_callbacks_ran(void) {
    if (!async_on || !w_hold) return;
    plat_mutex_lock(gq);
    w_hold = 0;
    plat_mutex_unlock(gq);
    plat_event_signal(wev);
}
/* renderer on the game's side (vblank presents), big lock held: nothing queued or drawing */
int ge_idle(void) {
    if (!async_on) return 1;
    plat_mutex_lock(gq);
    int n = fifo_n;
    plat_mutex_unlock(gq);
    return n == 0;
}
/* HOME menu / sleep / exit (guests frozen): no new list; wait for the one being drawn */
void ge_pause(int on) {
    if (!async_on) return;
    plat_mutex_lock(gq);
    w_susp = on;
    plat_mutex_unlock(gq);
    if (!on) { plat_event_signal(wev); return; }
    int ms = 0;
    while (w_drawing && ms < 3000) { plat_sleep_us(1000); ms++; }
    rt_log("ge: worker paused%s (waited %d ms)", w_drawing ? ", STILL DRAWING" : "", ms);
}
void ge_status(void) {
    if (!async_on) return;
    rt_log("  ge worker: %llu lists, %llu held for callbacks, game waited %llu times (%llu ms) (per 5 s); now %d queued%s%s%s",
           (unsigned long long)async_lists, (unsigned long long)async_held,
           (unsigned long long)async_waits, (unsigned long long)(async_wait_us / 1000),
           fifo_n, w_drawing ? ", drawing" : "", w_hold ? ", held" : "", w_susp ? ", paused" : "");
    async_lists = async_held = async_waits = async_wait_us = 0;
}

static void h_ListEnQueue(Ctx *c) {
    async_start();
    if (async_on) plat_mutex_lock(gq);
    int id = -1;
    for (int i = 0; i < 64 && id < 0; i++) {
        if (lists[i].used && !lists[i].done) continue;
        int queued = 0;
        for (int k = 0; k < fifo_n; k++) if (fifo[k] == i) queued = 1;
        if (!queued) id = i;
    }
    if (id < 0) { if (async_on) plat_mutex_unlock(gq); RET(0x80000021u); return; }
    GeList *l = &lists[id];
    memset(l, 0, sizeof *l);
    l->used = 1;
    l->pc = A(0) & 0x0FFFFFFF;
    l->stall = A(1) & 0x0FFFFFFF;
    l->cbid = (int)AS(2);
    l->arg = A(3);
    list_count++;
    if (async_on) {
        if (!l->stall) {
            fifo[fifo_n++] = id;
            plat_mutex_unlock(gq);
            plat_event_signal(wev);
            RET(id);
            return;
        }
        plat_mutex_unlock(gq);
        ge_flush();                       /* stall-address lists run here, after the queue */
        run_list(l, id);
        RET(id);
        return;
    }
    if (g_ge_defer) {
        if (fifo_n == 64) ge_flush();
        if (fifo_n < 64) fifo[fifo_n++] = id;
        else run_list(l, id);
    } else run_list(l, id);
    RET(id);
}
static void h_ListUpdateStallAddr(Ctx *c) {
    if (A(0) >= 64 || !lists[A(0)].used) { RET(0x80000100u); return; }
    if (async_on) ge_flush();
    lists[A(0)].stall = A(1) & 0x0FFFFFFF;
    if (!g_ge_defer) run_list(&lists[A(0)], (int)AS(0));
    RET(0);
}
static void h_ListSync(Ctx *c) { ge_flush(); RET(0); }
static void h_DrawSync(Ctx *c) { ge_flush(); RET(0); }
static void h_Zero(Ctx *c) { RET(0); }
static void h_SetCallback(Ctx *c) {
    for (int i = 0; i < 16; i++)
        if (!cb_used[i]) {
            cb_used[i] = 1;
            cbs[i].signal_func = mem_r32(A(0)); cbs[i].signal_arg = mem_r32(A(0) + 4);
            cbs[i].finish_func = mem_r32(A(0) + 8); cbs[i].finish_arg = mem_r32(A(0) + 12);
            RET(i);
            return;
        }
    RET(0x80000022u);
}
static void h_UnsetCallback(Ctx *c) {
    if (A(0) < 16) { cb_used[A(0)] = 0; memset(&cbs[A(0)], 0, sizeof cbs[0]); }
    RET(0);
}

const HleEntry hle_ge[] = {
    { "sceGeEdramGetAddr", h_EdramGetAddr },
    { "sceGeEdramGetSize", h_EdramGetSize },
    { "sceGeListEnQueue", h_ListEnQueue },
    { "sceGeListEnQueueHead", h_ListEnQueue },
    { "sceGeListUpdateStallAddr", h_ListUpdateStallAddr },
    { "sceGeListSync", h_ListSync },
    { "sceGeDrawSync", h_DrawSync },
    { "sceGeBreak", h_Zero },
    { "sceGeContinue", h_Zero },
    { "sceGeSetCallback", h_SetCallback },
    { "sceGeUnsetCallback", h_UnsetCallback },
    { NULL, NULL }
};
