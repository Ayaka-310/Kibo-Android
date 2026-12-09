// 传送/世界/拾取/解密 模块的公共设施：
//   - 名字绑定槽（RVA 表可能晚于本 so 就绪，未命中按 1s 退避重试）
//   - IL2CPP 裸调用封装（方法体尾部恒有 const MethodInfo*，调用方补 nullptr）
//   - 计时、只打一次的失败日志、托管字符串创建、模块注册与菜单命令队列
//
// 约定：所有会调用游戏方法/读字段的代码只能在 Unity 游戏线程执行；
// 菜单线程写入的命令先入队，由 host 在游戏线程调 kibo::world::Tick() 排空。
#pragma once
#include <atomic>
#include <type_traits>
#include "log.hpp"

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "kibo/game_api.hpp"

namespace kibo {
namespace world {

struct Vec2 {
  float x = 0;
  float y = 0;
};
struct Vec3 {
  float x = 0;
  float y = 0;
  float z = 0;
};
// UnityEngine.Matrix4x4：列主序 16 个 float（m00,m10,m20,m30, m01,...）。
struct Matrix4x4 {
  float columns[16];
};

uint64_t NowMs();

// 同一 key 只打印一次失败日志（用户要求：只在失败/异常时 log 一次）。
void LogOnce(const char* key, const char* fmt, ...);

// ---------------------------------------------------------------- 绑定槽
// 方法名格式："命名空间.类::方法"；argc 为参数个数（不含 this / MethodInfo*）。
// names 以 nullptr 结尾，按顺序尝试（兼容 泛型/闭包 实例化的不同拼写）。
struct MethodSlot {
  const char* const* names;
  int argc;
  void* fn = nullptr;
  uint32_t retry_at = 0;
  void* Get();
  bool Ok() { return Get() != nullptr; }
};

struct FieldSlot {
  const char* name;  // "命名空间.类::字段"
  uintptr_t off = 0;
  bool found = false;
  bool tried = false;
  uint32_t retry_at = 0;
  bool Get(uintptr_t* out);
};

// ---------------------------------------------------------------- 裸调用
// IL2CPP 生成的方法体签名恒为 ret Fn(this, args..., const MethodInfo*)；
// 静态方法没有 this。尾部隐藏参数必须传**真实 MethodInfo**（game::Method 解析成功时
// 自动登记，MethodInfoForPointer 反查），固定传 nullptr 时泛型/类型初始化路径会崩
// （battle 19:20 tombstone）。与 features/battle/common.hpp 的 CallR/CallVoid 一致。
template <class R, class... A>
inline R CallStatic(void* fn, A... args) {
  if constexpr (std::is_void_v<R>) {
    if (!fn) return;
  } else {
    if (!fn) return R{};
  }
  // 托管异常（Il2CppExceptionWrapper）不能逃出帧回调，否则 SIGABRT。
  try {
    return reinterpret_cast<R (*)(A..., void*)>(fn)(args..., game::MethodInfoForPointer(fn));
  } catch (...) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/world] 调用抛异常（已捕获）");
    if constexpr (!std::is_void_v<R>) {
      return R{};
    } else {
      return;
    }
  }
}
template <class R, class... A>
inline R Call(void* fn, void* self, A... args) {
  if constexpr (std::is_void_v<R>) {
    if (!fn) return;
  } else {
    if (!fn) return R{};
  }
  try {
    return reinterpret_cast<R (*)(void*, A..., void*)>(fn)(self, args...,
                                                          game::MethodInfoForPointer(fn));
  } catch (...) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/world] 实例调用抛异常（已捕获）");
    if constexpr (!std::is_void_v<R>) {
      return R{};
    } else {
      return;
    }
  }
}

