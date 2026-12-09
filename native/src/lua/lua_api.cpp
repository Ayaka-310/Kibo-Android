// libxlua.so 解析：不加载第二份库，优先拿游戏已经加载的那一份。
#include "lua/lua_api.hpp"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include "log.hpp"

namespace kibo {
namespace lua {
namespace {

LuaApi g_api;
std::string g_err;
bool g_logged_fail = false;

template <typename T>
bool Sym(void* handle, const char* name, T* out) {
  void* p = dlsym(handle, name);
  memcpy(out, &p, sizeof(*out));
  return p != nullptr;
}

void* OpenNoLoad(const char* path) {
  if (!path || !*path) return nullptr;
  return dlopen(path, RTLD_NOW | RTLD_NOLOAD);
}

// 从 /proc/self/maps 找一个已加载的 libxlua.so 路径（排除 il2cpp）。
bool MapsPath(std::string* out) {
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return false;
  char line[2048];
  bool found = false;
  while (fgets(line, sizeof(line), f)) {
    if (!strstr(line, "libxlua.so") || strstr(line, "il2cpp")) continue;
    char* p = strchr(line, '/');
    if (!p) continue;
    std::string s(p);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    const size_t deleted = s.find(" (deleted)");
    if (deleted != std::string::npos) s.resize(deleted);
    if (s.find("libxlua.so") == std::string::npos) continue;
    *out = s;
    found = true;
    break;
  }
  fclose(f);
  return found;
}

// 解析 lua_version(L=nullptr) -> 503.000 这样的常量。
void ReadVersion(void* handle) {
  using VersionFn = const void* (*)(void*);
  VersionFn fn = nullptr;
  if (!Sym(handle, "lua_version", &fn) || !fn) return;
  const double* v = reinterpret_cast<const double*>(fn(nullptr));
  if (!v) return;
  char buf[32];
  snprintf(buf, sizeof(buf), "%.0f", *v);  // Lua 5.3 -> "503"
  g_api.version = buf;
}

bool FillApi(void* handle, const std::string& path) {
  std::string missing;
  auto need = [&](bool ok, const char* name) {
    if (!ok) {
      if (!missing.empty()) missing += ",";
      missing += name;
    }
  };
  need(Sym(handle, "luaL_loadstring", &g_api.loadstring), "luaL_loadstring");
  need(Sym(handle, "lua_pcallk", &g_api.pcallk), "lua_pcallk");
  need(Sym(handle, "lua_pcall", &g_api.pcall), "lua_pcall");
  need(Sym(handle, "lua_gettop", &g_api.gettop), "lua_gettop");
  need(Sym(handle, "lua_settop", &g_api.settop), "lua_settop");
  need(Sym(handle, "lua_tolstring", &g_api.tolstring), "lua_tolstring");
  need(Sym(handle, "lua_type", &g_api.type), "lua_type");
  need(Sym(handle, "lua_typename", &g_api.type_name), "lua_typename");
  // 可选（拿返回值的兜底/自检用）
  Sym(handle, "luaL_loadbufferx", &g_api.loadbufferx);
  Sym(handle, "lua_toboolean", &g_api.toboolean);
  Sym(handle, "luaL_newstate", &g_api.newstate);
  Sym(handle, "lua_close", &g_api.close);
  Sym(handle, "luaL_openlibs", &g_api.openlibs);
  // 桥的硬性要求：能加载/执行/读栈；pcallk 或 pcall 至少有一个
  if (!g_api.loadstring && !g_api.loadbufferx) missing += ",luaL_loadstring";
  if (!g_api.pcallk && !g_api.pcall) missing += ",lua_pcallk";
  if (!missing.empty()) {
    g_err = "缺少导出: " + missing;
    return false;
  }
  g_api.handle = handle;
  g_api.path = path;
  ReadVersion(handle);
  return true;
}

}  // namespace

LuaApi& Api() { return g_api; }

const char* ResolveError() { return g_err.c_str(); }

bool ResolveApi() {
  if (g_api.handle) return true;
  g_err.clear();

  void* handle = nullptr;
  std::string path;

  // 1) 自检/排障用：显式指定库路径（离线测试进程用）
  const char* override_path = getenv("KIBO_LUA_LIB");
  if (override_path && *override_path) {
    handle = dlopen(override_path, RTLD_NOW);
    if (handle) path = override_path;
    else {
      g_err = std::string("dlopen(") + override_path + ") failed: " + dlerror();
    }
  }

  // 2) 游戏已经加载的 libxlua.so（最常见，零副作用）
  if (!handle) {
    handle = OpenNoLoad("libxlua.so");
    if (handle) path = "libxlua.so";
  }

  // 3) /proc/self/maps 找实际路径再按路径拿句柄
  std::string maps;
  if (!handle && MapsPath(&maps)) {
    handle = OpenNoLoad(maps.c_str());
    if (!handle) handle = dlopen(maps.c_str(), RTLD_NOW);
    if (handle) path = maps;
  }

  // 注意：不做「按 soname 强行加载」的兜底——游戏可能从自己的私有目录加载
  // 另一份 libxlua.so，我们先加载一份会 dlsym 到错的副本，hook 抓不到游戏真实
  // 的 lua_State。等游戏加载（出现在 maps）后再 NOLOAD 拿句柄更稳。
  if (!handle) {
    if (!g_logged_fail) {
      LOGW("lua: libxlua.so 尚未加载，等待游戏启动 Lua VM（%s）", g_err.empty() ? "not in maps" : g_err.c_str());
      g_logged_fail = true;
    }
    return false;
  }

  if (!FillApi(handle, path)) {
    if (!g_logged_fail) {
      LOGE("lua: libxlua 解析失败（%s）: %s", path.c_str(), g_err.c_str());
      g_logged_fail = true;
    }
    return false;
  }

  g_logged_fail = false;
  LOGI("lua: libxlua 就绪 version=%s path=%s", g_api.version.c_str(), g_api.path.c_str());
  return true;
}

}  // namespace lua
}  // namespace kibo
