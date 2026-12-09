// JNI 桥与 GL 渲染共享的全局状态（apk 维护）
#pragma once

#include <android/native_window.h>

#include <string>

#include "kibo/menu.hpp"
#include "kibo/menu_ui.hpp"

namespace kibo {
namespace overlay {

extern MenuModel g_model;
extern MenuState g_state;
extern std::string g_font_path;  // /system/fonts/... 由 Java 传入

// 解析 assets/menu.json；失败回落 BuildPlaceholder()。返回页数。
int InitMenuFromJson(const std::string& text);

// EGL + ImGui(GLES3) + kibo::MenuUiInit
bool InitGl(ANativeWindow* window, int width, int height, const char* font_path);
void ResizeGl(int width, int height);
// 渲染一帧，返回 1 表示菜单请求关闭悬浮窗
int RenderFrame();
void ReleaseGl();
void ShutdownGl();

void QueueTouch(int action, float x, float y);

// 状态串（SharedPreferences 持久化用）
std::string StateToString();
void StateFromString(const std::string& s);

// 目标进程只读探测：libil2cpp 基址 + dlsym 探测清单
std::string ProbeReport();

}  // namespace overlay
}  // namespace kibo
