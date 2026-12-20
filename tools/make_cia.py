#!/usr/bin/env python3
"""Package the port as an installable .cia that carries all game data (no ISO needed).

  python -I tools/make_cia.py [--iso Game.iso] [--romfs work/romfs] [--out port/invizimals.cia]
  python -I tools/make_cia.py --lite      -> port/invizimals_lite.cia (a few MB)

--lite makes a code-only .cia with the same title: it reads the game data from
sdmc:/3ds/invizimals/ (game.pak, audio/, movies/ copied there once), so a new
build installs in seconds instead of copying 2.4 GB each time.

Needs: port/invizimals.elf (make), the romfs folder from tools/make_pack.py,
ffmpeg, and makerom + bannertool (on PATH). The home-menu icon and
banner come from work/cia_art (icon_filled.png, banner_logo_cut.png: made from your own
pictures by tools/prepare_cia_art.py) when present, else from the
game's own ICON0; the banner jingle from its SND0.
"""
import argparse
import mmap
import os
import struct
import subprocess
import sys
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from make_pack import iso_files  # noqa: E402



def tool(name):
    """makerom / bannertool: on PATH, next to this script, or in C:/devkitPro/tools/extra."""
    import shutil
    for cand in (shutil.which(name), os.path.join(HERE, name + '.exe'), os.path.join(HERE, name),
                 f'C:/devkitPro/tools/extra/{name}.exe'):
        if cand and os.path.isfile(cand):
            return cand
    sys.exit(f'{name} not found: put it on PATH or next to tools/make_cia.py (see the README)')


def run(*cmd):
    print('>', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iso', default=os.path.join(ROOT, 'Game.iso'))
    ap.add_argument('--romfs', default=os.path.join(ROOT, 'work', 'romfs'))
    ap.add_argument('--out', default=None)
    ap.add_argument('--lite', action='store_true', help='code only; game data from the SD card')
    a = ap.parse_args()
    if a.out is None:
        a.out = os.path.join(ROOT, 'port', 'invizimals_lite.cia' if a.lite else 'invizimals.cia')
    if a.lite:
        a.romfs = os.path.join(ROOT, 'work', 'romfs_lite')
        os.makedirs(a.romfs, exist_ok=True)
        open(os.path.join(a.romfs, 'lite.txt'), 'w').write(
            'Code-only build: game data is read from sdmc:/3ds/invizimals/ (game.pak, audio/, movies/).' + chr(10))

    meta = os.path.join(ROOT, 'work', 'cia_meta')
    os.makedirs(meta, exist_ok=True)
    if not a.lite and not os.path.exists(os.path.join(a.romfs, 'game.pak')):
        sys.exit(f'{a.romfs}/game.pak missing: run tools/make_pack.py first')

    # --- ICON0.PNG and the SND0 jingle from the user's ISO
    f = open(a.iso, 'rb')
    iso = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    files = {p.upper(): (lba, size) for p, lba, size, d in iso_files(iso) if not d}
    lba, size = files['/PSP_GAME/ICON0.PNG']
    open(os.path.join(meta, 'icon0.png'), 'wb').write(iso[lba * 2048:lba * 2048 + size])
    lba, size = files['/PSP_GAME/USRDIR/DATA.MPAK']
    base = lba * 2048
    count = struct.unpack_from('<I', iso, base + 12)[0]
    for i in range(count):
        e = base + 0x10 + 48 * i
        if iso[e:e + 32].split(b'\0')[0] == b'SND0':
            off, esize = struct.unpack_from('<II', iso, e + 36)
            open(os.path.join(meta, 'snd0.at3'), 'wb').write(iso[base + off:base + off + esize])

    ff = ['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y']
    art = os.path.join(ROOT, 'work', 'cia_art')
    if os.path.exists(f'{art}/banner_logo_cut.png'):
        # custom banner logo (transparent background, see tools/prepare_cia_art.py), fitted into 256x128
        run(*ff, '-i', f'{art}/banner_logo_cut.png', '-vf', 'format=rgba,scale=256:128:force_original_aspect_ratio='
            'decrease:flags=lanczos,pad=256:128:(ow-iw)/2:(oh-ih)/2:color=black@0', '-pix_fmt', 'rgba', f'{meta}/banner.png')
    else:   # the 144x80 ICON0 logo picture filling 256x128
        run(*ff, '-i', f'{meta}/icon0.png', '-vf', 'scale=256:142:flags=lanczos,crop=256:128', f'{meta}/banner.png')
    if os.path.exists(f'{art}/icon_filled.png'):
        # custom icon (tools/prepare_cia_art.py: rounded corners filled with the nearby colours),
        # its glossy rim cropped off, down to 48x48
        run(*ff, '-i', f'{art}/icon_filled.png', '-vf', 'crop=iw*14/15:ih*14/15,scale=48:48:flags=lanczos',
            '-frames:v', '1', f'{meta}/icon.png')
    else:   # the "Z" badge from ICON0's centre
        run(*ff, '-i', f'{meta}/icon0.png', '-vf', 'crop=56:56:34:9,scale=48:48:flags=lanczos', f'{meta}/icon.png')
    # The HOME Menu only plays banner sounds of up to 3 seconds. ffmpeg's timestamps for this
    # ATRAC3plus file run at half speed (so -t 3 gives 6 s): count samples instead (asetpts).
    # 2.8 s also keeps the whole banner under 512 KB.
    run(*ff, '-i', f'{meta}/snd0.at3', '-af', 'asetpts=N/SR/TB,atrim=0:2.8,afade=t=out:st=2.3:d=0.5',
        '-ar', '44100', '-ac', '2', '-c:a', 'pcm_s16le', f'{meta}/banner.wav')
    with wave.open(f'{meta}/banner.wav') as w:
        secs = w.getnframes() / w.getframerate()
    if not 0.5 < secs <= 3:
        sys.exit(f'banner sound is {secs:.2f} s long; the HOME Menu needs 3 s or less')
    run(tool('bannertool'), 'makebanner', '-i', f'{meta}/banner.png', '-a', f'{meta}/banner.wav',
        '-o', f'{meta}/banner.bnr')
    run(tool('bannertool'), 'makesmdh', '-s', 'inviZimals', '-l', 'inviZimals - New 3DS port',
        '-p', 'Novarama / Sony (port)', '-i', f'{meta}/icon.png', '-o', f'{meta}/icon.smdh')

    run(tool('makerom'), '-f', 'cia', '-o', a.out, '-target', 't', '-exefslogo',
        '-elf', os.path.join(ROOT, 'port', 'invizimals.elf'),
        '-rsf', os.path.join(ROOT, 'port', 'meta', 'app.rsf'),
        '-icon', f'{meta}/icon.smdh', '-banner', f'{meta}/banner.bnr',
        f'-DROMFS={os.path.abspath(a.romfs)}')
    print(f'{a.out}: {os.path.getsize(a.out) / 1e6:.1f} MB')


if __name__ == '__main__':
    main()
