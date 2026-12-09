// MethodHook：PC kibo/native_hooks.hpp MethodHook 的 AOT 子集移植。
//
// PC 原版（/storage/emulated/0/Kibo-main/include/kibo/native_hooks.hpp:31，
// src/native_hooks.cpp:32-260）为一个方法可能有多条「分发槽」：
//   - 热更新/解释执行方法：改写 IL2CPP 方法分发槽（指令槽/vtable），需要 Il2cpp 桥
//     解析 MethodDispatch、Refresh 重新校验槽归属；
//   - AOT 方法：MinHook 直接 inline hook 函数体（NativeHook）。
// 本仓库（Android arm64）没有热更新解释器与 Il2cpp::MethodDispatch，因此只移植 AOT 分支，
// 语义逐条对齐 PC：
//   * Install  = MH_Initialize -> MH_CreateHook -> MH_EnableHook（PC NativeHook::Install）
//   * Disable  = MH_DisableHook（PC NativeHook::Disable；等调用方 drain 完再 Remove）
//   * Remove   = Disable -> MH_RemoveHook（PC NativeHook::Remove）
//   * Healthy/CoverageError = 安装/覆盖率失败的持久原因（PC SetCoverage/CoverageError）
//   * MatchesMethod = detour 里判断「这次调用是不是我 hook 的那个方法」
//     （PC: !interpreted || (method && method == method_)；
//      本仓库没有解释器，所以有 MethodInfo 时严格比对，AOT 调用点省略隐藏 MI 时放行）
//   * 命中计数、未启用时 passthrough、托管异常不得逃出 detour（SafeCallback）
//
// 约定（与 PC 相同）：
//   - owner 必须先 Disable（并等所有回调 drain 完）再 Remove；
//   - owner 的生命周期必须覆盖所有 detour 调用。
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace kibo {
namespace hook {

// Install 需要的「IL2CPP 桥」最小能力（PC 传 Il2cpp&，MethodHook 只用它判断
// MethodInfo 归属）。method_info_for_pointer 等价 PC 的 method_/MatchesMethod 比对；
// 传 nullptr 表示不校验（MatchesMethod 恒 true）。
struct Api {
  void* (*method_info_for_pointer)(void* fn) = nullptr;
};

// 默认实现：kibo::game::MethodInfoForPointer（game::Method 解析时自动登记）。
Api DefaultApi();

class MethodHook final {
 public:
  MethodHook() = default;
  // 与 PC 的 ~MethodHook() 一样只做「注销」，不在这里 Remove：
  // 进程退出/静态析构期不能再碰 hook 后端（PC 注释：payload 可能是手工映射的）。
  ~MethodHook();
  MethodHook(const MethodHook&) = delete;
  MethodHook& operator=(const MethodHook&) = delete;

  // method = game::Method(...) 返回的函数指针；detour = 无捕获函数指针。
  // 成功时 *original = trampoline（在 MH_EnableHook 之前写入，detour 首个调用就能转发）。
  bool Install(const Api& api, void* method, void* detour, void** original, std::string& error);

  // 只停用（保留 trampoline，保证在途 detour 仍能转发到原函数）。
  bool Disable(std::string& error);
  // 停用并移除（调用方必须先保证 detour 不再在途）。
  bool Remove(std::string& error);

  bool Installed() const noexcept { return method_ != nullptr; }
  bool Enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
  bool Healthy() const noexcept { return healthy_.load(std::memory_order_acquire); }

  // 失败原因（安装/停用失败）；空串 = 没有错误。
  std::string CoverageError() const;

  // detour 里判断是否本方法（PC: !interpreted || (method && method == method_)）。
  // 本仓库只有 AOT：有 MethodInfo 时严格比对；method 为空（AOT 调用点省略隐藏参数）
  // 或拿不到 MethodInfo 时放行，保持 PC 的「宁可多转发、绝不误吞」取向。
  bool MatchesMethod(const void* method) const noexcept;

  // 原函数（Passthrough）。未安装/已 Disable 时调用方仍可用它转发；
  // 永远不要用 hooked 入口本身转发（会递归）。
  void* Original() const noexcept { return original_; }
  void* Target() const noexcept { return method_; }
  void* MethodInfo() const noexcept { return method_info_; }

  // 命中计数（detour 判断 MatchesMethod 后调用 NoteHit）。
  void NoteHit() noexcept { hits_.fetch_add(1, std::memory_order_relaxed); }
  std::uint64_t Hits() const noexcept { return hits_.load(std::memory_order_relaxed); }
  void ResetHits() noexcept { hits_.store(0, std::memory_order_relaxed); }

 private:
  void SetCoverage(bool healthy, const std::string& error);

  void* method_ = nullptr;       // hooked 的函数入口（也是 MH 的 target）
  void* method_info_ = nullptr;  // 真实 MethodInfo（MatchesMethod 用，可为空）
  void* detour_ = nullptr;
  void* original_ = nullptr;     // trampoline
  bool active_ = false;          // 已 Enable 且未 Disable
  std::atomic<bool> enabled_{false};
  std::atomic<bool> healthy_{true};
  std::atomic<std::uint64_t> hits_{0};
  mutable std::mutex mu_;
  std::string coverage_error_;
};

// detour 主体统一兜底：il2cpp 的托管异常是 C++ 异常（Il2CppExceptionWrapper），
// 普通异常也可能来自我们的 STL 代码。两者都必须吞掉，保证 detour 一定继续转发原函数，
// 绝不让异常逃回游戏代码。用法：
//   static bool Detour(void* self, int id, const void* method) {
//     kibo::hook::SafeCallback([&]{ if (hook.MatchesMethod(method)) hook.NoteHit(); });
//     auto* original = static_cast<Fn>(hook.Original());
//     return original ? original(self, id, method) : false;
//   }
template <class F>
inline void SafeCallback(F&& body) noexcept {
  try {
    body();
  } catch (...) {
    // 托管异常/STL 异常：吞掉（计数或诊断已由 body 内部处理）。
  }
}

}  // namespace hook
}  // namespace kibo
