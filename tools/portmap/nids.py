"""NID -> name for the PS3 system functions a lifted game imports.
   NID = little-endian u32 of the first 4 bytes of SHA-1(name + the PS3 NID suffix).
   Names come from the engine's sources (every identifier that looks like a system API) and from the
   "/* NID: 0x... */" comments above declarations; a NID left unnamed is reported as such."""
import hashlib, os, re, struct, sys

SUFFIX = bytes.fromhex('6759659904250490566427499489741A')

def nid(name):
    return struct.unpack('<I', hashlib.sha1(name.encode() + SUFFIX).digest()[:4])[0]

API = re.compile(r'\b((?:cell|sys|_sys|sce|_cell|_sce)[A-Za-z0-9_]{2,})\b')

def names_from(root):
    names, comments = set(), {}
    for d, _, fs in os.walk(root):
        for f in fs:
            if not f.endswith(('.c', '.h', '.cpp', '.hpp', '.inc', '.txt', '.md')): continue
            try: t = open(os.path.join(d, f), errors='replace').read()
            except OSError: continue
            names.update(API.findall(t))
            for m in re.finditer(r'NID:\s*0x([0-9A-Fa-f]{8})\s*\*/\s*\n[^\n(]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(', t):
                comments[int(m.group(1), 16)] = m.group(2)
    return names, comments

def table(roots):
    t = {}
    for r in roots:
        names, comments = names_from(r)
        for n in names: t.setdefault(nid(n), n)
        for k, n in comments.items(): t.setdefault(k, n)
    return t

if __name__ == '__main__':
    t = table(sys.argv[1:])
    print(len(t), 'names'); print(hex(nid('cellAudioInit')), t.get(0x0B168F92))
