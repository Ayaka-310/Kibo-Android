#!/usr/bin/env python3
"""Il2CppDumper dump.cs 流式解析：类 / 字段 offset / 方法 RVA / 泛型实例化 RVA。

dump.cs 片段示例：
  // Namespace: Lens.Framework
  [Serializable]
  public class Foo : Bar // TypeDefIndex: 394
  {
      // Fields
      public int Hp; // 0x18
      private static bool _inited; // 0x0
      // Methods
      // RVA: 0xB7281F0 Offset: 0xB7241F0 VA: 0xB7281F0
      public void .ctor() { }
      /* GenericInstMethod :
      |-RVA: 0x17675464 Offset: 0x17671464 VA: 0x17675464
      |-<>f__AnonymousType18<object>..ctor
      */
  }
"""
import re

from kdb import (CF_ABSTRACT, CF_DUPNAME, CF_ENUM, CF_FROM_DUMP, CF_INTERFACE,
                 CF_SEALED, CF_STATIC, CF_VALUETYPE, FF_CONST, FF_OFFSET_VALID,
                 FF_READONLY, FF_STATIC, FF_THREADSTATIC, MF_ABSTRACT, MF_INST,
                 MF_STATIC, MF_VIRTUAL, split_top)

_KW = re.compile(r"\b(class|struct|interface|enum)\s")
_IMG = re.compile(r"^// Image (\d+): (.+) - (\d+)\s*$")
_TDI = re.compile(r"TypeDefIndex:\s*(\d+)")
_RVA = re.compile(r"//\s*RVA:\s*(0x[0-9A-Fa-f]+|-1)")
_RVA2 = re.compile(r"RVA:\s*(0x[0-9A-Fa-f]+|-1)")
_OFF = re.compile(r"//\s*(0x[0-9A-Fa-f]+|-1)\s*$")
_SECT = re.compile(r"^\t//\s*([A-Za-z][A-Za-z ]*?)\s*$")
_MODS = {"public", "private", "protected", "internal", "static", "readonly", "const",
         "volatile", "new", "unsafe", "extern", "sealed", "abstract", "override",
         "virtual", "partial", "required", "fixed"}


def _unq(t: str) -> str:
    return t


