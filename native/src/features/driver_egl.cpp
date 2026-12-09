// 每帧驱动：hook eglSwapBuffers（对应 PC 端 Kibo 的 D3D Present hook）。
//
// 为什么不用 Time.get_deltaTime：那是 libil2cpp 里的托管方法，游戏可能只在每帧取一次就缓存，
// getter 调用次数极少；而且 patch libil2cpp 代码段会撞 ACE 的 ScanOpcode。
// eglSwapBuffers 在 libEGL.so，每帧必调一次，按 PC 端"Present 回调里跑 FrameTick"的思路最贴近原实现。
#include "features/driver_egl.hpp"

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

using EglSwapBuffersFn = unsigned int (*)(void* dpy, void* surface);

EglSwapBuffersFn g_original = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_busy{false};
std::atomic<uint64_t> g_frames{0};

unsigned int SwapDetour(void* dpy, void* surface) {
  const unsigned int rc = g_original ? g_original(dpy, surface) : 1u;
  // 只在渲染线程、且不在 tick 内部时跑功能帧逻辑
  bool expected = false;
  if (g_busy.compare_exchange_strong(expected, true)) {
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
      LOGI("[Kibo] 帧驱动心跳(%s)：累计 %llu 帧，最近 5s %llu 帧", "egl",
           (unsigned long long)n, (unsigned long long)(n - last_n));
      last_n = n; s_ms.store(ms);
    }
  }
    g_busy.store(false, std::memory_order_release);
  }
  return rc;
}

}  // namespace

bool Install() {
  if (g_installed.load()) return true;
  void* handle = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
  if (handle == nullptr) handle = dlopen("libEGL.so", RTLD_NOW);
  if (handle == nullptr) {
    LOGW("[Kibo] 驱动：拿不到 libEGL.so 句柄");
    return false;
  }
  void* fn = dlsym(handle, "eglSwapBuffers");
  if (fn == nullptr) {
    LOGW("[Kibo] 驱动：找不到 eglSwapBuffers");
    return false;
  }
  kibo::MH_Initialize();
  void* original = nullptr;
  if (kibo::MH_CreateHook(fn, reinterpret_cast<void*>(&SwapDetour), &original) != kibo::MH_OK) {
    LOGW("[Kibo] 驱动：hook eglSwapBuffers 失败");
    return false;
  }
  g_original = reinterpret_cast<EglSwapBuffersFn>(original);
  if (kibo::MH_EnableHook(fn) != kibo::MH_OK) {
    LOGW("[Kibo] 驱动：启用 eglSwapBuffers hook 失败");
    return false;
  }
  g_installed.store(true);
  LOGI("[Kibo] 每帧驱动已接入 eglSwapBuffers（对应 PC 端 Present hook）");
  return true;
}

bool Installed() { return g_installed.load(); }
uint64_t Frames() { return g_frames.load(std::memory_order_relaxed); }

}  // namespace driver
}  // namespace kibo