// ---------------------------------------------------------------- 字段读
inline void* ReadObj(void* obj, FieldSlot& f) {
  uintptr_t off = 0;
  if (!obj || !f.Get(&off)) return nullptr;
  return game::ReadPtr(obj, off);
}
inline int32_t ReadI32(void* obj, FieldSlot& f) {
  uintptr_t off = 0;
  if (!obj || !f.Get(&off)) return 0;
  return game::ReadI32(obj, off);
}
inline float ReadF32(void* obj, FieldSlot& f) {
  uintptr_t off = 0;
  if (!obj || !f.Get(&off)) return 0.0f;
  return game::ReadF32(obj, off);
}
inline uint8_t ReadBool(void* obj, FieldSlot& f) {
  uintptr_t off = 0;
  if (!obj || !f.Get(&off)) return 0;
  return *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(obj) + off);
}
inline Vec3 ReadVec3(void* obj, FieldSlot& f) {
  Vec3 v{};
  uintptr_t off = 0;
  if (!obj || !f.Get(&off)) return v;
  std::memcpy(&v, reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(obj) + off), sizeof(v));
  return v;
}
inline bool Finite(const Vec3& v) {
  return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// ---------------------------------------------------------------- 托管字符串
// 通过 System.String.CreateStringFromEncoding(byte*,int,Encoding) 在游戏线程
// 生成托管字符串（本 so 不导出 il2cpp_string_new）。失败返回 nullptr。
// 注意：会分配托管内存，必须在游戏线程调用。
void* MakeString(const char* utf8);
void* MakeString16(const char16_t* utf16, int length);
// 只检查名字是否具备（不分配托管内存，可在任意线程调用）。
bool CanMakeString();

// Unity 值类型布局（按 dump.cs 字段偏移固定下来的结构体；用于按值返回的 ABI）。
struct GenericItemInfo {
  uint8_t hide;
  uint8_t pad0[3];
  int32_t itemBigType;   // 0x4
  int32_t itemSmallType; // 0x8
  int32_t itemId;        // 0xC
  int32_t itemNum;       // 0x10
  int32_t quality;       // 0x14
  uint64_t guid;         // 0x18  -> sizeof == 0x20
};

// List<T> 的 Count/Item 读取。
//   - 优先用 RVA 名字（不同实例化拼写由 names 候选覆盖）；
//   - 名字表里没有泛型实例化方法时，回退到 List<T> 的固定内部布局
//     （_items @0x10 / _size @0x18，数组元素 @0x20；IL2CPP arm64 标准布局，
//      见 docs/features/world.md「List 布局回退」）。
struct ListApi {
  MethodSlot count;
  MethodSlot item;
  int elem_size = 8;  // 8=引用类型（64 位指针），4=int32 等值类型
  bool Ready();       // 名字或布局回退可用（布局回退恒可用）
  int Size(void* list);
  void* At(void* list, int index);        // 引用类型元素
  int32_t AtI32(void* list, int index);   // int32 元素
};

// ---------------------------------------------------------------- 模块接口
// 每个 .cpp 提供一个 const Module&；common.cpp 负责注册/命令分发/定时 Tick。
struct Module {
  void (*reg)();                              // 注册控件可用性（不调用游戏方法）
  bool (*init)(std::string* error);           // 懒加载（可重复调用）
  void (*tick)(uint64_t now_ms);              // 游戏线程每帧
  bool (*owns)(const char* id);               // 该控件 id 是否归本模块
  bool (*set)(const char* id, double value, std::string* error);
  bool (*set_text)(const char* id, const char* text, std::string* error);
  bool (*action)(const char* id, std::string* error);
  const char* (*reason)(const char* id);
};

const Module& TeleportModule();
const Module& PickupModule();
const Module& PuzzleModule();
const Module& MapModule();

// 每功能执行日志：同 key 最多每 900ms 打一条（不刷屏，但每次执行都能看到）。
// 用于「上机日志能看出每个功能是否执行」；失败仍走 LogOnce。
void LogAction(const char* key, const char* fmt, ...);

// 用样本 List<int> 的托管类分配一个新的 List<int> 并填充 values。
// 对应 PC world_puzzle.cpp Claim() 的 api->object_new(klass) + .ctor + Add 等价物
// （本 so 不导出 il2cpp_object_new，走 kibo::api 的 object_new/array_new + List 布局）。
// 失败（api 未就绪/样本为空）返回 nullptr。
void* AllocIntList(void* sample_list, const int32_t* values, int count);
// 目标对象是否为指定托管类（"命名空间.类"）的实例：优先类指针相等，
// 退化为 class_get_name 名称比较。取不到类信息返回 false。
bool IsClassNamed(void* obj, const char* full_class_name);

// 模块间内部复用：
// 玩家坐标（CharacterMovement.get_position）；失败返回 false 不写日志。
bool PlayerPosition(Vec3* out, std::string* error);
// 直接设坐标（不采样，PC movement.cpp Position() 的等价实现）；越界/名字缺失返回 false。
bool TeleportTo(double x, double y, double z, std::string* error);
// 坐标传送：按 tpSnapGround 决定是否先贴地（PC movement.cpp ManualDestination）。
bool TeleportManual(double x, double y, double z, bool snap, std::string* error);

// 大地图落点采样（PC world_map.cpp HeightHint / Surface / Sample / Collision / Landing）：
// 地形高度（忽略水深）。
bool WorldHeightHint(float x, float z, float* out);
// 地面采样：known_height=false 时按 Surface→Collision 两段走，require_collision=true
// 要求碰撞对齐成功（PC GroundTeleport 的即时落点判定）。
bool WorldGroundSample(const Vec3& target, bool known_height, float search,
                       bool require_collision, Vec3* out);
// 落点高度修正（PC Landing）：非已知高度时 +0.45/0.55。
Vec3 WorldGroundLanding(const Vec3& target, const Vec3& sampled, bool known_height, bool immediate);

// 两段式地面传送（PC world_map.cpp GroundTeleport/Tick/CancelTransfer）：
//   1) 立即采样成功 → 直接落到落点；
//   2) 否则先抬到空中保持高度，之后每帧采样，每 3 帧重试落地，3.5s 超时探测。
// 与 PC 的差异：没有挂 MyPlayerPositionComponent.PlayerToOutStuck 抑制回拉
// （PC 靠 hook 抑制客户端拉回），因此仍可能被拉回一次；本模块用每帧 Move(hold)
// 与之对抗。返回值 true 表示已发起（可能仍在等待落地）。
bool GroundTeleport(double x, double y, double z, bool has_height, double search_height,
                    std::string* error);
// 每帧推进两段式传送；游戏线程调用（由 map 模块 Tick 转发）。
void GroundTeleportTick(uint64_t now_ms);
bool GroundTransferPending();
// 取消待结算传送并清空状态（不还原游戏状态）。
void GroundTeleportCancel();

// 最近一次动作输出（readPosition 文本 / 谜题列表 / 错误原因），菜单轮询读。
void SetLastMessage(const std::string& text);
const char* LastMessage();

// 最近一次读到的玩家坐标（teleport 模块写，菜单线程读）。
void SetLastPosition(const Vec3& p);
bool GetLastPosition(Vec3* out);

// 诊断文本：缺失的名字写进线程局部缓冲，返回可直接交给菜单的原因字符串。
const char* MissingMethodReason(MethodSlot& slot);
const char* MissingFieldReason(FieldSlot& slot);

// 是否 Unity 游戏线程：读 /proc/self/task/<tid>/comm（UnityMain/main）。
// 探测失败时返回 false（保守：不调用游戏方法）。
bool OnUnityGameThread();

// 模块生命周期入口（各 .cpp 实现）。
void RegisterAll();                     // 注册四个模块的控件可用性（幂等）
bool InitAll(std::string* error);       // 解析名字（幂等）
void TickAll(uint64_t now_ms);          // 游戏线程分帧

// 注册控件可用性时用：只接受无捕获 lambda。
template <class F>
inline void RegFeature(const char* id, F fn) {
  game::RegisterFeature(id, static_cast<bool (*)()>(fn));
}

}  // namespace world
}  // namespace kibo