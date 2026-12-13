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
#include <chrono>
#include <cstdint>

#include "features/battle/common.hpp"
#include "features/movement/common.hpp"
#include "features/story/story_features.hpp"
#include "features/world/world_features.hpp"
#include "kibo/features.hpp"
#include "kibo/lua.hpp"
#include "hook/method_hook.hpp"
#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "kibo/vulkan_esp.hpp"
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
  kibo::vesp::OnPresent(queue, info);  // 在真 present 之前画 ESP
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
  if (fn == nullptr || name == nullptr) return fn;
  // vkCreateInstance / vkCreateDevice 走 vkGetInstanceProcAddr，得在这里拦
  if (std::strcmp(name, "vkCreateInstance") == 0) return kibo::vesp::WrapCreateInstance(fn);
  if (std::strcmp(name, "vkCreateDevice") == 0) return kibo::vesp::WrapCreateDevice(fn);
  // vkCreateSwapchainKHR：包一层抓格式
  if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) {
    return kibo::vesp::WrapSwapchain(fn);
  }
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
  kibo::vesp::OnCreateInstance(instance);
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
  kibo::vesp::OnGdpa(device);
  void* fn = g_original_gdpa ? g_original_gdpa(device, name) : nullptr;
  return WrapIfPresent(name, fn);
}

void TryInstallMainThreadTick();
void MaybeCheckMainThreadStall();

void RunGameThreadTicksImpl() {
  static bool busy = false;
  if (busy) return;
  busy = true;
  static unsigned tick_counter = 0;
  ++tick_counter;
  const unsigned tick = tick_counter;
  const uint64_t n = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  auto guard = [](const char* name, auto&& fn) {
    try {
      fn();
    } catch (...) {
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 20) LOGW("[Kibo] 功能崩溃：功能=%s，异常已捕获，已跳过", name);
    }
  };
  guard("movement", [] { kibo::features::movement::TickFrame(0.016f); });
  guard("world", [] { kibo::world::TickGameThread(); });
  guard("esp-collect", [] { kibo::vesp::TickCollect(); });
  guard("story", [] { kibo::story::TickGameThread(); });
  guard("battle-invincible",
        [tick] { kibo::battle::TickInvincible(static_cast<unsigned>(tick)); });
  guard("battle-props", [tick] { kibo::battle::TickProps(static_cast<unsigned>(tick)); });
  guard("battle-monster", [tick] { kibo::battle::TickMonster(static_cast<unsigned>(tick)); });
  if ((n % 300) == 1) kibo::features::RebuildAvailableCache();
  if (n % 300 == 1) {
    LOGI("[Kibo] 功能帧心跳（主线程）：累计 %llu 帧", static_cast<unsigned long long>(n));
  }
  busy = false;
}

void RunFrameTicks() {
  kibo::features::MarkFrameThread();
  bool expected = false;
  if (!g_busy.compare_exchange_strong(expected, true)) return;
  static unsigned tick_counter = 0;
  ++tick_counter;
  const unsigned tick = tick_counter;
  const uint64_t n = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  kibo::lua::TickDirect();  // 只负责准备通道/装 LuaManager.Tick hook（Lua 在主线程执行）
  if ((n % 120) == 1) MaybeCheckMainThreadStall();

  // 功能 Tick 已挪到游戏主线程（见 RunGameThreadTicks）：渲染线程只做 Present 相关。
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

// ---------------------------------------------------------------- 主线程功能驱动
// LuaManager.Tick 实测并未每帧被调用（心跳 0），改用每帧必调的 Time.get_deltaTime。
// detour 里限流到 ~每帧一次再跑功能 Tick。
kibo::hook::MethodHook g_dt_hook;
std::atomic<bool> g_dt_installing{false};
std::atomic<bool> g_dt_installed{false};
std::atomic<uint64_t> g_dt_last_ms{0};
std::atomic<uint64_t> g_dt_hits{0};

kibo::hook::MethodHook g_fc_hook;
std::atomic<bool> g_fc_installed{false};
std::atomic<uint64_t> g_main_last_hit_ms{0};
std::atomic<int> g_main_entry{0};  // 1=deltaTime 2=frameCount
std::atomic<uint64_t> g_main_frames{0};

int FrameCountDetour(const void* mi) {
  static int (*original)(const void*) = nullptr;
  original = reinterpret_cast<int (*)(const void*)>(g_fc_hook.Original());
  const int frame = original != nullptr ? original(mi) : 0;
  static int last = -1;
  if (frame != last) {
    last = frame;
    g_main_last_hit_ms.store(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()),
        std::memory_order_relaxed);
    g_main_frames.fetch_add(1, std::memory_order_relaxed);
    RunGameThreadTicksImpl();
  }
  return frame;
}

