// il2cpp 运行时 API 动态解析实现。
//
// 两条路：
//   1) dlopen("libil2cpp.so", RTLD_NOLOAD) + dlsym —— 最快，但蓝原 libtprt 把
//      libil2cpp.so 放在**私有 linker namespace**，同进程 dlopen 默认 namespace 查不到；
//   2) 兜底：直接解析内存 ELF —— /proc/self/maps 找 libil2cpp 的映射 base，
//      读 ELF header -> phdr -> PT_DYNAMIC -> DT_SYMTAB/DT_STRTAB/DT_HASH(nchain)，
//      逐条读 dynsym 建 name->VA，再取 25 个 API 地址。多份解密映射时按
//      "能解析出多少个 il2cpp_* 符号"选最好的一份。
//
// 失败重试节流：最多每 5 秒一次，日志一行；成功只打一次。
#include "names/il2cpp_api.hpp"

#include <dlfcn.h>
#include <elf.h>
#include <link.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

#include "log.hpp"

namespace kibo {
namespace api {
namespace {

Table g_api;
std::mutex g_init_mu;
bool g_attempted = false;
std::chrono::steady_clock::time_point g_last_try;
int g_attempts = 0;
std::string g_mode = "none";
uintptr_t g_mem_base = 0;

std::mutex g_mu;
std::mutex g_attach_mu;  // 只保护 attach 状态；不要在持锁时调 FindClass（会再拿 g_mu）
thread_local bool t_attached = false;

std::unordered_map<std::string, void*> g_class_cache;
std::unordered_map<std::string, void*> g_method_cache;
std::unordered_map<std::string, std::pair<void*, uint32_t> > g_field_cache;
std::vector<void*> g_images;
// g_images_tried 只在"真正开始构建"时置位；API 未就绪 / domain 为空 / 构建失败都会回滚，
// 否则一次提前调用就会把镜像层永久判死（所有类都查不到）。
bool g_images_tried = false;
size_t g_images_seen = 0;
std::atomic<int> g_image_generation{0};  // 每次镜像列表重建 +1（事件驱动的重试信号）  // 上次构建时的程序集数量（HybridCLR DHE 加载后会变）
std::mutex g_images_mu;
std::mutex g_images_build_mu;

char g_err[256] = "";
std::atomic<bool> g_attach_logged{false};
std::atomic<int> g_class_miss_logged{0};

struct ApiEnt {
  const char* sym;
  void** slot;
};

// 25 个符号：函数指针表字段（顺序与 api.hpp Table 一致，symbol 名即 il2cpp_ 后缀）。
ApiEnt g_ents[] = {
    {"domain_get", reinterpret_cast<void**>(&g_api.domain_get)},
    {"domain_get_assemblies", reinterpret_cast<void**>(&g_api.domain_get_assemblies)},
    {"thread_attach", reinterpret_cast<void**>(&g_api.thread_attach)},
    {"thread_current", reinterpret_cast<void**>(&g_api.thread_current)},
    {"assembly_get_image", reinterpret_cast<void**>(&g_api.assembly_get_image)},
    {"image_get_class_count", reinterpret_cast<void**>(&g_api.image_get_class_count)},
    {"image_get_class", reinterpret_cast<void**>(&g_api.image_get_class)},
    {"class_from_name", reinterpret_cast<void**>(&g_api.class_from_name)},
    {"class_from_il2cpp_type", reinterpret_cast<void**>(&g_api.class_from_il2cpp_type)},
    {"class_get_name", reinterpret_cast<void**>(&g_api.class_get_name)},
    {"class_get_namespace", reinterpret_cast<void**>(&g_api.class_get_namespace)},
    {"class_get_method_from_name", reinterpret_cast<void**>(&g_api.class_get_method_from_name)},
    {"class_get_methods", reinterpret_cast<void**>(&g_api.class_get_methods)},
    {"class_get_field_from_name", reinterpret_cast<void**>(&g_api.class_get_field_from_name)},
    {"method_get_name", reinterpret_cast<void**>(&g_api.method_get_name)},
    {"method_get_param_count", reinterpret_cast<void**>(&g_api.method_get_param_count)},
    {"field_get_offset", reinterpret_cast<void**>(&g_api.field_get_offset)},
    {"field_get_value", reinterpret_cast<void**>(&g_api.field_get_value)},
    {"field_set_value", reinterpret_cast<void**>(&g_api.field_set_value)},
    {"runtime_invoke", reinterpret_cast<void**>(&g_api.runtime_invoke)},
    {"object_new", reinterpret_cast<void**>(&g_api.object_new)},
    {"string_new", reinterpret_cast<void**>(&g_api.string_new)},
    {"array_new", reinterpret_cast<void**>(&g_api.array_new)},
    {"gchandle_new", reinterpret_cast<void**>(&g_api.gchandle_new)},
    {"object_unbox", reinterpret_cast<void**>(&g_api.object_unbox)},
};
constexpr size_t kNumEnts = sizeof(g_ents) / sizeof(g_ents[0]);

void SetErr(const char* msg) {
  std::snprintf(g_err, sizeof(g_err), "%s", msg ? msg : "");
}

// /proc/self/maps 解析结果（读内存前做区间校验；全部只读，不 mprotect、不写）。
struct MapRange {
  uintptr_t lo;
  uintptr_t hi;
  uintptr_t offset;
  bool readable;
  bool exec;
  bool is_lib;
  bool has_path;
};
std::vector<MapRange> g_ranges;
uintptr_t g_base_hint = 0;
int g_mem_fd = -1;
int g_mem_errno = 0;
char g_mem_errstr[64] = "";

void ParseMaps() {
  g_ranges.clear();
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (f == nullptr) return;
  char line[1024];
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    unsigned long long start = 0, end = 0, off = 0;
    char perms[8] = {0};
    if (std::sscanf(line, "%llx-%llx %7s %llx", &start, &end, perms, &off) != 4) {
      continue;
    }
    MapRange r;
    r.lo = static_cast<uintptr_t>(start);
    r.hi = static_cast<uintptr_t>(end);
    r.offset = static_cast<uintptr_t>(off);
    r.readable = std::strlen(perms) > 0 && perms[0] == 'r';
    r.exec = std::strlen(perms) > 2 && perms[2] == 'x';
    r.is_lib = std::strstr(line, "libil2cpp.so") != nullptr;
    r.has_path = std::strchr(line, '/') != nullptr;
    if (r.hi > r.lo) g_ranges.push_back(r);
  }
  std::fclose(f);
  if (g_mem_fd < 0) g_mem_fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
}

const MapRange* FindRange(uintptr_t addr) {
  for (const MapRange& r : g_ranges) {
    if (addr >= r.lo && addr < r.hi) return &r;
  }
  return nullptr;
}

bool IsExecRange(uintptr_t addr) {
  for (const MapRange& r : g_ranges) {
    if (r.exec && addr >= r.lo && addr < r.hi) return true;
  }
  return false;
}

void SetMemErr() {
  g_mem_errno = errno;
  const char* s = std::strerror(errno);
  std::snprintf(g_mem_errstr, sizeof(g_mem_errstr), "%s(%d)", s ? s : "?",
                errno);
}

// 只读拷贝：优先 pread(/proc/self/mem)（私有 namespace/权限下比直接解引用稳），
// 仅当映射本身可读且 pread 失败时才退回 memcpy。地址必须先过 maps 区间校验。
bool ReadMem(uintptr_t addr, void* out, size_t len) {
  uint8_t* dst = reinterpret_cast<uint8_t*>(out);
  size_t done = 0;
  while (done < len) {
    const uintptr_t cur = addr + done;
    const MapRange* hit = FindRange(cur);
    if (hit == nullptr) {
      g_mem_errno = EFAULT;
      std::snprintf(g_mem_errstr, sizeof(g_mem_errstr), "not-mapped");
      return false;
    }
    const size_t n = std::min<size_t>(
        len - done, static_cast<size_t>(hit->hi - cur));
    // 只用 pread(/proc/self/mem)：直接 memcpy 读"文件映射尾部(超出文件大小)"的页会
    // 触发 SIGBUS(BUS_ADRERR)（实测 com.jimi.azurpromilia 18:19 崩溃）。
    if (g_mem_fd < 0) {
      // /proc/self/mem 打不开（部分 ROM/SELinux 禁止）→ 用 process_vm_readv 读自己进程内存。
      // 不要用裸 memcpy：越界/无权限页会直接 SIGSEGV/SEGV_ACCERR（2026-12-08 19:31 崩溃）。
      static std::atomic<bool> s_warned{false};
      if (!s_warned.exchange(true)) {
        LOGW("[names] /proc/self/mem 不可用(errno=%d)，改用 process_vm_readv", errno);
      }
      struct iovec local_iov{dst + done, n};
      struct iovec remote_iov{reinterpret_cast<void*>(cur), n};
      const ssize_t got = process_vm_readv(getpid(), &local_iov, 1, &remote_iov, 1, 0);
      if (got <= 0) {
        g_mem_errno = errno;
        std::snprintf(g_mem_errstr, sizeof(g_mem_errstr), "vm-readv-fail:%d", errno);
        return false;
      }
      done += static_cast<size_t>(got);
      continue;
    }
    const ssize_t got = pread(g_mem_fd, dst + done, n, static_cast<off_t>(cur));
    if (got <= 0) {
      if (got < 0) SetMemErr();
      else {
        g_mem_errno = EIO;
        std::snprintf(g_mem_errstr, sizeof(g_mem_errstr), "short-read");
      }
      return false;
    }
    done += static_cast<size_t>(got);
  }
  return true;
}

std::string HexBytes(const uint8_t* p, size_t n) {
  static const char* kHex = "0123456789abcdef";
  std::string s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    s.push_back(kHex[p[i] >> 4]);
    s.push_back(kHex[p[i] & 15]);
  }
  return s;
}

bool ReadCStr32(uintptr_t addr, char* out, size_t cap) {
  if (cap == 0) return false;
  for (size_t i = 0; i + 1 < cap; ++i) {
    if (!ReadMem(addr + i, out + i, 1)) return false;
    if (out[i] == 0) return true;
  }
  out[cap - 1] = 0;
  return true;
}

uint32_t Rd32(uintptr_t addr) {
  uint32_t v = 0;
  ReadMem(addr, &v, sizeof(v));
  return v;
}

uint64_t Rd64(uintptr_t addr) {
  uint64_t v = 0;
  ReadMem(addr, &v, sizeof(v));
  return v;
}

// ---------------------------------------------------------------- dlopen 路径
int FillFromDlsym(void* handle) {
  int n = 0;
  for (ApiEnt& e : g_ents) {
    char sym[128];
    std::snprintf(sym, sizeof(sym), "il2cpp_%s", e.sym);
    void* p = dlsym(handle, sym);
    *e.slot = p;
    if (p != nullptr) n++;
  }
  return n;
}

bool CoreReady() {
  return g_api.domain_get != nullptr && g_api.class_from_name != nullptr &&
         g_api.assembly_get_image != nullptr &&
         g_api.class_get_method_from_name != nullptr;
}

std::string LibPathFromMaps() {
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (f == nullptr) return std::string();
  char line[1024];
  std::string fallback;
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    if (std::strstr(line, "libil2cpp.so") == nullptr) continue;
    const char* p = std::strchr(line, '/');
    if (p == nullptr) continue;
    std::string path(p);
    while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
    const std::string suffix = " (deleted)";
    if (path.size() > suffix.size() &&
        path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
      path.resize(path.size() - suffix.size());
    }
    char perms[8] = {0};
    unsigned long long off = 1;
    std::sscanf(line, "%*s %7s %llx", perms, &off);
    if (off == 0 && std::strstr(perms, "r") != nullptr) return path;
    if (fallback.empty()) fallback = path;
  }
  std::fclose(f);
  return fallback;
}

