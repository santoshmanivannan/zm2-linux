#!/usr/bin/env python3
"""List logical partitions in an Android super partition (LP metadata), with byte extents."""
import struct, sys
dev = sys.argv[1]
f = open(dev, 'rb')
f.seek(4096); g = f.read(4096)
magic, ssize = struct.unpack_from('<II', g, 0); assert magic == 0x616c4467, hex(magic)
md_max, slots, lbs = struct.unpack_from('<III', g, 40)
f.seek(4096 * 3); h = f.read(md_max)   # primary metadata slot 0 after geometry + backup geometry
magic, maj, mnr, hsize = struct.unpack_from('<IHHI', h, 0); assert magic == 0x414C5030, hex(magic)
tables_size = struct.unpack_from('<I', h, 44)[0]
def desc(off): return struct.unpack_from('<III', h, off)
p_off, p_n, p_sz = desc(80); e_off, e_n, e_sz = desc(92)
T = h[hsize:hsize + tables_size]
ext = [struct.unpack_from('<QIQI', T, e_off + i * e_sz) for i in range(e_n)]
for i in range(p_n):
    b = p_off + i * p_sz
    name = T[b:b + 36].split(b'\0')[0].decode(); attrs, fe, ne, gi = struct.unpack_from('<IIII', T, b + 36)
    xs = [(ext[j][2] * 512, ext[j][0] * 512) for j in range(fe, fe + ne) if ext[j][1] == 0]
    print(name, ' '.join(f'{o}:{s}' for o, s in xs))
