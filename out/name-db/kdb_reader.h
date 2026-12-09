#pragma once
// KDB1 名字库读取器（C++17；Android arm64 / 主机都能编译，依赖 zlib）
//
// 用法：
//   std::string err;
//   auto* db = kibo::NameDb::Open(buf, size, &err);      // buf = assets 读进内存的 name.kdb
//   uint32_t rva; uint8_t flags; uint16_t sighash;
//   if (db->FindMethod("Lens.Gameplay.Foo", "Bar", 2, &rva, &flags, &sighash)) {
//       hook(base + rva);
//   }
//   int32_t off; std::string type;
//   if (db->FindField("Lens.Gameplay.Foo", "_hp", &off, &flags, &type)) {
//       // 实例：*(int*)(obj + off)；静态：klass->static_fields + off
//   }
//
// 格式说明见 docs/name-db.md；Python 参考实现见 tools/bdb/kdb.py。

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

namespace kibo {

namespace kdb_detail {

constexpr uint32_t kMagic = 0x3142444B;  // "KDB1" (little endian)
constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderSize = 64;
constexpr size_t kClassSize = 24;
constexpr size_t kMethodSize = 16;
constexpr size_t kFieldSize = 20;

constexpr uint8_t kFlagZlib = 0x01;

constexpr uint8_t kCfAbstract = 1, kCfSealed = 2, kCfValueType = 4, kCfInterface = 8;
constexpr uint8_t kCfEnum = 16, kCfStatic = 32, kCfFromDump = 64;

constexpr uint8_t kMfStatic = 1, kMfVirtual = 2, kMfAbstract = 4, kMfDup = 8, kMfInst = 16;

constexpr uint8_t kFfStatic = 1, kFfConst = 2, kFfReadonly = 4, kFfOffsetValid = 8;
constexpr uint8_t kFfThreadStatic = 16;

inline uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline int32_t rdi32(const uint8_t* p) { int32_t v; std::memcpy(&v, p, 4); return v; }

struct ClsView {
    const char* name;
    uint16_t name_len;
    uint8_t flags;
    uint8_t image;
    uint32_t method_first, method_count, field_first, field_count;
};

struct MthView {
    const char* name;
    uint16_t name_len;
    uint32_t rva;
    uint8_t argc;
    uint8_t flags;
    uint16_t sighash;
};

struct FldView {
    const char* name;
    uint16_t name_len;
    uint8_t flags;
    int32_t offset;
    const char* type;
    uint16_t type_len;
};

inline bool Inflate(const uint8_t* src, size_t src_len, size_t hint,
                    std::vector<uint8_t>* out) {
    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));
    if (inflateInit(&zs) != Z_OK) return false;
    out->resize(hint ? hint : src_len * 4);
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(src_len);
    zs.next_out = reinterpret_cast<Bytef*>(out->data());
    zs.avail_out = static_cast<uInt>(out->size());
    bool ok = true;
    for (;;) {
        int rc = inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) break;
        if (rc != Z_OK) { ok = false; break; }
        if (zs.avail_out == 0) {
            size_t used = out->size();
            out->resize(used * 2 + 4096);
            zs.next_out = reinterpret_cast<Bytef*>(out->data() + used);
            zs.avail_out = static_cast<uInt>(out->size() - used);
        }
    }
    if (ok) out->resize(zs.total_out);
    inflateEnd(&zs);
    return ok;
}

}  // namespace kdb_detail

class NameDb {
public:
    // 解析 name.kdb 全部内容（含 zlib 解压并校验 CRC32），失败返回 nullptr 并写 err。
    static NameDb* Open(const void* data, size_t size, std::string* err) {
        using namespace kdb_detail;
        if (size < kHeaderSize) { SetErr(err, "too small"); return nullptr; }
        const uint8_t* p = static_cast<const uint8_t*>(data);
        if (rd32(p) != kMagic) { SetErr(err, "bad magic"); return nullptr; }
        uint16_t ver = rd16(p + 4);
        uint16_t flags = rd16(p + 6);
        uint32_t n_cls = rd32(p + 8), n_mth = rd32(p + 12), n_fld = rd32(p + 16);
        uint32_t off_meta = rd32(p + 24), len_meta = rd32(p + 28);
        uint32_t off_body = rd32(p + 32), len_body = rd32(p + 36);
        uint32_t crc = rd32(p + 40), body_len = rd32(p + 48);
        if (ver != kVersion) { SetErr(err, "unsupported version"); return nullptr; }
        if (off_body > size || off_body + len_body > size) { SetErr(err, "body oob"); return nullptr; }
        std::vector<uint8_t> body;
        if (flags & kFlagZlib) {
            if (!Inflate(p + off_body, len_body, body_len, &body)) {
                SetErr(err, "zlib inflate failed"); return nullptr;
            }
        } else {
            body.assign(p + off_body, p + off_body + len_body);
        }
        if (static_cast<uint32_t>(body.size()) != body_len && body_len != 0) {
            SetErr(err, "body size mismatch"); return nullptr;
        }
        if (crc32(0, body.data(), static_cast<uInt>(body.size())) != crc) {
            SetErr(err, "crc32 mismatch"); return nullptr;
        }
        if (body.size() < kClassSize * n_cls + kMethodSize * n_mth + kFieldSize * n_fld) {
            SetErr(err, "truncated sections"); return nullptr;
        }
        auto* db = new NameDb();
        db->body_ = std::move(body);
        db->n_classes_ = n_cls;
        db->n_methods_ = n_mth;
        db->n_fields_ = n_fld;
        db->off_methods_ = kClassSize * n_cls;
        db->off_fields_ = db->off_methods_ + kMethodSize * n_mth;
        if (off_meta + len_meta <= size) {
            db->meta_.assign(reinterpret_cast<const char*>(p + off_meta), len_meta);
        }
        return db;
    }

