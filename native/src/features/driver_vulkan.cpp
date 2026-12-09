// 每帧驱动（Vulkan 版）：hook vkQueuePresentKHR。
//
// 为什么还要这个：Unity 在 Android 上可能用 Vulkan 后端，此时根本不调用 eglSwapBuffers，
// 只看 egl 驱动的话每帧 Tick 永远不跑（表现：hook 都装上、但所有"需要每帧"的功能无效）。
// vkQueuePresentKHR 每帧必调一次，等价于 PC 端的 Present hook。
#include "features/driver_vulkan.hpp"

#include <dlfcn.h>

#include <atomic>
#include <cstdint>

#include "features/battle/common.hpp"
#include "features/movement/common.hpp"
#include "features/world/world_features.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
namespace driver {
namespace {

using PresentFn = int (*)(void* queue, const void* present_info);
PresentFn g_original = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_busy{false};
std::atomic<uint64_t> g_frames{0};

void RunFrameTicks() {
  bool expected = false;
  if (!g_busy.compare_exchange_strong(expected, true)) return;
  static unsigned tick = 0;
  ++tick;
  g_frames.fetch_add(1, std::memory_order_relaxed);
  kibo::features::movement::TickFrame(0.016f);
  kibo::world::TickGameThread();
  kibo::battle::TickInvincible(tick);
  kibo::battle::TickProps(tick);
  kibo::battle::TickMonster(tick);
  {
    static uint64_t last_ms = 0, last_n = 0;
    const uint64_t now = static_cast<uint64_t>(clock_gettime(CLOCK_MONOTONIC, nullptr), 0);
    static std::atomic<uint64_t> s_ms{0};
    const uint64_t ms = []{ struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000; }();
    const uint64_t prev = s_ms.exchange(ms);
    if (ms - prev >= 5000) {
      const uint64_t n = g_frames.load(std::memory_order_relaxed);
      LOGI("[Kibo] 帧驱动心跳(%s)：累计 %llu 帧，最近 5s %llu 帧", "vulkan",
           (unsigned long long)n, (unsigned long long)(n - last_n));
      last_n = n; s_ms.store(ms);
    }
  }
  g_busy.store(false, std::memory_order_release);
}

int PresentDetour(void* queue, const void* info) {
  const int rc = g_original ? g_original(queue, info) : 0;
  RunFrameTicks();
  return rc;
}

}  // namespace

bool InstallVulkan() {
  if (g_installed.load()) return true;
  void* handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD);
  if (handle == nullptr) handle = dlopen("libvulkan.so", RTLD_NOW);
  if (handle == nullptr) {
    LOGW("[Kibo] 驱动(Vulkan)：拿不到 libvulkan.so 句柄");
    return false;
  }
  void* fn = dlsym(handle, "vkQueuePresentKHR");
  if (fn == nullptr) {
    LOGW("[Kibo] 驱动(Vulkan)：找不到 vkQueuePresentKHR");
    return false;
  }
  kibo::MH_Initialize();
  void* original = nullptr;
  if (kibo::MH_CreateHook(fn, reinterpret_cast<void*>(&PresentDetour), &original) != kibo::MH_OK) {
    LOGW("[Kibo] 驱动(Vulkan)：hook vkQueuePresentKHR 失败");
    return false;
  }
  g_original = reinterpret_cast<PresentFn>(original);
  if (kibo::MH_EnableHook(fn) != kibo::MH_OK) {
    LOGW("[Kibo] 驱动(Vulkan)：启用 hook 失败");
    return false;
  }
  g_installed.store(true);
  LOGI("[Kibo] 每帧驱动已接入 vkQueuePresentKHR（Vulkan Present hook）");
  return true;
}

bool VulkanInstalled() { return g_installed.load(); }
uint64_t VulkanFrames() { return g_frames.load(std::memory_order_relaxed); }

}  // namespace driver
}  // namespace kibo