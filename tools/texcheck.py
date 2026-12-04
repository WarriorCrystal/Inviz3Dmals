#!/usr/bin/env python3
"""Verify every texture the 3DS runtime decoded against the game's own files.

The runtime (debug.txt: "texcheck 1") writes <data>/texcheck/NNNN.bin for each
texture it decodes: raw guest bytes, palette, GE parameters and its decoded RGBA.
This tool finds the PTEX file in the extracted archive whose texel bytes match,
decodes it independently with tools/ptex.py, and compares pixel by pixel.

Usage: python -I tools/texcheck.py <texcheck dir> <extracted mpak dir> <report dir>
Writes <report dir>/report.txt and side-by-side PNGs (reference | runtime) for
every mismatch and for textures not found in the archive (runtime-generated).
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ptex  # noqa: E402

BITS = {0: 16, 1: 16, 2: 16, 3: 32, 4: 4, 5: 8, 6: 16, 7: 32}
KEY = 256   # bytes of texel data used as the lookup key


def lookup_key(tex):
    """hash of the first 256-byte window with real content (blank or flat
    windows would make unrelated textures collide); None if there is none"""
    for off in range(0, min(len(tex), 64 * 1024) - KEY + 1, KEY):
        win = tex[off:off + KEY]
        if len(set(win)) >= 8:
            return (off, hashlib.sha1(win).digest())
    return None


def index_ptex(root):
    idx = {}
    for dp, _, fn in os.walk(root):
        for f in fn:
            if not f.endswith('.ptex'):
                continue
            p = os.path.join(dp, f)
            d = open(p, 'rb').read()
            if len(d) < 32 or d[:4] != b'PTEX':
                continue
            fmt = struct.unpack_from('<I', d, 16)[0]
            off = 32 + (64 if fmt == 4 else 1024 if fmt == 5 else 0)
            k = lookup_key(d[off:])
            if k:
                idx.setdefault(k, []).append((p, d))
    return idx


def runtime_rgba(dec, w, h):
    """runtime stores PICA words r<<24|g<<16|b<<8|a little-endian -> bytes a,b,g,r"""
    out = bytearray(w * h * 4)
    out[0::4] = dec[3::4]
    out[1::4] = dec[2::4]
    out[2::4] = dec[1::4]
    out[3::4] = dec[0::4]
    return bytes(out)


def side_by_side(path, w, h, a, b):
    """a, b: RGBA bytes of w x h; writes them next to each other (alpha shown as-is)"""
    rows = []
    for y in range(h):
        rows.append(a[y * w * 4:(y + 1) * w * 4] + b[y * w * 4:(y + 1) * w * 4])
    ptex.write_png(path, w * 2, h, b''.join(rows))


def main():
    src, mpak, out = sys.argv[1], sys.argv[2], sys.argv[3]
    os.makedirs(out, exist_ok=True)
    idx = index_ptex(mpak)
    lines, bad, unknown, ok = [], 0, 0, 0
    for name in sorted(os.listdir(src)):
        rec = open(os.path.join(src, name), 'rb').read()
        if rec[:4] != b'TXCK':
            continue
        addr, fmt, w, h, bufw, swz, clutfmt, rawlen = struct.unpack_from('<8I', rec, 4)
        raw = rec[36:36 + rawlen]
        pal = rec[36 + rawlen:36 + rawlen + 1024]
        dec = runtime_rgba(rec[36 + rawlen + 1024:], w, h)
        tag = f'{name} addr={addr:08X} fmt={fmt} {w}x{h} bufw={bufw} swz={swz} clut={clutfmt:06X}'
        k = lookup_key(raw)
        cands = idx.get(k, []) if k else []
        if not cands:
            unknown += 1
            lines.append(f'UNKNOWN  {tag}  (not a PTEX file: runtime-generated or partial)')
            ptex.write_png(os.path.join(out, f'unknown_{name[:-4]}.png'), w, h, dec)
            continue
        best = None
        for cand in cands:          # several files can share their first bytes (fonts per language)
            res = compare(cand, raw, pal, dec, w, h, clutfmt)
            if best is None or res[0] < best[0]:
                best = res
            if res[0] == 0:
                break
        diff, first, notes, rel, cw, ch, crop_ref, crop_dec, ptw, pfmt = best
        rel = os.path.relpath(rel, mpak)
        if bufw != ptw:
            notes.append(f'bufw {bufw} != PTEX width {ptw}')
        if pfmt != fmt:
            notes.append(f'format {fmt} != PTEX format {pfmt}')
        if diff == 0:
            ok += 1
            lines.append(f'OK       {tag}  = {rel}' + (f'  [{"; ".join(notes)}]' if notes else ''))
        else:
            bad += 1
            lines.append(f'MISMATCH {tag}  vs {rel}: {diff} of {cw * ch} pixels differ, first at {first}'
                         + (f'  [{"; ".join(notes)}]' if notes else ''))
            side_by_side(os.path.join(out, f'mismatch_{name[:-4]}.png'), cw, ch, crop_ref, crop_dec)
    summary = f'{ok} OK, {bad} MISMATCH, {unknown} UNKNOWN (of {ok + bad + unknown} runtime textures)'
    with open(os.path.join(out, 'report.txt'), 'w') as f:
        f.write(summary + '\n' + '\n'.join(lines) + '\n')
    print(summary)
    for l in lines:
        if not l.startswith('OK'):
            print(l)


def compare(cand, raw, pal, dec, w, h, clutfmt):
    """-> (diff, first, notes, path, cw, ch, crop_ref, crop_dec, ptex_width, ptex_format)"""
    path, d = cand
    if True:
        ptw, pfmt = struct.unpack_from('<I', d, 8)[0], struct.unpack_from('<I', d, 16)[0]
        notes = []
        if pfmt in (4, 5):
            # the game may load its own palette: decode the file's texels with the
            # palette the runtime actually used (CLUT format 3 = RGBA8888, start 0)
            n = 16 if pfmt == 4 else 256
            if (clutfmt & 3) == 3 and ((clutfmt >> 16) & 31) == 0 and pal[:n * 4] != d[32:32 + n * 4]:
                d = d[:32] + pal[:n * 4] + d[32 + n * 4:]
                notes.append('game palette')
        rw, rh, ref = ptex.decode(d)
        # pixels the file really stores (a partial last 8-row block holds fewer rows;
        # beyond that the runtime reads real memory, exactly like the PSP)
        stored = len(d) - 32 - (64 if pfmt == 4 else 1024 if pfmt == 5 else 0)
        row_bytes = ptw * BITS[pfmt] // 8
        full_rows = (stored // (row_bytes * 8)) * 8 if struct.unpack_from('<I', d, 20)[0] else stored // row_bytes
        # compare the overlapping region (GE size is a power of two, PTEX may be 480x272)
        cw, ch = min(w, rw), min(h, rh, max(full_rows, 1))
        diff = 0
        first = None
        for y in range(ch):
            a = ref[y * rw * 4:(y * rw + cw) * 4]
            b = dec[y * w * 4:(y * w + cw) * 4]
            if a != b:
                for x in range(cw):
                    if a[x * 4:x * 4 + 4] != b[x * 4:x * 4 + 4]:
                        diff += 1
                        if first is None:
                            first = (x, y, a[x * 4:x * 4 + 4].hex(), b[x * 4:x * 4 + 4].hex())
        crop_ref = b''.join(ref[y * rw * 4:(y * rw + cw) * 4] for y in range(ch))
        crop_dec = b''.join(dec[y * w * 4:(y * w + cw) * 4] for y in range(ch))
        return diff, first, notes, path, cw, ch, crop_ref, crop_dec, ptw, pfmt


if __name__ == '__main__':
    main()
