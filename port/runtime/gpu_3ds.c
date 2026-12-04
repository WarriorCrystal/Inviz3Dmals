/* GE -> PICA200 renderer (citro3d).
 *
 * Vertices are decoded on the CPU into one fixed layout (pos float3, uv float2,
 * rgba8) with skinning, morphing and lighting applied there. A tiny vertex
 * shader multiplies by one matrix that folds together world*view*proj, the PSP
 * viewport (480x272) and the 3DS top-screen rotation, so the whole PSP screen
 * maps onto the 400x240 top screen. PSP depth (0..65535) maps linearly to the
 * PICA depth range, so PSP depth functions are used unchanged.
 * Textures are decoded (swizzle, CLUT, 16/32-bit formats) into RGBA8, tiled
 * for the PICA and cached by address/format/content hash.
 */
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "runtime.h"
#include "gpu.h"
#include "vshader_shbin.h"
#include "vskin_shbin.h"

#define S(n) (g_ge.cmd[n])
#define VBUF_BYTES (4 * 1024 * 1024)
#define TEX_BUDGET (20 * 1024 * 1024)

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

typedef struct { float x, y, z, u, v; uint8_t r, g, b, a; } Vtx;   /* 24 bytes */

static C3D_RenderTarget *target;
static C3D_RenderTarget *cur_rt;          /* target the GPU draws on now (target or an Rtt) */
static uint32_t mx_w = 480, mx_h = 272;   /* PSP pixel space of the current target */
static int mx_tilt = 1;                   /* screen targets are rotated, textures are not */

/* Render to texture. The game draws some pictures into small offscreen buffers and
 * samples them as textures from VRAM (creature shadows: a 64x64 4444 buffer at
 * 0x154000). Such a buffer gets a texture-backed render target; the texture lookup
 * returns that texture for the buffer's VRAM address. */
typedef struct {
    uint32_t fb, w, h, frame;
    C3D_Tex tex;
    C3D_RenderTarget *rt;
} Rtt;
#define NRTT 4
static Rtt rtts[NRTT];
static uint32_t g_rtt_draws;
static Rtt *rtt_find(uint32_t fb);
static DVLB_s *vsh_dvlb;
static shaderProgram_s program;
static int u_mvp;
static float tilt[4][4];
static Vtx *vbuf;
/* After a HOME-menu round trip (hardware only: Azahar does not show the breakage):
 *   FX_CLIP    user clip plane off (GPU registers 0x47-0x4B; citro3d never writes them,
 *              so whatever the HOME menu left there would stay)
 *   FX_ZNUDGE  through-mode depth strictly inside the clip range, not on its edges
 *   FX_RESEND  citro3d re-sends all of its GPU state and uniforms each frame (the first
 *              60 frames after a resume)
 * The 12-frame self test of December 3 (one screenshot per step, ~2 s each on hardware,
 * which made the game crawl after HOME) is gone; the WARNING breakage it chased depended
 * on junk through-mode z (see g_zflat). FX_DBLBUF, FX_RETEX and FX_SLOWCPU are unused. */
enum { FX_CLIP = 1, FX_ZNUDGE = 2, FX_RESEND = 4, FX_DBLBUF = 8, FX_ALL = 15, FX_RETEX = 16, FX_SLOWCPU = 32 };
static int fx, fx_perm, fx_step = -1, fx_active;
static uint32_t mtx_epoch;   /* bumped on resume: set_matrix sends its matrices again */
static uint32_t fx_start;
static Vtx *vbuf_a, *vbuf_b;
static uint64_t fx_draw_us, fx_c3d_us, fx_t0;
static uint32_t fx_draws, fx_frames;
static float fx_gpu_ms, fx_gpu_max, fx_cmdbuf_max;
static uint32_t vpos;                 /* vertices used this frame */
static int frame_open;
static uint32_t frame_no;
static uint32_t display_fbs[4];
static int n_display_fbs;
static uint64_t skipped_draws;
uint32_t g_trace_frame = 0xFFFFFFFF;  /* set from <data>/trace.txt: frame number to trace */
uint32_t g_shot_every = 150;          /* screenshot interval in frames (0 = off) */
static int g_texcheck;                /* record decoded textures for tools/texcheck.py */
static uint32_t g_tracetex;            /* debug.txt "tracetex <addr, decimal>": trace the frame after this texture is first used */
int g_bottom_ui;                       /* debug.txt "bottomui 1": the release bottom screen in a DEV build */
static int g_tracecam;                 /* debug.txt "tracecam 1": trace traceafter frames after the camera starts */
static uint32_t g_traceafter, g_shotburst;   /* "shotburst N": a screenshot every frame for N frames from the trace frame */          /* debug.txt "traceafter <frames>": delay for tracetex */
static uint32_t g_drawsweep;          /* debug.txt "drawsweep <frame>": draw only the first N draws per frame, N stepping every 10 frames */
static uint32_t frame_draws;
static int g_skincheck;                /* debug.txt "skincheck 1": compare fast and generic vertex paths */
static int g_fastskin = 1;             /* debug.txt "fastskin 0" = generic path for lit/skinned models */
static int g_abtest;                  /* debug.txt "abtest 1": the frame before each screenshot uses the CPU vertex path, and is saved too */
static int g_autoseal;                /* debug.txt "autoseal N": press X when the two seal copies line up (N = tolerance, degrees) */
static int g_rtt = 1;                  /* debug.txt "rtt 0": skip offscreen (render-to-texture) draws */
static int g_sliverlog;               /* debug.txt "sliverlog 1": log draws that make long thin triangles on screen */
static int g_seallog;                 /* debug.txt "seallog 1": log seal quads (world centre/direction) every frame */
static int g_rangecull = 1;            /* debug.txt "rangecull 0": draw off-range primitives */
static int g_gpuskin = 1;             /* 3D vertices decoded/skinned/lit by the GPU (debug.txt "gpuskin 0" = CPU) */
static int g_gxtile = 1;              /* transfer engine tiles the framebuffer quad (debug.txt "gxtile 0" = CPU, 2 = textures too) */
uint64_t g_prof_tile_us, g_prof_tdec_us, g_prof_vtx_us, g_prof_ndraws, g_prof_thash_us, g_prof_tnew_us, g_prof_tnew_n;

/* Profiling clock for the status line. Reading the system tick is a system call
 * (about 2.5 us in Azahar), so it only runs with debug.txt "prof 1". */
extern int g_prof_calls;
static inline uint64_t ptime(void) { return g_prof_calls ? plat_time_us() : 0; }

/* ------------------------------------------------------------------ math */
typedef float M4[4][4];

static void m_mul(M4 out, const M4 a, const M4 b) {
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
    memcpy(out, r, sizeof r);
}
static void m_from43(M4 out, const float *m) {      /* PSP 4x3: 4 columns of 3 */
    for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) out[r][c] = m[c * 3 + r];
    out[3][0] = out[3][1] = out[3][2] = 0; out[3][3] = 1;
}
static void m_from44(M4 out, const float *m) {      /* PSP 4x4: 4 columns of 4 */
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) out[r][c] = m[c * 4 + r];
}
static void xform43(const float *m, const float *v, float *o) {   /* o = M(4x3) * (v,1) */
    o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2] + m[9];
    o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2] + m[10];
    o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2] + m[11];
}
static void xform43n(const float *m, const float *v, float *o) {  /* rotation part only */
    o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2];
    o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2];
    o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2];
}
static void mul43(float *o, const float *a, const float *b) {   /* o = A * B (both PSP 4x3) */
    for (int j = 0; j < 3; j++) xform43n(a, b + j * 3, o + j * 3);
    xform43(a, b + 9, o + 9);
}
static float f24(uint32_t d) { FReg r; r.u = d << 8; return r.f; }

/* ------------------------------------------------------------------ GPU vertex path state */
/* 3D draws (not through-mode) whose vertex formats the PICA attribute loader can read
 * are drawn from a byte copy of the game's vertex data with vskin.v.pica, which does
 * the PSP's scaling, skinning, world transform and lighting. The CPU only copies. */
static DVLB_s *skin_dvlb;
static shaderProgram_s skin_prog;
static int skin_ready, cur_prog, attrs_custom;
static const char *skin_msg;         /* logged on the first frame (the log file opens after gpu_init) */
static struct {
    int bone, scl, wsc0, wsc1, uvsc, uvoff, uvwrap, defcol, emis, gamb, matamb, matdif, sel, lpos, lamb, ldif, latt;
    int b_std, b_skin, b_w1, b_tc, b_col, b_lit, b_l[4], b_p[4];
} U;
#define RBUF_BYTES (3 * 1024 * 1024)
static uint8_t *rbuf;
static uint32_t rpos;                 /* bytes of rbuf used this frame */
uint64_t g_prof_rc_us, g_prof_copy_us, g_prof_unif_us, g_cpu_why[10];
static int raw_why;
uint64_t g_prof_gpuverts, g_prof_state_us, g_prof_mtx_us, g_prof_c3d_us, g_prof_c3dcpu_us;
/* Through-mode draws without depth test never use z (no depth write either), but games
 * leave junk there (the boot WARNING screen: 0, 0.03, 429, 65535, 1.5e-36 per tile).
 * After a HOME-menu round trip a real New 3DS drew those tiles as a warped plane with
 * sawtooth edges (z-dependent; screens with z = 0 stayed right), so such draws get
 * z = 0. debug.txt "zflat 0" turns this off. */
static int g_zflat, g_zflat_on = 1;
static int g_pregall, g_pregs;   /* pregs 1: GPU register snapshots around HOME (the full-range version froze a console: off by default) */

/* Only changed state reaches citro3d: every uniform write, attribute or buffer change
 * is re-sent to the GPU with the next draw, and menus issue ~150 small draws a frame. */
static float ushadow[96][4];
static uint8_t ushadow_ok[96];
static uint32_t bshadow, bshadow_ok;
static void unif4(int id, float x, float y, float z, float w) {
    float *v = ushadow[id];
    if (ushadow_ok[id] && v[0] == x && v[1] == y && v[2] == z && v[3] == w) return;
    v[0] = x; v[1] = y; v[2] = z; v[3] = w; ushadow_ok[id] = 1;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, id, x, y, z, w);
}
static void unifb(int id, int on) {
    uint32_t bit = 1u << (id - 0x68);
    if ((bshadow_ok & bit) && !!(bshadow & bit) == !!on) return;
    bshadow_ok |= bit;
    if (on) bshadow |= bit; else bshadow &= ~bit;
    C3D_BoolUnifSet(GPU_VERTEX_SHADER, id, on);
}
static uint32_t attr_vt = 0xFFFFFFFFu;      /* vertex type the attribute loaders are set up for */
static uint32_t rb_base = 0xFFFFFFFFu;      /* rbuf offset the buffer is bound at (same vertex type) */
static uint32_t rb_vt, rb_stride;

static void std_attrs(void) {
    rb_base = 0xFFFFFFFFu;                /* the caller binds its own buffer */
    if (skin_ready) unifb(U.b_std, 1);    /* one program for all draws */
    else if (cur_prog != 0) { C3D_BindProgram(&program); cur_prog = 0; }
    if (attrs_custom) {
        C3D_AttrInfo *ai = C3D_GetAttrInfo();
        AttrInfo_Init(ai);
        AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
        AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
        AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
        attrs_custom = 0;
        attr_vt = 0xFFFFFFFFu;
    }
}

static void skin_init(void) {
    skin_dvlb = DVLB_ParseFile((u32 *)vskin_shbin, vskin_shbin_size);
    if (!skin_dvlb) return;
    shaderProgramInit(&skin_prog);
    shaderProgramSetVsh(&skin_prog, &skin_dvlb->DVLE[0]);
    shaderInstance_s *si = skin_prog.vertexShader;
#define UL(f, name) U.f = shaderInstanceGetUniformLocation(si, name)
    UL(bone, "bone"); UL(scl, "scl"); UL(wsc0, "wsc0"); UL(wsc1, "wsc1"); UL(uvsc, "uvsc"); UL(uvoff, "uvoff"); UL(uvwrap, "uvwrap");
    UL(defcol, "defcol"); UL(emis, "emis"); UL(gamb, "gamb"); UL(matamb, "matamb"); UL(matdif, "matdif");
    UL(sel, "sel"); UL(lpos, "lpos"); UL(lamb, "lamb"); UL(ldif, "ldif"); UL(latt, "latt");
    UL(b_std, "b_std"); UL(b_skin, "b_skin"); UL(b_w1, "b_w1"); UL(b_tc, "b_tc"); UL(b_col, "b_col"); UL(b_lit, "b_lit");
    char nm[8];
    for (int i = 0; i < 4; i++) {
        snprintf(nm, sizeof nm, "b_l%d", i); U.b_l[i] = shaderInstanceGetUniformLocation(si, nm);
        snprintf(nm, sizeof nm, "b_p%d", i); U.b_p[i] = shaderInstanceGetUniformLocation(si, nm);
    }
#undef UL
    int mvp2 = shaderInstanceGetUniformLocation(si, "mvp"), k2 = shaderInstanceGetUniformLocation(si, "k");
    int k1 = shaderInstanceGetUniformLocation(program.vertexShader, "k");
    rbuf = linearAlloc(RBUF_BYTES);
    /* both programs must agree on mvp (c0) and k (c4): they share those registers */
    skin_ready = rbuf && U.uvwrap >= 0 && mvp2 == u_mvp && k2 == k1 && k1 >= 0 && U.bone >= 0 && U.b_p[3] >= 0 && U.b_std >= 0;
    if (skin_ready) { C3D_BindProgram(&skin_prog); cur_prog = 1; unifb(U.b_std, 1); }
    static char msg[160];
    snprintf(msg, sizeof msg, "gpu: vertex shader for 3D models %s (mvp %d/%d, k %d/%d, bone %d, lights %d)",
           skin_ready ? "ready" : "NOT usable, CPU path", u_mvp, mvp2, k1, k2, U.bone, U.lpos);
    skin_msg = msg;
}

/* ------------------------------------------------------------------ init */
static PlatMutex *cpu_dirty_mx;      /* CPU-written framebuffer list (see gpu_mark_cpu_write) */
void gpu_init(void) {
    cpu_dirty_mx = plat_mutex_new();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4);
    target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    vsh_dvlb = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &vsh_dvlb->DVLE[0]);
    C3D_BindProgram(&program);
    u_mvp = shaderInstanceGetUniformLocation(program.vertexShader, "mvp");
    {
        int k = shaderInstanceGetUniformLocation(program.vertexShader, "k");
        if (k >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, k, 1.0f, 1.0f / 255.0f, 0.0f, 1e-12f);
    }
    skin_init();

    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);

    vbuf = vbuf_a = linearAlloc(VBUF_BYTES);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthMap(true, -1.0f, 0.0f);

    /* screen rotation, taken from citro3d itself: tilt = OrthoTilt * Ortho^-1 */
    C3D_Mtx o, ot;
    Mtx_Ortho(&o, -1, 1, -1, 1, 0, 1, true);
    Mtx_OrthoTilt(&ot, -1, 1, -1, 1, 0, 1, true);
    Mtx_Inverse(&o);
    C3D_Mtx t;
    Mtx_Multiply(&t, &ot, &o);
    for (int i = 0; i < 4; i++) {
        tilt[i][0] = t.r[i].x; tilt[i][1] = t.r[i].y; tilt[i][2] = t.r[i].z; tilt[i][3] = t.r[i].w;
    }
    /* debug knobs: <data>/debug.txt  "trace <frame>" / "shots <every_n_frames>" */
    char path[96];
    snprintf(path, sizeof path, "%s/debug.txt", plat_data_root());
    FILE *f = DEV ? fopen(path, "r") : NULL;
    if (f) {
        char key[16];
        unsigned v;
        while (fscanf(f, "%15s %u", key, &v) == 2) {
            if (!strcmp(key, "trace")) g_trace_frame = v;
            else if (!strcmp(key, "bottomui")) g_bottom_ui = (int)v;
            else if (!strcmp(key, "shots")) g_shot_every = v;
            else if (!strcmp(key, "texcheck")) g_texcheck = (int)v;
            else if (!strcmp(key, "gxtile")) g_gxtile = (int)v;
            else if (!strcmp(key, "fastskin")) g_fastskin = (int)v;
            else if (!strcmp(key, "gpuskin")) g_gpuskin = (int)v;
            else if (!strcmp(key, "rangecull")) g_rangecull = (int)v;
            else if (!strcmp(key, "seallog")) g_seallog = (int)v;
            else if (!strcmp(key, "sliverlog")) g_sliverlog = (int)v;
            else if (!strcmp(key, "rtt")) g_rtt = (int)v;
            else if (!strcmp(key, "autoseal")) g_autoseal = (int)v;
            else if (!strcmp(key, "micgain")) { extern int g_mic_gain; g_mic_gain = (int)v; }
            else if (!strcmp(key, "fakehome")) { extern int g_fake_home; g_fake_home = (int)v; }
            else if (!strcmp(key, "quitafter")) { extern int g_quit_after; g_quit_after = (int)v; }
            else if (!strcmp(key, "abtest")) g_abtest = (int)v;
            else if (!strcmp(key, "skincheck")) g_skincheck = (int)v;
            else if (!strcmp(key, "drawsweep")) g_drawsweep = v;
            else if (!strcmp(key, "tracetex")) g_tracetex = v;
            else if (!strcmp(key, "traceafter")) g_traceafter = v;
            else if (!strcmp(key, "shotburst")) g_shotburst = v;
            else if (!strcmp(key, "tracecam")) g_tracecam = (int)v;
            else if (!strcmp(key, "gedefer")) { extern int g_ge_defer; g_ge_defer = (int)v; }
            else if (!strcmp(key, "geasync")) { extern int g_ge_async; g_ge_async = (int)v; }
            else if (!strcmp(key, "vwatchlo")) { extern uint32_t g_vwatch_lo; g_vwatch_lo = v; }
            else if (!strcmp(key, "vwatchhi")) { extern uint32_t g_vwatch_hi; g_vwatch_hi = v; }
            else if (!strcmp(key, "vwatchval")) { extern uint32_t g_vwatch_lo, g_vwatch_hi, g_vwatch_val; g_vwatch_lo = g_vwatch_hi = 1; g_vwatch_val = v; }
            else if (!strcmp(key, "pregall")) g_pregall = (int)v;   /* fakehome test: write back every restorable register */
            else if (!strcmp(key, "pregs")) g_pregs = (int)v;
            else if (!strcmp(key, "zflat")) g_zflat_on = (int)v;
            else if (!strcmp(key, "prof")) { extern int g_prof_calls; g_prof_calls = (int)v; }
        }
        fclose(f);
    } else {
        g_shot_every = 0;
    }
    rt_log("gpu: citro3d ready (trace frame %d, screenshot every %u frames)", (int)g_trace_frame, (unsigned)g_shot_every);
}

