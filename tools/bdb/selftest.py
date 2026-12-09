#!/usr/bin/env python3
"""离线自检：只读 build/name-db 的产物，不需要 dump。

检查项：
  1. kdb 头/CRC/zlib/section 边界（Reader 构造）+ meta 计数一致
  2. 排序性：类名严格升序、类内方法 (name,argc,rva) 升序、字段名升序
  3. RVA 合理范围；方法名/字段名非空
  4. 定点断言（跨包已知名字 -> 已知 RVA/offset）
  5. names.json.gz 与 kdb 的计数一致（--fast 跳过）
  6. 单包 kdb 体积 < 20MB

用法：
  python3 tools/bdb/selftest.py            # 全量
  python3 tools/bdb/selftest.py --fast     # 跳过 json.gz 校验
"""
import argparse
import glob
import gzip
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from kdb import FLD, MF_STATIC, MTH, Reader

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(os.path.dirname(os.path.dirname(HERE)), "build", "name-db")
MAX_KDB_MB = 20.0
MAX_RVA = 512 * 1024 * 1024

# (包, 类型, 键, 期望字段)  期望值为 None 表示只要求能查到
ASSERTS = [
    ("*", "class", "UnityEngine.Vector3", None),
    ("*", "field", "UnityEngine.Vector3::x", {"offset": 0, "type": "float"}),
    ("*", "field", "UnityEngine.Object::m_CachedPtr", {"offset": 16, "type": "IntPtr"}),
    ("*", "method", "UnityEngine.Vector3::get_zero(0)", {"flags_static": True}),
    # 同名方法在不同构建的 RVA 必然不同 -> 正好验证"按构建查表"
    ("cn", "method",
     "Lens.Gameplay.Modules.BigWorld.ControllableEntity::SetFlashEffectActive(1)",
     {"rva": 196802164}),
    ("intl", "method",
     "Lens.Gameplay.Modules.BigWorld.ControllableEntity::SetFlashEffectActive(1)",
     {"rva": 196436344}),
]


