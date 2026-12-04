/* New Nintendo 3DS platform layer and entry point.
 *
 * Main (host) thread: APT loop, input, and presenting the PSP framebuffer on
 * the top screen. Guest threads run on their own libctru threads under the
 * big lock (see kernel.c). The bottom screen shows the log.
 *
 * Data folder: sdmc:/3ds/invizimals/  (Game.iso, log.txt, ms0/ for saves)
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <sys/stat.h>
#include "runtime.h"
#include "bottom.h"
#include "gpu.h"
#include "jpeg.h"
#include "image_bin.h"

#define DATA_ROOT "sdmc:/3ds/invizimals"

/* ------------------------------------------------------------------ locking */
static LightLock big_lock, log_lock;
struct PlatCond { CondVar cv; };

/* FPSCR watch. After a HOME-menu round trip, hardware drew some screens as garbage and
 * the GE list code ran about 10x slower, as if float maths went through the kernel's
 * VFP support code (vector length/stride, flush-to-zero or default-NaN bits changed).
 * Nothing in the port sets FPSCR, so each thread's control bits should never change:
 * remember them when the thread starts and, whenever a thread takes the big lock,
 * put them back (and log it) if they differ. Costs one vmrs per lock. */
#define FPSCR_CONTROL 0x03F79F00u   /* DN, FZ, RMode, Stride, Len, trap enables */
static __thread uint32_t my_fpscr, my_fpscr_set;
static int fpscr_fixes;
static inline uint32_t fpscr_get(void) { uint32_t v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); return v; }
static void fpscr_remember(void) { my_fpscr = fpscr_get() & FPSCR_CONTROL; my_fpscr_set = 1; }
static void fpscr_check(void) {
    if (!my_fpscr_set) { fpscr_remember(); return; }
    uint32_t v = fpscr_get();
    if (__builtin_expect((v & FPSCR_CONTROL) == my_fpscr, 1)) return;
    uint32_t fixed = (v & ~FPSCR_CONTROL) | my_fpscr;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fixed));
    if (fpscr_fixes++ < 20) rt_log("fpscr: thread %08lX had %08lX, restored control bits %08lX",
                                   (unsigned long)(uintptr_t)getThreadLocalStorage(), (unsigned long)v, (unsigned long)my_fpscr);
}
void plat_lock(void) { LightLock_Lock(&big_lock); fpscr_check(); }
void plat_unlock(void) { LightLock_Unlock(&big_lock); }
PlatCond *plat_cond_new(void) {
    PlatCond *c = calloc(1, sizeof *c);
    CondVar_Init(&c->cv);
    return c;
}
void plat_cond_wait(PlatCond *c) { CondVar_Wait(&c->cv, &big_lock); fpscr_check(); }
void plat_cond_wait_us(PlatCond *c, int64_t us) { CondVar_WaitTimeout(&c->cv, &big_lock, us * 1000); fpscr_check(); }
void plat_cond_signal(PlatCond *c) { CondVar_Signal(&c->cv); }

/* ------------------------------------------------------------------ threads */
static s32 guest_prio;
typedef struct { void (*fn)(void *); void *arg; } Start;
static void thread_tramp(void *p) {
    Start s = *(Start *)p;
    free(p);
    fpscr_remember();
    s.fn(s.arg);
}
int plat_thread_start(void (*fn)(void *), void *arg, uint32_t stack_bytes, int prio_hint) {
    (void)prio_hint;   /* guest priorities are enforced by the baton scheduler */
    Start *s = malloc(sizeof *s);
    s->fn = fn; s->arg = arg;
    Thread t = threadCreate(thread_tramp, s, stack_bytes, guest_prio, -2, true);
    if (!t) { free(s); return 0; }
    return 1;
}

int plat_worker_start(void (*fn)(void *), void *arg, uint32_t stack_bytes) {
    Start *s = malloc(sizeof *s);
    s->fn = fn; s->arg = arg;
    /* core 2 (New 3DS, needs exheader flag 0x2000 - set in the .cia RSF),
     * then core 1 (system core, needs a CPU time limit), then the app core */
    Thread t = threadCreate(thread_tramp, s, stack_bytes, 0x30, 2, true);
    if (t) return 2;
    if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(60))) {
        t = threadCreate(thread_tramp, s, stack_bytes, 0x30, 1, true);
        if (t) return 1;
    }
    t = threadCreate(thread_tramp, s, stack_bytes, guest_prio + 1 > 0x3F ? 0x3F : guest_prio + 1, -2, true);
    if (t) return 0;
    free(s);
    return -1;
}

int plat_core2_start(void (*fn)(void *), void *arg, uint32_t stack_bytes, int prio) {
    Start *s = malloc(sizeof *s);
    s->fn = fn; s->arg = arg;
    Thread t = threadCreate(thread_tramp, s, stack_bytes, prio, 2, true);
    if (t) return 1;
    free(s);
    return 0;
}

struct PlatEvent { LightEvent e; };
PlatEvent *plat_event_new(void) {
    PlatEvent *e = calloc(1, sizeof *e);
    LightEvent_Init(&e->e, RESET_ONESHOT);
    return e;
}
void plat_event_wait(PlatEvent *e) { LightEvent_Wait(&e->e); }
void plat_event_signal(PlatEvent *e) { LightEvent_Signal(&e->e); }

