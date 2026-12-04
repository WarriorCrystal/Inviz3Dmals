#!/usr/bin/env python3
"""Build the port's game data from the user's own Game.iso, so the 3DS build no
longer needs the ISO.

Output directory (becomes romfs:/ of the .cia, or sdmc:/3ds/invizimals/ for a .3dsx):
  game.pak    sparse copy of the UMD (read by port/runtime/io.c)
  audio/      ATRAC3plus files converted to IMA ADPCM   (tools/convert_audio.py)
  movies/     PMF movies converted to MJPEG + IMA tracks (tools/convert_movies.py)

game.pak keeps the disc's ISO9660 layout and sector numbers (the game also reads by
raw sector), but leaves out data the port never reads, which then reads as zeros:
  - movie streams (*.pmf after the PSMF header): played from movies/
  - ATRAC3plus bodies inside data.mpak (after the first 4096 bytes, which the
    runtime hashes to find audio/<hash>.wav): played from audio/ (stored as audio/<first 2 hex>/<hash>.wav)
  - PSP-only files: SYSDIR (boot code, recompiled into the .3dsx) and the
    firmware update
Something is only left out when its converted replacement exists in the given
folders, so a partial conversion still gives a working pack.

Format: "IZPK", u32 version (1), u32 total sectors, u32 extent count,
        extent[count] = {u32 lba, u32 sector count, u64 offset in file},
        then the kept sectors.

Usage: python -I tools/make_pack.py Game.iso <out dir> --audio <dir> --movies <dir> [--copy]
audio/ and movies/ are hard-linked into <out dir> when possible (--copy forces copies).
"""
import argparse
import mmap
import os
import shutil
import struct
import sys
import zlib

SECTOR = 2048
PMF_KEEP = 16 * SECTOR      # PSMF header + a little; the runtime hashes the first 2048 bytes
AT3_KEEP = 4096             # the runtime hashes min(RIFF size, 4096) bytes


def fnv64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def at3_key(data):
    total = struct.unpack_from('<I', data, 4)[0] + 8
    return fnv64(data[:min(total, AT3_KEEP, len(data))])


def iso_files(iso):
    """Yield (path, lba, size, is_dir) for every entry of an ISO9660 image."""
    pvd = iso[16 * SECTOR:17 * SECTOR]
    assert pvd[1:6] == b'CD001', 'not an ISO9660 image'
    root = pvd[156:190]
    todo = [('', struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0])]
    while todo:
        base, lba, size = todo.pop()
        for off in range(0, size, SECTOR):
            sec = iso[(lba * SECTOR) + off:(lba * SECTOR) + off + SECTOR]
            p = 0
            while p < SECTOR and sec[p]:
                r = sec[p:p + sec[p]]
                p += sec[p]
                nl = r[32]
                name = r[33:33 + nl]
                if nl == 1 and name in (b'\0', b'\1'):
                    continue
                name = name.decode('latin-1').split(';')[0]
                elba, esize = struct.unpack_from('<I', r, 2)[0], struct.unpack_from('<I', r, 10)[0]
                path = base + '/' + name
                isdir = bool(r[25] & 2)
                yield path, elba, esize, isdir
                if isdir:
                    todo.append((path, elba, esize))


def fpak_at3(iso, base, size, out):
    """Collect (absolute offset, size, data head) of every uncompressed RIFF inside an
    FPAK at iso[base:base+size], descending into uncompressed nested FPAKs."""
    if iso[base:base + 4] != b'FPAK':
        return
    count = struct.unpack_from('<I', iso, base + 12)[0]
    for i in range(count):
        e = base + 0x10 + 48 * i
        off, esize = struct.unpack_from('<II', iso, e + 36)
        a = base + off
        magic = iso[a:a + 4]
        if magic == b'RIFF':
            out.append((a, esize, iso[a:a + min(esize, AT3_KEEP)]))
        elif magic == b'FPAK':
            fpak_at3(iso, a, esize, out)
        # zlib-compressed entries stay whole: their bytes are not ATRAC data as stored


