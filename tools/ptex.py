#!/usr/bin/env python3
"""Decode inviZimals PTEX textures.

Header (32 bytes, little-endian):
  char[4] "PTEX", u32 version(1), u32 width, u32 height,
  u32 format (PSP GE texel format: 3=RGBA8888, 4=CLUT4, 5=CLUT8),
  u32 swizzled (1 = PSP 16-byte x 8-row block swizzle), u32 0, u32 0
Then: palette (RGBA8888, 16 or 256 entries) for CLUT formats, then texels.

Usage:  ptex.py <in.ptex|dir> <out_dir>   -> writes PNGs
"""
import os, struct, sys, zlib

FMT_BPP = {3: 32, 4: 4, 5: 8}


def unswizzle(data, row_bytes, height):
    """Undo the PSP GE block swizzle (blocks of 16 bytes x 8 rows)."""
    bw = row_bytes // 16
    rows = (height + 7) // 8 * 8
    out = bytearray(row_bytes * rows)
    src = 0
    for by in range(rows // 8):
        for bx in range(bw):
            for r in range(8):
                dst = (by * 8 + r) * row_bytes + bx * 16
                out[dst:dst + 16] = data[src:src + 16]
                src += 16
    return bytes(out[:row_bytes * height])


def decode(buf):
    """Return (width, height, rgba_bytes)."""
    magic, ver, w, h, fmt, swz = struct.unpack_from('<4s5I', buf)
    if magic != b'PTEX':
        raise ValueError('not PTEX')
    bpp = FMT_BPP[fmt]
    pos = 32
    pal = None
    if fmt in (4, 5):
        n = 16 if fmt == 4 else 256
        pal = [buf[pos + i * 4: pos + i * 4 + 4] for i in range(n)]
        pos += n * 4
    row_bytes = w * bpp // 8
    texels = buf[pos:pos + row_bytes * h]
    if swz and row_bytes % 16 == 0:
        # swizzle works on whole 8-row blocks; pad a short final block
        need = row_bytes * ((h + 7) // 8 * 8)
        blk = buf[pos:pos + need]
        texels = unswizzle(blk + bytes(need - len(blk)), row_bytes, h)
    out = bytearray()
    if fmt == 3:
        out = bytearray(texels)
    elif fmt == 5:
        for b in texels:
            out += pal[b]
    elif fmt == 4:
        for b in texels:
            out += pal[b & 15]
            out += pal[b >> 4]
    return w, h, bytes(out)


def write_png(path, w, h, rgba):
    def chunk(t, d):
        c = t + d
        return struct.pack('>I', len(d)) + c + struct.pack('>I', zlib.crc32(c) & 0xffffffff)
    raw = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
    with open(path, 'wb') as f:
        f.write(png)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    files = []
    if os.path.isdir(src):
        for dp, _, fn in os.walk(src):
            files += [os.path.join(dp, f) for f in fn if f.endswith('.ptex')]
        base = src
    else:
        files, base = [src], os.path.dirname(src)
    ok = bad = 0
    for p in files:
        out = os.path.join(dst, os.path.relpath(p, base))[:-5] + '.png'
        os.makedirs(os.path.dirname(out), exist_ok=True)
        try:
            write_png(out, *decode(open(p, 'rb').read()))
            ok += 1
        except Exception as e:
            bad += 1
            print('fail', p, e)
    print(f'{ok} converted, {bad} failed')


if __name__ == '__main__':
    main()
