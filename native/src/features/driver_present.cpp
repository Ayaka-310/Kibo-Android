// Vulkan Present 拦截（等价于 PC 端 hook D3D Present）
//
// 关键点：Vulkan 游戏不直接调用导出的 vkQueuePresentKHR，而是启动时用
// vkGetDeviceProcAddr("vkQueuePresentKHR") 拿到驱动真实函数指针，之后每帧调用它。
// 所以做法是：hook libvulkan 的 vkGetDeviceProcAddr，返回我们自己的包装函数；
// 包装函数里先调真 present，再跑 FrameTick（= PC 在 Present 回调里跑 Application::FrameTick）。
// 全程只 patch 系统库 libvulkan.so 的导出函数，不动游戏代码。
#include "features/driver_present.hpp"

#include <dlfcn.h>
#include <cstring>

#include <atomic>
#include <cstdint>

#include "features/battle/common.hpp"
#include "features/movement/common.hpp"
#include "features/story/story_features.hpp"
#include "features/world/world_features.hpp"
#include "kibo/features.hpp"
#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
namespace driver {
namespace {

using GetDeviceProcAddrFn = void* (*)(void* device, const char* name);
using GetInstanceProcAddrFn = void* (*)(void* instance, const char* name);
using PresentFn = int (*)(void* queue, const void* present_info);

GetDeviceProcAddrFn g_original_gdpa = nullptr;
GetInstanceProcAddrFn g_original_gipa = nullptr;
PresentFn g_real_present = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_present_wrapped{false};
std::atomic<bool> g_busy{false};
std::atomic<uint64_t> g_frames{0};

void RunFrameTicks();

int PresentWrapper(void* queue, const void* info) {
  const int rc = g_real_present ? g_real_present(queue, info) : 0;
  // 最外层异常兜底：任何漏网的托管异常都不能让渲染线程 abort
  try {
    RunFrameTicks();
  } catch (...) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo] 帧回调异常已捕获（功能降级，不崩）");
  }
  return rc;
}

void* WrapIfPresent(const char* name, void* fn) {
  if (fn != nullptr && name != nullptr && std::strcmp(name, "vkQueuePresentKHR") == 0) {
    g_real_present = reinterpret_cast<PresentFn>(fn);
    if (!g_present_wrapped.exchange(true)) {
      LOGI("[Kibo] 拦截到 vkQueuePresentKHR 查询 -> 返回包装函数（来源=%s）", name);
    }
    return reinterpret_cast<void*>(&PresentWrapper);
  }
  return fn;
}

void* GipaDetour(void* instance, const char* name) {
  void* fn = g_original_gipa ? g_original_gipa(instance, name) : nullptr;
  if (fn != nullptr && name != nullptr) {
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1) < 5) {
      LOGI("[Kibo] vkGetInstanceProcAddr 调用：%s", name);
    }
  }
  return WrapIfPresent(name, fn);
}

void* GdpaDetour(void* device, const char* name) {
  void* fn = g_original_gdpa ? g_original_gdpa(device, name) : nullptr;
  return WrapIfPresent(name, fn);
}

void RunFrameTicks() {
  kibo::features::MarkFrameThread();
  bool expected = false;
  if (!g_busy.compare_exchange_strong(expected, true)) return;
  static unsigned tick = 0;
  ++tick;
  const uint64_t n = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  kibo::features::movement::TickFrame(0.016f);
  kibo::world::TickGameThread();
  kibo::story::TickGameThread();
  kibo::battle::TickInvincible(tick);
  kibo::battle::TickProps(tick);
  kibo::battle::TickMonster(tick);
  if ((n % 300) == 1) {
    kibo::features::RebuildAvailableCache();
  }
  if (n % 300 == 1) {
    LOGI("[Kibo] 帧驱动心跳：累计 %llu 帧（Present 包装）",
         static_cast<unsigned long long>(n));
  }
  // 业务程序集（HybridCLR DHE）加载完成后的注册检查：放在游戏自己的线程里，
  // 避免我们的后台线程与元数据加载并发（22:16 SIGSEGV）。
  {
    static std::atomic<bool> s_registered{false};
    if (!s_registered.load(std::memory_order_acquire) && (n % 120) == 1 &&
        kibo::api::Ready() &&
        kibo::api::FindClass("Lens.Gameplay.Modules.BigWorld.EntityManager") != nullptr) {
      if (!s_registered.exchange(true)) {
        kibo::features::InitAll();
        kibo::features::Refresh();
        const std::string avail = kibo::features::AvailableJson();
        int cnt = 0;
        for (char c : avail) {
          if (c == '"') ++cnt;
        }
        LOGI("[Kibo] 业务程序集就绪（游戏线程），功能注册完成：已接入 %d 项", cnt / 2);
        kibo::features::LogAvailabilitySummary();
      }
    }
  }
  g_busy.store(false, std::memory_order_release);
}

}  // namespace

bool InstallPresentIntercept() {
  if (g_installed.load()) return true;
  void* handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD);
  if (handle == nullptr) handle = dlopen("libvulkan.so", RTLD_NOW);
  if (handle == nullptr) {
    LOGW("[Kibo] present 拦截：拿不到 libvulkan.so");
    return false;
  }
  void* fn = dlsym(handle, "vkGetDeviceProcAddr");
  if (fn == nullptr) {
    LOGW("[Kibo] present 拦截：找不到 vkGetDeviceProcAddr");
    return false;
  }
  kibo::MH_Initialize();
  void* original = nullptr;
  if (kibo::MH_CreateHook(fn, reinterpret_cast<void*>(&GdpaDetour), &original) != kibo::MH_OK ||
      original == nullptr) {
    LOGW("[Kibo] present 拦截：hook vkGetDeviceProcAddr 失败");
    return false;
  }
  g_original_gdpa = reinterpret_cast<GetDeviceProcAddrFn>(original);
  if (kibo::MH_EnableHook(fn) != kibo::MH_OK) {
    LOGW("[Kibo] present 拦截：启用 hook 失败");
    return false;
  }
  // Unity 通常用 vkGetInstanceProcAddr 拿设备函数（合法），所以两个入口都要挂
  void* gipa = dlsym(handle, "vkGetInstanceProcAddr");
  if (gipa != nullptr) {
    void* original2 = nullptr;
    // 先保存原函数指针再启用 hook：反过来会有窗口期，游戏线程调到包装函数时
    // g_original_gipa 还是 nullptr（审计报告 #8）。
    if (kibo::MH_CreateHook(gipa, reinterpret_cast<void*>(&GipaDetour), &original2) == kibo::MH_OK &&
        original2 != nullptr) {
      g_original_gipa = reinterpret_cast<GetInstanceProcAddrFn>(original2);
      if (kibo::MH_EnableHook(gipa) != kibo::MH_OK) {
        LOGW("[Kibo] 启用 vkGetInstanceProcAddr hook 失败（只挂 vkGetDeviceProcAddr）");
      } else {
        LOGI("[Kibo] vkGetInstanceProcAddr 也已 hook");
      }
    } else {
      LOGW("[Kibo] hook vkGetInstanceProcAddr 失败（只挂 vkGetDeviceProcAddr）");
    }
  }
  g_installed.store(true);
  LOGI("[Kibo] present 拦截已安装（vkGetDeviceProcAddr + vkGetInstanceProcAddr hooked）");
  return true;
}

bool PresentWrapped() { return g_present_wrapped.load(); }
uint64_t PresentFrames() { return g_frames.load(std::memory_order_relaxed); }

}  // namespace driver
}  // namespace kibo