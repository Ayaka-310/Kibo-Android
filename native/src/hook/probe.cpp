// HOOKPROBE 单点实测通道实现（见 probe.hpp）。
//
// 为什么还要处理 get_deltaTime：
//   native/src/game/rva_init.cpp 在 KIBO_HOOKPROBE 下已经装了一个 Time.get_deltaTime 的
//   inline hook（探测用）。本文件的 probe 目标换成了 HasHeroClothing；为了让「代码段里
//   只有一个 patch」这个结论成立，探测线程在自身 hook 装好后会把旧 get_deltaTime hook
//   disable -> 200ms -> remove（ShadowHook 的 gate 模型：只 disable 仍然留着入口跳转，
//   必须 remove 才真正还原代码段）。
#include "hook/probe.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include "hook/method_hook.hpp"
#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
namespace hook {

#ifdef KIBO_HOOKPROBE
namespace {

// PC world.cpp:1891 绑定（Class("Azur.Gameplay.PlayerModule","HeroStore"),
// Method(heroes,"HasHeroClothing",{"System.Int32"},"System.Boolean")，实例方法）；
// rvadb 核对：HeroStore.HasHeroClothing argc=1 ret=bool flags=0（instance, RVA 0xe6c14d4）。
constexpr const char* kTargetClass = "Azur.Gameplay.PlayerModule.HeroStore";
constexpr const char* kTargetMethod = "Azur.Gameplay.PlayerModule.HeroStore::HasHeroClothing";
constexpr int kTargetArgc = 1;
constexpr int kLogIntervalSeconds = 30;
constexpr int kResolveAttempts = 240;  // 240 x 500ms = 120s 等 il2cpp/程序集就绪
constexpr int kLegacyClearAttempts = 20;  // 前 20 个心跳（10 分钟）里尝试摘掉旧探测 hook
constexpr const char* kLegacyMethod = "UnityEngine.Time::get_deltaTime";

// IL2CPP 生成体 ABI：bool This:HasHeroClothing(this, int32 id, const MethodInfo*)。
// 参数/返回值都不带浮点，直接用通用寄存器声明即可。
using HasHeroClothingFn = bool (*)(void* self, std::int32_t id, const void* method);

MethodHook* g_hook = nullptr;              // new 出来：避免静态析构期碰 hook 后端
std::atomic<void*> g_hook_published{nullptr};
std::atomic<const void*> g_method_info{nullptr};
// trampoline：用 void* 承接 MH_CreateHook 的回填（Install 在 MH_EnableHook 之前写入，
// detour 第一次调用时就能转发），派生类型在 detour 里再 cast，避免函数指针变量的别名问题。
void* g_original = nullptr;
std::atomic<std::uint64_t> g_detour_calls{0};
std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_legacy_cleared{false};

// detour：只做计数；绝不改游戏数据。异常全部吞掉（托管异常不能逃回游戏）。
bool HasHeroClothingDetour(void* self, std::int32_t id, const void* method) {
  MethodHook* hook = static_cast<MethodHook*>(g_hook_published.load(std::memory_order_acquire));
  SafeCallback([&] {
    if (hook != nullptr) {
      if (hook->MatchesMethod(method)) {
        hook->NoteHit();
        g_detour_calls.fetch_add(1, std::memory_order_relaxed);
      }
      return;
    }
    // 极小窗口：Install 已 Enable、但 hook 指针还没发布。按 MethodInfo 判断，
    // 宁可少计一次，也不误吞/误计别的调用。
    const void* expect = g_method_info.load(std::memory_order_acquire);
    if (expect == nullptr || method == nullptr || method == expect) {
      g_detour_calls.fetch_add(1, std::memory_order_relaxed);
    }
  });
  HasHeroClothingFn original = reinterpret_cast<HasHeroClothingFn>(g_original);
  if (original == nullptr) return false;  // 理论不可达（original 先于 Enable 写入）
  return original(self, id, method);
}

// 摘掉 rva_init.cpp 里旧的 get_deltaTime 探测 hook：ShadowHook/本项目 hook.cpp 的模型是
// 「CreateHook 时就把入口改成跳 gate」，Disable 只翻 gate 的 flag、代码段仍是 patch 状态，
// 所以必须 remove 才真正恢复代码段（probe 结论才干净）。
// Disable -> 200ms（等在途调用退出 gate）-> Remove，尽量缩小竞态窗口。
bool TryClearLegacyProbeHook(bool* found) {
  *found = false;
  void* target = kibo::game::Method(kLegacyMethod, 0);
  if (target == nullptr) return false;
  kibo::MH_STATUS st = kibo::MH_DisableHook(target);
  if (st == kibo::MH_ERROR_NOT_CREATED || st == kibo::MH_ERROR_DISABLED) {
    // 还没装（rva_init 可能在等 RVA 表）或已经停用；下次心跳再试。
    return false;
  }
  *found = true;
  if (st != kibo::MH_OK) return false;
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  st = kibo::MH_RemoveHook(target);
  if (st != kibo::MH_OK) {
    LOGW("[Kibo/hookprobe] 旧 get_deltaTime 探测 hook 停用后移除失败：%s",
         kibo::MH_StatusToString(st));
    return false;
  }
  LOGI("[Kibo/hookprobe] 已移除旧 get_deltaTime 探测 hook（本次构建只保留 HasHeroClothing）");
  return true;
}

void ProbeThread() {
  // 1) 等 il2cpp API + 目标方法解析（游戏程序集在 Activity 起来后才加载）。
  void* method = nullptr;
  for (int i = 0; i < kResolveAttempts; ++i) {
    // 先等类出现，再解析方法：避免 game::Method 在程序集还没加载时刷
    // "[names] API 解析失败" 告警（那条日志有 32 次上限，probe 日志越干净越好判断）。
    if (kibo::api::Init() && kibo::api::Ready() &&
        kibo::api::FindClass(kTargetClass) != nullptr) {
      method = kibo::game::Method(kTargetMethod, kTargetArgc);
      if (method != nullptr) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  if (method == nullptr) {
    LOGE("[Kibo/hookprobe] HasHeroClothing 未解析到（%d 秒超时），探测放弃",
         kResolveAttempts / 2);
    return;
  }
  const void* method_info = kibo::game::MethodInfoForPointer(method);
  g_method_info.store(method_info, std::memory_order_release);
  // 2) 装 hook（original 直接写进 g_original，先于 Enable 生效）。
  MethodHook* hook = new MethodHook();
  std::string error;
  if (!hook->Install(DefaultApi(), method, reinterpret_cast<void*>(&HasHeroClothingDetour),
                     &g_original, error)) {
    LOGE("[Kibo/hookprobe] HasHeroClothing 安装失败：%s", error.c_str());
    g_method_info.store(nullptr, std::memory_order_release);
    delete hook;
    return;
  }
  g_hook = hook;
  g_hook_published.store(hook, std::memory_order_release);
  LOGI("[Kibo/hookprobe] HOOKPROBE 已安装：%s target=%p original=%p method_info=%p"
       "（只此一个 inline hook）",
       kTargetMethod, method, g_original, method_info);
  // 3) 每 30 秒：命中数 + 心跳；顺带摘掉旧探测 hook。
  //    心跳拆成 500ms 切片，StopMethodHookProbe() 能很快让线程退出。
  const auto start = std::chrono::steady_clock::now();
  std::uint64_t tick = 0;
  while (!g_stop.load(std::memory_order_acquire)) {
    for (int slice = 0; slice < kLogIntervalSeconds * 2; ++slice) {
      if (g_stop.load(std::memory_order_acquire)) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    ++tick;
    if (!g_legacy_cleared.load(std::memory_order_acquire) && tick <= kLegacyClearAttempts) {
      bool found = false;
      if (TryClearLegacyProbeHook(&found)) {
        g_legacy_cleared.store(true, std::memory_order_release);
      } else if (tick == kLegacyClearAttempts) {
        LOGW("[Kibo/hookprobe] 未发现旧 get_deltaTime 探测 hook（本构建可能未启用该探测）");
      }
    }
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
    LOGI("[Kibo/hookprobe] HasHeroClothing 命中 n=%llu（detour 进入 %llu 次，存活 t=%llds，"
         "healthy=%d）",
         static_cast<unsigned long long>(hook->Hits()),
         static_cast<unsigned long long>(g_detour_calls.load(std::memory_order_relaxed)),
         static_cast<long long>(uptime), hook->Healthy() ? 1 : 0);
  }
  LOGI("[Kibo/hookprobe] 探测线程退出");
}

}  // namespace

void StartMethodHookProbe() {
  bool expected = false;
  if (!g_started.compare_exchange_strong(expected, true)) return;
  g_stop.store(false, std::memory_order_release);
  LOGI("[Kibo/hookprobe] 探测线程启动：目标 %s(argc=%d)，每 %d 秒报一次命中",
       kTargetMethod, kTargetArgc, kLogIntervalSeconds);
  std::thread(ProbeThread).detach();
}

bool StopMethodHookProbe() {
  MethodHook* hook = g_hook;
  if (hook == nullptr) {
    g_stop.store(true, std::memory_order_release);
    return true;
  }
  // 1) 让探测线程尽快退出心跳循环（最多再跑 500ms 切片）；
  // 2) 撤掉 detour 发布（Remove 前应无在途计数）；
  // 3) Disable -> Remove（Remove 内部会先 Disable），还原代码段。
  g_stop.store(true, std::memory_order_release);
  g_hook_published.store(nullptr, std::memory_order_release);
  std::string error;
  const bool removed = hook->Remove(error);
  if (!removed) {
    // 恢复发布：hook 仍在，detour 继续可用；也恢复心跳线程。
    g_hook_published.store(hook, std::memory_order_release);
    g_stop.store(false, std::memory_order_release);
    LOGE("[Kibo/hookprobe] 卸载失败：%s", error.c_str());
    return false;
  }
  g_hook = nullptr;
  g_original = nullptr;
  g_method_info.store(nullptr, std::memory_order_release);
  LOGI("[Kibo/hookprobe] 探测 hook 已卸载（命中 n=%llu）",
       static_cast<unsigned long long>(hook->Hits()));
  // 故意不 delete：detached 探测线程可能还持有这个指针（已在退出中），
  // 进程生命周期内泄漏一个 ~100B 的对象比 use-after-free 划算。
  return true;
}

bool MethodHookProbeInstalled() { return g_hook != nullptr && g_hook->Installed(); }

#else  // !KIBO_HOOKPROBE：普通构建（含 KIBO_LITE）里的空实现

void StartMethodHookProbe() {}
bool StopMethodHookProbe() { return true; }
bool MethodHookProbeInstalled() { return false; }

#endif  // KIBO_HOOKPROBE

}  // namespace hook
}  // namespace kibo
