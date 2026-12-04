"""Load a decrypted PSP PRX (ELF type 0xFFA0) into a flat guest image.

Design follows the PSP kernel loader (and gasparegas/tkdr-recomp, MIT):
  * PT_LOAD segments are copied to BASE + p_vaddr.
  * Relocations live in SHT_PRXRELOC (0x700000A0) sections, 8 bytes each:
      u32 r_offset; u32 r_info
      r_info & 0xFF        relocation type (R_MIPS_32/26/HI16/LO16)
      (r_info >> 8) & 0xFF  segment whose vaddr r_offset is relative to
      (r_info >> 16) & 0xFF segment whose load address is added to the value
  * HI16 takes its carry from the next non-HI16 entry in list order,
    exactly like the PSP kernel (so it matches real hardware by definition).
"""
import struct

BASE = 0x08804000          # first user-module load address on a real PSP
SHT_PRXRELOC = 0x700000A0
R_MIPS_32, R_MIPS_26, R_MIPS_HI16, R_MIPS_LO16 = 2, 4, 5, 6


class Section:
    def __init__(self, name, type_, flags, addr, offset, size, info):
        self.name, self.type, self.flags = name, type_, flags
        self.addr, self.offset, self.size, self.info = addr, offset, size, info

    @property
    def start(self):
        return BASE + self.addr

    @property
    def end(self):
        return BASE + self.addr + self.size


class Image:
    """Flat guest memory image of the module plus everything analysis needs."""

    def __init__(self, path):
        self.raw = open(path, 'rb').read()
        d = self.raw
        if d[:4] != b'\x7fELF':
            raise ValueError('not an ELF (decrypt the EBOOT first)')
        (self.etype, machine, _, self.elf_entry, phoff, shoff, _, _, phes, phn,
         shes, shn, shstr) = struct.unpack_from('<HHIIIIIHHHHHH', d, 16)
        if self.etype != 0xFFA0:
            raise ValueError(f'expected PRX (0xFFA0), got {self.etype:#x}')

        self.segs = [struct.unpack_from('<8I', d, phoff + i * phes) for i in range(phn)]
        load = [s for s in self.segs if s[0] == 1]
        top = max(s[2] + s[5] for s in load)
        self.mem = bytearray(top)
        for s in load:
            self.mem[s[2]:s[2] + s[4]] = d[s[1]:s[1] + s[4]]
        self.size = top
        self.seg_vaddr = [s[2] for s in self.segs]

        # sections
        sh = [struct.unpack_from('<10I', d, shoff + i * shes) for i in range(shn)]
        so = sh[shstr][4]
        self.sections = []
        for s in sh:
            name = d[so + s[0]:d.index(b'\0', so + s[0])].decode()
            self.sections.append(Section(name, s[1], s[2], s[3], s[4], s[5], s[7]))
        self.sec = {s.name: s for s in self.sections}

        self.orig = bytes(self.mem)          # pre-relocation copy (for HI16 carry)
        self.relocs = {}                     # guest addr -> (type, relocated value)
        self._relocate()

        # module info: first segment's p_paddr is its file offset
        mi = self.segs[0][3] - self.segs[0][1] + self.segs[0][2]
        self.modinfo = mi
        self.mod_name = bytes(self.mem[mi + 4:mi + 32]).split(b'\0')[0].decode()
        self.gp, self.ent_top, self.ent_end, self.stub_top, self.stub_end = \
            struct.unpack_from('<5I', self.mem, mi + 32)
        self.entry = BASE + self.elf_entry
        self.imports = self._imports()
        self.exports = self._exports()

    # ---- memory helpers (guest addresses) ----
    def u32(self, a):
        return struct.unpack_from('<I', self.mem, a - BASE)[0]

    def s16(self, a):
        return struct.unpack_from('<h', self.mem, a - BASE)[0]

    def cstr(self, a):
        o = a - BASE
        return bytes(self.mem[o:self.mem.index(b'\0', o)]).decode('latin-1')

    def in_text(self, a):
        t = self.sec['.text']
        return (t.start <= a < t.end or self.sec['.init'].start <= a < self.sec['.init'].end
                or self.sec['.fini'].start <= a < self.sec['.fini'].end)

    # ---- relocation ----
    def _relocate(self):
        mem, orig = self.mem, self.orig
        for s in self.sections:
            if s.type != SHT_PRXRELOC:
                continue
            ents = [struct.unpack_from('<II', self.raw, s.offset + i * 8)
                    for i in range(s.size // 8)]
            for i, (off, info) in enumerate(ents):
                typ, ob, ab = info & 0xFF, (info >> 8) & 0xFF, (info >> 16) & 0xFF
                loc = self.seg_vaddr[ob] + off
                rel_to = BASE + self.seg_vaddr[ab]
                w = struct.unpack_from('<I', mem, loc)[0]
                if typ == R_MIPS_32:
                    w = (w + rel_to) & 0xFFFFFFFF
                    val = w
                elif typ == R_MIPS_26:
                    tgt = (((w & 0x03FFFFFF) << 2) + rel_to) & 0x0FFFFFFF
                    w = (w & 0xFC000000) | (tgt >> 2)
                    val = tgt | ((BASE + loc) & 0xF0000000)
                elif typ == R_MIPS_HI16:
                    lo = 0
                    for off2, info2 in ents[i + 1:]:
                        if info2 & 0xFF == R_MIPS_HI16:
                            continue
                        loc2 = self.seg_vaddr[(info2 >> 8) & 0xFF] + off2
                        lo = struct.unpack_from('<h', orig, loc2)[0]
                        break
                    full = (((w & 0xFFFF) << 16) + lo + rel_to) & 0xFFFFFFFF
                    hi = ((full >> 16) + (1 if full & 0x8000 else 0)) & 0xFFFF
                    w = (w & 0xFFFF0000) | hi
                    val = full
                elif typ == R_MIPS_LO16:
                    lo = (struct.unpack_from('<h', mem, loc)[0] + rel_to) & 0xFFFF
                    w = (w & 0xFFFF0000) | lo
                    val = None
                else:
                    raise ValueError(f'unhandled relocation type {typ} at {loc:#x}')
                struct.pack_into('<I', mem, loc, w)
                self.relocs[BASE + loc] = (typ, val)

    # ---- imports / exports ----
    def _imports(self):
        """stub address -> (library, nid)"""
        out = {}
        p = self.stub_top                  # module-info pointers are relocated (absolute)
        while p < self.stub_end:
            name_p, ver, flags, esz, vcnt, fcnt, nids, funcs = struct.unpack_from(
                '<IHHBBHII', self.mem, p - BASE)
            lib = self.cstr(name_p)
            for k in range(fcnt):
                out[funcs + k * 8] = (lib, self.u32(nids + k * 4))
            p += esz * 4
        return out

    def _exports(self):
        """list of (library, nid, address) for exported functions (module_start etc.)"""
        out = []
        p = self.ent_top
        while p < self.ent_end:
            name_p, ver, attr, esz, vcnt, fcnt, table = struct.unpack_from(
                '<IHHBBHI', self.mem, p - BASE)
            lib = self.cstr(name_p) if name_p else ''
            n = vcnt + fcnt
            for k in range(fcnt):
                out.append((lib, self.u32(table + k * 4), self.u32(table + (n + k) * 4)))
            p += esz * 4
        return out
