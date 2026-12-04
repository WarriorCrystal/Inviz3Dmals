/* Internal runtime declarations shared by the HLE modules. */
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include "recomp.h"
#include "platform.h"

/* ---- argument / return helpers (PSP ABI: a0-a3 = r4-r7, then t0-t3 = r8-r11) ---- */
#define A(n)   (c->r[4 + (n)])
#define AS(n)  ((int32_t)c->r[4 + (n)])
#define RET(v) do { c->r[2] = (uint32_t)(v); } while (0)
#define RET64(v) do { uint64_t _v = (v); c->r[2] = (uint32_t)_v; c->r[3] = (uint32_t)(_v >> 32); } while (0)

typedef void (*HleFn)(Ctx *c);
typedef struct { const char *name; HleFn fn; } HleEntry;

/* each module exports a NULL-terminated table */
extern const HleEntry hle_kernel[], hle_io[], hle_misc[], hle_audio[], hle_ge[], hle_cam[], hle_sas[], hle_atrac[],
    hle_mpeg[];

/* ---- logging ---- */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern int g_log_hle;   /* log every HLE call (first N per function) */

/* ---- memory ---- */
#define RAM_BASE   0x08000000u
#define RAM_SIZE   0x02000000u
#define USER_BASE  0x08800000u
#define USER_END   0x0A000000u
#define VRAM_BASE  0x04000000u
#define VRAM_SIZE  0x00400000u
#define SCRATCH_BASE 0x00010000u
#define SCRATCH_SIZE 0x00004000u

static inline int guest_valid(uint32_t a, uint32_t len) {
    uint32_t m = a & 0x1FFFFFFF;
    return (m >= RAM_BASE && m + len <= RAM_BASE + RAM_SIZE) ||
           (m >= VRAM_BASE && m + len <= VRAM_BASE + VRAM_SIZE) ||
           (m >= SCRATCH_BASE && m + len <= SCRATCH_BASE + SCRATCH_SIZE);
}
static inline void *gptr(uint32_t a) { return a ? (void *)host(a) : NULL; }
static inline const char *gstr(uint32_t a) { return a ? (const char *)host(a) : ""; }

void mem_init(void);
void hle_init(void);
GuestFn find_func(uint32_t addr);

/* ---- sysmem (guest heap for partition memory, stacks, runtime buffers) ---- */
uint32_t sysmem_alloc(uint32_t size, int high, uint32_t align, const char *name, int *uid_out);
int sysmem_free_uid(int uid);
uint32_t sysmem_block_addr(int uid);
uint32_t sysmem_free_total(void);
uint32_t sysmem_max_free(void);
void sysmem_init(uint32_t lo, uint32_t hi);

/* ---- kernel / scheduler ---- */
void kernel_boot(void);                         /* never returns on the calling host thread */
void kernel_check(Ctx *c);                      /* after every HLE call: timers, preemption */
void kernel_delay(Ctx *c, uint64_t us, int cb); /* block current thread */
void kernel_wait_vblank(Ctx *c, int cb);
uint32_t kernel_vcount(void);
uint32_t kernel_current_uid(void);
uint64_t kernel_time_us(void);                  /* guest clock (us since boot) */
void kernel_call_guest(uint32_t fn, int nargs, const uint32_t *args);   /* interrupt-style call */
uint32_t kernel_call_guest_on(Ctx *c, uint32_t fn, int nargs, const uint32_t *args); /* callback on this thread */

/* ---- converted audio (IMA ADPCM WAV), shared by atrac.c and mpeg.c ---- */
typedef struct ImaFile ImaFile;
ImaFile *ima_open(const char *path);
uint32_t ima_total(ImaFile *f);                 /* samples per channel */
uint32_t ima_rate(ImaFile *f);                  /* sample rate (Hz) */
int16_t ima_get(ImaFile *f, uint32_t sample, int ch);
void ima_close(ImaFile *f);
void kernel_raise_ge_interrupt(uint32_t handler, uint32_t arg, uint32_t sig);
void kernel_wake_idle(void);                       /* big lock held: an event is pending */
int kernel_create_uid(int type, void *obj);
void *kernel_get_uid(int uid, int type);
void kernel_free_uid(int uid);

enum { UID_THREAD = 1, UID_SEMA, UID_EVF, UID_MUTEX, UID_CALLBACK, UID_MEMBLOCK, UID_GELIST, UID_OTHER };

/* PSP kernel error codes */
#define SCE_KERNEL_ERROR_UNKNOWN_UID   0x800200CBu
#define SCE_KERNEL_ERROR_NO_MEMORY     0x80020190u
#define SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT 0x800200D2u
#define SCE_KERNEL_ERROR_UNKNOWN_THID  0x80020198u
#define SCE_KERNEL_ERROR_UNKNOWN_SEMID 0x80020199u
#define SCE_KERNEL_ERROR_UNKNOWN_EVFID 0x8002019Au
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT  0x800201A8u
#define SCE_KERNEL_ERROR_WAIT_CANCEL   0x800201A9u
#define SCE_KERNEL_ERROR_WAIT_DELETE   0x800201B5u
#define SCE_KERNEL_ERROR_SEMA_ZERO     0x800201ADu
#define SCE_KERNEL_ERROR_SEMA_OVF      0x800201AEu
#define SCE_KERNEL_ERROR_EVF_COND      0x800201AFu
#define SCE_KERNEL_ERROR_EVF_MULTI     0x800201B0u
#define SCE_KERNEL_ERROR_NOT_DORMANT   0x800201A4u
#define SCE_KERNEL_ERROR_DORMANT       0x800201A2u
#define SCE_KERNEL_ERROR_UNKNOWN_MUTEXID 0x800201C3u
#define SCE_KERNEL_ERROR_MUTEX_LOCKED  0x800201C4u
#define SCE_KERNEL_ERROR_MUTEX_UNLOCKED 0x800201C5u
#define SCE_KERNEL_ERROR_MUTEX_RECURSIVE 0x800201C7u
#define SCE_KERNEL_ERROR_MUTEX_UNLOCK_UNDERFLOW 0x800201C7u
#define SCE_ERROR_NOT_SUPPORTED        0x80000004u
#define SCE_ERROR_ERRNO_ENOENT         0x80010002u
#define SCE_ERROR_ERRNO_EBADF          0x80010009u

/* ---- io ---- */
void io_init(void);
uint32_t savedata_run(uint32_t params);   /* sceUtilitySavedata: returns base.result */

/* ---- audio ---- */
void audio_mix(int16_t *out, int frames);   /* host audio thread: mix all PSP channels */

/* ---- statistics ---- */
extern uint64_t g_hle_calls;
void hle_top_calls(char *out, size_t n);
void hle_top_time(char *out, size_t n);
uint64_t ge_list_count(void);
void ge_flush(void);            /* game side: wait until every enqueued GE list is drawn */
void ge_callbacks_ran(void);    /* kernel: queued GE callbacks have run */
int ge_idle(void);              /* no GE list queued or being drawn */
void ge_pause(int on);          /* HOME/sleep/exit: stop the GE worker between lists */
void ge_status(void);
uint64_t ge_draw_count(void);
