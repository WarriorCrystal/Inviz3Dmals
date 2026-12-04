/* sceMpeg HLE: PSMF movie playback from pre-converted files.
 *
 * tools/convert_movies.py turned every .pmf into
 *   <data>/movies/<key>.izmv        480x272 JPEG frames (container below)
 *   <data>/movies/<key>_aNN.wav     audio track NN as IMA ADPCM
 * with key = FNV-1a 64 of the first 2048 bytes of the .pmf (its PSMF header).
 * The game hands us that header in sceMpegQueryStreamOffset, so we hash it.
 *
 * The game's own machinery keeps running: RingbufferPut calls the game's read
 * callback, decoded frames consume packets, AUs carry 90 kHz timestamps.
 * We just ignore the H.264/ATRAC bytes it reads and serve converted frames.
 *
 * .izmv: "IZMV" u32 version, width, height, fps_num, fps_den, frame_count,
 *        src_frames (AUs at the source rate), offsets[frame_count + 1], JPEG data.
 */
#include <stdio.h>
#include <stdlib.h>
#include "runtime.h"
#include "gpu.h"
#include "jpeg.h"

#define ERR_MPEG_NO_DATA 0x80618001u
#define SRC_FPS 29.97

typedef struct {
    int used;
    uint32_t handle, ringbuf, pixfmt;
    uint64_t key;
    FILE *mv;
    uint32_t w, h, fps_num, fps_den, frames, src_frames;
    uint32_t *offs;
    uint32_t vau, aau;              /* AUs handed out so far */
    int atrac_stream;
    ImaFile *audio;
    uint32_t total_packets, consumed;
    uint8_t *jpg, *scratch;
    uint32_t jpg_cap;
    int last_frame, deferred;
} Mpeg;
static Mpeg mp[2];