struct PlatMutex { LightLock l; };
PlatMutex *plat_mutex_new(void) {
    PlatMutex *m = calloc(1, sizeof *m);
    LightLock_Init(&m->l);
    return m;
}
void plat_mutex_lock(PlatMutex *m) { LightLock_Lock(&m->l); }
void plat_mutex_unlock(PlatMutex *m) { LightLock_Unlock(&m->l); }

/* ------------------------------------------------------------------ time / log */
uint64_t plat_time_us(void) { return svcGetSystemTick() / 268ull; }   /* 268.111856 MHz */
void plat_sleep_us(uint64_t us) { svcSleepThread((s64)us * 1000); }

static FILE *log_file;
/* The release build keeps the log in memory (the last 64 KB) and writes it to log.txt only
 * when the game exits or stops on an error, so a problem can still be reported. */
#define LOG_RING (64 * 1024)
static char log_ring[DEV ? 1 : LOG_RING];
static uint32_t log_pos;
static char fatal_msg[256];
static volatile int fatal_flag;          /* 1: a guest stopped on rt_fatal, 2: shown */
static void log_save(void) {
    if (DEV) return;
    FILE *f = fopen(DATA_ROOT "/log.txt", "w");
    if (!f) return;
    LightLock_Lock(&log_lock);
    if (log_pos > LOG_RING) {
        uint32_t s = log_pos % LOG_RING;
        fwrite(log_ring + s, 1, LOG_RING - s, f);
        fwrite(log_ring, 1, s, f);
    } else fwrite(log_ring, 1, log_pos, f);
    LightLock_Unlock(&log_lock);
    fclose(f);
}
void plat_log_write(const char *s) {
    LightLock_Lock(&log_lock);
    if (DEV) {
        fputs(s, stdout);                       /* bottom-screen console */
        if (log_file) { fputs(s, log_file); fflush(log_file); }
    } else {
        for (const char *p = s; *p; p++) log_ring[log_pos++ % LOG_RING] = *p;
        if (!fatal_flag && !strncmp(s, "FATAL: ", 7)) {
            snprintf(fatal_msg, sizeof fatal_msg, "%s", s + 7);
            fatal_flag = 1;
        }
    }
    LightLock_Unlock(&log_lock);
}
const char *plat_data_root(void) { return DATA_ROOT; }

/* A .cia (or a .3dsx with romfs) carries the game data in romfs:/; a plain .3dsx
 * finds it next to the saves on the SD card. */
static const char *asset_root = DATA_ROOT;
const char *plat_asset_root(void) { return asset_root; }
static void find_assets(void) {
    if (R_SUCCEEDED(romfsInit())) {
        FILE *f = fopen("romfs:/game.pak", "rb");
        if (f) { fclose(f); asset_root = "romfs:"; }
    }
    rt_log("game data: %s", asset_root);
}

/* ------------------------------------------------------------------ input */
static volatile uint32_t psp_buttons;
static volatile uint8_t ax = 128, ay = 128;

/* Scripted input for testing: <data>/autoinput.txt, lines "<from_ms> <to_ms> <psp_button_hex>".
 * While the elapsed time is inside a window, those PSP buttons are held. */
typedef struct { uint32_t from, to, buttons; } AutoIn;
static AutoIn autoin[256];
static int n_autoin;
static uint64_t start_us;

static void load_autoinput(void) {
    FILE *f = fopen(DATA_ROOT "/autoinput.txt", "r");
    if (!f) return;
    unsigned a, b, c;
    char line[128];
    while (n_autoin < 256 && fgets(line, sizeof line, f))
        if (sscanf(line, "%u %u %x", &a, &b, &c) == 3) autoin[n_autoin++] = (AutoIn){ a, b, c };
    fclose(f);
    rt_log("autoinput: %d entries", n_autoin);
}

static uint32_t press_bits, press_until;
void plat_press(uint32_t buttons, uint32_t ms) {   /* debug helpers: hold buttons for a while */
    press_bits = buttons;
    press_until = (uint32_t)((plat_time_us() - start_us) / 1000) + ms;
}

uint32_t plat_buttons(void) {
    uint32_t b = psp_buttons;
    uint32_t ms = (uint32_t)((plat_time_us() - start_us) / 1000);
    if (ms < press_until) b |= press_bits;
    for (int i = 0; i < n_autoin; i++)
        if (ms >= autoin[i].from && ms < autoin[i].to) b |= autoin[i].buttons;
    return b;
}
void plat_analog(uint8_t *x, uint8_t *y) { *x = ax; *y = ay; }

