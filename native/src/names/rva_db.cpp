// RVDB1 读取器：body 里依次是 classes[] | methods[] | fields[] | strings，
// 字符串偏移相对 body 起点（格式见 tools/rvadb/rvdb.py）。
// 对外是 kibo::names 的查找 + kibo::game 的强实现（Method / FieldOffset / HasField / Ready）。
#include "names/rva_db.hpp"

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <vector>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "log.hpp"

namespace kibo {
namespace names {
namespace {

constexpr uint32_t kMagic = 0x42445652u;  // "RVDB"
constexpr uint16_t kVersion = 1;
constexpr uint16_t kFlagZlib = 0x1u;
constexpr uint32_t kNoRva = 0xFFFFFFFFu;
constexpr uint8_t kFfOffsetValid = 8;

constexpr size_t kClsSize = 36;
constexpr size_t kMthSize = 24;
constexpr size_t kFldSize = 20;

struct Header {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;
  uint32_t n_classes;
  uint32_t n_methods;
  uint32_t n_fields;
  uint32_t n_strings;
  uint32_t off_meta;
  uint32_t len_meta;
  uint32_t off_body;
  uint32_t len_body;
  uint32_t crc;
  uint32_t file_size;
  uint32_t raw_len;
  uint32_t min_rva;
  uint32_t max_rva;
  uint32_t reserved;
};
static_assert(sizeof(Header) == 64, "RVDB header 必须 64 字节");

struct ClassRec {
  uint32_t name_off;
  uint16_t name_len;
  uint8_t flags;
  uint8_t image;
  uint32_t token;
  uint32_t ti;
  uint32_t var;
  uint32_t mfirst;
  uint32_t mcount;
  uint32_t ffirst;
  uint32_t fcount;
};
struct MethodRec {
  uint32_t name_off;
  uint32_t rva;
  uint32_t ret_off;
  uint32_t params_off;
  uint16_t name_len;
  uint16_t ret_len;
  uint16_t params_len;
  uint8_t argc;
  uint8_t flags;
};
struct FieldRec {
  uint32_t name_off;
  uint32_t type_off;
  int32_t offset;
  uint16_t name_len;
  uint16_t type_len;
  uint8_t flags;
  uint8_t pad;
  uint16_t pad2;
};

struct Db {
  bool ready = false;
  std::vector<uint8_t> body;
  uint32_t n_classes = 0, n_methods = 0, n_fields = 0;
  size_t off_methods = 0, off_fields = 0;
  uint32_t min_rva = 0, max_rva = 0;
  uintptr_t base = 0;
  std::string path;
};

Db g_db;
std::mutex g_mu;

const ClassRec* ClassAt(uint32_t i) {
  return reinterpret_cast<const ClassRec*>(g_db.body.data() + kClsSize * i);
}
const MethodRec* MethodAt(uint32_t i) {
  return reinterpret_cast<const MethodRec*>(g_db.body.data() + g_db.off_methods + kMthSize * i);
}
const FieldRec* FieldAt(uint32_t i) {
  return reinterpret_cast<const FieldRec*>(g_db.body.data() + g_db.off_fields + kFldSize * i);
}
const char* Str(uint32_t off) {
  return reinterpret_cast<const char*>(g_db.body.data() + off);
}

int CompareClass(uint32_t i, const char* name, size_t len) {
  const ClassRec* c = ClassAt(i);
  const size_t n = std::min<size_t>(c->name_len, len);
  const int r = std::memcmp(Str(c->name_off), name, n);
  if (r != 0) return r;
  if (c->name_len < len) return -1;
  if (c->name_len > len) return 1;
  return 0;
}

bool FindClass(const char* name, size_t len, uint32_t* out) {
  uint32_t lo = 0;
  uint32_t hi = g_db.n_classes;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    const int r = CompareClass(mid, name, len);
    if (r < 0) {
      lo = mid + 1;
    } else if (r > 0) {
      hi = mid;
    } else {
      *out = mid;
      return true;
    }
  }
  return false;
}

struct MapRange {
  uintptr_t start;
  uintptr_t end;
  unsigned long long off;
  bool exec;
};

// libil2cpp.so 在此进程里被 libtprt 映射成多段、并且存在"只有前 41MB 的残缺副本"。
// 只取第一个 offset==0 会拿到残副本（base 错 → 所有 base+RVA 的 hook 都打到垃圾地址）。
// 这里用 ELF header + e_entry 落在可执行映射内来挑出真正那份。
uintptr_t FindIl2CppBase() {
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (f == nullptr) return 0;
  std::vector<MapRange> maps;
  char line[512];
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    if (std::strstr(line, "libil2cpp.so") == nullptr) continue;
    unsigned long long start = 0, end = 0, off = 0;
    char perms[8] = {0};
    if (std::sscanf(line, "%llx-%llx %7s %llx", &start, &end, perms, &off) != 4) continue;
    maps.push_back(MapRange{static_cast<uintptr_t>(start), static_cast<uintptr_t>(end), off,
                            perms[2] == 'x'});
  }
  std::fclose(f);
  if (maps.empty()) return 0;

