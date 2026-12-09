#!/usr/bin/env python3
"""RVDB1 读取器对拍：Python 参考实现（tools/rvadb/rvdb.py） vs C++ 实现（native/src/names/rva_db.cpp）。

C++ 侧依赖 android/log.h，不能在桌面跑；这里按 rva_db.cpp 的字段布局与查找算法**独立重写**
一份纯 Python 模拟（结构体偏移、二分、memcmp 语义、argc 通配、offset_valid 都与 C++ 一致），
再和 Python Reader 的查询结果逐条比对。

  python3 tools/rvadb/parity.py --pkg com.manjuu.promilia
输出：build/rva-db/<pkg>.parity.json（report.py 写进 report.md）
"""
import argparse
import hashlib
import json
import os
import random
import struct
import sys
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import rvdb  # noqa: E402

OUT_DEFAULT = os.path.join(ROOT, "build", "rva-db")

# rva_db.cpp 里的常量（逐字对照）
CLS = struct.Struct("<IHBBIIIIIII")   # 36
MTH = struct.Struct("<IIIIHHHBB")     # 24
FLD = struct.Struct("<IIiHHBBH")      # 20
HDR = struct.Struct("<4sHH" + "I" * 14)
NO_RVA = 0xFFFFFFFF
FF_OFFSET_VALID = 8
MF_INST = 16


def _nul(body, off, length):
    return length == 0 or body[off + length] == 0


class CppSim:
    """native/src/names/rva_db.cpp 的逐行等价模拟（只做查表，不碰 il2cpp 基址）。"""

    def __init__(self, data):
        (self.magic, self.version, self.flags, self.n_classes, self.n_methods,
         self.n_fields, self.n_strings, self.off_meta, self.len_meta,
         self.off_body, self.len_body, self.crc, self.file_size, self.raw_len,
         self.min_rva, self.max_rva, self.reserved) = HDR.unpack_from(data, 0)
        assert self.magic == b"RVDB" and self.version == 1
        assert self.off_body + self.len_body <= len(data)
        raw = data[self.off_body:self.off_body + self.len_body]
        self.body = zlib.decompress(raw) if (self.flags & 1) else raw
        self.off_methods = CLS.size * self.n_classes
        self.off_fields = self.off_methods + MTH.size * self.n_methods
        assert len(self.body) >= self.off_fields + FLD.size * self.n_fields

    def cls(self, i):
        no, nl, fl, img, tok, ti, var, mf, mc, ff, fc = CLS.unpack_from(
            self.body, CLS.size * i)
        return dict(name=self.body[no:no + nl], name_off=no, name_len=nl,
                    flags=fl, token=tok, ti=ti, var=var,
                    mfirst=mf, mcount=mc, ffirst=ff, fcount=fc)

    def mth(self, i):
        no, rva, ro, po, nl, rl, pl, argc, fl = MTH.unpack_from(
            self.body, self.off_methods + MTH.size * i)
        return dict(name=self.body[no:no + nl], rva=rva, argc=argc, flags=fl,
                    ret=self.body[ro:ro + rl], params=self.body[po:po + pl])

    def fld(self, i):
        no, to, off, nl, tl, fl, _p, _p2 = FLD.unpack_from(
            self.body, self.off_fields + FLD.size * i)
        return dict(name=self.body[no:no + nl], type=self.body[to:to + tl],
                    offset=off, flags=fl)

    @staticmethod
    def cmp_class(rec, name):
        # C++ CompareClass：min(len) memcmp，然后比长度
        a, n = rec["name"], min(rec["name_len"], len(name))
        r = (a[:n] > name[:n]) - (a[:n] < name[:n])
        if r != 0:
            return r
        if rec["name_len"] < len(name):
            return -1
        if rec["name_len"] > len(name):
            return 1
        return 0

    def find_class(self, name):
        lo, hi = 0, self.n_classes
        while lo < hi:
            mid = lo + (hi - lo) // 2
            r = self.cmp_class(self.cls(mid), name)
            if r < 0:
                lo = mid + 1
            elif r > 0:
                hi = mid
            else:
                return mid
        return -1

    def lookup_method(self, full, argc):
        if b"::" not in full:
            return None
        cls, meth = full.split(b"::", 1)
        ci = self.find_class(cls)
        if ci < 0:
            return None
        c = self.cls(ci)
        for i in range(c["mfirst"], c["mfirst"] + c["mcount"]):
            m = self.mth(i)
            if m["rva"] in (NO_RVA, 0):
                continue
            if len(m["name"]) != len(meth) or m["name"] != meth:
                continue
            if argc >= 0 and m["argc"] != argc:
                continue
            if m["rva"] < self.min_rva or m["rva"] > self.max_rva:
                continue
            return m["rva"]
        return None

    def lookup_field(self, full):
        if b"::" not in full:
            return None
        cls, fld = full.split(b"::", 1)
        ci = self.find_class(cls)
        if ci < 0:
            return None
        c = self.cls(ci)
        for i in range(c["ffirst"], c["ffirst"] + c["fcount"]):
            f = self.fld(i)
            if len(f["name"]) != len(fld) or f["name"] != fld:
                continue
            if not (f["flags"] & FF_OFFSET_VALID):
                return None
            return f["offset"]
        return None


