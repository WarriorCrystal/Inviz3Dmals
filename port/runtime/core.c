/* Core runtime: guest memory, function lookup, HLE dispatch, traps, logging,
 * and the guest partition-memory allocator. */
#include <stdio.h>
#include <stdlib.h>
#include "runtime.h"

uint8_t *g_region[32];
int g_log_hle = 1;

/* ---------------------------------------------------------------- logging */
void rt_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    size_t n = strlen(buf);
    buf[n] = '\n'; buf[n + 1] = 0;
    plat_log_write(buf);
}

void rt_fatal(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    /* keep the big lock: the whole guest stays frozen for inspection, while the
     * host main loop keeps showing the screen and the log */
    for (;;) plat_sleep_us(1000000);
}

/* ---------------------------------------------------------------- memory */
static uint8_t *ram, *vram, *scratch;

void mem_init(void) {
    ram = calloc(1, RAM_SIZE);
    vram = calloc(1, VRAM_SIZE);
    scratch = calloc(1, SCRATCH_BASE + SCRATCH_SIZE);   /* window 0 starts at address 0 */
    if (!ram || !vram || !scratch) rt_fatal("out of host memory for guest RAM");
    g_region[0x00] = scratch;
    g_region[0x04] = vram;
    g_region[0x08] = ram;
    g_region[0x09] = ram + 0x01000000;
}

/* ---------------------------------------------------------------- functions */
GuestFn find_func(uint32_t addr) {
    addr &= 0x3FFFFFFF;
    uint32_t lo = 0, hi = g_func_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_funcs[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo < g_func_count && g_funcs[lo].addr == addr) return g_funcs[lo].fn;
    return NULL;
}

static int import_index_for(uint32_t addr) {
    for (uint32_t i = 0; i < g_import_count; i++)
        if (g_imports[i].stub == addr) return (int)i;
    return -1;
}

/* Indirect calls (C++ virtual calls, callbacks) are frequent: remember recent
 * targets in a direct-mapped cache in front of the binary search. */
#define ICACHE_BITS 12
static struct { uint32_t addr; GuestFn fn; } icache[1u << ICACHE_BITS];

void call_indirect(Ctx *c, uint32_t addr) {
    uint32_t a = addr & 0x3FFFFFFF;
    uint32_t slot = (a >> 2) & ((1u << ICACHE_BITS) - 1);
    if (icache[slot].addr == a && icache[slot].fn) { icache[slot].fn(c); return; }
    GuestFn fn = find_func(addr);
    if (fn) { icache[slot].addr = a; icache[slot].fn = fn; fn(c); return; }
    int imp = import_index_for(addr);
    if (imp >= 0) { hle_call(c, (uint32_t)imp); return; }
    rt_fatal("call_indirect: no function at %08X (ra=%08X)", (unsigned)addr, (unsigned)c->r[31]);
}

void recomp_break(Ctx *c, uint32_t pc) {
    rt_fatal("break instruction at %08X (ra=%08X)", (unsigned)pc, (unsigned)c->r[31]);
}
void recomp_unknown(Ctx *c, uint32_t pc, uint32_t insn) {
    (void)c;
    rt_fatal("unknown instruction %08X at %08X", (unsigned)insn, (unsigned)pc);
}
void recomp_fell_off(Ctx *c, uint32_t pc) {
    (void)c;
    rt_fatal("execution fell off the end of code at %08X", (unsigned)pc);
}
void hle_syscall(Ctx *c, uint32_t code, uint32_t pc) {
    (void)c;
    rt_fatal("raw syscall %X at %08X", (unsigned)code, (unsigned)pc);
}
void hle_halt(Ctx *c, uint32_t pc) {
    (void)c;
    rt_fatal("halt at %08X", (unsigned)pc);
}

/* ---------------------------------------------------------------- HLE dispatch */
static HleFn *resolved;
static uint16_t *call_counts;