// ---------------------------------------------------------------- 内存 ELF 路径
// ---------------------------------------------------------------- 内存 ELF 解析
struct LoadSeg {
  uintptr_t lo;
  uintptr_t hi;
  bool exec;
};

bool IsMapped(uintptr_t addr) { return FindRange(addr) != nullptr; }
bool IsMappedReadable(uintptr_t addr) {
  const MapRange* r = FindRange(addr);
  return r != nullptr && r->readable;
}

// 动态段里的指针可能是 link-time VA（base+VA）也可能被私有 loader 重定位成绝对地址，
// 两种都试：先看它本身是否已映射，再看 base+VA 是否映射。
uintptr_t ResolveVa(uintptr_t base, uint64_t va) {
  const uintptr_t raw = static_cast<uintptr_t>(va);
  // ELF 动态标签里的值几乎都是"相对模块基址的 VA 偏移"（这个 so 的偏移 < 0x1D00000）。
  // 之前先判断 raw 是否已映射，结果 0x4270b48 这种低地址恰好命中了别的映射 → STRTAB 没换算，
  // 名字全从错误内存读出来（日志：STRTAB raw=0x4270b48->0x4270b48，named=2698 但 il2cpp=0）。
  // 现在：< 1GB 的值一律当偏移处理；只有明显是绝对地址（>1GB）才原样用。
  constexpr uintptr_t kAbsThreshold = 0x40000000ull;
  if (raw < kAbsThreshold) {
    return base + raw;
  }
  if (IsMapped(raw)) return raw;
  if (IsMapped(base + raw)) return base + raw;
  return base + raw;
}

std::string PhdrFlags(uint32_t flags) {
  std::string s;
  s.push_back((flags & PF_R) ? 'R' : '-');
  s.push_back((flags & PF_W) ? 'W' : '-');
  s.push_back((flags & PF_X) ? 'X' : '-');
  return s;
}

struct ParsedElf {
  std::unordered_map<std::string, uintptr_t> syms;
  std::string why;
  std::string summary;  // 每个通过 header 校验的候选一行简版详情
  std::string detail;   // 前几次失败的多行详情
};

constexpr size_t kMaxDeepDetail = 3;
std::atomic<int> g_deep_diag{0};


// 极简版：直接从内存里的 ELF 解析 DT_SYMTAB/DT_STRTAB/DT_HASH，扫描所有名字以 il2cpp_ 开头的符号。
// 不走候选/exec 校验那套复杂逻辑（实测那套会把真符号全过滤掉：il2cpp_named=0 / exec_ok=0）。
bool SimpleParseMemElf(uintptr_t base, ParsedElf* r) {
  Elf64_Ehdr eh;
  if (!ReadMem(base, &eh, sizeof(eh))) return false;
  if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0) return false;
  if (eh.e_phnum == 0 || eh.e_phnum > 64) return false;
  std::vector<Elf64_Phdr> phds(eh.e_phnum);
  if (!ReadMem(base + eh.e_phoff, phds.data(), sizeof(Elf64_Phdr) * phds.size())) return false;
  bool have_dyn = false;
  uintptr_t dyn_va = 0;
  size_t dyn_size = 0;
  for (const auto& ph : phds) {
    if (ph.p_type == PT_DYNAMIC) {
      have_dyn = true;
      dyn_va = static_cast<uintptr_t>(ph.p_vaddr);
      dyn_size = static_cast<size_t>(ph.p_memsz);
    }
  }
  if (!have_dyn) return false;
  const size_t dyn_n = dyn_size / sizeof(Elf64_Dyn) + 1;
  std::vector<Elf64_Dyn> dyn(dyn_n);
  if (!ReadMem(base + dyn_va, dyn.data(), dyn_size)) return false;

  uintptr_t sym_va = 0, str_va = 0, hash_va = 0;
  size_t strsz = 0;
  for (const auto& d : dyn) {
    if (d.d_tag == DT_NULL) break;
    const uintptr_t val = static_cast<uintptr_t>(d.d_un.d_ptr);
    if (d.d_tag == DT_SYMTAB) sym_va = val;
    else if (d.d_tag == DT_STRTAB) str_va = val;
    else if (d.d_tag == DT_HASH) hash_va = val;
    else if (d.d_tag == DT_STRSZ) strsz = static_cast<size_t>(val);
  }
  if (sym_va == 0 || str_va == 0) return false;
  const uintptr_t sym_addr = (sym_va < 0x40000000ull) ? base + sym_va : sym_va;
  const uintptr_t str_addr = (str_va < 0x40000000ull) ? base + str_va : str_va;

  size_t count = 0;
  if (hash_va != 0) {
    const uintptr_t h = (hash_va < 0x40000000ull) ? base + hash_va : hash_va;
    uint32_t nbucket = 0, nchain = 0;
    if (ReadMem(h, &nbucket, 4) && ReadMem(h + 4, &nchain, 4)) count = nchain;
  }
  // DT_HASH 的 nchain 会小于真实 dynsym 数量（本 so：2699 vs 2713），
  // 尾部那 14 个符号正好可能包含核心 API → 用 (DT_STRTAB - DT_SYMTAB)/24 取大值。
  if (str_addr > sym_addr) {
    const size_t by_gap = (str_addr - sym_addr) / sizeof(Elf64_Sym);
    if (by_gap > count) count = by_gap;
  }
  if (count == 0 || count > 40000) count = 20000;

  std::string samples;
  int il2cpp_n = 0;
  for (size_t i = 0; i < count; ++i) {
    Elf64_Sym sym{};
    if (!ReadMem(sym_addr + i * sizeof(Elf64_Sym), &sym, sizeof(sym))) break;
    if (sym.st_name == 0) continue;
    if (strsz != 0 && sym.st_name >= strsz) continue;
    char name[256] = {0};
    const size_t want = 200;
    if (!ReadMem(str_addr + sym.st_name, name, want)) continue;
    name[sizeof(name) - 1] = 0;
    if (std::strncmp(name, "il2cpp_", 7) != 0) continue;
    const uintptr_t addr = (sym.st_value < 0x40000000ull) ? base + static_cast<uintptr_t>(sym.st_value)
                                                          : static_cast<uintptr_t>(sym.st_value);
    r->syms[name] = addr;
    if (il2cpp_n < 3) {
      samples += name;
      samples += " ";
    }
    ++il2cpp_n;
  }
  char buf[512];
  std::snprintf(buf, sizeof(buf),
                "simple base=0x%lx sym=0x%lx str=0x%lx count=%zu il2cpp=%d samples=%s",
                static_cast<unsigned long>(base), static_cast<unsigned long>(sym_addr),
                static_cast<unsigned long>(str_addr), count, il2cpp_n, samples.c_str());
  r->summary = buf;
  r->why = r->syms.empty() ? "simple:没有 il2cpp_ 符号" : "";
  return !r->syms.empty();
}