static void poll_input(void) {
    hidScanInput();
    u32 k = hidKeysHeld();
    uint32_t b = 0;
    if (k & KEY_SELECT) b |= 0x0001;
    if (k & KEY_START) b |= 0x0008;
    if (k & KEY_DUP) b |= 0x0010;
    if (k & KEY_DRIGHT) b |= 0x0020;
    if (k & KEY_DDOWN) b |= 0x0040;
    if (k & KEY_DLEFT) b |= 0x0080;
    if (k & (KEY_L | KEY_ZL)) b |= 0x0100;
    if (k & (KEY_R | KEY_ZR)) b |= 0x0200;
    if (k & KEY_X) b |= 0x1000;    /* triangle (top)    */
    if (k & KEY_A) b |= 0x2000;    /* circle   (right)  */
    if (k & KEY_B) b |= 0x4000;    /* cross    (bottom) */
    if (k & KEY_Y) b |= 0x8000;    /* square   (left)   */
    psp_buttons = b;
    circlePosition cp;
    hidCircleRead(&cp);
    int x = 128 + cp.dx * 127 / 156, y = 128 - cp.dy * 127 / 156;
    ax = (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
    ay = (uint8_t)(y < 0 ? 0 : y > 255 ? 255 : y);
}

/* ------------------------------------------------------------------ display */
/* Rendering and presenting happen on guest threads through gpu_3ds.c
 * (citro3d); the main thread never touches the top screen. */
static volatile PlatFrame cur_frame;
void plat_set_frame(const PlatFrame *f) { cur_frame = *f; }

/* ------------------------------------------------------------------ camera */
/* Outer camera, YUV 4:2:2, captured continuously on its own thread into a
 * double buffer; guest code copies the latest complete frame on demand. */
static LightLock cam_lock;
static volatile int cam_run;
static Thread cam_thread;
static uint8_t *cam_buf[2];
static int cam_ready = -1, cam_fw, cam_fh;
static uint32_t cam_frames;

/* sampled checksum of a camera buffer (diagnostics: does the picture change?) */
static uint32_t cam_hash(const uint8_t *p, uint32_t size) {
    uint32_t h = 0, step = (size / 61) & ~3u;
    for (uint32_t i = 0; step && i + 4 <= size; i += step) h = h * 31 + *(const uint32_t *)(p + i);
    return h;
}

/* Capture loop as in libctru's camera example: arm one transfer, wait for it or for the
 * camera's buffer-error event, and restart the capture after an error or a timeout.
 * (Until 2026-12-03 a timed-out wait counted as a frame, since the timeout result is not
 * an error code, and buffer errors were never handled: after one, the camera stopped
 * delivering for good while the loop kept alternating between a stale and an empty
 * buffer. The faster core-2 renderer made that happen at once on hardware: the picture
 * froze on its first frame and flashed green.) Nothing slow (logging) runs between a
 * finished transfer and arming the next one. */
static volatile uint32_t cam_errors, cam_timeouts;
/* above the game and audio threads: it wakes once per frame for a moment, and a transfer
 * not re-armed in time is a buffer error */
#define CAM_PRIO 0x2C
static void camera_thread(void *arg) {
    (void)arg;
    rt_log("camera: capture thread on core %d", (int)svcGetProcessorID());
    u32 bytes = 0;
    const int w = cam_fw, h = cam_fh;
    const u32 size = (u32)(w * h * 2);
    Handle err_ev = 0;
    CAMU_GetBufferErrorInterruptEvent(&err_ev, PORT_CAM1);
    CAMU_GetMaxBytes(&bytes, (s16)w, (s16)h);
    CAMU_SetTransferBytes(PORT_CAM1, bytes, (s16)w, (s16)h);
    CAMU_Activate(SELECT_OUT1);
    /* DMA targets: no dirty cache line may be written back over a picture later (the CPU
     * only ever reads these buffers, so cleaning them once is enough) */
    for (int i = 0; i < 2; i++) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)cam_buf[i], size);
    CAMU_ClearBuffer(PORT_CAM1);
    CAMU_StartCapture(PORT_CAM1);
    int slot = 0;
    while (cam_run) {
        Handle recv = 0;
        Result r = CAMU_SetReceiving(&recv, cam_buf[slot], PORT_CAM1, size, (s16)bytes);
        if (R_FAILED(r)) {
            static int warned;
            if (!warned++) rt_log("camera: SetReceiving failed %08lX", (unsigned long)r);
            svcSleepThread(10000000);
            continue;
        }
        Handle hs[2] = { recv, err_ev };
        s32 idx = -1;
        r = err_ev ? svcWaitSynchronizationN(&idx, hs, 2, false, 300000000LL)
                   : (idx = 0, svcWaitSynchronization(recv, 300000000LL));
        svcCloseHandle(recv);
        if (r != 0 || idx != 0) {        /* timeout (0x09401BFE is not an error code), error or buffer error */
            if (r == 0 && idx == 1) cam_errors++; else cam_timeouts++;
            CAMU_StopCapture(PORT_CAM1);
            CAMU_ClearBuffer(PORT_CAM1);
            CAMU_StartCapture(PORT_CAM1);
            continue;
        }
        LightLock_Lock(&cam_lock);
        cam_ready = slot;
        cam_frames++;
        LightLock_Unlock(&cam_lock);
        slot ^= 1;
    }
    CAMU_StopCapture(PORT_CAM1);
    CAMU_Activate(SELECT_NONE);
    if (err_ev) svcCloseHandle(err_ev);
}

/* Test aid: <data>/camfeed.izmv (JPEG frames, same container as the movies; see
 * tools/make_camfeed.py) replaces the camera, looping at its own frame rate, so
 * AR scenes can be driven with a moving, scripted picture (e.g. a trap card). */
static FILE *feed;
static uint32_t feed_hdr[8], *feed_offs;

