// MinHook 风格 API 的 arm64 inline hook 后端：ShadowHook 2.0.1（静态编译进 libkibo.so）。
//
// 后端说明：
//  ・上游 ShadowHook（github.com/bytedance/android-inline-hook，v2.0.1，commit 5a37217）
//    已 vendor 在 native/third_party/shadowhook，由 native/CMakeLists.txt 编成静态库。
//    它负责指令重定位、trampoline、island 跳板与线程安全，支持函数中间地址。
//  ・本文件只做 MinHook 语义封装：MH_CreateHook 立刻让 ShadowHook 装上跳板并把
//    trampoline 作为 *original 返回；Enable/Disable 通过 gate 蹦床（hooktest/thunk.hpp）
//    的标志位切换，不改写目标代码，所以 Disable 之后 *original 仍然可调用。
//  ・所有 hook 登记在 map 中；MH_EnableHook/DisableHook/RemoveHook 传 MH_ALL_HOOKS
//    即批量操作。
//
// 已知限制：
//  ・CreateHook 内部「ShadowHook 已改写 target、gate 里 trampoline 字面量刚写入」之间
//    有一个极短窗口，期间并发调用 target 会落到安全空桩（返回到调用者，不崩）。
//    建议在功能初始化阶段建 hook。
//  ・ShadowHook 会 hook linker 的 dlopen/dlsym 等入口做监控；对带反作弊的目标进程
//    属于可检测行为，进游戏前需单独评估（M1 不注册任何游戏 hook）。
#include "kibo/minhook.hpp"

#include <sys/mman.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>

#include "hooktest/hooktest.hpp"
#include "hooktest/thunk.hpp"
#include "log.hpp"
#include "shadowhook.h"

namespace kibo {
namespace {

struct HookEntry {
  void* target = nullptr;
  void* detour = nullptr;
  void* handle = nullptr;  // ShadowHook 返回的 hook 句柄（unhook 用）
  void* orig = nullptr;    // ShadowHook trampoline，即 *original
  uint8_t* page = nullptr;
  bool enabled = false;
};

std::mutex g_mu;
std::map<void*, HookEntry> g_hooks;
bool g_inited = false;
bool g_sh_inited = false;

// CreateHook 安装期间 target 可能被其它线程调用：此时 gate 还没拿到 trampoline，
// 先跳到这个空桩（直接返回到原调用者，不崩），安装完立刻换成真 trampoline。
void HookPendingNoop() {}

// 排查用：KIBO_HOOK_DEBUG=1 时让 ShadowHook 打开 INFO 日志（默认关闭，避免刷 logcat）。
bool HookDebuggable() {
  const char* env = getenv("KIBO_HOOK_DEBUG");
  return env && env[0] && env[0] != '0';
}

uint8_t* AllocThunkPage() {
  void* p = mmap(nullptr, detail::kThunkPageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  return static_cast<uint8_t*>(p);
}

void FreeThunkPage(uint8_t* page) {
  if (page) munmap(page, detail::kThunkPageSize);
}

MH_STATUS FromShErrno(int e) {
  switch (e) {
    case SHADOWHOOK_ERRNO_OK:
      return MH_OK;
    case SHADOWHOOK_ERRNO_OOM:
      return MH_ERROR_MEMORY_ALLOC;
    case SHADOWHOOK_ERRNO_MPROT:
      return MH_ERROR_MEMORY_PROTECT;
    case SHADOWHOOK_ERRNO_INVALID_ARG:
      return MH_ERROR_NOT_EXECUTABLE;
    case SHADOWHOOK_ERRNO_HOOK_DUP:
    case SHADOWHOOK_ERRNO_HOOK_UNIQUE_DUP:
      return MH_ERROR_ALREADY_CREATED;
    case SHADOWHOOK_ERRNO_UNHOOK_NOTFOUND:
      return MH_ERROR_NOT_CREATED;
    case SHADOWHOOK_ERRNO_NOT_SUPPORT:
    case SHADOWHOOK_ERRNO_ELF_ARCH_MISMATCH:
    case SHADOWHOOK_ERRNO_LINKER_ARCH_MISMATCH:
      return MH_ERROR_UNSUPPORTED_FUNCTION;
    default:
      return MH_ERROR_UNKNOWN;
  }
}

// 摘掉一个 hook 的目标跳板（调用方已持锁）。成功返回 true，失败时保留 entry 与
// gate 内存，避免 target 仍指向已释放的蹦床；调用方负责 erase/释放。
bool UninstallLocked(HookEntry& e) {
  detail::ThunkSetEnabled(e.page, false);
  const int r = shadowhook_unhook(e.handle);
  if (r != SHADOWHOOK_ERRNO_OK) {
    LOGW("hook: unhook %p failed: %s (%d)", e.target, shadowhook_to_errmsg(r), r);
    return false;
  }
  return true;
}

}  // namespace

const char* HookBackendName() { return shadowhook_get_version(); }

MH_STATUS MH_Initialize() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_inited) return MH_ERROR_ALREADY_INITIALIZED;
  if (!g_sh_inited) {
    const bool debuggable = HookDebuggable();
    const int r = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, debuggable);
    if (r != 0) {
      const int e = shadowhook_get_init_errno();
      LOGE("hook: shadowhook_init failed: %s (%d)", shadowhook_to_errmsg(e), e);
      return MH_ERROR_UNKNOWN;
    }
    g_sh_inited = true;
  }
  g_inited = true;
  LOGI("hook: %s ready (mode=unique, debuggable=%d)", HookBackendName(), HookDebuggable() ? 1 : 0);
  return MH_OK;
}

