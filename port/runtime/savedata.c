/* sceUtilitySavedata: real saves on the SD card.
 * Layout mirrors the PSP memory stick:  <data>/ms0/PSP/SAVEDATA/<gameName><saveName>/<fileName>
 * There is no on-screen save UI: list modes pick the first existing save
 * (load) or the first offered slot (save), which is what a single-slot game needs.
 *
 * SceUtilitySavedataParam offsets used (standard PSP SDK layout):
 *   0x1C base.result   0x30 mode   0x3C gameName[13]   0x4C saveName[20]
 *   0x60 saveNameList  0x64 fileName[13]   0x74 dataBuf   0x78 dataBufSize   0x7C dataSize
 *   0x80 sfoParam.title[128], 0x100 savedataTitle[128], 0x180 detail[1024]
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime.h"

#define ERR_LOAD_NO_DATA   0x80110307u
#define ERR_LOAD_BROKEN    0x80110306u
#define ERR_SAVE_NO_SPACE  0x80110383u
#define ERR_DELETE_NO_DATA 0x80110347u

static void save_dir(uint32_t p, const char *save, char *out, size_t n) {
    snprintf(out, n, "%s/ms0/PSP/SAVEDATA/%.13s%.20s", plat_data_root(), gstr(p + 0x3C), save);
}

static void mkdirs(const char *path) {
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *s = tmp + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(tmp, 0777); *s = '/'; }
    mkdir(tmp, 0777);
}

static int exists(uint32_t p, const char *save) {
    char dir[300], file[340];
    save_dir(p, save, dir, sizeof dir);
    snprintf(file, sizeof file, "%s/%.13s", dir, gstr(p + 0x64));
    struct stat st;
    return stat(file, &st) == 0;
}

/* choose a save name for list modes; returns pointer into guest memory or the fixed name */
static const char *pick(uint32_t p, int for_load) {
    const char *fixed = gstr(p + 0x4C);
    uint32_t list = mem_r32(p + 0x60);
    if (!list) return fixed;
    for (int i = 0; i < 64; i++) {
        const char *name = gstr(list + 20 * i);
        if (!name[0] && i > 0) break;
        if (!for_load || exists(p, name)) return name;
    }
    return for_load ? NULL : gstr(list);
}

static uint32_t do_load(uint32_t p, const char *save) {
    char dir[300], file[340];
    save_dir(p, save, dir, sizeof dir);
    snprintf(file, sizeof file, "%s/%.13s", dir, gstr(p + 0x64));
    FILE *f = fopen(file, "rb");
    if (!f) return ERR_LOAD_NO_DATA;
    uint32_t buf = mem_r32(p + 0x74), cap = mem_r32(p + 0x78);
    if (!guest_valid(buf, cap)) { fclose(f); return ERR_LOAD_BROKEN; }
    size_t n = fread(gptr(buf), 1, cap, f);
    fclose(f);
    mem_w32(p + 0x7C, (uint32_t)n);
    if (save != gstr(p + 0x4C)) {                     /* report which slot was loaded */
        char tmp[20] = { 0 };
        snprintf(tmp, sizeof tmp, "%s", save);
        memcpy(gptr(p + 0x4C), tmp, 20);
    }
    rt_log("savedata: loaded %s (%u bytes)", file, (unsigned)n);
    return 0;
}

static uint32_t do_save(uint32_t p, const char *save) {
    char dir[300], file[340];
    save_dir(p, save, dir, sizeof dir);
    mkdirs(dir);
    snprintf(file, sizeof file, "%s/%.13s", dir, gstr(p + 0x64));
    uint32_t buf = mem_r32(p + 0x74), size = mem_r32(p + 0x7C);
    if (!guest_valid(buf, size)) return ERR_SAVE_NO_SPACE;
    FILE *f = fopen(file, "wb");
    if (!f) return ERR_SAVE_NO_SPACE;
    fwrite(gptr(buf), 1, size, f);
    fclose(f);
    /* keep the human-readable titles next to the data (PARAM.SFO stand-in) */
    snprintf(file, sizeof file, "%s/TITLE.TXT", dir);
    f = fopen(file, "w");
    if (f) { fprintf(f, "%.128s\n%.128s\n%.1024s\n", gstr(p + 0x80), gstr(p + 0x100), gstr(p + 0x180)); fclose(f); }
    rt_log("savedata: saved %s/%.13s (%u bytes)", dir, gstr(p + 0x64), (unsigned)size);
    return 0;
}

static uint32_t do_delete(uint32_t p, const char *save) {
    char dir[300], file[600];
    save_dir(p, save, dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) return ERR_DELETE_NO_DATA;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(file, sizeof file, "%s/%s", dir, e->d_name);
        remove(file);
    }
    closedir(d);
    rmdir(dir);
    return 0;
}

uint32_t savedata_run(uint32_t p) {
    uint32_t mode = mem_r32(p + 0x30);
    const char *save;
    uint32_t r;
    switch (mode) {
    case 0: case 2:                                   /* AUTOLOAD, LOAD */
        r = do_load(p, gstr(p + 0x4C)); break;
    case 1: case 3:                                   /* AUTOSAVE, SAVE */
        r = do_save(p, gstr(p + 0x4C)); break;
    case 4:                                           /* LISTLOAD */
        save = pick(p, 1);
        r = save ? do_load(p, save) : ERR_LOAD_NO_DATA; break;
    case 5:                                           /* LISTSAVE */
        save = pick(p, 0);
        r = do_save(p, save ? save : gstr(p + 0x4C)); break;
    case 6: case 7: case 9: case 10:                  /* deletes */
        save = mode == 6 ? pick(p, 1) : gstr(p + 0x4C);
        r = save ? do_delete(p, save) : ERR_DELETE_NO_DATA; break;
    case 8: case 22:                                  /* SIZES / GETSIZE: plenty of space */
        r = 0; break;
    case 11: case 12:                                 /* LIST / FILES */
        r = exists(p, gstr(p + 0x4C)) ? 0 : ERR_LOAD_NO_DATA; break;
    case 15: case 16:                                 /* READSECURE / READDATA */
        r = do_load(p, gstr(p + 0x4C)); break;
    case 13: case 14: case 17: case 18:               /* MAKEDATA*, WRITE* */
        r = do_save(p, gstr(p + 0x4C)); break;
    default:
        rt_log("savedata: mode %u not handled", (unsigned)mode);
        r = 0;
    }
    rt_log("savedata: mode %u game '%.13s' save '%.20s' file '%.13s' -> %08X", (unsigned)mode,
           gstr(p + 0x3C), gstr(p + 0x4C), gstr(p + 0x64), (unsigned)r);
    return r;
}