static void feed_thread(void *arg) {
    (void)arg;
    const int w = cam_fw, h = cam_fh;
    uint8_t *jpg = NULL, *scratch = malloc(512 * 512 * 3);
    uint32_t cap = 0, *rgba = malloc((size_t)w * h * 4);
    const uint64_t t0 = plat_time_us();
    int slot = 0, last = -1;
    while (cam_run) {
        uint64_t t = plat_time_us() - t0;
        int fr = (int)((t * feed_hdr[4] / feed_hdr[5] / 1000000) % feed_hdr[6]);
        if (fr == last) { svcSleepThread(5000000); continue; }
        last = fr;
        uint32_t len = feed_offs[fr + 1] - feed_offs[fr];
        if (len > cap) { cap = len; jpg = realloc(jpg, cap); }
        fseek(feed, (long)feed_offs[fr], SEEK_SET);
        if (fread(jpg, 1, len, feed) != len ||
            !jpeg_decode(jpg, len, scratch, 512 * 512 * 3, rgba, w, w, h, 0)) continue;
        uint8_t *o = cam_buf[slot];
        for (int i = 0; i < w * h; i += 2) {          /* RGBA -> YUYV (BT.601 full range) */
            const uint8_t *a = (const uint8_t *)&rgba[i], *b = (const uint8_t *)&rgba[i + 1];
            int r = (a[0] + b[0]) >> 1, g = (a[1] + b[1]) >> 1, bl = (a[2] + b[2]) >> 1;
            int y0 = (77 * a[0] + 150 * a[1] + 29 * a[2]) >> 8;
            int y1 = (77 * b[0] + 150 * b[1] + 29 * b[2]) >> 8;
            int u = 128 + ((-43 * r - 85 * g + 128 * bl) >> 8);
            int v = 128 + ((128 * r - 107 * g - 21 * bl) >> 8);
            o[0] = (uint8_t)y0; o[1] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
            o[2] = (uint8_t)y1; o[3] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            o += 4;
        }
        if (cam_frames == 0) rt_log("camera: first test-feed frame");
        LightLock_Lock(&cam_lock);
        cam_ready = slot;
        cam_frames++;
        LightLock_Unlock(&cam_lock);
        slot ^= 1;
    }
    free(jpg); free(scratch); free(rgba);
}

static int feed_start(void) {
    if (!DEV) return 0;
    if (!feed) {
        feed = fopen(DATA_ROOT "/camfeed.izmv", "rb");
        if (!feed) return 0;
        if (fread(feed_hdr, 4, 8, feed) != 8 || memcmp(feed_hdr, "IZMV", 4) || !feed_hdr[6] || !feed_hdr[5]) {
            fclose(feed); feed = NULL; return 0;
        }
        feed_offs = malloc((feed_hdr[6] + 1) * 4);
        if (fread(feed_offs, 4, feed_hdr[6] + 1, feed) != feed_hdr[6] + 1) { fclose(feed); feed = NULL; return 0; }
    }
    cam_fw = 320; cam_fh = 240;
    LightLock_Init(&cam_lock);
    for (int i = 0; i < 2; i++) if (!cam_buf[i]) cam_buf[i] = linearAlloc(640 * 480 * 2);
    cam_ready = -1;
    cam_run = 1;
    /* JPEG decoding is real work (the camera hardware has none): keep it off the game's core */
    int core = 2;
    cam_thread = threadCreate(feed_thread, NULL, 16 * 1024, 0x30, 2, false);
    if (!cam_thread && R_SUCCEEDED(APT_SetAppCpuTimeLimit(60)))
        core = 1, cam_thread = threadCreate(feed_thread, NULL, 16 * 1024, 0x30, 1, false);
    if (!cam_thread) core = 0, cam_thread = threadCreate(feed_thread, NULL, 16 * 1024, 0x3F, -2, false);
    rt_log("camera: test feed camfeed.izmv, %u frames at %u/%u fps, decoding on core %d", (unsigned)feed_hdr[6],
           (unsigned)feed_hdr[4], (unsigned)feed_hdr[5], core);
    return cam_thread != NULL;
}

int plat_camera_start(uint32_t want_w, uint32_t want_h) {
    /* libctru's linear allocator has no lock, and the GE worker allocates textures from
     * it: allocate the camera buffers only while no GE list is queued (the game's side
     * holds the big lock, so none can be enqueued meanwhile) */
    ge_flush();
    if (feed_start()) return 1;
    /* VGA for large requests, QVGA otherwise; the HLE side resamples */
    CAMU_Size sz = (want_w > 320 || want_h > 240) ? SIZE_VGA : SIZE_QVGA;
    cam_fw = sz == SIZE_VGA ? 640 : 320;
    cam_fh = sz == SIZE_VGA ? 480 : 240;
    if (R_FAILED(camInit())) { rt_log("camera: camInit failed"); return 0; }
    LightLock_Init(&cam_lock);
    for (int i = 0; i < 2; i++) if (!cam_buf[i]) cam_buf[i] = linearAlloc(640 * 480 * 2);
    CAMU_SetSize(SELECT_OUT1, sz, CONTEXT_A);
    CAMU_SetOutputFormat(SELECT_OUT1, OUTPUT_YUV_422, CONTEXT_A);
    CAMU_SetNoiseFilter(SELECT_OUT1, true);
    CAMU_SetAutoExposure(SELECT_OUT1, true);
    CAMU_SetAutoWhiteBalance(SELECT_OUT1, true);
    CAMU_SetTrimming(PORT_CAM1, false);
    cam_ready = -1;
    cam_run = 1;
    cam_thread = threadCreate(camera_thread, NULL, 16 * 1024, CAM_PRIO, -2, false);
    rt_log("camera: outer camera started at %dx%d for a %ux%u request", cam_fw, cam_fh,
           (unsigned)want_w, (unsigned)want_h);
    return cam_thread != NULL;
}

