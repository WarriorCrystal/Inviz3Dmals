/* IoFileMgrForUser HLE.
 *   disc0:/ umd0:/ umd:/  -> read-only disc image: <asset root>/game.pak (sparse copy of
 *                            the UMD made by tools/make_pack.py; sectors it left out read
 *                            as zeros), or <data root>/Game.iso as a fallback (ISO9660)
 *   disc0:/sce_lbn0xL_size0xS -> raw sector range of the ISO
 *   ms0:/ fatms0:/       -> <data root>/ms0/... (saves)
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "runtime.h"

#define MAX_FD 64
enum { FD_FREE, FD_ISO, FD_HOST };

typedef struct { int kind; FILE *f; uint32_t lba; uint64_t size, pos; char path[160]; } Fd;
static Fd fds[MAX_FD];
static FILE *iso;
static uint32_t root_lba, root_size;
static char cwd[160] = "disc0:/PSP_GAME/USRDIR";

/* ------------------------------------------------------------------ ISO9660 */
/* game.pak: "IZPK", u32 version, u32 total sectors, u32 extent count,
 * then {u32 lba, u32 count, u64 file offset} sorted by lba, then sector data. */
typedef struct { uint32_t lba, count; uint64_t off; } Extent;
static Extent *ext;
static uint32_t n_ext;
static int warned_hole;

static int raw_read(uint64_t off, void *buf, uint32_t len) {
    if (fseeko(iso, (off_t)off, SEEK_SET)) return -1;
    return (int)fread(buf, 1, len, iso);
}

static int iso_read(uint64_t off, void *buf, uint32_t len) {
    if (!iso) return -1;
    if (!ext) return raw_read(off, buf, len);
    uint8_t *o = buf;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t lba = (uint32_t)(pos / 2048);
        uint32_t lo = 0, hi = n_ext;              /* last extent with e.lba <= lba */
        while (hi - lo > 1) { uint32_t m = (lo + hi) / 2; if (ext[m].lba <= lba) lo = m; else hi = m; }
        const Extent *e = n_ext && ext[lo].lba <= lba ? &ext[lo] : NULL;
        uint64_t run;
        if (e && lba < e->lba + e->count) {
            run = (uint64_t)(e->lba + e->count) * 2048 - pos;
            if (run > len - done) run = len - done;
            int n = raw_read(e->off + (pos - (uint64_t)e->lba * 2048), o + done, (uint32_t)run);
            if (n <= 0) break;
            done += (uint32_t)n;
            if ((uint64_t)n < run) break;
        } else {                                  /* hole: data the port never uses */
            uint32_t next = e == &ext[lo] && lo + 1 < n_ext ? ext[lo + 1].lba
                          : (n_ext && lba < ext[0].lba ? ext[0].lba : 0xFFFFFFFFu);
            run = (uint64_t)next * 2048 - pos;
            if (run > len - done) run = len - done;
            memset(o + done, 0, (size_t)run);
            done += (uint32_t)run;
            if (!warned_hole++) rt_log("io: read of left-out sectors at LBA %u (zeros)", (unsigned)lba);
        }
    }
    return (int)done;
}

static int name_eq(const uint8_t *rec_name, int rlen, const char *want, int wlen) {
    if (rlen >= 2 && rec_name[rlen - 2] == ';') rlen -= 2;
    if (rlen != wlen) return 0;
    for (int i = 0; i < rlen; i++)
        if (toupper(rec_name[i]) != toupper((unsigned char)want[i])) return 0;
    return 1;
}

