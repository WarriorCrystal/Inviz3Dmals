"""Emit C for a recompiled Program.

Output (in out_dir):
  funcs.h        prototypes for every guest function
  recomp_NNN.c   function bodies, FUNCS_PER_FILE per file
  func_table.c   sorted guest-address -> host-function table, import table, entry
  ../data/image.bin  relocated module image (embedded; copied to g_image_base at boot)

Layout rules (delay slots, after tkdr-recomp):
  branch       : int t = cond; <slot>; if (t) goto/tailcall;
  branch-likely: if (cond) { <slot>; goto/tailcall; }   (slot skipped otherwise)
  j            : <slot>; goto/tailcall
  jal          : ra = pc+8; <slot>; f_target(c);
  jalr         : t = rs; rd = pc+8; <slot>; call_indirect(c, t);
  jr $ra       : <slot>; return;
  bltzal etc.  : to another function: a call. Into its own function (hand-written
                 assembly, e.g. the inflate routine): ra = pc+8 and a goto; every jr $ra of
                 that function then switches on ra, so the local subroutine comes back to
                 pc+8 instead of leaving the C function.
  jr other     : t = rs; <slot>; switch (t) { case label: goto ...; default: call_indirect; return; }
A label on a delay slot gets a second copy of the slot after the branch.
"""
import json
import os

import mips
from elf import BASE

FUNCS_PER_FILE = 300