/* Debug screenshot: untile the previous frame's colour buffer (240x400 RGBA8,
 * 8x8 Morton tiles) and write it rotated to screen orientation as a BMP. */
uint32_t gpu_frame_count(void) { return frame_no; }

static void save_screenshot(uint32_t frame) {
    for (int i = 0; i < NRTT; i++) {       /* render-to-texture pictures: raw RGBA, rows from the top */
        Rtt *r = &rtts[i];
        if (!r->rt || frame_no - r->frame > 2) continue;
        char p[96];
        snprintf(p, sizeof p, "%s/rtt_%05u_%06X_%ux%u.raw", plat_data_root(), (unsigned)frame, (unsigned)r->fb, (unsigned)r->w, (unsigned)r->h);
        FILE *o = fopen(p, "wb");
        if (!o) continue;
        const uint32_t *t = (const uint32_t *)r->tex.data;
        for (uint32_t y = 0; y < r->h; y++)
            for (uint32_t x = 0; x < r->w; x++) {
                uint32_t k = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
                uint32_t v = t[((y >> 3) * (r->w >> 3) + (x >> 3)) * 64 + k];
                uint8_t px[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
                fwrite(px, 1, 4, o);
            }
        fclose(o);
    }
    const uint32_t *src = (const uint32_t *)target->frameBuf.colorBuf;
    if (!src) return;
    char path[96];
    snprintf(path, sizeof path, "%s/shot_%05u.bmp", plat_data_root(), (unsigned)frame);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    const int W = 400, H = 240, row = W * 3;
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t size = 54 + row * H;
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    int32_t w = W, h = H;
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    uint8_t *line = malloc(row);
    for (int sy = H - 1; sy >= 0; sy--) {              /* BMP rows are bottom-up */
        for (int sx = 0; sx < W; sx++) {
            /* GPU buffer is 240 wide (x = screen row, from the bottom) x 400 tall (y = screen column) */
            uint32_t x = (uint32_t)(H - 1 - sy), y = (uint32_t)sx;
            uint32_t i = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
            uint32_t p = src[((y >> 3) * (240 >> 3) + (x >> 3)) * 64 + i];
            line[sx * 3 + 0] = (uint8_t)(p >> 8);   /* B */
            line[sx * 3 + 1] = (uint8_t)(p >> 16);  /* G */
            line[sx * 3 + 2] = (uint8_t)(p >> 24);  /* R */
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    rt_log("gpu: saved %s", path);
}

uint64_t g_prof_framewait_us;
uint64_t g_prof_draw_us, g_prof_tex_us, g_prof_bg_us, g_prof_verts;   /* status-line profile */
static int resume_log;      /* frames after a HOME-menu resume still to log */
static int preg_fix, preg_check_frame = -1;
static void preg_frame_start(void);
static void save_screenshot(uint32_t frame);
static void fx_frame_start(void) {
    /* after a resume: citro3d re-sends all of its state every frame for 60 frames (a
     * safety net; static screens otherwise send nothing new), and the GPU drawing time
     * of those frames is logged once - no screenshots (each cost ~2 s on hardware) */
    if (fx_active) {
        int64_t rel = (int64_t)frame_no - (int64_t)fx_start;
        if (rel >= 2 && rel < 62) {   /* the previous frame's GPU time (the queue is idle here) */
            float g = C3D_GetDrawingTime();
            fx_gpu_ms += g; if (g > fx_gpu_max) fx_gpu_max = g;
            fx_frames++;
        }
        if (rel >= 62) {
            rt_log("gpu: after resume: GPU drawing %.1f ms a frame (max %.1f) over %u frames, %u draws in %llu ms, command buffer up to %.0f%%",
                   (double)(fx_frames ? fx_gpu_ms / fx_frames : 0), (double)fx_gpu_max, (unsigned)fx_frames,
                   (unsigned)fx_draws, (unsigned long long)((plat_time_us() - fx_t0) / 1000), (double)(fx_cmdbuf_max * 100));
            fx = fx_perm; fx_active = 0; fx_step = -1;
        }
    }
    if (fx & FX_DBLBUF) {
        if (!vbuf_b) { vbuf_b = linearAlloc(VBUF_BYTES); if (!vbuf_b) rt_log("gpu: no memory for a second vertex buffer"); }
        if (vbuf_b) vbuf = (frame_no & 1) ? vbuf_b : vbuf_a;
    } else vbuf = vbuf_a;
}
static void begin_frame(void) {
    if (frame_open) return;
    uint64_t t0 = ptime();
    if (resume_log) rt_log("gpu: frame %u after resume: waiting for the GPU", (unsigned)frame_no);
    C3D_FrameBegin(0);      /* waits for the GPU queue only; the game paces itself on vblank */
    if (resume_log) { resume_log--; rt_log("gpu: frame %u after resume: frame started", (unsigned)frame_no); }
    g_prof_framewait_us += ptime() - t0;
    if ((g_shot_every && frame_no && (frame_no % g_shot_every == 0 || (g_abtest && frame_no % g_shot_every == g_shot_every - 1))) ||
        (g_trace_frame != 0xFFFFFFFFu && frame_no >= g_trace_frame && frame_no <= g_trace_frame + 60 && frame_no % 10 == 1) ||
        (g_trace_frame != 0xFFFFFFFFu && frame_no >= g_trace_frame && frame_no < g_trace_frame + g_shotburst))
        save_screenshot(frame_no);
    fx_frame_start();
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(target);
    if (fx & FX_CLIP) {
        GPUCMD_AddWrite(0x047, 0);                       /* GPUREG_FRAGOP_CLIP: user clip plane off */
        static const u32 zero4[4] = { 0, 0, 0, 0 };
        GPUCMD_AddIncrementalWrites(0x048, zero4, 4);
    }
    if (fx & FX_RESEND) {
        extern u8 __C3D_Context[];
        extern void C3Di_DirtyUniforms(int);
        *(u32 *)(__C3D_Context + 32) |= 0xFF841FFCu | 0x4000u;   /* as citro3d's own restore, plus texture unit config */
        C3Di_DirtyUniforms(0);
    }
    if (preg_fix || preg_check_frame >= 0) preg_frame_start();
    cur_rt = target; mx_w = 480; mx_h = 272; mx_tilt = 1;
    frame_open = 1;
    vpos = 0;
    rpos = 0;
    rb_base = 0xFFFFFFFFu;
    frame_draws = 0;
    if (skin_msg) {
        rt_log("%s", skin_msg); skin_msg = NULL;
    }
    frame_no++;
}

/* ------------------------------------------------------------------ textures */
typedef struct {
    int used;
    uint32_t addr, fmt, w, h, bufw, swz, clutfmt, clutver, hash, bytes;
    uint32_t checked, last_used;
    C3D_Tex tex;
} TexEntry;
#define NTEX 256
static TexEntry texs[NTEX];
static uint32_t tex_mem, tex_decodes;
static uint32_t *tmp_rgba;       /* decode scratch (1024x1024) */
static int tmp_is_linear;
static uint8_t *tmp_lin;         /* unswizzle scratch */

static inline uint32_t pica(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return (r << 24) | (g << 16) | (b << 8) | a;
}
static uint32_t c565(uint32_t p) {
    uint32_t r = p & 31, g = (p >> 5) & 63, b = (p >> 11) & 31;
    return pica(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255);
}
static uint32_t c5551(uint32_t p) {
    uint32_t r = p & 31, g = (p >> 5) & 31, b = (p >> 10) & 31;
    return pica(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, (p >> 15) ? 255 : 0);
}
static uint32_t c4444(uint32_t p) {
    return pica((p & 15) * 17, ((p >> 4) & 15) * 17, ((p >> 8) & 15) * 17, ((p >> 12) & 15) * 17);
}
static uint32_t c8888(uint32_t p) {
    return pica(p & 255, (p >> 8) & 255, (p >> 16) & 255, p >> 24);
}
static uint32_t conv16(uint32_t fmt, uint32_t p) {
    return fmt == 0 ? c565(p) : fmt == 1 ? c5551(p) : c4444(p);
}

static uint32_t clut_color(uint32_t idx) {
    uint32_t cf = S(GE_CLUTFORMAT);
    uint32_t fmt = cf & 3, shift = (cf >> 2) & 31, mask = (cf >> 8) & 255, start = (cf >> 16) & 31;
    idx = ((idx >> shift) & mask) | (start << 4);
    if (fmt == 3) {
        uint32_t o = (idx & 255) * 4;
        uint32_t p = g_ge.clut[o] | g_ge.clut[o + 1] << 8 | g_ge.clut[o + 2] << 16 | (uint32_t)g_ge.clut[o + 3] << 24;
        return c8888(p);
    }
    uint32_t o = (idx & 511) * 2;
    return conv16(fmt, g_ge.clut[o] | g_ge.clut[o + 1] << 8);
}

static const uint32_t fmt_bits[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };

static uint32_t hash_bytes(const uint8_t *p, uint32_t n) {
    /* sampled: this runs once per texture per frame; 2048 spread-out words still
     * catch a new movie frame or a different image loaded at the same address */
    uint32_t h = 2166136261u, words = n / 4, step = words > 2048 ? words / 2048 : 1;
    const uint32_t *w = (const uint32_t *)p;
    for (uint32_t i = 0; i < words; i += step) h = (h ^ w[i]) * 16777619u;
    return h ^ n;
}

/* decode a PSP texture level into tmp_rgba (w x h, row-major, PICA RGBA8 words) */
static int decode_texture(uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t bufw, int swz) {
    uint32_t bits = fmt_bits[fmt];
    uint32_t rowbytes = bufw * bits / 8;
    uint32_t rows = swz ? (h + 7) & ~7u : h;
    uint32_t total = rowbytes * rows;
    if (fmt >= 8) return 0;                              /* DXT: not used by this game */
    if (!guest_valid(addr, total)) return 0;
    tex_decodes++;
    const uint8_t *src = gptr(addr);
    if (swz && rowbytes >= 16) {
        uint32_t bw = rowbytes / 16;
        const uint8_t *s = src;
        for (uint32_t by = 0; by < rows / 8; by++)
            for (uint32_t bx = 0; bx < bw; bx++)
                for (uint32_t r = 0; r < 8; r++, s += 16)
                    memcpy(tmp_lin + (by * 8 + r) * rowbytes + bx * 16, s, 16);
        src = tmp_lin;
    }
    if (fmt == 3) {                                      /* 8888: PSP 0xAABBGGRR -> PICA 0xRRGGBBAA */
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t *row = (const uint32_t *)(src + y * rowbytes);
            uint32_t *out = tmp_rgba + y * w;
            uint32_t n = w < bufw ? w : bufw;
            for (uint32_t x = 0; x < n; x++) out[x] = __builtin_bswap32(row[x]);
            for (uint32_t x = n; x < w; x++) out[x] = __builtin_bswap32(row[x]);
        }
        return 1;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = src + y * rowbytes;
        uint32_t *out = tmp_rgba + y * w;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c;
            switch (fmt) {
            case 0: case 1: case 2: c = conv16(fmt, row[x * 2] | row[x * 2 + 1] << 8); break;
            case 3: c = c8888(row[x * 4] | row[x * 4 + 1] << 8 | row[x * 4 + 2] << 16 | (uint32_t)row[x * 4 + 3] << 24); break;
            case 4: c = clut_color((row[x >> 1] >> ((x & 1) * 4)) & 15); break;
            case 5: c = clut_color(row[x]); break;
            case 6: c = clut_color(row[x * 2] | row[x * 2 + 1] << 8); break;
            default: c = clut_color(row[x * 4] | row[x * 4 + 1] << 8); break;
            }
            out[x] = c;
        }
    }
    return 1;
}

/* Texture verification record (consumed by tools/texcheck.py):
 * every texture decoded while debug.txt has "texcheck 1" is written to
 * <data>/texcheck/NNNN.bin:
 *   "TXCK" u32 addr fmt w h bufw swz clutfmt rawlen | raw guest bytes | 1024 B palette | w*h*4 decoded */
static void texcheck_record(uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t bufw, uint32_t swz) {
    static int n;
    if (!g_texcheck || n >= 400) return;
    /* a texture rewritten every frame (movie, camera) is recorded twice, not 400 times:
     * each record is a file write, and those dominate the frame time in a test run */
    static struct { uint32_t addr, key, cnt; } seen[128];
    static int nseen;
    uint32_t key = fmt | w << 4 | h << 16;
    int si;
    for (si = 0; si < nseen; si++) if (seen[si].addr == addr && seen[si].key == key) break;
    if (si == nseen) { if (nseen == 128) return; seen[nseen].addr = addr; seen[nseen].key = key; seen[nseen++].cnt = 0; }
    if (++seen[si].cnt > 2) return;
    uint32_t rows = swz ? (h + 7) & ~7u : h;
    uint32_t raw = bufw * fmt_bits[fmt] / 8 * rows;
    if (!guest_valid(addr, raw)) return;
    char path[96];
    snprintf(path, sizeof path, "%s/texcheck", plat_data_root());
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/texcheck/%04d.bin", plat_data_root(), n++);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t hdr[9] = { addr, fmt, w, h, bufw, swz, S(GE_CLUTFORMAT), raw, 0 };
    fwrite("TXCK", 1, 4, f);
    fwrite(hdr, 4, 8, f);
    fwrite(gptr(addr), 1, raw, f);
    fwrite(g_ge.clut, 1, 1024, f);
    fwrite(tmp_rgba, 4, w * h, f);
    fclose(f);
}

/* debug: write tmp_rgba (w x h) as a BMP (first N distinct textures only) */
static void dump_texture(uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h) {
    static int dumped;
    if (dumped >= 40 || !g_shot_every) return;
    dumped++;
    char path[96];
    snprintf(path, sizeof path, "%s/tex_%02d_%08X_f%u_%ux%u.bmp", plat_data_root(), dumped,
             (unsigned)addr, (unsigned)fmt, (unsigned)w, (unsigned)h);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t size = 54 + w * h * 4;
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    int32_t iw = (int32_t)w, ih = -(int32_t)h;           /* negative height: top-down rows */
    memcpy(hdr + 18, &iw, 4); memcpy(hdr + 22, &ih, 4);
    hdr[26] = 1; hdr[28] = 32;
    fwrite(hdr, 1, 54, f);
    for (uint32_t i = 0; i < w * h; i++) {
        uint32_t p = tmp_rgba[i];
        uint8_t px[4] = { (uint8_t)(p >> 8), (uint8_t)(p >> 16), (uint8_t)(p >> 24), (uint8_t)p };
        fwrite(px, 1, 4, f);
    }
    fclose(f);
}

/* write tmp_rgba (w x h) into a tiled PICA texture (8x8 Morton tiles) */
/* Morton offsets inside an 8x8 tile, split by axis: i = mx[x & 7] | my[y & 7] */
static const uint8_t morton_x[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
static const uint8_t morton_y[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };

static void tile_into_inner(C3D_Tex *t, uint32_t w, uint32_t h);
static void tile_into(C3D_Tex *t, uint32_t w, uint32_t h) {
    uint64_t t0 = ptime();
    tile_into_inner(t, w, h);
    g_prof_tile_us += ptime() - t0;
}
static void tile_into_inner(C3D_Tex *t, uint32_t w, uint32_t h) {
    uint32_t *dst = (uint32_t *)t->data;
    /* "gxtile 2" only: tiling game textures with the transfer engine gave wrong texels
     * (64x64 and larger textures came out scrambled: menu background, fonts), so
     * textures are tiled on the CPU; the full-screen framebuffer quad keeps the engine */
    if (g_gxtile == 2 && tmp_is_linear && w == t->width && w >= 64 && h >= 64 && !(h & 7)) {
        GSPGPU_FlushDataCache(tmp_rgba, w * h * 4);
        GSPGPU_InvalidateDataCache(dst, w * h * 4);
        C3D_SyncDisplayTransfer(tmp_rgba, GX_BUFFER_DIM(w, h), dst, GX_BUFFER_DIM(w, h),
                                GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
        return;
    }
    uint32_t tiles_x = t->width >> 3;
    if (!(w & 7) && !(h & 7)) {                  /* whole tiles: walk tile by tile, no bit math per pixel */
        for (uint32_t ty = 0; ty < h >> 3; ty++)
            for (uint32_t tx = 0; tx < w >> 3; tx++) {
                uint32_t *tile = dst + (ty * tiles_x + tx) * 64;
                const uint32_t *src = tmp_rgba + (ty * 8) * w + tx * 8;
                for (uint32_t r = 0; r < 8; r++, src += w) {
                    uint32_t *row = tile + morton_y[r];
                    row[0] = src[0]; row[1] = src[1]; row[4] = src[2]; row[5] = src[3];
                    row[16] = src[4]; row[17] = src[5]; row[20] = src[6]; row[21] = src[7];
                }
            }
    } else {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                dst[((y >> 3) * tiles_x + (x >> 3)) * 64 + (morton_x[x & 7] | morton_y[y & 7])] = tmp_rgba[y * w + x];
    }
    C3D_TexFlush(t);
}

static void evict_lru(void) {
    TexEntry *old = NULL;
    for (int i = 0; i < NTEX; i++)
        if (texs[i].used && texs[i].last_used != frame_no && (!old || texs[i].last_used < old->last_used)) old = &texs[i];
    if (!old) return;
    C3D_TexDelete(&old->tex);
    tex_mem -= old->bytes;
    old->used = 0;
}

static uint32_t pot8(uint32_t v) { uint32_t p = 8; while (p < v) p <<= 1; return p; }

static C3D_Tex *new_texture(TexEntry *freeslot, uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t bufw,
                            uint32_t swz, uint32_t clutfmt, uint32_t clutver, uint32_t bytes);
static C3D_Tex *get_texture(uint32_t *out_w, uint32_t *out_h) {
    uint32_t addr = (S(GE_TEXADDR0) & 0xFFFFF0) | ((S(GE_TEXBUFWIDTH0) & 0x0F0000) << 8);
    uint32_t bufw = S(GE_TEXBUFWIDTH0) & 0x7FF;
    uint32_t w = 1u << (S(GE_TEXSIZE0) & 15), h = 1u << ((S(GE_TEXSIZE0) >> 8) & 15);
    uint32_t fmt = S(GE_TEXFORMAT) & 15, swz = S(GE_TEXMODE) & 1;
    if (fmt > 10 || w > 1024 || h > 1024) return NULL;
    /* the row width may legitimately be smaller than the power-of-two texture
     * size (480-wide images in 512x512 textures): never widen it */
    if (bufw == 0) bufw = w;
    int indexed = fmt >= 4 && fmt <= 7;
    uint32_t clutfmt = indexed ? S(GE_CLUTFORMAT) : 0, clutver = indexed ? g_ge.clut_version : 0;
    *out_w = w; *out_h = h;
    if ((addr & 0x1F000000u) == 0x04000000u) {       /* a picture drawn on the GPU this or last frame */
        Rtt *r = rtt_find(addr & 0x1FFFFF);
        if (r && frame_no - r->frame <= 1) {
            static int nlog;
            if (nlog < 3) { nlog++; rt_log("gpu: frame %u samples render-to-texture %06X as %ux%u", (unsigned)frame_no, (unsigned)r->fb, (unsigned)w, (unsigned)h); }
            return &r->tex;
        }
    }

    TexEntry *e = NULL, *freeslot = NULL;
    static TexEntry *last;                /* consecutive draws usually share a texture */
    if (last && last->used && last->addr == addr && last->fmt == fmt && last->w == w && last->h == h &&
        last->bufw == bufw && last->clutfmt == clutfmt && last->clutver == clutver) e = last;
    for (int i = 0; !e && i < NTEX; i++) {
        TexEntry *t = &texs[i];
        if (!t->used) { if (!freeslot) freeslot = t; continue; }
        if (t->addr == addr && t->fmt == fmt && t->w == w && t->h == h && t->bufw == bufw &&
            t->clutfmt == clutfmt && t->clutver == clutver) { e = t; break; }
    }
    uint32_t bytes = bufw * fmt_bits[fmt] / 8 * ((h + 7) & ~7u);
    if (e) {
        last = e;
        e->last_used = frame_no;
        if (e->checked == frame_no) return &e->tex;
        e->checked = frame_no;
        uint64_t th0 = ptime();
        int same = !guest_valid(addr, bytes) || hash_bytes(gptr(addr), bytes) == e->hash;
        g_prof_thash_us += ptime() - th0;
        if (same) return &e->tex;
        uint64_t td = ptime();
        int ok = decode_texture(addr, fmt, w, h, bufw, swz);
        g_prof_tdec_us += ptime() - td;
        if (!ok) return NULL;     /* content changed */
        texcheck_record(addr, fmt, w, h, bufw, swz);
        e->hash = hash_bytes(gptr(addr), bytes);
        tile_into(&e->tex, w, h);
        return &e->tex;
    }
    uint64_t tn0 = ptime();
    C3D_Tex *r = new_texture(freeslot, addr, fmt, w, h, bufw, swz, clutfmt, clutver, bytes);
    g_prof_tnew_us += ptime() - tn0;
    g_prof_tnew_n++;
    return r;
}

static C3D_Tex *new_texture(TexEntry *freeslot, uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t bufw,
                            uint32_t swz, uint32_t clutfmt, uint32_t clutver, uint32_t bytes) {
    TexEntry *e;
    if (!freeslot) { evict_lru(); for (int i = 0; i < NTEX; i++) if (!texs[i].used) { freeslot = &texs[i]; break; } }
    if (!freeslot) return NULL;
    uint32_t tw = pot8(w), th = pot8(h), tbytes = tw * th * 4;
    while (tex_mem + tbytes > TEX_BUDGET) { uint32_t before = tex_mem; evict_lru(); if (tex_mem == before) break; }
    if (!decode_texture(addr, fmt, w, h, bufw, swz)) return NULL;
    e = freeslot;
    memset(e, 0, sizeof *e);
    if (!C3D_TexInit(&e->tex, (u16)tw, (u16)th, GPU_RGBA8)) {
        evict_lru();
        if (!C3D_TexInit(&e->tex, (u16)tw, (u16)th, GPU_RGBA8)) return NULL;
    }
    if (tw != w || th != h) memset(e->tex.data, 0, tbytes);
    e->used = 1; e->addr = addr; e->fmt = fmt; e->w = w; e->h = h; e->bufw = bufw; e->swz = swz;
    e->clutfmt = clutfmt; e->clutver = clutver; e->bytes = tbytes;
    e->hash = guest_valid(addr, bytes) ? hash_bytes(gptr(addr), bytes) : 0;
    e->checked = e->last_used = frame_no;
    tex_mem += tbytes;
    dump_texture(addr, fmt, w, h);
    texcheck_record(addr, fmt, w, h, bufw, swz);
    tile_into(&e->tex, w, h);
    return &e->tex;
}

/* ------------------------------------------------------------------ vertex decode */
typedef struct {
    int tc, col, nrm, pos, wt, idx, nw, nmorph, through;
    int o_wt, o_tc, o_col, o_nrm, o_pos;
    int size;      /* bytes per vertex, all morph frames included (the stride between vertices) */
    int msize;     /* bytes per morph frame */
} Layout;

static const int el_size[4] = { 0, 1, 2, 4 };

static void layout(uint32_t vt, Layout *L) {
    L->tc = vt & 3; L->col = (vt >> 2) & 7; L->nrm = (vt >> 5) & 3; L->pos = (vt >> 7) & 3;
    L->wt = (vt >> 9) & 3; L->idx = (vt >> 11) & 3; L->nw = ((vt >> 14) & 7) + 1;
    L->nmorph = ((vt >> 18) & 7) + 1; L->through = (vt >> 23) & 1;
    int off = 0, maxal = 1;
#define FIELD(o, esz, n) do { int a_ = (esz); if (a_ > maxal) maxal = a_; off = (off + a_ - 1) & ~(a_ - 1); o = off; off += a_ * (n); } while (0)
    L->o_wt = L->o_tc = L->o_col = L->o_nrm = L->o_pos = -1;
    if (L->wt) FIELD(L->o_wt, el_size[L->wt], L->nw);
    if (L->tc) FIELD(L->o_tc, el_size[L->tc], 2);
    if (L->col >= 4) FIELD(L->o_col, L->col == 7 ? 4 : 2, 1);
    if (L->nrm) FIELD(L->o_nrm, el_size[L->nrm], 3);
    if (L->pos) FIELD(L->o_pos, el_size[L->pos], 3);
#undef FIELD
    L->msize = (off + maxal - 1) & ~(maxal - 1);
    /* a morphing vertex stores all its frames back to back: the stride is frame size x
     * frames. Stepping by one frame (as before) built the light-trail ribbons from the
     * wrong points - the long flickering streaks across the AR screens. */
    L->size = L->msize * L->nmorph;
}

uint32_t gpu_vertex_size(uint32_t vtype) { Layout L; layout(vtype, &L); return (uint32_t)L.size; }

typedef struct { float pos[3], nrm[3], uv[2], w[8], col[4]; } DV;

/* one vertex component; normalised formats scale by constant reciprocals (no divisions:
 * the ARM11 VFP divider is slow and this runs for every vertex) */
static inline float rd(const uint8_t *p, int fmt, int i, int norm_s, int is_unsigned) {
    switch (fmt) {
    case 1:
        if (is_unsigned) return norm_s ? p[i] * (1.0f / 128.0f) : (float)p[i];
        return norm_s ? (int8_t)p[i] * (1.0f / 127.0f) : (float)(int8_t)p[i];
    case 2: {
        uint16_t v = (uint16_t)(p[i * 2] | p[i * 2 + 1] << 8);
        if (is_unsigned) return norm_s ? v * (1.0f / 32768.0f) : (float)v;
        return norm_s ? (int16_t)v * (1.0f / 32767.0f) : (float)(int16_t)v;
    }
    case 3: { float f; memcpy(&f, p + i * 4, 4); return f; }
    default: return 0;
    }
}

static void decode_one(const uint8_t *v, const Layout *L, DV *d) {
    int norm = !L->through;
    for (int i = 0; i < L->nw && L->wt; i++) d->w[i] = rd(v + L->o_wt, L->wt, i, 1, 1);
    if (L->tc) { d->uv[0] = rd(v + L->o_tc, L->tc, 0, norm, 1); d->uv[1] = rd(v + L->o_tc, L->tc, 1, norm, 1); }
    if (L->col >= 4) {
        const uint8_t *p = v + L->o_col;
        uint32_t c = L->col == 7 ? c8888(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24)
                                 : conv16(L->col - 4, p[0] | p[1] << 8);
        d->col[0] = (float)(c >> 24); d->col[1] = (float)((c >> 16) & 255);
        d->col[2] = (float)((c >> 8) & 255); d->col[3] = (float)(c & 255);
    }
    if (L->nrm) for (int i = 0; i < 3; i++) d->nrm[i] = rd(v + L->o_nrm, L->nrm, i, 1, 0);
    for (int i = 0; i < 3; i++) d->pos[i] = rd(v + L->o_pos, L->pos, i, norm, 0);
    if (L->through) {
        /* through-mode depth is a 16-bit value: games leave junk in float z,
         * the PSP clamps it, the PICA would clip the vertex - so clamp */
        if (g_zflat) d->pos[2] = 0.0f;
        else if (L->pos == 2) d->pos[2] = (float)(uint16_t)(v[L->o_pos + 4] | v[L->o_pos + 5] << 8);
        else if (!(d->pos[2] >= 0.0f)) d->pos[2] = 0.0f;
        else if (d->pos[2] > 65535.0f) d->pos[2] = 65535.0f;
    }
}

/* full PSP vertex: morph blend of all frames */
static void fetch(uint32_t addr, const Layout *L, DV *d) {
    if (L->nmorph == 1) {
        if (!L->tc) d->uv[0] = d->uv[1] = 0;
        if (!L->nrm) d->nrm[0] = d->nrm[1] = d->nrm[2] = 0;
        if (L->col < 4) d->col[0] = d->col[1] = d->col[2] = d->col[3] = 0;
        decode_one(gptr(addr), L, d);
        return;
    }
    memset(d, 0, sizeof *d);
    for (int m = 0; m < L->nmorph; m++) {
        DV t;
        memset(&t, 0, sizeof t);
        decode_one(gptr(addr + (uint32_t)(m * L->msize)), L, &t);
        float k = g_ge.morph[m];
        for (int i = 0; i < 3; i++) { d->pos[i] += t.pos[i] * k; d->nrm[i] += t.nrm[i] * k; }
        for (int i = 0; i < 2; i++) d->uv[i] += t.uv[i] * k;
        for (int i = 0; i < 4; i++) d->col[i] += t.col[i] * k;
        memcpy(d->w, t.w, sizeof d->w);
    }
}

static void unpack_rgb(uint32_t c, float *o) {
    const float k = 1.0f / 255.0f;
    o[0] = (float)(c & 255) * k; o[1] = (float)((c >> 8) & 255) * k; o[2] = (float)((c >> 16) & 255) * k;
}

/* PSP vertex lighting (ambient + diffuse, directional/point/spot; no specular yet).
 * Everything that does not depend on the vertex is set up once per draw. */
typedef struct {
    float matamb[3], matdif[3], emis[3], amb[3], va;
    uint32_t mu;
    int n;
    struct { int type; float p[3], k0, k1, k2, la[3], ld[3]; } l[4];
} LightSetup;
static LightSetup ls;

static void light_setup(void) {
    ls.mu = S(GE_MATUPDATE);
    unpack_rgb(S(GE_MATAMBIENT), ls.matamb);
    unpack_rgb(S(GE_MATDIFFUSE), ls.matdif);
    unpack_rgb(S(GE_MATEMISSIVE), ls.emis);
    unpack_rgb(S(GE_AMBIENTCOLOR), ls.amb);
    ls.va = (float)(S(GE_MATALPHA) & 255) * (1.0f / 255.0f);
    ls.n = 0;
    for (int l = 0; l < 4; l++) {
        if (!(S(GE_LIGHTENABLE0 + l) & 1)) continue;
        int type = (S(GE_LIGHTTYPE0 + l) >> 8) & 3;
        float *p = ls.l[ls.n].p;
        for (int i = 0; i < 3; i++) p[i] = f24(S(GE_LXP0 + l * 3 + i));
        if (type == 0) {                           /* directional: normalise once */
            float ll = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            if (ll > 0) { float r = 1.0f / ll; p[0] *= r; p[1] *= r; p[2] *= r; }
        }
        ls.l[ls.n].type = type;
        ls.l[ls.n].k0 = f24(S(GE_LKA0 + l * 3));
        ls.l[ls.n].k1 = f24(S(GE_LKA0 + l * 3 + 1));
        ls.l[ls.n].k2 = f24(S(GE_LKA0 + l * 3 + 2));
        unpack_rgb(S(GE_LAC0 + l * 3), ls.l[ls.n].la);
        unpack_rgb(S(GE_LDC0 + l * 3), ls.l[ls.n].ld);
        ls.n++;
    }
}

static void light(const DV *d, const float *wp, const float *wn, int has_col, float out[4]) {
    const float *matamb = ls.matamb, *matdif = ls.matdif;
    float vc[3], va = ls.va, res[3];
    if (has_col && (ls.mu & 3)) {
        const float k = 1.0f / 255.0f;
        vc[0] = d->col[0] * k; vc[1] = d->col[1] * k; vc[2] = d->col[2] * k;
        if (ls.mu & 1) { matamb = vc; va = d->col[3] * k; }
        if (ls.mu & 2) matdif = vc;
    }
    for (int i = 0; i < 3; i++) res[i] = ls.emis[i] + ls.amb[i] * matamb[i];
    float n[3] = { wn[0], wn[1], wn[2] };
    float nl2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
    if (nl2 > 0) { float r = 1.0f / sqrtf(nl2); n[0] *= r; n[1] *= r; n[2] *= r; }
    for (int l = 0; l < ls.n; l++) {
        float L[3], att = 1.0f, ndl;
        if (ls.l[l].type == 0) {
            ndl = n[0] * ls.l[l].p[0] + n[1] * ls.l[l].p[1] + n[2] * ls.l[l].p[2];
        } else {
            for (int i = 0; i < 3; i++) L[i] = ls.l[l].p[i] - wp[i];
            float d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2];
            float dist = sqrtf(d2);
            float den = ls.l[l].k0 + ls.l[l].k1 * dist + ls.l[l].k2 * d2;
            att = den > 0 ? 1.0f / den : 1.0f;
            if (att > 1.0f) att = 1.0f;
            ndl = dist > 0 ? (n[0] * L[0] + n[1] * L[1] + n[2] * L[2]) / dist : 0;
        }
        if (ndl < 0) ndl = 0;
        for (int i = 0; i < 3; i++)
            res[i] += att * (ls.l[l].la[i] * matamb[i] + ls.l[l].ld[i] * matdif[i] * ndl);
    }
    for (int i = 0; i < 3; i++) out[i] = res[i] > 1.0f ? 255.0f : res[i] * 255.0f;
    out[3] = va * 255.0f;
}

/* ------------------------------------------------------------------ state */
static GPU_BLENDFACTOR blend_factor(uint32_t f, int is_src, uint32_t fix, int *use_const, uint32_t *constcol) {
    switch (f) {
    case 0: return is_src ? GPU_DST_COLOR : GPU_SRC_COLOR;
    case 1: return is_src ? GPU_ONE_MINUS_DST_COLOR : GPU_ONE_MINUS_SRC_COLOR;
    case 2: case 6: return GPU_SRC_ALPHA;
    case 3: case 7: return GPU_ONE_MINUS_SRC_ALPHA;
    case 4: case 8: return GPU_DST_ALPHA;
    case 5: case 9: return GPU_ONE_MINUS_DST_ALPHA;
    default:
        if ((fix & 0xFFFFFF) == 0xFFFFFF) return GPU_ONE;
        if ((fix & 0xFFFFFF) == 0) return GPU_ZERO;
        *use_const = 1;
        *constcol = 0xFF000000u | (fix & 0xFFFFFF);
        return GPU_CONSTANT_COLOR;
    }
}

static void apply_state(int textured, int clear) {
    if (clear) {
        uint32_t cm = S(GE_CLEARMODE);
        int mask = ((cm >> 8) & 1 ? GPU_WRITE_RED | GPU_WRITE_GREEN | GPU_WRITE_BLUE : 0) |
                   ((cm >> 9) & 1 ? GPU_WRITE_ALPHA : 0) | ((cm >> 10) & 1 ? GPU_WRITE_DEPTH : 0);
        C3D_DepthTest(true, GPU_ALWAYS, (GPU_WRITEMASK)mask);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    } else {
        int zt = S(GE_ZTESTENABLE) & 1;
        int zwrite = zt && !(S(GE_ZMASK) & 1);
        C3D_DepthTest(true, zt ? (GPU_TESTFUNC)(S(GE_ZTEST) & 7) : GPU_ALWAYS,
                      (GPU_WRITEMASK)(GPU_WRITE_COLOR | (zwrite ? GPU_WRITE_DEPTH : 0)));
        uint32_t at = S(GE_ATEST);
        C3D_AlphaTest(S(GE_ATESTENABLE) & 1, (GPU_TESTFUNC)(at & 7), (at >> 8) & 255);
        if (S(GE_BLENDENABLE) & 1) {
            uint32_t bm = S(GE_BLENDMODE);
            int uc = 0;
            uint32_t cc = 0;
            GPU_BLENDFACTOR sf = blend_factor(bm & 15, 1, S(GE_BLENDFIXA), &uc, &cc);
            GPU_BLENDFACTOR df = blend_factor((bm >> 4) & 15, 0, S(GE_BLENDFIXB), &uc, &cc);
            static const GPU_BLENDEQUATION eqs[8] = { GPU_BLEND_ADD, GPU_BLEND_SUBTRACT, GPU_BLEND_REVERSE_SUBTRACT,
                                                      GPU_BLEND_MIN, GPU_BLEND_MAX, GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_BLEND_ADD };
            GPU_BLENDEQUATION eq = eqs[(bm >> 8) & 7];
            if (uc) C3D_BlendingColor(cc);
            C3D_AlphaBlend(eq, eq, sf, df, sf, df);
        } else {
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        }
    }

    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (!textured) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        return;
    }
    uint32_t tf = S(GE_TEXFUNC);
    int func = tf & 7, rgba = (tf >> 8) & 1;
    /* alpha: modulate when the texture carries alpha, otherwise vertex alpha */
    if (rgba && func != 1) {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, func == 3 ? GPU_REPLACE : GPU_MODULATE);
    } else {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    }
    switch (func) {
    case 1:  /* decal */
        if (rgba) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
            C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
        } else {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        }
        break;
    case 2:  /* blend with env colour */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_CONSTANT, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
        C3D_TexEnvColor(env, 0xFF000000u | (S(GE_TEXENVCOLOR) & 0xFFFFFF));
        break;
    case 3:  /* replace */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        break;
    case 4: case 5: case 6: case 7:  /* add */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_ADD);
        break;
    default: /* modulate */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        break;
    }
    if ((tf >> 16) & 1) C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);
}

