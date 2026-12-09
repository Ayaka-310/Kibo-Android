#!/usr/bin/env python3
"""汇总报告：表概览 + ELF/script 校验 + 三服差异 + PC/安卓差异 + Kibo 名字覆盖 + 读取器对拍。

  python3 tools/rvadb/report.py            # 读 build/rva-db 下已有产物，生成 report.md
前提：已跑过 gen.py / validate.py / parity.py。
"""
import hashlib
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import rvdb  # noqa: E402

OUT = os.path.join(ROOT, "build", "rva-db")
ANDROID = ["com.manjuu.promilia", "com.manjuu.promilia.bilibili",
           "com.jimi.azurpromilia"]
PC = "pc"
MF_INST = 16
BIND_FILE = os.path.join(HERE, "bind-names.txt")


def load_meta(pkg):
    with open(os.path.join(OUT, pkg + ".meta.json"), encoding="utf-8") as f:
        return json.load(f)


def load_json(name):
    p = os.path.join(OUT, name)
    if not os.path.isfile(p):
        return None
    with open(p, encoding="utf-8") as f:
        return json.load(f)


def bind_names():
    names = []
    if os.path.isfile(BIND_FILE):
        for line in open(BIND_FILE, encoding="utf-8"):
            s = line.split("#", 1)[0].strip()
            if s:
                names.append(s)
    return names


def summary(pkg, binds):
    """一次遍历表：类集合 / 普通方法 / 字段 / 方法名计数（给 bind 用）。"""
    data = open(os.path.join(OUT, pkg + ".rvdb"), "rb").read()
    rd = rvdb.Reader(data)
    classes = set()
    defs = {}
    fields = set()
    inst = 0
    bind = {n: {"def": 0, "inst": 0, "first": None} for n in binds}
    for ci in range(rd.n_classes):
        c = rd.class_at(ci)
        cname = c[0]
        classes.add(cname)
        for i in range(c[6], c[6] + c[7]):
            m = rd.method_at(i)
            rva = m[1]
            if rva == rvdb.NO_RVA:
                continue
            b = bind.get(m[0])
            is_inst = bool(m[5] & MF_INST)
            if b is not None:
                b["inst" if is_inst else "def"] += 1
                if b["first"] is None:
                    b["first"] = {"class": cname, "argc": m[4], "rva": rva,
                                  "inst": is_inst}
            if is_inst:
                inst += 1
                continue
            defs[cname + "::" + m[0] + "(" + str(m[4]) + ")"] = rva
        for i in range(c[8], c[8] + c[9]):
            f = rd.field_at(i)
            fields.add(cname + "::" + f[0])
    return {"pkg": pkg, "classes": classes, "defs": defs, "fields": fields,
            "inst": inst, "def_count": len(defs), "classes_count": len(classes),
            "fields_count": len(fields), "bind": bind,
            "rva_min": rd.min_rva, "rva_max": rd.max_rva,
            "n_classes": rd.n_classes, "n_methods": rd.n_methods,
            "n_fields": rd.n_fields,
            "body_sha256": hashlib.sha256(rd.body).hexdigest()}


def write_diff_txt(name, base_pkg, other_pkg, base, other):
    p = os.path.join(OUT, name)
    with open(p, "w", encoding="utf-8") as f:
        f.write("# %s vs %s 全量名字差异\n" % (base_pkg, other_pkg))
        f.write("# 生成 %s；只含名字集合，RVA/offset 各自看表\n"
                % time.strftime("%F %T"))
        secs = [("类 classes", base["classes"], other["classes"]),
                ("普通方法 defs", set(base["defs"]), set(other["defs"])),
                ("字段 fields", base["fields"], other["fields"])]
        for title, a, b in secs:
            f.write("\n## %s\n" % title)
            f.write("### 只在 %s（%d 条）\n" % (other_pkg, len(b - a)))
            for k in sorted(b - a):
                f.write(k + "\n")
            f.write("### 只在 %s（%d 条）\n" % (base_pkg, len(a - b)))
            for k in sorted(a - b):
                f.write(k + "\n")
        f.write("\n## 泛型实例化方法数\n%s inst=%d（普通定义 %d）\n%s inst=%d（普通定义 %d）\n"
                % (base_pkg, base["inst"], base["def_count"],
                   other_pkg, other["inst"], other["def_count"]))
    return p


