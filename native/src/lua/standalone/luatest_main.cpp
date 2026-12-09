// 离线 Lua 桥自检：用游戏同款 libxlua.so 在自己的进程里 new 一个 lua_State，
// 通过反复调用 lua_pcallk 触发 hook，验证注入队列 / 返回值 / 错误串 / 栈还原。
//
// 构建：cmake --build build/native --target luatest_runner
// 运行：KIBO_LUA_LIB=/path/libxlua.so /system/bin/linker64 build/native/luatest_runner
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "kibo/lua.hpp"
#include "lua/lua_api.hpp"

namespace {

kibo::lua::LuaState* g_L = nullptr;
int g_top = -1;
std::atomic<bool> g_done{false};
std::string g_out;

// 模拟游戏：加载一个 chunk 并 pcallk（会命中我们的 hook）。
void Trigger() {
  auto& api = kibo::lua::Api();
  if (!g_L || !api.loadstring) return;
  if (api.loadstring(g_L, "return 0") == 0) {
    if (api.pcallk) {
      api.pcallk(g_L, 0, 1, 0, 0, nullptr);
    } else if (api.pcall) {
      api.pcall(g_L, 0, 1, 0);
    }
  }
  if (api.settop) api.settop(g_L, g_top);
}

// 后台线程发一条 IPC 命令，主线程泵 pcallk 直到它完成。
bool PumpIpc(const std::string& code, int timeout_ms, std::string* out) {
  g_done = false;
  g_out.clear();
  std::thread t([&code]() {
    g_out = kibo::lua::RunIpcJson(code);
    g_done = true;
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  int n = 0;
  while (!g_done && std::chrono::steady_clock::now() < deadline) {
    Trigger();
    ++n;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const bool finished = g_done.load();
  t.join();
  *out = g_out;
  return finished && n > 0;
}

bool Contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

int JsonArrayCount(const std::string& s) {
  int quotes = 0;
  for (char c : s) quotes += (c == '"');
  return quotes / 2;
}

// 泵 pcallk 直到 lua_catalog 初始化完成（模块加载 + 初始 apply）。
bool WaitCatalog(int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    Trigger();
    if (kibo::lua::CatalogReady()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return kibo::lua::CatalogReady();
}

// 把内层 IPC JSON 转义后嵌进本测试的 JSON 报告。
std::string JsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out += c;
    }
  }
  return out;
}

}  // namespace

int main() {
  const char* lib = getenv("KIBO_LUA_LIB");
  if (!lib || !*lib) {
    fprintf(stderr, "需要 KIBO_LUA_LIB=<libxlua.so 路径>\n");
    return 2;
  }
  kibo::lua::Start();
  for (int i = 0; i < 100 && !kibo::lua::Ready(); ++i) usleep(100 * 1000);
  if (!kibo::lua::Ready()) {
    printf("{\"ok\":false,\"error\":\"not ready: %s\"}\n", kibo::lua::LastError());
    return 1;
  }

  auto& api = kibo::lua::Api();
  g_L = api.newstate ? api.newstate() : nullptr;
  if (!g_L) {
    printf("{\"ok\":false,\"error\":\"luaL_newstate 不可用\"}\n");
    return 1;
  }
  if (api.openlibs) api.openlibs(g_L);
  g_top = api.gettop ? api.gettop(g_L) : 0;

  // lua_catalog：模块加载 + features 注册（离线进程里用同一份 catalog/源码）
  const bool catalog_ready = WaitCatalog(15000);
  const std::string controls = kibo::lua::RegisteredControlsJson();
  std::string r1, r2, r3, r4;
  const bool p1 = PumpIpc("return 1+2", 8000, &r1);
  const bool p2 = PumpIpc("return 'kibo'", 8000, &r2);
  const bool p3 = PumpIpc("error('boom')", 8000, &r3);
  const bool p4 = PumpIpc("return tostring(__kibo_util ~= nil)", 8000, &r4);
  const bool set_ok = kibo::lua::SetControl("aura.enabled", 1) && kibo::lua::SetControl("aura.radius", 30);
  const bool set_no = kibo::lua::SetControl("battle.god", 1);  // 不是 lua_catalog 控件
  for (int i = 0; i < 20; ++i) Trigger();  // 让脏模块 apply / schedule 跑几轮

  const int top_after = api.gettop ? api.gettop(g_L) : -1;
  const bool c1 = p1 && Contains(r1, "\"ok\":true") && Contains(r1, "\"result\":\"3\"");
  const bool c2 = p2 && Contains(r2, "\"result\":\"kibo\"");
  const bool c3 = p3 && Contains(r3, "\"ok\":false") && Contains(r3, "boom");
  const bool c4 = top_after == g_top;  // 栈还原
  const bool c5 = catalog_ready && Contains(controls, "aura.enabled") &&
                  Contains(controls, "fishing.enabled") && Contains(controls, "exploration.start");
  const bool c6 = p4 && Contains(r4, "\"result\":\"true\"");
  const bool c7 = set_ok && !set_no;

  const bool ok = c1 && c2 && c3 && c4 && c5 && c6 && c7;
  printf(
      "{\"ok\":%s,\"luaVersion\":\"%s\",\"cases\":["
      "{\"name\":\"return 1+2\",\"ok\":%s,\"out\":\"%s\"},"
      "{\"name\":\"return 'kibo'\",\"ok\":%s,\"out\":\"%s\"},"
      "{\"name\":\"error('boom')\",\"ok\":%s,\"out\":\"%s\"},"
      "{\"name\":\"lua_catalog ready\",\"ok\":%s,\"controls\":%d},"
      "{\"name\":\"__kibo_util\",\"ok\":%s,\"out\":\"%s\"},"
      "{\"name\":\"SetControl\",\"ok\":%s},"
      "{\"name\":\"stack restore\",\"ok\":%s,\"top\":%d}]}\n",
      ok ? "true" : "false", api.version.c_str(), c1 ? "true" : "false", JsonEscape(r1).c_str(),
      c2 ? "true" : "false", JsonEscape(r2).c_str(), c3 ? "true" : "false",
      JsonEscape(r3).c_str(), c5 ? "true" : "false", JsonArrayCount(controls),
      c6 ? "true" : "false", JsonEscape(r4).c_str(), c7 ? "true" : "false",
      c4 ? "true" : "false", top_after);
  fflush(stdout);
  if (api.close) api.close(g_L);
  return ok ? 0 : 1;
}
