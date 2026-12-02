"""Static call graph of a lifted PPU module (ppu_recomp_*.cpp) -> JSON.
   funcs: addr -> {file, lines, callees[], icalls, stub_nid?}
   A function whose body is `ps3_hle_call(0xNID, ctx); return; /* import stub */` is the entry of a system
   function (the NID names it, tools/portmap/nids.py). ppu_icall_inl(ctx) is an indirect call (a virtual method,
   a function pointer): its targets are not known statically.
   usage: callgraph.py <recompiled dir> <out.json>"""
import glob, json, os, re, sys

DEF = re.compile(r'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{')
CALL = re.compile(r'\bfunc_([0-9A-F]{8})\(ctx\)')
STUB = re.compile(r'ps3_hle_call\(0x([0-9A-Fa-f]+)u, ctx\); return;\s*/\* import stub \*/')

def scan(src_dir):
    funcs = {}
    for path in sorted(glob.glob(os.path.join(src_dir, 'ppu_recomp_*.cpp'))):
        cur = None; fname = os.path.basename(path)
        with open(path, errors='replace') as f:
            for line in f:
                m = DEF.match(line)
                if m:
                    cur = {'file': fname, 'lines': 0, 'callees': set(), 'icalls': 0}
                    funcs[m.group(1)] = cur
                    continue
                if cur is None: continue
                if line.startswith('}'):
                    cur = None; continue
                cur['lines'] += 1
                if 'func_' in line:
                    for c in CALL.findall(line): cur['callees'].add(c)
                if 'ppu_icall_inl(ctx)' in line: cur['icalls'] += line.count('ppu_icall_inl(ctx)')
                if 'import stub' in line:
                    s = STUB.search(line)
                    if s: cur['stub_nid'] = int(s.group(1), 16)
    for a, f in funcs.items():
        f['callees'] = sorted(c for c in f['callees'] if c != a)
    return funcs

if __name__ == '__main__':
    funcs = scan(sys.argv[1])
    json.dump(funcs, open(sys.argv[2], 'w'))
    n_stub = sum('stub_nid' in f for f in funcs.values())
    print(f'{len(funcs)} functions, {n_stub} import stubs, {sum(len(f["callees"]) for f in funcs.values())} direct call edges, '
          f'{sum(f["icalls"] for f in funcs.values())} indirect call sites')