/* mvp = tilt * screen * proj * view * world   (or tilt * through) */
/* PSP clip-space matrix and viewport of the last non-through set_matrix (range culling) */
static float rc_m[4][4], rc_vp[6];
static uint32_t g_range_culled, g_range_fallbacks;   /* triangles dropped by range_cull; GPU-path draws sent to the CPU for it */
static void set_matrix(int through, int noworld) {
    /* skip when nothing it depends on changed (menus: ~150 draws with one camera) */
    static uint32_t key[64], have;
    uint32_t nk[64], n = 0;
    nk[n++] = (uint32_t)through | (uint32_t)noworld << 1 | (uint32_t)mx_tilt << 2 | mx_w << 4 | mx_h << 16;
    nk[n++] = (uint32_t)(fx & FX_ZNUDGE) | mtx_epoch << 8;
    if (!through) {
        nk[n++] = S(GE_VPXS); nk[n++] = S(GE_VPYS); nk[n++] = S(GE_VPZS);
        nk[n++] = S(GE_VPXC); nk[n++] = S(GE_VPYC); nk[n++] = S(GE_VPZC);
        nk[n++] = S(GE_OFFSETX); nk[n++] = S(GE_OFFSETY);
        memcpy(nk + n, g_ge.proj, 16 * 4); n += 16;
        memcpy(nk + n, g_ge.view, 12 * 4); n += 12;
        if (!noworld) { memcpy(nk + n, g_ge.world, 12 * 4); n += 12; }
    }
    if (have == n && !memcmp(key, nk, n * 4)) return;
    memcpy(key, nk, n * 4); have = n;
    M4 m, t;
    if (through) {
        M4 th = { { 2.0f / mx_w, 0, 0, -1 }, { 0, -2.0f / mx_h, 0, 1 }, { 0, 0, -1.0f / 65535, 0 }, { 0, 0, 0, 1 } };
        if (fx & FX_ZNUDGE) {   /* z 0..65535 -> clip z -2^-16 .. -(1 - 2^-16) instead of 0 .. -1 */
            const float d = 1.0f / 65536;
            th[2][2] = -(1.0f - 2 * d) / 65535; th[2][3] = -d;
        }
        memcpy(m, th, sizeof m);
    } else {
        float xs = f24(S(GE_VPXS)), ys = f24(S(GE_VPYS)), zs = f24(S(GE_VPZS));
        float xc = f24(S(GE_VPXC)), yc = f24(S(GE_VPYC)), zc = f24(S(GE_VPZC));
        float ox = (S(GE_OFFSETX) & 0xFFFF) / 16.0f, oy = (S(GE_OFFSETY) & 0xFFFF) / 16.0f;
        float W = (float)mx_w, H = (float)mx_h;
        M4 scr = { { 2 * xs / W, 0, 0, 2 * (xc - ox) / W - 1 },
                   { 0, -2 * ys / H, 0, 1 - 2 * (yc - oy) / H },
                   { 0, 0, -zs / 65535, -zc / 65535 },
                   { 0, 0, 0, 1 } };
        M4 p, v, w;
        m_from44(p, g_ge.proj);
        m_from43(v, g_ge.view);
        static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
        m_from43(w, noworld ? ident43 : g_ge.world);
        m_mul(t, v, w);
        m_mul(t, p, t);
        memcpy(rc_m, t, sizeof rc_m);
        rc_vp[0] = xs; rc_vp[1] = xc; rc_vp[2] = ys; rc_vp[3] = yc; rc_vp[4] = zs; rc_vp[5] = zc;
        m_mul(m, scr, t);
    }
    if (mx_tilt) m_mul(t, tilt, m);
    else memcpy(t, m, sizeof t);
    C3D_Mtx cm;
    for (int i = 0; i < 4; i++) { cm.r[i].x = t[i][0]; cm.r[i].y = t[i][1]; cm.r[i].z = t[i][2]; cm.r[i].w = t[i][3]; }
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, u_mvp, &cm);
}

