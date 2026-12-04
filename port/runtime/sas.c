/* sceSasCore HLE: the PSP's software voice mixer (sound effects).
 *
 * Up to 32 voices, each VAG ADPCM or 16-bit PCM, resampled by pitch
 * (0x1000 = 1.0 at 44.1 kHz), with left/right volume (0..0x1000) and a
 * simplified envelope: full level on key-on, linear release on key-off.
 * __sceSasCore writes `grain` stereo s16 frames; __sceSasCoreWithMix adds the
 * voices into an existing buffer. Reverb calls are accepted and ignored.
 *
 * VAG format: 16-byte blocks, byte 0 = shift | predictor << 4, byte 1 = flags
 * (1 = end of data, 2 = loop back to loop start, 4 = loop start), then 28
 * 4-bit samples. Predictor coefficients are the standard PSX/PSP ADPCM table.
 */
#include "runtime.h"

#define MAX_VOICES 32
#define ENV_MAX 0x40000000

enum { V_NONE, V_VAG, V_PCM, V_NOISE };

typedef struct {
    int type;
    uint32_t addr, size;        /* VAG: bytes; PCM: samples */
    int loop;                   /* VAG: honour loop flags; PCM: loop position or -1 */
    int on, ended, paused, releasing;
    uint32_t pitch;
    int lvol, rvol;
    int32_t env, release_step;
    /* decoder state */
    uint32_t blk, loop_blk;
    int16_t dec[28];
    int dec_pos, dec_len, finished;
    int32_t s1, s2;
    uint32_t pcm_pos;
    uint32_t frac;
    int16_t cur;
    uint32_t noise;
} Voice;

static Voice voices[MAX_VOICES];
static uint32_t grain = 256, out_mode;

static const int vag_coef[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };

static void vag_block(Voice *v) {
    if (v->finished || v->blk + 16 > v->size) { v->finished = 1; v->dec_len = 0; return; }
    const uint8_t *b = gptr(v->addr + v->blk);
    int shift = b[0] & 15, pred = b[0] >> 4, flags = b[1];
    if (pred > 4) pred = 0;
    if (flags == 7) { v->finished = 1; v->dec_len = 0; return; }   /* terminator block */
    if (flags & 4) v->loop_blk = v->blk;
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int s = (int16_t)(nib << 12) >> shift;
        s += (v->s1 * vag_coef[pred][0] + v->s2 * vag_coef[pred][1]) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->s2 = v->s1;
        v->s1 = s;
        v->dec[i] = (int16_t)s;
    }
    v->dec_len = 28;
    v->dec_pos = 0;
    v->blk += 16;
    if (flags & 1) {
        if ((flags & 2) && v->loop) v->blk = v->loop_blk;
        else v->blk = v->size;            /* play this block, then stop */
    }
}

/* next source sample of a voice; sets finished at the end of the data */
static int16_t next_sample(Voice *v) {
    switch (v->type) {
    case V_VAG:
        if (v->dec_pos >= v->dec_len) vag_block(v);
        if (v->dec_pos >= v->dec_len) return 0;
        return v->dec[v->dec_pos++];
    case V_PCM: {
        if (v->pcm_pos >= v->size) {
            if (v->loop >= 0 && (uint32_t)v->loop < v->size) v->pcm_pos = (uint32_t)v->loop;
            else { v->finished = 1; return 0; }
        }
        return (int16_t)mem_r16(v->addr + 2 * v->pcm_pos++);
    }
    case V_NOISE:
        v->noise = v->noise * 1103515245u + 12345u;
        return (int16_t)(v->noise >> 16);
    default:
        return 0;
    }
}

static void mix_voices(int32_t *acc, uint32_t frames) {
    for (int n = 0; n < MAX_VOICES; n++) {
        Voice *v = &voices[n];
        if (!v->on || v->paused || v->type == V_NONE) continue;
        for (uint32_t i = 0; i < frames; i++) {
            v->frac += v->pitch;
            while (v->frac >= 0x1000) { v->cur = next_sample(v); v->frac -= 0x1000; }
            if (v->finished && v->dec_pos >= v->dec_len) { v->on = 0; v->ended = 1; break; }
            if (v->releasing) {
                v->env -= v->release_step;
                if (v->env <= 0) { v->env = 0; v->on = 0; v->ended = 1; break; }
            }
            int32_t s = (int32_t)(((int64_t)v->cur * (v->env >> 15)) >> 15);
            acc[2 * i] += (s * v->lvol) >> 12;
            acc[2 * i + 1] += (s * v->rvol) >> 12;
        }
    }
}

static Voice *voice(Ctx *c, uint32_t n) {
    if (n >= MAX_VOICES) { RET(0x80420010u); return NULL; }    /* invalid voice */
    return &voices[n];
}

static void reset_decoder(Voice *v) {
    v->blk = v->loop_blk = 0;
    v->dec_pos = v->dec_len = 0;
    v->finished = 0;
    v->s1 = v->s2 = 0;
    v->pcm_pos = 0;
    v->frac = 0;
    v->cur = 0;
}

static void h_Init(Ctx *c) {
    memset(voices, 0, sizeof voices);
    for (int i = 0; i < MAX_VOICES; i++) { voices[i].ended = 1; voices[i].pitch = 0x1000; voices[i].noise = 1; }
    grain = A(1) ? A(1) : 256;
    out_mode = A(3);
    rt_log("sas: init grain %u, %u voices, mode %u, rate %u", (unsigned)grain, (unsigned)A(2),
           (unsigned)A(3), (unsigned)A(4));
    RET(0);
}

