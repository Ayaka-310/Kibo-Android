// lua_bridge 内部诊断接口（不属于对外 API，自检/状态用）。
#pragma once

#include <cstdint>

namespace kibo {
namespace lua {
namespace bridge {

// 当前是否正在注入执行 chunk（回调/防递归用）。
bool Injecting();
// 最近一次见到的主 lua_State（0 = 还没抓到）。
uintptr_t MainState();
// 累计 lua_pcallk/lua_pcall 命中数。
uint64_t PcallHits();

}  // namespace bridge
}  // namespace lua
}  // namespace kibo
