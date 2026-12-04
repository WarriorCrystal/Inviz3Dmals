/* Display, controller, RTC, power, UMD, impose and sceUtility dialogs. */
#include <stdio.h>
#include <time.h>
#include "runtime.h"
#include "gpu.h"

/* ------------------------------------------------------------------ display */
static PlatFrame frame;

static void h_DisplaySetMode(Ctx *c) { RET(0); }
static void h_DisplaySetFrameBuf(Ctx *c) {
    extern void ge_flush(void);
    ge_flush();                                 /* deferred GE lists finish before a flip */
    frame.addr = A(0); frame.stride = A(1); frame.format = A(2);
    plat_set_frame(&frame);
    if (A(0)) gpu_present(A(0), A(1), A(2));    /* the frame drawn into this buffer is done */
    RET(0);
}
static void h_DisplayWaitVblankStart(Ctx *c) { kernel_wait_vblank(c, 0); RET(0); }
static void h_DisplayGetVcount(Ctx *c) { RET(kernel_vcount()); }

/* ------------------------------------------------------------------ ctrl */
static void fill_ctrl(Ctx *c, uint32_t buf, int count) {
    uint32_t b = plat_buttons();
    uint8_t x, y;
    plat_analog(&x, &y);
    for (int i = 0; i < count; i++) {
        uint32_t p = buf + 16 * i;
        mem_w32(p, (uint32_t)kernel_time_us());
        mem_w32(p + 4, b);
        mem_w8(p + 8, x);
        mem_w8(p + 9, y);
        for (int k = 10; k < 16; k++) mem_w8(p + k, 0);
    }
}
static void h_CtrlSetSamplingCycle(Ctx *c) { RET(0); }
static void h_CtrlSetSamplingMode(Ctx *c) { RET(1); }
static void h_CtrlPeekBufferPositive(Ctx *c) {
    int n = AS(1) < 1 ? 1 : AS(1);
    fill_ctrl(c, A(0), n);
    RET(n);
}
static void h_CtrlReadBufferPositive(Ctx *c) {
    int n = AS(1) < 1 ? 1 : AS(1);
    kernel_wait_vblank(c, 0);           /* reads block until the next sample (vblank) */
    fill_ctrl(c, A(0), n);
    RET(n);
}

/* ------------------------------------------------------------------ RTC */
/* ticks are microseconds since 0001-01-01 00:00:00 */
#define UNIX_EPOCH_TICKS 62135596800000000ull

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;   /* days since 1970-01-01 */
}
static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = (int)(yoe + era * 400) + (*m <= 2);
}
static uint64_t now_ticks(void) {
    return UNIX_EPOCH_TICKS + (uint64_t)time(NULL) * 1000000ull + kernel_time_us() % 1000000ull;
}
static uint64_t dt_to_ticks(uint32_t p) {
    int64_t days = days_from_civil(mem_r16(p), mem_r16(p + 2), mem_r16(p + 4));
    uint64_t secs = (uint64_t)(days * 86400) + mem_r16(p + 6) * 3600u + mem_r16(p + 8) * 60u + mem_r16(p + 10);
    return UNIX_EPOCH_TICKS + secs * 1000000ull + mem_r32(p + 12);
}
static void ticks_to_dt(uint64_t t, uint32_t p) {
    int64_t us = (int64_t)(t - UNIX_EPOCH_TICKS);
    int64_t secs = us / 1000000, days = secs / 86400;
    int64_t rem = secs % 86400;
    if (rem < 0) { rem += 86400; days--; }
    int y; unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    mem_w16(p, (uint16_t)y); mem_w16(p + 2, (uint16_t)m); mem_w16(p + 4, (uint16_t)d);
    mem_w16(p + 6, (uint16_t)(rem / 3600)); mem_w16(p + 8, (uint16_t)(rem / 60 % 60));
    mem_w16(p + 10, (uint16_t)(rem % 60)); mem_w32(p + 12, (uint32_t)(us % 1000000));
}
static uint64_t rd64(uint32_t p) { return mem_r32(p) | (uint64_t)mem_r32(p + 4) << 32; }
static void wr64(uint32_t p, uint64_t v) { mem_w32(p, (uint32_t)v); mem_w32(p + 4, (uint32_t)(v >> 32)); }

