/* sceAtrac3plus HLE backed by pre-converted audio.
 *
 * The game passes whole .at3 files (RIFF, ATRAC3plus) to sceAtracSetDataAndGetID.
 * tools/convert_audio.py decoded every .at3 of the game offline into IMA ADPCM
 * WAVs named by FNV-1a 64 of the first min(RIFF size, 4096) bytes; we hash the
 * guest buffer the same way and load <data>/audio/<hash>.wav.
 * Length and loop points come from the original RIFF ('fact', 'smpl').
 * Output is stereo s16, 2048 frames per decode call, like the PSP.
 * Missing file -> silence of the right length (keeps game timing intact).
 */
#include <stdio.h>
#include <stdlib.h>
#include "runtime.h"

#define MAX_ATRAC 8
#define FRAME 2048
#define ERR_ATRAC_NO_ID        0x80630003u
#define ERR_ATRAC_BAD_ID       0x80630005u
#define ERR_ATRAC_ALL_DECODED  0x80630024u

typedef struct {
    int used;
    uint8_t *wav;                 /* converted file (IMA ADPCM WAV), or NULL = silence */
    const uint8_t *data;
    uint32_t data_len, block_align, spb, rate;
    int ch;
    uint32_t total;               /* samples per channel */
    uint32_t pos;
    int loop_num, has_loop;
    uint32_t loop_start, loop_end;
    int cur_block;
    FILE *fp;                     /* still loading: the rest of the file comes in pieces */
    uint32_t file_len, loaded, data_off;
    int16_t block[2 * 8192];
} Atrac;
static Atrac at[MAX_ATRAC];

static uint64_t fnv64(const uint8_t *p, uint32_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* find a RIFF chunk; returns pointer to its data and its size */
static const uint8_t *chunk(const uint8_t *riff, uint32_t len, const char *id, uint32_t *size) {
    uint32_t p = 12;
    while (p + 8 <= len) {
        uint32_t sz = rd32(riff + p + 4);
        if (!memcmp(riff + p, id, 4)) { if (size) *size = sz; return riff + p + 8; }
        p += 8 + ((sz + 1) & ~1u);
    }
    return NULL;
}

static const int ima_index[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int16_t ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
    4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767 };

/* decode IMA ADPCM block b (Microsoft layout) into a->block, interleaved */
static void decode_block(Atrac *a, int b) {
    const uint8_t *p = a->data + (uint32_t)b * a->block_align;
    int ch = a->ch;
    int pred[2], idx[2];
    for (int c = 0; c < ch; c++) {
        pred[c] = (int16_t)rd16(p + 4 * c);
        idx[c] = p[4 * c + 2] > 88 ? 88 : p[4 * c + 2];
        a->block[c] = (int16_t)pred[c];
    }
    const uint8_t *d = p + 4 * ch;
    uint32_t groups = (a->block_align - 4 * (uint32_t)ch) / (4 * (uint32_t)ch);
    for (uint32_t g = 0; g < groups; g++)
        for (int c = 0; c < ch; c++, d += 4)
            for (int k = 0; k < 8; k++) {
                int nib = (d[k / 2] >> ((k & 1) * 4)) & 15;
                int step = ima_step[idx[c]];
                int diff = step >> 3;
                if (nib & 1) diff += step >> 2;
                if (nib & 2) diff += step >> 1;
                if (nib & 4) diff += step;
                pred[c] += (nib & 8) ? -diff : diff;
                if (pred[c] > 32767) pred[c] = 32767;
                if (pred[c] < -32768) pred[c] = -32768;
                idx[c] += ima_index[nib];
                if (idx[c] < 0) idx[c] = 0;
                if (idx[c] > 88) idx[c] = 88;
                a->block[(1 + g * 8 + k) * ch + c] = (int16_t)pred[c];
            }
    a->cur_block = b;
}

/* Large tracks are read in pieces: the first part when the game opens the track, the rest
 * a little per decode call (and on demand after a jump). Reading a 5 MB track in one go
 * froze the game for about a second on hardware. */
#define FIRST_PART (128 * 1024)
#define PIECE (32 * 1024)
static void ensure_loaded(Atrac *a, uint32_t upto) {
    if (upto > a->file_len) upto = a->file_len;
    while (a->fp && a->loaded < upto) {
        uint32_t n = a->file_len - a->loaded < PIECE ? a->file_len - a->loaded : PIECE;
        if (fread(a->wav + a->loaded, 1, n, a->fp) != n) {     /* short file: keep what is there */
            rt_log("atrac: read failed at %u of %u bytes", (unsigned)a->loaded, (unsigned)a->file_len);
            a->file_len = a->loaded;
            if (a->data_len > a->loaded - a->data_off) a->data_len = a->loaded - a->data_off;
        } else a->loaded += n;
        if (a->loaded >= a->file_len) { fclose(a->fp); a->fp = NULL; }
    }
}

static int16_t sample_at(Atrac *a, uint32_t s, int c) {
    if (!a->wav) return 0;
    int b = (int)(s / a->spb);
    if ((uint32_t)b * a->block_align + a->block_align > a->data_len) return 0;
    if (b != a->cur_block) {
        if (a->fp) ensure_loaded(a, a->data_off + ((uint32_t)b + 1) * a->block_align);
        if ((uint32_t)b * a->block_align + a->block_align > a->data_len) return 0;
        decode_block(a, b);
    }
    return a->block[(s % a->spb) * a->ch + (c < a->ch ? c : 0)];
}

/* audio/<first two hex digits>/<key>.wav (tools/make_pack.py); the flat audio/<key>.wav
 * layout still works. 5000+ files in one FAT directory made every open a slow linear
 * search on hardware, felt as a stutter whenever a sound played for the first time. */
static int load_converted(Atrac *a, uint64_t key) {
    char path[128];
    uint64_t t0 = plat_time_us();
    snprintf(path, sizeof path, "%s/audio/%02x/%016llx.wav", plat_asset_root(), (unsigned)(key >> 56),
             (unsigned long long)key);
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(path, sizeof path, "%s/audio/%016llx.wav", plat_asset_root(), (unsigned long long)key);
        f = fopen(path, "rb");
    }
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t first = n < FIRST_PART ? (uint32_t)n : FIRST_PART;
    a->wav = malloc((size_t)n);
    if (!a->wav || fread(a->wav, 1, first, f) != first) { fclose(f); free(a->wav); a->wav = NULL; return 0; }
    uint32_t fsz = 0, dsz = 0;
    const uint8_t *fmt = chunk(a->wav, first, "fmt ", &fsz);
    const uint8_t *dat = chunk(a->wav, first, "data", &dsz);
    if (!fmt || !dat || rd16(fmt) != 0x11) { fclose(f); free(a->wav); a->wav = NULL; return 0; }
    a->file_len = (uint32_t)n;
    a->loaded = first;
    a->data_off = (uint32_t)(dat - a->wav);
    if (dsz > a->file_len - a->data_off) dsz = a->file_len - a->data_off;
    if (first < (uint32_t)n) a->fp = f; else fclose(f);
    uint64_t us = plat_time_us() - t0;
    if (us > 30000) rt_log("atrac: opening %016llx took %u ms", (unsigned long long)key, (unsigned)(us / 1000));
    a->ch = rd16(fmt + 2) > 1 ? 2 : 1;
    a->rate = rd32(fmt + 4);
    a->block_align = rd16(fmt + 12);
    a->spb = (a->block_align - 4 * (uint32_t)a->ch) * 2 / (uint32_t)a->ch + 1;
    a->data = dat;
    a->data_len = dsz;
    a->total = dsz / a->block_align * a->spb;
    return 1;
}

