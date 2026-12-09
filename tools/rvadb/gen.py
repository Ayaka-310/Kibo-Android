#!/usr/bin/env python3
"""rvadb —— 从 Il2CppDumper 的 dump.cs 生成离线 RVA 表（类 / 方法 / 字段）。

方法 RVA 来自 dump.cs 的 "// RVA:" 与 GenericInstMethod 块（"|-RVA:"），
脚本只流式扫一遍，不把 160MB/477MB 文件读进内存。
script.json（若有）只补两个东西：类的 Il2CppClass*/Il2CppType* 槽位地址、
泛型实例化方法的参数个数；方法 RVA 不取 script.json（校验时对拍）。

用法：
  python3 tools/rvadb/gen.py --pkg com.manjuu.promilia
  python3 tools/rvadb/gen.py --pkg com.manjuu.promilia --dump /path/dump.cs \
      --script /path/script.json --out build/rva-db
"""
import argparse
import hashlib
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "bdb"))
sys.path.insert(0, HERE)

import dumpcs  # noqa: E402
import jsonscan  # noqa: E402
import rvdb  # noqa: E402
from rvdb import (CF_FROM_DUMP, CF_INST, MF_DUP, MF_INST, NO_RVA,  # noqa: E402
                  Writer)

SRC_ROOT = "/storage/emulated/0/蓝原"
OUT_DEFAULT = os.path.join(ROOT, "build", "rva-db")


def _say(msg):
    sys.stderr.write(msg + "\n")
    sys.stderr.flush()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 22)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _peak_rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return 0.0


def _split_candidates(q):
    """所有「尖括号深度 0 的 '.'」切法，返回 [(类名, 方法名)]，从最左切点开始。

    dump.cs 的 GenericInstMethod 名字里类名可能带命名空间、方法名可能带显式接口前缀
    （System.Collections.IEnumerator.get_Current），所以先给候选，
    再由 script.json 的方法表判断哪个切法/哪个规范名成立。
    """
    out = []
    depth = 0
    for i, ch in enumerate(q):
        if ch == "<":
            depth += 1
        elif ch == ">":
            depth -= 1
        elif ch == "." and depth == 0 and 0 < i < len(q) - 1:
            out.append((q[:i], q[i + 1:]))
    return out


def _fallback_split(cands):
    """没有 script.json 时：优先 .ctor/.cctor 那种「类名..方法」切法，否则最右切点。"""
    for left, meth in cands:
        if meth.startswith("."):
            return left, meth
    return cands[-1]


def _build_suffix_map(known):
    """类名后缀 -> 完整类名（不含泛型参数），用于还原 GenericInstMethod 里的相对类名。"""
    m = {}
    for cname in known:
        noargs = cname.split("<", 1)[0]
        segs = noargs.split(".")
        for k in range(1, len(segs) + 1):
            key = ".".join(segs[-k:])
            m.setdefault(key, []).append(noargs)
    return m


def _common_prefix_len(a, b):
    n = 0
    for x, y in zip(a, b):
        if x != y:
            break
        n += 1
    return n


def _resolve_class(left, known, suffix_map, decl=None, canon=None):
    """GenericInstMethod 里的类名：后缀表优先（script.json 带全命名空间），再退回 dump 启发式。"""
    base = left.split("<", 1)[0]
    if canon is not None and base in known:
        return canon(base) + left[len(base):]
    parts = base.split(".")
    # 由长到短用后缀表匹配完整类名（dump.cs 里常写成 AABBTree.Foo / Foo 这种相对名）
    for k in range(len(parts), 0, -1):
        key = ".".join(parts[-k:])
        cands = suffix_map.get(key)
        if not cands:
            continue
        uniq = list(dict.fromkeys(cands))
        if len(uniq) > 1 and decl:
            # 多个同名类：选和声明类命名空间最接近的
            uniq.sort(key=lambda c: -_common_prefix_len(c, decl))
        return uniq[0] + left[len(key):]
    if left in known:
        return left
    if decl:
        if decl == left or decl.endswith("." + left):
            return decl
        dparts = decl.split(".")
        for cut in range(len(dparts) - 1, 0, -1):
            cand = ".".join(dparts[:cut]) + "." + left
            if cand in known:
                return cand
    if "<" in left:
        return left          # 实在认不出：当合成类，保持 dump 里的名字
    return None