/* PSP range culling. The GE drops a whole primitive when one of its vertices lands
 * outside the 4096x4096 screen coordinate space (or, without depth clamp, outside the
 * 0..65535 depth range); only primitives crossing the near plane are clipped. The PICA
 * clips and draws them instead, so a model passing the camera (an escaping creature)
 * smears across the screen. Rules as in PPSSPP's software renderer.
 * v: n vertices of a triangle list/strip/fan in the space rc_m expects. Returns -1
 * when nothing is dropped (the usual case, decided from the bounding box), otherwise
 * the vertex count of the triangle list written over v (room for 3*n vertices). */
#define RC_BOUND (4095.0f + 15.5f / 16.0f)
static int rc_vertex(float x, float y, float z, int clamp, uint8_t *flags) {
    const float (*m)[4] = rc_m;
    float cx = m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3];
    float cy = m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3];
    float cz = m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3];
    float cw = m[3][0] * x + m[3][1] * y + m[3][2] * z + m[3][3];
    uint8_t f = 0;
    if (cw > 0.0f) {
        /* the screen tests multiplied through by w (no divisions); NaN fails them */
        float X = cx * rc_vp[0] + rc_vp[1] * cw, Y = cy * rc_vp[2] + rc_vp[3] * cw, B = RC_BOUND * cw;
        int xyout = !(X >= 0.0f && X < B && Y >= 0.0f && Y < B);
        if (clamp) { if (cz > -cw && xyout) f |= 1; }
        else {
            float Z = cz * rc_vp[4] + rc_vp[5] * cw;
            if (xyout || !(Z >= 0.0f && Z < 65536.0f * cw)) f |= 1;
            if (cz >= 1.000030517578125f * cw || -cz >= 1.000030517578125f * cw) f |= 2;
        }
    } else {
        if (cw < 0.0f) f |= 4;                                /* behind the eye */
        float sx = cx * rc_vp[0] / cw + rc_vp[1], sy = cy * rc_vp[2] / cw + rc_vp[3], sz = cz * rc_vp[4] / cw + rc_vp[5];
        int xyout = !(sx >= 0 && sx < RC_BOUND && sy >= 0 && sy < RC_BOUND);
        if (clamp) { if (cz > -cw && xyout) f |= 1; }
        else if (xyout || !(sz >= 0.0f && sz < 65536.0f)) f |= 1;
        float zr = cz / cw;
        if (zr >= 1.000030517578125f || -zr >= 1.000030517578125f) f |= 2;
    }
    *flags = f;
    return f != 0;
}
static uint8_t rc_flags[65536];
static int range_cull(Vtx *v, int n, int prim) {
    if (n < 3 || n > 65536) return -1;
    int clamp = (int)(S(GE_DEPTHCLAMP) & 1);
    float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0, z0 = v[0].z, z1 = z0;
    for (int i = 1; i < n; i++) {
        float x = v[i].x, y = v[i].y, z = v[i].z;
        if (x < x0) x0 = x; if (x > x1) x1 = x;
        if (y < y0) y0 = y; if (y > y1) y1 = y;
        if (z < z0) z0 = z; if (z > z1) z1 = z;
    }
    /* all 8 box corners in range and in front: the whole draw is (projection keeps convexity) */
    int bad = 0;
    uint8_t f;
    for (int k = 0; k < 8 && !bad; k++)
        bad = rc_vertex(k & 1 ? x1 : x0, k & 2 ? y1 : y0, k & 4 ? z1 : z0, clamp, &f);
    if (!bad) return -1;
    int any = 0;
    for (int i = 0; i < n; i++) any |= rc_vertex(v[i].x, v[i].y, v[i].z, clamp, &rc_flags[i]);
    if (!any) return -1;
    int ntri = prim == 3 ? n / 3 : n - 2, dropped = 0;
    Vtx *o = v + n;                                       /* build the list after the input */
    int m = 0;
    for (int t = 0; t < ntri; t++) {
        int a, b, c;
        if (prim == 3) { a = 3 * t; b = a + 1; c = a + 2; }
        else if (prim == 4) { a = t; b = t + 1; c = t + 2; if (t & 1) { int q = a; a = b; b = q; } }
        else { a = 0; b = t + 1; c = t + 2; }
        uint8_t fa = rc_flags[a], fb = rc_flags[b], fc = rc_flags[c];
        int drop = (fa | fb | fc) & 1;                    /* a vertex off the screen space */
        if ((fa & fb & fc) & 4) drop = 1;                 /* all behind the eye */
        if (((fa | fb | fc) & 2) && !clamp) drop = 1;     /* outside z without depth clamp */
        if (drop) { dropped++; continue; }
        o[m++] = v[a]; o[m++] = v[b]; o[m++] = v[c];
    }
    if (!dropped) return -1;
    memmove(v, o, (size_t)m * sizeof(Vtx));
    g_range_culled += (uint32_t)dropped;
    return m;
}

static int fb_is_displayed(void) {
    if (!n_display_fbs) return 1;
    uint32_t fb = ((S(GE_FBPTR) & 0xFFFFF0) | ((S(GE_FBWIDTH) & 0xFF0000) << 8)) & 0x1FFFFF;
    for (int i = 0; i < n_display_fbs; i++) if (display_fbs[i] == fb) return 1;
    return 0;
}

static void emit(Vtx *o, const DV *d, float us, float vs, float uo, float vo) {
    o->x = d->pos[0]; o->y = d->pos[1]; o->z = d->pos[2];
    o->u = d->uv[0] * us + uo; o->v = d->uv[1] * vs + vo;
    float c[4] = { d->col[0], d->col[1], d->col[2], d->col[3] };
    for (int i = 0; i < 4; i++) c[i] = c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i];
    o->r = (uint8_t)c[0]; o->g = (uint8_t)c[1]; o->b = (uint8_t)c[2]; o->a = (uint8_t)c[3];
}

/* Fast path for the common case (no morph, skinning or lighting): decode straight
 * into the output vertex, no intermediate float vertex, no generic loops. */
static inline float rdc(const uint8_t *p, int fmt, int i, float k) {   /* signed component, scale k */
    if (fmt == 3) { float f; memcpy(&f, p + i * 4, 4); return f; }
    if (fmt == 2) return (float)(int16_t)(p[i * 2] | p[i * 2 + 1] << 8) * k;
    return (float)(int8_t)p[i] * k;
}
static inline float rdu(const uint8_t *p, int fmt, int i, float k) {   /* unsigned component */
    if (fmt == 3) { float f; memcpy(&f, p + i * 4, 4); return f; }
    if (fmt == 2) return (float)(uint16_t)(p[i * 2] | p[i * 2 + 1] << 8) * k;
    return (float)p[i] * k;
}
static void fast_vertex(const uint8_t *v, const Layout *L, uint32_t defcol, float us, float vs, float uo, float vo, Vtx *o) {
    const int norm = !L->through;
    const uint8_t *pp = v + L->o_pos;
    float pk = !norm ? 1.0f : L->pos == 1 ? 1.0f / 127.0f : 1.0f / 32767.0f;
    o->x = rdc(pp, L->pos, 0, pk); o->y = rdc(pp, L->pos, 1, pk);
    if (L->through) {
        if (g_zflat) o->z = 0.0f;
        else if (L->pos == 2) o->z =(float)(uint16_t)(pp[4] | pp[5] << 8);
        else { float z = rdc(pp, L->pos, 2, pk); o->z = !(z >= 0.0f) ? 0.0f : z > 65535.0f ? 65535.0f : z; }
    } else o->z = rdc(pp, L->pos, 2, pk);
    if (L->tc) {
        const uint8_t *tp = v + L->o_tc;
        float tk = !norm ? 1.0f : L->tc == 1 ? 1.0f / 128.0f : 1.0f / 32768.0f;
        o->u = rdu(tp, L->tc, 0, tk) * us + uo; o->v = rdu(tp, L->tc, 1, tk) * vs + vo;
    } else { o->u = uo; o->v = vo; }
    uint32_t c = defcol;
    if (L->col >= 4) {
        const uint8_t *cp = v + L->o_col;
        c = L->col == 7 ? c8888(cp[0] | cp[1] << 8 | cp[2] << 16 | (uint32_t)cp[3] << 24)
                        : conv16(L->col - 4, cp[0] | cp[1] << 8);
    }
    o->r = (uint8_t)(c >> 24); o->g = (uint8_t)(c >> 16); o->b = (uint8_t)(c >> 8); o->a = (uint8_t)c;
}

/* Lit and/or skinned vertices (3D models), no morph, no sprites. Skinning blends the
 * per-draw world*bone matrices, so the result is already in world space (drawn with an
 * identity world matrix) and lighting needs no further transform. */
typedef struct {
    int skin, lit, has_pointlight;
    float wb[8][12];          /* world * bone[b] */
    float pk, tk, nk, wk;     /* component scales: position, texcoord, normal, weight */
} SkinLit;

static void skinlit_setup(SkinLit *S, const Layout *L, int skin, int lit) {
    S->skin = skin; S->lit = lit;
    if (skin) for (int b = 0; b < L->nw; b++) mul43(S->wb[b], g_ge.world, g_ge.bone + b * 12);
    S->pk = L->pos == 1 ? 1.0f / 127.0f : L->pos == 2 ? 1.0f / 32767.0f : 1.0f;
    S->tk = L->tc == 1 ? 1.0f / 128.0f : L->tc == 2 ? 1.0f / 32768.0f : 1.0f;
    S->nk = L->nrm == 1 ? 1.0f / 127.0f : L->nrm == 2 ? 1.0f / 32767.0f : 1.0f;
    S->wk = L->wt == 1 ? 1.0f / 128.0f : L->wt == 2 ? 1.0f / 32768.0f : 1.0f;
    S->has_pointlight = 0;
    if (lit) for (int l = 0; l < ls.n; l++) if (ls.l[l].type != 0) S->has_pointlight = 1;
}

static inline uint8_t clamp255(float f) { return f <= 0.0f ? 0 : f >= 255.0f ? 255 : (uint8_t)f; }