bool ParseMemElf(uintptr_t base, ParsedElf* r) {
  r->syms.clear();
  // 先用极简解析（直接扫 DT_SYMTAB 的 il2cpp_* 名字），成功就返回，避开复杂过滤链
  if (SimpleParseMemElf(base, r)) {
    r->detail.clear();
    return true;
  }
  r->syms.clear();
  r->why.clear();
  r->summary.clear();
  r->detail.clear();
  char buf[768];
  Elf64_Ehdr eh;
  if (!ReadMem(base, &eh, sizeof(eh))) {
    r->why = std::string("ELF header 不可读:") + g_mem_errstr;
    std::snprintf(buf, sizeof(buf), "cand=0x%lx header 读取失败（%s）",
                  static_cast<unsigned long>(base), g_mem_errstr);
    r->summary = buf;
    return false;
  }
  if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
      eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_AARCH64) {
    r->why = "ELF header 不合法";
    return false;
  }
  std::vector<LoadSeg> segs;
  bool have_dynamic = false;
  uintptr_t dyn_raw_va = 0;
  uintptr_t dyn_addr = 0;
  size_t dyn_size = 0;
  std::snprintf(buf, sizeof(buf),
                "[names] 内存 ELF 详情 base=0x%lx e_phoff=0x%llx e_phnum=%u",
                static_cast<unsigned long>(base),
                static_cast<unsigned long long>(eh.e_phoff),
                static_cast<unsigned>(eh.e_phnum));
  r->detail.append(buf);
  for (int i = 0; i < eh.e_phnum && i < 64; ++i) {
    Elf64_Phdr ph;
    if (!ReadMem(base + eh.e_phoff + static_cast<uintptr_t>(i) * eh.e_phentsize,
                 &ph, sizeof(ph))) {
      continue;
    }
    if (ph.p_type == PT_LOAD && ph.p_memsz != 0) {
      LoadSeg s2;
      s2.lo = ResolveVa(base, ph.p_vaddr);
      s2.hi = s2.lo + static_cast<uintptr_t>(ph.p_memsz);
      s2.exec = (ph.p_flags & PF_X) != 0;
      segs.push_back(s2);
      std::snprintf(buf, sizeof(buf),
                    "\n[names] PT_LOAD vaddr=0x%llx filesz=0x%llx memsz=0x%llx "
                    "flags=%s",
                    static_cast<unsigned long long>(ph.p_vaddr),
                    static_cast<unsigned long long>(ph.p_filesz),
                    static_cast<unsigned long long>(ph.p_memsz),
                    PhdrFlags(ph.p_flags).c_str());
      r->detail.append(buf);
    } else if (ph.p_type == PT_DYNAMIC) {
      have_dynamic = true;
      dyn_raw_va = static_cast<uintptr_t>(ph.p_vaddr);
      dyn_addr = ResolveVa(base, ph.p_vaddr);
      dyn_size = static_cast<size_t>(ph.p_memsz);
      std::snprintf(buf, sizeof(buf),
                    "\n[names] PT_DYNAMIC vaddr=0x%llx memsz=0x%llx -> addr=0x%lx%s",
                    static_cast<unsigned long long>(ph.p_vaddr),
                    static_cast<unsigned long long>(ph.p_memsz),
                    static_cast<unsigned long>(dyn_addr),
                    IsMappedReadable(dyn_addr) ? "(mapped)" : "(OUTSIDE-MAP!)");
      r->detail.append(buf);
    }
  }
  // 关键修复：PT_DYNAMIC 地址必须在可读映射里，否则读到的全是 0（不完整副本）
  if (!have_dynamic) {
    r->why = "没有 PT_DYNAMIC";
    std::snprintf(buf, sizeof(buf), "cand=0x%lx 没有 PT_DYNAMIC", static_cast<unsigned long>(base));
    r->summary = buf;
    return false;
  }
  if (!IsMappedReadable(dyn_addr)) {
    r->why = "PT_DYNAMIC 地址不在映射内（候选不完整，跳过）";
    std::snprintf(buf, sizeof(buf),
                  "cand=0x%lx PT_DYNAMIC=0x%lx 不在映射内（跳过，不读零）",
                  static_cast<unsigned long>(base),
                  static_cast<unsigned long>(dyn_addr));
    r->summary = buf;
    return false;
  }
  if (segs.empty()) {
    r->why = "没有 PT_LOAD";
    std::snprintf(buf, sizeof(buf), "cand=0x%lx 没有 PT_LOAD", static_cast<unsigned long>(base));
    r->summary = buf;
    return false;
  }
  uint64_t symtab_raw = 0, strtab_raw = 0, hash_raw = 0, gnu_hash_raw = 0;
  uint64_t strsz = 0;
  const size_t max_entries = std::min<size_t>(dyn_size / sizeof(Elf64_Dyn), 512);
  bool dyn_read_ok = true;
  for (size_t i = 0; i < max_entries; ++i) {
    Elf64_Dyn d;
    if (!ReadMem(dyn_addr + i * sizeof(Elf64_Dyn), &d, sizeof(d))) {
      dyn_read_ok = false;
      std::snprintf(buf, sizeof(buf),
                    "\n[names] DT 读取中断 i=%zu addr=0x%lx err=%s", i,
                    static_cast<unsigned long>(dyn_addr + i * sizeof(Elf64_Dyn)),
                    g_mem_errstr);
      r->detail.append(buf);
      break;
    }
    if (d.d_tag == DT_NULL) break;
    if (d.d_tag == DT_SYMTAB) symtab_raw = d.d_un.d_ptr;
    else if (d.d_tag == DT_STRTAB) strtab_raw = d.d_un.d_ptr;
    else if (d.d_tag == DT_HASH) hash_raw = d.d_un.d_ptr;
    else if (d.d_tag == DT_STRSZ) strsz = d.d_un.d_val;
    else if (d.d_tag == DT_GNU_HASH) gnu_hash_raw = d.d_un.d_ptr;
  }
  const uintptr_t symtab = symtab_raw ? ResolveVa(base, symtab_raw) : 0;
  const uintptr_t strtab = strtab_raw ? ResolveVa(base, strtab_raw) : 0;
  const uintptr_t hash = hash_raw ? ResolveVa(base, hash_raw) : 0;
  const uintptr_t gnu_hash = gnu_hash_raw ? ResolveVa(base, gnu_hash_raw) : 0;
  std::snprintf(buf, sizeof(buf),
                "\n[names] dyn: SYMTAB raw=0x%llx -> 0x%lx%s; STRTAB raw=0x%llx -> "
                "0x%lx%s; HASH raw=0x%llx -> 0x%lx%s; GNU_HASH raw=0x%llx; STRSZ=0x%llx",
                static_cast<unsigned long long>(symtab_raw),
                static_cast<unsigned long>(symtab),
                IsMappedReadable(symtab) ? "(mapped)" : "(OUTSIDE-MAP!)",
                static_cast<unsigned long long>(strtab_raw),
                static_cast<unsigned long>(strtab),
                IsMappedReadable(strtab) ? "(mapped)" : "(OUTSIDE-MAP!)",
                static_cast<unsigned long long>(hash_raw),
                static_cast<unsigned long>(hash),
                (hash_raw == 0 || IsMappedReadable(hash)) ? "" : "(OUTSIDE-MAP!)",
                static_cast<unsigned long long>(gnu_hash_raw),
                static_cast<unsigned long long>(strsz));
  r->detail.append(buf);
  const char* fail = nullptr;
  uint32_t count = 0, nchain = 0;
  if (!dyn_read_ok) {
    fail = "DT 读取中断（动态段不完整）";
  } else if (symtab == 0 || strtab == 0) {
    fail = "缺 DT_SYMTAB/DT_STRTAB";
  } else if (!IsMappedReadable(symtab)) {
    fail = "DT_SYMTAB 地址不在映射内";
  } else if (!IsMappedReadable(strtab)) {
    fail = "DT_STRTAB 地址不在映射内";
  } else if (hash != 0 && IsMappedReadable(hash)) {
    nchain = Rd32(hash + 4);  // [nbucket, nchain]
    count = nchain;
  } else if (gnu_hash != 0 && IsMappedReadable(gnu_hash)) {
    const uint32_t nbuckets = Rd32(gnu_hash);
    const uint32_t symoffset = Rd32(gnu_hash + 4);
    const uint32_t bloom_size = Rd32(gnu_hash + 8);
    if (nbuckets > 0 && nbuckets < 100000 && bloom_size < 10000) {
      const uintptr_t buckets = gnu_hash + 16 + static_cast<uintptr_t>(bloom_size) * 8;
      uint32_t maxb = 0;
      for (uint32_t b = 0; b < nbuckets; ++b) {
        const uint32_t v = Rd32(buckets + b * 4);
        if (v > maxb) maxb = v;
      }
      if (maxb < symoffset) {
        count = symoffset;
      } else {
        const uintptr_t chains = buckets + static_cast<uintptr_t>(nbuckets) * 4;
        uint32_t idx = maxb;
        for (uint32_t guard = 0; guard < 200000; ++guard) {
          const uint32_t h = Rd32(chains + static_cast<uintptr_t>(idx - symoffset) * 4);
          if ((h & 1) != 0) {
            count = idx + 1;
            break;
          }
          ++idx;
        }
      }
    }
  }
  // DT_HASH.nchain 可能比实际 dynsym 少（尾部只被 GNU_HASH 覆盖）；取估算上限的较大者
  if (strtab > symtab) {
    const uint64_t est = (strtab - symtab) / sizeof(Elf64_Sym);
    if (est > count && est < 300000) count = static_cast<uint32_t>(est);
  }
  uint32_t sym_read = 0, named = 0, defined = 0, il2cpp_named = 0, exec_ok_n = 0;
  std::string samples;
  if (fail == nullptr && (count == 0 || count > 300000)) fail = "dynsym 数量不可信";
  if (fail == nullptr) {
    for (uint32_t i = 0; i < count; ++i) {
      Elf64_Sym sym;
      if (!ReadMem(symtab + static_cast<uintptr_t>(i) * sizeof(Elf64_Sym), &sym,
                   sizeof(sym))) {
        std::snprintf(buf, sizeof(buf),
                      "\n[names] dynsym 读取中断 i=%u addr=0x%lx err=%s", i,
                      static_cast<unsigned long>(
                          symtab + static_cast<uintptr_t>(i) * sizeof(Elf64_Sym)),
                      g_mem_errstr);
        r->detail.append(buf);
        break;
      }
      ++sym_read;
      if (sym.st_name == 0) continue;
      char name[160];
      if (!ReadCStr32(strtab + sym.st_name, name, sizeof(name))) {
        if (i < 3) {
          std::snprintf(buf, sizeof(buf),
                        "\n[names] dynsym[%u] st_name=0x%x 名字读取失败", i,
                        sym.st_name);
          r->detail.append(buf);
        }
        continue;
      }
      ++named;
      if (i < 3) {
        std::snprintf(buf, sizeof(buf),
                      "\n[names] dynsym[%u] st_name=0x%x name=%s value=0x%llx "
                      "shndx=%u", i, sym.st_name, name,
                      static_cast<unsigned long long>(sym.st_value),
                      static_cast<unsigned>(sym.st_shndx));
        r->detail.append(buf);
        samples.append(name).push_back(' ');
      }
      if (sym.st_shndx == SHN_UNDEF) continue;
      ++defined;
      bool wanted = false;
      for (const ApiEnt& ent : g_ents) {
        if (std::strcmp(name, ent.sym) == 0) {
          wanted = true;
          break;
        }
      }
      if (!wanted) continue;
      ++il2cpp_named;
      uintptr_t addr = ResolveVa(base, sym.st_value);
      bool exec_ok = IsExecRange(addr);
      if (!exec_ok) {
        addr = static_cast<uintptr_t>(sym.st_value);
        exec_ok = IsExecRange(addr);
      }
      if (!exec_ok) continue;
      ++exec_ok_n;
      r->syms[name] = addr;
    }
    if (r->syms.empty()) fail = "没解析出目标符号";
  }
  // 每个 header 合法候选都打一行简版详情
  std::snprintf(buf, sizeof(buf),
                "cand=0x%lx dyn=0x%lx%s SYMTAB raw=0x%llx->0x%lx%s STRTAB "
                "raw=0x%llx->0x%lx%s HASH raw=0x%llx nchain=%u count=%u "
                "read=%u named=%u defined=%u il2cpp=%u exec_ok=%u matched=%zu -> %s",
                static_cast<unsigned long>(base),
                static_cast<unsigned long>(dyn_addr),
                IsMappedReadable(dyn_addr) ? "" : "(OUTSIDE-MAP)",
                static_cast<unsigned long long>(symtab_raw),
                static_cast<unsigned long>(symtab),
                IsMappedReadable(symtab) ? "" : "(OUTSIDE-MAP)",
                static_cast<unsigned long long>(strtab_raw),
                static_cast<unsigned long>(strtab),
                IsMappedReadable(strtab) ? "" : "(OUTSIDE-MAP)",
                static_cast<unsigned long long>(hash_raw), nchain, count, sym_read,
                named, defined, il2cpp_named, exec_ok_n, r->syms.size(),
                fail ? fail : "ok");
  r->summary = buf;
  if (fail != nullptr) {
    r->why = fail;
    std::snprintf(buf, sizeof(buf),
                  "\n[names] dynsym 统计: read=%u named=%u defined=%u "
                  "il2cpp=%u exec_ok=%u matched=%zu samples=%s",
                  sym_read, named, defined, il2cpp_named, exec_ok_n,
                  r->syms.size(), samples.c_str());
    r->detail.append(buf);
    return false;
  }
  return true;
}