def link_tree(src, dst, copy, shard=False):
    """shard: put each file in a subfolder named after its first two characters
    (audio: 5000+ files in one FAT directory make every open slow on the 3DS)"""
    os.makedirs(dst, exist_ok=True)
    n = 0
    for f in os.listdir(src):
        s, d = os.path.join(src, f), os.path.join(dst, f[:2], f) if shard else os.path.join(dst, f)
        if shard:
            os.makedirs(os.path.dirname(d), exist_ok=True)
        if not os.path.isfile(s) or f.endswith('.tmp.wav'):
            continue
        if os.path.exists(d):
            if os.path.getsize(d) == os.path.getsize(s):
                continue
            os.remove(d)
        if copy:
            shutil.copyfile(s, d)
        else:
            try:
                os.link(s, d)
            except OSError:
                shutil.copyfile(s, d)
        n += 1
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('iso')
    ap.add_argument('out')
    ap.add_argument('--audio', required=True)
    ap.add_argument('--movies', required=True)
    ap.add_argument('--copy', action='store_true')
    a = ap.parse_args()

    f = open(a.iso, 'rb')
    iso = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    total = len(iso) // SECTOR
    audio = set(x[:16] for x in os.listdir(a.audio) if x.endswith('.wav'))
    movies = set(x[:16] for x in os.listdir(a.movies) if x.endswith('.izmv'))

    holes = []          # byte ranges [start, end) to leave out
    stats = {'pmf': [0, 0, 0], 'at3': [0, 0, 0], 'sys': [0, 0, 0]}   # dropped, missing, bytes

    for path, lba, size, isdir in iso_files(iso):
        if isdir:
            continue
        up = path.upper()
        start = lba * SECTOR
        if up.endswith('.PMF') and up.startswith('/PSP_GAME/USRDIR/'):
            key = f'{fnv64(iso[start:start + 2048]):016x}'
            if key in movies:
                holes.append((start + PMF_KEEP, start + size))
                stats['pmf'][0] += 1; stats['pmf'][2] += max(0, size - PMF_KEEP)
            else:
                stats['pmf'][1] += 1
                print('  movie not converted, kept whole:', path)
        elif up.startswith('/PSP_GAME/SYSDIR/'):
            holes.append((start, start + size))
            stats['sys'][0] += 1; stats['sys'][2] += size
        elif up.endswith('.MPAK'):
            found = []
            fpak_at3(iso, start, size, found)
            for off, esize, head in found:
                if f'{at3_key(head):016x}' in audio:
                    holes.append((off + AT3_KEEP, off + esize))
                    stats['at3'][0] += 1; stats['at3'][2] += max(0, esize - AT3_KEEP)
                else:
                    stats['at3'][1] += 1
    for k, (d, m, b) in stats.items():
        print(f'{k}: {d} left out ({b / 1e6:.1f} MB), {m} kept because no conversion was found')

    # sector map: a sector is dropped only if a hole covers all of it
    keep = bytearray(b'\1') * total
    for s, e in holes:
        s = (s + SECTOR - 1) // SECTOR
        e = e // SECTOR
        if e > s:
            keep[s:e] = bytes(e - s)
    extents, i = [], 0
    while i < total:
        if keep[i]:
            j = keep.find(b'\0', i)
            j = total if j < 0 else j
            extents.append([i, j - i, 0])
            i = j
        else:
            j = keep.find(b'\1', i)
            i = total if j < 0 else j

    os.makedirs(a.out, exist_ok=True)
    data_off = 16 + 16 * len(extents)
    data_off = (data_off + SECTOR - 1) // SECTOR * SECTOR
    pos = data_off
    for e in extents:
        e[2] = pos
        pos += e[1] * SECTOR
    tmp = os.path.join(a.out, 'game.pak.tmp')
    with open(tmp, 'wb') as o:
        o.write(b'IZPK' + struct.pack('<III', 1, total, len(extents)))
        for lba, cnt, off in extents:
            o.write(struct.pack('<IIQ', lba, cnt, off))
        o.write(bytes(data_off - o.tell()))
        for lba, cnt, off in extents:
            for s in range(lba, lba + cnt, 8192):
                n = min(8192, lba + cnt - s)
                o.write(iso[s * SECTOR:(s + n) * SECTOR])
    os.replace(tmp, os.path.join(a.out, 'game.pak'))
    kept = sum(e[1] for e in extents)
    print(f'game.pak: {len(extents)} extents, {kept} of {total} sectors kept, {pos / 1e6:.1f} MB '
          f'(ISO {len(iso) / 1e6:.1f} MB)')

    na = link_tree(a.audio, os.path.join(a.out, 'audio'), a.copy, shard=True)
    nm = link_tree(a.movies, os.path.join(a.out, 'movies'), a.copy)
    print(f'audio/: {len(audio)} files ({na} new), movies/: {len(os.listdir(a.movies))} files ({nm} new)')


if __name__ == '__main__':
    sys.exit(main())
