// 剧情（story）+ 时间预设（utility.timeMinutes.preset.*）功能的对外接口（游戏进程 native 宿主用）。
//
// 逐行移植自 PC Kibo：
//   /storage/emulated/0/Kibo-main/src/features/story.cpp          （剧情跳过/速度/自动播放/自动选对话/
//                                                                 连续跳过/停止/脱困/解锁/跳过动画）
//   /storage/emulated/0/Kibo-main/src/features/story_catalog.json （控件 id / 类型 / 默认值）
//   /storage/emulated/0/Kibo-main/src/menu_draw.inl:443,246       （app.storyFocus 剧情专注）
//   /storage/emulated/0/Kibo-main/src/menu_draw.inl:676-688       （时间预设按钮 = 写
//                                                                  utility.timeMinutes + utility.lockTime）
//   /storage/emulated/0/Kibo-main/src/features/lua_catalog.json:702-731
//                                                                 （utilities.applyEnv 的 time 分支：
//                                                                  GameTime.SetTimeOfDayTickFactor(0)
//                                                                  + GameTime.SetVirTimeWithMinute(m)）
// 名字依据：Android dump.cs（/storage/emulated/0/蓝原/com.manjuu.promilia/dump.cs）逐条用
// tools/rvadb/dump.py 核对过 RVA/字段 offset；枚举常量见 docs/features/story.md。
//
// 线程模型（与 features/world/common.hpp 一致）：
//   - TickGameThread()  必须在 Unity 游戏线程调用（宿主 Present 回调 / RunFrameTicks）：
//                       解析名字 → 排空命令队列 → 剧情 / 时间分帧。
//   - Tick()            150ms 后台驱动线程入口：只做"确保名字已解析"；所有剧情操作都要读写
//                       托管对象，绝不能在后台线程做，真正的分帧靠 TickGameThread()。
//   - SetValue/SetText/Action  任意线程可调用：只入队，真正执行在下一次 TickGameThread()。
//   - Available/Reason  不调用游戏方法、不触发名字解析，任意线程可调用。
//
// 控件 id 与 spec/menu.json 完全一致；未注册的 id 菜单显示"未接入"。
#pragma once

#include <string>

namespace kibo {
namespace story {

// 静态构造里已自动执行；重复调用无副作用（注册控件可用性回调，不调用游戏方法）。
void RegisterFeatures();
// 名字层（RVA 表 / il2cpp API）就绪后调用：重新解析名字并重新注册可用性（幂等）。
void Refresh();

bool SetValue(const char* control_id, double value, std::string* error);
bool SetText(const char* control_id, const char* text, std::string* error);
bool Action(const char* control_id, std::string* error);
bool Available(const char* control_id);
// 控件不可用的具体原因（名字缺失 / 模块未就绪），用于日志定位；任意线程可调用。
const char* Reason(const char* control_id);

void Tick();
void TickGameThread();

// app.storyFocus 当前值（PC application.cpp:583 GateAllows：gate=focus 的功能在剧情专注
// 开启时不生效；其它模块可用它做门控）。
bool StoryFocus();

// 本模块接管的全部控件 id（nullptr 结尾）。Lead 集成时可遍历它填
// dispatch.cpp RebuildAvailableJsonLocked 的 id 表。
const char* const* ControlIds();

// ---------------------------------------------------------------- 游戏内时间
// PC src/features/lua_catalog.json utilities.applyEnv 的 time 分支等价（GameTime 静态方法）：
//   JumpGameTimeMinutes  一次性把虚拟时间拨到 minutes（SetVirTimeWithMinute(m)，0..1439）
//   Hold/Release         锁时间：备份 SetTimeOfDayTickFactor 原值并写 0，期间每 1.5s 复写；
//                        PC 由 utility.lockTime 控件驱动，留给其它模块复用。
// 时间预设按钮本身只做"转发 Lua 控件 + 立即 Jump"，不启用锁（见 docs/features/story.md）。
bool JumpGameTimeMinutes(int minutes);
bool HoldGameTimeMinutes(int minutes);
void ReleaseGameTimeHold();
bool TimeHoldActive();

}  // namespace story
}  // namespace kibo
