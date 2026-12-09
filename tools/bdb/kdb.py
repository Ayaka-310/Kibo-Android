#!/usr/bin/env python3
"""KDB1 名字库二进制格式：读写参考实现。

布局（小端）：
  64B header | meta JSON（明文） | body（可选 zlib）
  body = classes[] | methods[] | fields[] | string blob
字符串偏移是相对 body 起点的绝对偏移，按 (name_off) 做二分查找即可，
不需要前缀压缩/重启点，解压后一次 mmap/calloc 即可随机访问。
"""
import bisect
import struct
import zlib

MAGIC = b"KDB1"
VERSION = 1
FLAG_ZLIB = 0x1

HDR = struct.Struct("<4sHH" + "I" * 12 + "8s")
CLS = struct.Struct("<IHBBIIII")   # name_off,name_len,flags,image,m_first,m_count,f_first,f_count
MTH = struct.Struct("<IIHBBHH")    # name_off,rva,name_len,argc,flags,sighash,pad
FLD = struct.Struct("<IHBBIHHi")   # name_off,name_len,flags,pad,type_off,type_len,pad2,offset
assert HDR.size == 64 and CLS.size == 24 and MTH.size == 16 and FLD.size == 20

CF_ABSTRACT, CF_SEALED, CF_VALUETYPE, CF_INTERFACE = 1, 2, 4, 8
CF_ENUM, CF_STATIC, CF_FROM_DUMP, CF_DUPNAME = 16, 32, 64, 128

MF_STATIC, MF_VIRTUAL, MF_ABSTRACT, MF_DUP, MF_INST = 1, 2, 4, 8, 16

FF_STATIC, FF_CONST, FF_READONLY, FF_OFFSET_VALID, FF_THREADSTATIC = 1, 2, 4, 8, 16


def fnv16(data: bytes) -> int:
    h = 0x811C9DC5
    for b in data:
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return ((h >> 16) ^ h) & 0xFFFF


def split_top(s: str, sep: str = ",") -> list:
    """按顶层分隔符切分（忽略 <> () [] 内部），用于参数表/泛型参数。"""
    out, depth, cur = [], 0, []
    for ch in s:
        if ch in "<([":
            depth += 1
        elif ch in ">)]":
            depth -= 1
        if ch == sep and depth == 0:
            out.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    if cur:
        out.append("".join(cur))
    return [x.strip() for x in out if x.strip()]


def normalize_type(name: str) -> str:
    """去掉泛型实参：Namespace.Foo<Bar, Baz> -> Namespace.Foo（运行期兜底用）。"""
    i = name.find("<")
    return name if i < 0 else name[:i]


class Writer:
    def __init__(self):
        self._strings = bytearray()
        self._soff = {}

    def _s(self, s: str) -> int:
        o = self._soff.get(s)
        if o is None:
            o = len(self._strings)
            self._strings += s.encode("utf-8")
            self._soff[s] = o
        return o

    def build(self, classes, methods, fields, meta_json: bytes) -> bytes:
        """classes/methods/fields 必须是已排序的 tuple 列表，见 dbgen 的 emit 段。"""
        n_cls, n_mth, n_fld = len(classes), len(methods), len(fields)
        body_off_cls = 0
        body_off_mth = CLS.size * n_cls
        body_off_fld = body_off_mth + MTH.size * n_mth
        body_off_str = body_off_fld + FLD.size * n_fld
        cb = bytearray()
        for (name, flags, image, m_first, m_count, f_first, f_count) in classes:
            cb += CLS.pack(body_off_str + self._s(name), len(name.encode()), flags, image,
                           m_first, m_count, f_first, f_count)
        mb = bytearray()
        for (name, rva, argc, flags, sighash) in methods:
            mb += MTH.pack(body_off_str + self._s(name), rva, len(name.encode()), argc, flags, sighash, 0)
        fb = bytearray()
        for (name, type_name, offset, flags) in fields:
            fb += FLD.pack(body_off_str + self._s(name), len(name.encode()), flags, 0,
                           body_off_str + self._s(type_name), len(type_name.encode()), 0, offset)
        body = bytes(cb) + bytes(mb) + bytes(fb) + bytes(self._strings)
        crc = zlib.crc32(body) & 0xFFFFFFFF
        packed = zlib.compress(body, 9)
        flags = FLAG_ZLIB
        head = HDR.pack(MAGIC, VERSION, flags, n_cls, n_mth, n_fld, len(self._soff),
                        HDR.size, len(meta_json), HDR.size + len(meta_json), len(packed),
                        crc, HDR.size + len(meta_json) + len(packed), len(body), 0,
                        b"\x00" * 8)
        return head + meta_json + packed


