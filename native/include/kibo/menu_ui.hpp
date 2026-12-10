// Kibo 菜单渲染接口（Lead 定，apk 与 menuimpl 共用；签名不要改）
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "kibo/menu.hpp"   // MenuModel / Page / Tab / Section / Control

namespace kibo {

// 菜单运行期状态（由渲染器维护，宿主负责持久化可选字段）
struct MenuState {
  int page = 0;                       // 当前页 index
  std::vector<int> tab;               // 每页当前 tab index
  float scale = 1.0f;                 // 0.8 ~ 1.6
  float x = 40.f, y = 60.f;           // 悬浮窗左上角（px）
  bool collapsed = false;
  bool dirty = false;                 // 需要持久化时置 true
  bool request_close = false;         // 渲染器请求关闭悬浮窗
};

// 一次性初始化：主题、中文字体（字体路径由宿主传入，NULL 用系统默认）
void MenuUiInit(const char* font_path);

// 带菜单模型的初始化：字形范围从 MenuModel 的 label/unit 动态收集（推荐用这个）
void MenuUiInitWithModel(const MenuModel& model, const char* font_path);

// 字体诊断（供宿主画 FONT FAIL 横幅 / 日志）
const char* MenuUiFontPath();      // 实际使用的字体路径（空 = 未加载成功）
int MenuUiFontGlyphsFound();       // 菜单文案里能在该字体中找到的字符数
int MenuUiFontGlyphsNeeded();      // 菜单文案里需要的非 ASCII 字符数
const char* MenuUiFontError();     // 非空 = FONT FAIL 描述（ASCII）

// 每帧调用：必须在 ImGui::NewFrame() 之后、ImGui::Render() 之前。
// 内部自行 ImGui::SetNextWindowPos/Size + Begin/End()；不支持鼠标时用触摸座标驱动。
void MenuUiFrame(MenuModel& model, MenuState& state);

// 触摸转发（可选）：action 用 ImGui::ImGuiInputSource 无关的简单约定，
// 0=down 1=move 2=up，x/y 为像素坐标。返回 true 表示菜单消费了该事件。
bool MenuUiTouch(int action, float x, float y);

// 哪些控件在游戏进程里已接入（逗号分隔的控件 id，来自游戏侧 RVA 表 + 功能注册）。
// 不在列表里的控件显示"未接入"。
// 后端（游戏进程）把数值回传到悬浮窗：例如读取坐标后更新 X/Y/Z 滑块
void MenuUiSetNumber(const char* id, double value);
// 动态下拉选项：csv = "value|label;value|label;…"（来自游戏进程，如宿舍换装）
void MenuUiSetComboOptions(const char* id, const char* csv);
// 文本输入：菜单只发请求，由宿主弹系统输入法；结果用 MenuUiApplyText 回填
const char* MenuUiPollTextRequest();  // "控件id\n当前值"，没有请求返回 nullptr
void MenuUiApplyText(const char* id, const char* text);
// 配置保存/读取（文本行格式；读取后会通过 change 队列把状态下发给游戏）
bool MenuUiSaveConfig(const char* path);
bool MenuUiLoadConfig(const char* path);
void MenuUiReapplyAll();  // 重连后把已开的开关/数值重新下发
void MenuUiSetAvailableCsv(const char* csv);

// 控件变更回调：type 0=toggle 1=数值 2=文本；text 仅 type=2 时有效。
// 宿主（悬浮窗）负责把变更转成 IPC 命令发给游戏进程。
using MenuChangeCallback = void (*)(const char* id, int type, double value, const char* text);
void MenuUiSetChangeCallback(MenuChangeCallback cb);

// ---------------------------------------------------------------- 宿主窗口同步
// 悬浮窗不再是 MATCH_PARENT 全屏窗口：窗口尺寸/位置跟随"当前可见内容"
// （菜单 = 菜单矩形，小球 = 小球矩形，隐藏 = removeView）。宿主每帧/变化时读
// MenuUiGetRect() 并用它 updateViewLayout，菜单外的触摸才能透传给游戏。
// 屏幕像素尺寸（含系统栏；菜单用它在屏内夹位置，宿主启动时传一次、转屏再传）。
void MenuUiSetScreenSize(int width, int height);
// 宿主当前可见模式：0=隐藏 1=菜单 2=小球（决定 MenuUiGetRect 返回的 mode/矩形）。
void MenuUiSetVisibleMode(int mode);
// 同步 MenuState 位姿：宿主 nativeSetState 解析后立即调用，保证首帧前 MenuUiGetRect 就正确。
void MenuUiSetStateHint(float x, float y, float scale);
// 小球矩形（屏幕像素坐标）；mode=2 时 MenuUiGetRect 原样返回。
void MenuUiSetBallRect(int x, int y, int width, int height);
// 当前可见内容矩形（屏幕像素坐标）。mode: 0=隐藏 1=菜单 2=小球；隐藏时 x/y/w/h=0。
// 参数可为 nullptr；返回 false 表示菜单模型尚未初始化（调用方忽略本帧即可）。
bool MenuUiGetRect(int* x, int* y, int* w, int* h, int* mode);

}  // namespace kibo