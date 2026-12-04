#!/usr/bin/env python3
"""PSP PRX -> C static recompiler.

Usage: python -I tools/recomp/main.py <decrypted EBOOT> <out_dir>

The output contains translated game code: keep it local, never publish it.
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from analyze import Program  # noqa: E402
from elf import Image  # noqa: E402
from emit import Emitter  # noqa: E402


def main():
    src, out = sys.argv[1], sys.argv[2]
    t0 = time.time()
    img = Image(src)
    prog = Program(img)
    nfiles = Emitter(prog).write(out)
    fs = prog.funcs.values()
    print(f'module {img.mod_name}: entry {img.entry:#x}, gp {img.gp:#x}, image {img.size:#x} bytes')
    print(f'{len(prog.insns)} instructions, {len(prog.funcs)} functions '
          f'({prog.stats["fdes"]} from .eh_frame), {len(prog.stubs)} imports')
    print(f'{sum(len(f.jumptables) for f in fs)} jump tables, '
          f'{sum(len(f.unresolved_jr) for f in fs)} register jumps left to runtime dispatch')
    print(f'wrote {nfiles} C files to {out} in {time.time() - t0:.1f}s')


if __name__ == '__main__':
    main()
