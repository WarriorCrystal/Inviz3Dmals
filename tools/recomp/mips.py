"""Allegrex (PSP MIPS32 + extensions) decoder and per-instruction C translation.

Control-flow instructions are only *classified* here; emit.py lays them out
(delay slots, labels, calls). Everything else becomes one C statement.
VFPU instructions are handed to the runtime VFPU interpreter (vfpu_exec),
the same split tkdr-recomp uses; hot paths can be specialised later.
"""
from dataclasses import dataclass

# control-flow kinds
NONE, BRANCH, BRANCH_LIKELY, JUMP, CALL, JR, JALR, TRAP = range(8)

VFPU_OPS = {0x18, 0x19, 0x1B, 0x32, 0x34, 0x35, 0x36, 0x37, 0x3A, 0x3C, 0x3D, 0x3E, 0x3F}


@dataclass
class Insn:
    pc: int
    w: int
    kind: int = NONE
    cond: str = ''        # C expression for conditional branches
    target: int = 0       # static target for branches / j / jal
    reg: int = 0          # jr/jalr source register
    link: int = 0         # register written with pc+8 (0 = none)
    text: str = ''        # disassembly, for comments

    @property
    def op(self):
        return self.w >> 26


def R(n):
    return '0u' if n == 0 else f'c->r[{n}]'


def S(n):
    return '0' if n == 0 else f'(int32_t)c->r[{n}]'


def W(n, expr):
    """Assignment to a GPR ($zero writes vanish)."""
    return f'c->r[{n}] = {expr};' if n else ';'


def F(n):
    return f'c->f[{n}].f'


def FU(n):
    return f'c->f[{n}].u'