def run(pkg, out, samples=20):
    t0 = time.time()
    path = os.path.join(out, pkg + ".rvdb")
    data = open(path, "rb").read()
    meta = json.load(open(os.path.join(out, pkg + ".meta.json"), encoding="utf-8"))
    ref = rvdb.Reader(data)
    sim = CppSim(data)
    res = {"pkg": pkg, "generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
           "checks": {}, "samples": [], "field_samples": [], "notes": []}

    def chk(name, ok, detail=""):
        res["checks"][name] = {"ok": bool(ok), "detail": detail}

    chk("header.size_64", HDR.size == 64 and sim.magic == b"RVDB")
    chk("struct.size_cls_36", CLS.size == 36)
    chk("struct.size_mth_24", MTH.size == 24)
    chk("struct.size_fld_20", FLD.size == 20)
    chk("counts_vs_meta",
        [sim.n_classes, sim.n_methods, sim.n_fields] ==
        [meta["counts"]["classes"], meta["counts"]["methods"], meta["counts"]["fields"]],
        "%d/%d/%d" % (sim.n_classes, sim.n_methods, sim.n_fields))
    chk("crc32", (zlib.crc32(sim.body) & 0xFFFFFFFF) == sim.crc)
    chk("raw_len", len(sim.body) == sim.raw_len)
    chk("sections_fit", len(sim.body) >=
        sim.off_fields + FLD.size * sim.n_fields)

    # 字符串偏移与 NUL 终止（全类名 + 抽样方法/字段）
    rnd = random.Random(20261208)
    bad_str = 0
    for i in range(sim.n_classes):
        c = sim.cls(i)
        if c["name_off"] + c["name_len"] + 1 > len(sim.body) or \
                not _nul(sim.body, c["name_off"], c["name_len"]):
            bad_str += 1
    # 上面循环只取样索引，真正校验在下面逐个记录字段
    bad_str2 = 0
    for _ in range(3000):
        i = rnd.randrange(sim.n_methods)
        no, _rva, ro, po, nl, rl, pl, _a, _f = MTH.unpack_from(
            sim.body, sim.off_methods + MTH.size * i)
        for off, ln in ((no, nl), (ro, rl), (po, pl)):
            if off + ln + 1 > len(sim.body) or not _nul(sim.body, off, ln):
                bad_str2 += 1
    chk("strings_nul_terminated", bad_str == 0 and bad_str2 == 0,
        "class_bad=%d method_field_bad=%d" % (bad_str, bad_str2))

    # 排序性（C++ 二分/线性查找的前提）
    sorted_cls = True
    prev = b""
    for i in range(sim.n_classes):
        c = sim.cls(i)
        if i and c["name"] <= prev:
            sorted_cls = False
            break
        prev = c["name"]
    sorted_m = sorted_f = True
    for i in range(sim.n_classes):
        c = sim.cls(i)
        last = None
        for k in range(c["mfirst"], c["mfirst"] + c["mcount"]):
            m = sim.mth(k)
            cur = (m["name"], m["argc"])
            if last is not None and cur < last:
                sorted_m = False
                break
            last = cur
        if not sorted_m:
            break
        last = None
        for k in range(c["ffirst"], c["ffirst"] + c["fcount"]):
            f = sim.fld(k)
            if last is not None and f["name"] < last:
                sorted_f = False
                break
            last = f["name"]
        if not sorted_f:
            break
    chk("sorted_classes", sorted_cls)
    chk("sorted_methods_per_class", sorted_m)
    chk("sorted_fields_per_class", sorted_f)

    # 20 个随机方法 + 20 个字段：Python Reader vs C++ 模拟
    n_ok = n_bad = 0
    for _ in range(samples * 3):
        ci = rnd.randrange(sim.n_classes)
        c = ref.class_at(ci)
        if c[7] == 0:
            continue
        mi = c[6] + rnd.randrange(c[7])
        m = ref.method_at(mi)
        full = ("%s::%s" % (c[0], m[0])).encode()
        py = ref.find_method(c[0], m[0], m[4])
        cpp = sim.lookup_method(full, m[4])
        ok = py is not None and cpp == py["rva"]
        n_ok += ok
        n_bad += (not ok)
        if len(res["samples"]) < samples:
            res["samples"].append({
                "key": "%s::%s(%d)" % (c[0], m[0], m[4]),
                "rva": hex(py["rva"]) if py else None,
                "cpp_sim_rva": hex(cpp) if cpp is not None else None,
                "inst": bool(m[5] & MF_INST), "ok": ok,
            })
        if n_ok >= samples:
            break
    # 字段
    f_ok = f_bad = 0
    for _ in range(samples * 5):
        ci = rnd.randrange(sim.n_classes)
        c = ref.class_at(ci)
        if c[9] == 0:
            continue
        fi = c[8] + rnd.randrange(c[9])
        f = ref.field_at(fi)
        full = ("%s::%s" % (c[0], f[0])).encode()
        py = ref.find_field(c[0], f[0])
        cpp = sim.lookup_field(full)
        want = py["offset"] if (py and (py["flags"] & FF_OFFSET_VALID)) else None
        ok = cpp == want
        f_ok += ok
        f_bad += (not ok)
        if len(res["field_samples"]) < samples:
            res["field_samples"].append({
                "key": "%s::%s" % (c[0], f[0]),
                "offset": py["offset"] if py else None,
                "offset_valid": bool(py and (py["flags"] & FF_OFFSET_VALID)),
                "cpp_sim_offset": cpp, "ok": ok,
            })
        if f_ok >= samples:
            break
    chk("lookup_method_parity", n_bad == 0, "%d/%d" % (n_ok, n_ok + n_bad))
    chk("lookup_field_parity", f_bad == 0, "%d/%d" % (f_ok, f_ok + f_bad))

    # 边界：不存在名字 / 无 "::" / 任意 argc
    bogus = b"No.Such.Class::Nope"
    chk("miss_returns_none", sim.lookup_method(bogus, 2) is None and
        sim.lookup_field(b"UnityEngine.Vector3::no_such_field") is None)
    chk("malformed_key", sim.lookup_method(b"no_separator", 1) is None)
    any_argc = 0
    matched_any = 0
    for _ in range(50):
        ci = rnd.randrange(sim.n_classes)
        c = ref.class_at(ci)
        if c[7] == 0:
            continue
        m = ref.method_at(c[6] + rnd.randrange(c[7]))
        any_argc += 1
        first = ref.find_method(c[0], m[0], -1)   # argc=-1 应命中类内排序第一条
        if first is not None and \
                sim.lookup_method(("%s::%s" % (c[0], m[0])).encode(), -1) == first["rva"]:
            matched_any += 1
    chk("argc_wildcard", any_argc > 0 and matched_any == any_argc,
        "%d/%d" % (matched_any, any_argc))

    res["notes"] = [
        "C++ 侧未校验 header.crc32（Python Reader 校验）；建议 Init 时补 crc32。",
        "C++ Ready() 未就绪时所有查询返回 false，Python Reader 没有这个前提。",
        "C++ LookupField 要求 field flags bit3(offset_valid)，会跳过 const/无 offset 字段；Python find_field 会返回 offset=-1，两者语义不同（C++ 更严格）。",
        "C++ 用整文件 fread + uncompress（峰值约 文件大小 + raw body），不是 mmap；13.9MB 压缩/62MB 解压，单进程可接受。",
        "C++ 查找按类内线性扫描（方法数一般几十~几百）；Python 参考同样线性，结果一致。",
        "类名排序假设：表按 UTF-8 字节序排序；类名均为 ASCII，Python 的 str 排序与字节序一致。",
    ]
    res["ok"] = all(v["ok"] for v in res["checks"].values())
    res["elapsed_s"] = round(time.time() - t0, 1)
    with open(os.path.join(out, pkg + ".parity.json"), "w", encoding="utf-8") as f:
        json.dump(res, f, ensure_ascii=False, indent=1)
    print("[parity] %-32s %s  method %s  field %s  %.0fs"
          % (pkg, "PASS" if res["ok"] else "FAIL",
             res["checks"]["lookup_method_parity"]["detail"],
             res["checks"]["lookup_field_parity"]["detail"], res["elapsed_s"]))
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pkg", default="com.manjuu.promilia")
    ap.add_argument("--out", default=OUT_DEFAULT)
    a = ap.parse_args()
    res = run(a.pkg, a.out)
    raise SystemExit(0 if res["ok"] else 1)


if __name__ == "__main__":
    main()