/* Runtime interface for recompiled PSP (Allegrex) code.
 *
 * Generated code (port/gen) includes this header. Everything here must be
 * cheap: memory accessors and ALU helpers are static inline.
 *
 * Guest memory map (addresses masked with 0x1FFFFFFF, so cached/uncached
 * mirrors fold together), resolved through 16 MB windows:
 *   0x00010000  scratchpad (16 KB)      -> g_region[0x00]
 *   0x04000000  VRAM (2 MB + mirrors)   -> g_region[0x04]
 *   0x08000000  user RAM (32 MB window) -> g_region[0x08], g_region[0x09]
 * Unmapped windows are NULL, so stray accesses fault loudly.
 */
#pragma once
#include <stdint.h>
#include <math.h>

typedef union { float f; uint32_t u; int32_t i; } FReg;

typedef struct Ctx {
    uint32_t r[32];
    uint32_t hi, lo;
    FReg     f[32];
    uint32_t fcr31;
    uint32_t fcc;
    FReg     v[128];          /* VFPU registers, index = matrix*4 + col + row*32 */
    uint32_t vfpu_ctrl[16];   /* prefixes s/t/d, cc, ..., rng state */
    uint32_t ic;              /* interrupt-control register (mfic/mtic) */
    uint32_t resume;          /* secondary entry: label to jump to on function entry */
    void    *thread;          /* runtime thread that owns this context */
} Ctx;

enum { VFPU_SPFX = 0, VFPU_TPFX = 1, VFPU_DPFX = 2, VFPU_CC = 3, VFPU_RCX0 = 8 };

typedef void (*GuestFn)(Ctx *c);
typedef struct { uint32_t addr; GuestFn fn; } FuncEntry;
typedef struct { const char *lib; const char *name; uint32_t nid; uint32_t stub; } ImportEntry;

/* tables emitted by the recompiler (gen/func_table.c) */
extern const uint32_t g_image_base, g_image_size, g_entry, g_gp, g_func_count, g_import_count;
extern const FuncEntry g_funcs[];
extern const ImportEntry g_imports[];

/* ---- memory ---- */
extern uint8_t *g_region[32];

typedef uint32_t __attribute__((may_alias)) u32a;
typedef uint16_t __attribute__((may_alias)) u16a;

static inline uint8_t *host(uint32_t a) {
    return g_region[(a >> 24) & 0x1F] + (a & 0x00FFFFFF);
}
static inline uint32_t mem_r32(uint32_t a) { return *(u32a *)host(a); }
static inline uint32_t mem_r16(uint32_t a) { return *(u16a *)host(a); }
static inline uint32_t mem_r8(uint32_t a)  { return *host(a); }
static inline void mem_w32(uint32_t a, uint32_t v) { *(u32a *)host(a) = v; }
static inline void mem_w16(uint32_t a, uint16_t v) { *(u16a *)host(a) = v; }
static inline void mem_w8(uint32_t a, uint8_t v)   { *host(a) = v; }

/* unaligned word access, little-endian (formulas as in PPSSPP's interpreter) */
static inline uint32_t op_lwl(uint32_t rt, uint32_t a) {
    uint32_t s = (a & 3) * 8, w = mem_r32(a & ~3u);
    return (rt & (0x00FFFFFFu >> s)) | (w << (24 - s));
}
static inline uint32_t op_lwr(uint32_t rt, uint32_t a) {
    uint32_t s = (a & 3) * 8, w = mem_r32(a & ~3u);
    return (rt & (0xFFFFFF00u << (24 - s))) | (w >> s);
}
static inline void op_swl(uint32_t a, uint32_t rt) {
    uint32_t s = (a & 3) * 8, w = mem_r32(a & ~3u);
    mem_w32(a & ~3u, (w & (0xFFFFFF00u << s)) | (rt >> (24 - s)));
}
static inline void op_swr(uint32_t a, uint32_t rt) {
    uint32_t s = (a & 3) * 8, w = mem_r32(a & ~3u);
    mem_w32(a & ~3u, (w & (0x00FFFFFFu >> (24 - s))) | (rt << s));
}

