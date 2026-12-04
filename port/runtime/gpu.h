/* GE (PSP GPU) state shared between the command processor (ge.c) and the
 * renderer backend (gpu_3ds.c). Command numbers follow the PSP GE register map. */
#pragma once
#include <stdint.h>

typedef struct GeState {
    uint32_t cmd[256];            /* last data written to every command register */
    float world[12], view[12], proj[16], tgen[12];
    float bone[96];               /* 8 bone matrices, 4x3 each */
    float morph[8];
    uint32_t vaddr, iaddr;
    uint8_t clut[1024];           /* palette copied at LOADCLUT time */
    uint32_t clut_bytes;
    uint32_t clut_version;        /* content hash of the loaded palette (texture cache key) */
} GeState;

extern GeState g_ge;

/* command numbers used outside ge.c */
enum {
    GE_VTYPE = 0x12, GE_LIGHTING = 0x17, GE_DEPTHCLAMP = 0x1C, GE_CULLENABLE = 0x1D, GE_TEXENABLE = 0x1E,
    GE_FOGENABLE = 0x1F, GE_BLENDENABLE = 0x21, GE_ATESTENABLE = 0x22, GE_ZTESTENABLE = 0x23,
    GE_UOFF = 0x4A, GE_VOFF = 0x4B, GE_USCALE = 0x48, GE_VSCALE = 0x49,
    GE_VPXS = 0x42, GE_VPYS = 0x43, GE_VPZS = 0x44, GE_VPXC = 0x45, GE_VPYC = 0x46, GE_VPZC = 0x47,
    GE_OFFSETX = 0x4C, GE_OFFSETY = 0x4D, GE_SHADE = 0x50, GE_MATUPDATE = 0x53,
    GE_MATEMISSIVE = 0x54, GE_MATAMBIENT = 0x55, GE_MATDIFFUSE = 0x56, GE_MATSPECULAR = 0x57,
    GE_MATALPHA = 0x58, GE_AMBIENTCOLOR = 0x5C, GE_AMBIENTALPHA = 0x5D,
    GE_LIGHTTYPE0 = 0x5F, GE_LXP0 = 0x63, GE_LDX0 = 0x6F, GE_LKA0 = 0x7B,
    GE_LAC0 = 0x8F, GE_LDC0 = 0x90, GE_LSC0 = 0x91, GE_LIGHTENABLE0 = 0x18,
    GE_CULL = 0x9B, GE_FBPTR = 0x9C, GE_FBWIDTH = 0x9D, GE_ZBPTR = 0x9E,
    GE_TEXADDR0 = 0xA0, GE_TEXBUFWIDTH0 = 0xA8, GE_CLUTADDR = 0xB0, GE_CLUTADDRUPPER = 0xB1,
    GE_TEXSIZE0 = 0xB8, GE_TEXMAPMODE = 0xC0, GE_TEXMODE = 0xC2, GE_TEXFORMAT = 0xC3,
    GE_CLUTFORMAT = 0xC5, GE_TEXFILTER = 0xC6, GE_TEXWRAP = 0xC7, GE_TEXFUNC = 0xC9,
    GE_TEXENVCOLOR = 0xCA, GE_FBPIXFORMAT = 0xD2, GE_CLEARMODE = 0xD3,
    GE_SCISSOR1 = 0xD4, GE_SCISSOR2 = 0xD5, GE_ATEST = 0xDB, GE_ZTEST = 0xDE,
    GE_BLENDMODE = 0xDF, GE_BLENDFIXA = 0xE0, GE_BLENDFIXB = 0xE1, GE_ZMASK = 0xE7, GE_MASKRGB = 0xE8, GE_MASKALPHA = 0xE9,
};

/* backend (gpu_3ds.c) */
void gpu_init(void);
void gpu_draw(int prim, int count);           /* uses/advances g_ge.vaddr / iaddr */
void gpu_present(uint32_t fb_addr, uint32_t stride, uint32_t format);
uint32_t gpu_vertex_size(uint32_t vtype);
void gpu_mark_cpu_write(uint32_t fb_addr);      /* CPU wrote a framebuffer (e.g. camera image) */
void gpu_request_present(uint32_t fb, uint32_t stride, uint32_t format);  /* show fb at next vblank */
void gpu_camera_started(void);                  /* debug: "tracecam" trace trigger */
void gpu_vblank(void);                          /* kernel: called once per vblank (guest thread, lock held) */
void gpu_suspend(void);                         /* HOME menu: close the open frame (guests frozen) */
void gpu_resume(void);
void gpu_shutdown(void);                        /* exit: finish GPU work, release citro3d */
void gpu_end_frame(void);                       /* close an open citro3d frame (before system applets) */