/* ------------------------------------------------------------------ microphone */
/* The MIC service samples continuously into a ring buffer in shared memory; reads
 * take the newest samples, resampled from 16364 Hz to the rate the game asked for. */
#define MIC_BUF_BYTES 0x10000
#define MIC_HZ 16364
static u8 *mic_ring;
static u32 mic_ring_bytes;
static int mic_on;
int g_mic_gain = 28;
int g_quit_after;        /* debug.txt "quitafter N": leave through the normal exit path after N seconds (tests shutdown) */     /* debug.txt "micgain N" (0-119, 0.5 dB steps) */
int plat_mic_start(void) {
    if (mic_on) return 1;
    if (!mic_ring) mic_ring = memalign(0x1000, MIC_BUF_BYTES);
    if (!mic_ring) return 0;
    memset(mic_ring, 0, MIC_BUF_BYTES);
    Result r = micInit(mic_ring, MIC_BUF_BYTES);
    if (R_FAILED(r)) { rt_log("mic: init failed (%08lX)", (unsigned long)r); return 0; }
    mic_ring_bytes = micGetSampleDataSize();
    r = MICU_StartSampling(MICU_ENCODING_PCM16_SIGNED, MICU_SAMPLE_RATE_16360, 0, mic_ring_bytes, true);
    if (R_FAILED(r)) { rt_log("mic: start failed (%08lX)", (unsigned long)r); micExit(); return 0; }
    /* the mic powers up at gain 0 (quiet). 40 of 119 was too sensitive on hardware (2026-12-02);
     * 28 is 6 dB lower, half the amplitude */
    MICU_SetGain((u8)(g_mic_gain < 0 ? 0 : g_mic_gain > 119 ? 119 : g_mic_gain));
    u8 gain = 0;
    MICU_GetGain(&gain);
    mic_on = 1;
    rt_log("mic: sampling at %d Hz, ring %lu bytes, gain %u", MIC_HZ, (unsigned long)mic_ring_bytes, gain);
    return 1;
}
void plat_mic_stop(void) {
    if (!mic_on) return;
    MICU_StopSampling();
    micExit();
    mic_on = 0;
}
void plat_mic_read(int16_t *out, int n, int rate) {
    if (!mic_on || n <= 0 || rate <= 0) { if (n > 0) memset(out, 0, (size_t)n * 2); return; }
    const int16_t *ring = (const int16_t *)mic_ring;
    int total = (int)(mic_ring_bytes / 2);
    int last = (int)(micGetLastSampleOffset() / 2);      /* newest sample */
    int span = (int)((int64_t)n * MIC_HZ / rate);
    if (span < 1) span = 1;
    if (span > total - 1) span = total - 1;
    for (int i = 0; i < n; i++) {
        int idx = last - span + 1 + (int)((int64_t)i * span / n);
        idx %= total;
        if (idx < 0) idx += total;
        out[i] = ring[idx];
    }
    /* loudness in the log, for tuning the gain on hardware */
    static int reads, peak;
    for (int i = 0; i < n; i++) { int a = out[i] < 0 ? -out[i] : out[i]; if (a > peak) peak = a; }
    if (++reads % 600 == 0) { rt_log("mic: %d reads, peak level %d of 32767", reads, peak); peak = 0; }
}

static int cam_paused;            /* capture thread stopped while the app is suspended */
void plat_camera_stop(void) {
    if (!cam_run && !cam_paused) return;
    if (cam_run) {
        cam_run = 0;
        threadJoin(cam_thread, U64_MAX);
        threadFree(cam_thread);
        cam_thread = NULL;
    }
    cam_paused = 0;
    if (!feed) camExit();
    rt_log("camera: stopped after %u frames (%u buffer errors, %u timeouts)", (unsigned)cam_frames, (unsigned)cam_errors, (unsigned)cam_timeouts);
}

int plat_camera_frame(uint8_t *out, int *w, int *h) {
    LightLock_Lock(&cam_lock);
    int s = cam_ready;
    /* the camera writes the buffer by DMA, behind the CPU's back: drop any cached copy of the
     * previous frame first, or stale cache lines show up as blocky flicker (real hardware only;
     * emulators have no cache). The test feed writes the buffer with the CPU, so not there. */
    static uint32_t n_reads;
    if (s >= 0 && !feed) {
        Result r = svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)cam_buf[s], (u32)(cam_fw * cam_fh * 2));
        if (n_reads == 0 || R_FAILED(r)) {
            static int logged;
            if (logged++ < 3) rt_log("camera: cache invalidate on core %d -> %08lX", (int)svcGetProcessorID(), (unsigned long)r);
        }
    }
    if (s >= 0) memcpy(out, cam_buf[s], (size_t)(cam_fw * cam_fh * 2));
    if (s >= 0 && n_reads++ % 300 == 0)
        rt_log("camera: read %lu: buffer %d, camera frame %lu (%lu buffer errors, %lu timeouts, restarted after each), checksum %08lX",
               (unsigned long)n_reads, s, (unsigned long)cam_frames, (unsigned long)cam_errors, (unsigned long)cam_timeouts,
               (unsigned long)cam_hash(out, (uint32_t)(cam_fw * cam_fh * 2)));
    LightLock_Unlock(&cam_lock);
    if (s < 0) return 0;
    *w = cam_fw; *h = cam_fh;
    return 1;
}