static void skinlit_vertex(const uint8_t *v, const Layout *L, const SkinLit *S, uint32_t defcol,
                           float us, float vs, float uo, float vo, Vtx *o) {
    float p[3], n[3] = { 0, 0, 0 }, wp[3] = { 0, 0, 0 }, wn[3] = { 0, 0, 0 };
    const uint8_t *pp = v + L->o_pos;
    p[0] = rdc(pp, L->pos, 0, S->pk); p[1] = rdc(pp, L->pos, 1, S->pk); p[2] = rdc(pp, L->pos, 2, S->pk);
    if (L->nrm) {
        const uint8_t *np = v + L->o_nrm;
        n[0] = rdc(np, L->nrm, 0, S->nk); n[1] = rdc(np, L->nrm, 1, S->nk); n[2] = rdc(np, L->nrm, 2, S->nk);
    }
    if (S->skin) {
        float m[12] = { 0 };
        const uint8_t *wpp = v + L->o_wt;
        for (int b = 0; b < L->nw; b++) {
            float w = rdu(wpp, L->wt, b, S->wk);
            if (w == 0.0f) continue;
            const float *bm = S->wb[b];
            for (int k = 0; k < 12; k++) m[k] += bm[k] * w;
        }
        xform43(m, p, wp);
        xform43n(m, n, wn);
        o->x = wp[0]; o->y = wp[1]; o->z = wp[2];
    } else {
        o->x = p[0]; o->y = p[1]; o->z = p[2];
        if (S->lit) {
            if (S->has_pointlight) xform43(g_ge.world, p, wp);
            xform43n(g_ge.world, n, wn);
        }
    }
    if (L->tc) {
        const uint8_t *tp = v + L->o_tc;
        o->u = rdu(tp, L->tc, 0, S->tk) * us + uo; o->v = rdu(tp, L->tc, 1, S->tk) * vs + vo;
    } else { o->u = uo; o->v = vo; }
    uint32_t c = defcol;
    if (L->col >= 4) {
        const uint8_t *cp = v + L->o_col;
        c = L->col == 7 ? c8888(cp[0] | cp[1] << 8 | cp[2] << 16 | (uint32_t)cp[3] << 24)
                        : conv16(L->col - 4, cp[0] | cp[1] << 8);
    }
    if (!S->lit) { o->r = (uint8_t)(c >> 24); o->g = (uint8_t)(c >> 16); o->b = (uint8_t)(c >> 8); o->a = (uint8_t)c; return; }
    /* PSP vertex lighting, same model as light() */
    const float *matamb = ls.matamb, *matdif = ls.matdif;
    float vc[3], va = ls.va, res[3];
    if (L->col >= 4 && (ls.mu & 3)) {
        const float k = 1.0f / 255.0f;
        vc[0] = (float)(c >> 24) * k; vc[1] = (float)((c >> 16) & 255) * k; vc[2] = (float)((c >> 8) & 255) * k;
        if (ls.mu & 1) { matamb = vc; va = (float)(c & 255) * k; }
        if (ls.mu & 2) matdif = vc;
    }
    for (int i = 0; i < 3; i++) res[i] = ls.emis[i] + ls.amb[i] * matamb[i];
    float nl2 = wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2];
    if (nl2 > 0) { float r = 1.0f / sqrtf(nl2); wn[0] *= r; wn[1] *= r; wn[2] *= r; }
    for (int l = 0; l < ls.n; l++) {
        float att = 1.0f, ndl;
        if (ls.l[l].type == 0) {
            ndl = wn[0] * ls.l[l].p[0] + wn[1] * ls.l[l].p[1] + wn[2] * ls.l[l].p[2];
        } else {
            float Lv[3] = { ls.l[l].p[0] - wp[0], ls.l[l].p[1] - wp[1], ls.l[l].p[2] - wp[2] };
            float d2 = Lv[0] * Lv[0] + Lv[1] * Lv[1] + Lv[2] * Lv[2];
            float dist = sqrtf(d2);
            float den = ls.l[l].k0 + ls.l[l].k1 * dist + ls.l[l].k2 * d2;
            att = den > 0 ? 1.0f / den : 1.0f;
            if (att > 1.0f) att = 1.0f;
            ndl = dist > 0 ? (wn[0] * Lv[0] + wn[1] * Lv[1] + wn[2] * Lv[2]) / dist : 0;
        }
        if (ndl < 0) ndl = 0;
        for (int i = 0; i < 3; i++)
            res[i] += att * (ls.l[l].la[i] * matamb[i] + ls.l[l].ld[i] * matdif[i] * ndl);
    }
    o->r = clamp255(res[0] * 255.0f); o->g = clamp255(res[1] * 255.0f); o->b = clamp255(res[2] * 255.0f);
    o->a = clamp255(va * 255.0f);
}

/* PSP vertex formats the attribute loader reads as they are. The loader aligns each
 * attribute to its element size, exactly like the PSP lays vertices out. */
static int gpu_fmt(int f, int is_signed, GPU_FORMATS *out) {
    if (f == 1) { *out = is_signed ? GPU_BYTE : GPU_UNSIGNED_BYTE; return 1; }
    if (f == 2 && is_signed) { *out = GPU_SHORT; return 1; }
    if (f == 3) { *out = GPU_FLOAT; return 1; }
    return 0;                         /* u16 texcoords/weights: no unsigned short loader */
}

static void unif4(int id, float x, float y, float z, float w);
static void unifb(int id, int on);
static void set_row43(int id, const float *m) {   /* PSP 4x3 (column-major) -> 3 uniform rows */
    for (int i = 0; i < 3; i++) unif4(id + i, m[i], m[3 + i], m[6 + i], m[9 + i]);
}

/* GPU vertex path: the shader skins and projects, so range culling cannot drop single
 * triangles there. A draw keeps the GPU path when its model box, moved by every matrix
 * that can affect it (skinned positions are weighted blends of those), lies in range;
 * otherwise it goes to the CPU path, which culls per triangle. */
static int rc_raw_ok(const Layout *L, uint32_t src, uint32_t nverts, int skin) {
    if (!g_rangecull || !nverts) return 1;
    float pk = L->pos == 1 ? 1.0f / 127.0f : L->pos == 2 ? 1.0f / 32767.0f : 1.0f;
    /* model boxes are cached by address, count and vertex type, and checked against the
     * raw position bytes of the first, middle and last vertex, so data the game rewrites
     * (effects) gets a fresh box */
    static struct { uint32_t src, n, vt, smp[9]; float lo[3], hi[3]; } box[1024];
    uint32_t vt = S(GE_VTYPE), h = ((src >> 4) ^ (src >> 14) ^ nverts * 0x9E37u) & 1023;
    uint32_t smp[9] = { 0 };
    {
        const uint8_t *b = gptr(src) + L->o_pos;
        uint32_t pb = L->pos == 1 ? 3 : L->pos == 2 ? 6 : 12, sz = (uint32_t)L->size;
        memcpy(&smp[0], b, pb);
        memcpy(&smp[3], b + (nverts / 2) * sz, pb);
        memcpy(&smp[6], b + (nverts - 1) * sz, pb);
    }
    float lo[3], hi[3];
    if (box[h].src == src && box[h].n == nverts && box[h].vt == vt && !memcmp(box[h].smp, smp, sizeof smp)) {
        memcpy(lo, box[h].lo, sizeof lo); memcpy(hi, box[h].hi, sizeof hi);
    } else {
        const uint8_t *v = gptr(src) + L->o_pos;
        for (int k = 0; k < 3; k++) lo[k] = hi[k] = rdc(v, L->pos, k, pk);
        for (uint32_t i = 1; i < nverts; i++) {
            v += L->size;
            for (int k = 0; k < 3; k++) {
                float c = rdc(v, L->pos, k, pk);
                if (c < lo[k]) lo[k] = c;
                if (c > hi[k]) hi[k] = c;
            }
        }
        box[h].src = src; box[h].n = nverts; box[h].vt = vt; memcpy(box[h].smp, smp, sizeof smp);
        memcpy(box[h].lo, lo, sizeof lo); memcpy(box[h].hi, hi, sizeof hi);
    }
    int clamp = (int)(S(GE_DEPTHCLAMP) & 1), nm = skin ? L->nw : 1, inside = 1;
    for (int b = 0; b < nm && inside; b++) {
        float wb[12];
        if (skin) mul43(wb, g_ge.world, g_ge.bone + b * 12);
        else memcpy(wb, g_ge.world, sizeof wb);
        for (int k = 0; k < 8 && inside; k++) {
            float c[3] = { k & 1 ? hi[0] : lo[0], k & 2 ? hi[1] : lo[1], k & 4 ? hi[2] : lo[2] }, w[3];
            uint8_t f;
            xform43(wb, c, w);
            if (rc_vertex(w[0], w[1], w[2], clamp, &f)) inside = 0;
        }
    }
    if (inside) return 1;
    if (skin) return 0;                       /* skinned: the CPU path decides per triangle */
    /* unskinned (large scenery crossing the view): check the vertices themselves */
    const uint8_t *v = gptr(src) + L->o_pos;
    for (uint32_t i = 0; i < nverts; i++, v += L->size) {
        float c[3] = { rdc(v, L->pos, 0, pk), rdc(v, L->pos, 1, pk), rdc(v, L->pos, 2, pk) }, w[3];
        uint8_t f;
        xform43(g_ge.world, c, w);
        if (rc_vertex(w[0], w[1], w[2], clamp, &f)) return 0;
    }
    return 1;
}

static int gpu_draw_raw(const Layout *L, int prim, int count, int ib, uint32_t vaddr, uint32_t iaddr,
                        int skin, int lit, float us, float vs, float uo, float vo) {
    GPU_FORMATS fw = 0, ft = 0, fn = 0, fp = 0;
    raw_why = 1;
    if (L->wt && (!skin || !gpu_fmt(L->wt, 0, &fw))) return 0;
    if (L->tc == 2) ft = GPU_SHORT;                /* u16: read as s16, the shader adds 65536 where negative */
    else if (L->tc && !gpu_fmt(L->tc, 0, &ft)) return 0;
    raw_why = 2;
    if (L->col && L->col != 7) return 0;          /* 16-bit colours: CPU path */
    raw_why = 1;
    if (L->nrm && !gpu_fmt(L->nrm, 1, &fn)) return 0;
    if (!gpu_fmt(L->pos, 1, &fp)) return 0;
    if (ib == 4) return 0;
    raw_why = 3;
    uint64_t tcopy = ptime();

    /* copy the vertices (and rebased 16-bit indices) into GPU-visible memory */
    uint32_t first = 0, nverts = (uint32_t)count;
    uint16_t idx_tmp_needed = ib != 0;
    if (ib) {
        if (!guest_valid(iaddr, (uint32_t)count * (uint32_t)ib)) return 0;
        const uint8_t *ip = gptr(iaddr);
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        for (int i = 0; i < count; i++) {
            uint32_t v = ib == 1 ? ip[i] : (uint32_t)(ip[2 * i] | ip[2 * i + 1] << 8);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        first = lo; nverts = hi - lo + 1;
    }
    uint32_t vbytes = nverts * (uint32_t)L->size, stride = (uint32_t)L->size, vt = S(GE_VTYPE);
    /* same vertex type as the bound buffer: put the data at a whole number of vertices
     * after its start and draw with a first-vertex offset, so the buffer stays bound */
    uint32_t voff, kfirst = 0;
    int rebind = 1;
    if (rb_base != 0xFFFFFFFFu && rb_vt == vt && rb_stride == stride) {
        uint32_t k = (rpos - rb_base + stride - 1) / stride;
        if (k + nverts < 65535) { kfirst = k; voff = rb_base + k * stride; rebind = 0; }
    }
    if (rebind) voff = (rpos + 15) & ~15u;
    uint32_t ioff = (voff + vbytes + 15) & ~15u;
    uint32_t end = ioff + (idx_tmp_needed ? (uint32_t)count * 2 : 0);
    if (end > RBUF_BYTES) return 0;
    uint32_t src = vaddr + first * (uint32_t)L->size;
    if (!guest_valid(src, vbytes)) return 0;
    { uint64_t tr = ptime(); int ok = rc_raw_ok(L, src, nverts, skin); uint64_t dr = ptime() - tr; g_prof_rc_us += dr; tcopy += dr;
      if (!ok) { g_range_fallbacks++; raw_why = 4; return 0; } }
    memcpy(rbuf + voff, gptr(src), vbytes);
    if (ib) {
        const uint8_t *ip = gptr(iaddr);
        uint16_t *o = (uint16_t *)(rbuf + ioff);
        uint32_t d = kfirst - first;      /* index into the bound buffer */
        if (ib == 1) for (int i = 0; i < count; i++) o[i] = (uint16_t)(ip[i] + d);
        else for (int i = 0; i < count; i++) o[i] = (uint16_t)((ip[2 * i] | ip[2 * i + 1] << 8) + d);
    }
    rpos = end;
    g_prof_copy_us += ptime() - tcopy;
    uint64_t tunif = ptime();

    /* attribute loaders in PSP order: weights, texcoord, colour, normal, position */
    if (cur_prog != 1) { C3D_BindProgram(&skin_prog); cur_prog = 1; }
    unifb(U.b_std, 0);
    int na = (L->wt ? (L->nw > 4 ? 2 : 1) : 0) + (L->tc != 0) + (L->col != 0) + (L->nrm != 0) + 1;
    if (attr_vt != vt) {
    attr_vt = vt;
    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    if (L->wt) {
        AttrInfo_AddLoader(ai, 4, fw, L->nw < 4 ? L->nw : 4);
        if (L->nw > 4) AttrInfo_AddLoader(ai, 5, fw, L->nw - 4);
    }
    if (L->tc) AttrInfo_AddLoader(ai, 1, ft, 2);
    if (L->col) AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
    if (L->nrm) AttrInfo_AddLoader(ai, 3, fn, 3);
    AttrInfo_AddLoader(ai, 0, fp, 3);
    attrs_custom = 1;
    }
    if (rebind) {
        uint64_t perm = 0;
        for (int i = 0; i < na; i++) perm |= (uint64_t)i << (4 * i);
        C3D_BufInfo *bi = C3D_GetBufInfo();
        BufInfo_Init(bi);
        BufInfo_Add(bi, rbuf + voff, L->size, na, perm);
        rb_base = voff; rb_vt = vt; rb_stride = stride;
    }

    /* uniforms */
    static const float zero12[12];
    if (skin) {
        float wb[12];
        for (int b = 0; b < 8; b++) {
            if (b < L->nw) { mul43(wb, g_ge.world, g_ge.bone + b * 12); set_row43(U.bone + 3 * b, wb); }
            else if (b < 4 || L->nw > 4) set_row43(U.bone + 3 * b, zero12);
        }
    } else set_row43(U.bone, g_ge.world);
    float pk = L->pos == 1 ? 1.0f / 127.0f : L->pos == 2 ? 1.0f / 32767.0f : 1.0f;
    float nk = L->nrm == 1 ? 1.0f / 127.0f : L->nrm == 2 ? 1.0f / 32767.0f : 1.0f;
    float wk = L->wt == 1 ? 1.0f / 128.0f : 1.0f, tk = L->tc == 1 ? 1.0f / 128.0f : L->tc == 2 ? 1.0f / 32768.0f : 1.0f;
    unif4(U.scl, pk, nk, 0, 0);
    if (skin) {
        float w[8];
        for (int i = 0; i < 8; i++) w[i] = i < L->nw ? wk : 0.0f;
        unif4(U.wsc0, w[0], w[1], w[2], w[3]);
        unif4(U.wsc1, w[4], w[5], w[6], w[7]);
    }
    unif4(U.uvsc, tk * us, tk * vs, 0, 0);
    if (L->tc == 2) unif4(U.uvwrap, tk * us * 65536.0f, tk * vs * 65536.0f, 0, 0);
    else unif4(U.uvwrap, 0, 0, 0, 0);
    unif4(U.uvoff, uo, vo, 0, 0);
    uint32_t ma = S(GE_MATAMBIENT);
    const float k255 = 1.0f / 255.0f;
    unif4(U.defcol, (float)(ma & 255) * k255, (float)((ma >> 8) & 255) * k255,
                  (float)((ma >> 16) & 255) * k255, (float)(S(GE_MATALPHA) & 255) * k255);
    unifb(U.b_skin, skin);
    unifb(U.b_w1, skin && L->nw > 4);
    unifb(U.b_tc, L->tc != 0);
    unifb(U.b_col, L->col == 7);
    unifb(U.b_lit, lit);
    if (lit) {
        int has_col = L->col == 7;
        unif4(U.emis, ls.emis[0], ls.emis[1], ls.emis[2], ls.va);
        unif4(U.gamb, ls.amb[0], ls.amb[1], ls.amb[2], 0);
        unif4(U.matamb, ls.matamb[0], ls.matamb[1], ls.matamb[2], 0);
        unif4(U.matdif, ls.matdif[0], ls.matdif[1], ls.matdif[2], 0);
        unif4(U.sel, has_col && (ls.mu & 1) ? 1.0f : 0.0f,
                      has_col && (ls.mu & 2) ? 1.0f : 0.0f, 0, 0);
        for (int l = 0; l < 4; l++) {
            int on = l < ls.n;
            unifb(U.b_l[l], on);
            unifb(U.b_p[l], on && ls.l[l].type != 0);
            if (!on) continue;
            unif4(U.lpos + l, ls.l[l].p[0], ls.l[l].p[1], ls.l[l].p[2], 0);
            unif4(U.lamb + l, ls.l[l].la[0], ls.l[l].la[1], ls.l[l].la[2], 0);
            unif4(U.ldif + l, ls.l[l].ld[0], ls.l[l].ld[1], ls.l[l].ld[2], 0);
            unif4(U.latt + l, ls.l[l].k0, ls.l[l].k1, ls.l[l].k2, 0);
        }
    }

    GPU_Primitive_t gp = prim == 4 ? GPU_TRIANGLE_STRIP : prim == 5 ? GPU_TRIANGLE_FAN : GPU_TRIANGLES;
    uint64_t tc = ptime();
    g_prof_unif_us += tc - tunif;
    if (ib) C3D_DrawElements(gp, count, C3D_UNSIGNED_SHORT, rbuf + ioff);
    else C3D_DrawArrays(gp, (int)kfirst, count);
    g_prof_c3d_us += ptime() - tc;
    g_prof_gpuverts += (uint64_t)count;
    if (frame_no == g_trace_frame)
        rt_log("draw vt=%06X prim=%d n=%d GPU path skin=%d lit=%d lights=%d tex=%d bytes=%u",
               (unsigned)S(GE_VTYPE), prim, count, skin, lit, lit ? ls.n : 0, (int)(S(GE_TEXENABLE) & 1), vbytes);
    return 1;
}

/* Seal mini-game helper (debug.txt "autoseal N"): the game draws two copies of the
 * creature's seal turning around the card; they are aligned when both copies have the
 * same angle. The press reaches the game a frame later, so the angle difference is
 * extrapolated one frame ahead. */
static void autoseal_quad(uint32_t tex, float ang) {
    static uint32_t fr = 0xFFFFFFFFu, ftex, last_press, prev_fr;
    static float a0, prev_d;
    static int n;
    if (fr != frame_no || ftex != tex) { fr = frame_no; ftex = tex; n = 0; }
    if (n++ == 0) { a0 = ang; return; }
    if (n != 2) return;
    float d = fmodf(a0 - ang + 540.0f, 360.0f) - 180.0f;
    float v = prev_fr + 1 == frame_no ? d - prev_d : 0.0f;
    if (v > 90 || v < -90) v = 0;
    float pred = d + v;
    prev_d = d; prev_fr = frame_no;
    if ((pred < g_autoseal && pred > -g_autoseal) && frame_no - last_press > 20) {
        last_press = frame_no;
        plat_press(0x4000, 60);
        rt_log("autoseal: frame %u, seal %06X, angles %.1f/%.1f, difference %.1f, next frame %.1f: pressing X",
               (unsigned)frame_no, (unsigned)tex, a0, ang, d, pred);
    }
}
static void fetch(uint32_t addr, const Layout *L, DV *d);
/* "sliverlog 1": find the draws behind thin streaks. Projects the draw's vertices
 * like the PSP (rc_m, viewport) and logs draws with a triangle over 120 px long
 * and under 3 px wide; each draw signature at most once per 300 frames. */
static void sliver_check(uint32_t vaddr, uint32_t iaddr, int ib, int count, int prim, const Layout *L) {
    static float sx[3000], sy[3000];
    static uint8_t ok[3000];
    for (int i = 0; i < count; i++) {
        uint32_t vi = ib == 1 ? mem_r8(iaddr + i) : ib == 2 ? mem_r16(iaddr + 2 * i) : ib == 4 ? mem_r32(iaddr + 4 * i) : (uint32_t)i;
        DV d;
        fetch(vaddr + vi * (uint32_t)L->size, L, &d);
        const float (*m)[4] = rc_m;
        float x = d.pos[0], y = d.pos[1], z = d.pos[2];
        float cx = m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3];
        float cy = m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3];
        float cw = m[3][0] * x + m[3][1] * y + m[3][2] * z + m[3][3];
        ok[i] = cw > 0.001f;
        if (ok[i]) { sx[i] = cx * rc_vp[0] / cw + rc_vp[1] - 2048; sy[i] = cy * rc_vp[2] / cw + rc_vp[3] - 2048; }
    }
    int ntri = prim == 3 ? count / 3 : count - 2, worst = -1;
    float wl = 0, ww = 0;
    for (int t = 0; t < ntri; t++) {
        int a = prim == 3 ? 3 * t : prim == 4 ? t : 0, b = prim == 3 ? 3 * t + 1 : t + 1, c = prim == 3 ? 3 * t + 2 : t + 2;
        if (!ok[a] || !ok[b] || !ok[c]) continue;
        float e[3] = { hypotf(sx[b] - sx[a], sy[b] - sy[a]), hypotf(sx[c] - sx[b], sy[c] - sy[b]), hypotf(sx[a] - sx[c], sy[a] - sy[c]) };
        float lmax = e[0] > e[1] ? (e[0] > e[2] ? e[0] : e[2]) : (e[1] > e[2] ? e[1] : e[2]);
        float area2 = fabsf((sx[b] - sx[a]) * (sy[c] - sy[a]) - (sx[c] - sx[a]) * (sy[b] - sy[a]));
        float width = lmax > 0 ? area2 / lmax : 0;
        if (lmax > 120 && width < 3 && width > 0.01f && lmax > wl) { wl = lmax; ww = width; worst = t; }
    }
    if (worst < 0) return;
    uint32_t ta = (S(GE_TEXADDR0) & 0xFFFFF0) | ((S(GE_TEXBUFWIDTH0) & 0x0F0000) << 8);
    uint32_t sig = vaddr ^ (uint32_t)count * 2654435761u ^ ta;
    static uint32_t sigs[64], when[64];
    for (int i = 0; i < 64; i++) if (sigs[i] == sig && frame_no - when[i] < 300) return;
    static int slot; sigs[slot] = sig; when[slot] = frame_no; slot = (slot + 1) & 63;
    int a = prim == 3 ? 3 * worst : prim == 4 ? worst : 0;
    rt_log("sliver: frame %u prim %d n %d vt %06X @%08X idx %d tex %d @%08X %ux%u blend %d/%03X, triangle %d: %.0f px long, %.2f px wide, from (%.0f,%.0f) [%u..]",
           (unsigned)frame_no, prim, count, (unsigned)S(GE_VTYPE), (unsigned)vaddr, ib, (int)(S(GE_TEXENABLE) & 1), (unsigned)ta,
           1u << (S(GE_TEXSIZE0) & 15), 1u << ((S(GE_TEXSIZE0) >> 8) & 15), (int)(S(GE_BLENDENABLE) & 1), (unsigned)(S(GE_BLENDMODE) & 0xFFF),
           worst, wl, ww, sx[a], sy[a], (unsigned)a);
    {
        static int nm;
        if (ta == 0x0999C020u && nm++ < 6) {
            const float *W = g_ge.world, *V = g_ge.view;
            float ax[8];
            for (int k = 0; k < 8; k++) { uint32_t u = mem_r32(0x08DDA810u + 4 * k); memcpy(&ax[k], &u, 4); }
            rt_log("  world %g %g %g | %g %g %g | %g %g %g | %g %g %g", W[0], W[1], W[2], W[3], W[4], W[5], W[6], W[7], W[8], W[9], W[10], W[11]);
            rt_log("  view %g %g %g | %g %g %g | %g %g %g | %g %g %g", V[0], V[1], V[2], V[3], V[4], V[5], V[6], V[7], V[8], V[9], V[10], V[11]);
            rt_log("  billboard axes %g %g %g %g | %g %g %g %g", ax[0], ax[1], ax[2], ax[3], ax[4], ax[5], ax[6], ax[7]);
        }
    }
    if (count <= 6 && !ib)
        for (int i = 0; i < count; i++) {
            uint32_t w[6] = { 0 };
            for (int k = 0; k < L->size / 4 && k < 6; k++) w[k] = mem_r32(vaddr + i * L->size + 4 * k);
            rt_log("  v%d raw %08X %08X %08X %08X %08X %08X screen %.1f %.1f", i, (unsigned)w[0], (unsigned)w[1], (unsigned)w[2],
                   (unsigned)w[3], (unsigned)w[4], (unsigned)w[5], sx[i], sy[i]);
        }
}
static void skinlit_check(uint32_t addr, const Layout *L, const SkinLit *S, const float *defcol, const Vtx *o) {
    static int checked;
    static float maxp, maxc;
    DV d;
    fetch(addr, L, &d);
    if (L->col < 4) memcpy(d.col, defcol, 4 * sizeof(float));
    if (S->skin) {
        float p[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 };
        for (int b = 0; b < L->nw; b++) {
            if (d.w[b] == 0) continue;
            float tp[3], tn[3];
            xform43(g_ge.bone + b * 12, d.pos, tp);
            xform43n(g_ge.bone + b * 12, d.nrm, tn);
            for (int k = 0; k < 3; k++) { p[k] += tp[k] * d.w[b]; n[k] += tn[k] * d.w[b]; }
        }
        memcpy(d.pos, p, sizeof p);
        memcpy(d.nrm, n, sizeof n);
    }
    float wp[3], wn[3];
    xform43(g_ge.world, d.pos, wp);
    xform43n(g_ge.world, d.nrm, wn);
    if (S->lit) light(&d, wp, wn, L->col >= 4, d.col);
    const float *ref = S->skin ? wp : d.pos;    /* fast path outputs world space when skinned */
    float dp = fabsf(ref[0] - o->x) + fabsf(ref[1] - o->y) + fabsf(ref[2] - o->z);
    float sc = fabsf(ref[0]) + fabsf(ref[1]) + fabsf(ref[2]) + 1e-3f;
    float rel = dp / sc;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = d.col[i] < 0 ? 0 : d.col[i] > 255 ? 255 : (uint8_t)d.col[i];
    float dc = (float)(abs(c[0] - o->r) + abs(c[1] - o->g) + abs(c[2] - o->b) + abs(c[3] - o->a));
    if (rel > maxp) maxp = rel;
    if (dc > maxc) maxc = dc;
    if (++checked % 50000 == 0)
        rt_log("skincheck: %d vertices, max relative position error %g, max colour error %g", checked, maxp, maxc);
}

