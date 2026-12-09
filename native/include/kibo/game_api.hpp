// 游戏侧功能 API（Lead 定的契约；实现由 rvatab/gameproc 落地，bind_stub.cpp 暂时空实现）
// 功能代码只写名字，不写偏移：方法 "命名空间.类::方法" + 参数个数，字段 "命名空间.类::字段"。
#pragma once

#include <cstdint>
#include <string>
#include <type_traits>

namespace kibo {
namespace game {

// 解析状态：RVA 表是否就绪（未就绪时所有调用返回空，功能自我禁用，不崩）
bool Ready();

// 方法指针（= il2cpp base + RVA）。未命中返回 nullptr。
void* Method(const char* class_method, int argc);

// il2cpp MethodInfo*（IL2CPP 编译后的方法末尾有一个隐藏的 MethodInfo 参数，
// 裸调不传会崩/无效；需要真实 MethodInfo 的方法用这个取）。未命中返回 nullptr。
void* MethodInfoFor(const char* class_method, int argc);

// 由函数指针反查 MethodInfo（Method() 解析成功时自动登记；未登记返回 nullptr）。
void* MethodInfoForPointer(void* fn);

// 字段偏移。未命中返回 0（0 也可能是合法偏移，用 HasField 区分）。
uintptr_t FieldOffset(const char* class_field);
bool HasField(const char* class_field);

// 把方法指针按 ABI 调用：ret Method(this, args..., MethodInfo*)。
// 非泛型/非虚方法传 method_info=nullptr 通常可行；需要真实 MethodInfo 的用 MethodInfoOrNull。
template <class R, class... A>
inline R Invoke(void* fn, A... args) {
  using Fn = R (*)(A...);
  if (fn == nullptr) {
    if constexpr (!std::is_void_v<R>) {
      return R{};
    } else {
      return;
    }
  }
  return reinterpret_cast<Fn>(fn)(args...);
}

// 按 IL2CPP 真实 ABI 调用：ret Method(args..., MethodInfo*)（最后一个隐藏参数）。
template <class R, class... A>
inline R InvokeM(void* fn, void* mi, A... args) {
  using Fn = R (*)(A..., void*);
  if (fn == nullptr) {
    if constexpr (!std::is_void_v<R>) {
      return R{};
    } else {
      return;
    }
  }
  return reinterpret_cast<Fn>(fn)(args..., mi);
}

// 游戏对象读写（off 来自 FieldOffset）
inline void* ReadPtr(void* obj, uintptr_t off) {
  return obj ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + off) : nullptr;
}
inline int32_t ReadI32(void* obj, uintptr_t off) {
  return obj ? *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + off) : 0;
}
inline float ReadF32(void* obj, uintptr_t off) {
  return obj ? *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(obj) + off) : 0.0f;
}
inline void WriteI32(void* obj, uintptr_t off, int32_t v) {
  if (obj) *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + off) = v;
}
inline void WriteF32(void* obj, uintptr_t off, float v) {
  if (obj) *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(obj) + off) = v;
}

// 功能注册：控件 id（与 spec/menu.json 一致）→ 是否可用；菜单据此显示"已接入/未接入"
void RegisterFeature(const char* control_id, bool (*available)());
bool FeatureAvailable(const char* control_id);

// 日志（tag Kibo）
void LogInfo(const char* fmt, ...);

}  // namespace game
}  // namespace kibo
