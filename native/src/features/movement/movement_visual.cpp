// 视觉页（Kibo menu_draw.inl 第 3 页 / movement.cpp 可视化部分）
//   帧率：fpsUnlock / targetFps / unlimitedFps   ← Application.set_targetFrameRate + QualitySettings.vSyncCount
//   视野：fov / fovValue                         ← Camera.get/set_fieldOfView (+ 物理相机 sensorSize/focalLength)
//   去虚化：noFade                               ← RendererSetterExtension.AZSetFade(3/4 参数) hook
//   界面：hideUi                                 ← CameraManager.uiCamera.cullingMask + WorldHudManager.SetAllVisible
//   自定义 UID：customUid / customUidText         ← 缺 managed string/数组/GC 句柄 API，注册不可用
//   续上：esp* 属 M4，不在此文件实现
//
// ABI 约定（与 PC 对齐）：
//   * 所有游戏方法调用都经 CallR / CallVoid：IL2CPP 方法体尾部恒有隐藏 MethodInfo*，
//     用 game::MethodInfoForPointer 反查真实 MethodInfo；实例方法第一个参数传 this。
//   * 字段偏移一律来自 Field()，查不到就不写。
//   * hook 安装时机与目标函数照 PC：FOV 在「启用 FOV」时装 set_fieldOfView；去虚化在
//     「启用去虚化」时装两个 AZSetFade 重载；帧率/隐藏 UI 无 hook，靠 250ms 重放（同 PC）。
#include <atomic>
#include <cmath>
#include <cstring>

#include "features/movement/common.hpp"
#include "features/world/common.hpp"
#include "log.hpp"