def _class_candidates(left, known, suffix_map, decl=None, canon=None):
    """列出 left 可能对应的规范类名（有序、去重），后由 script.json 的方法键选中正确那个。"""
    base = left.split("<", 1)[0]
    tail = left[len(base):]
    out = []

    def add(x):
        if x and x not in out:
            out.append(x)

    if canon is not None and base in known:
        add(canon(base) + tail)
    parts = base.split(".")
    for k in range(len(parts), 0, -1):
        key = ".".join(parts[-k:])
        cands = suffix_map.get(key) or []
        uniq = list(dict.fromkeys(cands))
        if len(uniq) > 1 and decl:
            uniq.sort(key=lambda c: -_common_prefix_len(c, decl))
        for c in uniq:
            add(c + left[len(key):])
    if decl:
        if decl == left or decl.endswith("." + left):
            add(decl)
        dparts = decl.split(".")
        for cut in range(len(dparts) - 1, 0, -1):
            cand = ".".join(dparts[:cut]) + "." + left
            if cand in known:
                add(cand)
    add(left)
    return out


def build(args):
    t0 = time.time()
    dump = args.dump
    src_dir = os.path.dirname(os.path.abspath(dump))
    script = args.script
    if script is None:
        cand = os.path.join(src_dir, "script.json")
        script = cand if os.path.isfile(cand) else ""
    out = args.out or OUT_DEFAULT
    os.makedirs(out, exist_ok=True)

    t1 = time.time()
    dc = dumpcs.parse(dump, with_signature=True)
    t_dump = time.time() - t1
    dclasses, images = dc["classes"], dc["images"]
    if not dclasses:
        raise SystemExit("dump.cs 解析失败（0 个类）: %s" % dump)

    # ---- GenericInstMethod：dump.cs 里每个 "|-RVA" 都是一条泛型实例化方法
    # 先只拆出 (相对类名, 方法名, rva)；完整类名等 script.json 扫完后再定（它带全命名空间）
    dump_suffix = _build_suffix_map(dclasses)
    inst_total = inst_unresolved = 0
    raw_inst = []
    for cname, c in dclasses.items():
        for q, rva in c["inst"]:
            if not rva or rva <= 0:
                continue
            inst_total += 1
            raw_inst.append((cname, q, rva))

    # ---- script.json：类槽位 + 泛型实例化 argc（RVA 不取它）
    ti_slots, var_slots = {}, {}
    script_argc = {}
    script_suffix = {}
    script_types = set()
    script_methods = script_meta = 0
    t_script = 0.0
    if script and os.path.isfile(script):
        t1 = time.time()
        for sec, rec in jsonscan.iter_records(script, ("ScriptMethod", "ScriptMetadata")):
            if sec == "ScriptMetadata":
                script_meta += 1
                name = rec.get("Name") or ""
                addr = rec.get("Address")
                if not name or addr is None:
                    continue
                if name.endswith("_TypeInfo"):       # 槽位内容 = Il2CppClass*
                    ti_slots[name[:-9]] = addr
                elif name.endswith("_var"):          # 槽位内容 = Il2CppType*
                    var_slots[name[:-4]] = addr
            else:
                script_methods += 1
                name = rec.get("Name") or ""
                if "$$" not in name:
                    continue
                t, _, m = name.partition("$$")
                script_types.add(t)
                script_argc[(t, m)] = jsonscan.argc_from_signature(rec.get("Signature") or "")
                base = t.split("<", 1)[0]
                segs = base.split(".")
                for k in range(1, len(segs) + 1):
                    script_suffix.setdefault(".".join(segs[-k:]), []).append(base)
        t_script = time.time() - t1
    elif script:
        _say("[warn] script.json 不存在，跳过类槽位/inst argc: %s" % script)

    # ---- 嵌套类补命名空间：dump.cs 对嵌套类型丢 Namespace（如 WorldCinemachineCollider.DistanceState），
    # script.json 是规范全名（Cinemachine.WorldCinemachineCollider.DistanceState）。
    local_map = {}
    for name, c in dclasses.items():
        ns = c.get("ns") or ""
        local = name[len(ns) + 1:] if ns and name.startswith(ns + ".") else name
        local_map.setdefault(local, []).append(name)
    canon_cache = {}

    def canon(name):
        got = canon_cache.get(name)
        if got is not None:
            return got
        c = dclasses.get(name)
        if c is None:
            canon_cache[name] = name
            return name
        if c.get("ns") or "." not in name or name.startswith("<"):
            canon_cache[name] = name
            return name
        prefix, _, last = name.rpartition(".")
        cands = local_map.get(prefix, [])
        res = None
        for outer in cands:
            cand = canon(outer) + "." + last
            if not script_types or cand in script_types:
                res = cand
                break
        if res is None:
            res = canon(cands[0]) + "." + last if cands else name
        canon_cache[name] = res
        return res

    # ---- 还原泛型实例化方法（script.json 的名字是规范名：显式接口实现不带 "IFoo." 前缀）
    inst_by_cls = {}
    inst_resolved = 0
    inst_iface_shortened = 0
    if script_suffix:
        inst_suffix = {k: list(dict.fromkeys(v)) for k, v in script_suffix.items()}
    else:
        inst_suffix = dump_suffix
    resolve_cache = {}

    def resolve_cached(left, decl):
        cls = resolve_cache.get(left)
        if cls is None:
            cls = _resolve_class(left, dclasses, inst_suffix, decl, canon)
            if cls is None and inst_suffix is not dump_suffix:
                cls = _resolve_class(left, dclasses, dump_suffix, decl, canon)
            resolve_cache[left] = cls
        return cls

    for (decl, q, rva) in raw_inst:
        cands = _split_candidates(q)
        if not cands:
            inst_unresolved += 1
            continue
        chosen = None
        for (left, meth) in cands:
            cls = resolve_cached(left, decl)
            if cls is None:
                continue
            a = script_argc.get((cls, meth))
            if a is not None:
                chosen = (cls, meth, a)
                break
            if "." in meth:
                short = meth.rsplit(".", 1)[1]
                a = script_argc.get((cls, short))
                if a is not None:
                    chosen = (cls, short, a)
                    inst_iface_shortened += 1
                    break
        if chosen is None:
            left, meth = _fallback_split(cands)
            cls = resolve_cached(left, decl)
            if cls is None:
                inst_unresolved += 1
                continue
            chosen = (cls, meth, script_argc.get((cls, meth), 0xFF))
        inst_resolved += 1
        inst_by_cls.setdefault(chosen[0], []).append((chosen[1], rva, chosen[2]))

    # ---- 组装类
    def new_cls(name, flags, image, token, ti, var):
        return {"name": name, "flags": flags, "image": image, "token": token,
                "ti": ti, "var": var, "methods": [], "fields": []}

    classes = {}
    for name, c in dclasses.items():
        cname = canon(name)
        if cname not in classes:
            classes[cname] = new_cls(cname, c["flags"],
                                     dumpcs.image_of(c["tdi"], images),
                                     c.get("token", 0),
                                     ti_slots.get(cname, NO_RVA),
                                     var_slots.get(cname, NO_RVA))
    synthetic = 0
    synthetic_names = set()
    for name in inst_by_cls:
        if name not in classes:
            classes[name] = new_cls(name, CF_FROM_DUMP | CF_INST, 255, 0,
                                    ti_slots.get(name, NO_RVA),
                                    var_slots.get(name, NO_RVA))
            synthetic_names.add(name)
            synthetic += 1

    direct_total = direct_nonempty = 0
    dedup_dropped = 0

    def finalize(drecs):
        seen = set()
        uniq = []
        for r in drecs:
            k = (r[0], r[4], r[1])
            if k in seen:
                continue
            seen.add(k)
            uniq.append(r)
        uniq.sort(key=lambda x: (x[0], x[4], x[1]))
        last = None
        for i, r in enumerate(uniq):
            if last is not None and last == (r[0], r[4]):
                uniq[i - 1] = uniq[i - 1][:5] + (uniq[i - 1][5] | MF_DUP,)
                uniq[i] = r[:5] + (r[5] | MF_DUP,)
            last = (r[0], r[4])
        return uniq

    for name, c in dclasses.items():
        cname = canon(name)
        rec = classes[cname]
        drecs = list(rec["methods"])
        for (mname, argc, rva, fl, ret, params) in c["methods"]:
            direct_total += 1
            if rva is None or rva <= 0:
                continue
            direct_nonempty += 1
            drecs.append((mname, rva, ret, params, argc, fl))
        for (mname, rva, argc) in inst_by_cls.get(cname, ()):
            drecs.append((mname, rva, "", "", argc, MF_INST))
        before = len(drecs)
        rec["methods"] = finalize(drecs)
        dedup_dropped += before - len(rec["methods"])
        best = {}
        for f in rec["fields"]:
            best[f[0]] = (f[1], f[2], f[3])
        for (fname, ftype, off, ffl) in c["fields"]:
            prev = best.get(fname)
            if prev is None or (prev[1] < 0 <= off):
                best[fname] = (ftype, off, ffl)
        rec["fields"] = [(fn, best[fn][0], best[fn][1], best[fn][2])
                         for fn in sorted(best)]
    for name in synthetic_names:
        recs = [(m, rva, "", "", argc, MF_INST)
                for (m, rva, argc) in inst_by_cls[name]]
        recs.sort(key=lambda x: (x[0], x[4], x[1]))
        classes[name]["methods"] = recs

    if os.environ.get("KIBO_RVADB_DEBUG"):
        expect = direct_nonempty + inst_resolved
        got = sum(len(c["methods"]) for c in classes.values())
        exp_by = {}
        for _n, _c in dclasses.items():
            _cn = canon(_n)
            _d = sum(1 for m in _c["methods"] if m[2] and m[2] > 0)
            exp_by[_cn] = exp_by.get(_cn, 0) + _d
            exp_by[_cn] += len(inst_by_cls.get(_cn, ()))
        for _n in synthetic_names:
            exp_by[_n] = exp_by.get(_n, 0) + len(inst_by_cls[_n])
        bad = [(_n, _e, len(classes[_n]["methods"])) for _n, _e in exp_by.items()
               if len(classes[_n]["methods"]) != _e]
        _say("[dbg] expect=%d got=%d dedup=%d bad_classes=%d sample=%s"
             % (expect, got, dedup_dropped, len(bad), bad[:4]))
        _badnames = set(b[0] for b in bad)
        _canon_targets = set(canon(n) for n in dclasses)
        _say("[dbg] bad_in_synthetic=%d bad_in_canon_targets=%d bad_in_classes=%d"
             % (len(_badnames & synthetic_names), len(_badnames & _canon_targets),
                sum(1 for n in _badnames if n in classes)))
        for _n, _e, _g in bad[:2]:
            _src = [(dn, sum(1 for m in dc["methods"] if m[2] and m[2] > 0))
                    for dn, dc in dclasses.items() if canon(dn) == _n]
            _inst = len(inst_by_cls.get(_n, ()))
            _got = [m[0] for m in classes[_n]["methods"]]
            _say("[dbg] class=%s exp=%d direct_src=%s inst=%d got=%s"
                 % (_n, _e, _src, _inst, _got[:12]))

    # ---- 展平写盘
    names = sorted(classes)
    recs_c, recs_m, recs_f = [], [], []
    for name in names:
        c = classes[name]
        mfirst, mcount = len(recs_m), len(c["methods"])
        for (mname, rva, ret, params, argc, fl) in c["methods"]:
            recs_m.append((mname, rva, ret, params, argc, fl))
        ffirst, fcount = len(recs_f), len(c["fields"])
        for f in c["fields"]:
            recs_f.append(f)
        recs_c.append((name, c["flags"], c["image"], c["token"], c["ti"], c["var"],
                       mfirst, mcount, ffirst, fcount))

    meta = {
        "generator": "rvadb-1",
        "pkg": args.pkg,
        "platform": args.platform,
        "generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "source": src_dir,
        "format": "RVDB1",
        "compress": "zlib" if not args.raw else "none",
        "inputs": {
            "dump.cs": {"size": os.path.getsize(dump), "sha256": sha256_file(dump)},
            "script.json": ({"size": os.path.getsize(script)} if script and
                            os.path.isfile(script) else None),
        },
        "key_format": {
            "class": "Namespace.Class",
            "method": "Namespace.Class::Method(argc)",
            "field": "Namespace.Class::field",
        },
        "counts": {
            "classes": len(recs_c),
            "synthetic_inst_classes": synthetic,
            "methods": len(recs_m),
            "fields": len(recs_f),
            "direct_method_lines": direct_total,
            "direct_rva_nonempty": direct_nonempty,
            "direct_rva_empty": direct_total - direct_nonempty,
            "inst_rva_entries": inst_total,
            "inst_resolved": inst_resolved,
            "inst_unresolved": inst_unresolved,
            "dedup_dropped": dedup_dropped,
            "inst_iface_shortened": inst_iface_shortened,
            "classes_with_type_slot": sum(1 for c in recs_c if c[4] != NO_RVA),
            "classes_with_var_slot": sum(1 for c in recs_c if c[5] != NO_RVA),
        },
        "class_flags": {"abstract": 1, "sealed": 2, "valuetype": 4, "interface": 8,
                        "enum": 16, "static": 32, "from_dump": 64, "inst": 128,
                        "dupname": 256},
        "method_flags": {"static": 1, "virtual": 2, "abstract": 4, "dup": 8, "inst": 16},
        "field_flags": {"static": 1, "const": 2, "readonly": 4, "offset_valid": 8,
                        "thread_static": 16},
        "script": {"methods": script_methods, "metadata": script_meta,
                   "inst_argc_filled": sum(1 for _c, _m, a in
                                           [x for v in inst_by_cls.values() for x in v]
                                           if a != 0xFF)},
        "rva": {"min": 0, "max": 0},
        "timing_s": {"dump_cs": round(t_dump, 1), "script_json": round(t_script, 1)},
        "peak_rss_mb": round(_peak_rss_mb(), 1),
    }
    rvas = [m[1] for m in recs_m if m[1] and m[1] != NO_RVA]
    meta["rva"] = {"min": hex(min(rvas)) if rvas else 0,
                   "max": hex(max(rvas)) if rvas else 0}

    meta_bytes = json.dumps(meta, ensure_ascii=False, separators=(",", ":")).encode()
    data = Writer().build(recs_c, recs_m, recs_f, meta_bytes, compress=not args.raw)
    path = os.path.join(out, args.pkg + ".rvdb")
    with open(path, "wb") as f:
        f.write(data)
    meta["files"] = {"rvdb": len(data)}
    with open(os.path.join(out, args.pkg + ".meta.json"), "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=1)

    def pick(seq, k=4):
        if not seq:
            return []
        step = max(1, len(seq) // (k + 1))
        return [seq[min(i * step, len(seq) - 1)] for i in range(1, k + 1)]

    samples = {
        "pkg": args.pkg,
        "note": "格式样例；完整查询用 python3 tools/rvadb/dump.py",
        "methods": [{"key": "%s::%s(%d)" % (recs_c[ci][0], m[0], m[4]),
                     "rva": hex(m[1]) if m[1] != NO_RVA else None,
                     "ret": m[2], "params": m[3],
                     "static": bool(m[5] & 1), "inst": bool(m[5] & MF_INST)}
                    for ci in pick(range(len(recs_c)))
                    for m in pick(recs_m[recs_c[ci][6]:recs_c[ci][6] + recs_c[ci][7]], 2)],
        "fields": [{"key": "%s::%s" % (recs_c[ci][0], f[0]), "offset": f[2],
                    "type": f[1], "static": bool(f[3] & 1)}
                   for ci in pick(range(len(recs_c)))
                   for f in pick(recs_f[recs_c[ci][8]:recs_c[ci][8] + recs_c[ci][9]], 2)],
        "classes": [{"key": recs_c[ci][0], "token": hex(recs_c[ci][3]),
                     "type_info_rva": hex(recs_c[ci][4]) if recs_c[ci][4] != NO_RVA else None,
                     "methods": recs_c[ci][7], "fields": recs_c[ci][9]}
                    for ci in pick(range(len(recs_c)))],
    }
    with open(os.path.join(out, args.pkg + ".sample.json"), "w", encoding="utf-8") as f:
        json.dump(samples, f, ensure_ascii=False, indent=1)

    dt = time.time() - t0
    print("[rvadb] %-32s classes=%-6d methods=%-8d fields=%-7d %5.1fMB  "
          "rva=%s..%s  %.0fs"
          % (args.pkg, len(recs_c), len(recs_m), len(recs_f), len(data) / 1e6,
             meta["rva"]["min"], meta["rva"]["max"], dt))
    return meta


def main():
    ap = argparse.ArgumentParser(description="dump.cs -> RVDB1 RVA 表")
    ap.add_argument("--pkg", required=True, help="包名（决定输出文件名）")
    ap.add_argument("--dump", help="dump.cs 路径（默认 蓝原/<pkg>/dump.cs）")
    ap.add_argument("--script", default=None, help="script.json（默认 dump 同目录）")
    ap.add_argument("--out", default=OUT_DEFAULT)
    ap.add_argument("--platform", default="android", choices=("android", "pc", "names"))
    ap.add_argument("--raw", action="store_true", help="body 不压缩（native 无需 zlib）")
    args = ap.parse_args()
    args.dump = args.dump or os.path.join(SRC_ROOT, args.pkg, "dump.cs")
    if not os.path.isfile(args.dump):
        raise SystemExit("找不到 dump.cs: %s" % args.dump)
    build(args)


if __name__ == "__main__":
    main()