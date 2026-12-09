// KDB1 native 读表自检：验证 build/name-db/kdb_reader.h 能正确解析名字库。
// 编译：g++ -O2 -std=c++17 -I build/name-db tools/bdb/kdb_reader_test.cpp -lz -o /tmp/kdb_reader_test
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "kdb_reader.h"

static int g_fail = 0;
static void expect(bool ok, const char* what) {
    if (!ok) { std::printf("  FAIL %s\n", what); ++g_fail; }
}

static std::vector<uint8_t> ReadFile(const char* path) {
    std::vector<uint8_t> out;
    FILE* f = std::fopen(path, "rb");
    if (!f) return out;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    if (n > 0 && std::fread(out.data(), 1, static_cast<size_t>(n), f) != static_cast<size_t>(n))
        out.clear();
    std::fclose(f);
    return out;
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "build/name-db/com.manjuu.promilia/name.kdb";
    auto data = ReadFile(path);
    if (data.empty()) { std::printf("FAIL 读不到 %s\n", path); return 1; }
    std::string err;
    kibo::NameDb* db = kibo::NameDb::Open(data.data(), data.size(), &err);
    if (!db) { std::printf("FAIL Open: %s\n", err.c_str()); return 1; }
    std::printf("OPEN %s  classes=%u methods=%u fields=%u  meta=%zu bytes\n",
                path, db->classes(), db->methods(), db->fields(), db->meta_json().size());
    expect(db->classes() > 100000 && db->methods() > 1000000, "计数量级");
    expect(!db->meta_json().empty() && db->meta_json()[0] == '{', "meta json");

    // 1) 类名严格升序
    bool sorted = true;
    kibo::kdb_detail::ClsView prev{}, cur{};
    std::string prev_name;
    for (uint32_t i = 0; i < db->classes(); ++i) {
        db->ClassAt(i, &cur);
        std::string name(cur.name, cur.name_len);
        if (i > 0 && !(prev_name < name)) { sorted = false; break; }
        prev_name = name;
        prev = cur;
    }
    expect(sorted, "类名升序");

    // 2) 定点查表
    int32_t off = 0; uint8_t fl = 0; std::string type;
    expect(db->FindField("UnityEngine.Vector3", "x", &off, &fl, &type) && off == 0 && type == "float",
           "Vector3::x");
    expect(db->FindField("UnityEngine.Object", "m_CachedPtr", &off, &fl, &type) && off == 16,
           "Object::m_CachedPtr offset=16");
    uint32_t rva = 0; uint16_t sh = 0;
    expect(db->FindMethod("UnityEngine.Vector3", "get_zero", 0, &rva, &fl, &sh), "Vector3::get_zero");
    expect((fl & kibo::kdb_detail::kMfStatic) != 0, "get_zero 是 static");
    // 同名方法在不同构建 RVA 不同：cn 196802164 / intl 196436344
    uint32_t want_rva = 196802164u;
    if (std::strstr(path, "intl") != nullptr) want_rva = 196436344u;
    expect(db->FindMethod("Lens.Gameplay.Modules.BigWorld.ControllableEntity",
                          "SetFlashEffectActive", 1, &rva, &fl, &sh) && rva == want_rva,
           "SetFlashEffectActive rva 符合该构建");
    expect(!db->FindMethod("No.Such.Class", "Nope", 0, &rva), "不存在的类返回 false");
    expect(!db->FindField("UnityEngine.Vector3", "nope", &off), "不存在的字段返回 false");
    expect(db->FindMethod("UnityEngine.Vector3", "get_zero", -1, &rva), "argc=-1 也能查");

    // 3) 随机回读：抽 20000 条方法，查表结果必须等于记录自身的 rva（同名同 argc 多条时取其中之一）
    std::srand(42);
    int bad = 0, checked = 0;
    for (int t = 0; t < 20000; ++t) {
        uint32_t ci = static_cast<uint32_t>(std::rand()) % db->classes();
        kibo::kdb_detail::ClsView c;
        db->ClassAt(ci, &c);
        if (c.method_count == 0) continue;
        uint32_t mi = c.method_first + static_cast<uint32_t>(std::rand()) % c.method_count;
        kibo::kdb_detail::MthView m;
        db->MethodAt(mi, &m);
        std::string cname(c.name, c.name_len), mname(m.name, m.name_len);
        if (!db->FindMethod(cname.c_str(), mname.c_str(), m.argc, &rva, &fl, &sh)) { ++bad; continue; }
        // 收集同类同名同 argc 的全部 rva
        bool in_group = (rva == m.rva);
        if (!in_group) {
            for (uint32_t k = c.method_first; k < c.method_first + c.method_count; ++k) {
                kibo::kdb_detail::MthView o;
                db->MethodAt(k, &o);
                if (o.argc == m.argc && std::string(o.name, o.name_len) == mname) {
                    if (o.rva == rva) { in_group = true; break; }
                }
            }
        }
        if (!in_group) ++bad;
        ++checked;
    }
    std::printf("  随机回读 %d 条，坏 %d\n", checked, bad);
    expect(bad == 0, "随机回读");

    // 4) 字段随机回读
    int fbad = 0, fchecked = 0;
    for (int t = 0; t < 20000; ++t) {
        uint32_t ci = static_cast<uint32_t>(std::rand()) % db->classes();
        kibo::kdb_detail::ClsView c;
        db->ClassAt(ci, &c);
        if (c.field_count == 0) continue;
        uint32_t fi = c.field_first + static_cast<uint32_t>(std::rand()) % c.field_count;
        kibo::kdb_detail::FldView fv;
        db->FieldAt(fi, &fv);
        std::string cname(c.name, c.name_len), fname(fv.name, fv.name_len);
        if (!db->FindField(cname.c_str(), fname.c_str(), &off, &fl, &type) || off != fv.offset) ++fbad;
        ++fchecked;
    }
    std::printf("  字段随机回读 %d 条，坏 %d\n", fchecked, fbad);
    expect(fbad == 0, "字段随机回读");

    delete db;
    std::printf("%s\n", g_fail == 0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}
