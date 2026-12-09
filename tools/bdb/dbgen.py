#!/usr/bin/env python3
"""dbgen —— 从 Il2CppDumper 的 script.json + dump.cs 生成"名字库"。

运行期只写名字，由名字库解析成 RVA/offset：
  method: "Namespace.Class::Method(argc)" -> rva
  field : "Namespace.Class::field"        -> offset (+ 类型 + 静态/实例)

用法：
  python3 tools/bdb/dbgen.py build --pkg cn            # 单个包
  python3 tools/bdb/dbgen.py build-all                 # 三个包
  python3 tools/bdb/dbgen.py verify --pkg cn
  python3 tools/bdb/dbgen.py compare                   # 三服差异报告
  python3 tools/bdb/dbgen.py get --pkg cn --method "Lens.Foo::Bar(2)"
  python3 tools/bdb/dbgen.py elf                       # libil2cpp.so 导出检查
  python3 tools/bdb/dbgen.py info --pkg cn
"""
import argparse
import gzip
import hashlib
import json
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import dumpcs
import jsonscan
from kdb import (CF_DUPNAME, FLD, MF_ABSTRACT, MF_DUP, MF_INST, MF_STATIC,
                 MF_VIRTUAL, MTH, Reader, Writer, fnv16, normalize_type)

GEN_VERSION = "bdb-1"
SRC_ROOT = "/storage/emulated/0/蓝原"
_HERE = os.path.dirname(os.path.abspath(__file__))
OUT_ROOT = os.path.join(os.path.dirname(os.path.dirname(_HERE)), "build", "name-db")

# 输出按"构建"分组：官服与 B 服 dump 逐字节相同 -> 共用 cn 一套；国际服单独一套。
BUILDS = {
    "cn": {
        "dump": "com.manjuu.promilia",
        "packages": ["com.manjuu.promilia", "com.manjuu.promilia.bilibili"],
        "note": "官服 + B 服：dump 逐字节相同，共用一套名字库",
    },
    "intl": {
        "dump": "com.jimi.azurpromilia",
        "packages": ["com.jimi.azurpromilia"],
        "note": "国际服：另一套构建",
    },
}
ALIASES = {"cn": "cn", "bili": "cn", "intl": "intl"}
PKG_TO_BUILD = {p: b for b, s in BUILDS.items() for p in s["packages"]}


def resolve_build(name):
    """包名 / 旧别名 / build 名 -> build 名。"""
    if name in BUILDS:
        return name
    if name in ALIASES:
        return ALIASES[name]
    if name in PKG_TO_BUILD:
        return PKG_TO_BUILD[name]
    return name


def _now():
    return time.strftime("%Y-%m-%dT%H:%M:%S%z")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 22)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return 0.0


def _say(msg):
    sys.stderr.write(msg + "\n")
    sys.stderr.flush()


