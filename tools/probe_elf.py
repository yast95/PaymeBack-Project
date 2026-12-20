import struct, sys
from pathlib import Path
p = Path(sys.argv[1])
d = p.read_bytes()
u16 = lambda o: struct.unpack_from("<H", d, o)[0]
u32 = lambda o: struct.unpack_from("<I", d, o)[0]
u64 = lambda o: struct.unpack_from("<Q", d, o)[0]
shoff = u64(0x28); shentsize = u16(0x3a); shnum = u16(0x3c); shstrndx = u16(0x3e)
S = []
for i in range(shnum):
    b = shoff + i * shentsize
    S.append(dict(no=u32(b), ty=u32(b + 4), addr=u64(b + 0x10), off=u64(b + 0x18), sz=u64(b + 0x20), link=u32(b + 0x28), ent=u64(b + 0x38)))
shstr = S[shstrndx]; sd = d[shstr["off"]:shstr["off"] + shstr["sz"]]
for s in S:
    e = sd.find(b"\0", s["no"]); s["name"] = sd[s["no"]:e].decode()
for s in S:
    if s["name"] in (".init_array", ".dynamic", ".rela.dyn", ".rela.plt", ".text"):
        print(s["name"], hex(s["addr"]), s["sz"], s["ty"])
def cstr(strs, o):
    e = strs.find(b"\0", o); return strs[o:e]
dyn = [s for s in S if s["ty"] == 6][0]
dstr = S[dyn["link"]]; ds = d[dstr["off"]:dstr["off"] + dstr["sz"]]
tags = {}
off = dyn["off"]; end = off + dyn["sz"]
while off + 16 <= end:
    t, v = struct.unpack_from("<qQ", d, off); off += 16
    if t == 0: break
    tags.setdefault(t, []).append(v)
names = {1: "NEEDED", 5: "STRTAB", 6: "SYMTAB", 7: "RELA", 8: "RELASZ", 9: "RELAENT", 10: "STRSZ", 12: "INIT", 13: "FINI", 25: "INIT_ARRAY", 27: "INIT_ARRAYSZ", 23: "JMPREL", 2: "PLTRELSZ", 20: "PLTREL", 3: "PLTGOT", 4: "HASH", 0x6ffffef5: "GNU_HASH", 0x6ffffff9: "RELACOUNT", 0x6ffffffb: "FLAGS_1", 0x6ffffff0: "VERSYM", 0x6ffffffe: "VERNEED", 30: "FLAGS"}
for t, v in tags.items():
    nm = names.get(t, hex(t))
    if nm == "NEEDED":
        for x in v: print("NEEDED", cstr(ds, x).decode())
    else: print(nm, [hex(x) for x in v])
sym = next(s for s in S if s["ty"] in (11, 2)); strs = d[S[sym["link"]]["off"]:][:S[sym["link"]]["sz"]]
nt = sym["sz"] // 24
exports = {}; imports = []
for i in range(nt):
    b = sym["off"] + i * 24
    st_name = u32(b); st_info = d[b + 4]; st_shndx = u16(b + 6); st_value = u64(b + 8)
    nm = cstr(strs, st_name).decode("utf-8", "replace")
    if not nm: continue
    if st_shndx == 0: imports.append(nm)
    else: exports[nm] = st_value
print("imports", len(set(imports)), "exports", len(exports))
keys = [k for k in exports if any(x in k for x in ("ANativeActivity", "ALooper", "GameActivity", "initialize", "onCreate", "JNI_OnLoad", "Java_", "AInput", "AWindow", "android_app", "main"))]
print("interesting exports:", keys)
print("sample imports:", sorted(set(imports))[:80])
