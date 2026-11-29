#!/usr/bin/env python3
"""spudemand.py -- demanded-lanes analysis of an SPU program: which bytes of each computed value are ever
used. The groundwork for raising the SPU compiler's scalar idioms to plain scalar code:

  load:   lqd q, d(ra) ; rotqby v, q, ra      -> v = load32(ra + d)      (when only v's word 0 is used)
  store:  lqd q, d(ra) ; cwd m, d(ra) ; shufb q2, v, q, m ; stqd q2, d(ra)   -> store32(ra + d, v.w0)

    spudemand.py <spu.elf> --map <spumap out dir> [--out <dir>]

Per function (spumap's functions.tsv), the instructions are split into basic blocks and a backward
dataflow computes, for every instruction's result, the set of its 16 byte lanes some later instruction
reads (a 16-bit mask). Conservative at the edges: everything live into a call, an indirect branch, a
return or the end of the function is demanded whole (all 16 lanes) unless the SPU ABI says otherwise
for a return (only r3's word 0 for a scalar result is NOT assumed: whole). Reports how many results are
scalar (only lanes 0-3 demanded), how many load / store idioms qualify, per function and overall.
"""
import argparse
import collections
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "engine", "tools"))
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

FULL = 0xFFFF
W0 = 0x000F          # lanes 0..3 = the preferred word
REG = re.compile(r"\$r(\d+)")

# instructions whose every result lane depends only on the same lanes of the sources (word-wise ops are
# treated per word: a demanded byte demands its whole word in each source)
WORDWISE = set("""a ai ah ahi sf sfi sfh sfhi and andi andc or ori orc xor xori nand nor eqv
ceq ceqi ceqh ceqhi ceqb ceqbi cgt cgti cgth cgthi cgtb cgtbi clgt clgti clgth clgthi clgtb clgtbi
shl shli shlh shlhi rot roti roth rothi rotm rotmi rothm rothmi rotma rotmai rotmah rotmahi
mpy mpyi mpyu mpyui mpyh mpyhh mpyhhu mpys mpya mpyhha mpyhhau
fa fs fm fma fms fnma fceq fcmeq fcgt fcmgt frest frsqest fi
cflts cfltu csflt cuflt clz cntb fsm fsmh xsbh xshw xswd
addx sfx cg cgx bg bgx avgb absdb sumb selb""".split())
NO_RESULT = {"stqd", "stqa", "stqx", "stqr", "wrch", "br", "bra", "brz", "brnz", "brhz", "brhnz", "bi", "biz",
             "binz", "bihz", "bihnz", "hbr", "hbra", "hbrr", "stop", "stopd", "lnop", "nop", "sync", "dsync",
             "iret", "bisled", "mtspr", "heq", "heqi", "hgt", "hgti", "hlgt", "hlgti"}
BRANCH_IMM = {"br", "bra", "brz", "brnz", "brhz", "brhnz"}
CALLS = {"brsl", "brasl", "bisl", "bisled"}
ENDS = {"bi", "biz", "binz", "bihz", "bihnz", "iret", "stop", "stopd"}


def ops(i):
    return [t.strip() for t in i.operands.split(",")] if i.operands else []


def regs_of(tok):
    return [int(x) for x in REG.findall(tok)]


def word_expand(m):
    """a lane mask grown to whole words"""
    out = 0
    for w in range(4):
        if m & (0xF << (4 * w)):
            out |= 0xF << (4 * w)
    return out


def rot_back(m, sh):
    """rt = rotate_left(ra, sh bytes): rt lane i = ra lane (i + sh) % 16 -> demand on ra"""
    out = 0
    for i in range(16):
        if m >> i & 1:
            out |= 1 << ((i + sh) % 16)
    return out


