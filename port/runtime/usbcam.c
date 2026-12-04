/* PSP camera (Go!Cam over USB) + MJPEG decoder HLE, backed by the 3DS outer camera.
 *
 * The PSP camera delivers JPEG frames that the game decodes with
 * sceJpegDecodeMJpegYCbCr (-> Y, Cb, Cr planes) and sceJpegMJpegCsc (-> RGBA).
 * Encoding and decoding JPEG on the 3DS would be wasted work, so:
 *   - sceUsbCamReadVideoFrame writes a tiny placeholder JPEG into the game's buffer
 *   - sceJpegDecodeMJpegYCbCr fills real Y/Cb/Cr planes from the latest 3DS
 *     camera frame (YUV 4:2:2), resampled to the resolution the game asked for
 *   - sceJpegMJpegCsc converts those planes to RGBA exactly like a JPEG decoder would
 * The Y plane is real camera luminance, which is what AR marker detection reads.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_FEATURE_SIMD32)
#include <arm_acle.h>
#endif
#include "runtime.h"
#include "gpu.h"

static const uint16_t res_w[9] = { 160, 176, 320, 352, 640, 1024, 1280, 480, 360 };
static const uint16_t res_h[9] = { 120, 144, 240, 288, 480, 768, 960, 272, 272 };

static int usb_started, usb_active, cam_running;
static uint32_t cam_w = 320, cam_h = 240, frame_size;
static uint8_t *yuyv;                   /* latest host camera frame (YUYV) */
static int yuyv_w, yuyv_h;
static uint32_t ycc_gen;                /* bumped by every DecodeMJpegYCbCr (Csc reuse check) */

/* ------------------------------------------------------------------ USB */
static void h_UsbStart(Ctx *c) { usb_started = 1; RET(0); }
static void h_UsbStop(Ctx *c) { usb_started = 0; RET(0); }
static void h_UsbActivate(Ctx *c) { usb_active = 1; RET(0); }
static void h_UsbDeactivate(Ctx *c) { usb_active = 0; RET(0); }
static void h_UsbGetState(Ctx *c) {
    /* activated | cable connected | connection established, once the camera driver is up */
    RET(usb_started ? (usb_active ? 0x222u : 0x220u) : 0x200u);
}

/* ------------------------------------------------------------------ camera */
static void h_CamSetupVideo(Ctx *c) {
    uint32_t p = A(0);
    uint32_t res = mem_r32(p + 4);
    if (res < 9) { cam_w = res_w[res]; cam_h = res_h[res]; }
    frame_size = mem_r32(p + 36);
    rt_log("usbcam: setup video %ux%u (res %u), framesize %u, framerate %u",
           (unsigned)cam_w, (unsigned)cam_h, (unsigned)res, (unsigned)frame_size, (unsigned)mem_r32(p + 8));
    RET(0);
}
static void h_CamStartVideo(Ctx *c) {
    if (!cam_running) { cam_running = plat_camera_start(cam_w, cam_h); gpu_camera_started(); }
    RET(0);
}
static void h_CamStopVideo(Ctx *c) {
    if (cam_running) plat_camera_stop();
    cam_running = 0;
    RET(0);
}
static void h_CamAutoReverse(Ctx *c) { RET(0); }

/* placeholder JPEG: SOI, a COM segment naming the frame, EOI */
static uint32_t write_fake_jpeg(uint32_t buf, uint32_t cap) {
    static const uint8_t jpg[] = { 0xFF, 0xD8, 0xFF, 0xFE, 0x00, 0x08, '3', 'D', 'S', 'C', 'A', 'M', 0xFF, 0xD9 };
    uint32_t n = sizeof jpg;
    if (cap < n || !guest_valid(buf, n)) return 0;
    memcpy(gptr(buf), jpg, n);
    return 0x1000 < cap ? 0x1000 : cap;        /* report a plausible frame size */
}
static uint32_t last_frame_len;
static void h_CamReadVideoFrame(Ctx *c) {
    last_frame_len = write_fake_jpeg(A(0), A(1));
    RET(0);
}
static void h_CamPollReadVideoFrameEnd(Ctx *c) { RET(last_frame_len); }

/* microphone: the 3DS mic. sceUsbCamReadMic(buf, size) starts an asynchronous read
 * of size bytes (16-bit mono at the SetupMic rate); the game polls the length read so
 * far or waits for the end. The read completes after the time those samples take and
 * is then filled with the newest mic audio. */
