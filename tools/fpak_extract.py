#!/usr/bin/env python3
"""Extract inviZimals FPAK archives (data.mpak).

Layout (little-endian):
  0x00  char[4] "FPAK"
  0x04  u32     total archive size
  0x08  u16     version (2)
  0x0A  u16     unknown (1)
  0x0C  u32     entry count
  0x10  entry[count], 48 bytes each:
          char[32] name, u32 name_hash, u32 offset, u32 size, u32 type
Data is 64-byte aligned. Entries may themselves be FPAK archives.
"""
import json, os, struct, sys, zlib

MAGICS = {b'PTEX': '.ptex', b'RIFF': '.at3', b'\x89PNG': '.png', b'FPAK': '.fpak',
          b'PSMF': '.pmf', b'VAGp': '.vag', b'SKIN': '.skin', b'MRPH': '.mrph',
          b'<?xm': '.xml', b'\x66\x77\x88\xff': '.anim', b'\x00\x55\xaa\x99': '.skel',
          b'\xbb\x66\xaa\x88': '.bind', b'LANG': '.lang', b'HFNT': '.hfnt'}


def parse(path):
    with open(path, 'rb') as f:
        hdr = f.read(0x10)
        assert hdr[:4] == b'FPAK', 'not an FPAK archive'
        total, ver, unk, count = struct.unpack_from('<IHHI', hdr, 4)
        entries = []
        for i in range(count):
            e = f.read(48)
            name = e[:32].split(b'\0')[0].decode('latin-1')
            h, off, size, typ = struct.unpack_from('<4I', e, 32)
            entries.append(dict(index=i, hash=h, offset=off, size=size, type=typ, name=name))
    return dict(total=total, version=ver, count=count, entries=entries)


def extract(src, dst, recurse=True):
    """Extract one archive; nested FPAKs become sub-directories named <entry>/."""
    info = parse(src)
    os.makedirs(dst, exist_ok=True)
    seen, total = {}, 0
    with open(src, 'rb') as f:
        for e in info['entries']:
            f.seek(e['offset'])
            data = f.read(e['size'])
            name = e['name'] or f'unnamed_{e["index"]:04d}'
            n = seen.get(name, 0); seen[name] = n + 1
            if n:
                name = f'{name}~{n}'
            if data[:2] in (b'\x78\x9c', b'\x78\xda', b'\x78\x01'):
                try:
                    data = zlib.decompress(data)
                    e['zlib'] = True
                except zlib.error:
                    pass
            e['magic'] = data[:4].hex()
            if recurse and data[:4] == b'FPAK':
                tmp = os.path.join(dst, name + '.fpak')
                with open(tmp, 'wb') as o:
                    o.write(data)
                e['file'] = name + '/'
                total += extract(tmp, os.path.join(dst, name), recurse)
                os.remove(tmp)
                continue
            if '.' not in os.path.basename(name):
                name += MAGICS.get(data[:4], f'.t{e["type"]}')
            e['file'] = name
            with open(os.path.join(dst, name), 'wb') as o:
                o.write(data)
            total += 1
    with open(os.path.join(dst, '_index.json'), 'w') as o:
        json.dump(info, o, indent=1)
    return total


def main():
    src, dst = sys.argv[1], sys.argv[2]
    print(f'extracted {extract(src, dst)} files to {dst}')


if __name__ == '__main__':
    main()
