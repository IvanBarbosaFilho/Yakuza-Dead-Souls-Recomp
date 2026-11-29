#!/usr/bin/env python3
"""Give an ELF an empty executable PT_LOAD for RPCS3-patch code caves (tools/apply_rpcs3_patch.py),
in a program header slot that loads nothing (a PT_LOAD with memsz 0, as Yakuza: Dead Souls has three).

    elf_add_cave_segment.py <in.elf> <out.elf> <vaddr hex> <size hex>

The cave's bytes are appended at the end of the file (offset congruent to vaddr modulo the alignment),
zero-filled, flags R+X. The vaddr must not overlap any loaded segment."""
import struct, sys

src, dst, va, size = sys.argv[1], sys.argv[2], int(sys.argv[3], 16), int(sys.argv[4], 16)
e = bytearray(open(src, 'rb').read())
phoff = struct.unpack('>Q', e[0x20:0x28])[0]
phentsize, phnum = struct.unpack('>HH', e[0x36:0x3a])
segs, slot = [], None
for i in range(phnum):
    o = phoff + i * phentsize
    pt, pf, off, v, pa, fs, ms, al = struct.unpack('>IIQQQQQQ', e[o:o + 56])
    if pt == 1 and ms:
        segs.append((v, v + ms))
    elif pt == 1 and not ms and slot is None:
        slot = i
assert slot is not None, 'no empty PT_LOAD slot'
for a, b in segs:
    assert va + size <= a or va >= b, f'cave 0x{va:x}+0x{size:x} overlaps segment 0x{a:x}..0x{b:x}'
align = 0x10000
off = (len(e) + align - 1) // align * align + (va % align)
e += bytes(off - len(e)) + bytes(size)
o = phoff + slot * phentsize
e[o:o + 56] = struct.pack('>IIQQQQQQ', 1, 0x5, off, va, va, size, size, align)
open(dst, 'wb').write(e)
print(f'phdr[{slot}]: cave PT_LOAD va 0x{va:x} size 0x{size:x} at file 0x{off:x}')
