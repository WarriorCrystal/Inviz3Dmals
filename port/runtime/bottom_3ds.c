/* Bottom screen (release build): the game's own menu artwork (PIC1.PNG from the disc)
 * below a top bar with the time, date and battery level. Drawn by the CPU into the
 * single-buffered bottom framebuffer, and only when something on it changes. Text uses
 * the console's own system font. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "runtime.h"
#include "png.h"
#include "bottom.h"

#define BW 320
#define BH 240
#define BAR_H 26                       /* top bar */
#define ART_Y BAR_H
#define ART_H (BH - ART_Y)              /* PIC1 (480x272) scaled to this height, cropped on the left */

void *io_disc_file(const char *path, uint32_t *size);

static uint8_t *bg;                    /* 320x240 RGB: bars + artwork, built once */
static uint8_t *cv;                    /* 320x240 RGB canvas */
static TGLP_s *tglp;
static CFNT_s *font;
static int have_mcu, have_ptm, active;
static char shown[200];

/* ------------------------------------------------------------------ canvas */
static inline void blend(int x, int y, int r, int g, int b, int a) {
    if ((unsigned)x >= BW || (unsigned)y >= BH || a <= 0) return;
    uint8_t *p = cv + (y * BW + x) * 3;
    if (a >= 255) { p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; return; }
    p[0] = (uint8_t)(p[0] + ((r - p[0]) * a) / 255);
    p[1] = (uint8_t)(p[1] + ((g - p[1]) * a) / 255);
    p[2] = (uint8_t)(p[2] + ((b - p[2]) * a) / 255);
}

static void rect(int x0, int y0, int w, int h, int r, int g, int b, int a) {
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++) blend(x, y, r, g, b, a);
}

/* ------------------------------------------------------------------ system font */
/* Glyph sheets are 4-bit alpha GPU textures: 8x8 tiles with Morton-ordered texels, rows
 * stored bottom-up (the GPU's v = 0 is the picture's bottom). */
static int texel(const uint8_t *sheet, int x, int y) {
    const int W = tglp->sheetWidth, H = tglp->sheetHeight;
    if ((unsigned)x >= (unsigned)W || (unsigned)y >= (unsigned)H) return 0;
    int r = H - 1 - y;
    int tile = (r >> 3) * (W >> 3) + (x >> 3);
    int tx = x & 7, ty = r & 7;
    int m = (tx & 1) | (ty & 1) << 1 | (tx & 2) << 1 | (ty & 2) << 2 | (tx & 4) << 2 | (ty & 4) << 3;
    int i = tile * 64 + m;
    int v = (sheet[i >> 1] >> ((i & 1) * 4)) & 15;
    return v * 17;
}

static uint32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    if (c >= 0xF0) { c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
    else if (c >= 0xE0) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
    else if (c >= 0xC0) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
    *s = (const char *)p;
    return c;
}

static float text_width(const char *s, float sc) {
    if (!font) return 0;
    float w = 0;
    while (*s) {
        int gi = fontGlyphIndexFromCodePoint(font, utf8_next(&s));
        w += fontGetCharWidthInfo(font, gi)->charWidth * sc;
    }
    return w;
}

