#!/usr/bin/env python3
"""Build invizimals.cia from your own copy of the game, in one go.

    python tools/build_cia.py --iso Game.iso --eboot EBOOT.dump [--work work] [--jobs 8] [--force]

Steps (3 to 7 are skipped when their output already exists, so an interrupted build
can simply be run again; --force redoes everything):
  1. recompile the decrypted game code to C          -> port/gen/, port/data/image.bin
  2. build the 3DS program with devkitPro            -> port/invizimals.elf
  3. pull data.mpak and the movies out of the ISO    -> <work>/iso/
  4. unpack data.mpak                                -> <work>/mpak/
  5. convert music and voices (ATRAC3plus -> ADPCM)  -> <work>/audio/
  6. convert the cutscenes (PMF -> MJPEG + ADPCM)    -> <work>/movies/
  7. repack the game data                            -> <work>/romfs/
  8. package everything                              -> port/invizimals.cia

Everything this writes comes from your game files: keep it to yourself.
"""
import argparse
import mmap
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PORT = os.path.join(ROOT, 'port')
sys.path.insert(0, HERE)
from make_pack import iso_files  # noqa: E402

PY = [sys.executable, '-I']


def step(n, title):
    print(f'\n=== {n}/8 {title}', flush=True)


def run(*cmd, cwd=None):
    print('>', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, cwd=cwd)


def done(path, force):
    if os.path.exists(path) and not force:
        print(f'already there: {path} (skipped; --force to redo)')
        return True
    return False


def make():
    """devkitPro's make: on Windows through devkitPro's own MSYS2 bash (a login shell sets
    up its /opt/devkitpro paths, which other shells would mangle); elsewhere directly."""
    bash = 'C:/devkitPro/msys2/usr/bin/bash.exe'
    if os.name == 'nt' and os.path.exists(bash):
        port = PORT.replace('\\', '/')
        port = '/' + port[0].lower() + port[2:] if port[1] == ':' else port
        env = dict(os.environ, MSYSTEM='MSYS')
        print(f'> {bash} -lc "cd {port} && make -j8"', flush=True)
        subprocess.run([bash, '-lc', f"export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM "
                        f"PATH=/opt/devkitpro/tools/bin:/opt/devkitpro/devkitARM/bin:$PATH && cd '{port}' && make -j8"],
                       check=True, env=env)
        return
    if os.environ.get('DEVKITARM') and shutil.which('make'):
        run('make', '-j8', cwd=PORT)
        return
    sys.exit('devkitPro not found: install it (3DS development: devkitARM, libctru, citro3d) and run this '
             'from a shell where DEVKITARM is set, or from devkitPro\'s MSYS2 shell')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--iso', required=True, help='your UCUS-98746 disc image')
    ap.add_argument('--eboot', required=True, help='the decrypted EBOOT.BIN (see the README)')
    ap.add_argument('--work', default=os.path.join(ROOT, 'work'), help='scratch folder (several GB)')
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 4, help='parallel audio conversions')
    ap.add_argument('--force', action='store_true', help='redo every step')
    a = ap.parse_args()
    for exe in ('ffmpeg',):
        if not shutil.which(exe):
            sys.exit(f'{exe} not found on PATH')
    work = os.path.abspath(a.work)
    os.makedirs(work, exist_ok=True)

    step(1, 'recompile the game code')
    # always: it takes seconds, and a newer recompiler must not be left with old generated code
    run(*PY, os.path.join(HERE, 'recomp', 'main.py'), a.eboot, os.path.join(PORT, 'gen'))

    step(2, 'build the 3DS program')
    make()

    step(3, 'pull data.mpak and the movies out of the ISO')
    isodir = os.path.join(work, 'iso')
    if not done(os.path.join(isodir, 'data.mpak'), a.force):
        os.makedirs(isodir, exist_ok=True)
        with open(a.iso, 'rb') as f:
            iso = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            for path, lba, size, isdir in iso_files(iso):
                name = path.rsplit('/', 1)[-1]
                if isdir or not path.upper().startswith('/PSP_GAME/USRDIR/'):
                    continue
                if name.lower() == 'data.mpak' or name.lower().endswith('.pmf'):
                    with open(os.path.join(isodir, name + '.part'), 'wb') as o:
                        for off in range(0, size, 1 << 24):
                            o.write(iso[lba * 2048 + off:lba * 2048 + min(size, off + (1 << 24))])
                    os.replace(os.path.join(isodir, name + '.part'), os.path.join(isodir, name))
        print(f'{len(os.listdir(isodir))} files in {isodir}')

    step(4, 'unpack data.mpak')
    mpak = os.path.join(work, 'mpak')
    if not done(os.path.join(mpak, '_index.json'), a.force):
        run(*PY, os.path.join(HERE, 'fpak_extract.py'), os.path.join(isodir, 'data.mpak'), mpak)

    step(5, 'convert music and voices')       # skips files it already converted
    run(*PY, os.path.join(HERE, 'convert_audio.py'), mpak, os.path.join(work, 'audio'), a.jobs)

    step(6, 'convert the cutscenes')
    run(*PY, os.path.join(HERE, 'convert_movies.py'), isodir, os.path.join(work, 'movies'))

    step(7, 'repack the game data')
    romfs = os.path.join(work, 'romfs')
    if not done(os.path.join(romfs, 'game.pak'), a.force):
        run(*PY, os.path.join(HERE, 'make_pack.py'), a.iso, romfs,
            '--audio', os.path.join(work, 'audio'), '--movies', os.path.join(work, 'movies'))

    step(8, 'package the .cia')
    run(*PY, os.path.join(HERE, 'make_cia.py'), '--iso', a.iso, '--romfs', romfs)
    print(f'\ndone: {os.path.join(PORT, "invizimals.cia")}  (install it with FBI)')


if __name__ == '__main__':
    main()