class Emitter:
    def __init__(self, prog):
        self.p = prog
        self.img = prog.img

    def known(self, t):
        return t in self.p.funcs or t in self.p.secondary

    def target_ref(self, t, f):
        """C statement that transfers control to static target t from function f."""
        if f.entry <= t < f.end:
            return f'goto L_{t:08X};'
        if t in self.p.stubs:
            return f'{{ hle_call(c, {self.p.stub_index[t]}); return; }}'
        if self.known(t):
            return f'{{ f_{t:08X}(c); return; }}'
        return f'{{ call_indirect(c, {t:#x}u); return; }}'

    def branch_ref(self, ins, f):
        if ins.link and not f.entry <= ins.target < f.end:
            return f'{{ {self.call_ref(ins.target)} }}'
        return self.target_ref(ins.target, f)

    def call_ref(self, t):
        if t in self.p.stubs:
            return f'hle_call(c, {self.p.stub_index[t]});'
        if self.known(t):
            return f'f_{t:08X}(c);'
        return f'call_indirect(c, {t:#x}u);'

    def slot(self, pc):
        """Delay-slot statement. Control flow in a delay slot is architecturally
        undefined; we trap so it is noticed."""
        ins = self.p.insns.get(pc)
        if ins is None:
            return f'recomp_unknown(c, {pc:#x}u, 0u);'
        if ins.kind not in (mips.NONE, mips.TRAP):
            return f'recomp_unknown(c, {pc:#x}u, {ins.w:#010x}u); /* branch in delay slot */'
        return self.p.stmts[pc]

    def function(self, f):
        p = self.p
        # restrict: nothing else in a generated function touches the Ctx, so the
        # compiler may keep guest registers in host registers across guest memory
        # accesses (which go through may_alias pointers and would otherwise force reloads)
        out = [f'void {f.name}(Ctx *restrict c) {{']
        if f.resumes:
            out.append('  if (c->resume) { uint32_t r_ = c->resume; c->resume = 0; switch (r_) {')
            for a in sorted(f.resumes):
                out.append(f'    case {a:#x}u: goto L_{a:08X};')
            out.append('    default: break; } }')
        labels = set(f.labels)
        # return addresses of branch-and-links that stay inside this function
        links = sorted({pc + 8 for pc in range(f.entry, f.end, 4)
                        if p.insns[pc].kind in (mips.BRANCH, mips.BRANCH_LIKELY) and p.insns[pc].link
                        and f.entry <= p.insns[pc].target < f.end and pc + 8 < f.end})
        labels.update(links)
        # a label on a delay slot means the fall-through must skip the copied slot
        for pc in range(f.entry, f.end, 4):
            ins = p.insns[pc]
            if ins.kind not in (mips.NONE, mips.TRAP) and pc + 4 in labels and pc + 8 < f.end:
                labels.add(pc + 8)
        pc = f.entry
        while pc < f.end:
            ins = p.insns[pc]
            if pc in labels:
                out.append(f'L_{pc:08X}:;')
            k = ins.kind
            if k in (mips.NONE, mips.TRAP):
                out.append(f'  {p.stmts[pc]}')
                pc += 4
                continue
            ds = self.slot(pc + 4)
            nxt = pc + 8
            if k == mips.BRANCH:
                link = f' c->r[31] = {nxt:#x}u;' if ins.link else ''
                out.append(f'  {{ int t = {ins.cond};{link} {ds} if (t) {self.branch_ref(ins, f)} }}')
            elif k == mips.BRANCH_LIKELY:
                link = f' c->r[31] = {nxt:#x}u;' if ins.link else ''
                out.append(f'  {{{link} if ({ins.cond}) {{ {ds} {self.branch_ref(ins, f)} }} }}')
            elif k == mips.JUMP:
                out.append(f'  {ds} {self.target_ref(ins.target, f)}')
            elif k == mips.CALL:
                out.append(f'  c->r[31] = {nxt:#x}u; {ds} {self.call_ref(ins.target)}')
            elif k == mips.JALR:
                link = f' c->r[{ins.link}] = {nxt:#x}u;' if ins.link else ''
                out.append(f'  {{ uint32_t t = c->r[{ins.reg}];{link} {ds} call_indirect(c, t); }}')
            elif k == mips.JR:
                if ins.reg == 31 and links:
                    cases = ' '.join(f'case {a:#x}u: goto L_{a:08X};' for a in links)
                    out.append(f'  {{ uint32_t t = c->r[31]; {ds} switch (t) {{ {cases} default: return; }} }}')
                elif ins.reg == 31:
                    out.append(f'  {ds} return;')
                else:
                    cases = f.jumptables.get(pc)
                    out.append(f'  {{ uint32_t t = c->r[{ins.reg}]; {ds}')
                    if cases:
                        out.append('    switch (t) {')
                        for t in sorted(set(cases)):
                            out.append(f'    case {t:#x}u: goto L_{t:08X};')
                        out.append('    default: break; }')
                    out.append('    call_indirect(c, t); return; }')
            if pc + 4 in labels:
                # someone branches into our delay slot: the normal path continues
                # at pc+8 (slot already done / nullified), the label path runs a copy
                out.append(f'  {self.target_ref(pc + 8, f)}')
                out.append(f'L_{pc + 4:08X}:;')
                out.append(f'  {ds}')
            pc += 8
        # fell off the end: continue in the next function
        last = p.insns.get(f.end - 8)
        terminal = last is not None and last.kind in (mips.JUMP,) or \
            (last is not None and last.kind == mips.JR)
        if not terminal:
            out.append(f'  {self.target_ref(f.end, f) if f.end in p.funcs else "recomp_fell_off(c, %#xu);" % f.end}')
        out.append('}')
        return '\n'.join(out)

    def write(self, out_dir):
        os.makedirs(out_dir, exist_ok=True)
        for name in os.listdir(out_dir):                 # drop stale output from earlier runs
            if name.startswith('recomp_') and name.endswith('.c'):
                os.remove(os.path.join(out_dir, name))
        p, img = self.p, self.img
        funcs = [p.funcs[e] for e in sorted(p.funcs)]
        all_entries = sorted(set(p.funcs) | p.secondary)
        with open(os.path.join(out_dir, 'funcs.h'), 'w') as h:
            h.write('/* generated by tools/recomp - do not edit */\n#pragma once\n#include "recomp.h"\n')
            for a in all_entries:
                h.write(f'void f_{a:08X}(Ctx *c);\n')
        nfiles = 0
        for k in range(0, len(funcs), FUNCS_PER_FILE):
            with open(os.path.join(out_dir, f'recomp_{nfiles:03d}.c'), 'w') as o:
                o.write('/* generated by tools/recomp - do not edit */\n#include "funcs.h"\n\n')
                for f in funcs[k:k + FUNCS_PER_FILE]:
                    o.write(self.function(f))
                    o.write('\n')
                    for a in sorted(f.resumes):   # secondary entry wrappers
                        o.write(f'void f_{a:08X}(Ctx *c) {{ c->resume = {a:#x}u; {f.name}(c); }}\n')
                    o.write('\n')
            nfiles += 1
        with open(os.path.join(out_dir, 'func_table.c'), 'w') as o:
            o.write('/* generated by tools/recomp - do not edit */\n#include "funcs.h"\n\n')
            o.write(f'const uint32_t g_image_base = {BASE:#x}u;\n')
            o.write(f'const uint32_t g_image_size = {img.size:#x}u;\n')
            o.write(f'const uint32_t g_entry = {img.entry:#x}u;\n')
            o.write(f'const uint32_t g_gp = {img.gp:#x}u;\n')
            o.write(f'const uint32_t g_func_count = {len(all_entries)}u;\n')
            o.write('const FuncEntry g_funcs[] = {\n')
            for a in all_entries:
                o.write(f'  {{ {a:#x}u, f_{a:08X} }},\n')
            o.write('};\n\n')
            stubs = sorted(p.stubs)
            names = {}
            nf = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'nids.json')
            if os.path.exists(nf):
                names = json.load(open(nf))
            o.write(f'const uint32_t g_import_count = {len(stubs)}u;\n')
            o.write('const ImportEntry g_imports[] = {\n')
            for a in stubs:
                lib, nid = p.stubs[a]
                name = names.get(lib, {}).get(f'{nid:08X}', f'{lib}_{nid:08X}').rstrip('?')
                o.write(f'  {{ "{lib}", "{name}", {nid:#010x}u, {a:#x}u }},\n')
            o.write('};\n')
        # the module image is embedded in the app via <out_dir>/../data (devkitPro bin2o);
        # trailing zeros (.bss) are dropped - guest RAM starts zeroed
        data_dir = os.path.join(out_dir, os.pardir, 'data')
        os.makedirs(data_dir, exist_ok=True)
        with open(os.path.join(data_dir, 'image.bin'), 'wb') as o:
            o.write(bytes(img.mem).rstrip(b'\0'))
        old = os.path.join(out_dir, 'image.bin')
        if os.path.exists(old):
            os.remove(old)
        return nfiles
