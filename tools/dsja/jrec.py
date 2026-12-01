"""Reader for the SPU job recordings (engine runtime/spu/spu_jobrec.c, PS3JREC1).
   jrec.load(path) -> dict(hdr, ls0 (bytes, 256 KB), gpr0, ev [(type, stream, ch, a, b, c, d, data)], ls1_lines)"""
import struct
EV = {1: 'rdch', 2: 'rchcnt', 3: 'wrch', 4: 'dma', 5: 'atomic', 6: 'stop', 7: 'irq'}
LS = 0x40000

def load(path, want_ls=True):
    b = open(path, 'rb').read()
    assert b[:8] == b'PS3JREC1', path
    ver, hsz, ssz, esz = struct.unpack_from('<4I', b, 8)
    ovl, entry, ret, seq, spu, n_ev, dlen, n_end = struct.unpack_from('<i7I', b, 24)
    t_ms, dur = struct.unpack_from('<2Q', b, 56)
    n_irq, n_irq_lr, n_get, n_put, n_atom, n_stop = struct.unpack_from('<6I', b, 72)
    o = hsz
    st0 = b[o:o + ssz]; o += ssz
    gpr0 = b[o:o + 128 * 16]; o += 128 * 16
    ls0 = b[o:o + LS] if want_ls else None; o += LS
    evs = []
    eo = o; o += n_ev * esz
    data = b[o:o + dlen]; o += dlen
    for i in range(n_ev):
        ty, stm, ch, a, bb, c, d, ln, off = struct.unpack_from('<BBH6I', b, eo + i * esz)
        evs.append((EV.get(ty, ty), stm, ch, a, bb, c, d, data[off:off + ln]))
    return dict(path=path, ovl=ovl, entry=entry, ret=ret, seq=seq, spu=spu, dur_ns=dur, n_get=n_get, n_put=n_put,
                n_atom=n_atom, ls0=ls0, gpr0=gpr0, ev=evs)

def is_put(cmd): return (cmd & 0xF0) in (0x20,) or cmd in (0x20, 0x21, 0x22, 0x24, 0x26, 0x28, 0x2C)