  std::vector<uintptr_t> cands;
  for (const MapRange& m : maps) {
    if (m.off != 0) continue;
    bool dup = false;
    for (uintptr_t c : cands) {
      if (c == m.start) {
        dup = true;
        break;
      }
    }
    if (!dup) cands.push_back(m.start);
  }

  uintptr_t fallback = cands.empty() ? 0 : cands.front();
  for (uintptr_t base : cands) {
    const auto* hdr = reinterpret_cast<const unsigned char*>(base);
    if (hdr == nullptr) continue;
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') continue;
    uint64_t e_entry = 0;
    std::memcpy(&e_entry, hdr + 0x18, sizeof(e_entry));
    const uintptr_t entry = base + static_cast<uintptr_t>(e_entry);
    bool ok = false;
    for (const MapRange& m : maps) {
      if (m.exec && entry >= m.start && entry < m.end) {
        ok = true;
        break;
      }
    }
    if (ok) {
      __android_log_print(ANDROID_LOG_INFO, "Kibo",
                          "[names] libil2cpp base=0x%lx（候选 %zu 组，e_entry 校验通过）",
                          static_cast<unsigned long>(base), cands.size());
      return base;
    }
  }
  __android_log_print(ANDROID_LOG_WARN, "Kibo",
                      "[names] libil2cpp base 候选都未通过 e_entry 校验，退回 0x%lx",
                      static_cast<unsigned long>(fallback));
  return fallback;
}

bool SplitKey(const char* full, const char** cls, size_t* cls_len, const char** member,
              size_t* member_len) {
  if (full == nullptr) return false;
  const char* sep = std::strstr(full, "::");
  if (sep == nullptr) return false;
  *cls = full;
  *cls_len = static_cast<size_t>(sep - full);
  *member = sep + 2;
  *member_len = std::strlen(*member);
  return *cls_len > 0 && *member_len > 0;
}

}  // namespace

bool Init(const char* path) {
  // 运行时 il2cpp API 不依赖 RVA 表；先 probe 一次（失败只 log 一次，不影响表加载）
  kibo::api::Init();
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_db.ready) return true;
  if (path == nullptr || *path == '\0') return false;

  FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    LOGW("[names] 打不开 RVA 表：%s", path);
    return false;
  }
  std::fseek(f, 0, SEEK_END);
  const long fsize = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (fsize <= static_cast<long>(sizeof(Header))) {
    std::fclose(f);
    LOGW("[names] RVA 表太小");
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(fsize));
  const size_t got = std::fread(raw.data(), 1, raw.size(), f);
  std::fclose(f);
  if (got != raw.size()) return false;

  Header h{};
  std::memcpy(&h, raw.data(), sizeof(h));
  if (h.magic != kMagic || h.version != kVersion) {
    LOGW("[names] RVA 表 magic/version 不对");
    return false;
  }
  if (static_cast<size_t>(h.off_body) + h.len_body > raw.size()) return false;

  if ((h.flags & kFlagZlib) != 0) {
    if (h.raw_len == 0 || h.raw_len > (512u << 20)) return false;
    std::vector<uint8_t> body(h.raw_len);
    uLongf out_len = body.size();
    const int rc = uncompress(body.data(), &out_len, raw.data() + h.off_body, h.len_body);
    if (rc != Z_OK) {
      LOGW("[names] RVA 表解压失败 rc=%d", rc);
      return false;
    }
    body.resize(out_len);
    g_db.body = std::move(body);
  } else {
    g_db.body.assign(raw.begin() + h.off_body, raw.begin() + h.off_body + h.len_body);
  }

  g_db.n_classes = h.n_classes;
  g_db.n_methods = h.n_methods;
  g_db.n_fields = h.n_fields;
  g_db.off_methods = kClsSize * static_cast<size_t>(h.n_classes);
  g_db.off_fields = g_db.off_methods + kMthSize * static_cast<size_t>(h.n_methods);
  const size_t need = g_db.off_fields + kFldSize * static_cast<size_t>(h.n_fields);
  if (g_db.body.size() < need) return false;
  g_db.min_rva = h.min_rva;
  g_db.max_rva = h.max_rva;
  g_db.base = FindIl2CppBase();
  // 内存 ELF 兜底优先用同一个 base（私有 linker namespace 下 dlopen 拿不到句柄）
  kibo::api::SetBaseHint(g_db.base);
  g_db.path = path;
  g_db.ready = true;
  LOGI("[names] RVA 表就绪 classes=%u methods=%u fields=%u base=0x%lx",
       g_db.n_classes, g_db.n_methods, g_db.n_fields,
       static_cast<unsigned long>(g_db.base));
  return true;
}