namespace {
std::mutex g_export_mu;
std::unordered_map<std::string, uintptr_t> g_exports;
void RememberExports(const std::unordered_map<std::string, uintptr_t>& map) {
  std::lock_guard<std::mutex> lk(g_export_mu);
  g_exports = map;
  LOGI("[names] 已登记 il2cpp 导出符号 %zu 个（可 RawExport 按名查）", g_exports.size());
}
}  // namespace

int FillFromMemory(const std::unordered_map<std::string, uintptr_t>& map) {
  int n = 0;
  for (ApiEnt& e : g_ents) {
    // g_ents 里存的是去掉 "il2cpp_" 前缀的名字（domain_get 等），
    // 而内存 ELF 解析出来的是带前缀的真实符号名（il2cpp_domain_get）→ 两种都要查。
    auto it = map.find(e.sym);
    if (it == map.end()) it = map.find(std::string("il2cpp_") + e.sym);
    if (it != map.end()) {
      *e.slot = reinterpret_cast<void*>(it->second);
      n++;
    } else {
      *e.slot = nullptr;
    }
  }
  return n;
}

void TryDlopen() {
  void* h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
  std::string how = "dlopen:soname+NOLOAD";
  if (h == nullptr) {
    const std::string path = LibPathFromMaps();
    if (!path.empty()) {
      h = dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD);
      how = "dlopen:maps+NOLOAD";
      if (h == nullptr) {
        h = dlopen(path.c_str(), RTLD_NOW);
        how = "dlopen:maps";
      }
    }
  }
  if (h == nullptr) return;
  g_api.handle = h;
  g_api.total = static_cast<int>(kNumEnts);
  g_api.resolved = FillFromDlsym(h);
  g_api.ready = CoreReady();
  if (g_api.ready) {
    g_mode = "dlopen";
    g_mem_base = 0;
    LOGI("[names] il2cpp API 就绪（%s）：%d/%d，handle=%p", how.c_str(),
         g_api.resolved, g_api.total, h);
  } else {
    LOGW("[names] dlopen 拿到句柄但符号不全（%d/%d），转内存 ELF 兜底",
         g_api.resolved, g_api.total);
  }
}

struct CandidateDiag {
  uintptr_t base;
  std::string hdr;
  std::string why;
  int matched;
  bool ok;
};

bool HeaderLooksElf(uintptr_t base, std::string* hdr, std::string* why) {
  uint8_t h[16];
  g_mem_errno = 0;
  g_mem_errstr[0] = 0;
  if (!ReadMem(base, h, sizeof(h))) {
    *hdr = "";
    *why = std::string("read-fail:") + g_mem_errstr;
    return false;
  }
  *hdr = HexBytes(h, sizeof(h));
  if (!(h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F')) {
    *why = "magic-bad";
    return false;
  }
  if (h[4] != ELFCLASS64) {
    *why = "not-ELF64";
    return false;
  }
  Elf64_Ehdr eh;
  if (!ReadMem(base, &eh, sizeof(eh))) {
    *why = std::string("ehdr-read-fail:") + g_mem_errstr;
    return false;
  }
  if (eh.e_machine != EM_AARCH64) {
    *why = "not-aarch64";
    return false;
  }
  if (eh.e_phnum == 0 || eh.e_phnum > 64 ||
      eh.e_phentsize < static_cast<uint16_t>(sizeof(Elf64_Phdr))) {
    *why = "phdr-bad";
    return false;
  }
  return true;
}

// 候选 base：
//   1) 游戏侧算好的 il2cpp base（hint，最可靠）；
//   2) libil2cpp.so 每行映射的 start 和 start-offset（私有 loader 两种映射方式都覆盖）；
//   3) 匿名/无路径映射开头若是 ELF magic（真实解密映像可能没有路径），也收进来。
// 去重后逐个用 ELF header 校验，只有能读出合法 header 的那一两个才继续。
std::vector<uintptr_t> CandidateBases() {
  std::vector<uintptr_t> cands;
  auto add = [&cands](uintptr_t b) {
    if (b == 0) return;
    for (uintptr_t x : cands) {
      if (x == b) return;
    }
    cands.push_back(b);
  };
  if (g_base_hint != 0) add(g_base_hint);
  for (const MapRange& r : g_ranges) {
    if (r.is_lib) {
      add(r.lo);
      if (r.offset <= r.lo) add(r.lo - r.offset);
    }
  }
  for (const MapRange& r : g_ranges) {
    if (r.has_path || !r.readable) continue;
    uint8_t m[4];
    if (!ReadMem(r.lo, m, sizeof(m))) continue;
    if (m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F') {
      add(r.lo);
      if (r.offset <= r.lo) add(r.lo - r.offset);
    }
  }
  return cands;
}

// 头里的 PT_LOAD vaddr 与内存实际映射可能差一个常量（libtprt 解密布局与磁盘 ELF 不完全一致）。
// 用第一个可执行 PT_LOAD 的期望地址去找最近的 libil2cpp 可执行映射，差值为页对齐时返回校正 base。
bool AlignCorrectedBase(uintptr_t base, uintptr_t* out) {
  Elf64_Ehdr eh;
  if (!ReadMem(base, &eh, sizeof(eh))) return false;
  uintptr_t exec_vaddr = 0;
  bool have = false;
  for (int i = 0; i < eh.e_phnum && i < 64; ++i) {
    Elf64_Phdr ph;
    if (!ReadMem(base + eh.e_phoff + static_cast<uintptr_t>(i) * eh.e_phentsize,
                 &ph, sizeof(ph))) {
      continue;
    }
    if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) != 0 && ph.p_memsz != 0) {
      exec_vaddr = static_cast<uintptr_t>(ph.p_vaddr);
      have = true;
      break;
    }
  }
  if (!have) return false;
  const uintptr_t expected = base + exec_vaddr;
  if (IsExecRange(expected)) return false;
  uintptr_t best_lo = 0;
  uintptr_t best_d = static_cast<uintptr_t>(-1);
  for (const MapRange& r : g_ranges) {
    if (!r.exec || !r.is_lib) continue;
    const uintptr_t d = r.lo > expected ? r.lo - expected : expected - r.lo;
    if (d < best_d) {
      best_d = d;
      best_lo = r.lo;
    }
  }
  if (best_lo == 0 || best_d > 0x200000) return false;
  const uintptr_t delta = best_lo - expected;
  const uintptr_t nb = base + delta;
  if (nb == base || (nb & 0xfff) != 0 || !IsMapped(nb)) return false;
  *out = nb;
  return true;
}

