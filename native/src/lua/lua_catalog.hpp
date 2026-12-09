// Kibo lua_catalog.json 的解析与运行时（模块加载 / 菜单控件 / 周期 tick）。
//
// catalog 结构（schemaVersion=1）：
//   modules:   10 个 Lua 模块 {name, initialize, apply, stop, dependencies, gate}
//   features:  58 个菜单控件 {id, kind(toggle|number|integer|action), backend,
//              key, default, module, command?, executeSource?, gate}
//   schedules: 9 个周期任务 {id, module, tick, enabled/enabledAny, intervalMs, ...}
//
// 运行方式：bridge 在 Lua 线程每次 lua_pcallk 命中时调 OnLuaThreadTick()，
// 每次最多执行一件事（加载一个模块 / 应用一个脏模块 / 跑一个到期 schedule），
// 全部通过 detail::ExecChunkOnLuaThread 在游戏 Lua 环境里执行。菜单线程只改值
// （SetValue）或排动作（RunAction），不直接碰 Lua。
//
// 与 Kibo（PC）src/application.cpp 的对应：
//   InitializeLua -> OnLuaThreadTick 的「模块加载」段（失败 1s 重试，依赖未就绪跳过）
//   Apply         -> 「模块首次 apply」+「菜单值变更重跑 apply」
//   TickLua       -> 「周期任务」段（enabled/enabledAny/sleepWhenIdle/wakeSchedules/
//                    maxConsecutiveErrors/retryBackoffMs/resultAction）
//   Action        -> RunAction（动作前 Reset/WakeModuleSchedules）
#pragma once

#include <string>

#include "lua/lua_api.hpp"

namespace kibo {
namespace lua {
namespace catalog {

// bridge 在 Lua 线程（pcallk 命中）调用：推进初始化 / apply / schedule。
void OnLuaThreadTick(LuaState* L);

// 载入 Kibo lua_catalog.json；json 为空时用内嵌版本（assets/lua 编进来的那份）。
bool LoadFromJson(const char* json_or_null);

// 所有 initialize=true 的模块都已加载成功（离线自检/诊断用）。
// 注意：菜单"已接入"不是等这个——按 Kibo RefreshAvailability，模块一加载成功，
// 它下面的控件就开始上报可用（RegisteredControlsJson）。
bool Ready();

// 菜单值变更（toggle/number/integer），任意线程；立即返回，下一次 Lua 线程执行 apply。
// 返回 false 表示该 id 不是 catalog 里的 Lua 控件（调用方继续兜底/告警）。
bool SetValue(const char* control_id, double value);

// 菜单文本类（catalog 目前没有 text 控件，保留接口）。
bool SetText(const char* control_id, const char* text);

// 菜单动作（action 类），任意线程：排进注入队列，下一次 pcallk 命中执行。
bool RunAction(const char* control_id);

// 已注册（模块加载成功）的控件；菜单可用性用。
bool ControlRegistered(const char* control_id);
std::string RegisteredControlsJson();

// 诊断：已加载模块 / 失败模块 / 注册数 / 最近错误。
std::string StatusJson();

}  // namespace catalog
}  // namespace lua
}  // namespace kibo