class Reader:
    def __init__(self, raw: bytes):
        (self.magic, self.version, self.flags, self.n_classes, self.n_methods,
         self.n_fields, self.n_strings, off_meta, len_meta, off_body, len_body,
         self.crc, self.file_size, self.body_len, _r1, _tail) = HDR.unpack_from(raw, 0)
        if self.magic != MAGIC:
            raise ValueError("not a kdb file")
        self.meta = raw[off_meta:off_meta + len_meta]
        blob = raw[off_body:off_body + len_body]
        body = zlib.decompress(blob) if self.flags & FLAG_ZLIB else blob
        if zlib.crc32(body) & 0xFFFFFFFF != self.crc:
            raise ValueError("body crc mismatch")
        self.body = body
        self.off_mth = CLS.size * self.n_classes
        self.off_fld = self.off_mth + MTH.size * self.n_methods

    # --- 内部 ---
    def _cname(self, i):
        o, ln, fl, img, mf, mc, ff, fc = CLS.unpack_from(self.body, CLS.size * i)
        return self.body[o:o + ln], (i, fl, img, mf, mc, ff, fc)

    def _cls_key(self, i) -> bytes:
        return self._cname(i)[0]

    def find_class(self, name: str) -> int:
        key = name.encode()
        lo, hi = 0, self.n_classes
        while lo < hi:
            mid = (lo + hi) // 2
            if self._cls_key(mid) < key:
                lo = mid + 1
            else:
                hi = mid
        if lo < self.n_classes and self._cls_key(lo) == key:
            return lo
        return -1

    # --- 公共查表 ---
    def find_method(self, cls: str, meth: str, argc: int = -1):
        ci = self.find_class(cls)
        if ci < 0:
            return None
        _, (_, _, _, mf, mc, _, _) = self._cname(ci)
        key = meth.encode()
        # 以 (name, argc) 排序，先找 name 的区间再做 argc 二分
        lo, hi = mf, mf + mc
        while lo < hi:
            mid = (lo + hi) // 2
            o, rva, ln, argc_i, fl, sh, _ = MTH.unpack_from(self.body, self.off_mth + MTH.size * mid)
            cur = self.body[o:o + ln]
            if (cur, argc_i) < (key, argc if argc >= 0 else 0):
                lo = mid + 1
            else:
                hi = mid
        best = None
        i = lo
        while i < mf + mc:
            o, rva, ln, argc_i, fl, sh, _ = MTH.unpack_from(self.body, self.off_mth + MTH.size * i)
            if self.body[o:o + ln] != key:
                break
            if argc < 0 or argc_i == argc:
                if not (fl & MF_DUP):
                    best = (rva, argc_i, fl, sh)
                    break
                if best is None:
                    best = (rva, argc_i, fl, sh)
            i += 1
        return best

    def find_field(self, cls: str, field: str):
        ci = self.find_class(cls)
        if ci < 0:
            return None
        _, (_, _, _, _, _, ff, fc) = self._cname(ci)
        key = field.encode()
        lo, hi = ff, ff + fc
        while lo < hi:
            mid = (lo + hi) // 2
            o, ln, fl, _, to, tl, _, off = FLD.unpack_from(self.body, self.off_fld + FLD.size * mid)
            if self.body[o:o + ln] < key:
                lo = mid + 1
            else:
                hi = mid
        if lo < ff + fc:
            o, ln, fl, _, to, tl, _, off = FLD.unpack_from(self.body, self.off_fld + FLD.size * lo)
            if self.body[o:o + ln] == key:
                return (off, fl, self.body[to:to + tl].decode("utf-8", "replace"))
        return None

    def iter_classes(self):
        for i in range(self.n_classes):
            name, (_, fl, img, mf, mc, ff, fc) = self._cname(i)
            yield name.decode("utf-8", "replace"), fl, img, mc, fc

    def iter_methods(self, cls_idx: int):
        _, (_, _, _, mf, mc, _, _) = self._cname(cls_idx)
        for i in range(mf, mf + mc):
            o, rva, ln, argc, fl, sh, _ = MTH.unpack_from(self.body, self.off_mth + MTH.size * i)
            yield self.body[o:o + ln].decode("utf-8", "replace"), rva, argc, fl, sh
