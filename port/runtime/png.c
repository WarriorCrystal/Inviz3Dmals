/* Minimal PNG reader for the bottom screen's artwork (PIC1.PNG from the disc): 8-bit RGB or
 * RGBA, not interlaced. Inflate follows zlib's reference decoder "puff" (canonical Huffman
 * codes decoded bit by bit), which is plenty fast for one 480x272 picture at startup. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "png.h"

typedef struct {
    const uint8_t *in, *in_end;
    uint32_t bitbuf, bitcnt;
    uint8_t *out;
    uint32_t outlen, outcnt;
    int err;
} Inf;

typedef struct { uint16_t count[16], symbol[288]; } Huff;

static uint32_t bits(Inf *s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < (uint32_t)need) {
        if (s->in >= s->in_end) { s->err = 1; return 0; }
        val |= (uint32_t)*s->in++ << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return val & ((1u << need) - 1);
}

static int decode(Inf *s, const Huff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)bits(s, 1);
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
        if (s->err) return -1;
    }
    return -1;
}

static void construct(Huff *h, const uint8_t *len, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = offs[i] + h->count[i];
    for (int i = 0; i < n; i++) if (len[i]) h->symbol[offs[len[i]]++] = (uint16_t)i;
}

static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                   35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                   257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                   8193, 12289, 16385, 24577};
static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int codes(Inf *s, const Huff *lc, const Huff *dc) {
    for (;;) {
        int sym = decode(s, lc);
        if (sym < 0 || s->err) return -1;
        if (sym < 256) {
            if (s->outcnt >= s->outlen) return -1;
            s->out[s->outcnt++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            uint32_t len = lbase[sym] + bits(s, lext[sym]);
            int ds = decode(s, dc);
            if (ds < 0 || ds >= 30) return -1;
            uint32_t dist = dbase[ds] + bits(s, dext[ds]);
            if (s->err || dist > s->outcnt || s->outcnt + len > s->outlen) return -1;
            for (uint32_t i = 0; i < len; i++, s->outcnt++) s->out[s->outcnt] = s->out[s->outcnt - dist];
        }
    }
}

static int inflate_raw(Inf *s) {
    static Huff lfix, dfix;
    static int fixed_ready;
    int last;
    do {
        last = (int)bits(s, 1);
        int type = (int)bits(s, 2);
        if (s->err) return -1;
        if (type == 0) {                                   /* stored */
            s->bitbuf = 0; s->bitcnt = 0;
            if (s->in + 4 > s->in_end) return -1;
            uint32_t len = s->in[0] | s->in[1] << 8;
            s->in += 4;
            if (s->in + len > s->in_end || s->outcnt + len > s->outlen) return -1;
            memcpy(s->out + s->outcnt, s->in, len);
            s->in += len; s->outcnt += len;
        } else if (type == 1) {                            /* fixed codes */
            if (!fixed_ready) {
                uint8_t l[288];
                int i = 0;
                for (; i < 144; i++) l[i] = 8;
                for (; i < 256; i++) l[i] = 9;
                for (; i < 280; i++) l[i] = 7;
                for (; i < 288; i++) l[i] = 8;
                construct(&lfix, l, 288);
                for (i = 0; i < 30; i++) l[i] = 5;
                construct(&dfix, l, 30);
                fixed_ready = 1;
            }
            if (codes(s, &lfix, &dfix)) return -1;
        } else if (type == 2) {                            /* dynamic codes */
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            int nlen = (int)bits(s, 5) + 257, ndist = (int)bits(s, 5) + 1, ncode = (int)bits(s, 4) + 4;
            if (nlen > 286 || ndist > 30) return -1;
            uint8_t l[320];
            memset(l, 0, sizeof l);
            for (int i = 0; i < ncode; i++) l[order[i]] = (uint8_t)bits(s, 3);
            Huff lc, dc;
            construct(&lc, l, 19);
            int i = 0;
            while (i < nlen + ndist) {
                int sym = decode(s, &lc);
                if (sym < 0 || s->err) return -1;
                if (sym < 16) { l[i++] = (uint8_t)sym; continue; }
                uint8_t v = 0;
                int rep;
                if (sym == 16) { if (!i) return -1; v = l[i - 1]; rep = 3 + (int)bits(s, 2); }
                else if (sym == 17) rep = 3 + (int)bits(s, 3);
                else rep = 11 + (int)bits(s, 7);
                if (i + rep > nlen + ndist) return -1;
                while (rep--) l[i++] = v;
            }
            construct(&lc, l, nlen);
            construct(&dc, l + nlen, ndist);
            if (codes(s, &lc, &dc)) return -1;
        } else {
            return -1;
        }
    } while (!last);
    return 0;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

uint8_t *png_decode_rgb(const uint8_t *png, uint32_t size, int *w_out, int *h_out) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    if (size < 33 || memcmp(png, sig, 8)) return NULL;
    uint32_t w = 0, h = 0;
    int ctype = -1, bpp = 0;
    uint8_t *idat = NULL;
    uint32_t idat_len = 0;
    for (uint32_t p = 8; p + 12 <= size;) {
        uint32_t len = be32(png + p);
        const uint8_t *type = png + p + 4, *data = png + p + 8;
        if (len > size - p - 12) break;
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(data); h = be32(data + 4);
            if (data[8] != 8 || data[12] != 0) { free(idat); return NULL; }   /* 8-bit, not interlaced */
            ctype = data[9];
            bpp = ctype == 2 ? 3 : ctype == 6 ? 4 : 0;
            if (!bpp || w == 0 || h == 0 || w > 4096 || h > 4096) { free(idat); return NULL; }
        } else if (!memcmp(type, "IDAT", 4)) {
            uint8_t *n = realloc(idat, idat_len + len);
            if (!n) { free(idat); return NULL; }
            idat = n;
            memcpy(idat + idat_len, data, len);
            idat_len += len;
        } else if (!memcmp(type, "IEND", 4)) {
            break;
        }
        p += len + 12;
    }
    if (!idat || !bpp || idat_len < 2) { free(idat); return NULL; }
    uint32_t stride = w * (uint32_t)bpp, raw_len = h * (stride + 1);
    uint8_t *raw = malloc(raw_len), *rgb = malloc(w * h * 3);
    Inf s = {idat + 2, idat + idat_len, 0, 0, raw, raw_len, 0, 0};    /* skip the zlib header */
    if (!raw || !rgb || inflate_raw(&s) || s.outcnt != raw_len) {
        free(idat); free(raw); free(rgb); return NULL;
    }
    free(idat);
    /* undo the per-row filters in place (each row starts with its filter type) */
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = raw + y * (stride + 1) + 1, *prev = y ? row - (stride + 1) : NULL;
        int f = row[-1];
        for (uint32_t i = 0; i < stride; i++) {
            int a = i >= (uint32_t)bpp ? row[i - bpp] : 0, b = prev ? prev[i] : 0;
            int c = prev && i >= (uint32_t)bpp ? prev[i - bpp] : 0, x;
            switch (f) {
            case 1: x = a; break;
            case 2: x = b; break;
            case 3: x = (a + b) >> 1; break;
            case 4: {
                int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
                x = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                break;
            }
            default: x = 0; break;
            }
            row[i] = (uint8_t)(row[i] + x);
        }
        for (uint32_t x = 0; x < w; x++) memcpy(rgb + (y * w + x) * 3, row + x * (uint32_t)bpp, 3);
    }
    free(raw);
    *w_out = (int)w; *h_out = (int)h;
    return rgb;
}
