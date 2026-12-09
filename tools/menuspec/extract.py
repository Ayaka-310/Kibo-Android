#!/usr/bin/env python3
"""从 Kibo 源码静态抽取菜单结构 -> spec/menu.json (v1 契约)。

来源:
  /storage/emulated/0/Kibo-main/Kibo-main/src/menu_draw.inl
  /storage/emulated/0/Kibo-main/Kibo-main/src/features/*_catalog.json
  /storage/emulated/0/Kibo-main/Kibo-main/include/kibo/menu.hpp
只做静态解析，不执行任何 C++。
"""
import json, re, sys
from pathlib import Path

KIBO = Path("/storage/emulated/0/Kibo-main/Kibo-main")
HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent / "spec" / "menu.json"

PAGES = [
    ("battle", "战斗", 1),
    ("movement", "自由移动", 2),
    ("visual", "视觉", 3),
    ("skin", "皮肤", 8),
    ("hero", "角色", 0),
    ("story", "剧情", 7),
    ("teleport", "传送", 4),
    ("world", "世界", 5),
    ("home", "家园", 4),
    ("settings", "设置", 6),
]
PAGE_IDS = [p[0] for p in PAGES]

# 目录 kind -> 契约 type
KIND2TYPE = {"toggle": "toggle", "number": "slider", "integer": "int",
             "action": "button", "text": "input"}
# 菜单位置导致的类型覆盖
TYPE_OVERRIDE = {
    "movement.collectGroup": "combo",
    "utility.timeMinutes": "slider",
    "app.uiScale": "slider",
    "world.mapTeleport": "input",
    "movement.customUidText": "input",
    "movement.collectKeyword": "text",
    "movement.teleportX": "slider",
    "movement.teleportY": "slider",
    "movement.teleportZ": "slider",
}
LABEL_OVERRIDE = {
    "movement.collectGroup": "收集分类",
    "movement.teleportX": "X 坐标", "movement.teleportY": "Y 坐标", "movement.teleportZ": "Z 坐标",
    "movement.customUidText": "自定义 UID 文本",
    "movement.collectKeyword": "筛选关键词",
    "utility.timeMinutes": "时间点",
    "world.mapTeleport": "触发快捷键",
    "world.selections": "宿舍换装",
    "movement.readPosition": "读取当前位置",
    "app.menu": "呼出菜单",
}
# 菜单热键行统一映射到 Kibo 的 hotkey.<id> 持久化 key
KEYBIND_IDS = {"app.menu", "app.master", "app.storyFocus"}

def read_lines(p):
    return p.read_text(encoding="utf-8").splitlines()

def mask_line(s):
    """把字符串/字符字面量内容替换为空格，去掉 // 注释；引号保留。长度不变。"""
    out, i, q = [], 0, None
    while i < len(s):
        c = s[i]
        if q:
            if c == "\\":
                out.append(" "); i += 1
                if i < len(s):
                    out.append(" "); i += 1
                continue
            if c == q:
                out.append(q); q = None
            else:
                out.append(" ")
        elif c in "\"'":
            q = c; out.append(c)
        elif c == "/" and i + 1 < len(s) and s[i + 1] == "/":
            break
        else:
            out.append(c)
        i += 1
    return "".join(out)

class Src:
    def __init__(self, path):
        self.path = path
        self.raw = read_lines(path)
        self.mask = [mask_line(x) for x in self.raw]
        self.pairs = {}      # (line, col) -> (line, col) 大括号配对
        self.open_at = {}    # line -> [(col, pair)] 该行打开的左括号
        stack = []
        for ln, m in enumerate(self.mask):
            for col, c in enumerate(m):
                if c == "{":
                    stack.append((ln, col))
                    self.open_at.setdefault(ln, []).append(col)
                elif c == "}":
                    if not stack:
                        raise SystemExit(f"unbalanced }} at {ln+1}")
                    op = stack.pop()
                    self.pairs[op] = (ln, col)
        if stack:
            raise SystemExit(f"unbalanced {{ at {stack[0][0]+1}")
        self.enclosing = []  # 每行行首所在块
        stack = []
        for ln, m in enumerate(self.mask):
            self.enclosing.append(tuple(stack[-1]) if stack else None)
            for col, c in enumerate(m):
                if c == "{":
                    stack.append((ln, col))
                elif c == "}":
                    stack.pop()

    def line(self, ln):
        return self.raw[ln]

    def closing_of(self, ln, col):
        return self.pairs[(ln, col)]

    def text(self, l0, l1, c0=0, c1=None):
        parts = []
        for ln in range(l0, l1 + 1):
            s = self.raw[ln]
            if ln == l0:
                s = s[c0:]
            if ln == l1 and c1 is not None:
                s = s[: c1 - (c0 if ln == l0 else 0)]
            parts.append(s)
        return "\n".join(parts)