/* find path components below the root; returns 0 and fills lba/size/isdir */
static int iso_lookup(const char *path, uint32_t *lba, uint32_t *size, int *isdir) {
    uint32_t dlba = root_lba, dsize = root_size;
    int dir = 1;
    while (*path == '/') path++;
    static uint8_t sec[2048];
    while (*path) {
        const char *end = strchr(path, '/');
        int len = end ? (int)(end - path) : (int)strlen(path);
        int found = 0;
        for (uint32_t off = 0; off < dsize && !found; off += 2048) {
            if (iso_read((uint64_t)(dlba) * 2048 + off, sec, 2048) != 2048) return -1;
            for (uint32_t p = 0; p < 2048 && sec[p]; p += sec[p]) {
                const uint8_t *r = sec + p;
                if (r[33] <= 1 && r[32] == 1) continue;           /* . and .. */
                if (name_eq(r + 33, r[32], path, len)) {
                    dlba = r[2] | r[3] << 8 | r[4] << 16 | (uint32_t)r[5] << 24;
                    dsize = r[10] | r[11] << 8 | r[12] << 16 | (uint32_t)r[13] << 24;
                    dir = (r[25] & 2) != 0;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) return -1;
        path += len;
        while (*path == '/') path++;
    }
    *lba = dlba; *size = dsize; *isdir = dir;
    return 0;
}

static int open_pak(const char *p) {
    iso = fopen(p, "rb");
    if (!iso) return 0;
    uint32_t h[4];
    if (fread(h, 4, 4, iso) != 4 || memcmp(h, "IZPK", 4) || h[1] != 1) {
        rt_log("io: %s is not a version 1 pack", p);
        fclose(iso); iso = NULL; return 0;
    }
    n_ext = h[3];
    ext = malloc(n_ext * sizeof *ext);
    if (fread(ext, sizeof *ext, n_ext, iso) != n_ext) { fclose(iso); iso = NULL; free(ext); ext = NULL; return 0; }
    rt_log("io: %s opened, %u extents, %u sectors", p, (unsigned)n_ext, (unsigned)h[2]);
    return 1;
}

void io_init(void) {
    char p[256];
    snprintf(p, sizeof p, "%s/game.pak", plat_asset_root());
    if (!open_pak(p)) {
        snprintf(p, sizeof p, "%s/Game.iso", plat_data_root());
        iso = fopen(p, "rb");
        if (!iso) { rt_log("io: no game.pak or Game.iso - disc reads will fail"); return; }
        rt_log("io: using %s", p);
    }
    uint8_t pvd[2048];
    iso_read(16 * 2048, pvd, 2048);
    if (memcmp(pvd + 1, "CD001", 5)) rt_log("io: %s is not ISO9660", p);
    const uint8_t *r = pvd + 156;
    root_lba = r[2] | r[3] << 8 | r[4] << 16 | (uint32_t)r[5] << 24;
    root_size = r[10] | r[11] << 8 | r[12] << 16 | (uint32_t)r[13] << 24;
    rt_log("io: disc root dir at LBA %u", (unsigned)root_lba);
    snprintf(p, sizeof p, "%s/ms0", plat_data_root());
    mkdir(p, 0777);
}

/* A whole disc file for host code (the bottom screen's artwork). Main thread, before the
 * guests start: it shares the image's file position with their reads. */
void *io_disc_file(const char *path, uint32_t *size) {
    uint32_t lba, sz;
    int dir;
    if (!iso || iso_lookup(path, &lba, &sz, &dir) || dir) return NULL;
    void *b = malloc(sz ? sz : 1);
    if (b && iso_read((uint64_t)lba * 2048, b, sz) != (int)sz) { free(b); return NULL; }
    *size = sz;
    return b;
}

/* ------------------------------------------------------------------ paths */
typedef enum { P_DISC, P_MS, P_BAD } PathKind;

/* split "dev:/rest" (or a relative path) -> kind + device-relative path */
static PathKind resolve(const char *in, char *out, size_t n) {
    char full[256];
    if (!strchr(in, ':')) snprintf(full, sizeof full, "%s/%s", cwd, in);
    else snprintf(full, sizeof full, "%s", in);
    char *colon = strchr(full, ':');
    *colon = 0;
    const char *dev = full, *rest = colon + 1;
    PathKind k = P_BAD;
    if (!strncmp(dev, "disc", 4) || !strncmp(dev, "umd", 3)) k = P_DISC;
    else if (!strncmp(dev, "ms", 2) || !strncmp(dev, "fatms", 5)) k = P_MS;
    snprintf(out, n, "%s", rest);
    return k;
}

static int fd_alloc(void) {
    for (int i = 3; i < MAX_FD; i++) if (fds[i].kind == FD_FREE) return i;
    return -1;
}

static Fd *fd_get(uint32_t fd) {
    return fd < MAX_FD && fds[fd].kind != FD_FREE ? &fds[fd] : NULL;
}

/* ------------------------------------------------------------------ HLE */
static void h_IoOpen(Ctx *c) {
    const char *path = gstr(A(0));
    uint32_t flags = A(1);
    char rel[200];
    PathKind k = resolve(path, rel, sizeof rel);
    int fd = fd_alloc();
    if (fd < 0) { RET(0x80010018u); return; }
    Fd *f = &fds[fd];
    memset(f, 0, sizeof *f);
    snprintf(f->path, sizeof f->path, "%s", path);
    if (k == P_DISC) {
        unsigned lbn, size;
        if (sscanf(rel, "/sce_lbn0x%x_size0x%x", &lbn, &size) == 2 ||
            sscanf(rel, "/sce_lbn%u_size%u", &lbn, &size) == 2) {
            f->kind = FD_ISO; f->lba = lbn; f->size = size;
        } else {
            uint32_t lba, size32; int dir;
            if (iso_lookup(rel, &lba, &size32, &dir) || dir) {
                rt_log("sceIoOpen %s: not found", path);
                RET(SCE_ERROR_ERRNO_ENOENT);
                return;
            }
            f->kind = FD_ISO; f->lba = lba; f->size = size32;
        }
    } else if (k == P_MS) {
        char host[300];
        const char *mode = (flags & 3) == 1 ? "rb" : (flags & 0x400) || ((flags & 0x200) && !(flags & 0x100)) ? "w+b" : "r+b";
        snprintf(host, sizeof host, "%s/ms0%s", plat_data_root(), rel);
        if ((flags & 0x200) && !strcmp(mode, "r+b")) { FILE *t = fopen(host, "ab"); if (t) fclose(t); }
        f->f = fopen(host, mode);
        if (!f->f) { rt_log("sceIoOpen %s: not found (memory stick)", path); RET(SCE_ERROR_ERRNO_ENOENT); return; }
        f->kind = FD_HOST;
        if (flags & 0x100) fseeko(f->f, 0, SEEK_END);
    } else {
        rt_log("sceIoOpen %s: unsupported device", path);
        RET(SCE_ERROR_ERRNO_ENOENT);
        return;
    }
    rt_log("sceIoOpen %s -> fd %d (size %llu)", path, fd, (unsigned long long)f->size);
    RET(fd);
}

static void h_IoClose(Ctx *c) {
    Fd *f = fd_get(A(0));
    if (!f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    if (f->f) fclose(f->f);
    f->kind = FD_FREE;
    RET(0);
}

static void h_IoRead(Ctx *c) {
    Fd *f = fd_get(A(0));
    uint32_t len = A(2);
    if (!f) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    if (!guest_valid(A(1), len)) { RET(0x80010016u); return; }
    if (f->kind == FD_ISO) {
        if (f->pos >= f->size) { RET(0); return; }
        if (f->pos + len > f->size) len = (uint32_t)(f->size - f->pos);
        int n = iso_read((uint64_t)f->lba * 2048 + f->pos, gptr(A(1)), len);
        if (n > 0) f->pos += (uint32_t)n;
        RET(n < 0 ? 0 : n);
    } else {
        RET(fread(gptr(A(1)), 1, len, f->f));
    }
}

static void h_IoWrite(Ctx *c) {
    uint32_t fd = A(0), len = A(2);
    if (fd == 1 || fd == 2) {
        char buf[256];
        uint32_t n = len < sizeof buf - 1 ? len : sizeof buf - 1;
        memcpy(buf, gptr(A(1)), n);
        buf[n] = 0;
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        rt_log("guest stdout: %s", buf);
        RET(len);
        return;
    }
    Fd *f = fd_get(fd);
    if (!f || f->kind != FD_HOST) { RET(SCE_ERROR_ERRNO_EBADF); return; }
    RET(fwrite(gptr(A(1)), 1, len, f->f));
}

static void h_IoLseek(Ctx *c) {
    Fd *f = fd_get(A(0));
    int64_t off = (int64_t)((uint64_t)A(2) | ((uint64_t)A(3) << 32));
    uint32_t whence = c->r[8];
    if (!f) { RET64((uint64_t)(int64_t)(int32_t)SCE_ERROR_ERRNO_EBADF); return; }
    if (f->kind == FD_ISO) {
        int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->pos : (int64_t)f->size;
        int64_t np = base + off;
        if (np < 0) np = 0;
        f->pos = (uint64_t)np;
        RET64(f->pos);
    } else {
        fseeko(f->f, (off_t)off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
        RET64((uint64_t)ftello(f->f));
    }
}

static void write_stat(uint32_t st, uint64_t size, int dir) {
    memset(gptr(st), 0, 0x58);
    mem_w32(st + 0, dir ? 0x11FF : 0x21FF);
    mem_w32(st + 4, dir ? 0x10 : 0x20);
    mem_w32(st + 8, (uint32_t)size);
    mem_w32(st + 12, (uint32_t)(size >> 32));
}

static void h_IoGetstat(Ctx *c) {
    char rel[200];
    PathKind k = resolve(gstr(A(0)), rel, sizeof rel);
    if (k == P_DISC) {
        uint32_t lba, size; int dir;
        if (iso_lookup(rel, &lba, &size, &dir)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
        write_stat(A(1), size, dir);
        mem_w32(A(1) + 0x50, lba);   /* private[0] = start sector, as the PSP reports */
        RET(0);
    } else if (k == P_MS) {
        char host[300];
        struct stat s;
        snprintf(host, sizeof host, "%s/ms0%s", plat_data_root(), rel);
        if (stat(host, &s)) { RET(SCE_ERROR_ERRNO_ENOENT); return; }
        write_stat(A(1), (uint64_t)s.st_size, S_ISDIR(s.st_mode));
        RET(0);
    } else RET(SCE_ERROR_ERRNO_ENOENT);
}

static void h_IoChdir(Ctx *c) {
    snprintf(cwd, sizeof cwd, "%s", gstr(A(0)));
    size_t n = strlen(cwd);
    while (n && cwd[n - 1] == '/') cwd[--n] = 0;
    RET(0);
}

static void h_IoRename(Ctx *c) {
    char a[200], b[200], ha[300], hb[300];
    if (resolve(gstr(A(0)), a, sizeof a) != P_MS || resolve(gstr(A(1)), b, sizeof b) != P_MS) {
        RET(SCE_ERROR_ERRNO_ENOENT); return;
    }
    snprintf(ha, sizeof ha, "%s/ms0%s", plat_data_root(), a);
    snprintf(hb, sizeof hb, "%s/ms0%s", plat_data_root(), b);
    RET(rename(ha, hb) ? SCE_ERROR_ERRNO_ENOENT : 0);
}

static void h_IoDevctl(Ctx *c) {
    const char *dev = gstr(A(0));
    uint32_t cmd = A(1), in = A(2), out = A(4), outlen = A(5);
    if (out && outlen && guest_valid(out, outlen)) memset(gptr(out), 0, outlen);
    if (!strncmp(dev, "mscmhc0", 7) || !strncmp(dev, "ms0", 3) || !strncmp(dev, "fatms0", 6)) {
        switch (cmd) {
        case 0x02025806: if (out) mem_w32(out, 1); break;      /* memory stick inserted */
        case 0x02025801: if (out) mem_w32(out, 4); break;      /* driver state: ready */
        case 0x02425818:                                      /* free space */
            if (in) {
                uint32_t p = mem_r32(in);
                mem_w32(p + 0, 0x40000); mem_w32(p + 4, 0x20000);
                mem_w32(p + 8, 0x20000); mem_w32(p + 12, 512); mem_w32(p + 16, 64);
            }
            break;
        case 0x02425823: if (out) mem_w32(out, 1); break;      /* fat: inserted */
        default: rt_log("sceIoDevctl %s cmd %08X (ignored)", dev, (unsigned)cmd);
        }
        RET(0);
        return;
    }
    rt_log("sceIoDevctl %s cmd %08X (ignored)", dev, (unsigned)cmd);
    RET(0);
}

const HleEntry hle_io[] = {
    { "sceIoOpen", h_IoOpen },
    { "sceIoClose", h_IoClose },
    { "sceIoRead", h_IoRead },
    { "sceIoWrite", h_IoWrite },
    { "sceIoLseek", h_IoLseek },
    { "sceIoGetstat", h_IoGetstat },
    { "sceIoChdir", h_IoChdir },
    { "sceIoRename", h_IoRename },
    { "sceIoDevctl", h_IoDevctl },
    { NULL, NULL }
};
