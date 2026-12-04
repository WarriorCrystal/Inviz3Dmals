/* Minimal baseline JPEG decoder for pre-converted movie frames.
 * Supports what ffmpeg's MJPEG encoder writes: 8-bit baseline (SOF0), Huffman
 * tables in the stream (DHT), 1 or 3 components with any h/v sampling up to 2x2,
 * optional restart intervals. Output: RGBA8888 (PSP byte order R,G,B,A) or
 * RGB565, written into a caller buffer with a given stride.
 * IDCT: straightforward separable 8-point transform with a fixed-point cosine
 * table - simple and exact enough; about 1k multiplies per block.
 */
#include <math.h>
#include <string.h>
#include "jpeg.h"

#define LUT_BITS 9
typedef struct {
    uint8_t val[256]; int n; int maxcode[18], valptr[17], mincode[17];
    uint8_t lut_len[1 << LUT_BITS], lut_val[1 << LUT_BITS];   /* codes up to 9 bits in one lookup */
} Huff;

typedef struct {
    const uint8_t *p, *end;
    uint32_t bits; int nbits;
    uint16_t q[4][64];
    Huff h[2][4];
    int w, h_, ncomp;
    struct { int id, hs, vs, tq, td, ta, pred; } c[3];
    int hmax, vmax, restart;
} J;

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

static int32_t cos_tab[8][8];   /* C(u) * cos((2x+1)u*pi/16) * 2^12 */
static int tab_ready;

static void init_tab(void) {
    for (int x = 0; x < 8; x++)
        for (int u = 0; u < 8; u++) {
            double cu = u == 0 ? 0.70710678118654752 : 1.0;
            cos_tab[x][u] = (int32_t)lround(cu * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0) * 4096.0);
        }
    tab_ready = 1;
}

/* ---- bit reader (handles FF00 stuffing; stops at markers) ---- */
static int fill(J *j) {
    while (j->nbits <= 24) {
        int b = 0;
        if (j->p < j->end) {
            b = *j->p;
            if (b == 0xFF) {
                int n = j->p + 1 < j->end ? j->p[1] : 0;
                if (n == 0) j->p += 2;
                else b = 0;                       /* marker: feed zeros, don't advance */
            } else j->p++;
        }
        j->bits |= (uint32_t)b << (24 - j->nbits);
        j->nbits += 8;
    }
    return 1;
}
static int getbits(J *j, int n) {
    if (!n) return 0;
    fill(j);
    int v = (int)(j->bits >> (32 - n));
    j->bits <<= n;
    j->nbits -= n;
    return v;
}
static int extend(int v, int n) { return n && v < (1 << (n - 1)) ? v - (1 << n) + 1 : v; }

static int decode_huff(J *j, Huff *h) {
    fill(j);
    uint32_t peek = j->bits >> (32 - LUT_BITS);
    int l0 = h->lut_len[peek];
    if (l0) {
        j->bits <<= l0;
        j->nbits -= l0;
        return h->lut_val[peek];
    }
    int code = 0;
    for (int l = 1; l <= 16; l++) {
        code = (code << 1) | (int)(j->bits >> 31);
        j->bits <<= 1;
        j->nbits--;
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l]) return h->val[h->valptr[l] + code - h->mincode[l]];
    }
    return 0;
}

static void build_huff(Huff *h, const uint8_t *counts, const uint8_t *vals) {
    int k = 0, code = 0;
    for (int l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        for (int i = 0; i < counts[l - 1] && k < 256; i++) { h->val[k] = vals[k]; k++; code++; }
        h->maxcode[l] = counts[l - 1] ? code - 1 : -1;
        code <<= 1;
    }
    h->n = k;
    /* fast table: every code of length <= LUT_BITS fills all entries sharing its prefix */
    memset(h->lut_len, 0, sizeof h->lut_len);
    for (int l = 1; l <= LUT_BITS; l++)
        for (int c = h->mincode[l]; h->maxcode[l] >= 0 && c <= h->maxcode[l]; c++) {
            int first = c << (LUT_BITS - l), count = 1 << (LUT_BITS - l);
            for (int e = 0; e < count; e++) {
                h->lut_len[first + e] = (uint8_t)l;
                h->lut_val[first + e] = h->val[h->valptr[l] + c - h->mincode[l]];
            }
        }
}