def load_catalogs():
    """只索引 features 数组里的菜单控件的 id（schedules/modules 的 id 不是菜单项）。"""
    cats = {}
    for p in sorted((KIBO / "src/features").glob("*_catalog.json")):
        text = p.read_text(encoding="utf-8").splitlines()
        doc = json.loads("\n".join(text))
        feats = doc.get("features", [])
        if not feats:
            continue
        id_lines = {}
        for ln, line in enumerate(text, 1):
            m = re.match(r'\s*"id":\s*"([^"]+)"', line)
            if m and m.group(1) not in id_lines:
                id_lines[m.group(1)] = ln
        for f in feats:
            cats[f["id"]] = {"file": str(p.relative_to(KIBO)),
                             "line": id_lines.get(f["id"], 0),
                             "feature": f}
    return cats

# ---- 行内解析工具 ----
CARD_RE = re.compile(r'menu::Card\s+card\s*\(\s*"([^"]+)"(?:\s*,\s*"([^"]*)")?')
CALL_RE = re.compile(r'\b(toggle|number|action_button|action|hotkey_row)\s*\(\s*"([^"]+)"\s*(?:,\s*"([^"]*)")?')
BIND_RE = re.compile(r'\bbinding\s*\(\s*"([^"]+)"')
SLIDER_RE = re.compile(r'(?:ImGui|menu)::Slider\s*\(\s*"##time"')
DRAG_RE = re.compile(r'ImGui::DragFloat\s*\(\s*"##coordinate"')
BTN_RE = re.compile(r'menu::Button\s*\(\s*"([^"]+)"')
IF_RE = re.compile(r'\bif\s*\(')
FOR_RE = re.compile(r'\bfor\s*\(')
ARRAY_RE = re.compile(r'constexpr\s+const\s+char\s*\*\s*(\w+)\[\]\s*\{([^}]*)\}')
LOOPCALL_RE = re.compile(r'\b(toggle|action_button|action)\s*\(\s*(\w+)\s*\[\s*i\s*\]\s*(?:,\s*(\w+)\s*\[\s*i\s*\])?')

def strings_in(s):
    return re.findall(r'"((?:[^"\\]|\\.)*)"', s)

def close_paren(mask, ln, col):
    depth = 0
    for l in range(ln, len(mask)):
        s = mask[l]
        start = col if l == ln else 0
        for c in range(start, len(s)):
            if s[c] == "(":
                depth += 1
            elif s[c] == ")":
                depth -= 1
                if depth == 0:
                    return l, c
    return ln, (len(mask[ln]) - 1 if ln < len(mask) and mask[ln] else 0)

def split_top(s):
    parts, depth, cur, q = [], 0, [], None
    i = 0
    while i < len(s):
        c = s[i]
        if q:
            cur.append(c)
            if c == "\\":
                i += 1
                if i < len(s):
                    cur.append(s[i])
            elif c == q:
                q = None
        elif c in "\"'":
            q = c; cur.append(c)
        elif c in "([{":
            depth += 1; cur.append(c)
        elif c in ")]}":
            depth -= 1; cur.append(c)
        elif c == "," and depth == 0:
            parts.append("".join(cur).strip()); cur = []
        else:
            cur.append(c)
        i += 1
    tail = "".join(cur).strip()
    if tail or parts:
        parts.append(tail)
    return parts

def uint_from_format(fmt):
    if not fmt or "%" not in fmt:
        return None
    tail = re.sub(r'^.*?%[-+ #0-9.]*[a-zA-Z]', "", fmt).strip()
    return tail or None

