// Kibo「视觉」「自由移动」两页功能的公共设施（安卓移植）。
//
// 移植自 Kibo 1.0.0 /storage/emulated/0/Kibo-main/src/features/movement.cpp。
// 约束（见 docs/features/movement.md）：
//   * 功能层只写名字："命名空间.类::方法" + 参数个数 / "命名空间.类::字段"；
//     RVA 表与 hook 后端由 kibo::game / kibo::hook 提供。
//   * 名字解析不到 / hook 装不上 → 相关控件注册为不可用，只 log 一次，绝不崩。
#pragma once

#include <atomic>
#include "log.hpp"
#include <cstddef>
#include <cstdint>
#include <initializer_list>

#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"

namespace kibo {
namespace features {
namespace movement {

// Unity/IL2CPP 值类型。Vector3/Vector2 是 HFA，按值传/返（arm64: s0-s2 / s0-s1）。
struct Vec3 {
  float x, y, z;
};
struct Vec2 {
  float x, y;
};
struct MyFloat {
  std::int64_t raw;
};
static_assert(sizeof(Vec3) == 12, "UnityEngine.Vector3 必须是 12 字节");
static_assert(sizeof(Vec2) == 8, "UnityEngine.Vector2 必须是 8 字节");
static_assert(sizeof(MyFloat) == 8, "MyFloat 必须是 8 字节");

// ---------------------------------------------------------------- 名字解析
// 带缓存：未命中时每秒重试一次（热更新 / RVA 表晚到都能恢复），同一名字只 log 一次。
void* Method(const char* name, int argc);
bool HasMethod(const char* name, int argc);
bool HasField(const char* name);
uintptr_t Field(const char* name);  // HasField(name) 为真时才有意义

// 只 log 一次（key 去重）。LogFailOnce 恒返回 false，方便串联。
void LogOnce(const char* key, const char* fmt, ...);
bool LogFailOnce(const char* key, const char* fmt, ...);

std::uint64_t NowMs();
std::uint64_t NowNs();

// 依赖清单：argc >= 0 表示方法（按参数个数），argc < 0 表示字段。
struct Need {
  const char* name;
  int argc;
};
bool CheckNeeds(const char* key, std::initializer_list<Need> needs);

// ---------------------------------------------------------------- 托管方法调用（IL2CPP ABI）
// IL2CPP 编译后的方法体尾部恒有一个隐藏参数 const MethodInfo*：
//   实例方法 (this, args..., MethodInfo*)，静态方法 (args..., MethodInfo*)。
// PC 端 Kibo 每次 api->Invoke 都带真实 MethodInfo；这里用 game::MethodInfoForPointer
// 反查（game::Method 解析成功时自动登记 `fn -> MethodInfo`）。反查不到时按 nullptr
// 调用（不崩）并只 log 少量几次，方便实机定位。
// 参数一律按值传：Vector2/Vector3 是 HFA（arm64 s0-s1 / s0-s2），bool 走 w 寄存器。
void* MethodInfoOf(void* fn);

template <class R, class... A>
inline R CallR(void* fn, A... args) {
  if (fn == nullptr) return R{};
  try {
    return reinterpret_cast<R (*)(A..., const void*)>(fn)(args..., MethodInfoOf(fn));
  } catch (...) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/movement] 调用抛异常（已捕获）：fn=%p", fn);
    return R{};
  }
}
template <class... A>
inline void CallVoid(void* fn, A... args) {
  if (fn == nullptr) return;
  try {
    reinterpret_cast<void (*)(A..., const void*)>(fn)(args..., MethodInfoOf(fn));
  } catch (...) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/movement] 调用抛异常（已捕获）：fn=%p", fn);
  }
}

// Il2CppObject 头 0 偏移就是 klass*（与 battle_invincible 的多段攻击过滤同做法）。
inline void* ObjectClass(void* obj) { return obj ? *reinterpret_cast<void**>(obj) : nullptr; }

// ---------------------------------------------------------------- hook
bool EnsureHookRuntime();
bool InstallHook(void* target, void* detour, void** original, const char* key);