def shl_back(m, sh):
    """rt = ra << sh bytes (zero fill): rt lane i = ra lane i + sh (if < 16)"""
    out = 0
    for i in range(16):
        if m >> i & 1 and i + sh < 16:
            out |= 1 << (i + sh)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--map", required=True)
    ap.add_argument("--out", default=None)
    ap.add_argument("--abi-ib", default="", help="comma list <ib addr>:<last arg reg>: an indirect call site whose callee "
                    "takes its arguments in r3..<last> (SPU ABI): r(last+1)..r79 are dead there")
    ap.add_argument("--dispatch-targets", default="", help="comma list: the dispatcher's call targets; prints the registers none of them reads (dead at a dispatch)")
    a = ap.parse_args()
    out = a.out or a.map

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    text = next((ph["vaddr"], ph["vaddr"] + ph["filesz"], ph["off"]) for ph in elf["phs"] if ph["type"] == 1 and ph["flags"] & 1)
    insns = disassemble_spu(buf[text[2]:text[2] + text[1] - text[0]], text[0])
    by = {i.addr: i for i in insns}
    funcs = []
    for line in open(os.path.join(a.map, "functions.tsv")).read().splitlines()[1:]:
        c = line.split("\t")
        funcs.append((int(c[0], 16), int(c[1], 16), float(c[3])))

    entry_demand = {}
    ret_demand = {}
    # address-taken functions (an il/ila of their start, or their start stored in the data image): they
    # may have callers no direct call shows, so their result r3 and their entry stay whole
    import struct as _st
    starts = {f[0] for f in funcs}
    taken = set()
    for i in insns:
        if i.mnemonic in ("il", "ila") and len(ops(i)) == 2:
            try:
                v = int(ops(i)[1], 0) & 0x3FFFF
            except ValueError:
                continue
            if v in starts:
                taken.add(v)
    for ph in elf["phs"]:
        if ph["type"] == 1 and not ph["flags"] & 1:
            d = buf[ph["off"]:ph["off"] + ph["filesz"]]
            for k in range(0, len(d) - 3, 4):
                v = _st.unpack_from(">I", d, k)[0]
                if v in starts:
                    taken.add(v)
    taken.add(elf["entry"])
    plan = {}
    all_live_in = {}
    dispatch_tg = {int(x, 0) for x in a.dispatch_targets.split(",") if x}
    abi_ib = {int(x.split(":")[0], 0): int(x.split(":")[1]) for x in a.abi_ib.split(",") if x}
    for _round in range(6):
      plan = {}
      all_live_in = {}
      tot = collections.Counter()
      per = []
      new_entry = {}
      new_ret = {}
      for fs, fe, prof in funcs:
          body = [by[x] for x in range(fs, fe, 4) if x in by]
          if not body:
              continue
          # ---- basic blocks
          leaders = {fs}
          leaders |= {t for t in dispatch_tg if fs <= t < fe}   # indirect-branch targets (dynamic trace) start blocks
          for i in body:
              m, o = i.mnemonic, ops(i)
              if m in BRANCH_IMM:
                  try:
                      t = int(o[-1], 0)
                      if fs <= t < fe:
                          leaders.add(t)
                  except ValueError:
                      pass
              if m in BRANCH_IMM or m in ENDS or m in CALLS:
                  leaders.add(i.addr + 4)
          lead = sorted(x for x in leaders if fs <= x < fe)
          blocks = {}
          for k, s in enumerate(lead):
              e = lead[k + 1] if k + 1 < len(lead) else fe
              blocks[s] = [by[x] for x in range(s, e, 4) if x in by]
          succ = {}
          for s, bl in blocks.items():
              nx = []
              last = bl[-1] if bl else None
              m = last.mnemonic if last else ""
              fall = (last.addr + 4) if last else s
              if m in BRANCH_IMM:
                  try:
                      t = int(ops(last)[-1], 0)
                      nx.append(t if fs <= t < fe else None)
                  except ValueError:
                      nx.append(None)
                  if m != "br" and m != "bra":
                      nx.append(fall if fall < fe else None)
              elif m in ENDS and m in ("bi", "iret", "stop", "stopd"):
                  nx.append(None)
              else:
                  nx.append(fall if fall < fe else None)
              succ[s] = nx
          # ---- backward demand dataflow: live_in[block] = {reg: mask}
          live_in = {s: {} for s in blocks}

          def exit_state():
              return {r: FULL for r in range(128)}

          # the insertion masks reaching each shufb's control operand (forward, inside the block)
          ins_mask = {}
          INS = {"cbd": 0x0008, "cbx": 0x0008, "chd": 0x000C, "chx": 0x000C, "cwd": 0x000F, "cwx": 0x000F,
                 "cdd": 0x00FF, "cdx": 0x00FF}
          for _s, _bl in blocks.items():
              d_ = {}
              for i in _bl:
                  rr_ = [regs_of(t) for t in ops(i)]
                  if i.mnemonic == "shufb" and len(rr_) == 4 and rr_[3] and rr_[3][0] in d_ and d_[rr_[3][0]] in INS:
                      ins_mask[i.addr] = INS[d_[rr_[3][0]]]
                  if rr_ and rr_[0] and i.mnemonic not in NO_RESULT:
                      d_[rr_[0][0]] = i.mnemonic

          def transfer(bl, live, record=None):
              live = dict(live)
              for i in reversed(bl):
                  m, o = i.mnemonic, ops(i)
                  rr = [regs_of(t) for t in o]
                  if m in ("brsl", "brasl"):
                      # a direct call: r80..r127 and r1 pass through (callee-saved); r0 is the link (defined
                      # here); the volatile registers are what the callee reads at its entry
                      try:
                          tgt = int(o[-1], 0)
                      except ValueError:
                          tgt = None
                      if tgt is not None:
                          new_ret[tgt] = new_ret.get(tgt, 0) | live.get(3, 0)
                      ent = entry_demand.get(tgt)
                      live[0] = 0
                      for r in range(2, 80):
                          live[r] = ent.get(r, 0) if ent is not None else FULL
                      # callee-saved r80..r127 pass through the call, AND are read whole where the callee saves them
                      # (stqd to its frame): the saved copy must be exact too
                      for r in range(80, 128):
                          live[r] = live.get(r, 0) | (ent.get(r, 0) if ent is not None else FULL)
                      continue
                  if m == "bi" and o and o[-1] == "$r0":
                      # a return (SPU ABI): the caller reads r1, the result r3 and the callee-saved r80..r127;
                      # r0 is the target; r2, r4..r79 are dead
                      live = {r: FULL for r in [1] + list(range(80, 128))}
                      live[3] = ret_demand.get(fs, FULL)
                      live[0] = W0
                      continue
                  if i.addr in abi_ib and m in ("bi", "bisl", "biz", "binz"):
                      # an indirect call whose arguments are known (--abi-ib): r0, r1, r2..last, r80..r127
                      last_ = abi_ib[i.addr]
                      live = {r: FULL for r in list(range(0, last_ + 1)) + list(range(80, 128))}
                      continue
                  if m in CALLS or m in ENDS:
                      # an indirect call or an exit: every register may be read by the callee / caller
                      for r in range(128):
                          live[r] = FULL
                      if m in ("bisl", "bi", "biz", "binz", "bihz", "bihnz") and rr and rr[-1]:
                          live[rr[-1][0]] = FULL
                      continue
                  dst = rr[0][0] if (rr and rr[0] and m not in NO_RESULT) else None
                  dm = live.get(dst, 0) if dst is not None else 0
                  if record is not None and dst is not None:
                      record[i.addr] = dm
                  if dst is not None:
                      live[dst] = 0
                  srcs = []          # (reg, mask)
                  if m in NO_RESULT:
                      if m in ("stqd", "stqa", "stqx", "stqr"):
                          srcs.append((rr[0][0], FULL))
                          for t in rr[1:]:
                              for r in t:
                                  srcs.append((r, W0))
                      elif m == "wrch":
                          srcs.append((rr[-1][0], W0))
                      elif m in ("brz", "brnz", "biz", "binz"):
                          srcs.append((rr[0][0], W0))
                      elif m in ("brhz", "brhnz", "bihz", "bihnz"):
                          srcs.append((rr[0][0], 0x000C))
                  elif m in ("lqd", "lqx", "lqa", "lqr"):
                      for t in rr[1:]:
                          for r in t:
                              srcs.append((r, W0))
                  elif m in ("il", "ila", "ilh", "ilhu", "fsmbi", "rdch", "rchcnt"):
                      pass
                  elif m == "iohl":
                      srcs.append((dst, word_expand(dm)))
                  elif m in ("cbd", "chd", "cwd", "cdd", "cbx", "chx", "cwx", "cdx"):
                      for t in rr[1:]:
                          for r in t:
                              srcs.append((r, W0))
                  elif m == "rotqbyi":
                      sh = int(o[2], 0) & 15
                      srcs.append((rr[1][0], rot_back(dm, sh)))
                  elif m == "rotqby":
                      srcs.append((rr[1][0], FULL if dm else 0))   # shift amount unknown statically
                      srcs.append((rr[2][0], W0 if dm else 0))
                  elif m == "shlqbyi":
                      sh = int(o[2], 0) & 31
                      srcs.append((rr[1][0], shl_back(dm, sh) if sh < 16 else 0))
                  elif m in ("rotqmbyi",):
                      sh = (-int(o[2], 0)) & 31
                      out_m = 0
                      for x in range(16):
                          if dm >> x & 1 and x - sh >= 0:
                              out_m |= 1 << (x - sh)
                      srcs.append((rr[1][0], out_m))
                  elif m == "shufb":
                      if dm:
                          if i.addr in ins_mask:   # an insertion: ra's low element into rb at the masked position
                              srcs += [(rr[1][0], ins_mask[i.addr]), (rr[2][0], dm), (rr[3][0], dm)]
                          else:
                              srcs += [(rr[1][0], FULL), (rr[2][0], FULL), (rr[3][0], dm)]
                  elif m in WORDWISE:
                      em = word_expand(dm)
                      for t in rr[1:]:
                          for r in t:
                              srcs.append((r, em))
                  else:   # unknown: conservative
                      for t in rr[1:]:
                          for r in t:
                              srcs.append((r, FULL if dm else 0))
                  for r, mk in srcs:
                      if mk:
                          live[r] = live.get(r, 0) | mk
              return live

          changed = True
          it = 0
          while changed and it < 60:
              changed = False
              it += 1
              for s in sorted(blocks, reverse=True):
                  lo = {}
                  for t in succ[s]:
                      src = exit_state() if t is None else live_in.get(t, {})
                      for r, mk in src.items():
                          lo[r] = lo.get(r, 0) | mk
                  li = transfer(blocks[s], lo)
                  if li != live_in[s]:
                      live_in[s] = li; changed = True
          # final pass: demanded mask per instruction result
          dem = {}
          for s in blocks:
              lo = {}
              for t in succ[s]:
                  src = exit_state() if t is None else live_in.get(t, {})
                  for r, mk in src.items():
                      lo[r] = lo.get(r, 0) | mk
              transfer(blocks[s], lo, dem)
          # ---- idioms
          c = collections.Counter()
          for i in body:
              m = i.mnemonic
              c["insns"] += 1
              if i.addr in dem:
                  c["results"] += 1
                  if dem[i.addr] == 0:
                      c["dead"] += 1
                  elif dem[i.addr] & ~W0 == 0:
                      c["scalar"] += 1
          # load idiom: rotqby v, q, ra right after lqd q, d(ra) [anywhere earlier in the block], v scalar
          for s, bl in blocks.items():
              lastload = {}
              for i in bl:
                  m, o = i.mnemonic, ops(i)
                  rr = [regs_of(t) for t in o]
                  if m in ("lqd", "lqx", "lqa"):
                      lastload[rr[0][0]] = i
                      c["lq"] += 1
                  if m == "rotqby" and rr[1] and rr[1][0] in lastload:
                      c["rotqby_after_lq"] += 1
                      if i.addr in dem and dem[i.addr] & ~W0 == 0:
                          c["load_idiom_scalar"] += 1
                  if m == "shufb" and len(rr) == 4:
                      c["shufb"] += 1
                  if m in ("stqd", "stqx"):
                      c["stq"] += 1
                  if m in ("stqd", "stqx") and rr[0]:
                      # store idiom: the stored quad came from a shufb whose 3rd operand is a cwd mask
                      pass
                  if dst_def := (rr[0][0] if rr and rr[0] and m not in NO_RESULT else None):
                      if m not in ("lqd", "lqx", "lqa"):
                          lastload.pop(dst_def, None)
          # store idiom: lqd q,X ; cwd m,X ; shufb q2,v,q,m ; stqd q2,X  (same block, q2 dead after the store)
          for s, bl in blocks.items():
              defs = {}
              for i in bl:
                  m, o = i.mnemonic, ops(i)
                  rr = [regs_of(t) for t in o]
                  if m in ("stqd", "stqx") and rr[0] and rr[0][0] in defs:
                      d = defs[rr[0][0]]
                      if d.mnemonic == "shufb":
                          dr = [regs_of(t) for t in ops(d)]
                          mk = defs.get(dr[3][0]) if len(dr) == 4 else None
                          if mk is not None and mk.mnemonic in ("cwd", "cwx"):
                              c["store_idiom"] += 1
                  if rr and rr[0] and m not in NO_RESULT:
                      defs[rr[0][0]] = i
          # ---- the raise plan (strict, per block): def-use inside the block, live-out from the dataflow
          MEMW = {"stqd", "stqa", "stqx", "stqr", "wrch"} | CALLS | ENDS
          for _s, _bl in blocks.items():
              lo_ = {}
              for t in succ[_s]:
                  src = exit_state() if t is None else live_in.get(t, {})
                  for r_, mk in src.items():
                      lo_[r_] = lo_.get(r_, 0) | mk
              n_ = len(_bl)
              info = []
              for i in _bl:
                  m_ = i.mnemonic; rr_ = [regs_of(t) for t in ops(i)]
                  dst_ = rr_[0][0] if rr_ and rr_[0] and m_ not in NO_RESULT else None
                  if m_ in ("stqd", "stqa", "stqx", "stqr"):
                      reads_ = [r for t in rr_ for r in t]
                  elif dst_ is not None:
                      reads_ = [r for t in rr_[1:] for r in t] + ([dst_] if m_ in ("iohl", "sfx", "cgx", "addx", "bgx") else [])
                  else:
                      reads_ = [r for t in rr_ for r in t]
                  info.append((i, m_, rr_, dst_, reads_))
              def disp_base(tok):
                  mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", tok)
                  return (int(mm.group(1), 0), int(mm.group(2))) if mm else (None, None)
              # value numbering: root = ("in", reg) for a value live into the block, ("def", k) for a
              # result we cannot express; ("const", 0) roots constants; values are (root, offset)
              sym = []
              cur = {}
              def val(r_):
                  return cur.get(r_, (("in", r_), 0))
              for k, (i, m_, rr_, dst_, reads_) in enumerate(info):
                  sym.append(dict(cur))
                  if dst_ is None:
                      continue
                  o_ = ops(i); nv = None
                  try:
                      if m_ in ("il", "ila") and len(o_) == 2:
                          v0 = int(o_[1], 0)
                          if m_ == "il" and v0 & 0x8000: v0 -= 0x10000
                          nv = (("const", 0), v0 & 0xFFFFFFFF)
                      elif m_ == "ai" and len(o_) == 3:
                          r0_, off0 = val(rr_[1][0]); v0 = int(o_[2], 0)
                          nv = (r0_, (off0 + v0) & 0xFFFFFFFF)
                      elif m_ == "ori" and len(o_) == 3 and int(o_[2], 0) == 0:
                          nv = val(rr_[1][0])
                      elif m_ == "a" and len(o_) == 3:
                          va, vb = val(rr_[1][0]), val(rr_[2][0])
                          if va[0] == ("const", 0): nv = (vb[0], (vb[1] + va[1]) & 0xFFFFFFFF)
                          elif vb[0] == ("const", 0): nv = (va[0], (va[1] + vb[1]) & 0xFFFFFFFF)
                  except ValueError:
                      nv = None
                  cur[dst_] = nv if nv is not None else (("def", k), 0)
              def addr_of(k):
                  """the address of the memory or mask instruction k, as (root, off), or None"""
                  i, m_, rr_, dst_, reads_ = info[k]; o_ = ops(i); sv = sym[k]
                  g_ = lambda r_: sv.get(r_, (("in", r_), 0))
                  if m_ in ("lqd", "stqd"):
                      d_, b_ = disp_base(o_[1])
                      if d_ is None: return None
                      r0_, off0 = g_(b_); return (r0_, (off0 + d_) & 0xFFFFFFFF)
                  if m_ in ("lqx", "stqx", "cwx"):
                      a_, b_ = g_(rr_[1][0]), g_(rr_[2][0])
                      if a_[0] == ("const", 0): return (b_[0], (b_[1] + a_[1]) & 0xFFFFFFFF)
                      if b_[0] == ("const", 0): return (a_[0], (a_[1] + b_[1]) & 0xFFFFFFFF)
                      return None
                  if m_ == "cwd":
                      r0_, off0 = g_(rr_[1][0]); return (r0_, (off0 + int(o_[2], 0)) & 0xFFFFFFFF)
                  return None
              def uses_of(k):
                  """indices reading the value defined at k (until redefined); None = escapes the block"""
                  r_ = info[k][3]; out_ = []
                  for j in range(k + 1, n_):
                      ij = info[j]
                      if ij[1] in CALLS or ij[1] in ENDS:
                          return None                       # live into a call / exit: escapes
                      if r_ in ij[4]:
                          out_.append(j)
                      if ij[3] == r_:
                          return out_
                  return None if lo_.get(r_, 0) else out_
              def disp_base(tok):
                  mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", tok)
                  return (int(mm.group(1), 0), int(mm.group(2))) if mm else (None, None)
              def redefined(r_, k0, k1):
                  return any(info[j][3] == r_ for j in range(k0 + 1, k1))
              def memw_between(k0, k1):
                  return any(info[j][1] in MEMW for j in range(k0 + 1, k1))
              for k, (i, m_, rr_, dst_, reads_) in enumerate(info):
                  if m_ in ("stqd", "stqx") and rr_[0]:
                      q2 = rr_[0][0]
                      ks = next((j for j in range(k - 1, -1, -1) if info[j][3] == q2), None)
                      if ks is None or info[ks][1] != "shufb" or len(info[ks][2]) != 4: continue
                      v_, q_, mreg = info[ks][2][1][0], info[ks][2][2][0], info[ks][2][3][0]
                      kc = next((j for j in range(ks - 1, -1, -1) if info[j][3] == mreg), None)
                      kl = next((j for j in range(ks - 1, -1, -1) if info[j][3] == q_), None)
                      if kc is None or kl is None or info[kc][1] not in ("cwd", "cwx") or info[kl][1] not in ("lqd", "lqx"): continue
                      aS, aC, aL = addr_of(k), addr_of(kc), addr_of(kl)
                      if aS is None or not (aS == aC == aL): continue
                      if memw_between(kl, k) or redefined(v_, ks, k + 1): continue
                      if len({q2, q_, mreg}) != 3 or v_ in (q_, mreg): continue
                      if uses_of(kl) != [ks] or uses_of(kc) != [ks] or uses_of(ks) != [k]: continue
                      plan[info[kl][0].addr] = ["skip"]; plan[info[kc][0].addr] = ["skip"]; plan[info[ks][0].addr] = ["skip"]
                      plan[i.addr] = ["st32", v_, [info[kl][0].addr, info[kc][0].addr, info[ks][0].addr]]   # + the group's skips
                      c["plan_st32"] += 1
                  if m_ == "rotqby" and dst_ is not None and i.addr in dem and dem[i.addr] & ~W0 == 0:
                      q_, rb_ = rr_[1][0], rr_[2][0]
                      kl = next((j for j in range(k - 1, -1, -1) if info[j][3] == q_), None)
                      if kl is None or info[kl][1] != "lqd": continue
                      dL, bL = disp_base(ops(info[kl][0])[1])
                      if dL is None or bL != rb_ or dL % 16 or redefined(bL, kl, k) or memw_between(kl, k): continue
                      if uses_of(kl) == [k] and q_ != dst_:
                          plan[info[kl][0].addr] = ["skip"]; plan[i.addr] = ["ld32", bL, dL, rb_, -1, [info[kl][0].addr]]
                          c["plan_ld32"] += 1
                      else:
                          plan[i.addr] = ["ld32", bL, dL, rb_, q_, []]
                          c["plan_ld32_keep"] += 1
          per.append((fs, prof, c))
          tot += c
          all_live_in.update(live_in)
          new_entry[fs] = live_in.get(fs, {})

      if new_entry == entry_demand and new_ret == ret_demand:
          break
      entry_demand = new_entry
      # functions reached only indirectly keep a whole r3
      ret_demand = {f: v for f, v in new_ret.items() if f not in taken}

    def pct(a_, b_):
        return 100.0 * a_ / b_ if b_ else 0.0

    lines = ["# Demanded lanes", "",
             f"- {tot['insns']} instructions, {tot['results']} with a result: {pct(tot['scalar'], tot['results']):.0f}% scalar "
             f"(only the preferred word used), {pct(tot['dead'], tot['results']):.0f}% dead",
             f"- loads: {tot['lq']} quad loads; {tot['rotqby_after_lq']} rotqby of a loaded quad, "
             f"{tot['load_idiom_scalar']} of them scalar -> a 32-bit load each",
             f"- stores: {tot['stq']} quad stores; {tot['store_idiom']} are the lqd/cwd/shufb/stqd insertion -> a 32-bit store each",
             f"- shufb: {tot['shufb']}",
             "", "## By function (profile share first)", "",
             "| function | self % | insns | scalar results | load idioms | store idioms |", "|---|---|---|---|---|---|"]
    for fs, prof, c in sorted(per, key=lambda x: -x[1])[:30]:
        lines.append(f"| 0x{fs:05X} | {prof:.2f} | {c['insns']} | {pct(c['scalar'], c['results']):.0f}% | "
                     f"{c['load_idiom_scalar']}/{c['rotqby_after_lq']} | {c['store_idiom']} |")
    open(os.path.join(out, "DEMAND.md"), "w").write("\n".join(lines) + "\n")
    if a.dispatch_targets:
        tg = [int(x, 0) for x in a.dispatch_targets.split(",") if x]
        missing = [hex(t) for t in tg if t not in all_live_in]
        live_any = collections.Counter()
        for t in tg:
            for r_, mk in all_live_in.get(t, {r: FULL for r in range(128)}).items():
                if mk:
                    live_any[r_] += 1
        dead = [r for r in range(128) if not live_any[r]]
        # per target: the registers that target never reads before writing them (the replay compares a
        # "-@" segment's end registers with this set left out for the target the segment ended at)
        with open(os.path.join(out, "dead_at_target.txt"), "w") as fo:
            for t in sorted(tg):
                li = all_live_in.get(t)
                if li is None:
                    continue
                abi_dead = set(range(max(abi_ib.values()) + 1, 80)) if abi_ib else set()
                dd = sorted(set(r for r in range(128) if not li.get(r, 0)) | abi_dead)
                fo.write(f"0x{t:X}:" + ",".join(str(r) for r in dd) + "\n")
                print(f"  0x{t:05X}: {len(dd)} dead")
        print(f"dispatch targets: {len(tg)} ({len(missing)} not block leaders, taken as reading everything: {missing[:8]})")
        print(f"registers no target reads (dead at a dispatch): {len(dead)}: " + ",".join(str(r) for r in dead))
        open(os.path.join(out, "dead_at_dispatch.txt"), "w").write(",".join(str(r) for r in dead) + "\n")
    import json
    json.dump({f"0x{k:X}": v for k, v in sorted(plan.items())}, open(os.path.join(out, "raise_plan.json"), "w"), indent=0)
    print(f"raise plan: {tot['plan_st32']} 32-bit stores, {tot['plan_ld32']} 32-bit loads (quad load dropped), "
          f"{tot['plan_ld32_keep']} (quad load kept) -> {os.path.join(out, 'raise_plan.json')}")
    print("\n".join(lines[:6]))


if __name__ == "__main__":
    main()
