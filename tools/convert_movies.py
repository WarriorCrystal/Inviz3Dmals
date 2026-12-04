#!/usr/bin/env python3
"""Pre-convert the game's PSMF movies (.pmf, H.264 + 13 ATRAC3plus tracks) for the 3DS.

For each movie, key = FNV-1a 64 of its first 2048 bytes (the PSMF header the
game passes to sceMpegQueryStreamOffset), and we write into <out>:
  <key>.izmv       480x272 baseline JPEG frames at 15 fps (see port/runtime/mpeg.c)
  <key>_a00.wav    audio track 0 (English) as IMA ADPCM, stereo 44.1 kHz
  <key>_aNN.wav    other language tracks as IMA ADPCM, mono 22.05 kHz (smaller)

Usage: python -I tools/convert_movies.py <dir with .pmf> <out dir>
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pmf_demux  # noqa: E402

FPS = 15
SRC_FPS = 29.97


def fnv64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def run(args):
    r = subprocess.run(args, capture_output=True)
    if r.returncode:
        raise RuntimeError(r.stderr.decode(errors='replace')[-400:])
    return r.stdout


def convert(pmf, out):
    data = open(pmf, 'rb').read()
    key = f'{fnv64(data[:2048]):016x}'
    dst = os.path.join(out, key + '.izmv')
    tmp = tempfile.mkdtemp(prefix='izmv_')
    try:
        if not os.path.exists(dst):
            dur = float(run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration',
                             '-of', 'csv=p=0', pmf]).strip())
            run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-i', pmf, '-an',
                 '-vf', f'fps={FPS},scale=480:272', '-q:v', '6', '-pix_fmt', 'yuvj420p',
                 os.path.join(tmp, '%05d.jpg')])
            frames = sorted(f for f in os.listdir(tmp) if f.endswith('.jpg'))
            blobs = [open(os.path.join(tmp, f), 'rb').read() for f in frames]
            hdr_len = 32 + 4 * (len(blobs) + 1)
            offs, pos = [], hdr_len
            for b in blobs:
                offs.append(pos)
                pos += len(b)
            offs.append(pos)
            with open(dst + '.tmp', 'wb') as o:
                o.write(b'IZMV' + struct.pack('<7I', 1, 480, 272, FPS, 1, len(blobs), int(round(dur * SRC_FPS))))
                o.write(struct.pack(f'<{len(offs)}I', *offs))
                for b in blobs:
                    o.write(b)
            os.replace(dst + '.tmp', dst)
        _, audio = pmf_demux.demux(data)
        for ch, raw in sorted(audio.items()):
            wav = os.path.join(out, f'{key}_a{ch:02d}.wav')
            if os.path.exists(wav):
                continue
            frames, fs, chans, rate, b2b3 = pmf_demux.at3p_frames(raw)
            if not frames:
                continue
            at3 = os.path.join(tmp, f'a{ch:02d}.at3')
            open(at3, 'wb').write(pmf_demux.riff_at3p(frames, fs, chans, rate, b2b3))
            opts = [] if ch == 0 else ['-ac', '1', '-ar', '22050']
            run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-i', at3] + opts +
                ['-c:a', 'adpcm_ima_wav', wav + '.tmp.wav'])
            os.replace(wav + '.tmp.wav', wav)
        return f'{os.path.basename(pmf)} -> {key} ({len(audio)} audio tracks)'
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    src, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    for f in sorted(os.listdir(src)):
        if f.lower().endswith('.pmf'):
            try:
                print(convert(os.path.join(src, f), out), flush=True)
            except Exception as e:  # keep going; report at the end of the line
                print(f'{f}: FAILED {e}', flush=True)
    print('done', flush=True)


if __name__ == '__main__':
    main()
