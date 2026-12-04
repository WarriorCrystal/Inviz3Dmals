/* VFPU interpreter for the instruction set inviZimals actually uses
 * (histogram from the recompiler: ~60 distinct operations, 2,022 sites).
 *
 * Register file: c->v[128], element index = matrix*4 + column + row*32.
 * Register addressing, prefix semantics and matrix conventions follow the
 * behaviour documented by PPSSPP's interpreter (re-implemented, not copied).
 * Anything not implemented traps with its address so it is obvious.
 */
#include <math.h>
#include "runtime.h"

#define V(i) (c->v[i].f)
#define VU(i) (c->v[i].u)

static const float cst_prefix[8] = { 0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f };

static float vfpu_const(int k) {
    switch (k) {
    case 1: { FReg r; r.u = 0x7F7FFFFF; return r.f; }
    case 2: return 1.41421356f;   case 3: return 0.70710678f;
    case 4: return 1.12837917f;   case 5: return 0.63661977f;
    case 6: return 0.31830989f;   case 7: return 0.78539816f;
    case 8: return 1.57079633f;   case 9: return 3.14159265f;
    case 10: return 2.71828183f;  case 11: return 1.44269504f;
    case 12: return 0.43429448f;  case 13: return 0.69314718f;
    case 14: return 2.30258509f;  case 15: return 6.28318531f;
    case 16: return 0.52359878f;  case 17: return 0.30103000f;
    case 18: return 3.32192809f;  case 19: return 0.86602540f;
    default: return 0.0f;
    }
}

/* debug: log VFPU stores into [g_vwatch_lo, g_vwatch_hi) (set by the GE trace) */
uint32_t g_vwatch_lo, g_vwatch_hi, g_vwatch_val;
static int vwatch_n;
static void vstore(uint32_t pc, uint32_t a, uint32_t v) {
    if (((a >= g_vwatch_lo && a < g_vwatch_hi) || (g_vwatch_lo == 1 && v == g_vwatch_val)) && vwatch_n < 40) {
        FReg f; f.u = v;
        vwatch_n++;
        rt_log("vwatch: pc %08X stores %08X (%g) at %08X", (unsigned)pc, (unsigned)v, f.f, (unsigned)a);
    }
    mem_w32(a, v);
}

/* ---- register addressing ---- */
static void vregs(uint8_t *r, int n, int reg) {
    int mtx = (reg >> 2) & 7, col = reg & 3, row = 0, tr = (reg >> 5) & 1;
    switch (n) {
    case 1: tr = 0; row = (reg >> 5) & 3; break;
    case 2: row = (reg >> 5) & 2; break;
    case 3: row = (reg >> 6) & 1; break;
    default: row = (reg >> 5) & 2; break;
    }
    for (int i = 0; i < n; i++)
        r[i] = (uint8_t)(mtx * 4 + (tr ? ((row + i) & 3) + col * 32 : col + ((row + i) & 3) * 32));
}

static void mregs(uint8_t *r, int n, int reg) {
    int mtx = (reg >> 2) & 7, col = reg & 3, row = 0, tr = (reg >> 5) & 1;
    switch (n) {
    case 1: tr = 0; row = (reg >> 5) & 3; break;
    case 2: row = (reg >> 5) & 2; break;
    case 3: row = (reg >> 6) & 1; break;
    default: row = (reg >> 5) & 2; break;
    }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++)
            r[j * 4 + i] = (uint8_t)(mtx * 4 + (tr ? ((row + i) & 3) + ((col + j) & 3) * 32
                                                  : ((col + j) & 3) + ((row + i) & 3) * 32));
}

/* ---- prefixed read / write ---- */
static void read_v(Ctx *c, float *d, int n, int reg, int which) {
    uint8_t r[4];
    float s[4] = { 0, 0, 0, 0 };
    vregs(r, n, reg);
    for (int i = 0; i < n; i++) s[i] = V(r[i]);
    uint32_t p = c->vfpu_ctrl[which];
    if (p == 0xE4) { for (int i = 0; i < n; i++) d[i] = s[i]; return; }
    for (int i = 0; i < n; i++) {
        int swz = (p >> (i * 2)) & 3, ab = (p >> (8 + i)) & 1, cst = (p >> (12 + i)) & 1, neg = (p >> (16 + i)) & 1;
        float v = cst ? cst_prefix[swz + ab * 4] : (ab ? fabsf(s[swz]) : s[swz]);
        d[i] = neg ? -v : v;
    }
}

