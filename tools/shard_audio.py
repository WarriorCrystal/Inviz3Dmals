r"""Arrange audio/ as audio/<first 2 hex>/<hash>.wav in a freshly built directory.

    python -I tools/shard_audio.py <audio dir>     e.g. F:\3ds\invizimals\audio

With 5000+ files in one FAT directory every open is a slow linear search on the 3DS.
Moving the files into subfolders is not enough on its own: a FAT directory never
shrinks, so the old audio/ keeps ~0.5 MB of deleted entries that every lookup still
scans (measured on hardware: 1.2 s for some opens). So the subfolders go into a new
directory, which then replaces the old one. Works on a flat or an already sharded folder.
The runtime still finds the old flat layout. tools/make_pack.py writes this layout too.
"""
import os
import shutil
import sys

d = os.path.normpath(sys.argv[1])
new = d + '.new'
os.makedirs(new, exist_ok=True)
files = dirs = 0
for f in sorted(os.listdir(d)):
    s = os.path.join(d, f)
    if os.path.isdir(s) and len(f) == 2:          # already sharded: move the whole subfolder
        t = os.path.join(new, f)
        if os.path.exists(t):
            for g in os.listdir(s):
                os.replace(os.path.join(s, g), os.path.join(t, g))
            os.rmdir(s)
        else:
            os.rename(s, t)
        dirs += 1
    elif f.endswith('.wav') and os.path.isfile(s):
        sub = os.path.join(new, f[:2])
        os.makedirs(sub, exist_ok=True)
        os.replace(s, os.path.join(sub, f))
        files += 1
left = os.listdir(d)
if left:
    sys.exit(f'{d} still holds {len(left)} entries (e.g. {left[:3]}); not replacing it')
os.rmdir(d)
os.rename(new, d)
print(f'{files} files and {dirs} subfolders moved; {d} rebuilt with {len(os.listdir(d))} subfolders')
