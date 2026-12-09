// libxlua.so 的 Lua C API 解析（内部头，只给 lua_bridge 与离线自检用）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace kibo {
namespace lua {

using LuaState = void;

// 只取桥需要的 Lua 5.3 API（xLua 实测：Lua 5.3.5）。
struct LuaApi {
  void* handle = nullptr;
  std::string path;
  std::string version;

  int (*loadstring)(LuaState*, const char*) = nullptr;
  int (*loadbufferx)(LuaState*, const char*, size_t, const char*, const char*) = nullptr;
  int (*pcallk)(LuaState*, int, int, int, intptr_t, void*) = nullptr;
  int (*pcall)(LuaState*, int, int, int) = nullptr;
  int (*gettop)(LuaState*) = nullptr;
  void (*settop)(LuaState*, int) = nullptr;
  const char* (*tolstring)(LuaState*, int, size_t*) = nullptr;
  int (*type)(LuaState*, int) = nullptr;
  const char* (*type_name)(LuaState*, int) = nullptr;
  int (*toboolean)(LuaState*, int) = nullptr;

  // 仅离线自检用（在测试进程里自己 new 一个 state 触发 pcallk）
  LuaState* (*newstate)() = nullptr;
  void (*close)(LuaState*) = nullptr;
  void (*openlibs)(LuaState*) = nullptr;
};

// 全局单例；未解析成功时 handle 为空。
LuaApi& Api();

// 尝试解析（幂等、可重复调用）：先 dlopen("libxlua.so", RTLD_NOLOAD)，失败再
// /proc/self/maps 找已加载路径，最后按 soname 真加载。成功返回 true。
// 失败不缓存失败（轮询可重试），日志只打一次。
bool ResolveApi();

// 解析失败原因（给 Status / 日志用）。
const char* ResolveError();

}  // namespace lua
}  // namespace kibo
