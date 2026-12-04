#!/usr/bin/env python3
"""Resolve import NIDs to names by hashing candidate names.

A user-mode PSP NID is the first four bytes of SHA-1(name), read little-endian.
Only names whose hash matches are kept, so every resolved name is verified.
Writes tools/recomp/nids.json  {"lib": {"NID": "name"}}.
"""
import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from elf import Image  # noqa: E402


# Firmware 3.5+ gave some functions NIDs that are not name hashes. These names
# follow emulator convention and are NOT hash-verified (marked with a '?').
UNHASHED = {
    0x8F2DF740: 'sceKernelStopUnloadSelfModuleWithStatus?',
    0x35669D4C: 'sceKernelSetCompiledSdkVersion600_602?',
    0xEBD177D6: 'scePowerSetClockFrequency?',
}


def nid(name):
    return int.from_bytes(hashlib.sha1(name.encode()).digest()[:4], 'little')


def main():
    img = Image(sys.argv[1])
    names = {}
    for line in open(os.path.join(HERE, 'nid_names.txt')):
        if line.startswith('#'):
            continue
        for n in line.split():
            names[nid(n)] = n
    names.update({k: v for k, v in UNHASHED.items() if k not in names})
    out, missing = {}, []
    for _, (lib, n) in sorted(img.imports.items()):
        if n in names:
            out.setdefault(lib, {})[f'{n:08X}'] = names[n]
        else:
            missing.append((lib, n))
    json.dump(out, open(os.path.join(HERE, 'nids.json'), 'w'), indent=1, sort_keys=True)
    print(f'resolved {len(img.imports) - len(missing)} of {len(img.imports)} imports')
    for lib, n in missing:
        print(f'  unresolved {lib} {n:08X}')


if __name__ == '__main__':
    main()