def parse(path, progress=None, with_signature=False):
    """返回 dict：images / classes。

    with_signature=True 时 methods 条目为 6 元组
    (name, argc, rva, flags, ret_type, params)：
      ret_type  = dump.cs 里的 C# 返回类型文本（"void"/"List<T>"...）
      params    = 参数类型文本列表（去掉 ref/out/in/params 修饰与参数名）
    默认 False 保持旧 4 元组，dbgen.py 不受影响。
    """
    images = []
    classes = {}
    ns = ""
    cur = None
    section = ""
    pending_rva = None
    pending_inst = None
    n_lines = 0
    with open(path, "r", encoding="utf-8", errors="replace", buffering=1 << 20) as f:
        for line in f:
            n_lines += 1
            if progress and n_lines % 2000000 == 0:
                progress(n_lines, len(classes))
            if line.startswith("// Namespace: "):
                ns = line[14:].strip()
                continue
            if line.startswith("// Image "):
                m = _IMG.match(line)
                if m:
                    images.append((int(m.group(1)), m.group(2), int(m.group(3))))
                continue
            if line.startswith("// ") or line.startswith("\t// Image"):
                continue

            if "// TypeDefIndex: " in line and line[0] not in " \t":
                head = line.split("// TypeDefIndex:")[0]
                m = _KW.search(head)
                if m:
                    body = head[m.end():].strip()
                    if " : " in body:
                        body = body.split(" : ")[0].strip()
                    name = body
                    full = (ns + "." + name) if ns else name
                    flags = CF_FROM_DUMP
                    low = " " + head.lower() + " "
                    if " interface " in low:
                        flags |= CF_INTERFACE
                    if " enum " in low:
                        flags |= CF_ENUM | CF_VALUETYPE
                    if " struct " in low:
                        flags |= CF_VALUETYPE
                    if " abstract " in low:
                        flags |= CF_ABSTRACT
                    if " sealed " in low:
                        flags |= CF_SEALED
                    if " static " in low:
                        flags |= CF_STATIC
                    tdi = _TDI.search(line)
                    if full in classes:
                        # 不同 assembly 里可能有同名类型（如 SR、<Module>）：合并并打 dup 标记
                        prev = classes[full]
                        prev["flags"] |= CF_DUPNAME
                        cur = prev
                    else:
                        cur = {"name": full, "ns": ns, "flags": flags,
                               "tdi": int(tdi.group(1)) if tdi else -1,
                               "fields": [], "methods": [], "inst": []}
                        classes[full] = cur
                    section = ""
                    pending_rva = None
                    continue

            if cur is None:
                continue
            if line.rstrip() == "}":
                cur = None
                section = ""
                pending_rva = None
                continue
            if line.startswith("\t// RVA:"):
                m = _RVA.search(line)
                pending_rva = int(m.group(1), 16) if m and m.group(1) != "-1" else -1
                continue
            if line.startswith("\t// "):
                m2 = _SECT.match(line)
                if m2:
                    key = m2.group(1).strip().lower()
                    section = {"fields": "fields", "methods": "methods"}.get(key, "other")
                continue
            if line.lstrip().startswith("// "):
                continue
            if line.startswith("\t/*"):
                section = "inst"
                continue
            if section == "inst":
                s = line.strip()
                if s.startswith("|-RVA:"):
                    m = _RVA2.search(s)
                    pending_inst = int(m.group(1), 16) if m and m.group(1) != "-1" else -1
                elif s.startswith("|-"):
                    q = s[2:]
                    if pending_inst and pending_inst > 0 and q:
                        cur["inst"].append((q, pending_inst))
                        pending_inst = None
                elif s == "*/":
                    section = "methods"
                continue
            if section == "fields":
                s = line.strip()
                if not s or s.startswith("[") or "(" in s.split(";")[0] or "{" in s:
                    continue
                decl, _, tail = line.partition(";")
                decl = decl.strip()
                if not decl:
                    continue
                mo = _OFF.search(tail)
                raw = int(mo.group(1), 16) if mo and mo.group(1) != "-1" else -1
                if "=" in decl:           # enum 成员 / const 初始化
                    decl = decl.split("=")[0].strip()
                toks = decl.split()
                while toks and toks[0] in _MODS:
                    toks.pop(0)
                if len(toks) < 2:
                    continue
                fname = toks[-1]
                ftype = " ".join(toks[:-1])
                fl = 0
                if " static " in " " + decl + " ":
                    fl |= FF_STATIC
                if " const " in " " + decl + " ":
                    fl |= FF_CONST
                if " readonly " in " " + decl + " ":
                    fl |= FF_READONLY
                # IL2CPP 线程静态字段 offset 带 0x80000000 标记；0xFFFFFFFF 表示无 offset
                if raw == 0xFFFFFFFF or raw < 0:
                    off = -1
                elif raw & 0x80000000:
                    off = raw & 0x7FFFFFFF
                    fl |= FF_THREADSTATIC
                else:
                    off = raw
                if off >= 0:
                    fl |= FF_OFFSET_VALID
                cur["fields"].append((fname, ftype, off, fl))
                continue
            if section == "methods":
                s = line.strip()
                if s.startswith("// RVA:"):
                    m = _RVA.search(s)
                    pending_rva = int(m.group(1), 16) if m and m.group(1) != "-1" else -1
                    continue
                if not s or s.startswith("[") or "(" not in s:
                    continue
                pi = s.find("(")
                # 名称取 '(' 前的最后一个标识符（可能是 .ctor / System.IDisposable.Dispose）
                head = s[:pi]
                name = head.split()[-1] if head.split() else ""
                depth, j = 0, pi
                while j < len(s):
                    if s[j] == "(":
                        depth += 1
                    elif s[j] == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    j += 1
                args = s[pi + 1:j]
                argc = len(split_top(args)) if args.strip() else 0
                fl = 0
                low = " " + s + " "
                if " static " in low:
                    fl |= MF_STATIC
                if " virtual " in low:
                    fl |= MF_VIRTUAL
                if " abstract " in low:
                    fl |= MF_ABSTRACT
                if pending_rva is None:
                    pending_rva = -1
                if with_signature:
                    ret, params = _parse_sig(s)
                    # params 用逗号拼接的字符串，省内存（格式见 tools/rvadb）
                    cur["methods"].append((name, argc, pending_rva, fl, ret, params))
                else:
                    cur["methods"].append((name, argc, pending_rva, fl))
                pending_rva = None
                continue
    # metadata token：dump.cs 的 TypeDefIndex 是全局序号，按 image 的 typeStart 折成
    # 该 assembly 内的行号，token = 0x02000000 | row。
    starts = sorted((s, im) for im, _n, s in images)
    for c in classes.values():
        tdi = c.get("tdi", -1)
        c["token"] = 0
        if tdi >= 0 and starts:
            start = starts[0][0]
            for s, _im in starts:
                if s <= tdi:
                    start = s
                else:
                    break
            if tdi >= start:
                c["token"] = 0x02000000 | (tdi - start + 1)
    return {"images": images, "classes": classes, "lines": n_lines}


_PARAM_MODS = {"ref", "out", "in", "params", "this"}


def _parse_sig(line):
    """从 dump.cs 方法声明行解析 (返回类型, [参数类型...])。"""
    pi = line.find("(")
    if pi < 0:
        return "", []
    head = line[:pi].strip()
    toks = head.split()
    if not toks:
        return "", []
    # 名称是 '(' 前最后一个 token；显式接口实现形如 IFoo.Bar 也整体保留
    rest = toks[:-1]
    while rest and rest[0] in _MODS:
        rest.pop(0)
    ret = " ".join(rest)
    depth, j = 0, pi
    while j < len(line):
        if line[j] == "(":
            depth += 1
        elif line[j] == ")":
            depth -= 1
            if depth == 0:
                break
        j += 1
    params = []
    args = line[pi + 1:j]
    if args.strip():
        for p in split_top(args):
            ptoks = p.strip().split()
            while ptoks and ptoks[0] in _PARAM_MODS:
                ptoks.pop(0)
            typ = " ".join(t for t in " ".join(ptoks).split("=")[0].split()[:-1] if t)
            if typ:
                params.append(typ)
    return ret, ",".join(params)


def image_of(tdi: int, images) -> int:
    idx = 0
    for im, _, start in images:
        if tdi >= start:
            idx = im
        else:
            break
    return idx