static void write_v(Ctx *c, const float *s, int n, int reg) {
    uint8_t r[4];
    vregs(r, n, reg);
    uint32_t p = c->vfpu_ctrl[VFPU_DPFX];
    for (int i = 0; i < n; i++) {
        if ((p >> (8 + i)) & 1) continue;
        float v = s[i];
        int sat = (p >> (i * 2)) & 3;
        if (sat == 1) v = v <= 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;   /* -0 becomes +0, as on the VFPU */
        else if (sat == 3) v = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
        V(r[i]) = v;
    }
}

/* integer source (vi2f, vi2us, vuc2i...): the S prefix applies to the raw bits as it
 * would to floats (swizzle, abs = clear sign, constants as float bits, neg = flip sign) */
static void read_u(Ctx *c, uint32_t *d, int n, int reg) {
    uint8_t r[4];
    uint32_t s[4] = { 0, 0, 0, 0 };
    vregs(r, n, reg);
    for (int i = 0; i < n; i++) s[i] = VU(r[i]);
    uint32_t p = c->vfpu_ctrl[VFPU_SPFX];
    if (p == 0xE4) { for (int i = 0; i < n; i++) d[i] = s[i]; return; }
    for (int i = 0; i < n; i++) {
        int swz = (p >> (i * 2)) & 3, ab = (p >> (8 + i)) & 1, cst = (p >> (12 + i)) & 1, neg = (p >> (16 + i)) & 1;
        uint32_t v;
        if (cst) { FReg f; f.f = cst_prefix[swz + ab * 4]; v = f.u; }
        else v = ab ? s[swz] & 0x7FFFFFFFu : s[swz];
        d[i] = neg ? v ^ 0x80000000u : v;
    }
}
static void write_u(Ctx *c, const uint32_t *s, int n, int reg) {
    uint8_t r[4];
    vregs(r, n, reg);
    uint32_t p = c->vfpu_ctrl[VFPU_DPFX];
    for (int i = 0; i < n; i++) if (!((p >> (8 + i)) & 1)) VU(r[i]) = s[i];
}

static void read_m(Ctx *c, float *d, int n, int reg) {
    uint8_t r[16];
    mregs(r, n, reg);
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) d[j * 4 + i] = V(r[j * 4 + i]);
}
static void write_m(Ctx *c, const float *s, int n, int reg) {
    uint8_t r[16];
    mregs(r, n, reg);
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) V(r[j * 4 + i]) = s[j * 4 + i];
}

static void reset_prefixes(Ctx *c) {
    c->vfpu_ctrl[VFPU_SPFX] = 0xE4;
    c->vfpu_ctrl[VFPU_TPFX] = 0xE4;
    c->vfpu_ctrl[VFPU_DPFX] = 0;
}

static float sin_q(float x) { return sinf(fmodf(x, 4.0f) * 1.57079633f); }
static float cos_q(float x) { return cosf(fmodf(x, 4.0f) * 1.57079633f); }

static uint32_t f2i(float x, int mode) {
    float r = mode == 0 ? rintf(x) : mode == 1 ? truncf(x) : mode == 2 ? ceilf(x) : floorf(x);
    if (x != x) return 0x7FFFFFFFu;
    if (r >= 2147483648.0f) return 0x7FFFFFFFu;
    if (r < -2147483648.0f) return 0x80000000u;
    return (uint32_t)(int32_t)r;
}

static float half_to_float(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    FReg r;
    if (e == 0) { r.f = ldexpf((float)m, -24); r.u |= s; return r.f; }
    if (e == 31) { r.u = s | 0x7F800000u | (m << 13); return r.f; }
    r.u = s | ((e + 112) << 23) | (m << 13);
    return r.f;
}

static void trap(Ctx *c, uint32_t pc, uint32_t w, const char *what) {
    (void)c;
    rt_fatal("VFPU %s not implemented: %08X at %08X", what, (unsigned)w, (unsigned)pc);
}

