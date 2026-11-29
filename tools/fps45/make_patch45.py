#!/usr/bin/env python3
"""make_patch45.py -- the 45 FPS patch for Yakuza: Dead Souls BLUS30826, built from FlexBy's "60 FPS"
(RPCS3 patch.yml), written expanded (no anchors) for tools/apply_rpcs3_patch.py.

The game measures time in 60 Hz vsync units: every frame adds its vsync interval (frame object
[[0x014EC864]] +0x18) to its clock (+0xC); fps (+0x128) = 60 / interval, frame time (+0x130) =
interval / 60. 45 fps is not an integer interval, so this keeps the 60 Hz vblank and alternates the
interval 1, 1, 2 (3 frames every 4 vsyncs = 45 fps), chosen each frame from the frame counter
(+0x14): every timing the game derives from the interval stays exact, frame by frame.
  * 0x00D1EB44 (the frame update's "apply the pending interval": lwz r3,0x1C(r16)): r3 = 1, 1, 2 by
    frame counter % 3 -- always applied (a game request for another interval is ignored).
  * The 60 FPS patch's four "every other frame" caves (frame counter parity: a 30 Hz tick at 60 fps)
    become a 30 Hz tick for the 1,1,2 cadence: tick on frames with counter % 3 != 1 (2 ticks every
    4 vsyncs). Its fps-scaled caves (x * fps / 30, 60 / fps, float ratio fps / 30) need nothing: fps
    follows the interval each frame.
    usage: make_patch45.py <patch.yml> <out.yml>"""
import sys, os
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from rpcs3_patch_list import load
import yaml

H = "PPU-4fae9ddfa13836977893e65b98e6b974d26976e8"
src = load(sys.argv[1])[H]["60 FPS"]["Patch"]

def flat(lst):
    for it in lst:
        if it[0] == "load": yield from flat(it[1])
        else: yield it

# r11 = 30 Hz tick for this frame (counter % 3 != 1), cr0.eq = no tick; uses r11, r12
TICK = [0x3D80014F,   # lis   r12, 0x14F
        0x818CC864,   # lwz   r12, -0x379C(r12)   the frame object
        0x816C0014,   # lwz   r11, 0x14(r12)      frame counter n
        0x39800003,   # li    r12, 3
        0x7D8B6396,   # divwu r12, r11, r12
        0x1D8C0003,   # mulli r12, r12, 3
        0x7D6C5850,   # subf  r11, r12, r11       n % 3
        0x696B0001,   # xori  r11, r11, 1
        0x716B0001]   # andi. r11, r11, 1         0 -> 1, 1 -> 0, 2 -> 1
REPL = {
    0x00420810: TICK + [0x7C9B5A14],                 # script timer: r4 = r27 + tick
    0x00420674: TICK + [0x7C6B1850],                 # script grace: r3 -= tick
    0x00320AF8: TICK + [0x40820008, 0x38600000],     # overheat cooling: no tick -> r3 = 0
    0x00DC40C4: TICK + [0x7C6B1850],                 # forklift fuel: r3 -= tick
}
INTERVAL = [0x80700014,   # lwz   r3, 0x14(r16)   frame counter n
            0x38800003,   # li    r4, 3
            0x7C832396,   # divwu r4, r3, r4
            0x1C840003,   # mulli r4, r4, 3
            0x7C641850,   # subf  r3, r4, r3      n % 3
            0x5463F87E,   # srwi  r3, r3, 1
            0x38630001]   # addi  r3, r3, 1       1, 1, 2

out, i, items = [], 0, list(src)
replaced = set()
while i < len(items):
    it = items[i]
    if it[0] == "calloc" and it[1] in REPL:
        words = REPL[it[1]]
        out.append(["calloc", it[1], len(words)])
        out += [["be32", 0, w] for w in words]
        replaced.add(it[1])
        i += 2          # the calloc and the load that filled it
        continue
    if it[0] == "load":
        out += [list(x) for x in flat(it[1])]
    else:
        out.append(list(it))
    i += 1
assert replaced == set(REPL), replaced
out.append(["calloc", 0x00D1EB44, len(INTERVAL)])
out += [["be32", 0, w] for w in INTERVAL]
doc = {H: {"45 FPS": {"Games": {"Yakuza: Dead Souls": {"BLUS30826": ["01.00"]}}, "Author": "FlexBy (60 FPS); 45 FPS cadence: deadsouls-lle",
                      "Patch Version": "1.0", "Patch": out}}}
yaml.safe_dump(doc, open(sys.argv[2], "w"), default_flow_style=None, sort_keys=False, width=200)
print(f"{len(out)} entries -> {sys.argv[2]}")