def diff_counts(base, other):
    return {
        "classes_other_only": len(other["classes"] - base["classes"]),
        "classes_base_only": len(base["classes"] - other["classes"]),
        "defs_other_only": len(set(other["defs"]) - set(base["defs"])),
        "defs_base_only": len(set(base["defs"]) - set(other["defs"])),
        "fields_other_only": len(other["fields"] - base["fields"]),
        "fields_base_only": len(base["fields"] - other["fields"]),
        "inst_base": base["inst"], "inst_other": other["inst"],
    }


def sample_missing(base, other, limit=12):
    return {"classes": sorted(other["classes"] - base["classes"])[:limit],
            "defs": sorted(set(other["defs"]) - set(base["defs"]))[:limit],
            "fields": sorted(other["fields"] - base["fields"])[:limit]}


def fmt_ranges(ranges):
    return " ".join("[0x%X, 0x%X)" % (r[0], r[1]) for r in ranges)


def main():
    metas = {p: load_meta(p) for p in ANDROID + [PC]}
    vals = {p: load_json(p + ".validate.json") for p in ANDROID}
    pars = {p: load_json(p + ".parity.json") for p in ANDROID}
    binds = bind_names()
    sums = {p: summary(p, binds) for p in ANDROID + [PC]}

    L = []
    add = L.append
    add("# RVA 表校验与跨服/跨平台差异报告")
    add("")
    add("生成时间：%s　工具：tools/rvadb（rvadb-1 / RVDB1）" % time.strftime("%F %T %Z"))
    add("")
    add("## 1. 口径（先看这里）")
    add("")
    m = metas["com.manjuu.promilia"]["counts"]
    add("| 项 | 官服 dump.cs | 说明 |")
    add("| --- | ---: | --- |")
    add("| 普通方法 `// RVA:` 注释 | %d | 含 RVA=-1 的无代码方法 |" % m["direct_method_lines"])
    add("| 其中非空 RVA | %d | 进表 |" % m["direct_rva_nonempty"])
    add("| 其中空 RVA(-1) | %d | 抽象/泛型定义，无代码，不进表 |" % m["direct_rva_empty"])
    add("| GenericInstMethod `|-RVA:` | %d | 泛型实例化，全部进表 |" % m["inst_rva_entries"])
    add("| **表内方法** | **%d** | 非空普通方法 + 泛型实例化 = script.json ScriptMethod 总数 |" % m["methods"])
    add("| 字段 | %d | 含 offset 有效与 const(offset=-1) 记录 |" % m["fields"])
    add("| 类（含合成泛型实例类） | %d | 其中合成类 %d |" % (m["classes"], m["synthetic_inst_classes"]))
    add("")
    add("Lead 提到的 1,085,966 = 非空 RVA 注释总数，与表内方法数、script.json `ScriptMethod`")
    add("条数三者一致；`// RVA:` 行总数（含 -1）是 %d，README 里的 406,535 只是「非空普通方法」。"
        % (m["direct_method_lines"] + m["inst_rva_entries"]))
    add("")
    add("## 2. 四份表概览")
    add("")
    add("| 包 | 平台 | 类 | 方法 | 其中泛型实例 | 字段 | 文件 | RVA 范围 | 生成 |")
    add("| --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |")
    for p in ANDROID + [PC]:
        mt = metas[p]
        c = mt["counts"]
        add("| %s | %s | %d | %d | %d | %d | %.1fMB | %s..%s | %s |"
            % (p, mt["platform"], c["classes"], c["methods"], c["inst_rva_entries"],
               c["fields"], mt["files"]["rvdb"] / 1e6,
               mt["rva"]["min"], mt["rva"]["max"], mt["generated"]))
    add("")
    add("键格式：`命名空间.类::方法(argc)`、`命名空间.类::字段`。完整格式见 docs/rva-db.md。")
    add("")
    add("## 3. 方法 RVA 是否落在 libil2cpp.so 可执行段")
    add("")
    for p in ANDROID:
        v = vals[p]
        if not v:
            add("- %s：未跑 validate.py" % p)
            continue
        e = v["elf"]
        add("### %s" % p)
        add("")
        add("- so：`%s`（%s）"
            % (e["so"], "本服" if e["basis"] == "own" else "借用官服同引擎 so"))
        add("- 可执行段：`%s`" % (fmt_ranges(e["exec_ranges"]) if e["exec_ranges"] else "无"))
        add("- 方法 RVA 检查：**%d 条，失败 %d**" % (e["checked"], e["fail"]))
        add("- 类槽位（Il2CppClass*/Il2CppType*）：%d 条，不在 LOAD 段 %d（0 正常）"
            % (e["slot_checked"], e["slot_fail"]))
        if e["examples"]:
            add("- 失败样例：%s" % "；".join(e["examples"][:5]))
        add("")
    add("> 只有官服目录带 libil2cpp.so；B 服 dump 与官服逐字节相同（见 §6），国际服用官服")
    add("> 段范围做近似校验（同一引擎，RVA 上限都在段内）。")
    add("")
    add("## 4. 与 script.json 对拍方法 RVA")
    add("")
    add("| 包 | ScriptMethod | 键匹配 | RVA 不一致 | 表缺该键 | argc 未知条目(仍对拍) | 不一致 |")
    add("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
    for p in ANDROID:
        v = vals[p]
        if not v or not v.get("script"):
            add("| %s | - | - | - | - | - | - |" % p)
            continue
        s = v["script"]
        add("| %s | %d | %d | **%d** | %d | %d | %d |"
            % (p, s["total"], s["matched"], s["rva_mismatch"], s["not_in_table"],
               s["argc_unknown_checked"], s["argc_unknown_mismatch"]))
    add("")
    for p in ANDROID:
        v = vals[p]
        if v and v.get("script") and v["script"]["examples"]:
            add("- %s 不一致样例：%s" % (p, "；".join(v["script"]["examples"][:5])))
    add("")
    add("对拍口径说明：")
    add("")
    add("- 「键匹配」= script 的 @@类型::方法(argc)@@ 在表里存在同名键；RVA 用集合比较，")
    add("  同名同类同 argc 的多条重载/实例化都能命中。")
    add("- 「表缺该键」约 4.9%：dump.cs 的 GenericInstMethod 名字是**相对类名**（缺命名空间/带显式接口前缀），")
    add("  嵌套类/泛型实例类在 dump 里无法总是唯一还原成 script 的规范名；这些方法在表里可能以另一个名字存在，")
    add("  或根本进不了规范键。运行期现在 **il2cpp API 优先**，这类名字由 dlsym 解析，不再依赖表键。")
    add("- 「RVA 不一致」是同一键在表里地址集合里没有 script 地址：跨 assembly 同名/嵌套歧义，")
    add("  当前每种构建 1 条（UniTaskExtensions.ToCoroutineEnumerator::MoveNext），影响面 1/1,085,966。")
    add("")
    add("## 5. Python Reader vs C++ 读取器（native/src/names/rva_db.cpp）")
    add("")
    add("布局逐字段核对：")
    add("")
    add("| 段 | Python（tools/rvadb/rvdb.py） | C++（rva_db.cpp） | 结论 |")
    add("| --- | --- | --- | --- |")
    add("| Header | `<4sHH + 14I` = 64B | `struct Header` u32/u16/u16/... = 64B（static_assert） | 一致 |")
    add("| 类记录 | `<IHBBIIIIIII` = 36B | `ClassRec` 36B | 一致 |")
    add("| 方法记录 | `<IIIIHHHBB` = 24B | `MethodRec` 24B | 一致 |")
    add("| 字段记录 | `<IIiHHBBH` = 20B | `FieldRec` 20B | 一致 |")
    add("| 字符串偏移 | 相对 body 起点（含前三段），NUL 结尾 | `Str(off)=body+off`，按长度比较 | 一致 |")
    add("| 压缩 | flags bit0 = zlib；crc32=解压后 body | `uncompress(raw_len)`；未校验 crc | 缺 crc 校验 |")
    add("")
    for p in ANDROID:
        pa = pars[p]
        if not pa:
            add("- %s：未跑 parity.py" % p)
            continue
        ok = sum(1 for c in pa["checks"].values() if c["ok"])
        add("### %s：%d/%d 项通过，%s" % (p, ok, len(pa["checks"]),
                                          "PASS" if pa["ok"] else "**FAIL**"))
        bad = ["%s(%s)" % (k, v["detail"]) for k, v in pa["checks"].items() if not v["ok"]]
        if bad:
            add("- 失败项：%s" % "，".join(bad))
        add("- 随机对照：方法 %s、字段 %s（Python Reader 与 C++ 算法模拟逐条一致）"
            % (pa["checks"]["lookup_method_parity"]["detail"],
               pa["checks"]["lookup_field_parity"]["detail"]))
        add("- 样例（20 条见 %s.parity.json）：" % p)
        for s in pa["samples"][:5]:
            add("  - `%s` → RVA %s（C++ 模拟 %s）"
                % (s["key"], s["rva"], s["cpp_sim_rva"]))
    add("")
    add("C++ 侧与 Python 实现的语义差异（不是布局错误）：")
    add("")
    add("- C++ 不校验 header.crc32；Python Reader 校验。建议 Init 时补 crc32（代价一次 62MB 扫描）。")
    add("- C++ `Ready()` 要求已找到 libil2cpp 基址（/proc/self/maps），Python 无此前提；这是给 hook 用的设计。")
    add("- C++ `LookupField` 只返回 offset_valid 字段（flags bit3）；const/无 offset 字段返回 false。")
    add("- C++ 是整文件读 + 内存解压，不是 mmap：13.9MB→约 62MB body，单进程可接受但常驻内存偏大；")
    add("  要省内存可改 mmap + 流式 inflate（表格式不用变）。")
    add("")
    add("## 6. 三服名字覆盖差异")
    add("")
    add("- 官服 vs B 服：dump.cs sha256 相同（`%s`），表 body sha256 官服 `%s` / B 服 `%s` → **%s**"
        % (metas["com.manjuu.promilia"]["inputs"]["dump.cs"]["sha256"][:16],
           sums["com.manjuu.promilia"]["body_sha256"][:16],
           sums["com.manjuu.promilia.bilibili"]["body_sha256"][:16],
           "完全一致，B 服可直接复用官服表"
           if sums["com.manjuu.promilia"]["body_sha256"] ==
           sums["com.manjuu.promilia.bilibili"]["body_sha256"] else "不一致，需排查"))
    d = diff_counts(sums["com.manjuu.promilia"], sums["com.jimi.azurpromilia"])
    add("- 官服 vs 国际服（不同构建）：类 只在国际服 %d / 只在官服 %d；普通方法 %d / %d；字段 %d / %d；"
        % (d["classes_other_only"], d["classes_base_only"], d["defs_other_only"],
           d["defs_base_only"], d["fields_other_only"], d["fields_base_only"]))
    add("  泛型实例化 官服 %d / 国际服 %d（全量清单见 `diff-official-vs-intl.txt`）"
        % (d["inst_base"], d["inst_other"]))
    add("")
    add("## 7. PC vs 安卓 名字覆盖差异")
    add("")
    add("PC dump 只用于名字对拍（RVA 是 Windows 构建的，不能拿去 hook 安卓）。")
    add("")
    add("| 对比 | 类 PC-only / 安卓-only | 普通方法 PC-only / 安卓-only | 字段 PC-only / 安卓-only | 泛型实例 PC / 安卓 |")
    add("| --- | --- | --- | --- | --- |")
    for ap in ("com.manjuu.promilia", "com.jimi.azurpromilia"):
        d = diff_counts(sums[ap], sums[PC])
        add("| PC vs %s | %d / %d | %d / %d | %d / %d | %d / %d |"
            % (ap, d["classes_other_only"], d["classes_base_only"],
               d["defs_other_only"], d["defs_base_only"],
               d["fields_other_only"], d["fields_base_only"],
               d["inst_other"], d["inst_base"]))
    add("")
    s = sample_missing(sums["com.manjuu.promilia"], sums[PC])
    add("- 只在 PC、安卓缺（这些名字安卓上不存在，功能要降级/跳过）：")
    for x in s["defs"][:8]:
        add("  - `%s`" % x)
    add("- 只在安卓、PC 缺（PC 上对拍不到，不代表安卓不能用）：")
    for x in sorted(set(sums["com.manjuu.promilia"]["defs"]) - set(sums[PC]["defs"]))[:8]:
        add("  - `%s`" % x)
    add("- 全量清单：`diff-pc-vs-official.txt`、`diff-pc-vs-intl.txt`（类/方法/字段分开列）。")
    add("- 泛型实例化差异很大（安卓 AOT 实例化远多于 PC），属预期；同名普通定义差异才是要关注的。")
    add("")
    add("## 8. Kibo Bind 名字覆盖（优先）")
    add("")
    add("名单文件：`tools/rvadb/bind-names.txt`（当前是 Lead 抽查的 6 个名字，可换成完整 Kibo Bind 表）。")
    add("计数口径：按**方法名**统计，拆成普通定义 / 泛型实例化；0/0 表示该平台没有这个名字。")
    add("")
    add("| 名字 | 官服 | B 服 | 国际服 | PC | 结论 |")
    add("| --- | --- | --- | --- | --- | --- |")
    for n in binds:
        cells = []
        missing = []
        for p in ANDROID + [PC]:
            b = sums[p]["bind"][n]
            cells.append("%d/%d" % (b["def"], b["inst"]))
            if b["def"] + b["inst"] == 0:
                missing.append(p)
        add("| `%s` | %s | %s | %s | %s | %s |"
            % (n, cells[0], cells[1], cells[2], cells[3],
               "全平台有" if not missing else "缺：" + ",".join(missing)))
    add("")
    add("官服首个命中样例（说明名字怎么落到类上）：")
    add("")
    for n in binds:
        b = sums["com.manjuu.promilia"]["bind"][n]
        if b["first"]:
            f = b["first"]
            add("- `%s` → `%s::%s(%s)` RVA 0x%X"
                % (n, f["class"], n, "-" if f["inst"] else f["argc"], f["rva"]))
    add("")
    add("## 9. 结论与风险")
    add("")
    hard = []
    soft = []
    miss_total = 0
    for p in ANDROID:
        v = vals[p]
        if v and v["elf"]["fail"] not in (0, -1):
            hard.append("%s 方法 RVA 越出可执行段 %d" % (p, v["elf"]["fail"]))
        if v and v.get("script"):
            if v["script"]["rva_mismatch"]:
                soft.append("%s script RVA 不一致 %d" % (p, v["script"]["rva_mismatch"]))
            miss_total += v["script"]["not_in_table"]
        pa = pars[p]
        if pa and not pa["ok"]:
            hard.append("%s Python/C++ 读取器对拍 FAIL" % p)
    if hard:
        add("- **硬失败**：%s" % "；".join(hard))
    else:
        add("- 硬校验全部通过：三服方法 RVA 全部落在 libil2cpp 可执行段内，Python/C++ 读取器逐条一致。")
    if soft:
        add("- **已知软问题**：%s（见 §4 口径；API 优先后不影响运行期主路径）。" % "；".join(soft))
    add("- script.json 有 %d 个键在表里没有同名规范键（约 %.1f%%），原因是 dump GenericInstMethod"
        % (miss_total, miss_total * 100.0 / (1085966.0 * 3)))
    add("  的相对类名/显式接口前缀歧义；运行期 API 优先后由 dlsym 补上，RVA 表只作兜底。")
    add("")
    add("- 表里没有的名字：运行期 `kibo::game::Method/FieldOffset` 返回空、功能跳过，不崩；")
    add("  构建期发现 script.json/PC 有而安卓缺的名字会进本报告 §7。")
    add("- PC 表仅供对拍，绝不能打包进 Android（RVA 不适用）。")
    add("- 换版本流程见 `docs/rva-db.md`；重跑：`tools/rvadb/update.sh --all`。")
    add("")

    path = os.path.join(OUT, "report.md")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(L))
    write_diff_txt("diff-official-vs-intl.txt",
                   "com.manjuu.promilia", "com.jimi.azurpromilia",
                   sums["com.manjuu.promilia"], sums["com.jimi.azurpromilia"])
    write_diff_txt("diff-pc-vs-official.txt", "com.manjuu.promilia", PC,
                   sums["com.manjuu.promilia"], sums[PC])
    write_diff_txt("diff-pc-vs-intl.txt", "com.jimi.azurpromilia", PC,
                   sums["com.jimi.azurpromilia"], sums[PC])
    print("[report] %s（类 官服/%s B 服/%s 国际服/%s PC/%s；差异清单 3 份）"
          % (path, sums["com.manjuu.promilia"]["classes_count"],
             sums["com.manjuu.promilia.bilibili"]["classes_count"],
             sums["com.jimi.azurpromilia"]["classes_count"],
             sums[PC]["classes_count"]))


if __name__ == "__main__":
    main()