/* ------------------------------------------------------------------ audio */
/* One stereo PCM16 ndsp channel at 44.1 kHz, four 1024-frame wave buffers kept
 * full from audio_mix() (the PSP channel mixer in audio.c). Needs the DSP
 * firmware (sdmc:/3ds/dspfirm.cdc, dumped from the console); without it the
 * game simply runs silent. */
#define AUDIO_FRAMES 1024
#define AUDIO_BUFS 4
static ndspWaveBuf wbuf[AUDIO_BUFS];
static int16_t *audio_mem;
static volatile int audio_run;
static Thread audio_thread;

/* debug: if <data>/audiodump.on exists, the first ~90 s of mixed output go to audio_dump.raw
 * (s16 stereo 44.1 kHz) so sound can be checked without listening */
static FILE *audio_dump;
static uint32_t audio_dumped;

static void audio_thread_fn(void *arg) {
    (void)arg;
    while (audio_run) {
        for (int i = 0; i < AUDIO_BUFS; i++) {
            if (wbuf[i].status != NDSP_WBUF_DONE && wbuf[i].status != NDSP_WBUF_FREE) continue;
            audio_mix(wbuf[i].data_pcm16, AUDIO_FRAMES);
            if (audio_dump && audio_dumped < 44100 * 90) {
                fwrite(wbuf[i].data_pcm16, 4, AUDIO_FRAMES, audio_dump);
                audio_dumped += AUDIO_FRAMES;
                if (audio_dumped >= 44100 * 90) { fclose(audio_dump); audio_dump = NULL; }
            }
            DSP_FlushDataCache(wbuf[i].data_pcm16, AUDIO_FRAMES * 4);
            ndspChnWaveBufAdd(0, &wbuf[i]);
        }
        svcSleepThread(5 * 1000 * 1000);
    }
}

static void audio_start(void) {
    Result r = ndspInit();
    if (R_FAILED(r)) {
        rt_log("audio: ndspInit failed (%08lX) - no DSP firmware at sdmc:/3ds/dspfirm.cdc? running silent", (unsigned long)r);
        return;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, 44100.0f);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = { 1.0f, 1.0f };
    ndspChnSetMix(0, mix);
    audio_mem = linearAlloc(AUDIO_FRAMES * 4 * AUDIO_BUFS);
    memset(audio_mem, 0, AUDIO_FRAMES * 4 * AUDIO_BUFS);
    memset(wbuf, 0, sizeof wbuf);
    for (int i = 0; i < AUDIO_BUFS; i++) {
        wbuf[i].data_pcm16 = audio_mem + i * AUDIO_FRAMES * 2;
        wbuf[i].nsamples = AUDIO_FRAMES;
        wbuf[i].status = NDSP_WBUF_FREE;
    }
    FILE *on = DEV ? fopen(DATA_ROOT "/audiodump.on", "r") : NULL;
    if (on) { fclose(on); audio_dump = fopen(DATA_ROOT "/audio_dump.raw", "wb"); }
    audio_run = 1;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    audio_thread = threadCreate(audio_thread_fn, NULL, 16 * 1024, prio - 1 < 0x18 ? 0x18 : prio - 1, -2, false);
    rt_log("audio: ndsp running (44100 Hz stereo, %d x %d frames)", AUDIO_BUFS, AUDIO_FRAMES);
}

/* ------------------------------------------------------------------ HOME menu, sleep, exit */
/* While the app is in the HOME menu the GPU and the camera belong to the system. The main
 * thread takes the big lock in the suspend hook, which freezes every guest thread at a safe
 * point (outside guest code, so no GPU work), and stops camera capture and mic sampling;
 * all of it is undone on restore. Closing the game from the HOME menu then shuts the
 * services down in order: a process that exits with the camera DMA or MIC sampling still
 * writing into its memory takes the whole console down. */
void mpeg_shutdown(void);
/* bottom screen: the release build shows bottom_3ds.c's screen; the DEV build the log
 * console (or the release screen with debug.txt "bottomui 1") */
extern int g_bottom_ui;
static int ui_on;
static volatile int ui_redraw;           /* back from the HOME menu: draw it again */
static volatile int in_applet;      /* a guest thread is inside a library applet (keyboard) */
static int susp_home, susp_sleep, frozen;