/* ------------------------------------------------------------------ CPU-written framebuffers */
/* Some screens are composed by the CPU writing VRAM directly (the camera image
 * via sceJpegMJpegCsc) with GPU drawing on top. The PSP GPU draws over VRAM;
 * we render into a separate target, so a CPU-written buffer is uploaded as the
 * background before the first GPU draw into it. */
static uint32_t cpu_dirty_fb[4], g_cpu_fb_reshown;
static int n_cpu_dirty;
static void draw_fb_quad(uint32_t fb, uint32_t stride, uint32_t format);

static Rtt *rtt_find(uint32_t fb) {
    for (int i = 0; i < NRTT; i++) if (rtts[i].rt && rtts[i].fb == fb) return &rtts[i];
    return NULL;
}
/* render target for the current (offscreen) framebuffer; NULL = not drawn */
static Rtt *rtt_get(void) {
    if (!g_rtt) return NULL;
    uint32_t fb = ((S(GE_FBPTR) & 0xFFFFF0) | ((S(GE_FBWIDTH) & 0xFF0000) << 8)) & 0x1FFFFF;
    uint32_t fbw = S(GE_FBWIDTH) & 0x7FF, sh = ((S(GE_SCISSOR2) >> 10) & 0x3FF) + 1;
    if (fbw < 8 || fbw > 256 || sh > 256) return NULL;    /* small pictures only */
    uint32_t w = pot8(fbw), h = pot8(sh);
    if (w != fbw) return NULL;
    Rtt *r = rtt_find(fb);
    if (r && (r->w != w || r->h < h)) {
        C3D_RenderTargetDelete(r->rt); C3D_TexDelete(&r->tex); r->rt = NULL; r = NULL;
    }
    if (!r) {
        for (int i = 0; i < NRTT && !r; i++) if (!rtts[i].rt) r = &rtts[i];
        if (!r) return NULL;
        if (!C3D_TexInitVRAM(&r->tex, (u16)w, (u16)h, GPU_RGBA8)) return NULL;
        r->rt = C3D_RenderTargetCreateFromTex(&r->tex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH16);
        if (!r->rt) { C3D_TexDelete(&r->tex); return NULL; }
        r->fb = fb; r->w = w; r->h = h;
        rt_log("gpu: render-to-texture target for VRAM %06X (%ux%u)", (unsigned)fb, (unsigned)w, (unsigned)h);
    }
    r->frame = frame_no;
    return r;
}
static void use_target(Rtt *r) {
    C3D_RenderTarget *t = r ? r->rt : target;
    if (cur_rt == t) return;
    C3D_FrameDrawOn(t);
    cur_rt = t;
    if (r) { mx_w = r->w; mx_h = r->h; mx_tilt = 0; }
    else { mx_w = 480; mx_h = 272; mx_tilt = 1; }
}

/* the game's side (camera conversions) marks; the GE worker draws and unmarks */
void gpu_mark_cpu_write(uint32_t fb_addr) {
    uint32_t off = fb_addr & 0x1FFFFF;
    plat_mutex_lock(cpu_dirty_mx);
    int known = 0;
    for (int i = 0; i < n_cpu_dirty; i++) if (cpu_dirty_fb[i] == off) known = 1;
    if (!known && n_cpu_dirty < 4) cpu_dirty_fb[n_cpu_dirty++] = off;
    plat_mutex_unlock(cpu_dirty_mx);
}

/* A buffer keeps its CPU-written picture on the PSP until something overwrites it.
 * The game converts camera frames into its two framebuffers less often than it renders
 * (about 20 conversions for 29 frames a second on hardware), so a frame drawn into a
 * buffer without a fresh conversion still shows the previous camera picture. Our
 * render target starts cleared, so such a buffer gets its (unchanged) VRAM picture
 * again; for a few frames only, so menus that follow are not slowed down. */
#define CPU_FB_KEEP_FRAMES 12
static struct { uint32_t fb, frame; } cpu_fb_recent[4];
static void upload_cpu_background(void) {
    static uint32_t seen_frame = 0xFFFFFFFFu;     /* re-showing is for the frame's first draw only */
    int first = seen_frame != frame_no;
    seen_frame = frame_no;
    if (!n_cpu_dirty && !first) return;
    uint32_t fb = ((S(GE_FBPTR) & 0xFFFFF0) | ((S(GE_FBWIDTH) & 0xFF0000) << 8)) & 0x1FFFFF;
    int dirty = 0;
    plat_mutex_lock(cpu_dirty_mx);
    for (int i = 0; i < n_cpu_dirty && !dirty; i++)
        if (cpu_dirty_fb[i] == fb) { cpu_dirty_fb[i] = cpu_dirty_fb[--n_cpu_dirty]; dirty = 1; }
    plat_mutex_unlock(cpu_dirty_mx);
    if (dirty) {
            int slot = 0;
            for (int k = 0; k < 4; k++) {
                if (cpu_fb_recent[k].fb == fb) { slot = k; break; }
                if (cpu_fb_recent[k].frame < cpu_fb_recent[slot].frame) slot = k;
            }
            cpu_fb_recent[slot].fb = fb; cpu_fb_recent[slot].frame = frame_no;
            draw_fb_quad(0x04000000u | fb, S(GE_FBWIDTH) & 0x7FF, S(GE_FBPIXFORMAT) & 3);
            return;
        }
    if (!first) return;
    for (int k = 0; k < 4; k++)
        if (cpu_fb_recent[k].fb == fb && cpu_fb_recent[k].frame && frame_no - cpu_fb_recent[k].frame <= CPU_FB_KEEP_FRAMES) {
            g_cpu_fb_reshown++;
            draw_fb_quad(0x04000000u | fb, S(GE_FBWIDTH) & 0x7FF, S(GE_FBPIXFORMAT) & 3);
            return;
        }
}

