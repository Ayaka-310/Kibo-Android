#!/usr/bin/env python3
"""Il2CppDumper script.json 流式读取（525MB/包，逐行 + 只 json.loads 字符串值）。

script.json 结构（固定顺序的 5 个顶层数组）：
  ScriptMethod:        {Address(RVA), Name "<Type>$$<Method>", Signature, TypeSignature}
  ScriptString:        {Address, Value}
  ScriptMetadata:      {Address, Name, Signature}
  ScriptMetadataMethod:{Address, Name "Method$<全名>(参数)", MethodAddress(RVA)}
  Addresses:           [int...]     # 最末尾，不需要就提前停
"""
import json
import re

_SECTION = re.compile(r'^\s*"([A-Za-z]+)"\s*:\s*\[')
_IDENT = re.compile(r'[A-Za-z_]\w*')


def _parse_value(rest: str):
    rest = rest.rstrip()
    if rest.endswith(","):
        rest = rest[:-1]
    rest = rest.strip()
    if not rest:
        return None
    if rest[0] == '"':
        try:
            return json.loads(rest)
        except ValueError:
            return None
    return None


def argc_from_signature(sig: str) -> int:
    """从 C 签名数参数：去掉末尾 const MethodInfo* method 与实例首参 __this。"""
    i, j = sig.find("("), sig.rfind(")")
    if i < 0 or j <= i:
        return 0
    params = [p.strip() for p in sig[i + 1:j].split(",") if p.strip()]
    if params and "MethodInfo" in params[-1]:
        params.pop()
    elif params and params[-1] == "const MethodInfo* method":
        params.pop()
    if params and params[0].rstrip().endswith("__this"):
        params.pop(0)
    return len(params)


def param_types(sig: str) -> str:
    i, j = sig.find("("), sig.rfind(")")
    if i < 0 or j <= i:
        return ""
    params = [p.strip() for p in sig[i + 1:j].split(",") if p.strip()]
    if params and "MethodInfo" in params[-1]:
        params.pop()
    if params and params[0].rstrip().endswith("__this"):
        params.pop(0)
    out = []
    for p in params:
        toks = p.replace("*", " ").split()
        out.append(toks[0] if toks else p)
    return ",".join(out)


def parse_script_json(path, want_methods=True, want_slots=True, stats=None, stop_after_slots=True):
    """返回 (methods, slots)。

    methods: list[(type_name, method_name, argc, rva, type_sig)]
    slots:   list[(full_name, slot_addr, method_rva)]   # ScriptMetadataMethod
    """
    methods, slots = [], []
    section = None
    rec = {}
    st = stats if stats is not None else {}
    with open(path, "r", encoding="utf-8", errors="replace", buffering=1 << 20) as f:
        for line in f:
            s = line.strip()
            if not s:
                continue
            if s[0] == '"':
                m = _SECTION.match(s)
                if m:
                    section = m.group(1)
                    rec = {}
                    st[section] = st.get(section, 0) + 1
                    if section == "Addresses":
                        break
                    continue
                if section is None:
                    continue
                k, _, rest = s.partition(":")
                key = k.strip().strip('"')
                val = _parse_value(rest)
                if key == "Address":
                    try:
                        rec["Address"] = int(rest.strip().rstrip(","))
                    except ValueError:
                        pass
                elif key == "MethodAddress":
                    try:
                        rec["MethodAddress"] = int(rest.strip().rstrip(","))
                    except ValueError:
                        pass
                    if section == "ScriptMetadataMethod" and want_slots and rec.get("Name"):
                        slots.append((rec["Name"], rec.get("Address", 0),
                                      rec.get("MethodAddress", 0)))
                    rec = {}
                    continue
                elif key == "Name":
                    rec["Name"] = val
                elif key == "Signature":
                    rec["Signature"] = val
                elif key == "TypeSignature":
                    rec["TypeSignature"] = val
                    if section == "ScriptMethod" and want_methods:
                        n = rec.get("Name")
                        if n and "$$" in n:
                            t, _, meth = n.partition("$$")
                            sig = rec.get("Signature") or ""
                            methods.append((t, meth, argc_from_signature(sig),
                                            rec.get("Address", 0), param_types(sig)))
                    elif section == "ScriptMetadataMethod" and want_slots:
                        n = rec.get("Name")
                        if n:
                            slots.append((n, rec.get("Address", 0), rec.get("MethodAddress", 0)))
                    rec = {}
    return methods, slots, st

def iter_records(path, sections=("ScriptMethod", "ScriptMetadata")):
    """流式逐条 yield (section, dict)，dict 只含 Address/MethodAddress/Name/Signature/TypeSignature。

    只读需要的 section；遇到 Addresses 提前结束。用于 RVA 表生成/校验，不保留全量列表。
    """
    want = set(sections)
    section = None
    rec = {}
    with open(path, "r", encoding="utf-8", errors="replace", buffering=1 << 20) as f:
        for line in f:
            s = line.strip()
            if not s:
                continue
            if s[0] == '"' and s.endswith("["):
                m = _SECTION.match(s)
                if m:
                    section = m.group(1)
                    rec = {}
                    if section == "Addresses":
                        break
                continue
            if section not in want:
                continue
            if s in ("},", "}"):
                if rec:
                    yield section, rec
                    rec = {}
                continue
            if s[0] != '"':
                continue
            k, _, rest = s.partition(":")
            key = k.strip().strip('"')
            if key in ("Address", "MethodAddress"):
                try:
                    rec[key] = int(rest.strip().rstrip(","))
                except ValueError:
                    pass
            elif key in ("Name", "Signature", "TypeSignature"):
                rec[key] = _parse_value(rest)
                if key == "TypeSignature" and section == "ScriptMethod":
                    yield section, rec
                    rec = {}
    return