// ---------------------------------------------------------------- 原始内存读写
// game_api 只给了 int32/float 读写；bool / int64 / Vector3 用这里的补充（offset 一律来自 Field()）。
inline bool ReadBool(void* obj, uintptr_t off) {
  return obj ? *reinterpret_cast<const std::uint8_t*>(reinterpret_cast<uintptr_t>(obj) + off) != 0 : false;
}
inline void WriteBool(void* obj, uintptr_t off, bool value) {
  if (obj) *reinterpret_cast<std::uint8_t*>(reinterpret_cast<uintptr_t>(obj) + off) = value ? 1 : 0;
}
inline std::int64_t ReadI64(void* obj, uintptr_t off) {
  return obj ? *reinterpret_cast<const std::int64_t*>(reinterpret_cast<uintptr_t>(obj) + off) : 0;
}
inline void WriteI64(void* obj, uintptr_t off, std::int64_t value) {
  if (obj) *reinterpret_cast<std::int64_t*>(reinterpret_cast<uintptr_t>(obj) + off) = value;
}
inline Vec2 ReadVec2(void* obj, uintptr_t off) {
  Vec2 value{0.0f, 0.0f};
  if (obj) value = *reinterpret_cast<const Vec2*>(reinterpret_cast<uintptr_t>(obj) + off);
  return value;
}
inline void WriteVec2(void* obj, uintptr_t off, Vec2 value) {
  if (obj) *reinterpret_cast<Vec2*>(reinterpret_cast<uintptr_t>(obj) + off) = value;
}
inline Vec3 ReadVec3(void* obj, uintptr_t off) {
  Vec3 value{0.0f, 0.0f, 0.0f};
  if (obj) value = *reinterpret_cast<const Vec3*>(reinterpret_cast<uintptr_t>(obj) + off);
  return value;
}
inline void WriteVec3(void* obj, uintptr_t off, Vec3 value) {
  if (obj) *reinterpret_cast<Vec3*>(reinterpret_cast<uintptr_t>(obj) + off) = value;
}

// ---------------------------------------------------------------- 控件分发
// key 接受 "fpsUnlock" 或 "movement.fpsUnlock"（spec/menu.json 的 id）两种写法。
// 返回 false = 不可用 / 未知（已经 log 过，不会重复刷）。
bool Set(const char* key, double value);
bool SetText(const char* key, const char* value);

// 该控件当前不可用的统一说明（只 log 一次）。
bool Unavailable(const char* control_key);

// 注册 spec/menu.json 里「视觉」「自由移动」两页全部控件 id 的可用性。幂等。
void RegisterFeatures();

// ---------------------------------------------------------------- 游戏线程入口
// Start(): 每帧驱动由 driver_present 的 Present 帧调用 TickFrame（= PC 的 D3D Present hook）。
//          默认不 patch Time.get_deltaTime（见 kUseInlineHookDriver），这里只做就绪检查。
// Tick():  kibo::features::TickAll() 的 150ms 线程入口：绝不在这里调用游戏方法。
// Stop():  恢复所有改动（帧率 / FOV / 时间倍率 / 移速 / 冲刺 / 飞行 / 隐藏 UI）。
bool Start();
void Tick();
// 游戏线程每帧入口（对应 PC 端 Application::FrameTick 里的 movement::Tick）：
// 排空菜单命令队列 + move::TickMove(dt) + visual::TickVisual()。
void TickFrame(float dt);
void Stop();

// 手动飞行输入（-1..1 前后/左右/升降，boost=加速档）——**仅作兜底/调试**。
// 正式输入源是游戏原生输入系统（movement_move.cpp）：
//   按键 hook InputManager.OnKeyEvent（跳跃=上升/闪避=下降/攻击=加速）
//   轴   hook InputManager.OnAxisEvent(EInputAxisType.EMainMoveMent)
// 名字不全时退回轮询 InputManager.GetKeyCache / LJoystick.Direction，都没有才用手动值。
void SetFlightInput(float forward, float strafe, float up, bool boost);

// ---------------------------------------------------------------- 分页实现
namespace visual {  // movement_visual.cpp（视觉页）
bool AvailableFps();
bool AvailableFov();
bool AvailableNoFade();
bool AvailableHideUi();
bool SetFpsUnlock(bool on);
bool SetTargetFps(int value);
bool SetUnlimitedFps(bool on);
bool SetFovEnabled(bool on);
bool SetFovValue(float value);
bool SetNoFade(bool on);
bool SetHideUi(bool on);
void TickVisual();  // FPS / 隐藏 UI 每 250ms 重放；FOV 每帧对齐（同 Kibo）
void RestoreAll();
}  // namespace visual

namespace move {  // movement_move.cpp（自由移动页）
bool AvailableGameSpeed();
bool AvailableMoveSpeed();
bool AvailableSprint();
bool AvailableFlight();
bool SetGameSpeed(bool on);
bool SetGameMultiplier(float value);
bool SetMoveSpeed(bool on);
bool SetMoveMultiplier(float value);
bool SetInfiniteSprint(bool on);
bool SetFreeMove(bool on);
bool SetFlightSpeed(float value);
void SetFlightInput(float forward, float strafe, float up, bool boost);
void TickMove(float dt);
void RestoreAll();
}  // namespace move

}  // namespace movement
}  // namespace features
}  // namespace kibo