static const HleEntry *const all_tables[] = { hle_kernel, hle_io, hle_misc, hle_audio, hle_ge, hle_cam, hle_sas, hle_atrac,
                                              hle_mpeg };

static int is_network_lib(const char *lib) {
    static const char *const nets[] = { "sceNet", "sceNp", "sceHttp", "sceSsl", "sceGameUpdate",
                                        "sceWlan", "scePspNpDrm" };
    for (size_t i = 0; i < sizeof nets / sizeof *nets; i++)
        if (!strncmp(lib, nets[i], strlen(nets[i]))) return 1;
    return 0;
}

static void hle_unimplemented(Ctx *c) {
    (void)c;
    /* real handling is in hle_call, which knows the import index */
}

void hle_init(void) {
    resolved = calloc(g_import_count, sizeof *resolved);
    call_counts = calloc(g_import_count, sizeof *call_counts);
    int found = 0;
    for (uint32_t i = 0; i < g_import_count; i++) {
        resolved[i] = hle_unimplemented;
        for (size_t t = 0; t < sizeof all_tables / sizeof *all_tables; t++)
            for (const HleEntry *e = all_tables[t]; e->name; e++)
                if (!strcmp(e->name, g_imports[i].name)) { resolved[i] = e->fn; found++; goto next; }
    next:;
    }
    rt_log("HLE: %d of %u imports implemented", found, (unsigned)g_import_count);
}

uint64_t g_hle_calls;
static uint32_t *interval_counts;
static uint64_t *interval_us;           /* wall time inside each import (blocking calls include the wait) */
static uint32_t *interval_n;            /* calls, for the same interval */

/* "name xN, ..." of the most frequent imports since the last call (for status lines) */
void hle_top_calls(char *out, size_t n) {
    out[0] = 0;
    if (!interval_counts) return;
    size_t used = 0;
    for (int k = 0; k < 6; k++) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < g_import_count; i++)
            if (interval_counts[i] > best) { best = interval_counts[i]; bi = i; }
        if (!best) break;
        used += (size_t)snprintf(out + used, n > used ? n - used : 0, "%s%s x%u", k ? ", " : "",
                                 g_imports[bi].name, (unsigned)best);
        interval_counts[bi] = 0;
    }
    memset(interval_counts, 0, g_import_count * sizeof *interval_counts);
}

/* "name N ms, ..." of the imports that took the most time since the last call */
void hle_top_time(char *out, size_t n) {
    out[0] = 0;
    if (!interval_us) return;
    size_t used = 0;
    for (int k = 0; k < 6; k++) {
        uint64_t best = 0; uint32_t bi = 0;
        for (uint32_t i = 0; i < g_import_count; i++)
            if (interval_us[i] > best) { best = interval_us[i]; bi = i; }
        if (best < 1000) break;
        used += (size_t)snprintf(out + used, n > used ? n - used : 0, "%s%s %llu ms/%u", k ? ", " : "",
                                 g_imports[bi].name, (unsigned long long)(best / 1000), (unsigned)interval_n[bi]);
        interval_us[bi] = 0;
    }
    memset(interval_us, 0, g_import_count * sizeof *interval_us);
    memset(interval_n, 0, g_import_count * sizeof *interval_n);
}