/* ---- shared IMA reader for other modules (movie audio) ---- */
struct ImaFile { Atrac a; };

ImaFile *ima_open(const char *path) {
    ImaFile *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->a.cur_block = -1;
    FILE *in = fopen(path, "rb");
    if (!in) { free(f); return NULL; }
    fseek(in, 0, SEEK_END);
    long n = ftell(in);
    fseek(in, 0, SEEK_SET);
    f->a.wav = malloc((size_t)n);
    if (!f->a.wav || fread(f->a.wav, 1, (size_t)n, in) != (size_t)n) { fclose(in); free(f->a.wav); free(f); return NULL; }
    fclose(in);
    uint32_t fsz = 0, dsz = 0;
    const uint8_t *fmt = chunk(f->a.wav, (uint32_t)n, "fmt ", &fsz);
    const uint8_t *dat = chunk(f->a.wav, (uint32_t)n, "data", &dsz);
    if (!fmt || !dat || rd16(fmt) != 0x11) { free(f->a.wav); free(f); return NULL; }
    Atrac *a = &f->a;
    a->ch = rd16(fmt + 2) > 1 ? 2 : 1;
    a->rate = rd32(fmt + 4);
    a->block_align = rd16(fmt + 12);
    a->spb = (a->block_align - 4 * (uint32_t)a->ch) * 2 / (uint32_t)a->ch + 1;
    a->data = dat;
    a->data_len = dsz;
    a->total = dsz / a->block_align * a->spb;
    return f;
}
uint32_t ima_total(ImaFile *f) { return f ? f->a.total : 0; }
uint32_t ima_rate(ImaFile *f) { return f && f->a.rate ? f->a.rate : 44100; }
int16_t ima_get(ImaFile *f, uint32_t s, int ch) { return f && s < f->a.total ? sample_at(&f->a, s, ch) : 0; }
void ima_close(ImaFile *f) { if (f) { free(f->a.wav); free(f); } }