static void h_Core(Ctx *c) {
    static int32_t acc[2048 * 2];
    uint32_t n = grain > 2048 ? 2048 : grain;
    memset(acc, 0, n * 8);
    mix_voices(acc, n);
    if (guest_valid(A(1), n * 4)) {
        int16_t *o = gptr(A(1));
        for (uint32_t i = 0; i < 2 * n; i++) o[i] = (int16_t)(acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i]);
    }
    RET(0);
}

static void h_CoreWithMix(Ctx *c) {
    static int32_t acc[2048 * 2];
    uint32_t n = grain > 2048 ? 2048 : grain;
    int lv = AS(2), rv = AS(3);
    if (!guest_valid(A(1), n * 4)) { RET(0); return; }
    int16_t *io = gptr(A(1));
    for (uint32_t i = 0; i < n; i++) {
        acc[2 * i] = (io[2 * i] * lv) >> 12;
        acc[2 * i + 1] = (io[2 * i + 1] * rv) >> 12;
    }
    mix_voices(acc, n);
    for (uint32_t i = 0; i < 2 * n; i++) io[i] = (int16_t)(acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i]);
    RET(0);
}

static void h_SetVoice(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    uint32_t addr = A(2), size = A(3);
    if (!size || !guest_valid(addr, size)) { RET(0x80420014u); return; }
    if (size >= 0x30 && !memcmp(gptr(addr), "VAGp", 4)) { addr += 0x30; size -= 0x30; }
    v->type = V_VAG; v->addr = addr; v->size = size; v->loop = (int)A(4);
    reset_decoder(v);
    RET(0);
}
static void h_SetVoicePCM(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    v->type = V_PCM; v->addr = A(2); v->size = A(3); v->loop = AS(4);
    reset_decoder(v);
    RET(0);
}
static void h_SetNoise(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    v->type = V_NOISE;
    RET(0);
}
static void h_SetPitch(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    v->pitch = A(2) > 0x4000 ? 0x4000 : A(2);
    RET(0);
}
static void h_SetVolume(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    v->lvol = AS(2); v->rvol = AS(3);
    RET(0);
}
static void h_KeyOn(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    reset_decoder(v);
    v->on = 1; v->ended = 0; v->releasing = 0; v->paused = 0;
    v->env = ENV_MAX;
    RET(0);
}
static void h_KeyOff(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    if (v->on) {
        v->releasing = 1;
        v->release_step = ENV_MAX / (44100 / 25);      /* ~40 ms fade */
    }
    RET(0);
}
static void h_GetEndFlag(Ctx *c) {
    uint32_t m = 0;
    for (int i = 0; i < MAX_VOICES; i++) if (!voices[i].on) m |= 1u << i;
    RET(m);
}
static void h_GetPauseFlag(Ctx *c) {
    uint32_t m = 0;
    for (int i = 0; i < MAX_VOICES; i++) if (voices[i].paused) m |= 1u << i;
    RET(m);
}
static void h_SetPause(Ctx *c) {
    for (int i = 0; i < MAX_VOICES; i++) if (A(1) & (1u << i)) voices[i].paused = A(2) != 0;
    RET(0);
}
static void h_GetEnvelopeHeight(Ctx *c) {
    Voice *v = voice(c, A(1));
    if (!v) return;
    RET(v->on ? (uint32_t)v->env : 0);
}
static void h_GetAllEnvelopeHeights(Ctx *c) {
    if (guest_valid(A(1), MAX_VOICES * 4))
        for (int i = 0; i < MAX_VOICES; i++) mem_w32(A(1) + 4 * i, voices[i].on ? (uint32_t)voices[i].env : 0);
    RET(0);
}
static void h_SetGrain(Ctx *c) { grain = A(1) ? A(1) : grain; RET(0); }
static void h_GetGrain(Ctx *c) { RET(grain); }
static void h_SetOutputmode(Ctx *c) { out_mode = A(1); RET(0); }
static void h_GetOutputmode(Ctx *c) { RET(out_mode); }
static void h_Zero(Ctx *c) { RET(0); }

const HleEntry hle_sas[] = {
    { "__sceSasInit", h_Init },
    { "__sceSasCore", h_Core },
    { "__sceSasCoreWithMix", h_CoreWithMix },
    { "__sceSasSetVoice", h_SetVoice },
    { "__sceSasSetVoicePCM", h_SetVoicePCM },
    { "__sceSasSetNoise", h_SetNoise },
    { "__sceSasSetPitch", h_SetPitch },
    { "__sceSasSetVolume", h_SetVolume },
    { "__sceSasSetKeyOn", h_KeyOn },
    { "__sceSasSetKeyOff", h_KeyOff },
    { "__sceSasGetEndFlag", h_GetEndFlag },
    { "__sceSasGetPauseFlag", h_GetPauseFlag },
    { "__sceSasSetPause", h_SetPause },
    { "__sceSasGetEnvelopeHeight", h_GetEnvelopeHeight },
    { "__sceSasGetAllEnvelopeHeights", h_GetAllEnvelopeHeights },
    { "__sceSasSetGrain", h_SetGrain },
    { "__sceSasGetGrain", h_GetGrain },
    { "__sceSasSetOutputmode", h_SetOutputmode },
    { "__sceSasGetOutputmode", h_GetOutputmode },
    { "__sceSasSetADSR", h_Zero },
    { "__sceSasSetADSRmode", h_Zero },
    { "__sceSasSetSimpleADSR", h_Zero },
    { "__sceSasSetSL", h_Zero },
    { "__sceSasRevType", h_Zero },
    { "__sceSasRevParam", h_Zero },
    { "__sceSasRevEVOL", h_Zero },
    { "__sceSasRevVON", h_Zero },
    { NULL, NULL }
};