void vfpu_exec(Ctx *c, uint32_t pc, uint32_t w) {
    uint32_t op = w >> 26;
    int n = 1 + (int)((w >> 7) & 1) + 2 * (int)((w >> 15) & 1);
    int vd = w & 0x7F, vs = (w >> 8) & 0x7F, vt = (w >> 16) & 0x7F;
    float s[4], t[4], d[4];
    uint32_t si[4], di[4];

    switch (op) {
    case 0x12: {                                   /* COP2: mfv/mfvc/mtv/mtvc */
        int rs = (w >> 21) & 0x1F, rt = (w >> 16) & 0x1F, imm = w & 0xFF;
        if (rs == 3) {
            uint32_t v;
            if (imm < 128) { uint8_t r[1]; vregs(r, 1, imm); v = VU(r[0]); }
            else v = c->vfpu_ctrl[(imm - 128) & 15];
            if (rt) c->r[rt] = v;
        } else if (rs == 7) {
            if (imm < 128) { uint8_t r[1]; vregs(r, 1, imm); VU(r[0]) = c->r[rt]; }
            else c->vfpu_ctrl[(imm - 128) & 15] = c->r[rt];
        } else trap(c, pc, w, "cop2");
        return;
    }
    case 0x32: case 0x3A: {                        /* lv.s / sv.s */
        int reg = ((w >> 16) & 0x1F) | ((w & 3) << 5);
        uint32_t a = c->r[(w >> 21) & 0x1F] + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC);
        uint8_t r[1];
        vregs(r, 1, reg);
        if (op == 0x32) VU(r[0]) = mem_r32(a); else vstore(pc, a, VU(r[0]));
        return;
    }
    case 0x36: case 0x3E: {                        /* lv.q / sv.q */
        int reg = ((w >> 16) & 0x1F) | ((w & 1) << 5);
        uint32_t a = c->r[(w >> 21) & 0x1F] + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC);
        uint8_t r[4];
        vregs(r, 4, reg);
        for (int i = 0; i < 4; i++) {
            if (op == 0x36) VU(r[i]) = mem_r32(a + 4 * i);
            else vstore(pc, a + 4 * i, VU(r[i]));
        }
        return;
    }
    case 0x3F: return;                             /* vnop / vsync / vflush */
    case 0x37: {                                   /* prefixes, viim, vfim */
        int sub = (w >> 23) & 7;
        if (sub <= 1) c->vfpu_ctrl[VFPU_SPFX] = w & 0xFFFFF;
        else if (sub <= 3) c->vfpu_ctrl[VFPU_TPFX] = w & 0xFFFFF;
        else if (sub <= 5) c->vfpu_ctrl[VFPU_DPFX] = w & 0xFFFFF;
        else {
            d[0] = sub == 6 ? (float)(int16_t)(w & 0xFFFF) : half_to_float((uint16_t)(w & 0xFFFF));
            write_v(c, d, 1, (w >> 16) & 0x7F);
            reset_prefixes(c);
        }
        return;
    }
    case 0x18: {                                   /* vadd vsub vdiv */
        int sub = (w >> 23) & 7;
        read_v(c, s, n, vs, VFPU_SPFX);
        read_v(c, t, n, vt, VFPU_TPFX);
        for (int i = 0; i < n; i++)
            d[i] = sub == 0 ? s[i] + t[i] : sub == 1 ? s[i] - t[i] : sub == 7 ? s[i] / t[i] : 0.0f;
        if (sub != 0 && sub != 1 && sub != 7) trap(c, pc, w, "vfpu0");
        write_v(c, d, n, vd);
        break;
    }
    case 0x19: {                                   /* vmul vdot vscl vhdp vcrs vdet */
        int sub = (w >> 23) & 7;
        read_v(c, s, n, vs, VFPU_SPFX);
        switch (sub) {
        case 0:
            read_v(c, t, n, vt, VFPU_TPFX);
            for (int i = 0; i < n; i++) d[i] = s[i] * t[i];
            write_v(c, d, n, vd);
            break;
        case 1:
            read_v(c, t, n, vt, VFPU_TPFX);
            d[0] = 0;
            for (int i = 0; i < n; i++) d[0] += s[i] * t[i];
            write_v(c, d, 1, vd);
            break;
        case 2:
            read_v(c, t, 1, vt, VFPU_TPFX);
            for (int i = 0; i < n; i++) d[i] = s[i] * t[0];
            write_v(c, d, n, vd);
            break;
        case 4:
            read_v(c, t, n, vt, VFPU_TPFX);
            d[0] = t[n - 1];
            for (int i = 0; i < n - 1; i++) d[0] += s[i] * t[i];
            write_v(c, d, 1, vd);
            break;
        case 5:
            read_v(c, t, n, vt, VFPU_TPFX);
            d[0] = s[1] * t[2]; d[1] = s[2] * t[0]; d[2] = s[0] * t[1];
            write_v(c, d, 3, vd);
            break;
        case 6:
            read_v(c, t, n, vt, VFPU_TPFX);
            d[0] = s[0] * t[1] - s[1] * t[0];
            write_v(c, d, 1, vd);
            break;
        default: trap(c, pc, w, "vfpu1");
        }
        break;
    }
    case 0x1B: {                                   /* vcmp vmin vmax vscmp vsge vslt */
        int sub = (w >> 23) & 7;
        read_v(c, s, n, vs, VFPU_SPFX);
        read_v(c, t, n, vt, VFPU_TPFX);
        if (sub == 0) {
            int cond = w & 0xF, cc = 0, any = 0, all = 1, affected = 0x30;
            for (int i = 0; i < n; i++) {
                float a = s[i], b = t[i];
                int r;
                switch (cond) {
                case 0: r = 0; break;            case 1: r = a == b; break;
                case 2: r = a < b; break;        case 3: r = a <= b; break;
                case 4: r = 1; break;            case 5: r = a != b; break;
                case 6: r = a >= b; break;       case 7: r = a > b; break;
                case 8: r = a == 0.0f; break;    case 9: r = a != a; break;
                case 10: r = isinf(a); break;    case 11: r = a != a || isinf(a); break;
                case 12: r = a != 0.0f; break;   case 13: r = a == a; break;
                case 14: r = !isinf(a); break;   default: r = !(a != a || isinf(a)); break;
                }
                cc |= r << i; any |= r; all &= r; affected |= 1 << i;
            }
            uint32_t v = (uint32_t)(cc | any << 4 | all << 5);
            c->vfpu_ctrl[VFPU_CC] = (c->vfpu_ctrl[VFPU_CC] & ~(uint32_t)affected) | (v & (uint32_t)affected);
            break;
        }
        for (int i = 0; i < n; i++) {
            switch (sub) {
            case 2: d[i] = fminf(s[i], t[i]); break;
            case 3: d[i] = fmaxf(s[i], t[i]); break;
            case 5: d[i] = s[i] < t[i] ? -1.0f : s[i] > t[i] ? 1.0f : 0.0f; break;
            case 6: d[i] = s[i] >= t[i] ? 1.0f : 0.0f; break;
            case 7: d[i] = s[i] < t[i] ? 1.0f : 0.0f; break;
            default: trap(c, pc, w, "vfpu3");
            }
        }
        write_v(c, d, n, vd);
        break;
    }
    case 0x34: {                                   /* VFPU4 */
        int g = (w >> 21) & 0x1F, sub = (w >> 16) & 0x1F;
        if (g == 0) {
            read_v(c, s, n, vs, VFPU_SPFX);
            for (int i = 0; i < n; i++) {
                float x = s[i];
                switch (sub) {
                case 0x00: d[i] = x; break;
                case 0x01: d[i] = fabsf(x); break;
                case 0x02: d[i] = -x; break;
                case 0x03: d[i] = (i == (vd & 3) % n) ? 1.0f : 0.0f; break;   /* vidt */
                case 0x04: d[i] = x <= 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; break;
                case 0x05: d[i] = x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x; break;
                case 0x06: d[i] = 0.0f; break;
                case 0x07: d[i] = 1.0f; break;
                case 0x10: d[i] = 1.0f / x; break;
                case 0x11: d[i] = 1.0f / sqrtf(x); break;
                case 0x12: d[i] = sin_q(x); break;
                case 0x13: d[i] = cos_q(x); break;
                case 0x14: d[i] = exp2f(x); break;
                case 0x15: d[i] = log2f(x); break;
                case 0x16: d[i] = sqrtf(x); break;
                case 0x17: d[i] = asinf(x) / 1.57079633f; break;
                case 0x18: d[i] = -1.0f / x; break;
                case 0x1A: d[i] = -sin_q(x); break;
                case 0x1C: d[i] = 1.0f / exp2f(x); break;
                default: trap(c, pc, w, "unary");
                }
            }
            write_v(c, d, n, vd);
        } else if (g == 1) {
            if (sub == 0x18) {                     /* vuc2i: one packed reg -> 4 ints */
                read_u(c, si, 1, vs);
                for (int i = 0; i < 4; i++) {
                    uint32_t b = (si[0] >> (8 * i)) & 0xFF;
                    di[i] = ((b * 0x01010101u) >> 1) & 0x7FFFFFFFu;
                }
                write_u(c, di, 4, vd);
            } else if (sub == 0x1C) {              /* vi2uc: 4 ints -> one packed reg */
                read_u(c, si, 4, vs);
                di[0] = 0;
                for (int i = 0; i < 4; i++) {
                    int32_t v = (int32_t)si[i];
                    di[0] |= (uint32_t)(v < 0 ? 0 : (v >> 23) & 0xFF) << (8 * i);
                }
                write_u(c, di, 1, vd);
            } else if (sub == 0x1E) {              /* vi2us: pairs of ints -> u16 pairs */
                read_u(c, si, n, vs);
                for (int i = 0; i < n / 2; i++) {
                    int32_t lo = (int32_t)si[2 * i], hi = (int32_t)si[2 * i + 1];
                    di[i] = (uint32_t)(lo < 0 ? 0 : (lo >> 15) & 0xFFFF) |
                            (uint32_t)(hi < 0 ? 0 : (hi >> 15) & 0xFFFF) << 16;
                }
                write_u(c, di, n / 2, vd);
            } else trap(c, pc, w, "convert");
        } else if (g == 2) {
            read_v(c, s, n, vs, VFPU_SPFX);
            switch (sub) {
            case 0x04: for (int i = 0; i < n; i++) d[i] = 1.0f - s[i]; write_v(c, d, n, vd); break;
            case 0x06: d[0] = 0; for (int i = 0; i < n; i++) d[0] += s[i]; write_v(c, d, 1, vd); break;
            case 0x07: d[0] = 0; for (int i = 0; i < n; i++) d[0] += s[i]; d[0] /= (float)n; write_v(c, d, 1, vd); break;
            case 0x08:
                d[0] = fmaxf(s[0], s[1]); d[1] = fminf(s[0], s[1]);
                d[2] = fmaxf(s[2], s[3]); d[3] = fminf(s[2], s[3]);
                write_v(c, d, 4, vd); break;
            case 0x09:
                d[0] = fmaxf(s[0], s[3]); d[1] = fmaxf(s[1], s[2]);
                d[2] = fminf(s[1], s[2]); d[3] = fminf(s[0], s[3]);
                write_v(c, d, 4, vd); break;
            case 0x0A: for (int i = 0; i < n; i++) d[i] = s[i] > 0 ? 1.0f : s[i] < 0 ? -1.0f : 0.0f; write_v(c, d, n, vd); break;
            default: trap(c, pc, w, "vfpu4/2");
            }
        } else if (g == 3) {                       /* vcst */
            for (int i = 0; i < n; i++) d[i] = vfpu_const(sub);
            write_v(c, d, n, vd);
        } else if (g >= 0x10 && g <= 0x13) {       /* vf2in/iz/iu/id */
            read_v(c, s, n, vs, VFPU_SPFX);
            float mult = ldexpf(1.0f, sub);
            for (int i = 0; i < n; i++) di[i] = f2i(s[i] * mult, g - 0x10);
            write_u(c, di, n, vd);
        } else if (g == 0x14) {                    /* vi2f */
            read_u(c, si, n, vs);
            float div = ldexpf(1.0f, -sub);
            for (int i = 0; i < n; i++) d[i] = (float)(int32_t)si[i] * div;
            write_v(c, d, n, vd);
        } else if (g == 0x15) {                    /* vcmovt / vcmovf */
            int imm3 = sub & 7, tf = (sub >> 3) & 1;
            uint32_t cc = c->vfpu_ctrl[VFPU_CC];
            read_v(c, s, n, vs, VFPU_SPFX);
            uint8_t r[4];
            vregs(r, n, vd);
            for (int i = 0; i < n; i++) d[i] = V(r[i]);
            for (int i = 0; i < n; i++) {
                int bit = imm3 < 6 ? (int)((cc >> imm3) & 1) : imm3 == 6 ? (int)((cc >> i) & 1) : 1;
                if (bit == !tf) d[i] = s[i];
            }
            write_v(c, d, n, vd);
        } else trap(c, pc, w, "vfpu4");
        break;
    }
    case 0x3C: {                                   /* VFPU6: matrix ops */
        int sub = (w >> 23) & 7;
        float ms[16], mt[16], md[16];
        if (sub == 0) {                            /* vmmul */
            read_m(c, ms, n, vs);
            read_m(c, mt, n, vt);
            for (int a = 0; a < n; a++)
                for (int b = 0; b < n; b++) {
                    float sum = 0;
                    for (int k = 0; k < n; k++) sum += ms[b * 4 + k] * mt[a * 4 + k];
                    md[a * 4 + b] = sum;
                }
            write_m(c, md, n, vd);
        } else if (sub >= 1 && sub <= 3) {         /* vtfm / vhtfm */
            int N = sub + 1;
            read_m(c, ms, N, vs);
            read_v(c, t, n, vt, VFPU_TPFX);
            for (int i = 0; i < N; i++) {
                float sum = 0;
                for (int k = 0; k < n && k < N; k++) sum += ms[i * 4 + k] * t[k];
                if (n != N) sum += ms[i * 4 + n];
                d[i] = sum;
            }
            write_v(c, d, N, vd);
        } else if (sub == 4) {                     /* vmscl */
            read_m(c, ms, n, vs);
            read_v(c, t, 1, vt, VFPU_TPFX);
            for (int i = 0; i < 16; i++) md[i] = ms[i] * t[0];
            write_m(c, md, n, vd);
        } else if (sub == 5) {                     /* vcrsp.t / vqmul.q */
            read_v(c, s, n, vs, VFPU_SPFX);
            read_v(c, t, n, vt, VFPU_TPFX);
            if (n == 3) {
                d[0] = s[1] * t[2] - s[2] * t[1];
                d[1] = s[2] * t[0] - s[0] * t[2];
                /* last lane is a prefixed dot product on the VFPU: same term order and
                   signs as PPSSPP, so signed zeros come out the same */
                d[2] = s[0] * t[1] + s[1] * -t[0] + s[2] * 0.0f + 0.0f * t[2];
            } else {
                d[0] = s[0] * t[3] + s[1] * t[2] - s[2] * t[1] + s[3] * t[0];
                d[1] = -s[0] * t[2] + s[1] * t[3] + s[2] * t[0] + s[3] * t[1];
                d[2] = s[0] * t[1] - s[1] * t[0] + s[2] * t[3] + s[3] * t[2];
                d[3] = s[0] * -t[0] + s[1] * -t[1] + s[2] * -t[2] + s[3] * t[3];
            }
            write_v(c, d, n, vd);
        } else if (sub == 7) {
            int g = (w >> 21) & 3, code = (w >> 16) & 0x1F;
            if (g == 0) {                          /* vmmov / vmidt / vmzero / vmone */
                if (code == 0) read_m(c, md, n, vs);
                else
                    for (int i = 0; i < n; i++)
                        for (int j = 0; j < n; j++)
                            md[j * 4 + i] = code == 3 ? (i == j ? 1.0f : 0.0f) : code == 6 ? 0.0f : 1.0f;
                if (code != 0 && code != 3 && code != 6 && code != 7) trap(c, pc, w, "matrix init");
                write_m(c, md, n, vd);
            } else if (g == 1) {                   /* vrot */
                read_v(c, s, 1, vs, VFPU_SPFX);
                float sn = sin_q(s[0]), cs = cos_q(s[0]);
                if (code & 0x10) sn = -sn;
                int sl = (code >> 2) & 3, cl = code & 3;
                for (int i = 0; i < 4; i++) d[i] = sl == cl ? sn : 0.0f;
                d[sl] = sn;
                d[cl] = cs;
                write_v(c, d, n, vd);
            } else trap(c, pc, w, "vfpu6/7");
        } else trap(c, pc, w, "vfpu6");
        break;
    }
    default:
        trap(c, pc, w, "group");
    }
    reset_prefixes(c);
}
