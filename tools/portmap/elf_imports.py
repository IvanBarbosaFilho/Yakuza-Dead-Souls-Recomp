"""NID -> system library, from a PS3 executable's import table (PT_PROC_PRX_PARAM libstub_start..end).
   Each entry: u8 size, u8 unk, u16 version, u16 attr, u16 nfunc, u16 nvar, u16 ntls, u8 hash, u8 hashtls,
   u8 unk, u8 pad, u32 name, u32 fnids, u32 fstubs, ... ; usage: elf_imports.py <EBOOT.elf>"""
import struct, sys

def load(path):
    b = open(path, 'rb').read()
    phoff = struct.unpack_from('>Q', b, 0x20)[0]; phnum = struct.unpack_from('>H', b, 0x38)[0]
    loads, prx = [], None
    for i in range(phnum):
        p = phoff + i * 56
        ptype, _, off, va, _, fsz, msz = struct.unpack_from('>IIQQQQQ', b, p)
        if ptype == 1: loads.append((va, off, fsz))
        if ptype == 0x60000002: prx = off
    def at(va):
        for v, o, s in loads:
            if v <= va < v + s: return o + va - v
        raise KeyError(hex(va))
    def cstr(va):
        o = at(va); e = b.index(b'\0', o); return b[o:e].decode(errors='replace')
    s0, s1 = struct.unpack_from('>II', b, prx + 24)
    out = {}
    va = s0
    while va < s1:
        o = at(va)
        size = b[o]
        nfunc = struct.unpack_from('>H', b, o + 6)[0]
        name, fnids = struct.unpack_from('>II', b, o + 0x10)
        lib = cstr(name) if name else '?'
        for k in range(nfunc):
            out[struct.unpack_from('>I', b, at(fnids + 4 * k))[0]] = lib
        va += size if size else 0x2C
    return out

if __name__ == '__main__':
    m = load(sys.argv[1])
    import collections
    print(len(m), 'imported NIDs from', len(set(m.values())), 'libraries:')
    for lib, n in collections.Counter(m.values()).most_common(): print(f'  {lib:24s} {n}')