void TryMemoryElf() {
  ParseMaps();
  if (g_ranges.empty()) {
    SetErr("maps 为空");
    return;
  }
  const std::vector<uintptr_t> cands = CandidateBases();
  if (cands.empty()) {
    SetErr("没有候选 base");
    return;
  }
  struct Hit {
    int matched;
    uintptr_t base;
    std::unordered_map<std::string, uintptr_t> syms;
  };
  std::vector<Hit> hits;
  std::vector<CandidateDiag> diag;
  static std::mutex sum_mu;
  static std::map<uintptr_t, std::string> last_summary;
  const size_t kMaxCandidates = 24;
  for (size_t i = 0; i < cands.size() && i < kMaxCandidates; ++i) {
    uintptr_t base = cands[i];
    std::string hdr;
    std::string why;
    if (!HeaderLooksElf(base, &hdr, &why)) {
      diag.push_back(CandidateDiag{base, hdr, why, -1, false});
      continue;
    }
    ParsedElf pe;
    bool ok = ParseMemElf(base, &pe);
    if (!ok) {
      uintptr_t corrected = 0;
      if (AlignCorrectedBase(base, &corrected)) {
        ParsedElf pe2;
        if (ParseMemElf(corrected, &pe2)) {
          LOGW("[names] 内存 ELF base 校正 0x%lx -> 0x%lx",
               static_cast<unsigned long>(base),
               static_cast<unsigned long>(corrected));
          base = corrected;
          pe = pe2;
          ok = true;
        }
      }
    }
    // 每个通过 header 校验的候选都打一行简版详情（同一候选内容变了才重复打）
    bool log_summary = false;
    {
      std::lock_guard<std::mutex> lk(sum_mu);
      auto it = last_summary.find(base);
      if (it == last_summary.end() || it->second != pe.summary) {
        last_summary[base] = pe.summary;
        log_summary = true;
      }
    }
    if (log_summary) {
      LOGW("[names] 内存 ELF 候选详情 %s", pe.summary.c_str());
    }
    if (!ok) {
      diag.push_back(CandidateDiag{base, hdr, pe.why, static_cast<int>(pe.syms.size()), false});
      if (g_deep_diag.fetch_add(1) < static_cast<int>(kMaxDeepDetail)) {
        LOGW("%s", pe.detail.c_str());
      }
      continue;
    }
    diag.push_back(CandidateDiag{base, hdr, "ok", static_cast<int>(pe.syms.size()), true});
    Hit h;
    h.matched = static_cast<int>(pe.syms.size());
    h.base = base;
    h.syms = std::move(pe.syms);
    hits.push_back(std::move(h));
  }
  if (hits.empty()) {
    std::string line;
    const size_t kMaxDiag = 10;
    for (size_t i = 0; i < diag.size() && i < kMaxDiag; ++i) {
      char buf[192];
      std::snprintf(buf, sizeof(buf), "%s0x%lx hdr=%s %s",
                    i == 0 ? "" : "；", static_cast<unsigned long>(diag[i].base),
                    diag[i].hdr.empty() ? "-" : diag[i].hdr.c_str(),
                    diag[i].why.c_str());
      line += buf;
    }
    if (diag.size() > kMaxDiag) line += "；…";
    if (line.empty()) line = "没有可读 ELF header 的候选";
    LOGW("[names] 内存 ELF 解析失败（候选 %zu 组，pread /proc/self/mem）：%s",
         cands.size(), line.c_str());
    char msg[256];
    std::snprintf(msg, sizeof(msg), "内存 ELF 解析失败（候选 %zu 组）",
                  cands.size());
    SetErr(msg);
    return;
  }
  std::sort(hits.begin(), hits.end(),
            [](const Hit& a, const Hit& b) { return a.matched > b.matched; });
  bool logged_detail = false;
  for (Hit& h : hits) {
    g_api.handle = nullptr;
    g_api.total = static_cast<int>(kNumEnts);
    g_api.resolved = FillFromMemory(h.syms);
    RememberExports(h.syms);
    g_api.ready = CoreReady();
    if (!g_api.ready) {
      if (!logged_detail && !h.syms.empty()) {
        logged_detail = true;
        LOGW("[names] 候选命中 %zu 个符号，解析 %d/%d，缺失：", h.syms.size(),
             g_api.resolved, g_api.total);
        for (const ApiEnt& e : g_ents) {
          if (h.syms.find(e.sym) == h.syms.end() &&
              h.syms.find(std::string("il2cpp_") + e.sym) == h.syms.end()) {
            LOGW("[names]   缺 %s", e.sym);
          }
        }
      }
      continue;
    }
    g_mode = "memory-elf";
    g_mem_base = h.base;
    {
      static std::atomic<bool> s_dumped{false};
      if (!s_dumped.exchange(true)) {
        for (const ApiEnt& e : g_ents) {
          LOGI("[names] api %s = 0x%lx", e.sym,
               static_cast<unsigned long>(reinterpret_cast<uintptr_t>(*e.slot)));
        }
      }
    }
    LOGI("[names] il2cpp API 就绪（内存 ELF）：%d/%d，base=0x%lx，候选 %zu 组",
         g_api.resolved, g_api.total, static_cast<unsigned long>(h.base),
         cands.size());
    return;
  }
  {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
      LOGW("[names] 内存 ELF 缺核心 API：domain_get=%d class_from_name=%d "
           "assembly_get_image=%d class_get_method_from_name=%d（已解析 %d）",
           g_api.domain_get ? 1 : 0, g_api.class_from_name ? 1 : 0,
           g_api.assembly_get_image ? 1 : 0, g_api.class_get_method_from_name ? 1 : 0,
           g_api.resolved);
    }
  }
  SetErr("内存 ELF 命中符号但不满足核心 API");
}