MH_STATUS MH_Uninitialize() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) return MH_ERROR_NOT_INITIALIZED;
  for (auto it = g_hooks.begin(); it != g_hooks.end();) {
    // 卸载失败只泄露 gate 页（进程即将退出，悬空跳转更危险）
    if (UninstallLocked(it->second)) FreeThunkPage(it->second.page);
    it = g_hooks.erase(it);
  }
  g_inited = false;
  return MH_OK;
}

MH_STATUS MH_CreateHook(void* target, void* detour, void** original) {
  if (!target || !detour || target == MH_ALL_HOOKS) return MH_ERROR_NOT_EXECUTABLE;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) return MH_ERROR_NOT_INITIALIZED;
  if (g_hooks.count(target)) return MH_ERROR_ALREADY_CREATED;

  uint8_t* page = AllocThunkPage();
  if (!page) {
    LOGE("hook: mmap gate page failed");
    return MH_ERROR_MEMORY_ALLOC;
  }
  detail::ThunkBuild(page, detour, reinterpret_cast<void*>(&HookPendingNoop));

  // shadowhook_hook_func_addr 返回 hook 句柄（unhook 用），*orig 回填 trampoline。
  void* hook_handle = nullptr;
  void* orig = nullptr;
  hook_handle = shadowhook_hook_func_addr(target, page, &orig);
  if (!hook_handle || !orig) {
    const int e = shadowhook_get_errno();
    LOGE("hook: ShadowHook install %p failed: %s (%d)", target, shadowhook_to_errmsg(e), e);
    FreeThunkPage(page);
    return FromShErrno(e);
  }
  detail::ThunkSetOrig(page, orig);

  HookEntry e;
  e.target = target;
  e.detour = detour;
  e.handle = hook_handle;
  e.orig = orig;
  e.page = page;
  e.enabled = false;
  g_hooks[target] = e;
  if (original) *original = orig;
  LOGI("hook: + %p -> detour %p, orig %p", target, detour, orig);
  return MH_OK;
}

