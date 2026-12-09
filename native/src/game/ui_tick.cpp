// UI 线程每帧驱动：由 Java 侧 Choreographer 每帧调用 nativeTick()。
// 为什么这样最稳：
//   - Unity 的主线程就是 Android UI 线程 → 在 Choreographer 回调里调用 IL2CPP/Unity API 是安全的
//   - 不 patch 任何游戏代码（不用 EGL/Vulkan/Time hook）→ 不触发 ACE ScanOpcode
//   - 每帧必定触发（只要 app 在前台）
#include <jni.h>

#include <atomic>
#include <cstdint>
#include <ctime>

#include "features/battle/common.hpp"
#include "features/movement/common.hpp"
#include "features/world/world_features.hpp"
#include "kibo/game_api.hpp"
#include "log.hpp"

namespace kibo {
namespace game {
namespace {

std::atomic<uint64_t> g_ui_frames{0};

uint64_t NowMs() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

}  // namespace

// 返回本次 tick 的序号（0 表示还没就绪）
uint64_t UITick() {
  static unsigned tick = 0;
  ++tick;
  const uint64_t n = g_ui_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  // 每帧逻辑统一由 present 驱动（游戏渲染线程），这里不再重复跑，避免两个线程同时动同一批状态。
  (void)0;
  // 战斗 Tick 仍然不能在这里做：19:53 tombstone 崩在 getControllingHeroEntity，
  // 说明"从 Choreographer/JNI 线程调用 IL2CPP 托管方法"本身不安全（即便带了 MethodInfo）。
  // 战斗类功能改为在伤害 hook 内部实现（hook 回调里是游戏自己的线程上下文）。
  (void)tick;
  static uint64_t last_log = 0;
  const uint64_t now = NowMs();
  if (last_log == 0) last_log = now;
  if (now - last_log >= 5000) {
    last_log = now;
    LOGI("[Kibo] UI 线程帧驱动心跳：累计 %llu 帧", static_cast<unsigned long long>(n));
  }
  return n;
}

uint64_t UIFrames() { return g_ui_frames.load(std::memory_order_relaxed); }

}  // namespace game
}  // namespace kibo

extern "C" JNIEXPORT jlong JNICALL
Java_com_kibo_module_NativeEntry_nativeTick(JNIEnv*, jclass) {
  return static_cast<jlong>(kibo::game::UITick());
}