// ---------------------------------------------------------------- 快速确定性解析
// 用户思路：模块基址不用"候选一个个试"，maps 里 offset=0 的 libil2cpp 映射就是候选，
// 再用"文件头里第一个可执行 PT_LOAD 的 vaddr"去校验：base+text_va 必须等于某个 r-xp 映射起点。
// 校验通过的那个才是真 base（排除 libtprt 留下的残缺副本），随后直接按 DT_SYMTAB/DT_STRTAB 扫描。
bool FileFirstExecVa(const char* path, uintptr_t* out) {
  FILE* f = std::fopen(path, "rb");
  if (f == nullptr) return false;
  Elf64_Ehdr eh{};
  bool ok = std::fread(&eh, sizeof(eh), 1, f) == 1;
  if (!ok || std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_phnum == 0 ||
      eh.e_phnum > 64) {
    std::fclose(f);
    return false;
  }
  std::vector<Elf64_Phdr> ph(eh.e_phnum);
  ok = std::fseek(f, static_cast<long>(eh.e_phoff), SEEK_SET) == 0 &&
       std::fread(ph.data(), sizeof(Elf64_Phdr), ph.size(), f) == ph.size();
  std::fclose(f);
  if (!ok) return false;
  for (const Elf64_Phdr& p : ph) {
    if (p.p_type == PT_LOAD && (p.p_flags & PF_X) != 0) {
      *out = static_cast<uintptr_t>(p.p_vaddr);
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------- 文件 ELF 解析（首选）
// 从 APK 里的 libil2cpp.so 文件直接读 .dynamic/.dynsym/.dynstr，不依赖 /proc/self/mem，
// 也不受私有 linker namespace 限制；地址 = maps 里的 base + st_value。
bool FileVaddrToOff(const std::vector<Elf64_Phdr>& ph, uint64_t va, uint64_t* off) {
  for (const Elf64_Phdr& p : ph) {
    if (p.p_type != PT_LOAD) continue;
    if (va >= p.p_vaddr && va < p.p_vaddr + p.p_filesz) {
      *off = p.p_offset + (va - p.p_vaddr);
      return true;
    }
  }
  return false;
}

bool SimpleParseFileElf(const char* path, uintptr_t base, ParsedElf* r) {
  FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    r->why = "文件打不开";
    return false;
  }
  Elf64_Ehdr eh{};
  bool ok = std::fread(&eh, sizeof(eh), 1, f) == 1;
  if (!ok || std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_phnum == 0 ||
      eh.e_phnum > 64) {
    std::fclose(f);
    r->why = "文件头无效";
    return false;
  }
  std::vector<Elf64_Phdr> ph(eh.e_phnum);
  ok = std::fseek(f, static_cast<long>(eh.e_phoff), SEEK_SET) == 0 &&
       std::fread(ph.data(), sizeof(Elf64_Phdr), ph.size(), f) == ph.size();
  if (!ok) {
    std::fclose(f);
    r->why = "程序头读取失败";
    return false;
  }
  const Elf64_Phdr* dynp = nullptr;
  for (const Elf64_Phdr& p : ph) {
    if (p.p_type == PT_DYNAMIC) {
      dynp = &p;
      break;
    }
  }
  if (dynp == nullptr || dynp->p_filesz < sizeof(Elf64_Dyn)) {
    std::fclose(f);
    r->why = "没有 PT_DYNAMIC";
    return false;
  }
  std::vector<Elf64_Dyn> dyn(dynp->p_filesz / sizeof(Elf64_Dyn) + 1);
  ok = std::fseek(f, static_cast<long>(dynp->p_offset), SEEK_SET) == 0 &&
       std::fread(dyn.data(), sizeof(Elf64_Dyn), dyn.size(), f) >= 1;
  if (!ok) {
    std::fclose(f);
    r->why = "动态段读取失败";
    return false;
  }
  uint64_t sym_va = 0, str_va = 0, hash_va = 0, gnu_hash_va = 0, strsz = 0;
  for (const Elf64_Dyn& d : dyn) {
    if (d.d_tag == DT_NULL) break;
    const uint64_t v = static_cast<uint64_t>(d.d_un.d_ptr);
    if (d.d_tag == DT_SYMTAB) sym_va = v;
    else if (d.d_tag == DT_STRTAB) str_va = v;
    else if (d.d_tag == DT_HASH) hash_va = v;
    else if (d.d_tag == DT_GNU_HASH) gnu_hash_va = v;
    else if (d.d_tag == DT_STRSZ) strsz = v;
  }
  if (sym_va == 0 || str_va == 0) {
    std::fclose(f);
    r->why = "缺 DT_SYMTAB/DT_STRTAB";
    return false;
  }
  uint64_t sym_off = 0, str_off = 0, hash_off = 0, gnu_off = 0;
  if (!FileVaddrToOff(ph, sym_va, &sym_off) || !FileVaddrToOff(ph, str_va, &str_off)) {
    std::fclose(f);
    r->why = "SYMTAB/STRTAB 不在任何 PT_LOAD 内";
    return false;
  }
  if (hash_va != 0) FileVaddrToOff(ph, hash_va, &hash_off);
  if (gnu_hash_va != 0) FileVaddrToOff(ph, gnu_hash_va, &gnu_off);
  uint32_t count = 0;
  auto rd32 = [&](uint64_t off, uint32_t* out) {
    return std::fseek(f, static_cast<long>(off), SEEK_SET) == 0 &&
           std::fread(out, 4, 1, f) == 1;
  };
  if (hash_off != 0) {
    uint32_t nbucket = 0, nchain = 0;
    if (rd32(hash_off, &nbucket) && rd32(hash_off + 4, &nchain)) count = nchain;
  } else if (gnu_off != 0) {
    uint32_t nbuckets = 0, symoffset = 0, bloom_size = 0;
    if (rd32(gnu_off, &nbuckets) && rd32(gnu_off + 4, &symoffset) &&
        rd32(gnu_off + 8, &bloom_size) && nbuckets > 0 && nbuckets < 200000 &&
        bloom_size < 10000) {
      const uint64_t buckets = gnu_off + 16 + static_cast<uint64_t>(bloom_size) * 8;
      uint32_t maxb = 0;
      for (uint32_t b = 0; b < nbuckets; ++b) {
        uint32_t v = 0;
        if (!rd32(buckets + b * 4ULL, &v)) break;
        if (v > maxb) maxb = v;
      }
      if (maxb < symoffset) {
        count = symoffset;
      } else {
        count = maxb + 1;  // 保守上限，扫描时按 DT_NULL/空名跳过
      }
    }
  }
  if (str_va > sym_va) {
    const uint64_t est = (str_va - sym_va) / sizeof(Elf64_Sym);
    if (est > count && est < 400000) count = static_cast<uint32_t>(est);
  }
  if (count == 0 || count > 400000) {
    std::fclose(f);
    r->why = "dynsym 数量不可信";
    return false;
  }
  std::unordered_map<std::string, uintptr_t> syms;
  for (uint32_t i = 0; i < count; ++i) {
    Elf64_Sym sym{};
    if (std::fseek(f, static_cast<long>(sym_off + i * sizeof(Elf64_Sym)), SEEK_SET) != 0 ||
        std::fread(&sym, sizeof(sym), 1, f) != 1) {
      break;
    }
    if (sym.st_name == 0 || sym.st_shndx == SHN_UNDEF) continue;
    char name[192] = {0};
    if (std::fseek(f, static_cast<long>(str_off + sym.st_name), SEEK_SET) != 0) break;
    if (std::fread(name, 1, sizeof(name) - 1, f) == 0) continue;
    name[sizeof(name) - 1] = 0;
    if (std::strstr(name, "il2cpp_") == nullptr) continue;
    syms.emplace(name, base + static_cast<uintptr_t>(sym.st_value));
  }
  std::fclose(f);
  if (syms.empty()) {
    r->why = "文件里没有 il2cpp_ 符号";
    return false;
  }
  r->syms = std::move(syms);
  return true;
}

bool FastResolve() {
  const std::string path = LibPathFromMaps();
  if (path.empty()) return false;
  uintptr_t text_va = 0;
  if (!FileFirstExecVa(path.c_str(), &text_va)) return false;
  ParseMaps();
  uintptr_t base = 0;
  for (const MapRange& r : g_ranges) {
    if (!r.is_lib || r.offset != 0) continue;
    const uintptr_t want = r.lo + text_va;
    bool match = false;
    for (const MapRange& e : g_ranges) {
      if (e.is_lib && e.exec && e.lo == want) {
        match = true;
        break;
      }
    }
    if (match) {
      base = r.lo;
      break;
    }
  }
  if (base == 0) return false;
  ParsedElf pe;
  bool from_file = SimpleParseFileElf(path.c_str(), base, &pe);
  if (!from_file) {
    LOGW("[names] 文件 ELF 解析失败（%s），回退内存 ELF", pe.why.c_str());
    if (!SimpleParseMemElf(base, &pe)) return false;
  }
  g_api.handle = nullptr;
  g_api.total = static_cast<int>(kNumEnts);
  g_api.resolved = FillFromMemory(pe.syms);
  RememberExports(pe.syms);
  g_api.ready = CoreReady();
  if (g_api.ready) {
    g_mode = from_file ? "fast-file" : "fast-deterministic";
    g_mem_base = base;
    LOGI("[names] il2cpp API 就绪（快速解析）：%d/%d base=0x%lx sym=%zu",
         g_api.resolved, g_api.total, static_cast<unsigned long>(base), pe.syms.size());
    return true;
  }
  LOGW("[names] 快速解析：base=0x%lx 命中 %zu 符号，核心 API %d/%d（缺 %s）",
       static_cast<unsigned long>(base), pe.syms.size(), g_api.resolved, g_api.total,
       pe.summary.c_str());
  return false;
}

void DoInit() {
  if (FastResolve()) return;
  SetErr("");
  g_mode = "none";
  ParseMaps();
  TryDlopen();
  if (g_api.ready) return;
  TryMemoryElf();
}

// ---------------------------------------------------------------- 名字查找
void BuildImagesOnce();
void* FindClassUncached(const char* full);

bool EnsureAttachedImpl() {
  if (t_attached) return true;
  if (g_api.domain_get == nullptr) return false;
  void* domain = g_api.domain_get();
  if (domain == nullptr) {
    SetErr("il2cpp_domain_get() 为空（il2cpp 还没初始化）");
    return false;
  }
  if (g_api.thread_attach != nullptr) g_api.thread_attach(domain);
  t_attached = true;
  if (!g_attach_logged.exchange(true)) {
    LOGI("[names] il2cpp thread attached（domain=%p）", domain);
    // 成功解析后打一条样例：EntityManager + get_ControllingEntity
    void* k = FindClass("Lens.Gameplay.Modules.BigWorld.EntityManager");
    void* mi = nullptr;
    if (k != nullptr && g_api.class_get_method_from_name != nullptr) {
      mi = g_api.class_get_method_from_name(k, "get_ControllingEntity", 0);
    }
    LOGI("[names] 样例解析：EntityManager=%p get_ControllingEntity(0)=%p", k, mi);
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口
bool Init() {
  if (g_api.ready) return true;
  {
    std::lock_guard<std::mutex> lk(g_init_mu);
    if (g_api.ready) return true;
    const auto now = std::chrono::steady_clock::now();
    if (g_attempted &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_last_try)
                .count() < 5000) {
      return false;  // 失败节流：5 秒内不重试、不刷日志
    }
    g_attempted = true;
    g_last_try = now;
    ++g_attempts;
    DoInit();
    if (g_api.ready) {
      LOGI("[names] il2cpp API 解析完成：mode=%s resolved=%d/%d attempt=%d",
           g_mode.c_str(), g_api.resolved, g_api.total, g_attempts);
      return true;
    }
    LOGW("[names] il2cpp API 解析失败（第 %d 次，每 5s 重试）：%s", g_attempts,
         g_err[0] ? g_err : "unknown");
    return false;
  }
}

bool Ready() { return Init() && g_api.domain_get != nullptr; }
Table& Get() { return g_api; }
int ResolvedCount() { return g_api.resolved; }
int TotalCount() { return g_api.total; }
const char* LastError() { return g_err; }
const char* Mode() { return g_mode.c_str(); }
void SetBaseHint(uintptr_t base) { g_base_hint = base; }

bool DomainReady() {
  if (!Init()) return false;
  return g_api.domain_get != nullptr && g_api.domain_get() != nullptr;
}

bool EnsureThreadAttached() {
  if (!Init()) return false;
  if (t_attached) return true;
  std::lock_guard<std::mutex> lk(g_attach_mu);
  if (t_attached) return true;
  return EnsureAttachedImpl();
}

namespace {

// 取 g_images 快照：查找期间不持有锁，也不让别的线程在遍历时重建/清空它。
std::vector<void*> SnapshotImages() {
  std::lock_guard<std::mutex> lk(g_images_mu);
  return g_images;
}

// HybridCLR DHE：业务程序集（Assembly-CSharp 等）是在游戏启动后才加载的，
// 加载前 domain_get_assemblies 只有 AOT 的 ~170 项，加载后会变成 ~177 项。
// 所以这里不能"构建一次就永久跳过"，必须每次检查程序集数量，变化就重建。
// 节流：最多 1 秒一次，避免 FindClass miss 时疯狂重建。
void BuildImagesOnce() {
  if (g_api.domain_get == nullptr || g_api.domain_get_assemblies == nullptr ||
      g_api.assembly_get_image == nullptr) {
    static std::atomic<int> s_defer{0};
    if (s_defer.fetch_add(1) < 6) LOGW("[names] 镜像构建推迟（API 未就绪）");
    return;
  }
  void* domain = g_api.domain_get();
  if (domain == nullptr) return;

  static std::atomic<int64_t> s_last_ms{0};
  struct timespec ts_now {};
  clock_gettime(CLOCK_MONOTONIC, &ts_now);
  const int64_t now_ms =
      static_cast<int64_t>(ts_now.tv_sec) * 1000 + ts_now.tv_nsec / 1000000;
  const int64_t last = s_last_ms.load(std::memory_order_relaxed);
  if (now_ms - last < 1000) return;
  s_last_ms.store(now_ms, std::memory_order_relaxed);

  size_t n = 0;
  void** asms = reinterpret_cast<void**>(g_api.domain_get_assemblies(domain, &n));
  if (asms == nullptr || n == 0) return;

  {
    std::lock_guard<std::mutex> lk(g_images_mu);
    if (n == g_images_seen && !g_images.empty()) return;  // 程序集数量没变，不用重建
  }

  std::vector<void*> built;
  built.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    void* img = g_api.assembly_get_image(asms[i]);
    if (img != nullptr) built.push_back(img);
  }
  if (built.empty()) return;

  size_t image_count = 0;
  {
    std::lock_guard<std::mutex> lk(g_images_mu);
    g_images.swap(built);  // 覆盖式写入
    g_images_seen = n;
    g_image_generation.fetch_add(1);
    image_count = g_images.size();
  }
  static std::atomic<int> s_logged{0};
  if (s_logged.fetch_add(1) < 6) {
    LOGI("[names] 镜像列表更新：images=%zu（assemblies=%zu，domain=%p）", image_count, n, domain);
  }
  // 只在第一次构建时打印完整镜像清单，用来核对业务程序集是否进来
  static std::atomic<bool> s_dumped{false};
  if (!s_dumped.exchange(true)) {
    using ImageNameFn = const char* (*)(void*);
    auto image_name = reinterpret_cast<ImageNameFn>(RawExport("il2cpp_image_get_name"));
    size_t total = 0;
    for (size_t i = 0; i < image_count; ++i) {
      void* img = g_images[i];
      const size_t c = g_api.image_get_class_count ? g_api.image_get_class_count(img) : 0;
      total += c;
      const char* nm = image_name ? image_name(img) : "?";
      if (c > 2000 || (nm && (std::strstr(nm, "CSharp") || std::strstr(nm, "Azur")))) {
        LOGW("[names]   image[%zu] name='%s' classes=%zu", i, nm ? nm : "?", c);
      }
    }
    LOGW("[names]   镜像类总数=%zu", total);
  }
}

void* FindClassUncached(const char* full) {
  BuildImagesOnce();
  // 用快照遍历：查找期间不持锁，避免与后台重建镜像互相干扰。
  const std::vector<void*> images = SnapshotImages();
  if (images.empty()) return nullptr;
  // 拆 ns / name（只按最后一个点拆一次；不把整串拼起来做比较）
  const char* last_dot = std::strrchr(full, '.');
  std::string ns;
  std::string name;
  if (last_dot != nullptr && last_dot != full) {
    ns.assign(full, static_cast<size_t>(last_dot - full));
    name.assign(last_dot + 1);
  } else {
    name.assign(full);
  }
  if (name.empty()) return nullptr;

  // 1) 正规 API：class_from_name(image, ns, name) —— 每个 image 拿返回的 Il2CppClass*
  //    （ns 允许为空串：全局命名空间的类也要走一次正规 API，而不是只能靠遍历）
  if (g_api.class_from_name != nullptr) {
    for (void* img : images) {
      void* k = g_api.class_from_name(img, ns.c_str(), name.c_str());
      if (k != nullptr) return k;
    }
  }

  // 2) 遍历每个 image 的类列表，用 class_get_name / class_get_namespace 分别比较
  if (g_api.image_get_class != nullptr && g_api.image_get_class_count != nullptr &&
      g_api.class_get_name != nullptr && g_api.class_get_namespace != nullptr) {
    for (void* img : images) {
      const size_t cnt = g_api.image_get_class_count(img);
      for (size_t i = 0; i < cnt; ++i) {
        void* k = g_api.image_get_class(img, i);
        if (k == nullptr) continue;
        const char* kn = g_api.class_get_name(k);
        if (kn == nullptr || name != kn) continue;
        const char* kns = g_api.class_get_namespace(k);
        if (!ns.empty()) {
          if (kns == nullptr || ns != kns) continue;
        }
        return k;
      }
    }
  }

  // 3) 最后的兜底：只比单类名（namespace 不一致也接受），并把真实 ns 打出来
  if (g_api.image_get_class != nullptr && g_api.image_get_class_count != nullptr &&
      g_api.class_get_name != nullptr) {
    for (void* img : images) {
      const size_t cnt = g_api.image_get_class_count(img);
      for (size_t i = 0; i < cnt; ++i) {
        void* k = g_api.image_get_class(img, i);
        if (k == nullptr) continue;
        const char* kn = g_api.class_get_name(k);
        if (kn == nullptr || name != kn) continue;
        const char* kns = g_api.class_get_namespace ? g_api.class_get_namespace(k) : "";
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1) < 24) {
          LOGW("[names] 单类名命中：我们请求 ns='%s'，真实 ns='%s' name='%s'", ns.c_str(),
               kns != nullptr ? kns : "", kn);
        }
        return k;
      }
    }
  }
  return nullptr;
}

}  // namespace