MH_STATUS MH_EnableHook(void* target) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) return MH_ERROR_NOT_INITIALIZED;
  if (target == MH_ALL_HOOKS) {
    int n = 0;
    for (auto& kv : g_hooks) {
      if (kv.second.enabled) continue;
      detail::ThunkSetEnabled(kv.second.page, true);
      kv.second.enabled = true;
      ++n;
    }
    LOGI("hook: enable all (%d)", n);
    return MH_OK;
  }
  auto it = g_hooks.find(target);
  if (it == g_hooks.end()) return MH_ERROR_NOT_CREATED;
  if (it->second.enabled) return MH_ERROR_ENABLED;
  detail::ThunkSetEnabled(it->second.page, true);
  it->second.enabled = true;
  return MH_OK;
}

MH_STATUS MH_DisableHook(void* target) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) return MH_ERROR_NOT_INITIALIZED;
  if (target == MH_ALL_HOOKS) {
    for (auto& kv : g_hooks) {
      if (!kv.second.enabled) continue;
      detail::ThunkSetEnabled(kv.second.page, false);
      kv.second.enabled = false;
    }
    return MH_OK;
  }
  auto it = g_hooks.find(target);
  if (it == g_hooks.end()) return MH_ERROR_NOT_CREATED;
  if (!it->second.enabled) return MH_ERROR_DISABLED;
  detail::ThunkSetEnabled(it->second.page, false);
  it->second.enabled = false;
  return MH_OK;
}

MH_STATUS MH_RemoveHook(void* target) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) return MH_ERROR_NOT_INITIALIZED;
  if (target == MH_ALL_HOOKS) {
    int failed = 0;
    for (auto it = g_hooks.begin(); it != g_hooks.end();) {
      if (UninstallLocked(it->second)) {
        FreeThunkPage(it->second.page);
        it = g_hooks.erase(it);
      } else {
        ++failed;
        ++it;
      }
    }
    LOGI("hook: remove all (left=%zu, failed=%d)", g_hooks.size(), failed);
    return failed ? MH_ERROR_UNKNOWN : MH_OK;
  }
  auto it = g_hooks.find(target);
  if (it == g_hooks.end()) return MH_ERROR_NOT_CREATED;
  if (!UninstallLocked(it->second)) return MH_ERROR_UNKNOWN;
  FreeThunkPage(it->second.page);
  g_hooks.erase(it);
  return MH_OK;
}

const char* MH_StatusToString(MH_STATUS status) {
  switch (status) {
    case MH_OK: return "MH_OK";
    case MH_ERROR_ALREADY_INITIALIZED: return "MH_ERROR_ALREADY_INITIALIZED";
    case MH_ERROR_NOT_INITIALIZED: return "MH_ERROR_NOT_INITIALIZED";
    case MH_ERROR_ALREADY_CREATED: return "MH_ERROR_ALREADY_CREATED";
    case MH_ERROR_NOT_CREATED: return "MH_ERROR_NOT_CREATED";
    case MH_ERROR_ENABLED: return "MH_ERROR_ENABLED";
    case MH_ERROR_DISABLED: return "MH_ERROR_DISABLED";
    case MH_ERROR_NOT_EXECUTABLE: return "MH_ERROR_NOT_EXECUTABLE";
    case MH_ERROR_UNSUPPORTED_FUNCTION: return "MH_ERROR_UNSUPPORTED_FUNCTION";
    case MH_ERROR_MEMORY_ALLOC: return "MH_ERROR_MEMORY_ALLOC";
    case MH_ERROR_MEMORY_PROTECT: return "MH_ERROR_MEMORY_PROTECT";
    default: return "MH_ERROR_UNKNOWN";
  }
}

int MH_HookCount() {
  std::lock_guard<std::mutex> lk(g_mu);
  return static_cast<int>(g_hooks.size());
}

// 自检：跑一次 hooktest 完整自检（本地函数入口 / 函数中间地址 / libc 真实函数 /
// 批量卸载），IPC {"cmd":"hooktest"} 走这里，详细 JSON 报告见 LastReport() 与 logcat。
MH_STATUS MH_SelfTest() {
  if (!g_inited) {
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return st;
  }
  return hooktest::Run() ? MH_OK : MH_ERROR_UNKNOWN;
}

}  // namespace kibo
