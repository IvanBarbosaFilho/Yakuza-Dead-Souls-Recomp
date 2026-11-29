#!/usr/bin/env python3
"""gslife.py -- the life of each gs_task object: the sequence of states (methods) the dispatcher runs it
through, from a DS_GSTRACE recording whose indirect-branch records carry r80 and the 64-byte object
(engine spu_jobrec.c, 2026-11-28).

    gslife.py <trace.gst> [--link 0x4F60] [--out out/life]

Per object slot (its LS address): the method of every dispatcher call on it, in order. Runs of the same
method are one state visited N times (N - 1 calls that changed nothing: a wait). A life starts when the
slot's method changes to one that begins a chain (seen right after a slot was idle/new) -- here simply:
the chains are cut where the record's word at +12 (the state pointer) changes back to a value already seen
in this life. Reports:
  - per method: calls, calls that left the object record unchanged (pure waits), average run length
  - the state transitions (method -> next method on the same object) and their counts
  - the most common complete chains (state sequences with repeats collapsed)
  - which record words each method changes (the object's fields, by offset)
"""
import argparse
import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gstrace import read, T_IB, T_DMA, T_END   # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--link", default="0x4F60")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "life"))
    a = ap.parse_args()
    link = int(a.link, 0)
    os.makedirs(a.out, exist_ok=True)

    hist = collections.defaultdict(list)          # obj -> [(method, record, dma ops of the call)]
    cur = None
    n_calls = 0
    for r, d in read(a.trace):
        typ, spu, ch, pc, x, y, z, ln, t = r
        if typ == T_END:
            break
        if typ == T_IB and y == link and len(d) >= 68:
            obj = struct.unpack_from("<I", d, 0)[0]
            cur = [x, d[4:68], 0]
            hist[obj].append(cur)
            n_calls += 1
        elif typ == T_DMA and cur is not None:
            cur[2] += 1

    calls = collections.Counter(); waits = collections.Counter(); dma_calls = collections.Counter()
    trans = collections.Counter(); runs = collections.defaultdict(list)
    field_w = collections.defaultdict(collections.Counter)
    chains = collections.Counter()
    for obj, h in hist.items():
        chain = []
        for i, (m, rec, nd) in enumerate(h):
            calls[m] += 1
            if nd:
                dma_calls[m] += 1
            if i + 1 < len(h):
                nxt = h[i + 1]
                if nxt[1] == rec:
                    waits[m] += 1                       # the next call on this object found it unchanged
                else:
                    for off in range(0, 64, 4):
                        if nxt[1][off:off + 4] != rec[off:off + 4]:
                            field_w[m][off] += 1
                trans[(m, nxt[0])] += 1
            if not chain or chain[-1][0] != m:
                if chain and m in [c[0] for c in chain]:  # back to a state of this life: a new life
                    chains[tuple(c[0] for c in chain)] += 1
                    for c in chain:
                        runs[c[0]].append(c[1])
                    chain = []
                chain.append([m, 1])
            else:
                chain[-1][1] += 1
        if chain:
            chains[tuple(c[0] for c in chain)] += 1
            for c in chain:
                runs[c[0]].append(c[1])

    o = [f"# gs_task object lives ({os.path.basename(a.trace)}): {n_calls:,} dispatcher calls on {len(hist)} object slots", "",
         "## Per method", "",
         "| method | calls | calls that changed nothing in the record | calls with DMA | average visits per state entry | record words it changes (offset: calls) |",
         "|---|---|---|---|---|---|"]
    for m, c in calls.most_common():
        rl = runs[m]
        fw = ", ".join(f"+{k}:{v}" for k, v in sorted(field_w[m].items(), key=lambda kv: -kv[1])[:6])
        o.append(f"| 0x{m:05X} | {c:,} | {100 * waits[m] / c:.0f}% | {100 * dma_calls[m] / c:.0f}% | "
                 f"{sum(rl) / max(len(rl), 1):.1f} | {fw} |")
    o += ["", "## Transitions on the same object (method -> next method)", ""]
    for (p, q), n in trans.most_common(40):
        o.append(f"- 0x{p:05X} -> 0x{q:05X}: {n:,}")
    o += ["", "## Most common lives (states in order, repeats collapsed)", ""]
    for ch, n in chains.most_common(25):
        o.append(f"- {n:,} x: " + " -> ".join(f"{m:05X}" for m in ch))
    o += ["", "## Object slots", ""]
    for obj, h in sorted(hist.items(), key=lambda kv: -len(kv[1]))[:30]:
        ms = collections.Counter(c[0] for c in h)
        o.append(f"- 0x{obj:05X}: {len(h):,} calls; " + ", ".join(f"{m:05X}x{n}" for m, n in ms.most_common(6)))
    open(os.path.join(a.out, "LIFE.md"), "w").write("\n".join(o) + "\n")
    print(f"{n_calls:,} calls, {len(hist)} slots, {len(calls)} methods -> {a.out}/LIFE.md")


if __name__ == "__main__":
    main()
