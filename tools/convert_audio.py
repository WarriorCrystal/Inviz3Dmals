#!/usr/bin/env python3
"""Pre-convert every ATRAC3plus file of the game for the 3DS runtime.

ATRAC3plus is expensive to decode on the 3DS CPU, so each .at3 from the
extracted archive is decoded with ffmpeg and stored as IMA ADPCM WAV (cheap to
decode, ~4:1). The runtime finds the right file by hashing the RIFF data the
game passes to sceAtracSetDataAndGetID, so the name is that same hash:

    key  = FNV-1a 64 over the first min(RIFF total size, 4096) bytes
    file = <out>/<key as 16 hex digits>.wav

Usage: python -I tools/convert_audio.py <extracted mpak dir> <out dir> [jobs]
Already-converted files are skipped, so the tool can be re-run.
"""
import os
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


def fnv64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def key_for(data):
    if data[:4] != b'RIFF' or len(data) < 12:
        return None
    total = struct.unpack_from('<I', data, 4)[0] + 8
    return fnv64(data[:min(total, 4096, len(data))])


def convert(job):
    src, dst = job
    if os.path.exists(dst):
        return 'skip'
    tmp = dst + '.tmp.wav'
    r = subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-i', src,
                        '-c:a', 'adpcm_ima_wav', tmp], capture_output=True)
    if r.returncode != 0 or not os.path.exists(tmp):
        return 'fail ' + src + ' ' + r.stderr.decode(errors='replace')[:200]
    os.replace(tmp, dst)
    return 'ok'


def main():
    src, out = sys.argv[1], sys.argv[2]
    jobs_n = int(sys.argv[3]) if len(sys.argv) > 3 else 8
    os.makedirs(out, exist_ok=True)
    jobs, seen = [], set()
    for dp, _, fn in os.walk(src):
        for f in fn:
            if not f.endswith('.at3'):
                continue
            p = os.path.join(dp, f)
            with open(p, 'rb') as fh:
                head = fh.read(4096)
            k = key_for(head)
            if k is None or k in seen:
                continue
            seen.add(k)
            jobs.append((p, os.path.join(out, f'{k:016x}.wav')))
    print(f'{len(jobs)} unique ATRAC files to convert', flush=True)
    counts = {}
    with ThreadPoolExecutor(jobs_n) as ex:
        for i, res in enumerate(ex.map(convert, jobs)):
            tag = res.split()[0]
            counts[tag] = counts.get(tag, 0) + 1
            if tag == 'fail':
                print(res, flush=True)
            if (i + 1) % 500 == 0:
                print(f'{i + 1}/{len(jobs)} {counts}', flush=True)
    print('done', counts, flush=True)


if __name__ == '__main__':
    main()