namespace kibo {
namespace features {
namespace movement {
namespace visual {
namespace {

// ---------------------------------------------------------------- 名字
constexpr const char* kAppGetFps = "UnityEngine.Application::get_targetFrameRate";
constexpr const char* kAppSetFps = "UnityEngine.Application::set_targetFrameRate";
constexpr const char* kVsyncGet = "UnityEngine.QualitySettings::get_vSyncCount";
constexpr const char* kVsyncSet = "UnityEngine.QualitySettings::set_vSyncCount";

constexpr const char* kCameraMain = "UnityEngine.Camera::get_main";
constexpr const char* kCameraGetFov = "UnityEngine.Camera::get_fieldOfView";
constexpr const char* kCameraSetFov = "UnityEngine.Camera::set_fieldOfView";
constexpr const char* kCameraPhysical = "UnityEngine.Camera::get_usePhysicalProperties";
constexpr const char* kCameraSensor = "UnityEngine.Camera::get_sensorSize";
constexpr const char* kCameraGetFocal = "UnityEngine.Camera::get_focalLength";
constexpr const char* kCameraSetFocal = "UnityEngine.Camera::set_focalLength";

constexpr const char* kFade3 = "Lens.Gameplay.Managers.RendererSetterExtension::AZSetFade";
constexpr const char* kFade4 = "Lens.Gameplay.Managers.RendererSetterExtension::AZSetFade";

constexpr const char* kUiCamera = "Lens.Framework.Managers.CameraManager::get_uiCamera";
constexpr const char* kCameraGetMask = "UnityEngine.Camera::get_cullingMask";
constexpr const char* kCameraSetMask = "UnityEngine.Camera::set_cullingMask";
constexpr const char* kWorldHud = "Lens.Gameplay.Modules.Azur.AzurWorld::get_HUDMgr";
constexpr const char* kHudVisible =
    "Lens.Gameplay.Modules.Azur.WorldHud.WorldHudManager::SetAllVisible";
constexpr const char* kHideUiReason = "KiboHideUI";  // PC 传的隐藏原因字符串，保持一致

// ---------------------------------------------------------------- 帧率（fpsUnlock / targetFps / unlimitedFps）
// PC: ApplyFps / RestoreFps —— 目标 = unlimited ? -1 : targetFps，同时 vSyncCount=0；
// 首次应用时记住原值，关闭时写回。
std::atomic<bool> g_fps_on{false};
std::atomic<int> g_fps_target{120};        // movement_catalog.json 默认 120
std::atomic<bool> g_fps_unlimited{true};   // movement_catalog.json 默认 true
bool g_fps_saved = false;
int g_fps_previous = 0;
int g_vsync_previous = 0;

bool ApplyFps() {
  void* get_fn = Method(kAppGetFps, 0);
  void* set_fn = Method(kAppSetFps, 1);
  void* vsync_get = Method(kVsyncGet, 0);
  void* vsync_set = Method(kVsyncSet, 1);
  if (get_fn == nullptr || set_fn == nullptr || vsync_get == nullptr || vsync_set == nullptr) {
    return false;
  }
  if (!g_fps_saved) {
    g_fps_previous = CallR<int>(get_fn);       // 静态方法
    g_vsync_previous = CallR<int>(vsync_get);  // 静态方法
    g_fps_saved = true;
    LOGI("[Kibo/movement] 帧率：原值 target=%d vsync=%d 已保存", g_fps_previous, g_vsync_previous);
  }
  const int target = g_fps_unlimited.load() ? -1 : g_fps_target.load();
  CallVoid(set_fn, target);
  CallVoid(vsync_set, 0);
  return true;
}

void RestoreFps() {
  if (!g_fps_saved) return;
  if (void* set_fn = Method(kAppSetFps, 1)) CallVoid(set_fn, g_fps_previous);
  if (void* vsync_set = Method(kVsyncSet, 1)) CallVoid(vsync_set, g_vsync_previous);
  g_fps_saved = false;
}

// ---------------------------------------------------------------- FOV（fov / fovValue）
// 与 PC 一致：hook set_fieldOfView，游戏每帧写回原值时改写成目标值（只改主相机）。
// PC 的 detour 用 MatchesMethod 保证只拦 Camera.set_fieldOfView；这里 hook 的正是该方法，
// 再加 self == 目标相机 的地址比较。
using FovSetterFn = void (*)(void* self, float value, void* method_info);
FovSetterFn g_original_fov = nullptr;
std::atomic<bool> g_fov_hook_installed{false};
std::atomic<bool> g_fov_on{false};
std::atomic<bool> g_fov_override{false};
std::atomic<float> g_fov_value{80.0f};      // movement_catalog.json 默认 80
std::atomic<float> g_desired_fov{80.0f};
std::atomic<void*> g_fov_target{nullptr};
// 只做地址身份比较，不解引用（无 GC 句柄 API；主相机随场景存活，恢复前会先比对当前主相机）。
void* g_fov_camera = nullptr;
bool g_fov_saved = false;
bool g_physical_camera = false;
float g_previous_fov = 0.0f;
float g_previous_focal = 0.0f;

void FovDetour(void* self, float value, void* method_info) {
  if (g_fov_override.load(std::memory_order_relaxed) &&
      self == g_fov_target.load(std::memory_order_relaxed)) {
    value = g_desired_fov.load(std::memory_order_relaxed);
  }
  if (g_original_fov) g_original_fov(self, value, method_info);
}

void RestoreFov() {
  g_fov_override.store(false);
  g_fov_target.store(nullptr);
  if (g_fov_saved && g_fov_camera != nullptr) {
    void* camera = nullptr;
    if (void* get_main = Method(kCameraMain, 0)) camera = CallR<void*>(get_main);
    // 只有在当前主相机仍是当初被改的那台时才写回，避免碰已回收的对象。
    if (camera != nullptr && camera == g_fov_camera) {
      if (void* set_fov = Method(kCameraSetFov, 1)) CallVoid(set_fov, camera, g_previous_fov);
      if (g_physical_camera) {
        if (void* set_focal = Method(kCameraSetFocal, 1)) {
          CallVoid(set_focal, camera, g_previous_focal);
        }
      }
    }
  }
  g_fov_saved = false;
  g_fov_camera = nullptr;
  g_physical_camera = false;
}

bool ApplyFov() {
  void* get_main = Method(kCameraMain, 0);
  void* get_fov = Method(kCameraGetFov, 0);
  void* set_fov = Method(kCameraSetFov, 1);
  if (get_main == nullptr || get_fov == nullptr || set_fov == nullptr) return false;
  void* camera = CallR<void*>(get_main);
  if (camera == nullptr) return LogFailOnce("fov:camera", "主相机不可用，FOV 覆盖暂不生效");

  // PC: 先确保 hook 装上（失败则整个功能失败，菜单显示未接入）。
  if (!g_fov_hook_installed.load(std::memory_order_relaxed)) {
    if (!InstallHook(set_fov, reinterpret_cast<void*>(&FovDetour),
                     reinterpret_cast<void**>(&g_original_fov), "fov:setter")) {
      return false;
    }
    g_fov_hook_installed.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] FOV hook：UnityEngine.Camera.set_fieldOfView 已装上");
  }
  if (camera != g_fov_camera) {
    // PC: 切相机时先 RestoreFov()（旧相机还活着就写回原值），再记录新相机原值。
    RestoreFov();
    g_previous_fov = CallR<float>(get_fov, camera);
    g_physical_camera = false;
    g_previous_focal = 0.0f;
    if (void* physical = Method(kCameraPhysical, 0)) {
      g_physical_camera = CallR<bool>(physical, camera);
    }
    if (g_physical_camera) {
      if (void* get_focal = Method(kCameraGetFocal, 0)) {
        g_previous_focal = CallR<float>(get_focal, camera);
      }
    }
    g_fov_camera = camera;
    g_fov_saved = true;
    LOGI("[Kibo/movement] FOV：主相机切换，原值 fov=%.2f 物理相机=%d 原焦距=%.2f",
         g_previous_fov, g_physical_camera ? 1 : 0, g_previous_focal);
  }
  const float value = g_fov_value.load();
  g_desired_fov.store(value);
  g_fov_target.store(camera);
  g_fov_override.store(true);
  CallVoid(set_fov, camera, value);
  if (g_physical_camera) {
    void* get_sensor = Method(kCameraSensor, 0);
    void* set_focal = Method(kCameraSetFocal, 1);
    if (get_sensor && set_focal) {
      const Vec2 sensor = CallR<Vec2>(get_sensor, camera);
      // PC: focal = sensorSize.y / (2 * tan(fov / 2))，0.008726646259971648 = pi/360
      const float focal = sensor.y / (2.0f * std::tan(value * 0.008726646259971648f));
      if (std::isfinite(focal) && focal > 0.0f) {
        CallVoid(set_focal, camera, focal);
      }
    }
  }
  return true;
}

// ---------------------------------------------------------------- 去虚化（noFade）
// PC: hook RendererSetterExtension.AZSetFade 的 3 参/4 参重载；fade<1 且 layer∈{9,23} 时
// 顶到 1。AZSetFade 返回 SetterHandle<ERenderLayer>（dump：long tokenId + ERenderLayer +
// ESetterStatus = 16 字节）；arm64 上 16 字节结构用 x0/x1 返回，所以这里按值返回，
// 不需要 x64 那种隐藏返回值指针。
struct SetterHandle {
  std::uint64_t token;
  std::uint32_t layer;
  std::uint32_t status;
};
static_assert(sizeof(SetterHandle) == 16, "AZSetFade 返回结构必须是 16 字节");

using Fade3Fn = SetterHandle (*)(void* renderer, float value, int layer, void* method_info);
using Fade4Fn = SetterHandle (*)(void* renderer, float value, int layer, int index, void* method_info);
Fade3Fn g_original_fade3 = nullptr;
Fade4Fn g_original_fade4 = nullptr;
std::atomic<bool> g_fade3_hook{false};
std::atomic<bool> g_fade4_hook{false};
std::atomic<bool> g_prevent_fade{false};

bool ShouldForceOpaque(float value, int layer) {
  // PC: 只在 layer 9 / 23（角色与坐骑层）把 <1 的 fade 顶到 1。
  return g_prevent_fade.load(std::memory_order_relaxed) && value < 1.0f &&
         (layer == 9 || layer == 23);
}

SetterHandle Fade3Detour(void* renderer, float value, int layer, void* method_info) {
  if (ShouldForceOpaque(value, layer)) value = 1.0f;
  return g_original_fade3 ? g_original_fade3(renderer, value, layer, method_info) : SetterHandle{};
}

SetterHandle Fade4Detour(void* renderer, float value, int layer, int index, void* method_info) {
  if (ShouldForceOpaque(value, layer)) value = 1.0f;
  return g_original_fade4 ? g_original_fade4(renderer, value, layer, index, method_info)
                          : SetterHandle{};
}

bool EnableNoFadeHooks() {
  void* fade3 = Method(kFade3, 3);
  void* fade4 = Method(kFade4, 4);
  if (fade3 == nullptr || fade4 == nullptr) return false;
  if (!g_fade3_hook.load(std::memory_order_relaxed)) {
    if (!InstallHook(fade3, reinterpret_cast<void*>(&Fade3Detour),
                     reinterpret_cast<void**>(&g_original_fade3), "nofade:fade3")) {
      return false;
    }
    g_fade3_hook.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] 去虚化 hook：AZSetFade(3 参) 已装上");
  }
  if (!g_fade4_hook.load(std::memory_order_relaxed)) {
    if (!InstallHook(fade4, reinterpret_cast<void*>(&Fade4Detour),
                     reinterpret_cast<void**>(&g_original_fade4), "nofade:fade4")) {
      return false;
    }
    g_fade4_hook.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] 去虚化 hook：AZSetFade(4 参) 已装上");
  }
  return true;
}

// ---------------------------------------------------------------- 隐藏 UI（hideUi）
// PC ApplyUi / RestoreUi 两半都做：
//   1) CameraManager.uiCamera.cullingMask = 0；
//   2) WorldHudManager.SetAllVisible(false, "KiboHideUI")（第二参是 managed string，
//      用 world 模块的 MakeString 生成：System.String.CreateStringFromEncoding/Encoding.UTF8）。
std::atomic<bool> g_hide_ui_on{false};
void* g_ui_camera = nullptr;
int g_previous_mask = 0;
bool g_mask_saved = false;
void* g_hud = nullptr;
bool g_hud_hidden = false;

// 取当前 WorldHudManager（静态 AzurWorld.get_HUDMgr）。
void* CurrentHud() {
  void* get_hud = Method(kWorldHud, 0);
  return get_hud != nullptr ? CallR<void*>(get_hud) : nullptr;
}

// PC: WorldHudManager.SetAllVisible(bool visible, System.String reason)
bool HudSetVisible(void* hud, bool visible) {
  void* set_visible = Method(kHudVisible, 2);
  if (hud == nullptr || set_visible == nullptr) return false;
  if (!kibo::world::CanMakeString()) {
    return LogFailOnce("hideui:nostring",
                       "隐藏 UI：缺 System.String.CreateStringFromEncoding/Encoding.UTF8，HUD 那半不生效（只遮 UI 相机）");
  }
  void* reason = kibo::world::MakeString(kHideUiReason);
  if (reason == nullptr) return false;
  CallVoid(set_visible, hud, visible, reason);
  return true;
}

bool ApplyHideUi() {
  void* get_ui = Method(kUiCamera, 0);
  void* get_mask = Method(kCameraGetMask, 0);
  void* set_mask = Method(kCameraSetMask, 1);
  if (get_ui == nullptr || get_mask == nullptr || set_mask == nullptr) return false;
  void* camera = CallR<void*>(get_ui);
  if (camera == nullptr) return LogFailOnce("hideui:camera", "UI 相机不可用，隐藏 UI 暂不生效");
  if (camera != g_ui_camera) {
    g_ui_camera = camera;
    g_previous_mask = CallR<int>(get_mask, camera);
    g_mask_saved = true;
    LOGI("[Kibo/movement] 隐藏 UI：UI 相机切换，原 cullingMask=0x%x 已保存", g_previous_mask);
  }
  CallVoid(set_mask, camera, 0);
  // HUD 半段（同 PC：HUD 实例变化时先恢复旧实例，再对新实例隐藏一次）。
  void* hud = CurrentHud();
  if (hud != g_hud) {
    if (g_hud_hidden && g_hud != nullptr) HudSetVisible(g_hud, true);
    g_hud_hidden = false;
    g_hud = hud;
  }
  if (g_hud != nullptr && !g_hud_hidden && HudSetVisible(g_hud, false)) {
    g_hud_hidden = true;
    LOGI("[Kibo/movement] 隐藏 UI：WorldHudManager.SetAllVisible(false, \"%s\") 已调用", kHideUiReason);
  }
  return true;
}

void RestoreHideUi() {
  if (g_mask_saved && g_ui_camera != nullptr) {
    void* camera = nullptr;
    if (void* get_ui = Method(kUiCamera, 0)) camera = CallR<void*>(get_ui);
    if (camera != nullptr && camera == g_ui_camera) {
      if (void* set_mask = Method(kCameraSetMask, 1)) CallVoid(set_mask, camera, g_previous_mask);
    }
  }
  if (g_hud_hidden && g_hud != nullptr) HudSetVisible(g_hud, true);
  g_hud_hidden = false;
  g_hud = nullptr;
  g_mask_saved = false;
  g_ui_camera = nullptr;
}

}  // namespace

// ---------------------------------------------------------------- 可用性（PC group() 的等价物）
bool AvailableFps() {
  return CheckNeeds("movement.fpsUnlock",
                    {{kAppGetFps, 0}, {kAppSetFps, 1}, {kVsyncGet, 0}, {kVsyncSet, 1}});
}

bool AvailableFov() {
  return CheckNeeds("movement.fov", {{kCameraMain, 0},
                                     {kCameraGetFov, 0},
                                     {kCameraSetFov, 1},
                                     {kCameraPhysical, 0},
                                     {kCameraSensor, 0},
                                     {kCameraGetFocal, 0},
                                     {kCameraSetFocal, 1}});
}

bool AvailableNoFade() {
  return CheckNeeds("movement.noFade", {{kFade3, 3}, {kFade4, 4}});
}

// PC group({"hideUi"},{"ui.camera","camera.getMask","camera.mask","world.hud","hud.visible"})
bool AvailableHideUi() {
  return CheckNeeds("movement.hideUi", {{kUiCamera, 0},
                                       {kCameraGetMask, 0},
                                       {kCameraSetMask, 1},
                                       {kWorldHud, 0},
                                       {kHudVisible, 2}});
}

// ---------------------------------------------------------------- 控件
bool SetFpsUnlock(bool on) {
  if (on) {
    if (!AvailableFps()) return false;
    if (!ApplyFps()) return false;
    g_fps_on.store(true);
    return true;
  }
  g_fps_on.store(false);
  RestoreFps();
  return true;
}

bool SetTargetFps(int value) {
  if (value < 30 || value > 360) return LogFailOnce("fps:target:range", "帧率上限必须在 30..360");
  g_fps_target.store(value);
  if (g_fps_on.load()) ApplyFps();
  return true;
}

bool SetUnlimitedFps(bool on) {
  g_fps_unlimited.store(on);
  if (g_fps_on.load()) ApplyFps();
  return true;
}

bool SetFovEnabled(bool on) {
  if (on) {
    if (!AvailableFov()) return false;
    if (!ApplyFov()) return false;
    g_fov_on.store(true);
    return true;
  }
  g_fov_on.store(false);
  RestoreFov();
  return true;
}

bool SetFovValue(float value) {
  if (!(value >= 10.0f && value <= 150.0f)) {
    return LogFailOnce("fov:range", "FOV 必须在 10..150");
  }
  g_fov_value.store(value);
  if (g_fov_on.load()) ApplyFov();
  return true;
}

bool SetNoFade(bool on) {
  if (on) {
    if (!AvailableNoFade()) return false;
    if (!EnableNoFadeHooks()) return false;
    g_prevent_fade.store(true);
    return true;
  }
  g_prevent_fade.store(false);
  return true;
}

bool SetHideUi(bool on) {
  if (on) {
    if (!AvailableHideUi()) return false;
    if (!ApplyHideUi()) return false;
    g_hide_ui_on.store(true);
    return true;
  }
  g_hide_ui_on.store(false);
  RestoreHideUi();
  return true;
}

// ---------------------------------------------------------------- 周期重放 / 恢复
// PC Tick(): FOV 每帧对齐；帧率 / 隐藏 UI 每 250ms 重放。
void TickVisual() {
  static std::uint64_t next_replay = 0;
  const std::uint64_t now = NowMs();
  if (now >= next_replay) {
    next_replay = now + 250;
    if (g_fps_on.load()) ApplyFps();
    if (g_hide_ui_on.load()) ApplyHideUi();
  }
  if (g_fov_on.load()) ApplyFov();
}

void RestoreAll() {
  g_fps_on.store(false);
  RestoreFps();
  g_fov_on.store(false);
  RestoreFov();
  g_prevent_fade.store(false);
  g_hide_ui_on.store(false);
  RestoreHideUi();
}

}  // namespace visual
}  // namespace movement
}  // namespace features
}  // namespace kibo