bool Ready() {
  if (!g_db.ready) return false;
  if (g_db.base == 0) {
    // Activity 早期 il2cpp 可能还没映射：每秒重试一次，不刷屏
    static uint64_t last_try_ms = 0;
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - last_try_ms > 1000) {
      last_try_ms = now;
      g_db.base = FindIl2CppBase();
      if (g_db.base != 0) {
        LOGI("[names] il2cpp base=0x%lx",
                            static_cast<unsigned long>(g_db.base));
      }
    }
  }
  return g_db.base != 0;
}
const char* LoadedPath() { return g_db.path.c_str(); }
int ClassCount() { return static_cast<int>(g_db.n_classes); }
int MethodCount() { return static_cast<int>(g_db.n_methods); }
int FieldCount() { return static_cast<int>(g_db.n_fields); }

bool LookupMethod(const char* class_method, int argc, uint32_t* rva_out) {
  if (!Ready()) return false;
  const char* cls = nullptr;
  const char* meth = nullptr;
  size_t cls_len = 0, meth_len = 0;
  if (!SplitKey(class_method, &cls, &cls_len, &meth, &meth_len)) return false;
  uint32_t ci = 0;
  if (!FindClass(cls, cls_len, &ci)) return false;
  const ClassRec* c = ClassAt(ci);
  for (uint32_t i = c->mfirst; i < c->mfirst + c->mcount; ++i) {
    const MethodRec* m = MethodAt(i);
    if (m->rva == kNoRva || m->rva == 0) continue;
    if (m->name_len != meth_len) continue;
    if (std::memcmp(Str(m->name_off), meth, meth_len) != 0) continue;
    if (argc >= 0 && m->argc != static_cast<uint8_t>(argc)) continue;
    if (m->rva < g_db.min_rva || m->rva > g_db.max_rva) continue;
    *rva_out = m->rva;
    return true;
  }
  return false;
}

bool LookupField(const char* class_field, int32_t* offset_out) {
  if (!Ready()) return false;
  const char* cls = nullptr;
  const char* fld = nullptr;
  size_t cls_len = 0, fld_len = 0;
  if (!SplitKey(class_field, &cls, &cls_len, &fld, &fld_len)) return false;
  uint32_t ci = 0;
  if (!FindClass(cls, cls_len, &ci)) return false;
  const ClassRec* c = ClassAt(ci);
  for (uint32_t i = c->ffirst; i < c->ffirst + c->fcount; ++i) {
    const FieldRec* fr = FieldAt(i);
    if (fr->name_len != fld_len) continue;
    if (std::memcmp(Str(fr->name_off), fld, fld_len) != 0) continue;
    if ((fr->flags & kFfOffsetValid) == 0) return false;
    *offset_out = fr->offset;
    return true;
  }
  return false;
}

uintptr_t Base() { return g_db.base; }

}  // namespace names

