#!/usr/bin/env python3
"""校验：菜单实际会渲染的每个非 ASCII 字符，都在 ImGui 字体 atlas 的字形范围里。

atlas ranges = menu_ui.cpp 里的 fixed UI 文案 + spec/menu.json 的 label/unit + 标点区段。
字体本身是否含该字形由 build_apk.sh 之外的宿主测试保证（DroidSansFallback 已 100% 覆盖）。

用法: python3 tools/check_font_ranges.py [--verbose]
退出码: 0 全覆盖；1 有缺字（会打印缺字和出处）。
"""
import json
import re
import sys
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "native", "src")
SPEC = os.path.join(ROOT, "spec", "menu.json")


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def fixed_text():
    src = read(os.path.join(NATIVE, "menu_ui.cpp"))
    m = re.search(r"std::string text =(.*?);", src, re.S)
    if not m:
        raise SystemExit("找不到 menu_ui.cpp 里的 fixed UI 文案块")
    return "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))


def spec_labels():
    d = json.loads(read(SPEC))
    out = []
    for p in d.get("pages", []):
        out.append(p.get("label", ""))
        for t in p.get("tabs", []):
            out.append(t.get("label", ""))
            for s in t.get("sections", []):
                out.append(s.get("label", ""))
                for c in s.get("controls", []):
                    out.append(c.get("label", ""))
                    out.append(c.get("unit", ""))
    return "".join(out)


def ui_literals():
    """native 源码里所有字符串字面量（去掉行注释）。"""
    out = []
    for name in sorted(os.listdir(NATIVE)):
        if not name.endswith((".cpp", ".hpp")):
            continue
        for line in read(os.path.join(NATIVE, name)).splitlines():
            line = re.sub(r"//.*$", "", line)
            out.extend(re.findall(r'"((?:[^"\\]|\\.)*)"', line))
    jni = os.path.join(NATIVE, "jni")
    if os.path.isdir(jni):
        for name in sorted(os.listdir(jni)):
            if not name.endswith((".cpp", ".hpp")):
                continue
            for line in read(os.path.join(jni, name)).splitlines():
                line = re.sub(r"//.*$", "", line)
                out.extend(re.findall(r'"((?:[^"\\]|\\.)*)"', line))
    return "".join(out)


def punct_ok(cp):
    return (0x20 <= cp <= 0xFF or 0x2000 <= cp <= 0x206F
            or 0x3000 <= cp <= 0x30FF or 0xFF00 <= cp <= 0xFFEF)


def main():
    covered = set(fixed_text()) | set(spec_labels())
    missing = {}
    for line in ui_literals().splitlines():
        pass
    text = ui_literals()
    for ch in text:
        cp = ord(ch)
        if cp < 0xA0 or punct_ok(cp) or ch in covered:
            continue
        missing[ch] = missing.get(ch, 0) + 1
    if not missing:
        print("字体字形范围: OK（UI/菜单文案全部覆盖）")
        return 0
    print("字体字形范围: 缺 %d 个字符: %s" % (len(missing), "".join(sorted(missing))), file=sys.stderr)
    print("把这些字加进 menu_ui.cpp 的 fixed UI 文案块（AddChineseFont）", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