def decode(pc, w):
    """Return (Insn, c_statement). c_statement is '' for control flow."""
    op, rs, rt, rd = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
    sa, fn, imm = (w >> 6) & 31, w & 63, w & 0xFFFF
    simm = imm - 0x10000 if imm & 0x8000 else imm
    i = Insn(pc, w)
    btgt = (pc + 4 + (simm << 2)) & 0xFFFFFFFF
    addr = f'{R(rs)} + {simm}' if rs else f'{simm & 0xFFFFFFFF:#x}u'
    ea = f'({addr})'

    def br(cond, likely=False, link=0):
        i.kind, i.cond, i.target, i.link = (BRANCH_LIKELY if likely else BRANCH), cond, btgt, link
        return i, ''

    if op == 0:  # SPECIAL
        if fn == 0x00:
            return i, (';' if w == 0 else W(rd, f'{R(rt)} << {sa}'))
        if fn == 0x02:
            if rs == 1:
                return i, W(rd, f'ror32({R(rt)}, {sa})')
            return i, W(rd, f'{R(rt)} >> {sa}')
        if fn == 0x03: return i, W(rd, f'(uint32_t)({S(rt)} >> {sa})')
        if fn == 0x04: return i, W(rd, f'{R(rt)} << ({R(rs)} & 31)')
        if fn == 0x06:
            if sa == 1:
                return i, W(rd, f'ror32({R(rt)}, {R(rs)} & 31)')
            return i, W(rd, f'{R(rt)} >> ({R(rs)} & 31)')
        if fn == 0x07: return i, W(rd, f'(uint32_t)({S(rt)} >> ({R(rs)} & 31))')
        if fn == 0x08:
            i.kind, i.reg = JR, rs
            return i, ''
        if fn == 0x09:
            i.kind, i.reg, i.link = JALR, rs, rd
            return i, ''
        if fn == 0x0A: return i, f'if ({R(rt)} == 0) {{ {W(rd, R(rs))} }}'
        if fn == 0x0B: return i, f'if ({R(rt)} != 0) {{ {W(rd, R(rs))} }}'
        if fn == 0x0C: return i, f'hle_syscall(c, {(w >> 6) & 0xFFFFF:#x}, {pc:#x}u);'
        if fn == 0x0D:
            i.kind = TRAP
            return i, f'recomp_break(c, {pc:#x}u);'
        if fn == 0x0F: return i, ';  /* sync */'
        if fn == 0x10: return i, W(rd, 'c->hi')
        if fn == 0x11: return i, f'c->hi = {R(rs)};'
        if fn == 0x12: return i, W(rd, 'c->lo')
        if fn == 0x13: return i, f'c->lo = {R(rs)};'
        if fn == 0x16: return i, W(rd, f'clz32({R(rs)})')
        if fn == 0x17: return i, W(rd, f'clz32(~{R(rs)})')
        if fn == 0x18: return i, f'{{ int64_t p = (int64_t){S(rs)} * {S(rt)}; c->lo = (uint32_t)p; c->hi = (uint32_t)(p >> 32); }}'
        if fn == 0x19: return i, f'{{ uint64_t p = (uint64_t){R(rs)} * {R(rt)}; c->lo = (uint32_t)p; c->hi = (uint32_t)(p >> 32); }}'
        if fn == 0x1A: return i, f'op_div(c, {S(rs)}, {S(rt)});'
        if fn == 0x1B: return i, f'op_divu(c, {R(rs)}, {R(rt)});'
        if fn in (0x1C, 0x1D, 0x2E, 0x2F):
            sgn = fn in (0x1C, 0x2E)
            sign = '+' if fn in (0x1C, 0x1D) else '-'
            t = 'int64_t' if sgn else 'uint64_t'
            a, b = (S(rs), S(rt)) if sgn else (R(rs), R(rt))
            return i, (f'{{ uint64_t hl = ((uint64_t)c->hi << 32) | c->lo; hl {sign}= (uint64_t)(({t}){a} * {b}); '
                       f'c->lo = (uint32_t)hl; c->hi = (uint32_t)(hl >> 32); }}')
        if fn in (0x20, 0x21): return i, W(rd, f'{R(rs)} + {R(rt)}')
        if fn in (0x22, 0x23): return i, W(rd, f'{R(rs)} - {R(rt)}')
        if fn == 0x24: return i, W(rd, f'{R(rs)} & {R(rt)}')
        if fn == 0x25: return i, W(rd, f'{R(rs)} | {R(rt)}')
        if fn == 0x26: return i, W(rd, f'{R(rs)} ^ {R(rt)}')
        if fn == 0x27: return i, W(rd, f'~({R(rs)} | {R(rt)})')
        if fn == 0x2A: return i, W(rd, f'({S(rs)} < {S(rt)})')
        if fn == 0x2B: return i, W(rd, f'({R(rs)} < {R(rt)})')
        if fn == 0x2C: return i, W(rd, f'(uint32_t)({S(rs)} > {S(rt)} ? {S(rs)} : {S(rt)})')
        if fn == 0x2D: return i, W(rd, f'(uint32_t)({S(rs)} < {S(rt)} ? {S(rs)} : {S(rt)})')
        return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'

    if op == 1:  # REGIMM
        link = 31 if rt & 0x10 else 0
        likely = bool(rt & 2)
        if rt & 0xC == 0:
            cond = f'({S(rs)} < 0)' if rt & 1 == 0 else f'({S(rs)} >= 0)'
            return br(cond, likely, link)
        return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'

    if op in (2, 3):
        i.kind = JUMP if op == 2 else CALL
        i.target = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
        i.link = 31 if op == 3 else 0
        return i, ''
    if op in (4, 0x14): return br(f'({R(rs)} == {R(rt)})', op == 0x14)
    if op in (5, 0x15): return br(f'({R(rs)} != {R(rt)})', op == 0x15)
    if op in (6, 0x16): return br(f'({S(rs)} <= 0)', op == 0x16)
    if op in (7, 0x17): return br(f'({S(rs)} > 0)', op == 0x17)
    if op in (8, 9): return i, W(rt, f'{R(rs)} + {simm & 0xFFFFFFFF:#x}u' if rs else f'{simm & 0xFFFFFFFF:#x}u')
    if op == 0x0A: return i, W(rt, f'({S(rs)} < {simm})')
    if op == 0x0B: return i, W(rt, f'({R(rs)} < {simm & 0xFFFFFFFF:#x}u)')
    if op == 0x0C: return i, W(rt, f'{R(rs)} & {imm:#x}u')
    if op == 0x0D: return i, W(rt, f'{R(rs)} | {imm:#x}u')
    if op == 0x0E: return i, W(rt, f'{R(rs)} ^ {imm:#x}u')
    if op == 0x0F: return i, W(rt, f'{(imm << 16):#x}u')

    if op == 0x10:  # COP0: privileged, ignored in user code
        return i, f';  /* cop0 {w:#010x} */'

    if op == 0x11:  # COP1 (single-precision FPU)
        fs, ft, fd = rd, rt, sa
        if rs == 0: return i, W(rt, FU(fs))
        if rs == 2: return i, W(rt, 'fpu_cfc1(c, %d)' % fs)
        if rs == 4: return i, f'{FU(fs)} = {R(rt)};'
        if rs == 6: return i, f'fpu_ctc1(c, {fs}, {R(rt)});'
        if rs == 8:
            cond = '(c->fcc)' if rt & 1 else '(!c->fcc)'
            return br(cond, bool(rt & 2))
        if rs == 0x10:
            if fn == 0: return i, f'{F(fd)} = {F(fs)} + {F(ft)};'
            if fn == 1: return i, f'{F(fd)} = {F(fs)} - {F(ft)};'
            if fn == 2: return i, f'{F(fd)} = {F(fs)} * {F(ft)};'
            if fn == 3: return i, f'{F(fd)} = {F(fs)} / {F(ft)};'
            if fn == 4: return i, f'{F(fd)} = sqrtf({F(fs)});'
            if fn == 5: return i, f'{F(fd)} = fabsf({F(fs)});'
            if fn == 6: return i, f'{FU(fd)} = {FU(fs)};'
            if fn == 7: return i, f'{FU(fd)} = {FU(fs)} ^ 0x80000000u;'
            if fn == 0x0C: return i, f'{FU(fd)} = (uint32_t)fpu_round_w({F(fs)});'
            if fn == 0x0D: return i, f'{FU(fd)} = (uint32_t)fpu_trunc_w({F(fs)});'
            if fn == 0x0E: return i, f'{FU(fd)} = (uint32_t)fpu_ceil_w({F(fs)});'
            if fn == 0x0F: return i, f'{FU(fd)} = (uint32_t)fpu_floor_w({F(fs)});'
            if fn == 0x24: return i, f'{FU(fd)} = (uint32_t)fpu_cvt_w(c, {F(fs)});'
            if fn >= 0x30:
                return i, f'c->fcc = fpu_cmp({F(fs)}, {F(ft)}, {fn & 0xF});'
        if rs == 0x14 and fn == 0x20:
            return i, f'{F(fd)} = (float)(int32_t){FU(fs)};'
        return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'

    if op == 0x12:  # COP2 = VFPU transfers + VFPU-condition branches
        if rs == 8:
            bit = (w >> 18) & 7
            cond = f'((c->vfpu_ctrl[VFPU_CC] >> {bit}) & 1)'
            if not (w >> 16) & 1:
                cond = f'(!{cond})'
            return br(cond, bool((w >> 17) & 1))
        return i, f'vfpu_exec(c, {pc:#x}u, {w:#010x}u);'

    if op == 0x1C:  # SPECIAL2 (Allegrex)
        if fn == 0x00: return i, f'hle_halt(c, {pc:#x}u);'
        if fn == 0x24: return i, W(rt, 'c->ic')
        if fn == 0x26: return i, f'c->ic = {R(rt)};'
        return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'

    if op == 0x1F:  # SPECIAL3 (Allegrex)
        if fn == 0x00:  # ext rt, rs, pos, size
            size = rd + 1
            mask = (1 << size) - 1
            return i, W(rt, f'({R(rs)} >> {sa}) & {mask:#x}u')
        if fn == 0x04:  # ins rt, rs, pos, size
            size = rd - sa + 1
            mask = ((1 << size) - 1) << sa
            return i, W(rt, f'({R(rt)} & {(~mask) & 0xFFFFFFFF:#x}u) | (({R(rs)} << {sa}) & {mask:#x}u)')
        if fn == 0x20:
            if sa == 0x02: return i, W(rd, f'wsbh({R(rt)})')
            if sa == 0x03: return i, W(rd, f'__builtin_bswap32({R(rt)})')
            if sa == 0x10: return i, W(rd, f'(uint32_t)(int32_t)(int8_t){R(rt)}')
            if sa == 0x14: return i, W(rd, f'bitrev32({R(rt)})')
            if sa == 0x18: return i, W(rd, f'(uint32_t)(int32_t)(int16_t){R(rt)}')
        return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'

    # loads / stores
    if op == 0x20: return i, W(rt, f'(uint32_t)(int32_t)(int8_t)mem_r8{ea}')
    if op == 0x21: return i, W(rt, f'(uint32_t)(int32_t)(int16_t)mem_r16{ea}')
    if op == 0x22: return i, W(rt, f'op_lwl({R(rt)}, {addr})')
    if op == 0x23: return i, W(rt, f'mem_r32{ea}')
    if op == 0x24: return i, W(rt, f'mem_r8{ea}')
    if op == 0x25: return i, W(rt, f'mem_r16{ea}')
    if op == 0x26: return i, W(rt, f'op_lwr({R(rt)}, {addr})')
    if op == 0x28: return i, f'mem_w8({addr}, (uint8_t){R(rt)});'
    if op == 0x29: return i, f'mem_w16({addr}, (uint16_t){R(rt)});'
    if op == 0x2A: return i, f'op_swl({addr}, {R(rt)});'
    if op == 0x2B: return i, f'mem_w32({addr}, {R(rt)});'
    if op == 0x2E: return i, f'op_swr({addr}, {R(rt)});'
    if op == 0x2F: return i, ';  /* cache */'
    if op == 0x30: return i, W(rt, f'mem_r32{ea}')                       # ll
    if op == 0x31: return i, f'{FU(rt)} = mem_r32{ea};'                    # lwc1
    if op == 0x38: return i, f'mem_w32({addr}, {R(rt)}); {W(rt, "1u")}'  # sc (always succeeds)
    if op == 0x39: return i, f'mem_w32({addr}, {FU(rt)});'                 # swc1

    if op in VFPU_OPS:
        return i, f'vfpu_exec(c, {pc:#x}u, {w:#010x}u);'

    return i, f'recomp_unknown(c, {pc:#x}u, {w:#010x}u);'