static void camera_pause(int pause) {
    if (pause) {
        if (!cam_run) return;
        cam_run = 0;
        threadJoin(cam_thread, U64_MAX);
        threadFree(cam_thread);
        cam_thread = NULL;
        cam_paused = 1;
    } else if (cam_paused) {
        cam_paused = 0;
        cam_run = 1;
        if (feed) {
            cam_thread = threadCreate(feed_thread, NULL, 16 * 1024, 0x30, 2, false);
            if (!cam_thread) cam_thread = threadCreate(feed_thread, NULL, 16 * 1024, 0x3F, -2, false);
        } else {
            cam_thread = threadCreate(camera_thread, NULL, 16 * 1024, CAM_PRIO, -2, false);
        }
        if (!cam_thread) { cam_run = 0; rt_log("camera: restart after suspend failed"); }
    }
}

static void mic_pause(int pause) {
    if (!mic_on) return;
    if (pause) MICU_StopSampling();
    else MICU_StartSampling(MICU_ENCODING_PCM16_SIGNED, MICU_SAMPLE_RATE_16360, 0, mic_ring_bytes, true);
}

/* libctru calls the newest hook first, for every event. Two registrations of this hook:
 * param 1 is registered after citro3d and ndsp, so it sees suspend/sleep before them
 * (freeze the guests while the GPU is still ours); param 0 is registered before them, so
 * it sees restore/wakeup after them (unfreeze only once citro3d has restored its state). */
static void apt_hook(APT_HookType hook, void *param) {
    int going_away = hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP;
    if ((param != NULL) != going_away) return;
    int before = susp_home || susp_sleep;
    switch (hook) {
    case APTHOOK_ONSUSPEND: susp_home = 1; break;
    case APTHOOK_ONRESTORE: susp_home = 0; break;
    case APTHOOK_ONSLEEP: susp_sleep = 1; break;
    case APTHOOK_ONWAKEUP: susp_sleep = 0; break;
    default: return;
    }
    int after = susp_home || susp_sleep;
    /* freeze the guests for the HOME menu (not for a library applet the guest itself opened) */
    if (susp_home && !frozen && !in_applet) { LightLock_Lock(&big_lock); frozen = 1; gpu_suspend(); }
    if (after && !before) {
        camera_pause(1);
        mic_pause(1);
        rt_log("app: suspended (%s), main thread fpscr %08lX", susp_home ? (in_applet ? "applet" : "HOME menu") : "sleep", (unsigned long)fpscr_get());
    } else if (!after && before) {
        mic_pause(0);
        camera_pause(0);
        rt_log("app: resumed, main thread fpscr %08lX (control bits at start %08lX)", (unsigned long)fpscr_get(), (unsigned long)my_fpscr);
    }
    if (!susp_home && frozen) {
        /* the HOME menu drew on the bottom screen too: show ours (console or picture) again */
        gfxScreenSwapBuffers(GFX_BOTTOM, false);
        ui_redraw = 1;
        gpu_resume();
        frozen = 0;
        LightLock_Unlock(&big_lock);
    }
}

/* debug.txt "fakehome N": N seconds in, replay what a HOME-menu round trip does to this
 * process (our hooks plus citro3d's, copied from its C3Di_AptEventHook), for Azahar,
 * which cannot open the HOME menu. The GPU is not touched by anything else meanwhile. */
int g_fake_home;
extern void C3Di_RenderQueueWaitDone(void), C3Di_RenderQueueDisableVBlank(void), C3Di_RenderQueueEnableVBlank(void);
extern void C3Di_DirtyUniforms(int);
extern u8 __C3D_Context[];
static void fake_home(void) {
    rt_log("fakehome: suspending");
    apt_hook(APTHOOK_ONSUSPEND, (void *)1);
    C3Di_RenderQueueWaitDone();
    C3Di_RenderQueueDisableVBlank();
    svcSleepThread(500 * 1000 * 1000);
    C3Di_RenderQueueEnableVBlank();
    *(u32 *)(__C3D_Context + 32) |= 0xFF841FFCu;
    C3Di_DirtyUniforms(0);
    C3Di_DirtyUniforms(1);
    apt_hook(APTHOOK_ONRESTORE, NULL);
    rt_log("fakehome: restored");
}

static void shutdown_all(void) {
    rt_log("exiting");
    if (!frozen) {          /* freeze the guests; give up after a second rather than hang */
        for (int i = 0; i < 100; i++) {
            if (!LightLock_TryLock(&big_lock)) { frozen = 1; break; }
            svcSleepThread(10 * 1000 * 1000);
        }
    }
    plat_camera_stop();
    plat_mic_stop();
    mpeg_shutdown();
    if (audio_run) {
        audio_run = 0;
        threadJoin(audio_thread, U64_MAX);
        threadFree(audio_thread);
        ndspExit();
    }
    /* closed straight from the HOME menu: if the GPU was never handed back, leave it alone */
    if (!susp_home) gpu_shutdown();
    if (ui_on) bottom_stop();
    rt_log("exit: services closed%s", susp_home ? " (from the HOME menu)" : "");
    if (log_file) { fclose(log_file); log_file = NULL; }
    log_save();
}

/* ------------------------------------------------------------------ text input */
int plat_text_input(const char *hint, const char *initial, char *out, int maxlen) {
    if (n_autoin) return 0;                     /* automated runs: keep the default answer */
    ge_flush();                                 /* every queued GE list drawn first */
    gpu_end_frame();                            /* the keyboard applet takes over the screens */
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, maxlen > 1 ? maxlen - 1 : 8);
    swkbdSetHintText(&kb, hint);
    swkbdSetInitialText(&kb, initial);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    char buf[64];
    in_applet = 1;          /* the applet launch calls the APT hooks on this (lock-holding) thread */
    SwkbdButton b = swkbdInputText(&kb, buf, sizeof buf);
    in_applet = 0;
    if (b != SWKBD_BUTTON_CONFIRM) return 0;
    snprintf(out, (size_t)maxlen, "%s", buf);
    return 1;
}