# ---------------------------------------------------------------- build
def build(build_name, src=None, out=None, from_dumpcs=False, write_json=True, quiet=False):
    t0 = time.time()
    build_name = resolve_build(build_name)
    spec = BUILDS.get(build_name, {"dump": build_name, "packages": [build_name], "note": ""})
    src = src or os.path.join(SRC_ROOT, spec["dump"])
    out = out or os.path.join(OUT_ROOT, build_name)
    os.makedirs(out, exist_ok=True)
    script = os.path.join(src, "script.json")
    dump = os.path.join(src, "dump.cs")
    has_script = os.path.isfile(script) and not from_dumpcs
    if not os.path.isfile(dump):
        raise SystemExit("缺少 dump.cs: %s" % dump)
    if not has_script:
        _say("[warn] 无 script.json（或 --from-dumpcs），退化为 dump.cs only 模式")

    inputs = {}
    for p in (script, dump):
        if os.path.isfile(p):
            inputs[os.path.basename(p)] = {"size": os.path.getsize(p),
                                           "sha256": sha256_file(p)}
    t_hash = time.time() - t0

    raw_methods = []
    slots = []
    t_script = 0.0
    if has_script:
        t1 = time.time()
        raw_methods, slots, _sstats = jsonscan.parse_script_json(script, want_slots=True)
        t_script = time.time() - t1
        if not quiet:
            _say("[script.json] ScriptMethod=%d  ScriptMetadataMethod=%d  (%.1fs)"
                 % (len(raw_methods), len(slots), t_script))

    t1 = time.time()
    dc = dumpcs.parse(dump)
    t_dump = time.time() - t1
    dclasses = dc["classes"]
    images = dc["images"]
    if not quiet:
        _say("[dump.cs] 类=%d 行=%d  (%.1fs)" % (len(dclasses), dc["lines"], t_dump))

    if not has_script:
        raw_methods = _methods_from_dumpcs(dclasses)

    by_type = {}
    for t, meth, argc, rva, tsig in raw_methods:
        by_type.setdefault(t, []).append((meth, argc, rva, tsig))

    cls_names = set(dclasses) | set(by_type)
    classes = sorted(cls_names)

    def_idx = {}
    def_argc = {}
    for cname, c in dclasses.items():
        for (mname, argc, rva, fl) in c["methods"]:
            def_idx.setdefault((cname, mname, argc), (rva, fl))
            def_argc.setdefault((cname, mname), set()).add(argc)

    n_methods = 0
    dup_keys = 0
    recs_m = []
    recs_f = []
    recs_c = []
    match_flags = 0
    unmatched_types = 0
    argc_checked = 0
    argc_diff = 0
    for cname in classes:
        c = dclasses.get(cname)
        if c is None:
            unmatched_types += 1
            flags, image = 0, 255
        else:
            flags, image = c["flags"], dumpcs.image_of(c["tdi"], images)
        ml = by_type.get(cname)
        first_m = n_methods
        cnt_m = 0
        inst = MF_INST if "<" in cname else 0
        if ml:
            seen = {}
            for (meth, argc, rva, tsig) in ml:
                seen.setdefault((meth, argc), []).append(rva)
            ml.sort(key=lambda x: (x[0], x[1], x[2]))
            last = None
            for (meth, argc, rva, tsig) in ml:
                fl = inst
                d = def_idx.get((cname, meth, argc))
                if d is not None:
                    fl |= d[1] & (MF_STATIC | MF_VIRTUAL | MF_ABSTRACT)
                    match_flags += 1
                sh = fnv16(tsig.encode()) if tsig else 0
                key = (meth, argc)
                if len(seen[key]) > 1:
                    fl |= MF_DUP
                    if last != key:
                        dup_keys += 1
                last = key
                recs_m.append((meth, rva, argc, fl, sh))
                cnt_m += 1
                dk = (cname, meth)
                if dk in def_argc:
                    argc_checked += 1
                    if argc not in def_argc[dk]:
                        argc_diff += 1
        n_methods += cnt_m
        first_f = len(recs_f)
        cnt_f = 0
        if c is not None and c["fields"]:
            best = {}
            for (fname, ftype, off, ffl) in c["fields"]:
                prev = best.get(fname)
                if prev is None or (prev[1] < 0 <= off):
                    best[fname] = (ftype, off, ffl)
            for fname in sorted(best):
                ftype, off, ffl = best[fname]
                recs_f.append((fname, ftype, off, ffl))
                cnt_f += 1
        recs_c.append((cname, flags, image, first_m, cnt_m, first_f, cnt_f))

    dup_class_names = sum(1 for c in dclasses.values() if c["flags"] & CF_DUPNAME)
    meta = {
        "generator": GEN_VERSION,
        "build": build_name,
        "packages": spec["packages"],
        "note": spec["note"],
        "generated": _now(),
        "source": src,
        "inputs": inputs,
        "mode": "script.json+dump.cs" if has_script else "dump.cs only",
        "counts": {"classes": len(recs_c), "methods": len(recs_m), "fields": len(recs_f)},
        "class_flags": {"abstract": 1, "sealed": 2, "valuetype": 4, "interface": 8,
                        "enum": 16, "static": 32, "from_dump": 64},
        "method_flags": {"static": 1, "virtual": 2, "abstract": 4, "dup": 8, "inst": 16},
        "field_flags": {"static": 1, "const": 2, "readonly": 4, "offset_valid": 8,
                        "thread_static": 16},
        "key_format": {"method": "Namespace.Class::Method(argc)", "field": "Namespace.Class::field"},
        "unmatched_types": unmatched_types,
        "dup_class_names": dup_class_names,
        "argc_check": {"checked_vs_dumpcs": argc_checked, "argc_mismatch": argc_diff},
        "dup_method_keys": dup_keys,
        "flag_matched_methods": match_flags,
        "timing_s": {"hash": round(t_hash, 1), "script_json": round(t_script, 1),
                     "dump_cs": round(t_dump, 1), "total": round(time.time() - t0, 1)},
        "peak_rss_mb": round(_rss_mb(), 1),
    }
    meta_bytes = json.dumps(meta, ensure_ascii=False, separators=(",", ":")).encode()
    body = Writer().build(recs_c, recs_m, recs_f, meta_bytes)
    kdb_path = os.path.join(out, "name.kdb")
    with open(kdb_path, "wb") as f:
        f.write(body)

    json_path = None
    if write_json:
        json_path = os.path.join(out, "names.json.gz")
        _write_json_gz(json_path, build_name, meta, recs_c, recs_m, recs_f)

    selftest = _selftest(kdb_path, recs_c, recs_m, recs_f, def_idx, slots, by_type)
    meta["selftest"] = selftest
    meta["files"] = {"name.kdb": os.path.getsize(kdb_path)}
    if json_path:
        meta["files"]["names.json.gz"] = os.path.getsize(json_path)
    with open(os.path.join(out, "meta.json"), "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=1)

    if not quiet:
        _say("[db] %s classes=%d methods=%d fields=%d" % (build_name, len(recs_c), len(recs_m), len(recs_f)))
        _say("[db] kdb=%.2fMB json.gz=%.2fMB  peak_rss=%.0fMB  total=%.0fs"
             % (os.path.getsize(kdb_path) / 1e6,
                (os.path.getsize(json_path) / 1e6) if json_path else 0,
                _rss_mb(), time.time() - t0))
        _say("[self] %s" % json.dumps(selftest, ensure_ascii=False))
    return {"build": build_name, "out": out, "kdb": kdb_path, "json": json_path,
            "meta": meta, "selftest": selftest}


def _methods_from_dumpcs(dclasses):
    """退化模式：dump.cs 的 // RVA 行 + GenericInstMethod 实例化块。"""
    known = set(dclasses)
    out = []
    for cname, c in dclasses.items():
        for (mname, argc, rva, fl) in c["methods"]:
            if rva > 0:
                out.append((cname, mname, argc, rva, ""))
        for (q, rva) in c["inst"]:
            if rva <= 0:
                continue
            if q.endswith("..ctor"):
                t, m = q[:-7], ".ctor"
            elif "." in q:
                t, m = q.rsplit(".", 1)
            else:
                continue
            seg = t.split(".")
            while seg and ".".join(seg) not in known:
                m = seg.pop() + "." + m
                t = ".".join(seg)
            if t not in known:
                continue
            argc = 0
            for (dn, da, _dr, _df) in dclasses[t]["methods"]:
                if dn == m:
                    argc = da
                    break
            out.append((t, m, argc, rva, ""))
    return out


def _write_json_gz(path, build_name, meta, recs_c, recs_m, recs_f):
    with gzip.open(path, "wt", encoding="utf-8", compresslevel=9) as f:
        f.write('{"build":%s,"packages":%s,"generated":%s,"counts":%s,\n"classes":{'
                % (json.dumps(build_name), json.dumps(meta.get("packages", [])),
                   json.dumps(meta["generated"]),
                   json.dumps(meta["counts"], separators=(",", ":"))))
        first = True
        for (name, flags, image, mf, mc, ff, fc) in recs_c:
            if not first:
                f.write(",")
            first = False
            f.write("%s:[%d,%d,%d,%d]" % (json.dumps(name), flags, image, mc, fc))
        f.write('},\n"methods":{')
        first = True
        for (name, flags, image, mf, mc, ff, fc) in recs_c:
            for i in range(mf, mf + mc):
                mname, rva, argc, mflags, sh = recs_m[i]
                if not first:
                    f.write(",")
                first = False
                f.write("%s:%d" % (json.dumps("%s::%s(%d)" % (name, mname, argc)), rva))
        f.write('},\n"field_meta":{')
        first = True
        for (name, flags, image, mf, mc, ff, fc) in recs_c:
            for i in range(ff, ff + fc):
                fname, ftype, off, ffl = recs_f[i]
                if not first:
                    f.write(",")
                first = False
                f.write("%s:[%d,%s,%d]" % (json.dumps("%s::%s" % (name, fname)),
                                           off, json.dumps(ftype), ffl))
        f.write('}}\n')
    return path


def _selftest(kdb_path, recs_c, recs_m, recs_f, def_idx, slots, by_type, n=3000):
    r = Reader(open(kdb_path, "rb").read())
    res = {"counts_ok": (r.n_classes == len(recs_c) and r.n_methods == len(recs_m)
                         and r.n_fields == len(recs_f)), "lookup": 0, "lookup_bad": 0}
    def same_key_rvas(cname, mf, mc, idx):
        """同名同类同 argc 的重载/实例化可能有多条记录，返回其全部 RVA。"""
        mname, rva, argc = recs_m[idx][0], recs_m[idx][1], recs_m[idx][2]
        out = []
        for i in range(mf, mf + mc):
            if recs_m[i][0] == mname and recs_m[i][2] == argc:
                out.append(recs_m[i][1])
        return out

    rnd = random.Random(1234)
    for _ in range(n):
        ci = rnd.randrange(len(recs_c))
        cname = recs_c[ci][0]
        mf, mc = recs_c[ci][3], recs_c[ci][4]
        if not mc:
            continue
        mi = rnd.randrange(mf, mf + mc)
        mname, rva, argc = recs_m[mi][0], recs_m[mi][1], recs_m[mi][2]
        got = r.find_method(cname, mname, argc)
        res["lookup"] += 1
        if got is None or got[0] not in same_key_rvas(cname, mf, mc, mi):
            res["lookup_bad"] += 1
    chk = miss = bad = 0
    for _ in range(n):
        ci = rnd.randrange(len(recs_c))
        cname = recs_c[ci][0]
        mf, mc = recs_c[ci][3], recs_c[ci][4]
        if not mc:
            continue
        mi = rnd.randrange(mf, mf + mc)
        mname, rva, argc = recs_m[mi][0], recs_m[mi][1], recs_m[mi][2]
        allr = same_key_rvas(cname, mf, mc, mi)
        if len(allr) > 1:
            continue
        d = def_idx.get((cname, mname, argc))
        if d is None or d[0] <= 0:
            miss += 1
            continue
        chk += 1
        if d[0] != rva:
            bad += 1
    res["vs_dumpcs_rva_checked"] = chk
    res["vs_dumpcs_rva_mismatch"] = bad
    ok = bd = 0
    if slots:
        by_full = {}
        for (t, ml) in by_type.items():
            for (meth, argc, rva, tsig) in ml:
                by_full.setdefault("%s.%s" % (t, meth), []).append(rva)
        cand = [s for s in slots if s[1] and s[2] and s[0].startswith("Method$")]
        rnd.shuffle(cand)
        for (full, addr, maddr) in cand[:n]:
            key = full[len("Method$"):].split("(")[0]
            t, _, m = key.rpartition(".")
            lst = by_full.get("%s.%s" % (t, m))
            if not lst:
                continue
            ok += 1
            if maddr not in lst:
                bd += 1
    res["vs_metadata_slots_checked"] = ok
    res["vs_metadata_slots_mismatch"] = bd
    fres = fbad = 0
    for _ in range(min(n, len(recs_f) or 1)):
        ci = rnd.randrange(len(recs_c))
        cname = recs_c[ci][0]
        ff, fc = recs_c[ci][5], recs_c[ci][6]
        if not fc:
            continue
        fname, ftype, off, ffl = recs_f[rnd.randrange(ff, ff + fc)]
        got = r.find_field(cname, fname)
        fres += 1
        if got is None or got[0] != off or got[2] != ftype:
            fbad += 1
    res["field_lookup"] = fres
    res["field_lookup_bad"] = fbad
    res["ok"] = bool(res["counts_ok"] and res["lookup_bad"] == 0 and res["field_lookup_bad"] == 0
                     and res["vs_dumpcs_rva_mismatch"] == 0)
    return res


# ---------------------------------------------------------------- manifest
def write_manifest(out=None):
    """写 package -> build 映射表：运行期按包名选 kdb。"""
    out = out or OUT_ROOT
    man = {"generator": GEN_VERSION, "generated": _now(),
           "builds": {}, "packages": {}}
    for b, spec in BUILDS.items():
        mp = os.path.join(out, b, "meta.json")
        if not os.path.isfile(mp):
            continue
        m = json.load(open(mp, encoding="utf-8"))
        kp = os.path.join(out, b, "name.kdb")
        man["builds"][b] = {
            "dump": spec["dump"],
            "note": spec["note"],
            "packages": spec["packages"],
            "counts": m.get("counts", {}),
            "inputs": m.get("inputs", {}),
            "files": m.get("files", {}),
            "kdb": "%s/name.kdb" % b,
            "kdb_sha256": sha256_file(kp) if os.path.isfile(kp) else None,
            "selftest_ok": (m.get("selftest") or {}).get("ok", False),
        }
        for p in spec["packages"]:
            man["packages"][p] = b
    path = os.path.join(out, "packages.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(man, f, ensure_ascii=False, indent=1)
    return path


# ---------------------------------------------------------------- 查表
def _open(build_name, out=None):
    out = out or OUT_ROOT
    build_name = resolve_build(build_name)
    p = os.path.join(out, build_name, "name.kdb")
    if not os.path.isfile(p):
        raise SystemExit("未生成: %s（先跑 build --build %s）" % (p, build_name))
    return Reader(open(p, "rb").read())


def cmd_get(args):
    r = _open(args.pkg, args.out)
    if args.method:
        key = args.method
        t, _, rest = key.partition("::")
        m, _, tail = rest.partition("(")
        argc = int(tail.split(")")[0]) if tail else -1
        got = r.find_method(t, m, argc)
        print(json.dumps({"key": key, "rva": got[0] if got else None,
                          "argc": got[1] if got else None, "flags": got[2] if got else None,
                          "sighash": got[3] if got else None}, ensure_ascii=False))
        return 0 if got else 1
    if args.field:
        t, _, f = args.field.partition("::")
        got = r.find_field(t, f)
        print(json.dumps({"key": args.field, "offset": got[0] if got else None,
                          "flags": got[1] if got else None,
                          "type": got[2] if got else None}, ensure_ascii=False))
        return 0 if got else 1
    if args.cls:
        ci = r.find_class(args.cls)
        print(json.dumps({"class": args.cls, "found": ci >= 0}, ensure_ascii=False))
        return 0 if ci >= 0 else 1
    print("需要 --method / --field / --cls")
    return 2


def cmd_info(args):
    r = _open(args.pkg, args.out)
    print(json.dumps(json.loads(r.meta), ensure_ascii=False, indent=1))
    shown = 0
    for ci in range(r.n_classes):
        if shown >= args.samples:
            break
        name, fl, img, mc, fc = r._cname(ci)[0].decode(), *r._cname(ci)[1][1:]
        print("class %-60s flags=%d img=%d methods=%d fields=%d" % (name, fl, img, mc, fc))
        if mc:
            for (mn, rva, argc, mfl, sh) in list(r.iter_methods(ci))[:3]:
                print("   method %-50s argc=%d rva=0x%X flags=%d" % (mn, argc, rva, mfl))
        shown += 1
    return 0


def _fmt(keys, n=25):
    return ", ".join("%s::%s(%d)" % k for k in keys) if keys else "无"


# ---------------------------------------------------------------- compare
def _load_sets(pkg, out=None):
    r = _open(pkg, out)
    cls = set()
    meth = set()
    fld = set()
    rva = {}
    for ci in range(r.n_classes):
        raw, (_, fl, img, mf, mc, ff, fc) = r._cname(ci)
        cname = raw.decode()
        cls.add(cname)
        for i in range(mf, mf + mc):
            o, rva_i, ln, argc, mfl, sh, _ = MTH.unpack_from(r.body, r.off_mth + MTH.size * i)
            key = (cname, r.body[o:o + ln].decode(), argc)
            meth.add(key)
            rva[key] = rva_i
        for i in range(ff, ff + fc):
            o, ln, ffl, _, to, tl, _, off = FLD.unpack_from(r.body, r.off_fld + FLD.size * i)
            fld.add((cname, r.body[o:o + ln].decode()))
    return cls, meth, fld, rva


def cmd_compare(args):
    cand = args.pkg if args.pkg else list(BUILDS)
    have = [resolve_build(p) for p in cand]
    have = [p for p in have if os.path.isfile(os.path.join(args.out, p, "name.kdb"))]
    if len(have) < 2:
        raise SystemExit("至少需要两个已生成的包，当前: %s" % have)
    data = {p: _load_sets(p, args.out) for p in have}
    rep = []
    A = rep.append
    A("# 三服务器名字库对比报告")
    A("")
    A("生成时间：%s" % _now())
    A("")
    A("## 输入指纹")
    A("")
    A("| build | 覆盖的包 | script.json sha256 | dump.cs sha256 | 类 | 方法 | 字段 | kdb |")
    A("| --- | --- | --- | --- | --- | --- | --- | --- |")
    for p in have:
        m = {}
        mp = os.path.join(args.out, p, "meta.json")
        if os.path.isfile(mp):
            m = json.load(open(mp, encoding="utf-8"))
        ins = m.get("inputs", {})
        sj = (ins.get("script.json") or {}).get("sha256", "缺失")[:12]
        dd = (ins.get("dump.cs") or {}).get("sha256", "缺失")[:12]
        sz = (m.get("files") or {}).get("name.kdb", 0) / 1e6
        c = m.get("counts", {})
        A("| %s | %s | %s | %s | %d | %d | %d | %.1f MB |"
          % (p, ", ".join(m.get("packages", [])), sj, dd, c.get("classes", 0),
             c.get("methods", 0), c.get("fields", 0), sz))
    A("")
    identical = []
    base = have[0]
    for other in have[1:]:
        cb, mb, fb, rb = data[base]
        co, mo, fo, ro = data[other]
        if cb == co and mb == mo and fb == fo and rb == ro:
            identical.append(other)
        A("## %s vs %s" % (base, other))
        A("")
        A("| 集合 | %s | %s | 交集 | 仅 %s | 仅 %s | 覆盖 |" % (base, other, base, other))
        A("| --- | --- | --- | --- | --- | --- | --- |")
        for label, sb, so in (("类", cb, co), ("方法(名+argc)", mb, mo), ("字段", fb, fo)):
            inter = len(sb & so)
            A("| %s | %d | %d | %d | %d | %d | %.2f%% |"
              % (label, len(sb), len(so), inter, len(sb - so), len(so - sb),
                 100.0 * inter / max(len(so), 1)))
        A("")
        only_b = sorted(mb - mo)
        only_o = sorted(mo - mb)
        A("仅 %s 有的方法（前 25 个）：%s" % (base, _fmt(only_b[:25])))
        A("")
        A("仅 %s 有的方法（前 25 个）：%s" % (other, _fmt(only_o[:25])))
        A("")
        nsb, nso = {}, {}
        for k in mb:
            nsb[k[0].split(".")[0]] = nsb.get(k[0].split(".")[0], 0) + 1
        for k in mo:
            nso[k[0].split(".")[0]] = nso.get(k[0].split(".")[0], 0) + 1
        A("### 顶层命名空间覆盖（按 %s 方法数排序，前 20）" % base)
        A("")
        A("| 命名空间 | %s | %s | 缺失率 |" % (base, other))
        A("| --- | --- | --- | --- |")
        for k, v in sorted(nsb.items(), key=lambda x: -x[1])[:20]:
            ov = nso.get(k, 0)
            A("| %s | %d | %d | %.1f%% |" % (k, v, ov, 100.0 * (1 - ov / max(v, 1))))
        A("")
        common = sorted(mb & mo)
        same = sum(1 for k in common if rb.get(k) == ro.get(k))
        diff = len(common) - same
        A("### 同名方法的 RVA 是否相同")
        A("")
        A("两服都有的方法里，RVA 相同 %d / 不同 %d（共 %d 个同名键）。"
          % (same, diff, len(common)))
        if common:
            import random as _rnd
            _r = _rnd.Random(7)
            sample = _r.sample(common, min(3, len(common)))
            for k in sample:
                A("- %s::%s(%d)：%s rva=%d   %s rva=%d"
                  % (k[0], k[1], k[2], base, rb.get(k, -1), other, ro.get(k, -1)))
            A("")
            A("=> 名字可以一样，RVA 必须按包各自查表（所以 kdb 按包分发，不能混用）。")
        A("")
        mf1 = os.path.join(args.out, "missing-%s-in-%s.txt" % (base, other))
        mf2 = os.path.join(args.out, "missing-%s-in-%s.txt" % (other, base))
        with open(mf1, "w", encoding="utf-8") as f:
            for k in only_b:
                f.write("%s::%s(%d)\n" % k)
        with open(mf2, "w", encoding="utf-8") as f:
            for k in only_o:
                f.write("%s::%s(%d)\n" % k)
        A("完整缺失清单：%s（%d 条）、%s（%d 条）"
          % (os.path.basename(mf1), len(only_b), os.path.basename(mf2), len(only_o)))
        A("")
    A("## 结论：同一套名字能否通吃三服")
    A("")
    A("- 三个包只需要 **2 套构建**：cn 一套（官服 + B 服 dump 逐字节相同，共 %d 个包），"
      "intl 一套；包到构建的映射见 build/name-db/packages.json。"
      % len(BUILDS.get("cn", {}).get("packages", [])))
    A("- **一套代码可以通吃**：业务代码只写名字，运行期按包名查映射表选 kdb；"
      "同名方法在 cn / intl 的 RVA 不同（见上一节），所以必须按构建查表。")
    A("- 名字缺失只影响该构建：查表返回 None -> 功能自动跳过（不 hook、不崩）。"
      "fallback 最多两级：先按包名->构建选库，查不到再可选别名表（人工维护）。")
    if identical:
        A("- %s 与 %s 输入相同、RVA 也相同，可以直接共用一份 kdb。"
          % (base, "、".join(identical)))
    A("- 缺名字的处理顺序：① 查表失败返回 None，功能自动跳过（不上 hook，不崩）；"
      "② 需要等价改名时手工维护 alias 表（docs/name-db.md 的 alias 段）；"
      "③ 长期由运行期元数据解析兜底。")
    A("")
    A("## B 服（com.manjuu.promilia.bilibili）")
    A("")
    A("B 服目录里 script.json / dump.cs / il2cpp.h 都存在，且与官服逐字节相同"
      "（sha256 见上表），因此**不需要单独生成名字库**：cn 构建同时服务官服和 B 服，"
      "映射写在 build/name-db/packages.json。")
    A("")
    A("若将来 B 服换包、真的缺 script.json，按顺序处理：")
    A("")
    A("1. 从 B 服 APK 取 libil2cpp.so + global-metadata.dat，用 Il2CppDumper 重跑，"
      "生成 script.json + dump.cs + il2cpp.h（DummyDll 只是它的副产品，单独无法反推 script.json）。")
    A("2. 只要 dump.cs 也能出库：python3 tools/bdb/dbgen.py build --build bili --from-dumpcs。"
      "退化模式的方法 RVA 来自 dump.cs 的 RVA 注释行和 GenericInstMethod 块，"
      "覆盖率和静态/虚函数标志略低，泛型实例化的 argc 只能从泛型定义推断。")
    A("3. 退化模式产物 meta.json 里 mode 会写成 dump.cs only，"
      "运行期可以据此提示名字库已降级。")
    A("")
    md = os.path.join(args.out, "compare.md")
    with open(md, "w", encoding="utf-8") as f:
        f.write("\n".join(rep) + "\n")
    print(md)
    return md


# ---------------------------------------------------------------- elf
def cmd_elf(args):
    import elfdyn
    paths = args.so or [os.path.join(SRC_ROOT, BUILDS["cn"]["dump"], "lib",
                                     "arm64-v8a", "libil2cpp.so")]
    for p in paths:
        if not os.path.isfile(p):
            print("%s: 不存在" % p)
            continue
        try:
            r = elfdyn.parse(p)
        except elfdyn.ElfError as e:
            print("%s: ERROR %s" % (p, e))
            continue
        print("%s  (%.1f MB)" % (r["path"], r["size"] / 1e6))
        print("  dynsym=%d named=%d defined=%d undefined=%d"
              % (r["n_syms"], r["n_named"], r["n_defined"], r["n_undefined"]))
        print("  defined_funcs=%d  il2cpp_导出=%d  strtab 里 il2cpp_=%d"
              % (len(r["defined_funcs"]), len(r["defined_il2cpp"]),
                 r["strtab_il2cpp_count"]))
        print("  符号数来源=%s  差值=%d"
              % (r["sym_count_sources"], r["sym_count_spread"]))
        print("  样例:", r.get("sample_names"))
        for w in r["warnings"]:
            print("  WARN", w)
    return 0


# ---------------------------------------------------------------- main
def main(argv=None):
    ap = argparse.ArgumentParser(description="生成/校验 Kibo 名字库")
    sub = ap.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build")
    b.add_argument("--build")
    b.add_argument("--pkg", help="兼容：包名/别名/buid 名都可以")
    b.add_argument("--src")
    b.add_argument("--out", default=None)
    b.add_argument("--from-dumpcs", action="store_true", help="只读 dump.cs 退化模式")
    b.add_argument("--no-json", action="store_true")
    b.add_argument("--quiet", action="store_true")

    ba = sub.add_parser("build-all")
    ba.add_argument("--out", default=None)
    ba.add_argument("--no-json", action="store_true")

    v = sub.add_parser("verify")
    v.add_argument("--pkg", required=True)
    v.add_argument("--out", default=OUT_ROOT)

    g = sub.add_parser("get")
    g.add_argument("--pkg", required=True, help="build 名（cn/intl）或包名/别名")
    g.add_argument("--out", default=OUT_ROOT)
    g.add_argument("--method")
    g.add_argument("--field")
    g.add_argument("--cls")

    i = sub.add_parser("info")
    i.add_argument("--pkg", required=True)
    i.add_argument("--out", default=OUT_ROOT)
    i.add_argument("--samples", type=int, default=5)

    c = sub.add_parser("compare")
    c.add_argument("--pkg", nargs="*")
    c.add_argument("--out", default=OUT_ROOT)

    e = sub.add_parser("elf")
    e.add_argument("--so", nargs="*")

    args = ap.parse_args(argv)
    if args.cmd == "build":
        target = args.build or args.pkg
        if not target:
            raise SystemExit("需要 --build cn|intl 或 --pkg <包名>")
        build(target, args.src, args.out, from_dumpcs=args.from_dumpcs,
              write_json=not args.no_json, quiet=args.quiet)
        write_manifest(args.out)
    elif args.cmd == "build-all":
        for b in BUILDS:
            build(b, None, args.out, write_json=not args.no_json)
        write_manifest(args.out)
    elif args.cmd == "verify":
        r = _open(args.pkg, args.out)
        print(json.dumps(json.loads(r.meta).get("selftest", {}), ensure_ascii=False))
    elif args.cmd == "get":
        args.pkg = resolve_build(args.pkg)
        return cmd_get(args)
    elif args.cmd == "info":
        args.pkg = resolve_build(args.pkg)
        return cmd_info(args)
    elif args.cmd == "compare":
        return 0 if cmd_compare(args) else 1
    elif args.cmd == "elf":
        return cmd_elf(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