/* ------------------------------------------------------------------ draw */
static void gpu_draw_inner(int prim, int count);
void gpu_draw(int prim, int count) {
    uint64_t t0 = ptime();
    gpu_draw_inner(prim, count);
    g_prof_draw_us += ptime() - t0;
    if (fx_active && fx_step >= 0) { fx_draw_us += ptime() - t0; fx_draws++; }
}
static void gpu_draw_inner(int prim, int count) {
    Layout L;
    layout(S(GE_VTYPE), &L);
    static const int isz[4] = { 0, 1, 2, 4 };
    int ib = isz[L.idx];
    uint32_t vaddr = g_ge.vaddr, iaddr = g_ge.iaddr;
    if (ib) g_ge.iaddr += (uint32_t)(count * ib);
    else g_ge.vaddr += (uint32_t)(count * L.size);

    if (frame_no == g_trace_frame) {   /* one-frame trace: every draw, skipped or not */
        uint32_t ta = (S(GE_TEXADDR0) & 0xFFFFF0) | ((S(GE_TEXBUFWIDTH0) & 0x0F0000) << 8);
        rt_log("ge vt=%06X prim=%d n=%d fb=%06X/%u fmt%u tex=%d @%08X f%u bw%u sz%04X clut=%06X@%08X tf=%X bl=%d:%X/%06X/%06X zt=%d:%X zm=%X msk=%06X/%02X %s",
               (unsigned)S(GE_VTYPE), prim, count,
               (unsigned)(((S(GE_FBPTR) & 0xFFFFF0) | ((S(GE_FBWIDTH) & 0xFF0000) << 8)) & 0x1FFFFF),
               (unsigned)(S(GE_FBWIDTH) & 0x7FF), (unsigned)(S(GE_FBPIXFORMAT) & 3),
               (int)(S(GE_TEXENABLE) & 1), (unsigned)ta, (unsigned)(S(GE_TEXFORMAT) & 15),
               (unsigned)(S(GE_TEXBUFWIDTH0) & 0x7FF), (unsigned)(S(GE_TEXSIZE0) & 0xFFFF),
               (unsigned)S(GE_CLUTFORMAT), (unsigned)((S(GE_CLUTADDR) & 0xFFFFF0) | ((S(GE_CLUTADDRUPPER) & 0x0F0000) << 8)),
               (unsigned)S(GE_TEXFUNC), (int)(S(GE_BLENDENABLE) & 1), (unsigned)S(GE_BLENDMODE),
               (unsigned)S(GE_BLENDFIXA), (unsigned)S(GE_BLENDFIXB),
               (int)(S(GE_ZTESTENABLE) & 1), (unsigned)S(GE_ZTEST), (unsigned)S(GE_ZMASK),
               (unsigned)S(GE_MASKRGB), (unsigned)S(GE_MASKALPHA),
               fb_is_displayed() ? "shown" : "OFFSCREEN");
    }
    if (g_tracetex && (S(GE_TEXENABLE) & 1) &&
        ((S(GE_TEXADDR0) & 0xFFFFF0) | ((S(GE_TEXBUFWIDTH0) & 0x0F0000) << 8)) == g_tracetex) {
        g_tracetex = 0;
        g_trace_frame = frame_no + 2 + g_traceafter;
        rt_log("tracetex: texture seen at frame %u, tracing frame %u", (unsigned)frame_no, (unsigned)g_trace_frame);
    }
    {   /* render-to-texture diagnostics: first offscreen draws and VRAM texture uses */
        static int n_off, n_vt;
        uint32_t fbo = ((S(GE_FBPTR) & 0xFFFFF0) | ((S(GE_FBWIDTH) & 0xFF0000) << 8)) & 0x1FFFFF;
        uint32_t ta = (S(GE_TEXADDR0) & 0xFFFFF0) | ((S(GE_TEXBUFWIDTH0) & 0x0F0000) << 8);
        if (!fb_is_displayed() && n_off < 40) {
            n_off++;
            rt_log("rtt: frame %u offscreen draw fb=%06X/%u fmt%u vt=%06X prim=%d n=%d tex=%d @%08X f%u sz%04X clear=%d",
                   (unsigned)frame_no, (unsigned)fbo, (unsigned)(S(GE_FBWIDTH) & 0x7FF), (unsigned)(S(GE_FBPIXFORMAT) & 3),
                   (unsigned)S(GE_VTYPE), prim, count, (int)(S(GE_TEXENABLE) & 1), (unsigned)ta,
                   (unsigned)(S(GE_TEXFORMAT) & 15), (unsigned)(S(GE_TEXSIZE0) & 0xFFFF), (int)(S(GE_CLEARMODE) & 1));
        }
        if ((S(GE_TEXENABLE) & 1) && (ta & 0x1F000000u) == 0x04000000u && n_vt < 40) {
            n_vt++;
            rt_log("rtt: frame %u texture from VRAM @%08X f%u bw%u sz%04X, drawing into fb=%06X",
                   (unsigned)frame_no, (unsigned)ta, (unsigned)(S(GE_TEXFORMAT) & 15),
                   (unsigned)(S(GE_TEXBUFWIDTH0) & 0x7FF), (unsigned)(S(GE_TEXSIZE0) & 0xFFFF), (unsigned)fbo);
        }
    }
    if (count <= 0 || !L.pos || prim < 3) { skipped_draws++; return; }
    Rtt *rtt = NULL;
    if (!fb_is_displayed() && !(rtt = rtt_get())) { skipped_draws++; return; }
    int out_n = prim == 6 ? count / 2 * 6 : count;
    if ((vpos + (uint32_t)out_n + 6) * sizeof(Vtx) > VBUF_BYTES) { skipped_draws++; return; }
    begin_frame();
    if (g_drawsweep && frame_no >= g_drawsweep) {
        static const uint16_t lim[] = { 0, 1, 2, 3, 33, 65, 97, 129, 130, 132, 137, 138, 139, 140, 141, 144, 147, 150, 160, 999 };
        uint32_t k = (frame_no - g_drawsweep) / 10;
        if (k < sizeof lim / sizeof lim[0] && frame_draws++ >= lim[k]) { skipped_draws++; return; }
    }
    use_target(rtt);
    if (rtt) g_rtt_draws++;
    else { uint64_t tb = ptime(); upload_cpu_background(); g_prof_bg_us += ptime() - tb; }

    int clear = S(GE_CLEARMODE) & 1;
    int textured = !clear && (S(GE_TEXENABLE) & 1);
    g_zflat = L.through && !clear && !(S(GE_ZTESTENABLE) & 1) && g_zflat_on;
    uint32_t tw = 1, th = 1;
    uint64_t tt = ptime();
    C3D_Tex *tex = textured ? get_texture(&tw, &th) : NULL;
    g_prof_tex_us += ptime() - tt;
    if (textured && !tex) textured = 0;
    g_prof_verts += (uint64_t)count;

    /* uv mapping: through = texels; otherwise uv*scale+offset; then account for padding */
    float us = 1, vs = 1, uo = 0, vo = 0;
    if (textured) {
        float pw = (float)tex->width, ph = (float)tex->height;
        if (L.through) { us = 1.0f / pw; vs = 1.0f / ph; }
        else {
            us = f24(S(GE_USCALE)) * tw / pw; vs = f24(S(GE_VSCALE)) * th / ph;
            uo = f24(S(GE_UOFF)) * tw / pw; vo = f24(S(GE_VOFF)) * th / ph;
        }
        /* PICA samples v=1 at the first texture row in memory; we store PSP row 0
         * first, so flip: v' = 1 - v (padding already folded into the scale) */
        vs = -vs;
        vo = 1.0f - vo;
        uint32_t filt = S(GE_TEXFILTER), wrap = S(GE_TEXWRAP);
        C3D_TexSetFilter(tex, (filt >> 8) & 1 ? GPU_LINEAR : GPU_NEAREST, (filt & 1) ? GPU_LINEAR : GPU_NEAREST);
        C3D_TexSetWrap(tex, (wrap & 1) ? GPU_CLAMP_TO_EDGE : GPU_REPEAT, (wrap >> 8) & 1 ? GPU_CLAMP_TO_EDGE : GPU_REPEAT);
        C3D_TexBind(0, tex);
    }
    { uint64_t ts = ptime(); apply_state(textured, clear); g_prof_state_us += ptime() - ts; }

    int lighting = !L.through && !clear && (S(GE_LIGHTING) & 1) && L.nrm;
    if (lighting) light_setup();
    int skin = !L.through && L.wt;
    int ab_cpu = g_abtest && g_shot_every && frame_no % g_shot_every == g_shot_every - 1;
    if (g_sliverlog && !L.through && !skin && !clear && prim >= 3 && prim <= 5 && count >= 3 && count <= 3000) {
        set_matrix(0, 0);
        sliver_check(vaddr, iaddr, ib, count, prim, &L);
    }
    if (g_gpuskin && skin_ready && !g_skincheck && !ab_cpu && !L.through && !clear && L.nmorph == 1 && prim >= 3 && prim <= 5) {
        uint64_t tg = ptime();
        uint64_t tm = ptime();
        set_matrix(0, 1);
        g_prof_mtx_us += ptime() - tm;
        int done = gpu_draw_raw(&L, prim, count, ib, vaddr, iaddr, skin, lighting, us, vs, uo, vo);
        g_prof_vtx_us += ptime() - tg;
        if (done) { g_prof_ndraws++; return; }
        g_cpu_why[raw_why] += (uint64_t)count;          /* 1 format, 2 16-bit colour, 3 buffer/address, 4 range */
    } else g_cpu_why[clear ? 5 : L.through ? 6 : prim == 6 ? 7 : L.nmorph != 1 ? 8 : 9] += (uint64_t)count;
    int skinlit_path = g_fastskin && L.nmorph == 1 && prim != 6 && (skin || lighting);
    { uint64_t tm = ptime(); set_matrix(L.through, skinlit_path && skin); g_prof_mtx_us += ptime() - tm; }
    float defcol[4];
    {
        uint32_t ma = S(GE_MATAMBIENT);
        defcol[0] = (float)(ma & 255); defcol[1] = (float)((ma >> 8) & 255);
        defcol[2] = (float)((ma >> 16) & 255); defcol[3] = (float)(S(GE_MATALPHA) & 255);
    }

    Vtx *out = vbuf + vpos;
    uint64_t tv = ptime();
    g_prof_ndraws++;
    if (skinlit_path) {
        static SkinLit SL;
        skinlit_setup(&SL, &L, skin, lighting);
        uint32_t ma = S(GE_MATAMBIENT);
        uint32_t defc = pica(ma & 255, (ma >> 8) & 255, (ma >> 16) & 255, S(GE_MATALPHA) & 255);
        const uint8_t *vb = gptr(vaddr);
        if (!ib && !g_skincheck) {
            for (int i = 0; i < count; i++) skinlit_vertex(vb + i * L.size, &L, &SL, defc, us, vs, uo, vo, out++);
        } else {
            for (int i = 0; i < count; i++) {
                uint32_t vi = ib == 1 ? mem_r8(iaddr + i) : ib == 2 ? mem_r16(iaddr + 2 * i) : ib == 4 ? mem_r32(iaddr + 4 * i) : (uint32_t)i;
                skinlit_vertex(gptr(vaddr + vi * (uint32_t)L.size), &L, &SL, defc, us, vs, uo, vo, out);
                if (g_skincheck) skinlit_check(vaddr + vi * (uint32_t)L.size, &L, &SL, defcol, out);
                out++;
            }
        }
    } else if (L.nmorph == 1 && !skin && !lighting && prim != 6) {
        uint32_t ma = S(GE_MATAMBIENT);
        uint32_t defc = pica(ma & 255, (ma >> 8) & 255, (ma >> 16) & 255, S(GE_MATALPHA) & 255);
        const uint8_t *vb = gptr(vaddr);
        int qdump = 0;
        if (prim == 4 && count == 4 && !L.through && frame_no == g_trace_frame && (S(GE_BLENDMODE) & 0xFFF) == 0x0A2 && tw == 128 && th == 128) {
            static int nq;
            if (nq++ < 4) {
                qdump = 1;
                extern uint32_t g_vwatch_lo, g_vwatch_hi;
                const float *W = g_ge.world, *V = g_ge.view, *P = g_ge.proj;
                rt_log("  quad world %g %g %g | %g %g %g | %g %g %g | %g %g %g", W[0], W[1], W[2], W[3], W[4], W[5], W[6], W[7], W[8], W[9], W[10], W[11]);
                rt_log("  quad view %g %g %g | %g %g %g | %g %g %g | %g %g %g", V[0], V[1], V[2], V[3], V[4], V[5], V[6], V[7], V[8], V[9], V[10], V[11]);
                rt_log("  quad proj %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", P[0], P[1], P[2], P[3], P[4], P[5], P[6], P[7], P[8], P[9], P[10], P[11], P[12], P[13], P[14], P[15]);
                rt_log("  quad uv scale %g %g off %g %g wrap %X filt %X tf %X env %06X mat %06X/%02X tex %ux%u bufw %u",
                       f24(S(GE_USCALE)), f24(S(GE_VSCALE)), f24(S(GE_UOFF)), f24(S(GE_VOFF)),
                       (unsigned)S(GE_TEXWRAP), (unsigned)S(GE_TEXFILTER), (unsigned)S(GE_TEXFUNC), (unsigned)S(GE_TEXENVCOLOR) & 0xFFFFFF,
                       (unsigned)S(GE_MATAMBIENT) & 0xFFFFFF, (unsigned)S(GE_MATALPHA) & 0xFF, (unsigned)tw, (unsigned)th,
                       (unsigned)(S(GE_TEXBUFWIDTH0) & 0x7FF));
                for (int i = 0; i < 4; i++) {
                    const uint8_t *p = vb + (ib ? 0 : i * L.size);
                    uint32_t f[5]; memcpy(f, p, sizeof f);
                    rt_log("  quad v%d raw %08X %08X %08X %08X %08X (size %d, vt %06X)", i, (unsigned)f[0], (unsigned)f[1], (unsigned)f[2], (unsigned)f[3], (unsigned)f[4], L.size, (unsigned)S(GE_VTYPE));
                }
            }
        }
        if (!ib) {
            for (int i = 0; i < count; i++) fast_vertex(vb + i * L.size, &L, defc, us, vs, uo, vo, out++);
            if (qdump) for (int i = 0; i < 4; i++) { Vtx *q = out - 4 + i; rt_log("  quad out%d pos %g %g %g uv %g %g", i, q->x, q->y, q->z, q->u, q->v); }
            if ((g_seallog || g_autoseal) && prim == 4 && count == 4 && !L.through && (S(GE_BLENDMODE) & 0xFFF) == 0x0A2 && tw == 128 && th == 128) {
                const float *W = g_ge.world, *V = g_ge.view;
                float wp[4][3];
                for (int i = 0; i < 4; i++) {
                    Vtx *q = out - 4 + i;
                    for (int k = 0; k < 3; k++) wp[i][k] = W[k] * q->x + W[3 + k] * q->y + W[6 + k] * q->z + W[9 + k];
                }
                float cx = (wp[0][0] + wp[1][0] + wp[2][0] + wp[3][0]) / 4, cy = (wp[0][1] + wp[1][1] + wp[2][1] + wp[3][1]) / 4,
                      cz = (wp[0][2] + wp[1][2] + wp[2][2] + wp[3][2]) / 4;
                uint32_t ta = S(GE_TEXADDR0) & 0xFFFFF0;
                if (g_autoseal && ta >= 0x9A5920 && ta <= 0x9B5D20) autoseal_quad(ta, atan2f(cx, cz) * 57.29578f);
                if (g_seallog) rt_log("seal %u %06X c %.3f %.3f %.3f e %.3f %.3f %.3f a %02X%06X v %.2f %.2f %.2f",
                       (unsigned)frame_no, (unsigned)(S(GE_TEXADDR0) & 0xFFFFF0), cx, cy, cz,
                       wp[1][0] - wp[0][0], wp[1][1] - wp[0][1], wp[1][2] - wp[0][2],
                       (unsigned)S(GE_MATALPHA) & 0xFF, (unsigned)S(GE_MATAMBIENT) & 0xFFFFFF, V[9], V[10], V[11]);
            }
        } else {
            for (int i = 0; i < count; i++) {
                uint32_t vi = ib == 1 ? mem_r8(iaddr + i) : ib == 2 ? mem_r16(iaddr + 2 * i) : mem_r32(iaddr + 4 * i);
                fast_vertex(gptr(vaddr + vi * (uint32_t)L.size), &L, defc, us, vs, uo, vo, out++);
            }
        }
    } else {
    DV prev;
    memset(&prev, 0, sizeof prev);
    for (int i = 0; i < count; i++) {
        uint32_t vi = i;
        if (ib == 1) vi = mem_r8(iaddr + i);
        else if (ib == 2) vi = mem_r16(iaddr + 2 * i);
        else if (ib == 4) vi = mem_r32(iaddr + 4 * i);
        DV d;
        fetch(vaddr + vi * (uint32_t)L.size, &L, &d);
        if (L.col < 4) memcpy(d.col, defcol, sizeof defcol);
        if (skin) {
            float p[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 };
            for (int b = 0; b < L.nw; b++) {
                if (d.w[b] == 0) continue;
                float tp[3], tn[3];
                xform43(g_ge.bone + b * 12, d.pos, tp);
                xform43n(g_ge.bone + b * 12, d.nrm, tn);
                for (int k = 0; k < 3; k++) { p[k] += tp[k] * d.w[b]; n[k] += tn[k] * d.w[b]; }
            }
            memcpy(d.pos, p, sizeof p);
            memcpy(d.nrm, n, sizeof n);
        }
        if (lighting) {
            float wp[3], wn[3];
            xform43(g_ge.world, d.pos, wp);
            xform43n(g_ge.world, d.nrm, wn);
            light(&d, wp, wn, L.col >= 4, d.col);
        }
        if (prim == 4 && count == 4 && !L.through && frame_no == g_trace_frame) {
            static int nq;
            if (i == 0 && nq < 12) {
                nq++;
                const float *W = g_ge.world, *V = g_ge.view, *P = g_ge.proj;
                rt_log("  quad world %g %g %g %g %g %g %g %g %g %g %g %g", W[0], W[1], W[2], W[3], W[4], W[5], W[6], W[7], W[8], W[9], W[10], W[11]);
                rt_log("  quad view %g %g %g %g %g %g %g %g %g %g %g %g", V[0], V[1], V[2], V[3], V[4], V[5], V[6], V[7], V[8], V[9], V[10], V[11]);
                rt_log("  quad proj %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g", P[0], P[1], P[2], P[3], P[4], P[5], P[6], P[7], P[8], P[9], P[10], P[11], P[12], P[13], P[14], P[15]);
                rt_log("  quad vp %g %g %g / %g %g %g off %u %u", f24(S(GE_VPXS)), f24(S(GE_VPYS)), f24(S(GE_VPZS)), f24(S(GE_VPXC)), f24(S(GE_VPYC)), f24(S(GE_VPZC)),
                       (unsigned)(S(GE_OFFSETX) & 0xFFFF), (unsigned)(S(GE_OFFSETY) & 0xFFFF));
            }
            if (nq <= 12) rt_log("  quad v%d %g %g %g uv %g %g", i, d.pos[0], d.pos[1], d.pos[2], d.uv[0], d.uv[1]);
        }
        if (prim == 6 && frame_no == g_trace_frame && i < 4)
            rt_log("  sprite v%d pos %.2f %.2f %.2f uv %.3f %.3f tex %ux%u", i, d.pos[0], d.pos[1], d.pos[2], d.uv[0], d.uv[1],
                   (unsigned)(tex ? tex->width : 0), (unsigned)(tex ? tex->height : 0));
        if (prim == 6) {
            if (i & 1) {   /* sprite: prev = top-left, d = bottom-right; colour/z from d */
                DV c[4];
                for (int k = 0; k < 4; k++) c[k] = d;
                c[0].pos[0] = prev.pos[0]; c[0].pos[1] = prev.pos[1]; c[0].uv[0] = prev.uv[0]; c[0].uv[1] = prev.uv[1];
                c[1].pos[1] = prev.pos[1]; c[1].uv[1] = prev.uv[1];
                c[2].pos[0] = prev.pos[0]; c[2].uv[0] = prev.uv[0];
                const int order[6] = { 0, 1, 2, 2, 1, 3 };
                for (int k = 0; k < 6; k++) emit(out++, &c[order[k]], us, vs, uo, vo);
            } else prev = d;
        } else {
            emit(out++, &d, us, vs, uo, vo);
        }
    }
    }
    g_prof_vtx_us += ptime() - tv;
    uint64_t tc3 = ptime();
    std_attrs();
    C3D_BufInfo *bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, vbuf + vpos, sizeof(Vtx), 3, 0x210);
    GPU_Primitive_t gp = prim == 4 ? GPU_TRIANGLE_STRIP : prim == 5 ? GPU_TRIANGLE_FAN : GPU_TRIANGLES;
    int n = (int)(out - (vbuf + vpos));
    if (!L.through && !clear && prim >= 3 && prim <= 5 && g_rangecull &&
        (vpos + 4u * (uint32_t)n) * sizeof(Vtx) <= VBUF_BYTES) {
        int m = range_cull(vbuf + vpos, n, prim);
        if (m >= 0) { n = m; gp = GPU_TRIANGLES; }
    }
    if (frame_no == g_trace_frame && n > 0) {   /* one-frame draw trace (debug) */
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f, u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
        for (Vtx *p = vbuf + vpos; p < out; p++) {
            x0 = fminf(x0, p->x); x1 = fmaxf(x1, p->x); y0 = fminf(y0, p->y); y1 = fmaxf(y1, p->y);
            z0 = fminf(z0, p->z); z1 = fmaxf(z1, p->z); u0 = fminf(u0, p->u); u1 = fmaxf(u1, p->u);
            v0 = fminf(v0, p->v); v1 = fmaxf(v1, p->v);
        }
        rt_log("draw vt=%06X prim=%d n=%d thr=%d clr=%d tex=%d(f%u %ux%u map%X) tf=%X bl=%d:%X za=%d:%X/%X at=%d:%X lit=%d "
               "x[%.1f,%.1f] y[%.1f,%.1f] z[%.3g,%.3g] u[%.3f,%.3f] v[%.3f,%.3f] col0=%02X%02X%02X%02X",
               (unsigned)S(GE_VTYPE), prim, n, L.through, clear, textured, (unsigned)(S(GE_TEXFORMAT) & 15),
               (unsigned)tw, (unsigned)th, (unsigned)S(GE_TEXMAPMODE), (unsigned)S(GE_TEXFUNC),
               (int)(S(GE_BLENDENABLE) & 1), (unsigned)S(GE_BLENDMODE), (int)(S(GE_ZTESTENABLE) & 1),
               (unsigned)S(GE_ZTEST), (unsigned)S(GE_ZMASK), (int)(S(GE_ATESTENABLE) & 1), (unsigned)S(GE_ATEST),
               lighting, x0, x1, y0, y1, z0, z1, u0, u1, v0, v1,
               vbuf[vpos].r, vbuf[vpos].g, vbuf[vpos].b, vbuf[vpos].a);
    }
    if (n > 0) C3D_DrawArrays(gp, 0, n);
    vpos += (uint32_t)n;
    g_prof_c3dcpu_us += ptime() - tc3;
    if (fx_active && fx_step >= 0) fx_c3d_us += ptime() - tc3;
}