static uint32_t mic_freq = 11025, mic_buf, mic_req, mic_complete = 1, mic_started;
static uint64_t mic_t0;
static void mic_fill(void) {
    if (mic_req && guest_valid(mic_buf, mic_req)) plat_mic_read((int16_t *)gptr(mic_buf), (int)(mic_req / 2), (int)mic_freq);
    mic_complete = 1;
}
static uint64_t mic_req_us(void) { return (uint64_t)(mic_req / 2) * 1000000u / mic_freq; }
static uint32_t mic_progress(void) {
    if (mic_complete) return mic_req;
    uint64_t el = plat_time_us() - mic_t0;
    if (el >= mic_req_us()) { mic_fill(); return mic_req; }
    return (uint32_t)(el * mic_freq / 1000000u) * 2;
}
static void h_CamSetupMic(Ctx *c) {
    uint32_t p = A(0);
    /* this game fills words 1-3 with 0 and the sample rate (11025) in word 4 */
    if (guest_valid(p, 20)) {
        uint32_t f = mem_r32(p + 16);
        mic_freq = (f == 44100 || f == 22050 || f == 11025) ? f : 11025;
        rt_log("usbcam: setup mic %08X %u %u, frequency %u -> %u Hz", (unsigned)mem_r32(p),
               (unsigned)mem_r32(p + 4), (unsigned)mem_r32(p + 8), (unsigned)f, (unsigned)mic_freq);
    }
    RET(0);
}
static void h_CamStartMic(Ctx *c) { if (!mic_started) mic_started = plat_mic_start(); RET(0); }
static void h_CamStopMic(Ctx *c) {
    if (mic_started) plat_mic_stop();
    mic_started = 0; mic_complete = 1;
    RET(0);
}
static void h_CamReadMic(Ctx *c) {
    if (!mic_started) mic_started = plat_mic_start();
    mic_buf = A(0); mic_req = A(1) & ~1u;
    mic_t0 = plat_time_us(); mic_complete = 0;
    RET(0);
}
static void h_CamWaitReadMicEnd(Ctx *c) {
    if (!mic_complete) {
        uint64_t el = plat_time_us() - mic_t0, need = mic_req_us();
        if (el < need) kernel_delay(c, need - el, 0);
        mic_fill();
    }
    RET(mic_req);
}
static void h_CamPollReadMicEnd(Ctx *c) { RET(mic_progress()); }
static void h_CamGetMicDataLength(Ctx *c) { RET(mic_progress()); }

/* ------------------------------------------------------------------ MJPEG */
static void h_JpegZero(Ctx *c) { RET(0); }

/* Y plane (w*h), then Cb and Cr planes (w/2 * h/2 each); returns (w << 16) | h */
static void h_JpegDecodeMJpegYCbCr(Ctx *c) {
    ycc_gen++;
    uint32_t out = A(2), cap = A(3);
    uint32_t w = cam_w, h = cam_h;
    uint32_t need = w * h + 2 * (w / 2) * (h / 2);
    if (!guest_valid(out, need) || cap < need) { RET(0x80650051u); return; }
    uint8_t *Y = gptr(out), *Cb = Y + w * h, *Cr = Cb + (w / 2) * (h / 2);
    if (!yuyv) yuyv = malloc(640 * 480 * 2);
    int fw = 0, fh = 0;
    if (!cam_running || !plat_camera_frame(yuyv, &fw, &fh)) {
        memset(Y, 16, w * h);                   /* no frame: black */
        memset(Cb, 128, 2 * (w / 2) * (h / 2));
        RET((w << 16) | h);
        return;
    }
    yuyv_w = fw; yuyv_h = fh;
    /* nearest-neighbour resample; column offsets computed once (the ARM11 has no divider) */
    static uint16_t sxo[1280];
    static uint32_t tab_w, tab_fw;
    if (tab_w != w || tab_fw != (uint32_t)fw) {
        for (uint32_t x = 0; x < w && x < 1280; x++) sxo[x] = (uint16_t)((x * (uint32_t)fw / w) * 2);
        tab_w = w; tab_fw = (uint32_t)fw;
    }
    const uint32_t cw = w / 2;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = yuyv + (y * (uint32_t)fh / h) * (uint32_t)fw * 2;
        uint8_t *yo = Y + y * w;
        for (uint32_t x = 0; x < w; x++) yo[x] = row[sxo[x]];
        if (!(y & 1)) {
            uint8_t *cbo = Cb + (y / 2) * cw, *cro = Cr + (y / 2) * cw;
            for (uint32_t x = 0; x < cw; x++) {
                uint32_t px = sxo[2 * x] & ~3u;        /* YUYV pair: Y0 U Y1 V */
                cbo[x] = row[px + 1];
                cro[x] = row[px + 3];
            }
        }
    }
    RET((w << 16) | h);
}

