#!/usr/bin/env python3
"""RVA 表校验（单包）：方法 RVA 是否落在 libil2cpp.so 可执行段 + 与 script.json 对拍。

  python3 tools/rvadb/validate.py --pkg com.manjuu.promilia
  python3 tools/rvadb/validate.py --all
输出：build/rva-db/<pkg>.validate.json（report.py 汇总成 report.md）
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

import elfseg  # noqa: E402
import jsonscan  # noqa: E402
import rvdb  # noqa: E402

SRC_ROOT = "/storage/emulated/0/蓝原"
OUT_DEFAULT = os.path.join(ROOT, "build", "rva-db")
ANDROID_PKGS = ["com.manjuu.promilia", "com.manjuu.promilia.bilibili",
                "com.jimi.azurpromilia"]
SO_REL = os.path.join("lib", "arm64-v8a", "libil2cpp.so")


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def load(pkg, out):
    path = os.path.join(out, pkg + ".rvdb")
    with open(path, "rb") as f:
        data = f.read()
    return rvdb.Reader(data), data, path


def find_so(pkg):
    p = os.path.join(SRC_ROOT, pkg, SO_REL)
    if os.path.isfile(p):
        return p, "own"
    # 其他服没拷 so：借用官服同一引擎的段范围做近似校验
    p = os.path.join(SRC_ROOT, ANDROID_PKGS[0], SO_REL)
    if os.path.isfile(p):
        return p, "borrowed-official"
    return "", "missing"


def check_exec(rd, ranges):
    checked = fail = 0
    examples = []
    for ci in range(rd.n_classes):
        c = rd.class_at(ci)
        for i in range(c[6], c[6] + c[7]):
            m = rd.method_at(i)
            rva = m[1]
            if rva == rvdb.NO_RVA or rva == 0:
                continue
            checked += 1
            if not elfseg.in_ranges(rva, ranges):
                fail += 1
                if len(examples) < 10:
                    examples.append("%s::%s rva=0x%X" % (c[0], m[0], rva))
    return checked, fail, examples


def check_slots(rd, loads):
    total = bad = 0
    examples = []
    for ci in range(rd.n_classes):
        c = rd.class_at(ci)
        for name, slot in (("type_info", c[4]), ("type_var", c[5])):
            if slot == rvdb.NO_RVA or slot == 0:
                continue
            total += 1
            if not elfseg.in_ranges(slot, loads):
                bad += 1
                if len(examples) < 5:
                    examples.append("%s %s=0x%X" % (c[0], name, slot))
    return total, bad, examples


def cross_check(rd, script_path):
    t0 = time.time()
    table = {}
    unknown = {}
    for ci in range(rd.n_classes):
        c = rd.class_at(ci)
        cname = c[0]
        for i in range(c[6], c[6] + c[7]):
            m = rd.method_at(i)
            if m[1] == rvdb.NO_RVA or m[1] == 0:
                continue
            key = "%s::%s(%d)" % (cname, m[0], m[4])
            slot = table.get(key)
            if slot is None:
                table[key] = {m[1]}
            else:
                slot.add(m[1])
            if m[4] == 0xFF:
                unknown[(cname, m[0])] = m[1]

    dup_keys = sum(1 for v in table.values() if len(v) > 1)
    total = matched = mismatch = 0
    unk_checked = unk_mismatch = not_in_table = 0
    examples = []
    missing_examples = []
    for _sec, rec in jsonscan.iter_records(script_path, ("ScriptMethod",)):
        name = rec.get("Name") or ""
        if "$$" not in name:
            continue
        addr = rec.get("Address")
        if addr is None:
            continue
        total += 1
        t, _, m = name.partition("$$")
        argc = jsonscan.argc_from_signature(rec.get("Signature") or "")
        key = "%s::%s(%d)" % (t, m, argc)
        got = table.get(key)
        if got is not None:
            matched += 1
            if addr not in got:
                mismatch += 1
                if len(examples) < 10:
                    examples.append("%s 表=%s script=0x%X"
                                    % (key, ",".join("0x%X" % x for x in sorted(got)), addr))
            continue
        got = unknown.get((t, m))
        if got is not None:
            unk_checked += 1
            if got != addr:
                unk_mismatch += 1
                if len(examples) < 10:
                    examples.append("%s 表=0x%X script=0x%X (argc未知)" % (key, got, addr))
            continue
        not_in_table += 1
        if len(missing_examples) < 10:
            missing_examples.append(key)
    return {
        "script": script_path,
        "total": total,
        "matched": matched,
        "rva_mismatch": mismatch,
        "argc_unknown_checked": unk_checked,
        "argc_unknown_mismatch": unk_mismatch,
        "not_in_table": not_in_table,
        "dup_keys": dup_keys,
        "examples": examples,
        "missing_examples": missing_examples,
        "elapsed_s": round(time.time() - t0, 1),
    }


def run(pkg, out):
    rd, data, path = load(pkg, out)
    so, basis = find_so(pkg)
    exec_ranges = elfseg.exec_ranges(so) if so else []
    loads = elfseg.load_ranges(so) if so else []
    checked, fail, ex = check_exec(rd, exec_ranges) if so else (0, -1, ["无 libil2cpp.so"])
    slots_total, slots_bad, slots_ex = check_slots(rd, loads) if so else (0, -1, [])
    res = {
        "pkg": pkg,
        "generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "table": {"path": path, "file_size": len(data),
                  "sha256_body": _sha256(rd.body),
                  "classes": rd.n_classes, "methods": rd.n_methods,
                  "fields": rd.n_fields,
                  "rva_min": rd.min_rva, "rva_max": rd.max_rva},
        "elf": {
            "so": so, "basis": basis,
            "file_size": os.path.getsize(so) if so else 0,
            "exec_ranges": exec_ranges,
            "load_ranges": loads,
            "checked": checked, "fail": fail, "examples": ex,
            "slot_checked": slots_total, "slot_fail": slots_bad,
            "slot_examples": slots_ex,
        },
        "script": None,
    }
    script = os.path.join(SRC_ROOT, pkg, "script.json")
    if os.path.isfile(script):
        res["script"] = cross_check(rd, script)
    with open(os.path.join(out, pkg + ".validate.json"), "w", encoding="utf-8") as f:
        json.dump(res, f, ensure_ascii=False, indent=1)
    ok = (fail == 0 and (res["script"] is None or
                         (res["script"]["rva_mismatch"] == 0 and
                          res["script"]["argc_unknown_mismatch"] == 0)))
    print("[validate] %-32s exec %d/%d fail  script 匹配 %s  %s"
          % (pkg, fail, checked,
             ("%d/%d" % (res["script"]["rva_mismatch"],
                         res["script"]["matched"])) if res["script"] else "n/a",
             "PASS" if ok else "FAIL"))
    return ok, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pkg", action="append", default=[])
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--out", default=OUT_DEFAULT)
    a = ap.parse_args()
    pkgs = a.pkg or (ANDROID_PKGS if a.all else ANDROID_PKGS)
    all_ok = True
    for pkg in pkgs:
        ok, _ = run(pkg, a.out)
        all_ok = all_ok and ok
    raise SystemExit(0 if all_ok else 1)


if __name__ == "__main__":
    main()