static void h_RtcGetTickResolution(Ctx *c) { RET(1000000); }
static void h_RtcGetCurrentTick(Ctx *c) { wr64(A(0), now_ticks()); RET(0); }
static void h_RtcGetCurrentClockLocalTime(Ctx *c) { ticks_to_dt(now_ticks(), A(0)); RET(0); }
static void h_RtcGetDayOfWeek(Ctx *c) {
    int64_t days = days_from_civil(AS(0), A(1), A(2));
    RET((uint32_t)(((days % 7) + 7 + 4) % 7));      /* 1970-01-01 was a Thursday */
}
static void h_RtcGetTick(Ctx *c) { wr64(A(1), dt_to_ticks(A(0))); RET(0); }
static void h_RtcSetTick(Ctx *c) { ticks_to_dt(rd64(A(1)), A(0)); RET(0); }
static void h_RtcTickAddDays(Ctx *c) {
    int64_t n = (int64_t)((uint64_t)A(2) | (uint64_t)A(3) << 32);
    wr64(A(0), rd64(A(1)) + (uint64_t)(n * 86400000000ll)); RET(0);
}
static void h_RtcTickAddMinutes(Ctx *c) {
    int64_t n = (int64_t)((uint64_t)A(2) | (uint64_t)A(3) << 32);
    wr64(A(0), rd64(A(1)) + (uint64_t)(n * 60000000ll)); RET(0);
}

/* ------------------------------------------------------------------ power / umd / impose */
static void h_Zero(Ctx *c) { RET(0); }
static void h_One(Ctx *c) { RET(1); }
static void h_PowerCpu(Ctx *c) { RET(333); }
static void h_PowerBus(Ctx *c) { RET(166); }

/* ------------------------------------------------------------------ sceUtility */
static void h_UtilityGetSystemParamInt(Ctx *c) {
    uint32_t v = 0;
    switch (A(0)) {
    case 2: v = 1; break;            /* adhoc channel: auto */
    case 4: v = 1; break;            /* date format MM/DD/YYYY */
    case 5: v = 0; break;            /* 24h clock */
    case 8: v = 1; break;            /* language: English */
    case 9: v = 1; break;            /* confirm button: X (US) */
    default: v = 0;
    }
    if (A(1)) mem_w32(A(1), v);
    RET(0);
}
static void h_UtilityGetSystemParamString(Ctx *c) {
    const char *nick = "PLAYER";
    if (A(1) && A(2)) {
        size_t n = strlen(nick) + 1 < A(2) ? strlen(nick) + 1 : A(2);
        memcpy(gptr(A(1)), nick, n);
    }
    RET(0);
}

/* System dialogs. The PSP runs one utility dialog at a time: GetStatus of any
 * type other than the current one returns SCE_ERROR_UTILITY_WRONG_TYPE (games
 * rely on this - inviZimals treats 0 from an idle dialog as "it just closed").
 * Status: NONE(0) -> INIT(1) -> VISIBLE(2) -> QUIT(3) -> FINISHED(4) -> NONE.
 * There is no dialog UI yet: each dialog answers immediately and closes. */
#define ERR_UTILITY_WRONG_TYPE 0x80110005u
#define ERR_UTILITY_BUSY       0x80110001u
typedef struct { int status; uint32_t params; int updates; } Dialog;
enum { DLG_MSG, DLG_SAVE, DLG_OSK, DLG_SHOT, DLG_NETCONF, DLG_NPSIGNIN, DLG_COUNT };
static Dialog dlgs[DLG_COUNT];
static int cur_dialog = -1;

/* write a UTF-16 string into the guest */
static void put_utf16(uint32_t dst, const char *s, uint32_t limit) {
    uint32_t i = 0;
    for (; s[i] && i + 1 < limit; i++) mem_w16(dst + 2 * i, (uint8_t)s[i]);
    mem_w16(dst + 2 * i, 0);
}

