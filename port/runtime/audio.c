/* sceAudio HLE.
 * Timing: blocking outputs take as long as the samples would play, which is
 * what paces the game's audio threads (unchanged from the first version).
 * Sound: every output call converts the PSP buffer to stereo s16 (with channel
 * volume) and appends it to that channel's ring; the host audio thread calls
 * audio_mix() to sum all rings into the 3DS DSP stream. */
#include "runtime.h"

#define NCH 9                 /* 8 normal channels + the Output2/SRC channel */
#define RING 16384            /* stereo frames per channel (~370 ms) */

typedef struct {
    int reserved;
    uint32_t samples, format;   /* format 0 = stereo, 0x10 = mono */
    uint64_t busy_until;
    int16_t ring[RING * 2];
    volatile uint32_t rd, wr;   /* single writer (guest) / single reader (mixer) */
} Chan;
static Chan ch[NCH];

static uint64_t dur_us(uint32_t samples) { return (uint64_t)samples * 1000000u / 44100u; }

static void push(Chan *h, uint32_t buf, int lvol, int rvol) {
    uint32_t n = h->samples, stereo = h->format != 0x10;
    if (!buf || !guest_valid(buf, n * (stereo ? 4 : 2))) return;
    const int16_t *src = gptr(buf);
    uint32_t wr = h->wr, rd = h->rd;
    for (uint32_t i = 0; i < n; i++) {
        if (((wr + 1) % RING) == rd) break;              /* full: drop the rest */
        int l = stereo ? src[2 * i] : src[i], r = stereo ? src[2 * i + 1] : src[i];
        h->ring[2 * wr] = (int16_t)((l * lvol) >> 15);
        h->ring[2 * wr + 1] = (int16_t)((r * rvol) >> 15);
        wr = (wr + 1) % RING;
    }
    h->wr = wr;
}

/* called on the host audio thread: mix `frames` stereo frames from all channels */
void audio_mix(int16_t *out, int frames) {
    for (int i = 0; i < frames; i++) {
        int l = 0, r = 0;
        for (int c = 0; c < NCH; c++) {
            Chan *h = &ch[c];
            if (h->rd == h->wr) continue;
            l += h->ring[2 * h->rd];
            r += h->ring[2 * h->rd + 1];
            h->rd = (h->rd + 1) % RING;
        }
        out[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        out[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}

/* queue one buffer; blocking calls wait while more than one buffer is queued.
 * A NULL buffer queues nothing: games call the blocking output with NULL right after
 * a non-blocking one, just to wait for room (the movie player does this). Counting it
 * as a buffer made movie audio, and so the whole movie, play at half speed. */
static void output(Ctx *c, int n, int blocking, uint32_t buf) {
    Chan *h = &ch[n];
    uint64_t now = kernel_time_us();
    if (h->busy_until < now) h->busy_until = now;
    uint64_t d = dur_us(h->samples);
    if (blocking && h->busy_until > now + d) kernel_delay(c, h->busy_until - now - d, 0);
    if (buf) h->busy_until += d;
}

static void h_ChReserve(Ctx *c) {
    int n = AS(0);
    if (n < 0) { for (n = 7; n >= 0 && ch[n].reserved; n--) ; }
    if (n < 0 || n >= 8 || ch[n].reserved) { RET(0x80260002u); return; }
    ch[n].reserved = 1; ch[n].samples = A(1); ch[n].format = A(2); ch[n].busy_until = 0;
    RET(n);
}
static void h_ChRelease(Ctx *c) { if (A(0) < 8) ch[A(0)].reserved = 0; RET(0); }
static void h_OutputBlocking(Ctx *c) {
    if (A(0) >= 8 || !ch[A(0)].reserved) { RET(0x80260008u); return; }
    push(&ch[A(0)], A(2), AS(1), AS(1));
    output(c, AS(0), 1, A(2));
    RET(ch[A(0)].samples);
}
static void h_OutputPanned(Ctx *c) {
    if (A(0) >= 8 || !ch[A(0)].reserved) { RET(0x80260008u); return; }
    push(&ch[A(0)], A(3), AS(1), AS(2));
    output(c, AS(0), 0, A(3));
    RET(ch[A(0)].samples);
}
static void h_OutputPannedBlocking(Ctx *c) {
    if (A(0) >= 8 || !ch[A(0)].reserved) { RET(0x80260008u); return; }
    push(&ch[A(0)], A(3), AS(1), AS(2));
    output(c, AS(0), 1, A(3));
    RET(ch[A(0)].samples);
}
static void h_GetChannelRestLength(Ctx *c) {
    if (A(0) >= 8) { RET(0x80260008u); return; }
    uint64_t now = kernel_time_us();
    RET(ch[A(0)].busy_until > now ? (uint32_t)((ch[A(0)].busy_until - now) * 44100u / 1000000u) : 0);
}
static void h_ChangeChannelConfig(Ctx *c) { if (A(0) < 8) ch[A(0)].format = A(1); RET(0); }
static void h_SetChannelDataLen(Ctx *c) { if (A(0) < 8) ch[A(0)].samples = A(1); RET(0); }
static void h_Zero(Ctx *c) { RET(0); }
static void h_Output2Reserve(Ctx *c) {
    ch[8].reserved = 1; ch[8].samples = A(0); ch[8].format = 0; ch[8].busy_until = 0;
    RET(0);
}
static void h_Output2Release(Ctx *c) { ch[8].reserved = 0; RET(0); }
static void h_Output2OutputBlocking(Ctx *c) {
    push(&ch[8], A(1), AS(0), AS(0));
    output(c, 8, 1, A(1));
    RET(ch[8].samples);
}

const HleEntry hle_audio[] = {
    { "sceAudioChReserve", h_ChReserve },
    { "sceAudioChRelease", h_ChRelease },
    { "sceAudioOutputBlocking", h_OutputBlocking },
    { "sceAudioOutputPanned", h_OutputPanned },
    { "sceAudioOutputPannedBlocking", h_OutputPannedBlocking },
    { "sceAudioGetChannelRestLength", h_GetChannelRestLength },
    { "sceAudioChangeChannelConfig", h_ChangeChannelConfig },
    { "sceAudioChangeChannelVolume", h_Zero },
    { "sceAudioSetChannelDataLen", h_SetChannelDataLen },
    { "sceAudioOutput2Reserve", h_Output2Reserve },
    { "sceAudioOutput2Release", h_Output2Release },
    { "sceAudioOutput2OutputBlocking", h_Output2OutputBlocking },
    { "sceAudioRoutingSetMode", h_Zero },
    { "sceAudioRoutingSetVolumeMode", h_Zero },
    { NULL, NULL }
};