void* FindClass(const char* full_name) {
  if (full_name == nullptr || *full_name == 0) return nullptr;
  if (!EnsureThreadAttached()) return nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_class_cache.find(full_name);
    if (it != g_class_cache.end()) return it->second;
  }
  void* k = FindClassUncached(full_name);
  // 只缓存成功结果：早期（镜像还没建好时）的失败缓存会把类永久判死。
  if (k != nullptr) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_class_cache[full_name] = k;
  }
  if (k == nullptr && g_class_miss_logged.fetch_add(1) < 24) {
    LOGW("[names] il2cpp API 未找到类：%s", full_name);
    const char* last_dot = std::strrchr(full_name, '.');
    const char* simple = last_dot ? last_dot + 1 : full_name;
    // 反查：用"包含"而不是精确匹配，把真实 name/ns 打出来（精确匹配可能被泛型后缀干扰）
    if (g_api.image_get_class != nullptr && g_api.image_get_class_count != nullptr &&
        g_api.class_get_name != nullptr) {
      int shown = 0;
      size_t total_classes = 0;
      const std::vector<void*> images = SnapshotImages();
      for (void* img : images) {
        const size_t cnt = g_api.image_get_class_count(img);
        total_classes += cnt;
        for (size_t i = 0; i < cnt && shown < 5; ++i) {
          void* cand = g_api.image_get_class(img, i);
          if (cand == nullptr) continue;
          const char* nm = g_api.class_get_name(cand);
          if (nm == nullptr || std::strstr(nm, simple) == nullptr) continue;
          const char* ns = g_api.class_get_namespace ? g_api.class_get_namespace(cand) : "";
          LOGW("[names]   相近类：ns='%s' name='%s'", ns != nullptr ? ns : "", nm);
          ++shown;
        }
      }
      if (shown == 0) {
        LOGW("[names]   全部镜像共 %zu 个类，没有名字包含 '%s'", total_classes, simple);
      }
    }
  }
  return k;
}