def check_pkg(pkg_dir, fast):
    pkg = os.path.basename(pkg_dir)
    fails = []
    kdb_path = os.path.join(pkg_dir, "name.kdb")
    if not os.path.isfile(kdb_path):
        return pkg, ["缺少 name.kdb"], {}
    uniq_methods = 0
    raw = open(kdb_path, "rb").read()
    try:
        r = Reader(raw)
    except Exception as e:                       # noqa: BLE001
        return pkg, ["Reader 失败: %s" % e], {}
    size_mb = len(raw) / 1e6
    if size_mb > MAX_KDB_MB:
        fails.append("kdb %.1fMB 超过 %.0fMB" % (size_mb, MAX_KDB_MB))

    meta_path = os.path.join(pkg_dir, "meta.json")
    meta = {}
    if os.path.isfile(meta_path):
        meta = json.load(open(meta_path, encoding="utf-8"))
        mc = meta.get("counts", {})
        if (mc.get("classes"), mc.get("methods"), mc.get("fields")) != (
                r.n_classes, r.n_methods, r.n_fields):
            fails.append("meta 计数与 kdb 头不一致")

    # 排序性 + 名字/RVA 合法性
    prev_cls = None
    n_bad = 0
    for ci in range(r.n_classes):
        cname, (_, fl, img, mf, mc, ff, fc) = r._cname(ci)
        if not cname:
            fails.append("空类名 #%d" % ci)
            break
        if prev_cls is not None and cname <= prev_cls:
            fails.append("类名未严格升序: %r <= %r" % (cname[:60], prev_cls[:60]))
            break
        prev_cls = cname
        if mf + mc > r.n_methods or ff + fc > r.n_fields:
            fails.append("类 %s 的区间越界" % cname[:60])
            break
        prev_key = None
        for i in range(mf, mf + mc):
            o, rva, ln, argc, mfl, sh, _ = MTH.unpack_from(r.body, r.off_mth + MTH.size * i)
            name = r.body[o:o + ln]
            if not name:
                n_bad += 1
            if rva <= 0 or rva >= MAX_RVA:
                n_bad += 1
            key = (name, argc, rva)
            if prev_key is None or key[:2] != prev_key[:2]:
                uniq_methods += 1
            if prev_key is not None and key < prev_key:
                fails.append("方法未升序: %s" % cname[:60])
                break
            prev_key = key
        prev_f = None
        for i in range(ff, ff + fc):
            o, ln, ffl, _, to, tl, _, off = FLD.unpack_from(r.body, r.off_fld + FLD.size * i)
            name = r.body[o:o + ln]
            if not name or off < -1:
                n_bad += 1
            if prev_f is not None and name <= prev_f:
                fails.append("字段未升序: %s" % cname[:60])
                break
            prev_f = name
    if n_bad:
        fails.append("%d 条方法/字段记录非法（空名/RVA 越界/offset）" % n_bad)

    # 定点断言
    for pkg_pat, kind, key, want in ASSERTS:
        if pkg_pat != "*" and pkg_pat != pkg:
            continue
        if kind == "class":
            ok = r.find_class(key) >= 0
            if not ok:
                fails.append("断言失败: 类 %s 不存在" % key)
        elif kind == "method":
            t, _, rest = key.partition("::")
            m, _, tail = rest.partition("(")
            argc = int(tail.split(")")[0]) if tail else -1
            got = r.find_method(t, m, argc)
            if got is None:
                fails.append("断言失败: 方法 %s 不存在" % key)
            elif want:
                if "rva" in want and got[0] != want["rva"]:
                    fails.append("断言失败: %s rva=%d 期望 %d"
                                 % (key, got[0], want["rva"]))
                if want.get("flags_static") and not (got[2] & MF_STATIC):
                    fails.append("断言失败: %s 应为 static" % key)
        else:
            t, _, f = key.partition("::")
            got = r.find_field(t, f)
            if got is None:
                fails.append("断言失败: 字段 %s 不存在" % key)
            elif want:
                if "offset" in want and got[0] != want["offset"]:
                    fails.append("断言失败: %s offset=%d 期望 %d"
                                 % (key, got[0], want["offset"]))
                if "type" in want and got[2] != want["type"]:
                    fails.append("断言失败: %s type=%s 期望 %s"
                                 % (key, got[2], want["type"]))

    # json.gz 一致性（可选）
    json_path = os.path.join(pkg_dir, "names.json.gz")
    if not fast and os.path.isfile(json_path):
        try:
            with gzip.open(json_path, "rt", encoding="utf-8") as f:
                j = json.load(f)
            jm = len(j.get("methods", {}))
            jc = len(j.get("classes", {}))
            jf = len(j.get("field_meta", {}))
            if jc != r.n_classes or jf != r.n_fields:
                fails.append("names.json.gz 类/字段计数与 kdb 不一致")
            # methods 是 dict：同名同类同 argc 的重载会合并，所以比的是"去重键数"
            if jm != uniq_methods:
                fails.append("names.json.gz 方法去重键 %d != kdb %d" % (jm, uniq_methods))
        except Exception as e:                   # noqa: BLE001
            fails.append("names.json.gz 解析失败: %s" % e)

    stats = {"classes": r.n_classes, "methods": r.n_methods, "fields": r.n_fields,
             "uniq_methods": uniq_methods, "mb": round(size_mb, 2), "meta": meta}
    return pkg, fails, stats


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fast", action="store_true", help="跳过 names.json.gz 校验")
    ap.add_argument("--out", default=OUT)
    args = ap.parse_args()
    dirs = sorted(d for d in glob.glob(os.path.join(args.out, "*"))
                  if os.path.isdir(d) and os.path.isfile(os.path.join(d, "name.kdb")))
    if not dirs:
        print("FAIL: %s 下没有 name.kdb，先跑 dbgen.py build-all" % args.out)
        return 1
    man_path = os.path.join(args.out, "packages.json")
    if os.path.isfile(man_path):
        man = json.load(open(man_path, encoding="utf-8"))
        names = {os.path.basename(d) for d in dirs}
        for p, b in (man.get("packages") or {}).items():
            if b not in names:
                print("FAIL packages.json: %s 映射到不存在的 build %s" % (p, b))
                bad_man = 1
                break
        else:
            print("PASS packages.json  %d 个包 -> %d 套构建"
                  % (len(man.get("packages", {})), len(man.get("builds", {}))))
            bad_man = 0
    else:
        print("WARN 没有 packages.json（运行期需要包名->build 映射）")
        bad_man = 0
    bad = 0
    for d in dirs:
        pkg, fails, st = check_pkg(d, args.fast)
        if fails:
            bad += 1
            print("FAIL %s" % pkg)
            for x in fails[:10]:
                print("   - %s" % x)
        else:
            print("PASS %s  classes=%d methods=%d fields=%d  kdb=%.2fMB"
                  % (pkg, st["classes"], st["methods"], st["fields"], st["mb"]))
    ok = (bad == 0 and bad_man == 0)
    print("%s  %d/%d 构建通过" % ("PASS" if ok else "FAIL", len(dirs) - bad, len(dirs)))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