/* YCbCr planes -> RGBA8888 image with row stride bufw (JPEG full-range BT.601).
 * Per chroma sample the three channel offsets come from tables and are split into
 * positive and negative byte lanes; each pixel is then Y*0x010101 plus/minus those
 * with the ARMv6 saturating byte instructions (no per-channel clamping).
 * The game converts every camera frame twice, into both display buffers: the second
 * call copies the first result when the source frame and the first buffer are unchanged. */
static int16_t t_r[256], t_gb[256], t_gr[256], t_b[256];
static struct { uint32_t img, ycc, wh, bufw, gen, sum; int valid; } last_csc;

static inline uint32_t sat_add_sub(uint32_t a, uint32_t pos, uint32_t neg) {
#if defined(__ARM_FEATURE_SIMD32)
    return __uqsub8(__uqadd8(a, pos), neg);
#else
    uint32_t r = 0;
    for (int i = 0; i < 24; i += 8) {
        int v = (int)((a >> i) & 255) + (int)((pos >> i) & 255) - (int)((neg >> i) & 255);
        r |= (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << i;
    }
    return r;
#endif
}

static uint32_t sample_sum(uint32_t img, uint32_t bufw, uint32_t w, uint32_t h) {
    const uint32_t *p = gptr(img);
    uint32_t s = 0;
    for (uint32_t y = 0; y < h; y += 17) for (uint32_t x = 0; x < w; x += 13) s = s * 31 + p[y * bufw + x];
    return s;
}

static void h_JpegMJpegCsc(Ctx *c) {
    uint32_t img = A(0), ycc = A(1), wh = A(2), bufw = A(3);
    static uint32_t n_calls, n_copies;
    if (++n_calls % 300 == 0) rt_log("camera: %u colour conversions, %u served by copying the other buffer", n_calls, n_copies);
    uint32_t w = wh >> 16, h = wh & 0xFFFF;
    if (!w || !h || !guest_valid(img, bufw * h * 4) || !guest_valid(ycc, w * h)) { RET(0x80650051u); return; }
    if (last_csc.valid && last_csc.ycc == ycc && last_csc.wh == wh && last_csc.bufw == bufw &&
        last_csc.gen == ycc_gen && last_csc.img != img &&
        sample_sum(last_csc.img, bufw, w, h) == last_csc.sum) {
        uint32_t *dst = gptr(img);
        const uint32_t *src = gptr(last_csc.img);
        for (uint32_t y = 0; y < h; y++) memcpy(dst + y * bufw, src + y * bufw, w * 4);
        n_copies++;
        if ((img & 0x1F000000u) == 0x04000000u) gpu_mark_cpu_write(img);
        RET(0);
        return;
    }
    if (!t_b[255]) for (int i = 0; i < 256; i++) {
        int v = i - 128;
        t_r[i] = (int16_t)((91881 * v) >> 16);
        t_gb[i] = (int16_t)(-((22554 * v) >> 16));
        t_gr[i] = (int16_t)(-((46802 * v) >> 16));
        t_b[i] = (int16_t)((116130 * v) >> 16);
    }
    const uint8_t *Y = gptr(ycc), *Cb = Y + w * h, *Cr = Cb + (w / 2) * (h / 2);
    /* 4:2:0: one chroma sample covers 2x2 pixels, so rows go in pairs */
    for (uint32_t y = 0; y < h; y += 2) {
        uint32_t *o0 = (uint32_t *)gptr(img + y * bufw * 4);
        uint32_t *o1 = y + 1 < h ? o0 + bufw : o0;
        const uint8_t *y0 = Y + y * w, *y1 = y + 1 < h ? y0 + w : y0;
        const uint8_t *cbr = Cb + (y / 2) * (w / 2), *crr = Cr + (y / 2) * (w / 2);
        uint32_t x = 0;
        for (; x + 1 < w; x += 2) {
            int cb = cbr[x / 2], cr = crr[x / 2];
            int r = t_r[cr], g = t_gb[cb] + t_gr[cr], b = t_b[cb];
            uint32_t pos = (uint32_t)(r > 0 ? r : 0) | (uint32_t)(g > 0 ? g : 0) << 8 | (uint32_t)(b > 0 ? b : 0) << 16;
            uint32_t neg = (uint32_t)(r < 0 ? -r : 0) | (uint32_t)(g < 0 ? -g : 0) << 8 | (uint32_t)(b < 0 ? -b : 0) << 16;
            o0[x]     = 0xFF000000u | sat_add_sub(y0[x] * 0x010101u, pos, neg);
            o0[x + 1] = 0xFF000000u | sat_add_sub(y0[x + 1] * 0x010101u, pos, neg);
            o1[x]     = 0xFF000000u | sat_add_sub(y1[x] * 0x010101u, pos, neg);
            o1[x + 1] = 0xFF000000u | sat_add_sub(y1[x + 1] * 0x010101u, pos, neg);
        }
        if (x < w) {           /* odd width: last column */
            int cb = cbr[x / 2], cr = crr[x / 2];
            int r = t_r[cr], g = t_gb[cb] + t_gr[cr], b = t_b[cb];
            uint32_t pos = (uint32_t)(r > 0 ? r : 0) | (uint32_t)(g > 0 ? g : 0) << 8 | (uint32_t)(b > 0 ? b : 0) << 16;
            uint32_t neg = (uint32_t)(r < 0 ? -r : 0) | (uint32_t)(g < 0 ? -g : 0) << 8 | (uint32_t)(b < 0 ? -b : 0) << 16;
            o0[x] = 0xFF000000u | sat_add_sub(y0[x] * 0x010101u, pos, neg);
            o1[x] = 0xFF000000u | sat_add_sub(y1[x] * 0x010101u, pos, neg);
        }
    }
    last_csc.img = img; last_csc.ycc = ycc; last_csc.wh = wh; last_csc.bufw = bufw; last_csc.gen = ycc_gen;
    last_csc.sum = sample_sum(img, bufw, w, h); last_csc.valid = 1;
    if ((img & 0x1F000000u) == 0x04000000u) gpu_mark_cpu_write(img);   /* straight into VRAM */
    RET(0);
}

const HleEntry hle_cam[] = {
    { "sceUsbStart", h_UsbStart },
    { "sceUsbStop", h_UsbStop },
    { "sceUsbActivate", h_UsbActivate },
    { "sceUsbDeactivate", h_UsbDeactivate },
    { "sceUsbGetState", h_UsbGetState },
    { "sceUsbCamSetupVideo", h_CamSetupVideo },
    { "sceUsbCamStartVideo", h_CamStartVideo },
    { "sceUsbCamStopVideo", h_CamStopVideo },
    { "sceUsbCamAutoImageReverseSW", h_CamAutoReverse },
    { "sceUsbCamReadVideoFrame", h_CamReadVideoFrame },
    { "sceUsbCamPollReadVideoFrameEnd", h_CamPollReadVideoFrameEnd },
    { "sceUsbCamSetupMic", h_CamSetupMic },
    { "sceUsbCamStartMic", h_CamStartMic },
    { "sceUsbCamStopMic", h_CamStopMic },
    { "sceUsbCamReadMic", h_CamReadMic },
    { "sceUsbCamWaitReadMicEnd", h_CamWaitReadMicEnd },
    { "sceUsbCamPollReadMicEnd", h_CamPollReadMicEnd },
    { "sceUsbCamGetMicDataLength", h_CamGetMicDataLength },
    { "sceJpegInitMJpeg", h_JpegZero },
    { "sceJpegFinishMJpeg", h_JpegZero },
    { "sceJpegCreateMJpeg", h_JpegZero },
    { "sceJpegDeleteMJpeg", h_JpegZero },
    { "sceJpegDecodeMJpegYCbCr", h_JpegDecodeMJpegYCbCr },
    { "sceJpegMJpegCsc", h_JpegMJpegCsc },
    { NULL, NULL }
};
