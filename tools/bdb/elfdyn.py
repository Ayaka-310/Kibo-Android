#!/usr/bin/env python3
"""手工解析 ELF64（arm64）动态导出表，不依赖 readelf。

手机包的 section header / hash 表可能被工具动过，所以这里只信任：
  ELF header -> program headers(PT_LOAD/PT_DYNAMIC) -> .dynamic
  -> DT_SYMTAB / DT_STRTAB / DT_HASH / DT_GNU_HASH / DT_STRSZ
符号个数取三种来源的**最大值**并明确报出差异：
  DT_HASH.nchain / DT_GNU_HASH 桶+链 / .dynsym 段头 size/entsize
"""
import struct
import sys

PT_LOAD, PT_DYNAMIC = 1, 2
DT_NULL, DT_HASH, DT_STRTAB, DT_SYMTAB, DT_STRSZ, DT_SYMENT = 0, 4, 5, 6, 10, 11
DT_GNU_HASH = 0x6FFFFEF5
STT_FUNC, STT_OBJECT = 2, 1


class ElfError(Exception):
    pass


def parse(path: str) -> dict:
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"\x7fELF" or data[4] != 2:
        raise ElfError("not ELF64")
    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from(
        "<HHIQQQIHHHHHH", data, 16)
    res = {"path": path, "size": len(data), "machine": e_machine, "phnum": e_phnum,
           "warnings": [], "sections": {}}
    loads = []
    dyn_ph = None
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = struct.unpack_from("<I", data, off)[0]
        p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<QQQQQQ", data, off + 8)
        if p_type == PT_LOAD:
            loads.append((p_vaddr, p_offset, p_filesz, p_memsz))
        elif p_type == PT_DYNAMIC:
            dyn_ph = (p_offset, p_filesz)
    res["loads"] = loads
    if not loads:
        raise ElfError("no PT_LOAD")
    if not dyn_ph:
        raise ElfError("no PT_DYNAMIC")

    def v2o(vaddr):
        for va, po, fsz, _ in loads:
            if va <= vaddr < va + fsz:
                return po + (vaddr - va)
        return None

    dyn_off, dyn_sz = dyn_ph
    dyn = {}
    for i in range(dyn_sz // 16):
        tag, val = struct.unpack_from("<QQ", data, dyn_off + i * 16)
        if tag == DT_NULL:
            break
        dyn.setdefault(tag, val)
    res["dynamic"] = dyn
    for need in (DT_STRTAB, DT_SYMTAB):
        if need not in dyn:
            raise ElfError("missing dynamic tag 0x%x" % need)
    strtab_o = v2o(dyn[DT_STRTAB])
    symtab_o = v2o(dyn[DT_SYMTAB])
    if strtab_o is None or symtab_o is None:
        raise ElfError("dyn strtab/symtab vaddr not in PT_LOAD")
    res["strtab_off"] = strtab_o
    res["symtab_off"] = symtab_o

    # --- section headers（只做交叉核对，不作为唯一依据）
    if e_shoff and e_shnum and e_shoff + e_shnum * e_shentsize <= len(data):
        try:
            sh = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize)
                  for i in range(e_shnum)]
            shstr_off = sh[e_shstrndx][4]

            def shname(n):
                e = data.find(b"\x00", shstr_off + n)
                return data[shstr_off + n:e].decode("utf-8", "replace")

            for (nm, typ, flg, addr, off, size, link, info, align, ent) in sh:
                n = shname(nm)
                if n in (".dynsym", ".dynstr", ".hash", ".gnu.hash"):
                    res["sections"][n] = {"offset": off, "size": size,
                                          "entsize": ent, "addr": addr}
            res["has_section_headers"] = True
        except (struct.error, IndexError):
            res["warnings"].append("section header 解析失败")
            res["has_section_headers"] = False
    else:
        res["has_section_headers"] = False
        res["warnings"].append("无可用 section header（可能被抹掉）")

    # --- 符号个数候选
    counts = {}
    if DT_HASH in dyn:
        h_off = v2o(dyn[DT_HASH])
        if h_off is not None:
            nbucket, nchain = struct.unpack_from("<II", data, h_off)
            counts["DT_HASH"] = nchain
            res["hash"] = {"type": "DT_HASH", "nbucket": nbucket, "nchain": nchain}
    if DT_GNU_HASH in dyn:
        g_off = v2o(dyn[DT_GNU_HASH])
        if g_off is not None:
            nbuckets, symoffset, bloom_size, bloom_shift = struct.unpack_from("<IIII", data, g_off)
            res["gnu_hash"] = {"nbuckets": nbuckets, "symoffset": symoffset,
                               "bloom_size": bloom_size}
            buckets_off = g_off + 16 + bloom_size * 8
            buckets = struct.unpack_from("<%dI" % nbuckets, data, buckets_off)
            chain_off = buckets_off + nbuckets * 4
            maxsym = symoffset
            for b in buckets:
                if b < symoffset:
                    continue
                i = b
                while True:
                    c_off = chain_off + (i - symoffset) * 4
                    if c_off + 4 > len(data):
                        raise ElfError("gnu_hash chain out of file")
                    if struct.unpack_from("<I", data, c_off)[0] & 1:
                        break
                    i += 1
                maxsym = max(maxsym, i + 1)
            counts["DT_GNU_HASH"] = maxsym
    ds = res["sections"].get(".dynsym")
    if ds and ds["entsize"]:
        counts[".dynsym"] = ds["size"] // ds["entsize"]
    if not counts:
        raise ElfError("cannot derive symbol count (no hash / no section header)")
    n_syms = max(counts.values())
    res["sym_count_sources"] = counts
    res["sym_count_spread"] = n_syms - min(counts.values())
    if res["sym_count_spread"] > 0:
        res["warnings"].append("符号数来源不一致: %s -> 取最大 %d"
                               % (counts, n_syms))
    res["n_syms"] = n_syms

    strsz = dyn.get(DT_STRSZ, 0)
    if strtab_o + strsz > len(data):
        res["warnings"].append("DT_STRSZ 越界")
        strsz = max(0, len(data) - strtab_o)
    strtab = data[strtab_o:strtab_o + strsz]
    res["strtab_size"] = strsz

    def getstr(o):
        if o >= len(strtab):
            return ""
        e = strtab.find(b"\x00", o)
        return strtab[o:e if e >= 0 else len(strtab)].decode("utf-8", "replace")

    syms = []
    for i in range(n_syms):
        s_off = symtab_o + i * 24
        if s_off + 24 > len(data):
            res["warnings"].append("dynsym 在索引 %d 处越界" % i)
            break
        st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from(
            "<IBBHQQ", data, s_off)
        name = getstr(st_name)
        if not name:
            continue
        syms.append({"idx": i, "name": name, "info": st_info, "shndx": st_shndx,
                     "value": st_value, "size": st_size})
    res["syms"] = syms
    res["n_named"] = len(syms)
    types = {}
    for s in syms:
        t = s["info"] & 0xF
        types[t] = types.get(t, 0) + 1
    res["type_hist"] = types
    res["n_defined"] = sum(1 for s in syms if s["shndx"] != 0)
    res["n_undefined"] = len(syms) - res["n_defined"]
    res["defined_funcs"] = [s["name"] for s in syms
                            if s["shndx"] != 0 and (s["info"] & 0xF) == STT_FUNC]
    res["defined_il2cpp"] = [s["name"] for s in syms
                             if s["shndx"] != 0 and s["name"].startswith("il2cpp_")]
    res["named_il2cpp"] = [s["name"] for s in syms if "il2cpp_" in s["name"]]
    res["strtab_il2cpp_count"] = strtab.count(b"il2cpp_")
    res["sample_names"] = [s["name"] for s in syms[:8]]
    return res


def _main(argv):
    for p in argv[1:]:
        try:
            r = parse(p)
        except ElfError as e:
            print("%s: ERROR %s" % (p, e))
            continue
        print("== %s  (%.1f MB)" % (r["path"], r["size"] / 1e6))
        print("  syms=%d named=%d defined=%d undefined=%d"
              % (r["n_syms"], r["n_named"], r["n_defined"], r["n_undefined"]))
        print("  defined_funcs=%d  il2cpp_导出=%d  strtab 里 il2cpp_=%d"
              % (len(r["defined_funcs"]), len(r["defined_il2cpp"]),
                 r["strtab_il2cpp_count"]))
        print("  counts=%s" % (r["sym_count_sources"],))
        print("  type_hist=%s" % (r["type_hist"],))
        print("  样例=%s" % (r["sample_names"],))
        for w in r["warnings"]:
            print("  WARN", w)
    return 0


if __name__ == "__main__":
    sys.exit(_main(sys.argv))
