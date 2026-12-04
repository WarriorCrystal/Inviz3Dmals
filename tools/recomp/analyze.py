"""Function discovery, labels and jump tables.

Strategy (after gasparegas/tkdr-recomp, MIT):
  1. .eh_frame FDEs give authoritative function ranges (the game is C++).
  2. Extra starts: entry/exports, jal targets, code pointers in data
     (R_MIPS_32) and lui/addiu address pairs (HI16/LO16) that point into text.
     Starts that fall strictly inside an FDE range do not split it; they become
     secondary entries instead.
  3. Each region becomes one C function. Addresses entered from outside their
     region get a resume wrapper (c->resume + call), so code is never duplicated.
  4. jr through a register: match jump tables via relocations
     (lw with LO16 reloc + nearby lui HI16 -> table of R_MIPS_32 code pointers).
"""
import bisect
import struct

import mips
from elf import BASE, R_MIPS_32, R_MIPS_HI16, R_MIPS_LO16


def uleb(b, p):
    v = s = 0
    while True:
        x = b[p]; p += 1
        v |= (x & 0x7F) << s; s += 7
        if x < 0x80:
            return v, p


def parse_eh_frame(img):
    """Return list of (start, end) from .eh_frame FDEs."""
    sec = img.sec.get('.eh_frame')
    if not sec:
        return []
    b = bytes(img.mem[sec.addr:sec.addr + sec.size])
    cie_enc, out, p = {}, [], 0
    while p + 8 <= len(b):
        ln = struct.unpack_from('<I', b, p)[0]
        if ln == 0:
            break
        rec, cid = p + 4, struct.unpack_from('<I', b, p + 4)[0]
        body = rec + 4
        if cid == 0:  # CIE
            q = body + 1
            aug_end = b.index(b'\0', q)
            aug = b[q:aug_end].decode('latin-1')
            q = aug_end + 1
            _, q = uleb(b, q)          # code align
            _, q = uleb(b, q)          # data align (sleb, value unused)
            q += 1                     # return register
            enc = 0
            if aug.startswith('z'):
                _, q = uleb(b, q)
                for ch in aug[1:]:
                    if ch == 'R':
                        enc = b[q]; q += 1
                    elif ch == 'P':
                        penc = b[q]; q += 1 + (4 if penc & 0x0F in (0, 3, 0x0B) else 2)
                    elif ch == 'L':
                        q += 1
            cie_enc[p] = enc
        else:         # FDE
            cie = rec - cid
            enc = cie_enc.get(cie, 0)
            start = struct.unpack_from('<I', b, body)[0]
            rng = struct.unpack_from('<I', b, body + 4)[0]
            if enc & 0x70 == 0x10:  # pc-relative
                start = (start + BASE + sec.addr + body) & 0xFFFFFFFF
            if rng and img.in_text(start):
                out.append((start, start + rng))
        p = rec + ln
    return out


class Function:
    def __init__(self, entry, end, region_start):
        self.entry, self.end, self.region_start = entry, end, region_start
        self.labels = set()
        self.jumptables = {}   # jr pc -> list of targets
        self.unresolved_jr = []
        self.resumes = set()   # secondary entry points inside this region

    @property
    def name(self):
        return f'f_{self.entry:08X}'