static uint64_t fnv64(const uint8_t *p, uint32_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* ------------------------------------------------------------------ decode-ahead worker */
/* Frame N+1 is decoded on a spare core while the game shows frame N; the game
 * thread then only copies rows. `gen` invalidates work when a movie changes. */
typedef struct {
    PlatMutex *mu;
    int started, core;
    volatile int quit;
    int want, have, fmt565;
    volatile int busy;          /* frame the worker is decoding right now, -1 if none */
    uint32_t gen;
    char path[128];
    uint32_t *offs, frames;
    uint8_t *front, *back;      /* 480x272 in the target format, stride 480 */
} Prefetch;
static Prefetch pf = { .want = -1, .have = -1, .busy = -1 };
uint64_t g_prof_pf_hits, g_prof_pf_us, g_prof_pf_n, g_prof_deferred, g_prof_waited;    /* status line: decode-ahead hits, worker decode time */

static void prefetch_thread(void *arg) {
    (void)arg;
    FILE *f = NULL;
    uint32_t fgen = 0xFFFFFFFFu;
    uint8_t *jpg = NULL, *scratch = malloc(512 * 288 * 3);
    uint32_t cap = 0;
    for (;;) {
        if (pf.quit) { plat_sleep_us(10000); continue; }   /* exiting: no more file access */
        plat_mutex_lock(pf.mu);
        int w = pf.want, have = pf.have, fmt565 = pf.fmt565;
        uint32_t gen = pf.gen;
        char path[128];
        memcpy(path, pf.path, sizeof path);
        uint32_t off0 = 0, off1 = 0;
        if (w >= 0 && pf.offs && (uint32_t)w < pf.frames) { off0 = pf.offs[w]; off1 = pf.offs[w + 1]; }
        plat_mutex_unlock(pf.mu);
        if (w < 0 || w == have || !off1) { plat_sleep_us(1000); continue; }
        if (gen != fgen) { if (f) fclose(f); f = fopen(path, "rb"); fgen = gen; }
        uint32_t len = off1 - off0;
        pf.busy = w;
        if (len > cap) { free(jpg); jpg = malloc(len); cap = jpg ? len : 0; }
        uint64_t t0 = plat_time_us();
        int ok = f && jpg && scratch && fseek(f, (long)off0, SEEK_SET) == 0 && fread(jpg, 1, len, f) == len &&
                 jpeg_decode(jpg, len, scratch, 512 * 288 * 3, pf.back, 480, 480, 272, fmt565);
        g_prof_pf_us += plat_time_us() - t0;
        g_prof_pf_n++;
        plat_mutex_lock(pf.mu);
        pf.busy = -1;
        if (ok && gen == pf.gen) {
            uint8_t *t = pf.front; pf.front = pf.back; pf.back = t;
            pf.have = w;
        } else if (!ok) {
            pf.want = -1;
        }
        plat_mutex_unlock(pf.mu);
    }
}

static void prefetch_movie(const char *path, const uint32_t *offs, uint32_t frames) {
    if (!pf.started) {
        pf.mu = plat_mutex_new();
        pf.front = malloc(480 * 272 * 4);
        pf.back = malloc(480 * 272 * 4);
        pf.core = plat_worker_start(prefetch_thread, NULL, 32 * 1024);
        pf.started = 1;
        rt_log("mpeg: decode-ahead worker on core %d", pf.core);
    }
    plat_mutex_lock(pf.mu);
    pf.gen++;
    snprintf(pf.path, sizeof pf.path, "%s", path);
    free(pf.offs);
    pf.offs = NULL;
    if (offs) { pf.offs = malloc((frames + 1) * 4); memcpy(pf.offs, offs, (frames + 1) * 4); }
    pf.frames = offs ? frames : 0;
    pf.want = offs ? 0 : -1;
    pf.have = -1;
    plat_mutex_unlock(pf.mu);
}

/* copy a prefetched frame into the guest buffer if it is ready; asks for `next` either way */
static int prefetch_take(int f, int next, int fmt565, uint8_t *dst, uint32_t stride) {
    if (pf.core < 0 || !pf.started) return 0;
    int hit = 0;
    plat_mutex_lock(pf.mu);
    if (pf.have == f && pf.fmt565 == fmt565) {
        uint32_t bpp = fmt565 ? 2 : 4;
        for (int y = 0; y < 272; y++) memcpy(dst + y * stride * bpp, pf.front + y * 480 * bpp, 480 * bpp);
        hit = 1;
        g_prof_pf_hits++;
    }
    if (pf.fmt565 != fmt565) { pf.fmt565 = fmt565; pf.have = -1; }
    pf.want = next;
    plat_mutex_unlock(pf.mu);
    return hit;
}

/* The worker is still decoding frame f and the front buffer holds `shown` (the frame on
 * screen): show `shown` once more instead of decoding f a second time on this thread.
 * The game asks again on its next tick (1/30 s), by when the worker is usually done. */
static int prefetch_defer(int f, int shown, int fmt565, uint8_t *dst, uint32_t stride) {
    if (pf.core < 0 || !pf.started) return 0;
    int ok = 0;
    plat_mutex_lock(pf.mu);
    if (pf.busy == f && pf.have == shown && shown >= 0 && pf.fmt565 == fmt565) {
        uint32_t bpp = fmt565 ? 2 : 4;
        for (int y = 0; y < 272; y++) memcpy(dst + y * stride * bpp, pf.front + y * 480 * bpp, 480 * bpp);
        ok = 1;
    }
    plat_mutex_unlock(pf.mu);
    return ok;
}

/* second miss on the same frame: the worker is part-way through it, so waiting for it
 * costs less than decoding the frame again here */
static int prefetch_wait(int f, uint32_t max_us) {
    if (pf.core < 0 || !pf.started) return 0;
    uint64_t end = plat_time_us() + max_us;
    while (plat_time_us() < end) {
        plat_mutex_lock(pf.mu);
        int have = pf.have, busy = pf.busy;
        plat_mutex_unlock(pf.mu);
        if (have == f) return 1;
        if (busy != f) return 0;
        plat_sleep_us(1000);
    }
    return 0;
}

static Mpeg *find(uint32_t handle) {
    for (int i = 0; i < 2; i++) if (mp[i].used && mp[i].handle == handle) return &mp[i];
    return NULL;
}
static Mpeg *from_ptr(uint32_t mpeg_ptr) { return mpeg_ptr ? find(mem_r32(mpeg_ptr)) : NULL; }

static void close_movie(Mpeg *m) {
    if (m->mv) fclose(m->mv);
    free(m->offs);
    ima_close(m->audio);
    m->mv = NULL; m->offs = NULL; m->audio = NULL;
}

static void open_movie(Mpeg *m, const uint8_t *hdr) {
    close_movie(m);
    m->key = fnv64(hdr, 2048);
    char path[128];
    snprintf(path, sizeof path, "%s/movies/%016llx.izmv", plat_asset_root(), (unsigned long long)m->key);
    m->mv = fopen(path, "rb");
    uint32_t h[8];
    if (!m->mv || fread(h, 4, 8, m->mv) != 8 || memcmp(h, "IZMV", 4)) {
        rt_log("mpeg: movie %016llx not converted - playing as empty", (unsigned long long)m->key);
        if (m->mv) fclose(m->mv);
        m->mv = NULL;
        m->frames = m->src_frames = 0;
        return;
    }
    m->w = h[2]; m->h = h[3]; m->fps_num = h[4]; m->fps_den = h[5]; m->frames = h[6]; m->src_frames = h[7];
    m->offs = malloc((m->frames + 1) * 4);
    if (fread(m->offs, 4, m->frames + 1, m->mv) != m->frames + 1) { close_movie(m); return; }
    m->last_frame = -1;
    m->deferred = -1;
    prefetch_movie(path, m->offs, m->frames);
    rt_log("mpeg: movie %016llx: %u frames %ux%u @ %u/%u fps, %u source frames", (unsigned long long)m->key,
           (unsigned)m->frames, (unsigned)m->w, (unsigned)m->h, (unsigned)m->fps_num, (unsigned)m->fps_den,
           (unsigned)m->src_frames);
}

static void open_audio(Mpeg *m) {
    ima_close(m->audio);
    m->audio = NULL;
    if (m->atrac_stream < 0 || !m->key) return;
    char path[128];
    snprintf(path, sizeof path, "%s/movies/%016llx_a%02d.wav", plat_asset_root(), (unsigned long long)m->key, m->atrac_stream);
    m->audio = ima_open(path);
    rt_log("mpeg: audio track %d %s", m->atrac_stream, m->audio ? "loaded" : "missing (silent)");
}

/* ------------------------------------------------------------------ HLE */
static void h_Init(Ctx *c) { RET(0); }
static void h_Finish(Ctx *c) { RET(0); }
static void h_RingbufferQueryMemSize(Ctx *c) { RET(A(0) * (104 + 2048)); }
static void h_QueryMemSize(Ctx *c) { RET(0x10000); }

static void h_RingbufferConstruct(Ctx *c) {
    uint32_t r = A(0);
    mem_w32(r + 0, A(1));            /* packets */
    mem_w32(r + 4, 0);               /* packetsRead */
    mem_w32(r + 8, 0);               /* packetsWritten */
    mem_w32(r + 12, 0);              /* packetsAvail (filled) */
    mem_w32(r + 16, 2048);           /* packetSize */
    mem_w32(r + 20, A(2));           /* data */
    mem_w32(r + 24, c->r[8]);        /* callback */
    mem_w32(r + 28, c->r[9]);        /* callback arg */
    mem_w32(r + 32, A(2) + A(1) * 2048);
    mem_w32(r + 36, 0);
    mem_w32(r + 40, 0);
    RET(0);
}
static void h_RingbufferDestruct(Ctx *c) { RET(0); }
static void h_RingbufferAvailableSize(Ctx *c) {
    uint32_t free_packets = mem_r32(A(0)) - mem_r32(A(0) + 12);
    /* The game's stream reader polls this in a loop with no wait while the ring is
     * full (signal a semaphore, ask again). On the PSP that only burns idle time; here it
     * took half the CPU from the decoder and movies ran at half speed. A full ring means
     * the reader has nothing to do, so let other threads run for a moment. */
    if (free_packets == 0) kernel_delay(c, 0, 0);
    RET(free_packets);
}
static void h_RingbufferPut(Ctx *c) {
    uint32_t r = A(0), want = A(1), avail = A(2);
    uint32_t packets = mem_r32(r), filled = mem_r32(r + 12);
    if (want > avail) want = avail;
    if (want > packets - filled) want = packets - filled;
    uint32_t cb = mem_r32(r + 24);
    if (!want || !cb) { RET(0); return; }
    uint32_t written = mem_r32(r + 8) % packets;
    if (written + want > packets) want = packets - written;     /* no wrap in one call */
    uint32_t args[3] = { mem_r32(r + 20) + written * 2048, want, mem_r32(r + 28) };
    int32_t got = (int32_t)kernel_call_guest_on(c, cb, 3, args);
    if (got > 0) {
        mem_w32(r + 8, mem_r32(r + 8) + (uint32_t)got);
        mem_w32(r + 12, filled + (uint32_t)got);
    }
    RET((uint32_t)got);
}

static void h_Create(Ctx *c) {
    int slot = -1;
    for (int i = 0; i < 2; i++) if (!mp[i].used) { slot = i; break; }
    if (slot < 0) { RET(0x80618005u); return; }
    Mpeg *m = &mp[slot];
    memset(m, 0, sizeof *m);
    m->used = 1;
    m->handle = A(1) + 0x30;
    m->ringbuf = A(3);
    m->pixfmt = 3;
    m->atrac_stream = -1;
    mem_w32(A(0), m->handle);
    if (A(3)) mem_w32(A(3) + 40, A(0));
    RET(0);
}
static void h_Delete(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    if (m) { close_movie(m); free(m->jpg); free(m->scratch); memset(m, 0, sizeof *m); }
    RET(0);
}
static void h_AvcDecodeMode(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    if (m && A(1)) m->pixfmt = mem_r32(A(1) + 4);
    RET(0);
}
static void h_QueryStreamOffset(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    const uint8_t *hdr = gptr(A(1));
    if (memcmp(hdr, "PSMF", 4)) { RET(0x806101FEu); return; }
    if (A(2)) mem_w32(A(2), be32(hdr + 8));
    if (m) {
        open_movie(m, hdr);
        m->total_packets = (be32(hdr + 12) + 2047) / 2048;
    }
    RET(0);
}
static void h_QueryStreamSize(Ctx *c) {
    const uint8_t *hdr = gptr(A(0));
    if (A(1)) mem_w32(A(1), be32(hdr + 12));
    RET(0);
}
static void h_RegistStream(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    uint32_t type = A(1), num = A(2);
    if (m && type == 1) { m->atrac_stream = (int)num; open_audio(m); }
    rt_log("mpeg: regist stream type %u num %u", (unsigned)type, (unsigned)num);
    RET(0x1000 + type * 0x10 + num);
}
static void h_UnRegistStream(Ctx *c) { RET(0); }
static void h_MallocAvcEsBuf(Ctx *c) { RET(1); }
static void h_FreeAvcEsBuf(Ctx *c) { RET(0); }
static void h_InitAu(Ctx *c) {
    uint32_t au = A(2);
    mem_w32(au + 0, 0xFFFFFFFFu); mem_w32(au + 4, 0xFFFFFFFFu);
    mem_w32(au + 8, 0xFFFFFFFFu); mem_w32(au + 12, 0xFFFFFFFFu);
    mem_w32(au + 16, A(1)); mem_w32(au + 20, 0);
    RET(0);
}
static void h_QueryAtracEsSize(Ctx *c) {
    if (A(1)) mem_w32(A(1), 2112);
    if (A(2)) mem_w32(A(2), 8192);
    RET(0);
}
static void h_FlushAllStream(Ctx *c) { RET(0); }

static void set_pts(uint32_t au, uint64_t pts) {
    mem_w32(au + 0, (uint32_t)(pts >> 32)); mem_w32(au + 4, (uint32_t)pts);
    mem_w32(au + 8, (uint32_t)(pts >> 32)); mem_w32(au + 12, (uint32_t)pts);
}

/* consume ringbuffer packets in proportion to playback progress */
static void consume(Mpeg *m) {
    if (!m->ringbuf || !m->src_frames) return;
    uint32_t target = (uint32_t)((uint64_t)m->total_packets * m->vau / m->src_frames);
    uint32_t filled = mem_r32(m->ringbuf + 12);
    while (m->consumed < target && filled) { filled--; m->consumed++; mem_w32(m->ringbuf + 4, mem_r32(m->ringbuf + 4) + 1); }
    mem_w32(m->ringbuf + 12, filled);
}

static void h_GetAvcAu(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    if (!m || m->vau >= m->src_frames) { RET(ERR_MPEG_NO_DATA); return; }
    set_pts(A(2), 90000ull + (uint64_t)m->vau * 3003u);   /* 29.97 fps in 90 kHz ticks */
    if (A(3)) mem_w32(A(3), 1);
    m->vau++;
    consume(m);
    RET(0);
}

uint32_t g_dbg_player, g_dbg_vpts, g_dbg_apts;   /* debug: game's movie-player state */
void mpeg_debug_aus(uint32_t *v, uint32_t *a) { *v = mp[0].vau + mp[1].vau; *a = mp[0].aau + mp[1].aau; }
uint64_t g_prof_read_us, g_prof_jpeg_us, g_prof_frames;

static void h_AvcDecode(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    g_dbg_player = c->r[16]; g_dbg_vpts = c->r[22]; g_dbg_apts = c->r[30];
    uint32_t stride = A(2), buf = A(3) ? mem_r32(A(3)) : 0, init = c->r[8];
    if (!m || !m->mv || !buf) { if (init) mem_w32(init, 0); RET(0); return; }
    /* source frame n -> converted frame at the converted rate */
    uint64_t n = m->vau ? m->vau - 1 : 0;
    int f = (int)(n * m->fps_num / ((uint64_t)m->fps_den * SRC_FPS));
    if (f >= (int)m->frames) f = (int)m->frames - 1;
    int fmt565 = m->pixfmt != 3;
    uint32_t bpp = fmt565 ? 2 : 4;
    if (f != m->last_frame && guest_valid(buf, stride * 272 * bpp)) {
        uint32_t len = m->offs[f + 1] - m->offs[f];
        if (len > m->jpg_cap) { free(m->jpg); m->jpg = malloc(len); m->jpg_cap = m->jpg ? len : 0; }
        if (!m->scratch) m->scratch = malloc(512 * 288 * 3);
        uint64_t t0 = plat_time_us();
        int next = f + 1 < (int)m->frames ? f + 1 : f;
        int deferred = 0;
        if (prefetch_take(f, next, fmt565, gptr(buf), stride)) {
            g_prof_read_us += plat_time_us() - t0;       /* counted as "read": copy only */
            g_prof_frames++;
        } else if (m->deferred != f && prefetch_defer(f, m->last_frame, fmt565, gptr(buf), stride)) {
            m->deferred = f;
            deferred = 1;
            g_prof_deferred++;
        } else if (prefetch_wait(f, 60000) && prefetch_take(f, next, fmt565, gptr(buf), stride)) {
            g_prof_read_us += plat_time_us() - t0;
            g_prof_frames++;
            g_prof_waited++;
        } else if (m->jpg && m->scratch && fseek(m->mv, (long)m->offs[f], SEEK_SET) == 0 && fread(m->jpg, 1, len, m->mv) == len) {
            uint64_t t1 = plat_time_us();
            jpeg_decode(m->jpg, len, m->scratch, 512 * 288 * 3, gptr(buf), (int)stride, 480, 272, fmt565);
            g_prof_read_us += t1 - t0;
            g_prof_jpeg_us += plat_time_us() - t1;
            g_prof_frames++;
        }
        if (!deferred) m->last_frame = f;
        static int logged;
        if (!logged++) rt_log("mpeg: first frame decoded into %08X (stride %u, %s)", (unsigned)buf, (unsigned)stride,
                              fmt565 ? "16-bit" : "RGBA8888");
        /* decoded straight into VRAM: the PSP shows that without any further call,
         * so ask for a present at the next vblank */
        if ((buf & 0x1F000000u) == 0x04000000u) gpu_request_present(buf, stride, fmt565 ? m->pixfmt : 3);
    }
    if (init) mem_w32(init, 1);
    RET(0);
}
static void h_AvcDecodeStop(Ctx *c) {
    if (c->r[7]) mem_w32(c->r[7], 0);
    RET(0);
}

static void h_GetAtracAu(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    uint32_t total = m && m->audio ? (uint32_t)((uint64_t)ima_total(m->audio) * 44100 / ima_rate(m->audio))
                                   : (m ? (uint32_t)(m->src_frames / SRC_FPS * 44100) : 0);
    if (!m || (uint64_t)m->aau * 2048 >= total) { RET(ERR_MPEG_NO_DATA); return; }
    set_pts(A(2), 90000ull + (uint64_t)m->aau * 2048 * 90000 / 44100);
    if (A(3)) mem_w32(A(3), 0);
    m->aau++;
    RET(0);
}
static void h_AtracDecode(Ctx *c) {
    Mpeg *m = from_ptr(A(0));
    uint32_t out = A(2);
    if (!guest_valid(out, 2048 * 4)) { RET(0); return; }
    int16_t *o = gptr(out);
    uint32_t base = m && m->aau ? (m->aau - 1) * 2048 : 0;
    uint32_t rate = m && m->audio ? ima_rate(m->audio) : 44100;
    for (uint32_t i = 0; i < 2048; i++) {
        uint32_t s = (uint32_t)((uint64_t)(base + i) * rate / 44100);   /* other-language tracks are 22.05 kHz */
        o[2 * i] = m && m->audio ? ima_get(m->audio, s, 0) : 0;
        o[2 * i + 1] = m && m->audio ? ima_get(m->audio, s, 1) : 0;
    }
    RET(0);
}

const HleEntry hle_mpeg[] = {
    { "sceMpegInit", h_Init },
    { "sceMpegFinish", h_Finish },
    { "sceMpegRingbufferQueryMemSize", h_RingbufferQueryMemSize },
    { "sceMpegQueryMemSize", h_QueryMemSize },
    { "sceMpegRingbufferConstruct", h_RingbufferConstruct },
    { "sceMpegRingbufferDestruct", h_RingbufferDestruct },
    { "sceMpegRingbufferAvailableSize", h_RingbufferAvailableSize },
    { "sceMpegRingbufferPut", h_RingbufferPut },
    { "sceMpegCreate", h_Create },
    { "sceMpegDelete", h_Delete },
    { "sceMpegAvcDecodeMode", h_AvcDecodeMode },
    { "sceMpegQueryStreamOffset", h_QueryStreamOffset },
    { "sceMpegQueryStreamSize", h_QueryStreamSize },
    { "sceMpegRegistStream", h_RegistStream },
    { "sceMpegUnRegistStream", h_UnRegistStream },
    { "sceMpegMallocAvcEsBuf", h_MallocAvcEsBuf },
    { "sceMpegFreeAvcEsBuf", h_FreeAvcEsBuf },
    { "sceMpegInitAu", h_InitAu },
    { "sceMpegQueryAtracEsSize", h_QueryAtracEsSize },
    { "sceMpegFlushAllStream", h_FlushAllStream },
    { "sceMpegGetAvcAu", h_GetAvcAu },
    { "sceMpegAvcDecode", h_AvcDecode },
    { "sceMpegAvcDecodeStop", h_AvcDecodeStop },
    { "sceMpegGetAtracAu", h_GetAtracAu },
    { "sceMpegAtracDecode", h_AtracDecode },
    { NULL, NULL }
};

/* exit: park the prefetch worker (it must not be inside fread when the SD card is unmounted) */
void mpeg_shutdown(void) {
    pf.quit = 1;
    for (int i = 0; i < 50 && pf.busy >= 0; i++) plat_sleep_us(10000);
}