/* ------------------------------------------------------------------ JPEG self-test */
/* debug: if <data>/jpegtest.jpg exists, decode it with the runtime decoder and
 * write <data>/jpegtest.raw (480x272 RGBA) for comparison with a reference decoder */
static void jpeg_selftest(void) {
    FILE *f = fopen(DATA_ROOT "/jpegtest.jpg", "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *jpg = malloc((size_t)n), *scratch = malloc(512 * 288 * 3), *out = malloc(480 * 272 * 4);
    size_t got = fread(jpg, 1, (size_t)n, f);
    fclose(f);
    int ok = got == (size_t)n && jpeg_decode(jpg, (uint32_t)n, scratch, 512 * 288 * 3, out, 480, 480, 272, 0);
    FILE *o = fopen(DATA_ROOT "/jpegtest.raw", "wb");
    if (o) { fwrite(out, 4, 480 * 272, o); fclose(o); }
    rt_log("jpegtest: decode %s", ok ? "ok" : "FAILED");
    free(jpg); free(scratch); free(out);
}


/* A guest stopped on an error (rt_fatal): say so on the bottom screen and save the log. */
static void show_fatal(void) {
    if (ui_on) { bottom_stop(); ui_on = 0; }
    consoleInit(GFX_BOTTOM, NULL);
    printf("\n The game stopped because of an error:\n\n %s\n"
           " The log was saved to\n sdmc:/3ds/invizimals/log.txt\n\n"
           " Hold L+R+START+SELECT to quit.\n", fatal_msg);
    log_save();
}

/* ------------------------------------------------------------------ main */
int main(void) {
    static aptHookCookie hook_late;         /* before citro3d/ndsp: runs after their restore hooks */
    aptHook(&hook_late, apt_hook, NULL);
    gfxInitDefault();
    gpu_init();
    ui_on = !DEV || g_bottom_ui;
    if (ui_on) bottom_clear();
    else consoleInit(GFX_BOTTOM, NULL);
    osSetSpeedupEnable(true);
    LightLock_Init(&big_lock);
    LightLock_Init(&log_lock);
    fpscr_remember();
    svcGetThreadPriority(&guest_prio, CUR_THREAD_HANDLE);
    guest_prio = guest_prio + 1 > 0x3F ? 0x3F : guest_prio + 1;

    mkdir("sdmc:/3ds", 0777);
    mkdir(DATA_ROOT, 0777);
    if (DEV) log_file = fopen(DATA_ROOT "/log.txt", "w");
    else remove(DATA_ROOT "/log.txt");      /* an old one would describe an older run */
    start_us = plat_time_us();
    if (DEV) load_autoinput();
    find_assets();
    {   /* a .3dsx gets the memory of the app the Homebrew Launcher runs in */
        extern u32 __ctru_heap_size, __ctru_linear_heap_size;
        rt_log("%s, memory: heap %lu KB, linear %lu KB (%lu KB free)", envIsHomebrew() ? "via Homebrew Launcher" : "standalone",
               (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(__ctru_linear_heap_size >> 10),
               (unsigned long)(linearSpaceFree() >> 10));
    }
    if (DEV) jpeg_selftest();
    rt_log("inviZimals 3DS runtime - %u functions, %u imports", (unsigned)g_func_count,
           (unsigned)g_import_count);

    mem_init();
    memcpy(host(g_image_base), image_bin, image_bin_size);
    uint32_t image_end = (g_image_base + g_image_size + 0xFF) & ~0xFFu;
    sysmem_init(image_end, USER_END);
    hle_init();
    io_init();
    if (ui_on) bottom_start();          /* reads the artwork from the disc image: before the guests start */
    audio_start();
    kernel_boot();

    static aptHookCookie hook_cookie;       /* registered last: runs before citro3d's and ndsp's suspend hooks */
    aptHook(&hook_cookie, apt_hook, (void *)1);
    while (aptMainLoop()) {
        poll_input();
        if ((hidKeysHeld() & (KEY_START | KEY_SELECT | KEY_L | KEY_R)) == (KEY_START | KEY_SELECT | KEY_L | KEY_R))
            break;                                   /* L+R+START+SELECT quits */
        if (g_quit_after && plat_time_us() - start_us > (uint64_t)g_quit_after * 1000000u) break;
        if (g_fake_home && plat_time_us() - start_us > (uint64_t)g_fake_home * 1000000u) { g_fake_home = 0; fake_home(); }
        if (fatal_flag == 1) { fatal_flag = 2; show_fatal(); }
        if (ui_on) { int f = ui_redraw; ui_redraw = 0; bottom_update(f); }
        svcSleepThread(8 * 1000 * 1000);            /* input at ~120 Hz */
    }
    shutdown_all();
    aptUnhook(&hook_cookie);
    aptUnhook(&hook_late);
    gfxExit();
    return 0;
}