/* Fast integer IDCT: the Loeffler-Ligtenberg-Moschytz algorithm as used by
 * IJG libjpeg's jidctint (12-bit fixed-point constants). Columns first, with a
 * shortcut for columns whose AC terms are all zero; ~80 multiplies per block. */
#define F2F(x) ((int)((x) * 4096 + 0.5))
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7)                                           \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3;                                \
    p2 = s2; p3 = s6;                                                                      \
    p1 = (p2 + p3) * F2F(0.5411961f);                                                      \
    t2 = p1 + p3 * F2F(-1.847759065f);                                                     \
    t3 = p1 + p2 * F2F(0.765366865f);                                                      \
    p2 = s0; p3 = s4;                                                                      \
    t0 = (p2 + p3) * 4096; t1 = (p2 - p3) * 4096;                                          \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2;                                \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1;                                                    \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2;                                \
    p5 = (p3 + p4) * F2F(1.175875602f);                                                    \
    t0 = t0 * F2F(0.298631336f); t1 = t1 * F2F(2.053119869f);                              \
    t2 = t2 * F2F(3.072711026f); t3 = t3 * F2F(1.501321110f);                              \
    p1 = p5 + p1 * F2F(-0.899976223f); p2 = p5 + p2 * F2F(-2.562915447f);                  \
    p3 = p3 * F2F(-1.961570560f); p4 = p4 * F2F(-0.390180644f);                            \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static inline uint8_t clamp_px(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void idct(const int32_t *in, uint8_t *out, int stride) {
    int val[64];
    for (int i = 0; i < 8; i++) {                       /* columns */
        const int32_t *d = in + i;
        int *v = val + i;
        if (!(d[8] | d[16] | d[24] | d[32] | d[40] | d[48] | d[56])) {
            int dc = d[0] * 4;
            v[0] = v[8] = v[16] = v[24] = v[32] = v[40] = v[48] = v[56] = dc;
            continue;
        }
        IDCT_1D(d[0], d[8], d[16], d[24], d[32], d[40], d[48], d[56])
        x0 += 512; x1 += 512; x2 += 512; x3 += 512;
        v[0] = (x0 + t3) >> 10; v[56] = (x0 - t3) >> 10;
        v[8] = (x1 + t2) >> 10; v[48] = (x1 - t2) >> 10;
        v[16] = (x2 + t1) >> 10; v[40] = (x2 - t1) >> 10;
        v[24] = (x3 + t0) >> 10; v[32] = (x3 - t0) >> 10;
    }
    for (int i = 0; i < 8; i++) {                       /* rows, level shift +128 */
        const int *v = val + i * 8;
        uint8_t *o = out + i * stride;
        IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
        x0 += 65536 + (128 << 17); x1 += 65536 + (128 << 17);
        x2 += 65536 + (128 << 17); x3 += 65536 + (128 << 17);
        o[0] = clamp_px((x0 + t3) >> 17); o[7] = clamp_px((x0 - t3) >> 17);
        o[1] = clamp_px((x1 + t2) >> 17); o[6] = clamp_px((x1 - t2) >> 17);
        o[2] = clamp_px((x2 + t1) >> 17); o[5] = clamp_px((x2 - t1) >> 17);
        o[3] = clamp_px((x3 + t0) >> 17); o[4] = clamp_px((x3 - t0) >> 17);
    }
}

static void decode_block(J *j, int ci, uint8_t *dst, int stride) {
    int32_t blk[64];
    memset(blk, 0, sizeof blk);
    const uint16_t *q = j->q[j->c[ci].tq];
    int t = decode_huff(j, &j->h[0][j->c[ci].td]);
    int diff = extend(getbits(j, t), t);
    j->c[ci].pred += diff;
    blk[0] = j->c[ci].pred * q[0];
    for (int k = 1; k < 64;) {
        int rs = decode_huff(j, &j->h[1][j->c[ci].ta]);
        int r = rs >> 4, s = rs & 15;
        if (!s) { if (r != 15) break; k += 16; continue; }
        k += r;
        if (k > 63) break;
        blk[zigzag[k]] = extend(getbits(j, s), s) * q[k];
        k++;
    }
    idct(blk, dst, stride);
}

/* planes for one full frame (allocated by the caller via scratch) */
int jpeg_decode(const uint8_t *data, uint32_t len, uint8_t *scratch, uint32_t scratch_len,
                void *out, int out_stride, int out_w, int out_h, int fmt565) {
    if (!tab_ready) init_tab();
    J j;
    memset(&j, 0, sizeof j);
    const uint8_t *p = data, *end = data + len;
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    p += 2;
    while (p + 4 <= end) {
        if (p[0] != 0xFF) { p++; continue; }
        int m = p[1];
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01 || m == 0xFF) { p += (m == 0xFF) ? 1 : 2; continue; }
        if (m == 0xD9) break;
        int l = (p[2] << 8) | p[3];
        const uint8_t *s = p + 4, *se = p + 2 + l;
        if (se > end) return 0;
        if (m == 0xDB) {                                   /* DQT */
            while (s < se) {
                int pq = *s >> 4, tq = *s & 3; s++;
                for (int i = 0; i < 64; i++) { j.q[tq][i] = pq ? (uint16_t)((s[0] << 8) | s[1]) : s[0]; s += pq ? 2 : 1; }
            }
        } else if (m == 0xC4) {                            /* DHT */
            while (s < se) {
                int tc = *s >> 4, th = *s & 3; s++;
                int total = 0;
                for (int i = 0; i < 16; i++) total += s[i];
                build_huff(&j.h[tc & 1][th], s, s + 16);
                s += 16 + total;
            }
        } else if (m == 0xC0 || m == 0xC1) {               /* SOF0/1 */
            j.h_ = (s[1] << 8) | s[2];
            j.w = (s[3] << 8) | s[4];
            j.ncomp = s[5] > 3 ? 3 : s[5];
            for (int i = 0; i < j.ncomp; i++) {
                j.c[i].id = s[6 + 3 * i];
                j.c[i].hs = s[7 + 3 * i] >> 4; j.c[i].vs = s[7 + 3 * i] & 15;
                j.c[i].tq = s[8 + 3 * i] & 3;
                if (j.c[i].hs > j.hmax) j.hmax = j.c[i].hs;
                if (j.c[i].vs > j.vmax) j.vmax = j.c[i].vs;
            }
        } else if (m == 0xDD) {
            j.restart = (s[0] << 8) | s[1];
        } else if (m == 0xDA) {                            /* SOS: scan data follows */
            int ns = s[0];
            for (int i = 0; i < ns; i++)
                for (int k = 0; k < j.ncomp; k++)
                    if (j.c[k].id == s[1 + 2 * i]) { j.c[k].td = s[2 + 2 * i] >> 4; j.c[k].ta = s[2 + 2 * i] & 15; }
            j.p = se;
            j.end = end;
            break;
        } else if (m >= 0xC2 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return 0;                                      /* progressive / arithmetic: unsupported */
        }
        p = se;
    }
    if (!j.p || !j.w || !j.h_ || !j.hmax || !j.vmax) return 0;

    int mcuw = 8 * j.hmax, mcuh = 8 * j.vmax;
    int mx = (j.w + mcuw - 1) / mcuw, my = (j.h_ + mcuh - 1) / mcuh;
    int pw[3], ph[3];
    uint8_t *plane[3];
    uint32_t used = 0;
    for (int i = 0; i < j.ncomp; i++) {
        pw[i] = mx * j.c[i].hs * 8;
        ph[i] = my * j.c[i].vs * 8;
        plane[i] = scratch + used;
        used += (uint32_t)(pw[i] * ph[i]);
    }
    if (used > scratch_len) return 0;
    int mcus = 0;
    for (int y = 0; y < my; y++)
        for (int x = 0; x < mx; x++) {
            if (j.restart && mcus && mcus % j.restart == 0) {
                j.nbits = 0; j.bits = 0;
                while (j.p + 1 < j.end && !(j.p[0] == 0xFF && j.p[1] >= 0xD0 && j.p[1] <= 0xD7)) j.p++;
                if (j.p + 1 < j.end) j.p += 2;
                for (int i = 0; i < j.ncomp; i++) j.c[i].pred = 0;
            }
            for (int i = 0; i < j.ncomp; i++)
                for (int v = 0; v < j.c[i].vs; v++)
                    for (int h = 0; h < j.c[i].hs; h++) {
                        int bx = (x * j.c[i].hs + h) * 8, by = (y * j.c[i].vs + v) * 8;
                        decode_block(&j, i, plane[i] + by * pw[i] + bx, pw[i]);
                    }
            mcus++;
        }

    /* fast path: same size, 3 components, chroma at half or full resolution.
     * No divisions (the ARM11 has no hardware divide). */
    if (j.ncomp == 3 && out_w == j.w && out_h == j.h_ && j.c[1].hs == j.c[2].hs && j.c[1].vs == j.c[2].vs) {
        int shx = j.c[1].hs * 2 == j.hmax ? 1 : 0, shy = j.c[1].vs * 2 == j.vmax ? 1 : 0;
        if ((j.c[1].hs << shx) == j.hmax && (j.c[1].vs << shy) == j.vmax) {
            for (int oy = 0; oy < out_h; oy++) {
                const uint8_t *Yr = plane[0] + oy * pw[0];
                const uint8_t *Cbr = plane[1] + (oy >> shy) * pw[1], *Crr = plane[2] + (oy >> shy) * pw[2];
                uint8_t *o8 = (uint8_t *)out + oy * out_stride * (fmt565 ? 2 : 4);
                for (int ox = 0; ox < out_w; ox++) {
                    int Y = Yr[ox], cb = Cbr[ox >> shx] - 128, cr = Crr[ox >> shx] - 128;
                    int r = Y + ((91881 * cr) >> 16);
                    int g = Y - ((22554 * cb + 46802 * cr) >> 16);
                    int b = Y + ((116130 * cb) >> 16);
                    r = r < 0 ? 0 : r > 255 ? 255 : r;
                    g = g < 0 ? 0 : g > 255 ? 255 : g;
                    b = b < 0 ? 0 : b > 255 ? 255 : b;
                    if (fmt565) {
                        uint16_t px = (uint16_t)((r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11));
                        o8[2 * ox] = (uint8_t)px; o8[2 * ox + 1] = (uint8_t)(px >> 8);
                    } else {
                        o8[4 * ox] = (uint8_t)r; o8[4 * ox + 1] = (uint8_t)g;
                        o8[4 * ox + 2] = (uint8_t)b; o8[4 * ox + 3] = 255;
                    }
                }
            }
            return 1;
        }
    }

    /* general path: colour convert + scale to the requested size (nearest) */
    for (int oy = 0; oy < out_h; oy++) {
        int sy = oy * j.h_ / out_h;
        uint8_t *orow = (uint8_t *)out + oy * out_stride * (fmt565 ? 2 : 4);
        for (int ox = 0; ox < out_w; ox++) {
            int sx = ox * j.w / out_w;
            int Y = plane[0][sy * pw[0] + sx];
            int r = Y, g = Y, b = Y;
            if (j.ncomp == 3) {
                int cx1 = sx * j.c[1].hs / j.hmax, cy1 = sy * j.c[1].vs / j.vmax;
                int cx2 = sx * j.c[2].hs / j.hmax, cy2 = sy * j.c[2].vs / j.vmax;
                int cb = plane[1][cy1 * pw[1] + cx1] - 128, cr = plane[2][cy2 * pw[2] + cx2] - 128;
                r = Y + ((91881 * cr) >> 16);
                g = Y - ((22554 * cb + 46802 * cr) >> 16);
                b = Y + ((116130 * cb) >> 16);
                r = r < 0 ? 0 : r > 255 ? 255 : r;
                g = g < 0 ? 0 : g > 255 ? 255 : g;
                b = b < 0 ? 0 : b > 255 ? 255 : b;
            }
            if (fmt565) {
                uint16_t px = (uint16_t)((r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11));
                orow[2 * ox] = (uint8_t)px; orow[2 * ox + 1] = (uint8_t)(px >> 8);
            } else {
                orow[4 * ox] = (uint8_t)r; orow[4 * ox + 1] = (uint8_t)g;
                orow[4 * ox + 2] = (uint8_t)b; orow[4 * ox + 3] = 255;
            }
        }
    }
    return 1;
}
