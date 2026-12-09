#include "kibo/aceshield.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "log.hpp"

namespace kibo {
namespace aceshield {
namespace {

// 当前版本 libtersafe2.so 里指向 libc 的槽（readelf -r 得到；运行时先校验槽内指针是否落在 libc 再替换）
struct SlotHint {
  uintptr_t off;
  const char* name;
};
// 0x527768 ABS64(kill) / 0x52d360 GLOB_DAT(kill) / 0x52dd18 JUMP_SLOT(kill)
// 0x52e030 JUMP_SLOT(_exit) / 0x52e160 JUMP_SLOT(abort)
constexpr SlotHint kSlots[] = {
    {0x527768, "kill"},
    {0x52d360, "kill"},
    {0x52dd18, "kill"},
    {0x52e030, "_exit"},
    {0x52e160, "abort"},
};

std::atomic<int> g_kill_hits{0};
std::atomic<int> g_patched{0};
std::atomic<bool> g_watch_started{false};
std::mutex g_mu;

// 原函数指针（用于非自毁场景透传）
int (*g_orig_kill)(int, int) = nullptr;
void (*g_orig_exit)(int) = nullptr;
void (*g_orig_abort)() = nullptr;
uintptr_t g_base = 0;

std::string ModuleBase(const char* needle) {
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (f == nullptr) return std::string();
  char line[512];
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    if (std::strstr(line, needle) == nullptr) continue;
    unsigned long long start = 0, off = 0;
    if (std::sscanf(line, "%llx-%*llx %*s %llx", &start, &off) != 2) continue;
    if (off != 0) continue;
    char path[256] = {0};
    const char* slash = std::strrchr(line, '/');
    if (slash) std::snprintf(path, sizeof(path), "%s", slash);
    std::fclose(f);
    return std::string(path);
  }
  std::fclose(f);
  return std::string();
}

bool PageWritable(void* addr) {
  uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(0xfff);
  return mprotect(reinterpret_cast<void*>(page), 0x1000, PROT_READ | PROT_WRITE) == 0;
}

int KillStub(int pid, int sig) {
  if (pid == getpid() && sig == 9) {
    const int n = ++g_kill_hits;
    LOGW("[aceshield] 拦截自毁 kill(getpid,SIGKILL) 第 %d 次（检测命中但不再退出）", n);
    return 0;
  }
  if (g_orig_kill != nullptr) return g_orig_kill(pid, sig);
  return 0;
}

void ExitStub(int code) {
  LOGW("[aceshield] 拦截 _exit(%d)", code);
}

void AbortStub() { LOGW("[aceshield] 拦截 abort()"); }

}  // namespace

int PatchDestroyPath() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_base == 0) {
    const std::string path = ModuleBase("libtersafe2");
    if (path.empty()) return 0;
    // 从同一条 maps 行取基址
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (f == nullptr) return 0;
    char line[512];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
      if (std::strstr(line, "libtersafe2") == nullptr) continue;
      unsigned long long start = 0, off = 0;
      if (std::sscanf(line, "%llx-%*llx %*s %llx", &start, &off) != 2) continue;
      if (off != 0) continue;
      g_base = static_cast<uintptr_t>(start);
      break;
    }
    std::fclose(f);
    if (g_base == 0) return 0;
  }

  int patched = 0;
  for (const SlotHint& s : kSlots) {
    void* slot = reinterpret_cast<void*>(g_base + s.off);
    if (!PageWritable(slot)) continue;
    void** p = reinterpret_cast<void**>(slot);
    if (*p == nullptr) continue;
    // 只改"确实指向 libc 导出的同名函数"的槽：不同服务器/版本的 libtersafe2 布局不同，
    // 盲写会破坏别处的数据（严重时直接崩）。
    Dl_info info{};
    if (dladdr(*p, &info) == 0 || info.dli_sname == nullptr ||
        std::strcmp(info.dli_sname, s.name) != 0) {
      continue;
    }
    if (std::strcmp(s.name, "kill") == 0) {
      if (g_orig_kill == nullptr) g_orig_kill = reinterpret_cast<int (*)(int, int)>(*p);
      *p = reinterpret_cast<void*>(&KillStub);
    } else if (std::strcmp(s.name, "_exit") == 0) {
      if (g_orig_exit == nullptr) g_orig_exit = reinterpret_cast<void (*)(int)>(*p);
      *p = reinterpret_cast<void*>(&ExitStub);
    } else if (std::strcmp(s.name, "abort") == 0) {
      if (g_orig_abort == nullptr) g_orig_abort = reinterpret_cast<void (*)()>(*p);
      *p = reinterpret_cast<void*>(&AbortStub);
    }
    ++patched;
  }
  if (patched > 0) {
    g_patched.store(patched);
    LOGI("[aceshield] 已替换 %d 个自毁 GOT 槽（base=0x%lx，只改数据段）", patched,
         static_cast<unsigned long>(g_base));
  }
  return patched;
}

void StartWatchdog() {
  bool expected = false;
  if (!g_watch_started.compare_exchange_strong(expected, true)) return;
  std::thread([] {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      if (g_base == 0) {
        PatchDestroyPath();
        continue;
      }
      // GOT 被 ACE 刷新回原函数时重新补：只在指针不是我们的桩时改
      for (const SlotHint& s : kSlots) {
        void** p = reinterpret_cast<void**>(g_base + s.off);
        void* want = nullptr;
        if (std::strcmp(s.name, "kill") == 0) want = reinterpret_cast<void*>(&KillStub);
        else if (std::strcmp(s.name, "_exit") == 0) want = reinterpret_cast<void*>(&ExitStub);
        else if (std::strcmp(s.name, "abort") == 0) want = reinterpret_cast<void*>(&AbortStub);
        if (want != nullptr && *p != want) {
          if (PageWritable(p)) *p = want;
        }
      }
    }
  }).detach();
}

const char* Status() {
  static std::string s;
  std::lock_guard<std::mutex> lk(g_mu);
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "{\"base\":\"0x%lx\",\"patched\":%d,\"killHits\":%d}", 
                static_cast<unsigned long>(g_base), g_patched.load(), g_kill_hits.load());
  s = buf;
  return s.c_str();
}

}  // namespace aceshield
}  // namespace kibo