bool InstallFrameCountHook() {
  if (g_fc_installed.load()) return true;
  void* fn = kibo::game::Method("UnityEngine.Time::get_frameCount", 0);
  if (fn == nullptr) {
    LOGW("[Kibo] 主线程入口切换失败：Time.get_frameCount 解析不到");
    return false;
  }
  std::string err;
  void* original = nullptr;
  if (!g_fc_hook.Install(kibo::hook::DefaultApi(), fn,
                         reinterpret_cast<void*>(&FrameCountDetour), &original, err)) {
    LOGW("[Kibo] 主线程入口切换失败：hook 失败：%s", err.c_str());
    return false;
  }
  g_fc_installed.store(true);
  g_main_entry.store(2);
  LOGI("[Kibo] 主线程功能驱动已切换：Time.get_frameCount hook");
  return true;
}

float DeltaTimeDetour(const void* mi) {
  static float (*original)(const void*) = nullptr;
  original = reinterpret_cast<float (*)(const void*)>(g_dt_hook.Original());
  const float value = original != nullptr ? original(mi) : 0.016f;
  // 限流：8ms 内只跑一次功能 Tick（get_deltaTime 一帧可能被调多次）
  const uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  if (now - g_dt_last_ms.load(std::memory_order_relaxed) >= 8) {
    g_dt_last_ms.store(now, std::memory_order_relaxed);
    g_dt_hits.fetch_add(1, std::memory_order_relaxed);
    g_main_last_hit_ms.store(now, std::memory_order_relaxed);
    g_main_frames.fetch_add(1, std::memory_order_relaxed);
    if (g_main_entry.load() == 0) g_main_entry.store(1);
    if (kibo::features::OnFrameThread() || true) {
      RunGameThreadTicksImpl();
    }
  }
  return value;
}

void TryInstallMainThreadTick() {
  if (g_dt_installed.load() || g_dt_installing.exchange(true)) return;
  void* fn = kibo::game::Method("UnityEngine.Time::get_deltaTime", 0);
  if (fn != nullptr) {
    std::string err;
    void* original = nullptr;
    if (g_dt_hook.Install(kibo::hook::DefaultApi(), fn,
                          reinterpret_cast<void*>(&DeltaTimeDetour), &original, err)) {
      g_dt_installed.store(true);
      LOGI("[Kibo] 主线程功能驱动已接入：Time.get_deltaTime hook");
    } else {
      LOGW("[Kibo] 主线程功能驱动安装失败：%s", err.c_str());
    }
  }
  if (!g_dt_installed.load()) {
    // deltaTime 装不上：立刻切 get_frameCount
    if (!InstallFrameCountHook()) {
      LOGW("[Kibo] 主线程入口全部失败（deltaTime/frameCount），功能 Tick 将退回渲染线程");
    }
  }
  g_dt_installing.store(false);
}

void MaybeCheckMainThreadStall() {
  TryInstallMainThreadTick();
  const uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  const uint64_t last = g_main_last_hit_ms.load(std::memory_order_relaxed);
  if ((g_dt_installed.load() || g_fc_installed.load()) && last != 0 && now - last > 5000) {
    static std::atomic<int> stall_logged{0};
    if (stall_logged.fetch_add(1) < 5) {
      LOGW("[Kibo] 功能帧心跳中断：入口=%s，最后命中=%llums 前，帧数=%llu",
           g_main_entry.load() == 2 ? "Time.get_frameCount" : "Time.get_deltaTime",
           static_cast<unsigned long long>(now - last),
           static_cast<unsigned long long>(g_main_frames.load()));
    }
    if (g_main_entry.load() != 2) InstallFrameCountHook();
  }
}

}  // namespace

// 对外入口（driver_present.hpp 声明）：LuaManager.Tick 的 detour 在游戏主线程调用它。
void RunGameThreadTicks() { RunGameThreadTicksImpl(); }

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