/* draw a line of text with its baseline at y; a soft dark shadow keeps it readable on art */
static void text(float x, int y, const char *s, float sc, int r, int g, int b) {
    if (!font) return;
    const float inv = 1.0f / sc;
    const int ch = tglp->cellHeight;
    while (*s) {
        int gi = fontGlyphIndexFromCodePoint(font, utf8_next(&s));
        charWidthInfo_s *cw = fontGetCharWidthInfo(font, gi);
        fontGlyphPos_s gp;
        fontCalcGlyphPos(&gp, font, gi, 0, 1.0f, 1.0f);
        const uint8_t *sheet = fontGetGlyphSheetTex(font, gp.sheetIndex);
        int sx0 = (int)(gp.texcoord.left * tglp->sheetWidth + 0.5f);
        int sy0 = (int)((1.0f - gp.texcoord.top) * tglp->sheetHeight + 0.5f);
        int gw = cw->glyphWidth;
        const int sy1 = sy0 + ch - 1;          /* the cell's rows run upward in the sheet */
        int ox = (int)(x + cw->left * sc), oy = (int)(y - tglp->baselinePos * sc);
        int dw = (int)(gw * sc + 1.5f), dh = (int)(ch * sc + 1.5f);
        for (int pass = 0; pass < 2; pass++) {             /* shadow, then the glyph */
            int off = pass ? 0 : 1, cr = pass ? r : 0, cg = pass ? g : 8, cb = pass ? b : 30;
            for (int dy = 0; dy < dh; dy++) {
                float fy = (dy + 0.5f) * inv - 0.5f;
                int y0 = (int)(fy + 1.0f) - 1;
                float wy = fy - y0;
                for (int dx = 0; dx < dw; dx++) {
                    float fx = (dx + 0.5f) * inv - 0.5f;
                    int x0 = (int)(fx + 1.0f) - 1;
                    float wx = fx - x0;
                    int a00 = x0 >= 0 && y0 >= 0 && x0 < gw && y0 < ch ? texel(sheet, sx0 + x0, sy1 - y0) : 0;
                    int a10 = x0 + 1 < gw && y0 >= 0 && y0 < ch ? texel(sheet, sx0 + x0 + 1, sy1 - y0) : 0;
                    int a01 = x0 >= 0 && y0 + 1 < ch && x0 < gw ? texel(sheet, sx0 + x0, sy1 - y0 - 1) : 0;
                    int a11 = x0 + 1 < gw && y0 + 1 < ch ? texel(sheet, sx0 + x0 + 1, sy1 - y0 - 1) : 0;
                    float a = (a00 * (1 - wx) + a10 * wx) * (1 - wy) + (a01 * (1 - wx) + a11 * wx) * wy;
                    blend(ox + dx + off, oy + dy + off, cr, cg, cb, (int)(pass ? a : a * 0.6f));
                }
            }
        }
        x += cw->charWidth * sc;
    }
}

/* ------------------------------------------------------------------ background */
static void build_background(void) {
    bg = malloc(BW * BH * 3);
    cv = malloc(BW * BH * 3);
    if (!bg || !cv) return;
    /* top bar (and the fallback background): deep blue, a shade darker than the artwork */
    for (int y = 0; y < BH; y++) {
        int t = y < ART_Y ? y : ART_Y;
        for (int x = 0; x < BW; x++) {
            uint8_t *p = bg + (y * BW + x) * 3;
            p[0] = (uint8_t)(10 + t / 3); p[1] = (uint8_t)(32 + t / 2); p[2] = (uint8_t)(92 + t);
        }
    }
    uint32_t size = 0;
    uint8_t *png = io_disc_file("PSP_GAME/PIC1.PNG", &size);
    int w = 0, h = 0;
    uint8_t *art = png ? png_decode_rgb(png, size, &w, &h) : NULL;
    free(png);
    if (art) {
        /* scale to the space below the bar (bilinear), keeping the right side with the logo */
        const float sc = (float)ART_H / h, off = w * sc - BW > 0 ? w * sc - BW : 0;
        for (int y = 0; y < ART_H; y++) {
            float fy = (y + 0.5f) / sc - 0.5f;
            int y0 = fy < 0 ? 0 : (int)fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
            float wy = fy - y0; if (wy < 0) wy = 0;
            for (int x = 0; x < BW; x++) {
                float fx = (x + off + 0.5f) / sc - 0.5f;
                int x0 = fx < 0 ? 0 : (int)fx, x1 = x0 + 1 < w ? x0 + 1 : x0;
                float wx = fx - x0; if (wx < 0) wx = 0;
                for (int c = 0; c < 3; c++) {
                    float v = (art[(y0 * w + x0) * 3 + c] * (1 - wx) + art[(y0 * w + x1) * 3 + c] * wx) * (1 - wy)
                            + (art[(y1 * w + x0) * 3 + c] * (1 - wx) + art[(y1 * w + x1) * 3 + c] * wx) * wy;
                    bg[((ART_Y + y) * BW + x) * 3 + c] = (uint8_t)(v + 0.5f);
                }
            }
        }
        free(art);
    } else {
        rt_log("bottom: no PIC1.PNG artwork, plain background");
    }
    /* thin light edge between the bar and the picture */
    for (int x = 0; x < BW; x++) {
        uint8_t *a = bg + ((ART_Y - 1) * BW + x) * 3;
        a[0] = 90; a[1] = 160; a[2] = 255;
    }
}

/* ------------------------------------------------------------------ state */
static int battery(int *charging) {
    u8 pct = 0, lvl = 0, chg = 0;
    *charging = have_ptm && R_SUCCEEDED(PTMU_GetBatteryChargeState(&chg)) && chg;
    if (have_mcu && R_SUCCEEDED(MCUHWC_GetBatteryLevel(&pct))) return pct > 100 ? 100 : pct;
    if (have_ptm && R_SUCCEEDED(PTMU_GetBatteryLevel(&lvl))) return -1 - lvl;    /* 0..5, no percentage */
    return -100;
}