static void h_SetDataAndGetID(Ctx *c) {
    uint32_t buf = A(0), size = A(1);
    int id = -1;
    for (int i = 0; i < MAX_ATRAC; i++) if (!at[i].used) { id = i; break; }
    if (id < 0) { RET(ERR_ATRAC_NO_ID); return; }
    if (!guest_valid(buf, size < 12 ? 12 : size)) { RET(0x80630015u); return; }
    const uint8_t *riff = gptr(buf);
    Atrac *a = &at[id];
    memset(a, 0, sizeof *a);
    a->used = 1;
    a->cur_block = -1;
    a->loop_num = 0;
    uint32_t total = rd32(riff + 4) + 8;
    uint32_t hl = total < 4096 ? total : 4096;
    if (hl > size) hl = size;
    uint64_t key = fnv64(riff, hl);
    int found = load_converted(a, key);
    uint32_t fsz;
    const uint8_t *fact = chunk(riff, size, "fact", &fsz);
    if (!found) { a->ch = 2; a->total = fact ? rd32(fact) : 44100; }
    const uint8_t *smpl = chunk(riff, size, "smpl", &fsz);
    if (smpl && fsz >= 60 && rd32(smpl + 28) > 0) {
        a->has_loop = 1;
        a->loop_start = rd32(smpl + 36 + 8);
        a->loop_end = rd32(smpl + 36 + 12);
        if (a->loop_end >= a->total) a->loop_end = a->total ? a->total - 1 : 0;
        if (a->loop_start > a->loop_end) a->loop_start = 0;
    }
    rt_log("atrac %d: %016llx %s, %u samples, %d ch%s", id, (unsigned long long)key,
           found ? "loaded" : "NOT CONVERTED (silent)", (unsigned)a->total, a->ch,
           a->has_loop ? ", loops" : "");
    RET(id);
}

static Atrac *get(Ctx *c, uint32_t id) {
    if (id >= MAX_ATRAC || !at[id].used) { RET(ERR_ATRAC_BAD_ID); return NULL; }
    return &at[id];
}

static void h_DecodeData(Ctx *c) {
    Atrac *a = get(c, A(0));
    if (!a) return;
    uint32_t out = A(1), samples_p = A(2), finish_p = A(3), remain_p = c->r[8];
    uint32_t end = (a->has_loop && a->loop_num != 0) ? a->loop_end + 1 : a->total;
    if (a->pos >= end) {
        if (samples_p) mem_w32(samples_p, 0);
        if (finish_p) mem_w32(finish_p, 1);
        if (remain_p) mem_w32(remain_p, 0xFFFFFFFFu);
        RET(ERR_ATRAC_ALL_DECODED);
        return;
    }
    uint32_t n = end - a->pos < FRAME ? end - a->pos : FRAME;
    if (out && guest_valid(out, n * 4)) {
        int16_t *o = gptr(out);
        for (uint32_t i = 0; i < n; i++) {
            o[2 * i] = sample_at(a, a->pos + i, 0);
            o[2 * i + 1] = sample_at(a, a->pos + i, 1);
        }
    }
    a->pos += n;
    if (a->fp) ensure_loaded(a, a->loaded + PIECE);      /* read ahead, one piece per call */
    if (a->pos >= end && a->has_loop && a->loop_num != 0) {
        a->pos = a->loop_start;
        if (a->loop_num > 0) a->loop_num--;
    }
    int finished = a->pos >= a->total || (a->pos >= end && !(a->has_loop && a->loop_num != 0));
    if (samples_p) mem_w32(samples_p, n);
    if (finish_p) mem_w32(finish_p, finished ? 1 : 0);
    if (remain_p) mem_w32(remain_p, 0xFFFFFFFFu);       /* whole file is in memory */
    RET(0);
}

static void h_GetMaxSample(Ctx *c) {
    if (!get(c, A(0))) return;
    if (A(1)) mem_w32(A(1), FRAME);
    RET(0);
}
static void h_SetLoopNum(Ctx *c) {
    Atrac *a = get(c, A(0));
    if (!a) return;
    a->loop_num = AS(1);
    RET(0);
}
static void h_ReleaseAtracID(Ctx *c) {
    Atrac *a = get(c, A(0));
    if (!a) return;
    if (a->fp) fclose(a->fp);
    free(a->wav);
    memset(a, 0, sizeof *a);
    RET(0);
}
static void h_Reinit(Ctx *c) { RET(0); }

const HleEntry hle_atrac[] = {
    { "sceAtracSetDataAndGetID", h_SetDataAndGetID },
    { "sceAtracDecodeData", h_DecodeData },
    { "sceAtracGetMaxSample", h_GetMaxSample },
    { "sceAtracSetLoopNum", h_SetLoopNum },
    { "sceAtracReleaseAtracID", h_ReleaseAtracID },
    { "sceAtracReinit", h_Reinit },
    { NULL, NULL }
};