/* ---- ALU helpers ---- */
static inline uint32_t ror32(uint32_t x, uint32_t n) { n &= 31; return n ? (x >> n) | (x << (32 - n)) : x; }
static inline uint32_t clz32(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32u; }
static inline uint32_t wsbh(uint32_t x) { return ((x & 0x00FF00FFu) << 8) | ((x >> 8) & 0x00FF00FFu); }
static inline uint32_t bitrev32(uint32_t x) {
    x = ((x >> 1) & 0x55555555u) | ((x & 0x55555555u) << 1);
    x = ((x >> 2) & 0x33333333u) | ((x & 0x33333333u) << 2);
    x = ((x >> 4) & 0x0F0F0F0Fu) | ((x & 0x0F0F0F0Fu) << 4);
    return __builtin_bswap32(x);
}
/* Allegrex division corner cases (divide by zero, INT_MIN / -1) */
static inline void op_div(Ctx *c, int32_t a, int32_t b) {
    if (b == 0) { c->lo = a < 0 ? 1u : 0xFFFFFFFFu; c->hi = (uint32_t)a; }
    else if (a == INT32_MIN && b == -1) { c->lo = 0x80000000u; c->hi = 0xFFFFFFFFu; }
    else { c->lo = (uint32_t)(a / b); c->hi = (uint32_t)(a % b); }
}
static inline void op_divu(Ctx *c, uint32_t a, uint32_t b) {
    if (b == 0) { c->lo = a <= 0xFFFFu ? 0xFFFFu : 0xFFFFFFFFu; c->hi = a; }
    else { c->lo = a / b; c->hi = a % b; }
}

/* ---- FPU helpers: out-of-range / NaN conversions saturate like the PSP ---- */
static inline int32_t fpu_sat(float x, float r) {
    if (x != x) return 0x7FFFFFFF;
    if (r >= 2147483648.0f) return 0x7FFFFFFF;
    if (r < -2147483648.0f) return (int32_t)0x80000000;
    return (int32_t)r;
}
static inline int32_t fpu_round_w(float x) { return fpu_sat(x, rintf(x)); }
static inline int32_t fpu_trunc_w(float x) { return fpu_sat(x, truncf(x)); }
static inline int32_t fpu_ceil_w(float x)  { return fpu_sat(x, ceilf(x)); }
static inline int32_t fpu_floor_w(float x) { return fpu_sat(x, floorf(x)); }
static inline int32_t fpu_cvt_w(Ctx *c, float x) {
    switch (c->fcr31 & 3) {
    case 0:  return fpu_round_w(x);
    case 1:  return fpu_trunc_w(x);
    case 2:  return fpu_ceil_w(x);
    default: return fpu_floor_w(x);
    }
}
static inline uint32_t fpu_cmp(float a, float b, int cond) {
    int un = (a != a) || (b != b);
    return ((cond & 1) && un) || ((cond & 2) && !un && a == b) || ((cond & 4) && !un && a < b);
}
static inline uint32_t fpu_cfc1(Ctx *c, int r) {
    if (r == 31) return (c->fcr31 & ~(1u << 23)) | (c->fcc ? 1u << 23 : 0);
    return r == 0 ? 0x00003351u : 0;   /* FIR as reported by Allegrex */
}
static inline void fpu_ctc1(Ctx *c, int r, uint32_t v) {
    if (r == 31) { c->fcr31 = v & 0x0183FFFFu; c->fcc = (v >> 23) & 1; }
}

/* ---- runtime entry points (implemented in port/runtime) ---- */
void call_indirect(Ctx *c, uint32_t addr);
void hle_call(Ctx *c, uint32_t import_index);
void hle_syscall(Ctx *c, uint32_t code, uint32_t pc);
void hle_halt(Ctx *c, uint32_t pc);
void vfpu_exec(Ctx *c, uint32_t pc, uint32_t insn);
void recomp_break(Ctx *c, uint32_t pc);
void recomp_unknown(Ctx *c, uint32_t pc, uint32_t insn);
void recomp_fell_off(Ctx *c, uint32_t pc);