/* ------------------------------------------------------------------ present */
static C3D_Tex fb_tex;
static int fb_tex_ready;
/* After a HOME-menu round trip, full-screen pictures (movies, still screens) tiled by the
 * transfer engine came out broken on hardware, while CPU-tiled game textures were fine
 * (not reproducible in Azahar). From the first resume on, these are tiled on the CPU too. */
static int fb_cpu_tile;   /* CPU tiling for full-screen pictures; was forced after HOME, which did not help (the breakage was junk 2D z) */

/* draw the 480x272 framebuffer at `fb` (guest VRAM) as a full-screen quad */
uint64_t g_prof_fb_us;
static void draw_fb_quad(uint32_t fb, uint32_t stride, uint32_t format) {
    uint64_t t0 = ptime();
    if (!stride) stride = 512;
    if (!guest_valid(fb, stride * 272 * (format == 3 ? 4 : 2))) return;
    if (!fb_tex_ready) { if (!C3D_TexInit(&fb_tex, 512, 512, GPU_RGBA8)) return; fb_tex_ready = 1; }
    /* convert rows into a linear buffer, then let the GPU's transfer engine tile it
     * into the texture (no per-pixel scatter on the CPU); CPU tiling if that fails */
    static uint32_t *lin;
    static int lin_tried;
    if (!lin && !lin_tried) { lin_tried = 1; lin = linearAlloc(512 * 272 * 4); if (lin) memset(lin, 0, 512 * 272 * 4); }
    const int use_gx = lin && g_gxtile && !fb_cpu_tile;
    const uint32_t lstride = use_gx ? 512 : 480;
    uint32_t *base = use_gx ? lin : tmp_rgba;
    for (uint32_t y = 0; y < 272; y++) {          /* row pointers: no per-pixel address lookups */
        uint32_t *o = base + y * lstride;
        if (format == 3) {
            const uint32_t *s = gptr(fb + y * stride * 4);   /* PSP 0xAABBGGRR -> PICA 0xRRGGBBFF */
            for (uint32_t x = 0; x < 480; x++) o[x] = __builtin_bswap32(s[x]) | 255;
        } else {
            const uint16_t *s = gptr(fb + y * stride * 2);
            for (uint32_t x = 0; x < 480; x++) o[x] = conv16(format, s[x]) | 255;
        }
    }
    if (use_gx) {
        GSPGPU_FlushDataCache(lin, 512 * 272 * 4);
        GSPGPU_InvalidateDataCache(fb_tex.data, 512 * 272 * 4);
        C3D_SyncDisplayTransfer(lin, GX_BUFFER_DIM(512, 272), (u32 *)fb_tex.data, GX_BUFFER_DIM(512, 272),
                                GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    } else tile_into(&fb_tex, 480, 272);
    C3D_TexSetFilter(&fb_tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexBind(0, &fb_tex);
    C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    set_matrix(1, 0);
    Vtx *o = vbuf + vpos;
    const float u1 = 480.0f / 512, v1 = 1.0f - 272.0f / 512;   /* v flipped, see gpu_draw */
    Vtx q[6] = { { 0, 0, 0, 0, 1, 255, 255, 255, 255 }, { 480, 0, 0, u1, 1, 255, 255, 255, 255 },
                 { 0, 272, 0, 0, v1, 255, 255, 255, 255 }, { 0, 272, 0, 0, v1, 255, 255, 255, 255 },
                 { 480, 0, 0, u1, 1, 255, 255, 255, 255 }, { 480, 272, 0, u1, v1, 255, 255, 255, 255 } };
    memcpy(o, q, sizeof q);
    std_attrs();
    C3D_BufInfo *bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, o, sizeof(Vtx), 3, 0x210);
    C3D_DrawArrays(GPU_TRIANGLES, 0, 6);
    vpos += 6;
    g_prof_fb_us += ptime() - t0;
}

/* CPU-only updates of the displayed buffer (movie frames decoded into VRAM):
 * presented on the next vblank, as the PSP display would show them */
static uint32_t pend_fb, pend_stride, pend_fmt;
static int pend;
void gpu_request_present(uint32_t fb, uint32_t stride, uint32_t format) {
    /* only buffers the game actually displays: a decode into a texture buffer
     * (drawn later by the GE, e.g. movies with blend effects) must not be shown raw */
    uint32_t off = fb & 0x1FFFFF;
    int shown = 0;
    for (int i = 0; i < n_display_fbs; i++) if (display_fbs[i] == off) shown = 1;
    if (!shown) return;
    pend_fb = fb; pend_stride = stride; pend_fmt = format; pend = 1;
}
/* End the frame with explicit cache flushes of everything the CPU wrote for the GPU.
 * citro3d's C3D_FrameEnd(0) flushes the whole linear heap with one GSP call, and nothing
 * else. After a HOME-menu round trip, hardware drew vertices from earlier scenes
 * (movies zoomed in, logos smeared, black triangles; the render target itself was wrong)
 * while textures, which are flushed per upload, stayed right: the whole-heap flush no
 * longer reached memory. So the used parts of both vertex buffers and of the command
 * buffer are flushed by range, the whole heap still is too (its result is logged after a
 * resume), and GSP flushes the last command list itself (GX_CMDLIST_FLUSH, which makes
 * citro3d skip its own whole-heap flush). Textures and pictures already flush their own
 * ranges. */
extern u32 *gpuCmdBuf, gpuCmdBufOffset;
extern u32 __ctru_linear_heap, __ctru_linear_heap_size;
static int flush_log;
static void frame_end(void) {
    if (fx_active) { float u = C3D_GetCmdBufUsage(); if (u > fx_cmdbuf_max) fx_cmdbuf_max = u; }
    if (vpos) GSPGPU_FlushDataCache(vbuf, vpos * sizeof(Vtx));
    if (rpos) GSPGPU_FlushDataCache(rbuf, rpos);
    if (gpuCmdBuf && gpuCmdBufOffset) GSPGPU_FlushDataCache(gpuCmdBuf, gpuCmdBufOffset * 4);
    Result r = GSPGPU_FlushDataCache((void *)__ctru_linear_heap, __ctru_linear_heap_size);
    if (flush_log || R_FAILED(r)) {
        static int fails;
        if (flush_log) flush_log--;
        if (!R_FAILED(r) || fails++ < 5)
            rt_log("gpu: frame %u: linear heap flush (%u KB) -> %08lX", (unsigned)frame_no,
                   (unsigned)(__ctru_linear_heap_size / 1024), (unsigned long)r);
    }
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
}
void gpu_end_frame(void) {
    if (frame_open) { frame_end(); frame_open = 0; }
}
/* HOME menu (main thread, guests frozen): close the frame in progress so citro3d's own
 * suspend hook, which stops and clears its GPU command queue, finds nothing half-built.
 * The next draw starts a fresh frame. */
/* PICA register snapshots around a HOME-menu round trip, read back through GSP
 * (GSPGPU_ReadHWRegs, PICA registers at 0x1EF01000 = GSP offset 0x401000, 0x80 bytes a
 * call). citro3d re-sends only the state it manages; anything else the HOME menu left in
 * the GPU stays. preg_pre: end of the last frame before HOME; preg_home: on restore,
 * before we draw. Config registers that differ get their pre-HOME value written back at
 * the start of the next frame (citro3d's own re-send follows and wins where it applies).
 * Ports, triggers and the command-buffer registers are never written. */
#define PREG_N 0x300
static u32 *preg_pre, *preg_home, *preg_now;
static int preg_ok;
static int preg_read(u32 *dst) {
    /* Only documented configuration ranges: reading the whole 0x000-0x2FF block (interrupt
     * registers, FIFO ports) froze a New 3DS on HOME. Everything else reads as 0 here. */
    static const uint16_t ranges[][2] = {
        { 0x040, 0x062 }, { 0x064, 0x06F }, { 0x080, 0x0AE }, { 0x0C0, 0x0E5 }, { 0x0F0, 0x0FF }, { 0x100, 0x10F },
        { 0x112, 0x122 }, { 0x200, 0x22D }, { 0x242, 0x244 }, { 0x24A, 0x25E }, { 0x280, 0x28E }, { 0x2B0, 0x2BE },
    };
    memset(dst, 0, PREG_N * 4);
    for (unsigned k = 0; k < sizeof ranges / sizeof ranges[0]; k++)
        for (unsigned r = ranges[k][0]; r <= ranges[k][1]; ) {
            unsigned n = ranges[k][1] + 1 - r; if (n > 32) n = 32;
            Result res = GSPGPU_ReadHWRegs(0x401000 + r * 4, dst + r, (u8)(n * 4));
            if (R_FAILED(res)) { rt_log("gpu: register read at %03X failed: %08lX", r, (unsigned long)res); return 0; }
            r += n;
        }
    return 1;
}
static int preg_writable(unsigned r) {
    if (r < 0x040) return 0;                              /* interrupts, finalize */
    if (r == 0x063 || r == 0x110 || r == 0x111) return 0; /* early-depth clear, framebuffer invalidate/flush */
    if (r >= 0x0AF && r <= 0x0B7) return 0;               /* procedural texture LUT port */
    if (r >= 0x0E6 && r <= 0x0EF) return 0;               /* fog LUT port */
    if (r == 0x123 || r == 0x124) return 0;               /* gas LUT port */
    if (r == 0x1C5 || (r >= 0x1C8 && r <= 0x1CF)) return 0; /* lighting LUT port */
    if (r == 0x22E || r == 0x22F || r == 0x231) return 0; /* draw triggers, vertex cache */
    if (r >= 0x232 && r <= 0x23D) return 0;               /* fixed attributes, command buffers */
    if (r == 0x245 || r == 0x246 || r == 0x25F) return 0; /* draw mode, primitive restart */
    if ((r >= 0x28F && r <= 0x2AF) || r >= 0x2BF) return 0; /* shader code/uniform ports */
    return 1;
}
static void preg_diff(const char *what, const u32 *a, const u32 *b) {
    int n = 0;
    for (unsigned r = 0; r < PREG_N; r++)
        if (a[r] != b[r]) {
            if (n++ < 160) rt_log("gpu: reg %03X %s: before HOME %08lX, now %08lX%s", r, what, (unsigned long)a[r], (unsigned long)b[r],
                                  preg_writable(r) ? "" : " (not restorable)");
        }
    rt_log("gpu: %d registers differ %s", n, what);
}
/* start of a frame, inside our command list */
static void preg_frame_start(void) {
    if (preg_fix) {
        int n = 0;
        for (unsigned r = 0; r < PREG_N; r++)
            if (preg_writable(r) && (g_pregall || preg_home[r] != preg_pre[r])) { GPUCMD_AddWrite(r, preg_pre[r]); n++; }
        rt_log("gpu: frame %u: wrote back %d pre-HOME registers", (unsigned)frame_no, n);
        preg_fix = 0;
    }
    if (preg_check_frame >= 0 && frame_no >= (uint32_t)preg_check_frame) {   /* previous frame finished: compare */
        preg_check_frame = -1;
        if (preg_read(preg_now)) preg_diff("after resume (end of last frame)", preg_pre, preg_now);
    }
}

void gpu_suspend(void) {
    rt_log("gpu: suspend at frame %u, frame %s (last frame drew %.1f ms on the GPU)", (unsigned)frame_no,
           frame_open ? "open: closing it" : "closed", (double)C3D_GetDrawingTime());
    ge_pause(1);                          /* the GE worker stops between lists */
    gpu_end_frame();
    preg_ok = 0;
    if (!g_pregs) return;   /* reading the PICA registers through GSP hung a New 3DS on HOME */
    if (!preg_pre) { preg_pre = malloc(PREG_N * 4); preg_home = malloc(PREG_N * 4); preg_now = malloc(PREG_N * 4); }
    preg_ok = 0;
    if (preg_pre && preg_home && preg_now) {
        extern void C3Di_RenderQueueWaitDone(void);
        C3Di_RenderQueueWaitDone();               /* the frame just closed has finished */
        preg_ok = preg_read(preg_pre);
    }
}
void gpu_resume(void) {
    if (preg_ok && preg_read(preg_home)) {
        preg_diff("after the HOME menu", preg_pre, preg_home);
        preg_fix = 1;
        preg_check_frame = (int)frame_no + 30;
    }
    resume_log = 3;
    fx_perm = FX_CLIP | FX_ZNUDGE;
    fx = fx_perm | FX_RESEND;
    fx_start = frame_no;
    fx_active = 1; fx_step = 0;
    fx_t0 = plat_time_us();
    fx_draw_us = fx_c3d_us = 0; fx_draws = 0; fx_frames = 0;
    fx_gpu_ms = fx_gpu_max = fx_cmdbuf_max = 0;
    /* forget what the runtime believes the GPU holds: every uniform, the attribute
     * layout, the bound buffer and the matrices are set again by the next draws */
    memset(ushadow_ok, 0, sizeof ushadow_ok);
    bshadow_ok = 0;
    attr_vt = 0xFFFFFFFFu; attrs_custom = 1;
    rb_base = 0xFFFFFFFFu;
    mtx_epoch++;
    rt_log("gpu: resumed at frame %u: state re-sent for 60 frames, clip plane off, 2D depth nudged", (unsigned)frame_no);
    flush_log = 3;
    ge_pause(0);
}
void gpu_shutdown(void) {
    ge_pause(1);
    gpu_end_frame();
    C3D_Fini();             /* waits for the GPU and drops citro3d's APT hook */
}

void gpu_vblank(void) {
    if (!pend || !ge_idle() || frame_open) return;   /* GPU frames present themselves */
    pend = 0;
    gpu_present(pend_fb, pend_stride, pend_fmt);
}

void gpu_present(uint32_t fb, uint32_t stride, uint32_t format) {
    uint32_t off = fb & 0x1FFFFF;
    int known = 0;
    for (int i = 0; i < n_display_fbs; i++) if (display_fbs[i] == off) known = 1;
    if (!known && n_display_fbs < 4) display_fbs[n_display_fbs++] = off;
    if (!frame_open) {                 /* no GE drawing this frame: show VRAM as written by the CPU */
        begin_frame();
        use_target(NULL);
        draw_fb_quad(fb, stride, format);
    }
    if (frame_open) {
        frame_end();
        frame_open = 0;
    }
    static uint32_t last_log;
    if (frame_no - last_log >= 120) {
        last_log = frame_no;
        int used = 0;
        for (int i = 0; i < NTEX; i++) used += texs[i].used;
        rt_log("gpu: frame %u, %u verts last frame, %d textures (%u KB), %u decodes, %llu skipped draws, range culling %u triangles (%u draws via CPU), %u camera pictures shown again, %u offscreen draws",
               (unsigned)frame_no, (unsigned)vpos, used, (unsigned)(tex_mem / 1024),
               (unsigned)tex_decodes, (unsigned long long)skipped_draws, (unsigned)g_range_culled, (unsigned)g_range_fallbacks, (unsigned)g_cpu_fb_reshown, (unsigned)g_rtt_draws);
        tex_decodes = 0; g_range_culled = 0; g_range_fallbacks = 0; g_cpu_fb_reshown = 0; g_rtt_draws = 0;
    }
}

void gpu_camera_started(void) {
    if (g_tracecam && g_trace_frame == 0xFFFFFFFFu) {
        g_trace_frame = frame_no + 2 + g_traceafter;
        rt_log("tracecam: camera started at frame %u, tracing frame %u", (unsigned)frame_no, (unsigned)g_trace_frame);
    }
}

/* scratch buffers are allocated lazily from the normal heap */
__attribute__((constructor)) static void gpu_scratch(void) {
    tmp_rgba = linearAlloc(1024 * 1024 * 4);  /* linear: the GPU transfer engine tiles from it */
    tmp_is_linear = tmp_rgba != NULL;
    if (!tmp_rgba) tmp_rgba = malloc(1024 * 1024 * 4);
    tmp_lin = malloc(1024 * 1024 * 4);
}
