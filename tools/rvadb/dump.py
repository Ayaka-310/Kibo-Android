#!/usr/bin/env python3
"""按名字查 RVA 表（人/脚本用），也可当格式自检。

  python3 tools/rvadb/dump.py --pkg com.manjuu.promilia --method "Lens.LRoundedImage::set_cornerRadius(1)"
  python3 tools/rvadb/dump.py --pkg pc --field "UnityEngine.Vector3::x"
  python3 tools/rvadb/dump.py --pkg com.manjuu.promilia --cls "UnityEngine.Vector3"
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import rvdb  # noqa: E402

OUT = os.path.join(ROOT, "build", "rva-db")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pkg", default="com.manjuu.promilia")
    ap.add_argument("--method", action="append", default=[])
    ap.add_argument("--field", action="append", default=[])
    ap.add_argument("--cls", action="append", default=[])
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    path = os.path.join(OUT, a.pkg + ".rvdb")
    rd = rvdb.Reader(open(path, "rb").read())
    res = {"pkg": a.pkg, "classes": rd.n_classes, "methods": rd.n_methods,
           "fields": rd.n_fields, "lookup": {}}
    for key in a.method:
        cls, _, rest = key.partition("::")
        if not rest:
            res["lookup"][key] = {"error": "格式应为 类::方法(argc)"}
            continue
        meth, _, argc_s = rest.rpartition("(")
        argc = int(argc_s.rstrip(")")) if argc_s else -1
        got = rd.find_method(cls, meth, argc)
        res["lookup"][key] = (dict(got, rva=hex(got["rva"])) if got
                              else {"found": False})
    for key in a.field:
        cls, _, fld = key.partition("::")
        got = rd.find_field(cls, fld)
        res["lookup"][key] = got if got else {"found": False}
    for key in a.cls:
        ci = rd.find_class(key)
        if ci < 0:
            res["lookup"][key] = {"found": False}
        else:
            c = rd.class_at(ci)
            res["lookup"][key] = {"found": True, "token": hex(c[3]),
                                  "type_info_rva": hex(c[4]) if c[4] != rvdb.NO_RVA else None,
                                  "type_var_rva": hex(c[5]) if c[5] != rvdb.NO_RVA else None,
                                  "methods": c[7], "fields": c[9]}
    if a.json or (not a.method and not a.field and not a.cls):
        print(json.dumps(res, ensure_ascii=False, indent=1))
        return
    for k, v in res["lookup"].items():
        print("%-70s %s" % (k, json.dumps(v, ensure_ascii=False)))


if __name__ == "__main__":
    main()