int g_prof_calls;   /* debug.txt "prof 1": time every import for the status line */
void hle_call(Ctx *c, uint32_t idx) {
    const ImportEntry *imp = &g_imports[idx];
    g_hle_calls++;
    if (!interval_counts) {
        interval_counts = calloc(g_import_count, sizeof *interval_counts);
        interval_us = calloc(g_import_count, sizeof *interval_us);
        interval_n = calloc(g_import_count, sizeof *interval_n);
    }
    interval_n[idx]++;
    interval_counts[idx]++;
    uint64_t t0 = g_prof_calls ? plat_time_us() : 0;
    HleFn fn = resolved[idx];
    uint16_t n = call_counts[idx];
    if (n < 0xFFFF) call_counts[idx] = n + 1;
    if (fn == hle_unimplemented) {
        /* network/PSN: report "not available"; everything else: succeed quietly */
        uint32_t ret = is_network_lib(imp->lib) ? 0x80410001u : 0;
        if (n == 0)
            rt_log("UNIMPL %s::%s(%X, %X, %X, %X) -> %X", imp->lib, imp->name,
                   (unsigned)A(0), (unsigned)A(1), (unsigned)A(2), (unsigned)A(3), (unsigned)ret);
        RET(ret);
    } else {
        uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3);
        fn(c);
        if (g_log_hle && n < 8)
            rt_log("%s(%X, %X, %X, %X) -> %X  [ra %08X]", imp->name, (unsigned)a0, (unsigned)a1,
                   (unsigned)a2, (unsigned)a3, (unsigned)c->r[2], (unsigned)c->r[31]);
    }
    if (g_prof_calls) interval_us[idx] += plat_time_us() - t0;
    kernel_check(c);
}

/* ---------------------------------------------------------------- sysmem */
/* first-fit allocator over the user partition, block list kept in host memory */
typedef struct Block { uint32_t addr, size; int uid; int used; char name[32]; struct Block *next; } Block;
static Block *blocks;

void sysmem_init(uint32_t lo, uint32_t hi) {
    blocks = calloc(1, sizeof *blocks);
    blocks->addr = lo;
    blocks->size = hi - lo;
}

static Block *split(Block *b, uint32_t at) {      /* split b so a new block starts at `at` */
    Block *n = calloc(1, sizeof *n);
    n->addr = at;
    n->size = b->addr + b->size - at;
    n->next = b->next;
    b->size = at - b->addr;
    b->next = n;
    return n;
}

uint32_t sysmem_alloc(uint32_t size, int high, uint32_t align, const char *name, int *uid_out) {
    if (align < 256) align = 256;
    size = (size + 255) & ~255u;
    Block *pick = NULL;
    uint32_t at = 0;
    for (Block *b = blocks; b; b = b->next) {
        if (b->used) continue;
        uint32_t a = high ? ((b->addr + b->size - size) & ~(align - 1))
                          : ((b->addr + align - 1) & ~(align - 1));
        if (a < b->addr || a + size > b->addr + b->size) continue;
        if (!pick || (high ? a > at : a < at)) { pick = b; at = a; }
    }
    if (!pick) return 0;
    Block *b = pick;
    if (at > b->addr) b = split(b, at);
    if (b->size > size) split(b, b->addr + size);
    b->used = 1;
    snprintf(b->name, sizeof b->name, "%s", name ? name : "");
    b->uid = kernel_create_uid(UID_MEMBLOCK, b);
    if (uid_out) *uid_out = b->uid;
    return b->addr;
}

int sysmem_free_uid(int uid) {
    Block *b = kernel_get_uid(uid, UID_MEMBLOCK);
    if (!b) return -1;
    b->used = 0;
    kernel_free_uid(uid);
    for (Block *x = blocks; x && x->next; ) {       /* coalesce */
        if (!x->used && !x->next->used) {
            Block *n = x->next;
            x->size += n->size;
            x->next = n->next;
            free(n);
        } else x = x->next;
    }
    return 0;
}

uint32_t sysmem_block_addr(int uid) {
    Block *b = kernel_get_uid(uid, UID_MEMBLOCK);
    return b ? b->addr : 0;
}
uint32_t sysmem_free_total(void) {
    uint32_t t = 0;
    for (Block *b = blocks; b; b = b->next) if (!b->used) t += b->size;
    return t;
}
uint32_t sysmem_max_free(void) {
    uint32_t m = 0;
    for (Block *b = blocks; b; b = b->next) if (!b->used && b->size > m) m = b->size;
    return m;
}