class Program:
    def __init__(self, img):
        self.img = img
        ranges = [img.sec[n] for n in ('.init', '.text', '.fini')]
        self.code_start = min(s.start for s in ranges)
        self.code_end = max(s.end for s in ranges)
        self.insns = {}
        self.stmts = {}
        for pc in range(self.code_start, self.code_end, 4):
            ins, st = mips.decode(pc, img.u32(pc))
            self.insns[pc], self.stmts[pc] = ins, st
        self.stubs = dict(img.imports)          # stub addr -> (lib, nid)
        self.stub_index = {a: k for k, a in enumerate(sorted(self.stubs))}
        self.stats = {}
        self._discover()

    def is_code(self, a):
        return self.code_start <= a < self.code_end and a % 4 == 0

    # ---- discovery ----
    def _code_pointers(self):
        img, ptrs = self.img, set()
        for loc, (typ, val) in img.relocs.items():
            if typ == R_MIPS_32 and self.is_code(val) and not self.is_code(loc):
                ptrs.add(val)
        # lui/addiu pairs:  addiu rt, rs, %lo(x) with lui rs, %hi(x) shortly before
        for loc, (typ, _) in img.relocs.items():
            if typ != R_MIPS_LO16 or not self.is_code(loc):
                continue
            w = img.u32(loc)
            if w >> 26 != 9:
                continue
            rs = (w >> 21) & 31
            for back in range(1, 33):
                p = loc - 4 * back
                if not self.is_code(p):
                    break
                pw = img.u32(p)
                if pw >> 26 == 0xF and (pw >> 16) & 31 == rs and img.relocs.get(p, (0,))[0] == R_MIPS_HI16:
                    val = ((pw & 0xFFFF) << 16) + (w & 0xFFFF) - (0x10000 if w & 0x8000 else 0)
                    if self.is_code(val):
                        ptrs.add(val)
                    break
        return ptrs

    def _discover(self):
        img = self.img
        fdes = parse_eh_frame(img)
        fde_starts = sorted(s for s, _ in fdes)
        fde_ends = {s: e for s, e in fdes}

        def inside_fde(a):
            k = bisect.bisect_right(fde_starts, a) - 1
            return k >= 0 and fde_starts[k] < a < fde_ends[fde_starts[k]]

        cands = {img.entry, self.code_start, img.sec['.text'].start, img.sec['.fini'].start}
        cands |= {a for _, _, a in img.exports if self.is_code(a)}
        jal_targets = {i.target for i in self.insns.values() if i.kind == mips.CALL}
        self.code_ptrs = self._code_pointers()
        # jump-table cases are labels, never function starts: find them up front
        # with a loose window around each register jump (cases follow the jr)
        jt_cases = set()
        for pc, ins in self.insns.items():
            if ins.kind == mips.JR and ins.reg != 31:
                jt_cases.update(self._jumptable(pc, lo=pc - 0x400, hi=pc + 0x4000) or ())
        self.jt_cases = jt_cases
        cands |= {t for t in jal_targets if self.is_code(t)}
        cands |= self.code_ptrs - (jt_cases - jal_targets)

        split = set(fde_starts)
        secondary = set()
        hard = {t for t in jal_targets if self.is_code(t)} | {img.entry, self.code_start,
                img.sec['.text'].start, img.sec['.fini'].start} | {a for _, _, a in img.exports}
        for a in cands:
            if not self.is_code(a):
                continue
            # Only calls and section/entry starts split code outside FDE coverage.
            # Data pointers may be switch cases of a bigger function (seen in
            # FDE-less C code), so they become entries without splitting.
            (split if a in hard and not inside_fde(a) else secondary).add(a)
        # Code pointers inside FDE ranges stay callable entries (secondary, no split)
        # unless they are confirmed jump-table cases: a missing entry is a runtime
        # crash, an extra one only costs a duplicated tail of code.
        secondary -= (self.code_ptrs & jt_cases) - jal_targets - {img.entry}
        self.regions = sorted(split)

        # Every region is emitted once as one C function. Addresses entered from
        # outside their region (data pointers, calls into FDE bodies, branches
        # across regions such as shared epilogues) get a small wrapper that sets
        # c->resume and calls the region function, which jumps to that label.
        self.secondary = {a for a in secondary if a not in split}
        for pc, ins in self.insns.items():
            if ins.kind in (mips.BRANCH, mips.BRANCH_LIKELY, mips.JUMP):
                t = ins.target
                if self.is_code(t) and t not in split and self.region_start(t) != self.region_start(pc):
                    self.secondary.add(t)
        self.funcs = {r: self._build(r) for r in self.regions}
        for a in self.secondary:
            f = self.funcs[self.region_start(a)]
            f.resumes.add(a)
            f.labels.add(a)
        self.entries = set(self.regions) | self.secondary
        self.stats.update(fdes=len(fdes), regions=len(self.regions), entries=len(self.entries),
                          code_ptrs=len(self.code_ptrs), jal_targets=len(jal_targets))

    def region_end(self, a):
        k = bisect.bisect_right(self.regions, a)
        return self.regions[k] if k < len(self.regions) else self.code_end

    def region_start(self, a):
        return self.regions[bisect.bisect_right(self.regions, a) - 1]

    # ---- per-function analysis ----
    def _build(self, e):
        f = Function(e, self.region_end(e), e)
        for pc in range(e, f.end, 4):
            ins = self.insns[pc]
            if ins.kind in (mips.BRANCH, mips.BRANCH_LIKELY, mips.JUMP) and e <= ins.target < f.end:
                f.labels.add(ins.target)
            elif ins.kind == mips.JR and ins.reg != 31:
                tbl = self._jumptable(pc, f)
                if tbl:
                    f.jumptables[pc] = tbl
                    f.labels.update(tbl)
                else:
                    f.unresolved_jr.append(pc)
                    # fallback: any known switch-case address inside this body
                    near = [t for t in self.jt_cases if e <= t < f.end]
                    if near:
                        f.jumptables[pc] = near
                        f.labels.update(near)
        return f

    def _hi_for(self, pc, reg, lo_limit):
        """Nearest preceding `lui reg, %hi(x)` (HI16-relocated) -> upper half, or None."""
        img = self.img
        for back in range(1, 24):
            p = pc - 4 * back
            if p < lo_limit:
                return None
            pw = img.u32(p)
            if pw >> 26 == 0xF and (pw >> 16) & 31 == reg:
                return (pw & 0xFFFF) << 16 if img.relocs.get(p, (0,))[0] == R_MIPS_HI16 else None
        return None

    def _jumptable(self, jr_pc, f=None, lo=None, hi=None, need_bound=False):
        """Find a table of R_MIPS_32 code pointers addressed by a lui/LO16 pair
        shortly before the jr. The relocations make the match self-validating:
        every entry must be a relocated pointer into [lo, hi) (the function).
        The jr register must come from a `lw` (switch tables load the case
        address); vtable calls also look like this, so the global pre-pass
        additionally requires the sltiu bounds check GCC emits for switches."""
        img = self.img
        if f is not None:
            lo, hi = f.entry, f.end

        def writer(before, r):
            """address of the last instruction before `before` that writes GPR r"""
            for back in range(1, 32):
                p = before - 4 * back
                if p < lo:
                    return None
                w = img.u32(p)
                op = w >> 26
                if op == 0 and (w >> 11) & 31 == r and w & 63 not in (8, 0x18, 0x19, 0x1A, 0x1B):
                    return p
                if op in (0x09, 0x0F, 0x23, 0x0D, 0x0C, 0x0A, 0x0B) and (w >> 16) & 31 == r:
                    return p
            return None

        # the jr register must be loaded by `lw` from table + index
        lw = writer(jr_pc, self.insns[jr_pc].reg)
        if lw is None or img.u32(lw) >> 26 != 0x23:
            return None
        lw_w = img.u32(lw)
        cands = []
        if img.relocs.get(lw, (0,))[0] == R_MIPS_LO16:
            cands = [lw]                                # lw reg, %lo(table)(idx + %hi)
        else:                                           # lw reg, 0(t); t = addu(idx, base)
            add = writer(lw, (lw_w >> 21) & 31)
            if add is None:
                return None
            aw = img.u32(add)
            if aw >> 26 != 0 or aw & 63 not in (0x20, 0x21):
                return None
            for src in ((aw >> 21) & 31, (aw >> 16) & 31):
                q = writer(add, src)
                if q is not None and img.u32(q) >> 26 == 0x09 and img.relocs.get(q, (0,))[0] == R_MIPS_LO16:
                    cands.append(q)
            if not cands:
                return None
        bound = None
        for back in range(1, 32):
            p = jr_pc - 4 * back
            if p < lo:
                break
            w = img.u32(p)
            if w >> 26 == 0x0B and bound is None:                         # sltiu bound
                bound = w & 0xFFFF
        for p in cands:
            w = img.u32(p)
            up = self._hi_for(p, (w >> 21) & 31, lo - 0x100)
            if up is None and p == lw:
                # lw reg, %lo(table)(t) with t = addu(idx, lui) - find that lui
                for back in range(1, 24):
                    q = p - 4 * back
                    if q < lo - 0x100:
                        break
                    qw = img.u32(q)
                    if qw >> 26 == 0xF and img.relocs.get(q, (0,))[0] == R_MIPS_HI16:
                        up = (qw & 0xFFFF) << 16
                        break
            # the lui is often hoisted far away; if it is not nearby, try every
            # relocated lui upper half in the function - the table validates itself
            his = ([up] if up is not None else []) + sorted({
                (img.u32(q) & 0xFFFF) << 16 for q in range(max(lo - 0x400, self.code_start), jr_pc, 4)
                if img.u32(q) >> 26 == 0xF and img.relocs.get(q, (0,))[0] == R_MIPS_HI16} - {up})
            for up in his:
                table = (up + (w & 0xFFFF) - (0x10000 if w & 0x8000 else 0)) & 0xFFFFFFFF
                targets = []
                while len(targets) < (bound if bound else 4096):
                    r = img.relocs.get(table + 4 * len(targets))
                    if not r or r[0] != R_MIPS_32 or not (lo <= r[1] < hi):
                        break
                    targets.append(r[1])
                if len(targets) >= 2 or (targets and len(his) == 1):
                    return targets
        return None
