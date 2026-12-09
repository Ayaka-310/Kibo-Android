#!/usr/bin/env python3
"""RVDB1 RVA 表格式：Python 读写参考实现（native 读取器见 native/src/names/rva_db.hpp）。

布局（全部小端）：
  64B 头 | meta JSON（明文） | pad | body（可选 zlib）
  body = classes[] | methods[] | fields[] | strings

字符串偏移相对 body 起点；每条字符串在池里以 NUL 结尾（记录里的长度不含 NUL），
这样 native 侧可以直接返回 const char*。
"""
import struct
import zlib

MAGIC = b"RVDB"
VERSION = 1
FLAG_ZLIB = 0x1

HDR = struct.Struct("<4sHH" + "I" * 14)   # 64B
CLS = struct.Struct("<IHBBIIIIIII")        # 36B
MTH = struct.Struct("<IIIIHHHBB")          # 24B
FLD = struct.Struct("<IIiHHBBH")           # 20B
assert HDR.size == 64 and CLS.size == 36 and MTH.size == 24 and FLD.size == 20

NO_RVA = 0xFFFFFFFF

# 类 flags
CF_ABSTRACT, CF_SEALED, CF_VALUETYPE, CF_INTERFACE = 1, 2, 4, 8
CF_ENUM, CF_STATIC, CF_FROM_DUMP, CF_INST, CF_DUPNAME = 16, 32, 64, 128, 256
# 方法 flags
MF_STATIC, MF_VIRTUAL, MF_ABSTRACT, MF_DUP, MF_INST = 1, 2, 4, 8, 16
# 字段 flags
FF_STATIC, FF_CONST, FF_READONLY, FF_OFFSET_VALID, FF_THREADSTATIC = 1, 2, 4, 8, 16


def align8(n):
    return (n + 7) & ~7


class Writer:
    """classes/methods/fields 都是记录元组，字符串由这里去重进池。"""

    def __init__(self):
        self.pool = {}
        self.blob = bytearray()

    def _s(self, s):
        if not s:
            return 0, 0
        off = self.pool.get(s)
        if off is None:
            # 偏移相对 body 起点，必须加上前三段的固定大小
            off = self.str_base + len(self.blob)
            b = s.encode("utf-8")
            self.blob += b
            self.blob.append(0)
            self.pool[s] = off
        return off, len(s.encode("utf-8"))

    def build(self, classes, methods, fields, meta_bytes, compress=True):
        """classes: [(name,flags,image,token,ti,var,mfirst,mcount,ffirst,fcount)]
        methods: [(name,rva,ret,params,argc,flags)]
        fields : [(name,type,offset,flags)]
        """
        n_cls, n_mth, n_fld = len(classes), len(methods), len(fields)
        self.str_base = CLS.size * n_cls + MTH.size * n_mth + FLD.size * n_fld
        # 1) 字符串池（保证记录里的偏移在写记录前就固定）
        for c in classes:
            self._s(c[0])
        for m in methods:
            self._s(m[0])
            self._s(m[2])
            self._s(m[3])
        for f in fields:
            self._s(f[0])
            self._s(f[1])

        cls_bytes = bytearray(CLS.size * n_cls)
        for i, c in enumerate(classes):
            no, nl = self._s(c[0])
            CLS.pack_into(cls_bytes, CLS.size * i, no, nl, c[1], c[2], c[3],
                          c[4], c[5], c[6], c[7], c[8], c[9])
        mth_bytes = bytearray(MTH.size * n_mth)
        min_rva, max_rva = 0, 0
        for i, m in enumerate(methods):
            no, nl = self._s(m[0])
            ro, rl = self._s(m[2])
            po, pl = self._s(m[3])
            rva = m[1] if m[1] is not None else NO_RVA
            MTH.pack_into(mth_bytes, MTH.size * i, no, rva, ro, po,
                          nl, rl, pl, m[4], m[5])
            if rva != NO_RVA and rva > 0:
                if not min_rva or rva < min_rva:
                    min_rva = rva
                if rva > max_rva:
                    max_rva = rva
        fld_bytes = bytearray(FLD.size * n_fld)
        for i, f in enumerate(fields):
            no, nl = self._s(f[0])
            to, tl = self._s(f[1])
            FLD.pack_into(fld_bytes, FLD.size * i, no, to, f[2], nl, tl, f[3], 0, 0)

        body = bytes(cls_bytes) + bytes(mth_bytes) + bytes(fld_bytes) + bytes(self.blob)
        raw_len = len(body)
        crc = zlib.crc32(body) & 0xFFFFFFFF
        stored = zlib.compress(body, 9) if compress else body

        off_meta = HDR.size
        off_body = align8(off_meta + len(meta_bytes))
        size = off_body + len(stored)
        hdr = HDR.pack(MAGIC, VERSION, FLAG_ZLIB if compress else 0,
                       n_cls, n_mth, n_fld, len(self.pool),
                       off_meta, len(meta_bytes), off_body, len(stored),
                       crc, size, raw_len, min_rva, max_rva, 0)
        out = bytearray(hdr)
        out += meta_bytes
        out += b"\x00" * (off_body - len(out))
        out += stored
        return bytes(out)


