// MethodHook（AOT 子集）实现：shadowhook/MH_* 后端上的单方法 inline hook。
// 语义对齐 PC /storage/emulated/0/Kibo-main/src/native_hooks.cpp：
//   NativeHook::Install (32-52) / Disable (53-59) / Remove (60-68)
//   MethodHook::Disable (218-226) / Remove (228-243) / SetCoverage / CoverageError
//   MethodHook::MatchesMethod (native_hooks.hpp:48-50)
#include "hook/method_hook.hpp"

#include <string>
#include <utility>

#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
namespace hook {
namespace {

bool Status(kibo::MH_STATUS status, const char* operation, std::string& error) {
  if (status == kibo::MH_OK) return true;
  error = std::string(operation) + ": " + kibo::MH_StatusToString(status);
  return false;
}

}  // namespace

Api DefaultApi() {
  Api api;
  api.method_info_for_pointer = &kibo::game::MethodInfoForPointer;
  return api;
}

MethodHook::~MethodHook() = default;

void MethodHook::SetCoverage(bool healthy, const std::string& error) {
  std::lock_guard<std::mutex> lk(mu_);
  coverage_error_ = error;
  healthy_.store(healthy, std::memory_order_release);
}

std::string MethodHook::CoverageError() const {
  std::lock_guard<std::mutex> lk(mu_);
  return coverage_error_;
}

// PC: !interpreted || (method && method == method_)。
// 本仓库只有 AOT；AOT 调用点可能省略隐藏 MethodInfo（PC 注释），所以：
//   - 没反查到 MethodInfo：不校验（返 true，PC AOT 语义）
//   - 调用点传来的 method 为空：放行
//   - 两者都有：严格比对（同一入口被多个方法共享时只认自己）
bool MethodHook::MatchesMethod(const void* method) const noexcept {
  const void* expect = method_info_;
  if (expect == nullptr) return true;
  if (method == nullptr) return true;
  return method == expect;
}

bool MethodHook::Install(const Api& api, void* method, void* detour, void** original,
                         std::string& error) {
  error.clear();
  try {
    if (Installed()) {
      error = "Method hook is already installed";
      return false;
    }
    if (method == nullptr || detour == nullptr || original == nullptr) {
      error = "Method hook arguments are missing";
      return false;
    }
    *original = nullptr;
    // 真实 MethodInfo：只为 detour 里的 MatchesMethod 严格比对。拿不到不算失败。
    void* method_info = nullptr;
    if (api.method_info_for_pointer != nullptr) {
      try {
        method_info = api.method_info_for_pointer(method);
      } catch (...) {
        method_info = nullptr;
      }
    }
    kibo::MH_STATUS st = kibo::MH_Initialize();
    if (st != kibo::MH_OK && st != kibo::MH_ERROR_ALREADY_INITIALIZED) {
      Status(st, "Initialize method hook", error);
      SetCoverage(false, error);
      LOGE("[Kibo/hook] MethodHook 安装失败：%s", error.c_str());
      return false;
    }
    // *original 在 Enable 之前写入（PC NativeHook::Install 同样顺序），
    // 保证 detour 第一次被调用时已经能转发。
    st = kibo::MH_CreateHook(method, detour, original);
    if (st != kibo::MH_OK || *original == nullptr) {
      if (st == kibo::MH_OK) {
        // 极少数情况下 hook 已装上但 trampoline 回填空：立刻还原，别留半装状态。
        error = "Create method hook: trampoline is null";
        kibo::MH_RemoveHook(method);
      } else {
        Status(st, "Create method hook", error);
      }
      SetCoverage(false, error);
      LOGE("[Kibo/hook] MethodHook 安装失败：%s", error.c_str());
      return false;
    }
    st = kibo::MH_EnableHook(method);
    if (st != kibo::MH_OK) {
      kibo::MH_RemoveHook(method);
      *original = nullptr;
      Status(st, "Enable method hook", error);
      SetCoverage(false, error);
      LOGE("[Kibo/hook] MethodHook 安装失败：%s", error.c_str());
      return false;
    }
    method_ = method;
    method_info_ = method_info;
    detour_ = detour;
    original_ = *original;
    active_ = true;
    enabled_.store(true, std::memory_order_release);
    hits_.store(0, std::memory_order_relaxed);
    SetCoverage(true, {});
    LOGI("[Kibo/hook] MethodHook 已装 target=%p trampoline=%p method_info=%p",
         method, *original, method_info);
    return true;
  } catch (...) {
    // 不让任何异常逃出去（调用方在游戏线程/菜单线程上）。
    error = "Method hook install threw";
    SetCoverage(false, error);
    LOGE("[Kibo/hook] MethodHook 安装异常：%s", error.c_str());
    return false;
  }
}

// PC MethodHook::Disable 的 AOT 分支：只停用，保留 trampoline，
// 这样已经在 detour 里的线程仍能安全转发原函数。
bool MethodHook::Disable(std::string& error) {
  error.clear();
  try {
    if (method_ == nullptr || !active_) {
      enabled_.store(false, std::memory_order_release);
      return true;
    }
    active_ = false;
    const kibo::MH_STATUS st = kibo::MH_DisableHook(method_);
    if (st != kibo::MH_OK && st != kibo::MH_ERROR_DISABLED) {
      Status(st, "Disable method hook", error);
      SetCoverage(false, error);
      LOGE("[Kibo/hook] MethodHook 停用失败：%s", error.c_str());
      return false;
    }
    enabled_.store(false, std::memory_order_release);
    return true;
  } catch (...) {
    error = "Method hook disable threw";
    SetCoverage(false, error);
    LOGE("[Kibo/hook] MethodHook 停用异常：%s", error.c_str());
    return false;
  }
}

bool MethodHook::Remove(std::string& error) {
  if (!Disable(error)) return false;
  try {
    if (method_ == nullptr) return true;
    const kibo::MH_STATUS st = kibo::MH_RemoveHook(method_);
    if (st != kibo::MH_OK) {
      Status(st, "Remove method hook", error);
      SetCoverage(false, error);
      LOGE("[Kibo/hook] MethodHook 移除失败：%s", error.c_str());
      return false;
    }
    LOGI("[Kibo/hook] MethodHook 已移除 target=%p（命中 n=%llu）", method_,
         static_cast<unsigned long long>(Hits()));
    method_ = nullptr;
    method_info_ = nullptr;
    detour_ = nullptr;
    original_ = nullptr;
    active_ = false;
    enabled_.store(false, std::memory_order_release);
    SetCoverage(true, {});
    return true;
  } catch (...) {
    error = "Method hook remove threw";
    SetCoverage(false, error);
    LOGE("[Kibo/hook] MethodHook 移除异常：%s", error.c_str());
    return false;
  }
}

}  // namespace hook
}  // namespace kibo