/* on-screen keyboard: return the existing text, or the system nickname */
static void osk_answer(uint32_t p) {
    uint32_t nfields = mem_r32(p + 0x30), fields = mem_r32(p + 0x34);
    for (uint32_t i = 0; i < nfields && i < 8 && fields; i++) {
        uint32_t f = fields + i * 0x34;
        uint32_t in = mem_r32(f + 32), out = mem_r32(f + 40), limit = mem_r32(f + 48);
        char text[64] = "PLAYER", hint[64] = "Name";
        if (in && mem_r16(in)) {
            int k = 0;
            while (k < 63 && mem_r16(in + 2 * k)) { text[k] = (char)mem_r16(in + 2 * k); k++; }
            text[k] = 0;
        }
        uint32_t desc = mem_r32(f + 28);
        if (desc && mem_r16(desc)) {
            int k = 0;
            while (k < 63 && mem_r16(desc + 2 * k)) { uint16_t ch = mem_r16(desc + 2 * k); hint[k] = ch < 128 ? (char)ch : '?'; k++; }
            hint[k] = 0;
        }
        /* the 3DS system keyboard, unless this is a scripted test run */
        int cap = limit ? (int)(limit < 63 ? limit : 63) : 16;
        char typed[64];
        if (plat_text_input(hint, text, typed, cap + 1)) snprintf(text, sizeof text, "%s", typed);
        if (out) put_utf16(out, text, limit ? limit : 16);
        mem_w32(f + 36, (uint32_t)strlen(text));
        mem_w32(f + 44, 2);                          /* result: text changed */
        rt_log("osk: field %u -> \"%s\"", (unsigned)i, text);
    }
    mem_w32(p + 0x38, 0);
}

static void dlg_init(Ctx *c, int d) {
    if (cur_dialog >= 0 && cur_dialog != d && dlgs[cur_dialog].status != 0) { RET(ERR_UTILITY_BUSY); return; }
    cur_dialog = d;
    dlgs[d].status = 1; dlgs[d].params = A(0); dlgs[d].updates = 0;
    if (A(0)) mem_w32(A(0) + 0x1C, 0);              /* base.result */
    if (d == DLG_SAVE && A(0)) mem_w32(A(0) + 0x1C, savedata_run(A(0)));
    if (d == DLG_OSK && A(0)) osk_answer(A(0));
    if (d == DLG_MSG && A(0)) {
        rt_log("message dialog: %s", gstr(A(0) + 0x3C));
        mem_w32(A(0) + 0x240, 1);                   /* buttonPressed = yes */
    }
    if ((d == DLG_NETCONF || d == DLG_NPSIGNIN) && A(0))
        mem_w32(A(0) + 0x1C, 0x80110001u);           /* no network: report failure/cancel */
    RET(0);
}
static void dlg_update(Ctx *c, int d) {
    if (cur_dialog != d) { RET(ERR_UTILITY_WRONG_TYPE); return; }
    if (dlgs[d].status == 1) dlgs[d].status = 2;
    else if (dlgs[d].status == 2 && ++dlgs[d].updates >= 2) dlgs[d].status = 3;
    RET(0);
}
static void dlg_status(Ctx *c, int d) {
    if (cur_dialog != d) { RET(ERR_UTILITY_WRONG_TYPE); return; }
    int s = dlgs[d].status;
    if (s == 1) dlgs[d].status = 2;
    if (s == 4) dlgs[d].status = 0;
    RET(s);
}
static void dlg_shutdown(Ctx *c, int d) {
    if (cur_dialog != d) { RET(ERR_UTILITY_WRONG_TYPE); return; }
    dlgs[d].status = 4;
    RET(0);
}

#define DIALOG(N, D) \
    static void h_##N##Init(Ctx *c) { dlg_init(c, D); } \
    static void h_##N##Update(Ctx *c) { dlg_update(c, D); } \
    static void h_##N##Status(Ctx *c) { dlg_status(c, D); } \
    static void h_##N##Shutdown(Ctx *c) { dlg_shutdown(c, D); }