class Reader:
    def __init__(self, data):
        if len(data) < HDR.size:
            raise ValueError("truncated header")
        (magic, self.version, flags, self.n_classes, self.n_methods, self.n_fields,
         self.n_strings, off_meta, len_meta, off_body, len_body, crc, file_size,
         raw_len, self.min_rva, self.max_rva, _r) = HDR.unpack_from(data, 0)
        if magic != MAGIC:
            raise ValueError("bad magic")
        if self.version != VERSION:
            raise ValueError("unsupported version")
        if off_body + len_body > len(data):
            raise ValueError("body oob")
        body = data[off_body:off_body + len_body]
        if flags & FLAG_ZLIB:
            body = zlib.decompress(body)
        if raw_len and len(body) != raw_len:
            raise ValueError("body size mismatch")
        if zlib.crc32(body) & 0xFFFFFFFF != crc:
            raise ValueError("crc32 mismatch")
        self.body = body
        self.meta = data[off_meta:off_meta + len_meta].decode("utf-8", "replace")
        self.off_methods = CLS.size * self.n_classes
        self.off_fields = self.off_methods + MTH.size * self.n_methods
        need = self.off_fields + FLD.size * self.n_fields
        if len(body) < need:
            raise ValueError("truncated sections")
        self._cls_cache = []

    # ---- 记录读取
    def class_at(self, i):
        no, nl, flags, image, token, ti, var, mfirst, mcount, ffirst, fcount = CLS.unpack_from(
            self.body, CLS.size * i)
        return (self.body[no:no + nl].decode("utf-8", "replace"), flags, image, token,
                ti, var, mfirst, mcount, ffirst, fcount)

    def method_at(self, i):
        no, rva, ro, po, nl, rl, pl, argc, flags = MTH.unpack_from(
            self.body, self.off_methods + MTH.size * i)
        return (self.body[no:no + nl].decode("utf-8", "replace"), rva,
                self.body[ro:ro + rl].decode("utf-8", "replace"),
                self.body[po:po + pl].decode("utf-8", "replace"), argc, flags)

    def field_at(self, i):
        no, to, off, nl, tl, flags, _p, _p2 = FLD.unpack_from(
            self.body, self.off_fields + FLD.size * i)
        return (self.body[no:no + nl].decode("utf-8", "replace"),
                self.body[to:to + tl].decode("utf-8", "replace"), off, flags)

    # ---- 查找（按类名/类内二分）
    def find_class(self, name):
        lo, hi = 0, self.n_classes
        needle = name.encode("utf-8")
        while lo < hi:
            mid = (lo + hi) // 2
            c = self.class_at(mid)
            if c[0].encode("utf-8") < needle:
                lo = mid + 1
            else:
                hi = mid
        if lo < self.n_classes and self.class_at(lo)[0] == name:
            return lo
        return -1

    def find_method(self, cls, meth, argc=-1):
        ci = self.find_class(cls)
        if ci < 0:
            return None
        c = self.class_at(ci)
        first, count = c[6], c[7]
        for i in range(first, first + count):
            m = self.method_at(i)
            if m[0] == meth and (argc < 0 or m[4] == argc):
                return {"rva": m[1], "ret": m[2], "params": m[3], "argc": m[4], "flags": m[5]}
        return None

    def find_field(self, cls, fld):
        ci = self.find_class(cls)
        if ci < 0:
            return None
        c = self.class_at(ci)
        first, count = c[8], c[9]
        for i in range(first, first + count):
            f = self.field_at(i)
            if f[0] == fld:
                return {"offset": f[2], "type": f[1], "flags": f[3]}
        return None

    # ---- 全量遍历
    def iter_methods(self, ci=None):
        if ci is not None:
            c = self.class_at(ci)
            rng = range(c[6], c[6] + c[7])
        else:
            rng = range(self.n_methods)
        for i in rng:
            yield i, self.method_at(i)

    def iter_fields(self, ci=None):
        if ci is not None:
            c = self.class_at(ci)
            rng = range(c[8], c[8] + c[9])
        else:
            rng = range(self.n_fields)
        for i in rng:
            yield i, self.field_at(i)

    def find_class_by_token(self, token):
        for i in range(self.n_classes):
            c = self.class_at(i)
            if c[3] == token:
                return i
        return -1