// ---------------------------------------------------------------- kibo::game 强实现
// 优先级：运行时 il2cpp API（dlsym）优先；拿不到再回退离线 RVA 表。
namespace game {

namespace {
// MethodInfo 的第一个字段是 methodPointer（IL2CPP 各版本稳定；用之前校验可执行段）。
// MethodInfo 布局各版本/各服可能不同（ZZZ 国际服就是 klass 在前）。
// 这里不写死：先试 offset 0，不可执行再试 offset 8，并记一次日志说明实际布局。
void* MethodPointerFromMethodInfo(void* mi) {
  if (mi == nullptr) return nullptr;
  void* p0 = *reinterpret_cast<void**>(mi);
  if (p0 != nullptr && kibo::api::IsExecutablePointer(p0)) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) LOGI("[names] MethodInfo 布局：methodPointer@0x00");
    return p0;
  }
  void* p8 = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mi) + 8);
  if (p8 != nullptr && kibo::api::IsExecutablePointer(p8)) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) LOGI("[names] MethodInfo 布局：methodPointer@0x08（特殊布局）");
    return p8;
  }
  return nullptr;
}
}  // namespace

bool Ready() {
  if (kibo::api::Init() && kibo::api::Ready()) return true;
  return names::Ready();
}

namespace {
std::mutex g_mi_mu;
std::unordered_map<void*, void*> g_mi_by_fn;
}  // namespace

void* MethodInfoForPointer(void* fn) {
  std::lock_guard<std::mutex> lk(g_mi_mu);
  auto it = g_mi_by_fn.find(fn);
  return it == g_mi_by_fn.end() ? nullptr : it->second;
}

void* Method(const char* class_method, int argc) {
  // 只走 API：拿不到就明确报错（不再静默回退旧 RVA，避免"地址错位但不报错"）
  void* mi = MethodInfo(class_method, argc);
  void* fn = MethodPointerFromMethodInfo(mi);
  if (fn != nullptr) {
    std::lock_guard<std::mutex> lk(g_mi_mu);
    g_mi_by_fn[fn] = mi;
    return fn;
  }
  static std::atomic<int> s_fail{0};
  if (s_fail.fetch_add(1) < 32) {
    LOGW("[names] API 解析失败：%s(argc=%d)（MethodInfo=%p）", class_method, argc, mi);
  }
  return nullptr;
}

void* MethodInfoFor(const char* class_method, int argc) { return MethodInfo(class_method, argc); }

void* MethodInfo(const char* class_method, int argc) {
  if (!kibo::api::Init()) return nullptr;
  return kibo::api::FindMethod(class_method, argc);
}

uintptr_t FieldOffset(const char* class_field) {
  // 只走 API（il2cpp_class_get_field_from_name + field_get_offset）
  if (kibo::api::Init()) {
    void* field = nullptr;
    uint32_t off = 0;
    if (kibo::api::FindField(class_field, &field, &off)) return static_cast<uintptr_t>(off);
  }
  static std::atomic<int> s_fail{0};
  if (s_fail.fetch_add(1) < 32) LOGW("[names] 字段解析失败：%s", class_field);
  return 0;
}

bool HasField(const char* class_field) {
  if (kibo::api::Init()) {
    void* field = nullptr;
    uint32_t off = 0;
    if (kibo::api::FindField(class_field, &field, &off)) return true;
  }
  return false;
}

}  // namespace game
}  // namespace kibo

// ---------------------------------------------------------------- 设备端自检（IPC {"cmd":"api_probe"} 用）
// used/default：libkibo.so 是 -fvisibility=hidden + --gc-sections，不加会被裁掉/隐藏，
// 外部（Java dlsym 或别的 so）就拿不到；IPC 同 DSO 直调也依赖它别被 gc 掉。
#define KIBO_API_EXPORT extern "C" __attribute__((used, visibility("default")))

KIBO_API_EXPORT const char* kibo_api_probe_json(void) {
  return kibo::api::ProbeJson();
}

KIBO_API_EXPORT int kibo_api_probe(char* out, int cap) {
  const char* json = kibo::api::ProbeJson();
  if (out == nullptr || cap <= 0 || json == nullptr) return 0;
  const size_t n = std::strlen(json);
  const size_t copy = n < static_cast<size_t>(cap - 1) ? n : static_cast<size_t>(cap - 1);
  std::memcpy(out, json, copy);
  out[copy] = 0;
  return static_cast<int>(copy);
}

KIBO_API_EXPORT int kibo_api_resolved(void) { return kibo::api::ResolvedCount(); }
KIBO_API_EXPORT int kibo_api_total(void) { return kibo::api::TotalCount(); }