def fmt_label(fmt):
    """'X %.1f' -> 'X'；'%.0f m' -> None（无文字前缀）"""
    if not fmt or "%" not in fmt:
        return None
    head = fmt.split("%")[0].strip()
    return head or None

NATIVE_DEFAULTS = {
    "app.master": True, "app.storyFocus": False, "app.uiScale": 1.0,
}
CUSTOM_CARD_TITLE = {"vs_fps": "帧率"}
SYNTH = {
    "ui.collection.scan": ("扫描全图", "button"),
    "ui.teleportPoints.save": ("保存当前坐标", "button"),
    "ui.teleportPoints.refresh": ("刷新", "button"),
    "ui.config.save": ("保存配置", "button"),
    "ui.config.load": ("加载配置", "button"),
}

def slug(s):
    return re.sub(r"[^0-9A-Za-z\u4e00-\u9fff]+", "_", s).strip("_")[:24]

class Builder:
    def __init__(self, src, cats):
        self.src = src
        self.cats = cats
        self.page_tab = None
        self.sections = None
        self.sec = None
        self.emitted = {}        # page -> set(ids)
        self.bindings = []       # (page, id, line, section)
        self.views = []          # (page, card, kind, line) 供文档
        self.warnings = []

    # ---------- control 构造 ----------
    def control(self, cid, ui_type=None, label=None, line=None, ui_min=None, ui_max=None,
                ui_step=None, fmt=None, visible=None, extra_default=None):
        cat = self.cats.get(cid, {})
        f = cat.get("feature", {})
        typ = ui_type or TYPE_OVERRIDE.get(cid) or KIND2TYPE.get(f.get("kind", ""), "button")
        if typ not in ("toggle", "slider", "int", "combo", "button", "input", "text"):
            typ = "button"
        out = {"id": cid, "type": typ}
        ctl_label = label or LABEL_OVERRIDE.get(cid) or f.get("label") or cid
        out["label"] = ctl_label
        if typ != "button":
            if extra_default is not None:
                dflt = extra_default
            elif "default" in f:
                dflt = f["default"]
            elif cid in NATIVE_DEFAULTS:
                dflt = NATIVE_DEFAULTS[cid]
            elif typ in ("input", "text"):
                dflt = ""
            else:
                dflt = None
            if dflt is not None:
                out["default"] = dflt
        if cid == "app.uiScale":
            out.setdefault("min", 0.8)
            out.setdefault("max", 1.5)
            out.setdefault("step", 0.01)
            out.setdefault("unit", "x")
        if typ in ("slider", "int", "text", "input") and typ != "input":
            mn = ui_min if ui_min is not None else f.get("min")
            mx = ui_max if ui_max is not None else f.get("max")
            st = ui_step if ui_step is not None else f.get("step")
            if mn is not None:
                out["min"] = mn
            if mx is not None:
                out["max"] = mx
            if st is not None:
                out["step"] = st
            unit = uint_from_format(fmt)
            if unit:
                out["unit"] = unit
        if typ == "combo":
            opts = []
            raw_opts = f.get("options")
            if raw_opts:
                for i, o in enumerate(raw_opts):
                    if isinstance(o, dict):
                        opts.append({"value": o.get("value", i), "label": str(o.get("label", o))})
                    else:
                        opts.append({"value": i, "label": str(o)})
            if opts:
                out["options"] = opts
            if "default" in out and out.get("min") is None and f.get("min") is not None:
                out["min"] = f.get("min")
                out["max"] = f.get("max")
                out["step"] = f.get("step", 1)
        if visible:
            out["visibleWhen"] = visible
        if line is not None:
            out["sourceRef"] = f"src/menu_draw.inl:{line}"
        # 记录
        self.sec["controls"].append(out)
        self.emitted.setdefault(self.page_tab, set()).add(cid)
        return out

    def synth(self, cid, label, line, visible=None):
        kind = SYNTH.get(cid, (label, "button"))[1]
        return self.control(cid, ui_type=kind, label=label, line=line, visible=visible)

    def add_state_note(self, kind, key, line):
        self.views.append({"page": self.page_tab, "card": self.sec["id"] if self.sec else "",
                           "kind": kind, "key": key, "line": line})

    def new_section(self, sid, label, sections=None):
        sec = {"id": sid, "label": label, "controls": []}
        (sections if sections is not None else self.sections).append(sec)
        self.sec = sec
        return sec

    # ---------- 解析 ----------
    def build(self):
        pages = []
        switch_line = None
        for i, line in enumerate(self.src.raw):
            if "switch (state.ui_page)" in line:
                switch_line = i
                break
        if switch_line is None:
            raise SystemExit("switch(state.ui_page) not found")
        case_starts = {}
        for i in range(switch_line, len(self.src.raw)):
            m = re.match(r"\s*case\s+(\d+)\s*:\s*\{", self.src.mask[i])
            if m:
                case_starts[int(m.group(1))] = i
        if len(case_starts) != 10:
            raise SystemExit(f"expected 10 cases, got {sorted(case_starts)}")
        for idx, (pid, plabel, picon) in enumerate(PAGES):
            self.page_tab = pid
            self.emitted[pid] = set()
            self.bindings = [b for b in self.bindings if b[0] != pid]
            start = case_starts[idx]
            open_col = self.src.mask[start].index("{")
            close = self.src.pairs[(start, open_col)][0]
            page = {"id": pid, "label": plabel, "order": idx, "tabs": []}
            if pid == "teleport":
                self.build_teleport(page, start + 1, close - 1)
            else:
                sections = []
                page["tabs"].append({"id": "main", "label": "", "sections": sections})
                self.sections = sections
                if pid == "settings":
                    self.build_settings_prefix(sections)
                self.scan_range(start + 1, close - 1, sections)
                self.attach_missing_bindings(pid)
            pages.append(page)
        return {"version": 1,
                "source": "Kibo 1.0.0 (menu_draw.inl + *_catalog.json + lua_catalog.json)",
                "pages": pages}

    def build_teleport(self, page, l0, l1):
        tabs = [{"id": "map", "label": "常规与地图", "sections": []},
                {"id": "collect", "label": "大世界收集", "sections": []}]
        page["tabs"] = tabs
        # 页内 tab 标签来自 menu_draw.inl 的 ChoiceButton 三元表达式
        for i in range(l0, l1 + 1):
            m = re.search(r'ChoiceButton\s*\(\s*i\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"', self.src.raw[i])
            if m:
                tabs[1]["label"], tabs[0]["label"] = m.group(1), m.group(2)
                break
        # 找到 if (state.ui_teleport_page == 1) 块与 else 块
        if_line = None
        for i in range(l0, l1 + 1):
            if "state.ui_teleport_page == 1" in self.src.mask[i]:
                if_line = i
                break
        if if_line is None:
            raise SystemExit("teleport tab if not found")
        im = re.search(r"\bif\s*\(", self.src.mask[if_line])
        _, pclose = close_paren(self.src.mask, if_line, im.end() - 1)
        brace = self.src.mask[if_line].find("{", pclose)
        collect_close = self.src.pairs[(if_line, brace)][0]
        # else 块（else 在同一行或下一行）
        else_line = collect_close
        for j in range(collect_close, l1 + 1):
            if "else" in self.src.mask[j]:
                else_line = j
                break
        eb = self.src.mask[else_line].find("{")
        map_close = self.src.pairs[(else_line, eb)][0]
        self.sections = tabs[1]["sections"]
        self.scan_range(if_line + 1, collect_close - 1, tabs[1]["sections"])
        self.sections = tabs[0]["sections"]
        self.scan_range(else_line + 1, map_close - 1, tabs[0]["sections"])
        self.attach_missing_bindings("teleport")

    def build_settings_prefix(self, sections):
        sec = self.new_section("sidebar_globals", "全局开关（Kibo 侧栏）", sections)
        self.control("app.storyFocus", ui_type="toggle", label="剧情专注", line=246)
        self.control("app.master", ui_type="toggle", label="全局总开关", line=248)

    def attach_missing_bindings(self, pid):
        for p, cid, line, sec in list(self.bindings):
            if p != pid or cid in self.emitted[pid]:
                continue
            saved = self.sec
            self.sec = sec
            self.control(cid, ui_type="input", label=LABEL_OVERRIDE.get(cid) or None,
                         line=line)
            self.sec = saved

    # ---------- 扫描卡片 ----------
    def scan_range(self, l0, l1, sections):
        i = l0
        while i <= l1:
            m = CARD_RE.search(self.src.raw[i])
            if not m:
                i += 1
                continue
            cid = m.group(1)
            title = m.group(2) or CUSTOM_CARD_TITLE.get(cid, "")
            cols = [c for c in self.src.open_at.get(i, []) if c < m.start()]
            if cols:
                open_line, open_col = i, max(cols)
            else:
                enc = self.src.enclosing[i]
                if enc is None:
                    self.warnings.append(f"card {cid} has no enclosing block")
                    i += 1
                    continue
                open_line, open_col = enc
            close_line, close_col = self.src.pairs[(open_line, open_col)]
            if cid == "tp_tabs":
                i = close_line + 1
                continue
            semi = self.src.mask[i].find(";", m.end())
            if semi >= 0:
                start_line, start_col = i, semi + 1
            else:
                start_line, start_col = i + 1, 0
            if close_line < start_line:
                start_line, start_col = close_line, 0
            self.new_section(cid, title, sections)
            self.parse_card_lines(start_line, close_line, lo=start_col, hi=close_col)
            i = close_line + 1

    # ---------- 卡片内控件 ----------
    def parse_card_lines(self, l0, l1, visible=None, arrays=None, int_arrays=None, lo=0, hi=None):
        arrays = {} if arrays is None else arrays
        int_arrays = {} if int_arrays is None else int_arrays
        i = l0
        while i <= l1:
            raw, mask = self.src.raw[i], self.src.mask[i]
            if raw.strip().startswith("break;"):
                break
            lo_abs = lo if i == l0 else 0
            hi_abs = hi if (i == l1 and hi is not None) else len(raw)
            def inb(pos):
                return pos is not None and pos >= 0 and lo_abs <= pos < hi_abs
            for m in re.finditer(r'constexpr\s+const\s+char\s*\*\s*(\w+)\[\]\s*\{([^}]*)\}', raw):
                arrays[m.group(1)] = (strings_in(m.group(2)), i + 1)
            m = re.search(r'constexpr\s+int\s+(\w+)\[\]\s*\{([^}]*)\}', raw)
            if m:
                int_arrays[m.group(1)] = ([int(x) for x in re.findall(r"-?\d+", m.group(2))], i + 1)
            for sm in re.finditer(r'snapshot\("([^"]+)"\)', raw):
                if inb(sm.start()):
                    self.add_state_note("status", sm.group(1), i + 1)

            # --- 专题控件 ---
            if inb(raw.find("##custom_uid")):
                self.control("movement.customUidText", ui_type="text", line=i + 1)
                i += 1
                continue
            if inb(raw.find("##colsearch")):
                self.control("movement.collectKeyword", ui_type="text", line=i + 1)
                i += 1
                continue
            if inb(raw.find("##name")) and "teleport_name" not in raw:
                i += 1
                continue
            sm = SLIDER_RE.search(raw)
            if sm and inb(sm.start()):
                self.control("utility.timeMinutes", ui_type="slider", line=i + 1,
                             ui_min=0, ui_max=1439, ui_step=1, fmt="HH:MM")
                i += 1
                continue
            if inb(raw.find("world_dorm::Draw")):
                self.control("world.selections", ui_type="combo", line=i + 1, extra_default=0,
                             visible={"id": "world.unlockDormSkins", "equals": True})
                i += 1
                continue
            # --- 合成按钮 ---
            bm = BTN_RE.search(raw)
            if bm and inb(bm.start()):
                label = bm.group(1)
                synth_map = {
                    "扫描全图": "ui.collection.scan",
                    "读取当前位置": "movement.readPosition",
                    "保存当前坐标": "ui.teleportPoints.save",
                    "刷新": "ui.teleportPoints.refresh",
                    "保存配置": "ui.config.save",
                    "加载配置": "ui.config.load",
                }
                if label == "应用":
                    i += 1
                    continue
                if label in synth_map:
                    cid = synth_map[label]
                    if cid == "movement.readPosition":
                        self.control(cid, ui_type="button", label=label, line=i + 1)
                    else:
                        self.synth(cid, label, i + 1)
                    i += 1
                    continue

            # --- 三元 action_button：一个按钮位置两种状态 ---
            tm = re.search(r'action_button\s*\(\s*\w+\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"\s*,'
                           r'\s*\w+\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"', raw)
            if tm and inb(tm.start()):
                self.control(tm.group(1), ui_type="button", label=tm.group(3), line=i + 1)
                self.control(tm.group(2), ui_type="button", label=tm.group(4), line=i + 1)
                i += 1
                continue

            # --- for 循环 ---
            fm = FOR_RE.search(mask)
            if fm and inb(fm.start()) and re.match(r'^\s*\{?\s*for\s*\(', mask):
                close = self.handle_loop(i, fm, arrays, int_arrays, visible)
                i = close + 1
                continue

            # --- if 包装 ---
            im = re.match(r'^\s*\{?\s*if\s*\(', mask)
            if im and inb(im.start()):
                nxt = self.handle_if(i, visible, arrays, int_arrays)
                i = nxt
                continue

            # --- 普通控件调用 ---
            for m in CALL_RE.finditer(raw):
                if not inb(m.start()):
                    continue
                call, cid = m.group(1), m.group(2)
                label = m.group(3)
                args = raw[m.end():]
                rest = split_top(args)
                if call == "hotkey_row":
                    kb = "hotkey." + cid
                    self.control(kb, ui_type="input", label=label, line=i + 1)
                    self.emitted[self.page_tab].add(cid)
                    continue
                if call == "number":
                    arg_text = raw[m.end():].lstrip().lstrip(",")
                    cut = arg_text.find(")")
                    if cut >= 0:
                        arg_text = arg_text[:cut]
                    rest = split_top(arg_text)
                    fmt = strings_in(rest[0])[0] if rest and strings_in(rest[0]) else None
                    mn = None
                    mx = None
                    nums = []
                    for tok in rest[1:]:
                        tok = tok.strip()
                        if re.fullmatch(r"-?(?:\d+(?:\.\d+)?|\.\d+)f?", tok):
                            nums.append(float(tok.rstrip("f")))
                    if len(nums) >= 2:
                        mn, mx = nums[0], nums[1]
                    self.control(cid, ui_type=None, label=label, line=i + 1,
                                 ui_min=mn, ui_max=mx, fmt=fmt, visible=visible)
                elif call == "toggle":
                    self.control(cid, ui_type="toggle", label=label, line=i + 1, visible=visible)
                else:
                    self.control(cid, ui_type="button", label=label, line=i + 1, visible=visible)
            for m in BIND_RE.finditer(raw):
                if inb(m.start()):
                    self.bindings.append((self.page_tab, m.group(1), i + 1, self.sec))
            i += 1

    def handle_loop(self, i, fm, arrays, int_arrays, visible):
        # 括号闭合
        _, pclose = close_paren(self.src.mask, i, fm.end() - 1)
        brace = self.src.mask[i].find("{", pclose)
        if brace < 0:
            return i
        close = self.src.pairs[(i, brace)][0]
        body = range(i, close + 1)
        # 循环体内也可能定义 ids[]/labels[]/times[]（如坐标传送）
        for j in body:
            for m in re.finditer(r'constexpr\s+const\s+char\s*\*\s*(\w+)\[\]\s*\{([^}]*)\}', self.src.raw[j]):
                arrays[m.group(1)] = (strings_in(m.group(2)), j + 1)
            m = re.search(r'constexpr\s+int\s+(\w+)\[\]\s*\{([^}]*)\}', self.src.raw[j])
            if m:
                int_arrays[m.group(1)] = ([int(x) for x in re.findall(r"-?\d+", m.group(2))], j + 1)
        # ids[] / labels[] 驱动
        lc = None
        for j in body:
            m = LOOPCALL_RE.search(self.src.raw[j])
            if m:
                lc = (m, j)
                break
        if lc:
            m, j = lc
            call = m.group(1)
            ids, ids_line = arrays.get(m.group(2), ([], j + 1))
            labels = arrays.get(m.group(3), ([], 0))[0] if m.group(3) else []
            for k, cid in enumerate(ids):
                label = labels[k] if k < len(labels) else None
                if call == "toggle":
                    self.control(cid, ui_type="toggle", label=label, line=ids_line, visible=visible)
                else:
                    self.control(cid, ui_type="button", label=label, line=ids_line, visible=visible)
            return close
        # 坐标 DragFloat 循环
        for j in body:
            if DRAG_RE.search(self.src.raw[j]):
                ids, ids_line = arrays.get("ids", ([], j + 1))
                labels = arrays.get("labels", ([], 0))[0]
                for k, cid in enumerate(ids):
                    self.control(cid, ui_type="slider", line=ids_line, ui_min=-20000,
                                 ui_max=20000, ui_step=0.1,
                                 fmt=labels[k] if k < len(labels) else None, visible=visible)
                return close
        # 时间快捷预设
        if "times" in int_arrays and "labels" in arrays:
            times, times_line = int_arrays["times"]
            labels, labels_line = arrays["labels"]
            for k, t in enumerate(times):
                label = labels[k] if k < len(labels) else f"{t} 分钟"
                self.control(f"utility.timeMinutes.preset.{t}", ui_type="button",
                             label=label, line=labels_line or times_line, visible=visible)
            return close
        # 收集分类 ChoiceButton 网格
        for j in body:
            if "current == i" in self.src.raw[j] or "ChoiceButton(label" in self.src.raw[j]:
                cats = arrays.get("categories", ([], 0))[0]
                ctl = self.control("movement.collectGroup", ui_type="combo", line=j + 1,
                                   visible=visible)
                if cats:
                    ctl["options"] = [{"value": k, "label": c} for k, c in enumerate(cats)]
                return close
        # 其余视为动态列表/状态区
        self.add_state_note("list", self.sec["id"] if self.sec else "", i + 1)
        return close

    def handle_if(self, i, visible, arrays, int_arrays):
        raw, mask = self.src.raw[i], self.src.mask[i]
        im = re.match(r'^\s*\{?\s*if\s*\(', mask)
        _, pclose = close_paren(self.src.mask, i, im.end() - 1)
        cond = raw[im.end():pclose]
        brace = mask.find("{", pclose)
        open_line = i
        if brace < 0:
            j = i + 1
            while j < len(mask) and not mask[j].strip():
                j += 1
            if j < len(mask) and mask[j].strip().startswith("{"):
                brace = mask[j].index("{")
                open_line = j
        close_col = None
        if brace >= 0:
            close_line, close_col = self.src.pairs[(open_line, brace)]
        else:
            close_line = i
        same_line = (brace >= 0 and close_line == open_line)
        group_title = None
        parent = self.sec
        if "CollapsingHeader" in cond:
            titles = strings_in(cond)
            group_title = titles[0] if titles else "扩展"
            self.new_section(f"{parent['id']}.ext", group_title, self.sections)
        vis = visible
        if 'state.desired.at(' in cond:
            ids = strings_in(cond)
            if ids:
                vis = {"id": ids[0], "equals": True}
        if same_line:
            self.emit_inline(raw[brace + 1:close_col], i, vis)
        elif brace >= 0:
            self.parse_card_lines(open_line + 1, close_line - 1, vis, arrays, int_arrays)
        else:
            self.emit_inline(raw[pclose + 1:], i, vis)
        if group_title is not None:
            self.sec = parent
        return close_line + 1

    def emit_inline(self, text, line_no, visible):
        for m in CALL_RE.finditer(text):
            call, cid, label = m.group(1), m.group(2), m.group(3)
            if call == "number":
                self.control(cid, ui_type=None, label=label, line=line_no + 1, visible=visible)
            elif call == "toggle":
                self.control(cid, ui_type="toggle", label=label, line=line_no + 1, visible=visible)
            elif call == "hotkey_row":
                self.control("hotkey." + cid, ui_type="input", label=label, line=line_no + 1)
            else:
                self.control(cid, ui_type="button", label=label, line=line_no + 1, visible=visible)