/* ------------------------------------------------------------------ draw */
static void present(void) {
    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);     /* 240 x 320, rotated */
    for (int x = 0; x < BW; x++) {
        u8 *col = fb + x * fw * 3;
        for (int y = 0; y < BH; y++) {
            const uint8_t *p = cv + (y * BW + x) * 3;
            u8 *d = col + (fw - 1 - y) * 3;
            d[0] = p[2]; d[1] = p[1]; d[2] = p[0];
        }
    }
    GSPGPU_FlushDataCache(fb, (u32)fw * fh * 3);
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
}

static void draw(const char *clock, const char *date, int pct, int charging) {
    memcpy(cv, bg, BW * BH * 3);
    text(10, 19, clock, 0.62f, 255, 255, 255);
    text(12 + text_width(clock, 0.62f) + 6, 19, date, 0.5f, 170, 205, 255);
    /* battery: outline, fill, tip, then the percentage to its left */
    int bx = BW - 40, by = 7, bwid = 28, bht = 13;
    rect(bx, by, bwid, 1, 220, 235, 255, 255); rect(bx, by + bht - 1, bwid, 1, 220, 235, 255, 255);
    rect(bx, by, 1, bht, 220, 235, 255, 255); rect(bx + bwid - 1, by, 1, bht, 220, 235, 255, 255);
    rect(bx + bwid, by + 4, 2, bht - 8, 220, 235, 255, 255);
    int frac = pct >= 0 ? pct : pct >= -6 ? (-1 - pct) * 20 : 0;
    int fill = (bwid - 4) * frac / 100;
    int low = frac <= 15 && !charging;
    rect(bx + 2, by + 2, fill, bht - 4, charging ? 90 : low ? 255 : 120, charging ? 230 : low ? 80 : 220,
         charging ? 120 : low ? 60 : 255, 255);
    if (pct >= 0) {
        char t[8];
        snprintf(t, sizeof t, "%d%%", pct);
        text(bx - 6 - text_width(t, 0.5f), 18, t, 0.5f, 220, 235, 255);
    } else if (charging) {
        text(bx - 6 - text_width("+", 0.5f), 18, "+", 0.5f, 120, 240, 150);
    }
    present();
}

/* ------------------------------------------------------------------ public */
void bottom_clear(void) {
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);
    memset(fb, 0, (size_t)fw * fh * 3);
    GSPGPU_FlushDataCache(fb, (u32)fw * fh * 3);
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
}

void bottom_start(void) {
    if (R_SUCCEEDED(fontEnsureMapped())) {
        font = fontGetSystemFont();
        tglp = font ? fontGetGlyphInfo(font) : NULL;
        if (!tglp || tglp->sheetFmt != GPU_A4) {
            rt_log("bottom: system font sheets in format %d, no text", tglp ? tglp->sheetFmt : -1);
            font = NULL;
        }
    } else {
        rt_log("bottom: no system font, no text");
    }
    have_mcu = R_SUCCEEDED(mcuHwcInit());
    have_ptm = R_SUCCEEDED(ptmuInit());
    build_background();
    active = bg && cv;
    rt_log("bottom: artwork %s, font %s, battery via %s", active ? "ready" : "missing", font ? "ok" : "none",
           have_mcu ? "mcu" : have_ptm ? "ptm" : "nothing");
    bottom_update(1);
}

void bottom_update(int force) {
    if (!active) return;
    static uint64_t last_us;
    uint64_t now_us = plat_time_us();
    if (!force && now_us - last_us < 500000) return;              /* twice a second is plenty */
    last_us = now_us;
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);                                          /* the 3DS clock is local time */
    static const char *wd[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *mo[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char clock[8], date[24], key[sizeof shown];
    snprintf(clock, sizeof clock, "%02d:%02d", tm.tm_hour, tm.tm_min);
    snprintf(date, sizeof date, "%s %d %s", wd[tm.tm_wday % 7], tm.tm_mday, mo[tm.tm_mon % 12]);
    int charging = 0, pct = battery(&charging);
    snprintf(key, sizeof key, "%s|%s|%d|%d", clock, date, pct, charging);
    if (!force && !strcmp(key, shown)) return;
    strcpy(shown, key);
    draw(clock, date, pct, charging);
}

void bottom_stop(void) {
    if (!active) return;
    active = 0;
    if (have_mcu) mcuHwcExit();
    if (have_ptm) ptmuExit();
}