void* FindMethod(const char* full_name, int argc) {
  if (full_name == nullptr || *full_name == 0) return nullptr;
  const char* sep = std::strstr(full_name, "::");
  if (sep == nullptr || sep == full_name || sep[2] == 0) return nullptr;
  std::string cls(full_name, static_cast<size_t>(sep - full_name));
  const char* method = sep + 2;
  std::string ns_part;
  std::string name_part;
  {
    const size_t dot = cls.rfind('.');
    if (dot != std::string::npos) {
      ns_part = cls.substr(0, dot);
      name_part = cls.substr(dot + 1);
    } else {
      name_part = cls;
    }
  }
  if (!EnsureThreadAttached()) return nullptr;
  void* klass = FindClass(cls.c_str());
  if (klass == nullptr) return nullptr;
  if (g_api.class_get_method_from_name != nullptr) {
    void* m = g_api.class_get_method_from_name(klass, method, argc);
    if (m != nullptr) return m;
    if (argc >= 0) {
      // argc 可能是默认参数/可变参数导致不匹配：退化为同名扫描
      m = g_api.class_get_method_from_name(klass, method, -1);
      if (m != nullptr) return m;
    }
  }
  // 同名类可能存在于多个程序集（AOT 引用类型 / 业务程序集真实类型），
  // FindClass 拿到的是第一个命中，可能没有任何方法。这里对每个 image 的同名类再查一遍。
  if (g_api.class_from_name != nullptr) {
    const std::vector<void*> imgs = SnapshotImages();
    for (void* img : imgs) {
      void* k2 = g_api.class_from_name(img, ns_part.c_str(), name_part.c_str());
      if (k2 == nullptr || k2 == klass) continue;
      if (g_api.class_get_method_from_name != nullptr) {
        void* m2 = g_api.class_get_method_from_name(k2, method, argc);
        if (m2 != nullptr) return m2;
      }
      if (g_api.class_get_methods != nullptr && g_api.method_get_name != nullptr) {
        void* iter2 = nullptr;
        while (void* m2 = g_api.class_get_methods(k2, &iter2)) {
          const char* nm2 = g_api.method_get_name(m2);
          if (nm2 == nullptr || std::strcmp(nm2, method) != 0) continue;
          const int pc2 = g_api.method_get_param_count != nullptr
                              ? g_api.method_get_param_count(m2)
                              : -1;
          if (argc < 0 || pc2 == argc) return m2;
        }
      }
    }
  }

  // 兜底：遍历类方法，按名字 + 参数个数匹配。
  // il2cpp_class_get_method_from_name 对部分类/重载会返回 null（实例方法、泛型、重载歧义），
  // 原始实现就是靠这一步命中的；重写时漏掉它导致 InputManager 全部方法解析失败。
  if (g_api.class_get_methods != nullptr && g_api.method_get_name != nullptr) {
    void* iter = nullptr;
    while (void* m = g_api.class_get_methods(klass, &iter)) {
      const char* nm = g_api.method_get_name(m);
      if (nm == nullptr || std::strcmp(nm, method) != 0) continue;
      const int pc = g_api.method_get_param_count != nullptr ? g_api.method_get_param_count(m) : -1;
      if (argc < 0 || pc == argc) return m;
    }
  }
  static std::atomic<int> s_logged{0};
  if (s_logged.fetch_add(1) < 12) {
    LOGW("[names] il2cpp API 未找到方法：%s::%s(argc=%d)", cls.c_str(), method, argc);
    if (g_api.class_get_methods != nullptr && g_api.method_get_name != nullptr) {
      void* iter = nullptr;
      int shown = 0;
      while (void* m = g_api.class_get_methods(klass, &iter)) {
        const char* nm = g_api.method_get_name(m);
        if (nm != nullptr && std::strstr(nm, method) != nullptr && shown < 5) {
          const int pc = g_api.method_get_param_count != nullptr ? g_api.method_get_param_count(m) : -1;
          LOGW("[names]   相近方法：%s argc=%d", nm, pc);
          ++shown;
        }
      }
    }
  }
  return nullptr;
}

bool FindField(const char* full_name, void** field_out, uint32_t* offset_out) {
  if (full_name == nullptr || *full_name == 0) return false;
  if (field_out != nullptr) *field_out = nullptr;
  if (offset_out != nullptr) *offset_out = 0;
  const char* sep = std::strstr(full_name, "::");
  if (sep == nullptr || sep == full_name || sep[2] == 0) return false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_field_cache.find(full_name);
    if (it != g_field_cache.end()) {
      if (field_out != nullptr) *field_out = it->second.first;
      if (offset_out != nullptr) *offset_out = it->second.second;
      return it->second.first != nullptr;
    }
  }
  const std::string cls(full_name, static_cast<size_t>(sep - full_name));
  const char* fld_name = sep + 2;
  if (!EnsureThreadAttached()) return false;
  void* klass = FindClass(cls.c_str());
  void* fld = nullptr;
  uint32_t off = 0;
  if (klass != nullptr && g_api.class_get_field_from_name != nullptr) {
    fld = g_api.class_get_field_from_name(klass, fld_name);
    if (fld != nullptr && g_api.field_get_offset != nullptr) {
      off = static_cast<uint32_t>(g_api.field_get_offset(fld));
    }
  }
  // 只缓存成功结果：null 结果写缓存会让该字段永久判死
  if (fld != nullptr) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_field_cache[full_name] = std::make_pair(fld, off);
  }
  if (field_out != nullptr) *field_out = fld;
  if (offset_out != nullptr) *offset_out = off;
  return fld != nullptr;
}

bool IsExecutablePointer(void* p) {
  if (p == nullptr || reinterpret_cast<uintptr_t>(p) < 0x1000) return false;
  struct Ctx {
    uintptr_t addr;
    bool found;
  } ctx{reinterpret_cast<uintptr_t>(p), false};
  dl_iterate_phdr(
      [](struct dl_phdr_info* info, size_t, void* data) -> int {
        auto* c = static_cast<Ctx*>(data);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          if (ph.p_type != PT_LOAD) continue;
          if ((ph.p_flags & PF_X) == 0) continue;
          const uintptr_t start = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
          const uintptr_t end = start + ph.p_memsz;
          if (c->addr >= start && c->addr < end) {
            c->found = true;
            return 1;
          }
        }
        return 0;
      },
      &ctx);
  return ctx.found;
}

void* MethodInfo(void* fn) { (void)fn; return nullptr; }

int ImageGeneration() { return g_image_generation.load(); }

const char* ProbeJson() {
  static std::string out;
  static std::mutex mu;
  std::lock_guard<std::mutex> lk(mu);
  std::string s = "{\"total\":";
  s += std::to_string(sizeof(g_ents) / sizeof(g_ents[0]));
  s += ",\"resolved\":";
  int resolved = 0;
  for (const ApiEnt& e : g_ents) {
    if (e.slot != nullptr && *e.slot != nullptr) ++resolved;
  }
  s += std::to_string(resolved);
  s += ",\"symbols\":{";
  bool first = true;
  for (const ApiEnt& e : g_ents) {
    if (e.slot == nullptr || *e.slot == nullptr) continue;
    if (!first) s += ',';
    first = false;
    s += '"';
    s += e.sym;
    s += "\":true";
  }
  s += "}}";
  out = s;
  LOGI("[names] api_probe %s", out.c_str());
  return out.c_str();
}

// 供 dlopen/JNI 使用的 C 符号：必须显式 default visibility，
// 否则链接进 so 时会因内部链接变成未定义符号（System.load 直接失败）。
extern "C" __attribute__((visibility("default"))) unsigned long kibo_raw_export(const char* name) {
  if (name == nullptr || *name == 0) return 0;
  std::lock_guard<std::mutex> lk(g_export_mu);
  auto it = g_exports.find(name);
  return it == g_exports.end() ? 0 : static_cast<unsigned long>(it->second);
}

extern "C" __attribute__((visibility("default"))) int kibo_export_count() {
  std::lock_guard<std::mutex> lk(g_export_mu);
  return static_cast<int>(g_exports.size());
}

}  // namespace api
}  // namespace kibo