DIALOG(Msg, DLG_MSG)
DIALOG(Save, DLG_SAVE)
DIALOG(Osk, DLG_OSK)
DIALOG(Shot, DLG_SHOT)
DIALOG(Net, DLG_NETCONF)
DIALOG(Np, DLG_NPSIGNIN)

const HleEntry hle_misc[] = {
    { "sceDisplaySetMode", h_DisplaySetMode },
    { "sceDisplaySetFrameBuf", h_DisplaySetFrameBuf },
    { "sceDisplayWaitVblankStart", h_DisplayWaitVblankStart },
    { "sceDisplayGetVcount", h_DisplayGetVcount },
    { "sceCtrlSetSamplingCycle", h_CtrlSetSamplingCycle },
    { "sceCtrlSetSamplingMode", h_CtrlSetSamplingMode },
    { "sceCtrlPeekBufferPositive", h_CtrlPeekBufferPositive },
    { "sceCtrlReadBufferPositive", h_CtrlReadBufferPositive },
    { "sceRtcGetTickResolution", h_RtcGetTickResolution },
    { "sceRtcGetCurrentTick", h_RtcGetCurrentTick },
    { "sceRtcGetCurrentClockLocalTime", h_RtcGetCurrentClockLocalTime },
    { "sceRtcGetDayOfWeek", h_RtcGetDayOfWeek },
    { "sceRtcGetTick", h_RtcGetTick },
    { "sceRtcSetTick", h_RtcSetTick },
    { "sceRtcTickAddDays", h_RtcTickAddDays },
    { "sceRtcTickAddMinutes", h_RtcTickAddMinutes },
    { "scePowerGetCpuClockFrequencyInt", h_PowerCpu },
    { "scePowerGetBusClockFrequencyInt", h_PowerBus },
    { "scePowerRegisterCallback", h_Zero },
    { "scePowerUnregisterCallback", h_Zero },
    { "scePowerSetClockFrequency", h_Zero },
    { "sceUmdCheckMedium", h_One },
    { "sceImposeSetLanguageMode", h_Zero },
    { "sceUtilityGetSystemParamInt", h_UtilityGetSystemParamInt },
    { "sceUtilityGetSystemParamString", h_UtilityGetSystemParamString },
    { "sceUtilityLoadModule", h_Zero },
    { "sceUtilityUnloadModule", h_Zero },
    { "sceUtilityMsgDialogInitStart", h_MsgInit },
    { "sceUtilityMsgDialogUpdate", h_MsgUpdate },
    { "sceUtilityMsgDialogGetStatus", h_MsgStatus },
    { "sceUtilityMsgDialogShutdownStart", h_MsgShutdown },
    { "sceUtilitySavedataInitStart", h_SaveInit },
    { "sceUtilitySavedataUpdate", h_SaveUpdate },
    { "sceUtilitySavedataGetStatus", h_SaveStatus },
    { "sceUtilitySavedataShutdownStart", h_SaveShutdown },
    { "sceUtilityOskInitStart", h_OskInit },
    { "sceUtilityOskUpdate", h_OskUpdate },
    { "sceUtilityOskGetStatus", h_OskStatus },
    { "sceUtilityOskShutdownStart", h_OskShutdown },
    { "sceUtilityScreenshotInitStart", h_ShotInit },
    { "sceUtilityScreenshotUpdate", h_ShotUpdate },
    { "sceUtilityScreenshotGetStatus", h_ShotStatus },
    { "sceUtilityScreenshotShutdownStart", h_ShotShutdown },
    { "sceUtilityScreenshotContStart", h_Zero },
    { "sceUtilityNetconfInitStart", h_NetInit },
    { "sceUtilityNetconfUpdate", h_NetUpdate },
    { "sceUtilityNetconfGetStatus", h_NetStatus },
    { "sceUtilityNetconfShutdownStart", h_NetShutdown },
    { "sceUtilityNpSigninInitStart", h_NpInit },
    { "sceUtilityNpSigninUpdate", h_NpUpdate },
    { "sceUtilityNpSigninGetStatus", h_NpStatus },
    { "sceUtilityNpSigninShutdownStart", h_NpShutdown },
    { NULL, NULL }
};