    ~NameDb() = default;

    uint32_t classes() const { return n_classes_; }
    uint32_t methods() const { return n_methods_; }
    uint32_t fields() const { return n_fields_; }
    const std::string& meta_json() const { return meta_; }

    bool ClassAt(uint32_t i, kdb_detail::ClsView* out) const {
        if (i >= n_classes_) return false;
        using namespace kdb_detail;
        const uint8_t* r = body_.data() + kClassSize * i;
        uint32_t no = rd32(r);
        out->name = reinterpret_cast<const char*>(body_.data() + no);
        out->name_len = rd16(r + 4);
        out->flags = r[6];
        out->image = r[7];
        out->method_first = rd32(r + 8);
        out->method_count = rd32(r + 12);
        out->field_first = rd32(r + 16);
        out->field_count = rd32(r + 20);
        return true;
    }

    int FindClass(const char* name) const {
        size_t len = std::strlen(name);
        uint32_t lo = 0, hi = n_classes_;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            kdb_detail::ClsView c;
            ClassAt(mid, &c);
            int cmp = Compare(c.name, c.name_len, name, len);
            if (cmp < 0) lo = mid + 1; else hi = mid;
        }
        if (lo < n_classes_) {
            kdb_detail::ClsView c;
            ClassAt(lo, &c);
            if (Compare(c.name, c.name_len, name, len) == 0) return static_cast<int>(lo);
        }
        return -1;
    }

    bool FindMethod(const char* cls, const char* meth, int argc,
                    uint32_t* out_rva, uint8_t* out_flags = nullptr,
                    uint16_t* out_sighash = nullptr) const {
        int ci = FindClass(cls);
        if (ci < 0) return false;
        kdb_detail::ClsView c;
        ClassAt(static_cast<uint32_t>(ci), &c);
        size_t mlen = std::strlen(meth);
        uint32_t lo = c.method_first, hi = c.method_first + c.method_count;
        int want = argc < 0 ? 0 : argc;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            kdb_detail::MthView m;
            MethodAt(mid, &m);
            int cmp = Compare(m.name, m.name_len, meth, mlen);
            if (cmp == 0) cmp = (m.argc < want) ? -1 : (m.argc > want ? 1 : 0);
            if (cmp < 0) lo = mid + 1; else hi = mid;
        }
        for (uint32_t i = lo; i < c.method_first + c.method_count; ++i) {
            kdb_detail::MthView m;
            MethodAt(i, &m);
            if (Compare(m.name, m.name_len, meth, mlen) != 0) break;
            if (argc >= 0 && m.argc != argc) continue;
            if (out_rva) *out_rva = m.rva;
            if (out_flags) *out_flags = m.flags;
            if (out_sighash) *out_sighash = m.sighash;
            return true;
        }
        return false;
    }

    bool FindField(const char* cls, const char* fld, int32_t* out_offset,
                   uint8_t* out_flags = nullptr, std::string* out_type = nullptr) const {
        int ci = FindClass(cls);
        if (ci < 0) return false;
        kdb_detail::ClsView c;
        ClassAt(static_cast<uint32_t>(ci), &c);
        size_t flen = std::strlen(fld);
        uint32_t lo = c.field_first, hi = c.field_first + c.field_count;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            kdb_detail::FldView f;
            FieldAt(mid, &f);
            if (Compare(f.name, f.name_len, fld, flen) < 0) lo = mid + 1; else hi = mid;
        }
        if (lo >= c.field_first + c.field_count) return false;
        kdb_detail::FldView f;
        FieldAt(lo, &f);
        if (Compare(f.name, f.name_len, fld, flen) != 0) return false;
        if (out_offset) *out_offset = f.offset;
        if (out_flags) *out_flags = f.flags;
        if (out_type) out_type->assign(f.type, f.type_len);
        return true;
    }

    void MethodAt(uint32_t i, kdb_detail::MthView* out) const {
        using namespace kdb_detail;
        const uint8_t* r = body_.data() + off_methods_ + kMethodSize * i;
        uint32_t no = rd32(r);
        out->name = reinterpret_cast<const char*>(body_.data() + no);
        out->rva = rd32(r + 4);
        out->name_len = rd16(r + 8);
        out->argc = r[10];
        out->flags = r[11];
        out->sighash = rd16(r + 12);
    }

    void FieldAt(uint32_t i, kdb_detail::FldView* out) const {
        using namespace kdb_detail;
        const uint8_t* r = body_.data() + off_fields_ + kFieldSize * i;
        uint32_t no = rd32(r);
        out->name = reinterpret_cast<const char*>(body_.data() + no);
        out->name_len = rd16(r + 4);
        out->flags = r[6];
        uint32_t to = rd32(r + 8);
        out->type = reinterpret_cast<const char*>(body_.data() + to);
        out->type_len = rd16(r + 12);
        out->offset = rdi32(r + 16);
    }

private:
    NameDb() = default;

    static void SetErr(std::string* err, const char* msg) { if (err) *err = msg; }

    static int Compare(const char* a, size_t alen, const char* b, size_t blen) {
        size_t n = alen < blen ? alen : blen;
        int c = n ? std::memcmp(a, b, n) : 0;
        if (c != 0) return c;
        if (alen == blen) return 0;
        return alen < blen ? -1 : 1;
    }

    std::vector<uint8_t> body_;
    uint32_t n_classes_ = 0, n_methods_ = 0, n_fields_ = 0;
    uint32_t off_methods_ = 0, off_fields_ = 0;
    std::string meta_;
};

}  // namespace kibo
