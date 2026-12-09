#!/usr/bin/env python3
"""只读 ELF64 program headers：可执行段 / 全部 PT_LOAD（手机 477MB so 不能整文件读入）。"""
import struct

PT_LOAD = 1
PF_X = 1


def _phdrs(path):
    with open(path, "rb") as f:
        eh = f.read(64)
        if len(eh) < 64 or eh[:4] != b"\x7fELF" or eh[4] != 2:
            raise ValueError("not ELF64: %s" % path)
        e_phoff = struct.unpack_from("<Q", eh, 32)[0]
        e_phentsize = struct.unpack_from("<H", eh, 54)[0]
        e_phnum = struct.unpack_from("<H", eh, 56)[0]
        f.seek(e_phoff)
        ph = f.read(e_phentsize * e_phnum)
    out = []
    for i in range(e_phnum):
        o = i * e_phentsize
        p_type, p_flags = struct.unpack_from("<II", ph, o)
        p_offset, p_vaddr = struct.unpack_from("<QQ", ph, o + 8)
        p_filesz, p_memsz = struct.unpack_from("<QQ", ph, o + 32)
        out.append((p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz))
    return out


def exec_ranges(path):
    """[(vaddr, vaddr+filesz)]，仅 PF_X 的 PT_LOAD（真正可执行的字节）。"""
    return [(va, va + fsz) for (t, fl, _o, va, fsz, _m) in _phdrs(path)
            if t == PT_LOAD and (fl & PF_X)]


def load_ranges(path):
    """[(vaddr, vaddr+memsz, flags)]，全部 PT_LOAD。"""
    return [(va, va + msz, fl) for (t, fl, _o, va, _f, msz) in _phdrs(path)
            if t == PT_LOAD]


def in_ranges(value, ranges):
    for r in ranges:
        lo, hi = r[0], r[1]
        if lo <= value < hi:
            return True
    return False


def fmt_ranges(ranges):
    return " ".join("[0x%X, 0x%X)" % (r[0], r[1]) for r in ranges)