def validate(spec, src, cats, b):
    errors, warns = [], []
    lines = src.raw
    controls = []
    for page in spec["pages"]:
        if not page["tabs"]:
            errors.append(f"{page['id']}: no tabs")
        for tab in page["tabs"]:
            if not tab["sections"]:
                errors.append(f"{page['id']}/{tab['id']}: no sections")
            for sec in tab["sections"]:
                for c in sec["controls"]:
                    controls.append(c)
    ids = [c["id"] for c in controls]
    for c in controls:
        cid = c["id"]
        if c["type"] not in ("toggle", "slider", "int", "combo", "button", "input", "text"):
            errors.append(f"{cid}: bad type {c['type']}")
        sr = c.get("sourceRef", "")
        if sr:
            try:
                ln = int(sr.rsplit(":", 1)[1])
            except ValueError:
                errors.append(f"{cid}: bad sourceRef {sr}"); ln = 0
            if not (1 <= ln <= len(lines)):
                errors.append(f"{cid}: sourceRef out of range {sr}")
            else:
                probe = cid.split(".")[-1] if cid.startswith("hotkey.") else cid
                hints = {
                    "movement.customUidText": "##custom_uid",
                    "movement.teleportX": "##coordinate",
                    "movement.teleportY": "##coordinate",
                    "movement.teleportZ": "##coordinate",
                    "movement.collectGroup": "current == i",
                    "movement.readPosition": "读取当前位置",
                    "world.selections": "world_dorm::Draw",
                    "app.master": "全局总开关",
                    "utility.timeMinutes": "##time",
                }
                synthetic = cid.startswith("ui.") or cid.startswith("hotkey.") or ".preset." in cid
                hint = hints.get(cid)
                ok = (probe in lines[ln - 1] or cid in lines[ln - 1]
                      or (hint is not None and hint in lines[ln - 1]))
                if not synthetic and not ok:
                    warns.append(f"{cid}: line {ln} 不含 id（{lines[ln-1].strip()[:60]}）")
        if c["type"] in ("slider", "int"):
            if "min" in c and "max" in c and c["min"] > c["max"]:
                errors.append(f"{cid}: min>max")
            if "default" in c and isinstance(c.get("default"), (int, float)):
                if "min" in c and c["default"] < c["min"] - 1e-9:
                    errors.append(f"{cid}: default<min")
                if "max" in c and c["default"] > c["max"] + 1e-9:
                    errors.append(f"{cid}: default>max")
        if c["type"] == "combo" and not c.get("options"):
            warns.append(f"{cid}: combo 无 options")
    expected = set(cats) | set(NATIVE_DEFAULTS) | {"world.selections"}
    emitted = {c["id"] for c in controls
               if not c["id"].startswith("hotkey.") and not c["id"].startswith("ui.")
               and ".preset." not in c["id"]}
    missing = sorted(expected - emitted)
    extra = sorted(emitted - expected)
    if missing:
        errors.append("missing ids: " + ", ".join(missing))
    if extra:
        warns.append("extra ids: " + ", ".join(extra))
    # 每页/每 tab 统计
    stats = []
    for page in spec["pages"]:
        n = sum(len(sec["controls"]) for tab in page["tabs"] for sec in tab["sections"])
        ns = sum(len(tab["sections"]) for tab in page["tabs"])
        stats.append(f"{page['order']}:{page['label']}({n} 控件/{ns} 卡片)")
    return errors, warns, stats, len(controls), len(ids) - len(set(ids))

def main():
    src = Src(KIBO / "src/menu_draw.inl")
    cats = load_catalogs()
    b = Builder(src, cats)
    spec = b.build()
    errors, warns, stats, n_controls, n_dup = validate(spec, src, cats, b)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(spec, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    print(f"pages={len(spec['pages'])} controls={n_controls} unique={n_controls - n_dup} dup={n_dup}")
    print("  " + " | ".join(stats))
    print(f"wrote {OUT} ({OUT.stat().st_size} bytes)")
    for w in b.warnings:
        print("WARN", w)
    for w in warns:
        print("WARN", w)
    for e in errors:
        print("ERROR", e)
    return 1 if errors else 0

if __name__ == "__main__":
    sys.exit(main())

