// lua_bridge <-> lua_catalog 内部接口（不属于对外 API）。
#pragma once

#include <string>

#include "lua/lua_api.hpp"

namespace kibo {
namespace lua {
namespace detail {

// 在 Lua 线程（pcallk 命中线程）执行一段 chunk；内部带防重入门闩。
// 返回：0 = 当前已在注入（放弃），1 = 执行且 Lua 成功，2 = 执行但 Lua 报错。
int ExecChunkOnLuaThread(LuaState* L, const std::string& chunk, std::string* result);

// 任意线程：把 chunk 排进注入队列，下一次 pcallk 命中时在 Lua 线程执行。
// tag 非空时，执行完会在 logcat 打一行 "lua: control <tag> ok/failed: <结果>"
// （菜单动作诊断用，对应 docs/lua-bridge.md 的 control 日志约定）。
void EnqueueChunk(const std::string& chunk, const std::string& tag = std::string());

// hook 已装好且已 armed。
bool Armed();

}  // namespace detail
}  // namespace lua
}  // namespace kibo
