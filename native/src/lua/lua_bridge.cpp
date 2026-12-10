// Lua 桥实现：hook lua_pcallk 抓活的 lua_State，在游戏 Lua 线程执行注入队列。
//
// 执行模型（和用户文档里的 Frida 方案等价）：
//   1) 轮询等 libxlua.so 加载 -> 解析 Lua C API -> MH_CreateHook(lua_pcallk)；
//   2) 游戏每次都调 lua_pcallk，detour 里拿到 L；累计若干次 + 延迟后 armed
//      （避开 loading / 切场景）；
//   3) IPR/菜单把 chunk 放进队列；armed 后主 state 的下一次 pcallk 命中时执行：
//        top = lua_gettop(L)
//        rc  = luaL_loadstring(L, chunk)
//        rc2 = lua_pcallk(L, 0, 1, 0, 0, NULL)
//        out = lua_tolstring(L, -1)        // 失败时是错误串
//        lua_settop(L, top)                // 无论成败都还原栈
//   4) detour 最后调用原 lua_pcallk，游戏自己的调用不受影响。
#include "kibo/lua.hpp"

#include "features/driver_present.hpp"

#include "kibo/api.hpp"
#include "kibo/minhook.hpp"
#include "kibo/game_api.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <set>

#include "json.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"
#include "lua/lua_catalog.hpp"
#include "lua/lua_api.hpp"
#include "lua/lua_internal.hpp"
#include "lua/lua_bridge.hpp"

namespace kibo {
// 游戏进程入口（native/src/game）提供；离线自检进程里没有这个符号。
namespace game {
bool IsStarted() __attribute__((weak));
}
namespace lua {
namespace {

constexpr int kDefaultTimeoutMs = 4000;
constexpr int kIpcTimeoutMs = 4000;
constexpr size_t kMaxChunkBytes = 64 * 1024;
constexpr uint64_t kArmHits = 6;    // 至少命中这么多次 pcallk
constexpr int kArmDelayMs = 800;    // 且 hook 装上至少这么久（避开 loading）
constexpr int kPollMs = 400;

using PcallkFn = int (*)(LuaState*, int, int, int, intptr_t, void*);
using PcallFn = int (*)(LuaState*, int, int, int);

struct Job {
  int id = 0;
  std::string chunk;
  std::string tag;  // 菜单动作 id（非空时执行完打日志）
  std::string result;
  bool ok = false;
  bool done = false;
  InjectCallback cb = nullptr;
  void* user = nullptr;
};

struct Outcome {
  bool ok = false;
  std::string text;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::shared_ptr<Job>> g_queue;
std::map<std::string, std::string> g_controls;
std::set<std::string> g_warned_controls;  // 未注册 id 只告警一次
std::string g_last_error;

bool g_started = false;
bool g_stop = false;
bool g_ready = false;
bool g_armed = false;
bool g_injecting = false;
bool g_hook_installed = false;
bool g_use_pcallk = true;
bool g_logged_arm = false;

// 直接通道：游戏内部调 Lua 不走导出符号（-Bsymbolic 直接绑定），hook pcall/pcallk 收不到命中。
// 改用游戏自己的托管 API：Lens.Framework.Managers.LuaManager::DoString(string)（静态，argc=1）。
// flags=1 表示静态方法（rvadb 核对）。
std::atomic<bool> g_direct{false};
std::atomic<void*> g_tick_orig{nullptr};
std::atomic<bool> g_tick_installed{false};
std::atomic<void*> g_dostring{nullptr};

std::atomic<PcallkFn> g_pcallk_orig{nullptr};
std::atomic<PcallFn> g_pcall_orig{nullptr};

uint64_t g_hits = 0;
std::map<void*, uint32_t> g_state_hits;
void* g_main_state = nullptr;
int g_next_id = 1;
std::chrono::steady_clock::time_point g_hook_time;

// ---------------------------------------------------------------- 工具
void SetLastError(const std::string& err) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_error = err;
}

void SetLastErrorLocked(const std::string& err) { g_last_error = err; }

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool InGameProcess() {
  if (reinterpret_cast<void*>(&game::IsStarted) == nullptr) return false;
  return game::IsStarted();
}

// 只在主游戏线程里调用：把栈顶值转成可读字符串。
std::string ValueToString(LuaState* L) {
  const LuaApi& a = Api();
  size_t len = 0;
  const char* s = a.tolstring ? a.tolstring(L, -1, &len) : nullptr;
  if (s) return std::string(s, len);  // 字符串，或 Lua 5.3 会把数字转成字符串
  const int t = a.type ? a.type(L, -1) : -1;
  if (t == 0) return "nil";  // LUA_TNIL
  if (t == 1) return (a.toboolean && a.toboolean(L, -1)) ? "true" : "false";
  const char* name = (a.type_name && t >= 0) ? a.type_name(L, t) : nullptr;
  return name ? std::string("<") + name + ">" : std::string("<value>");
}

// 在 Lua 线程执行一个 job（调用方不持锁，且已把 g_injecting 置 true）。
// 在 Lua 线程执行一段 chunk（栈严格还原）。返回 Lua 是否成功，result=返回值/错误串。
bool ExecChunkCore(LuaState* L, const std::string& chunk, std::string* result) {
  const LuaApi& a = Api();
  bool ok = false;
  std::string out;
  const int top = a.gettop ? a.gettop(L) : -1;
  if (top < 0) {
    out = "invalid lua_State";
  } else {
    int rc = 1;
    if (a.loadstring) {
      rc = a.loadstring(L, chunk.c_str());
    } else if (a.loadbufferx) {
      rc = a.loadbufferx(L, chunk.data(), chunk.size(), "=kibo", "t");
    }
    if (rc != 0) {
      const char* err = a.tolstring ? a.tolstring(L, -1, nullptr) : nullptr;
      out = std::string("load error: ") + (err ? err : "?");
    } else {
      int rc2 = 1;
      if (a.pcallk) {
        rc2 = a.pcallk(L, 0, 1, 0, 0, nullptr);
      } else if (a.pcall) {
        rc2 = a.pcall(L, 0, 1, 0);
      }
      if (rc2 == 0) {
        out = ValueToString(L);
        ok = true;
      } else {
        const char* err = a.tolstring ? a.tolstring(L, -1, nullptr) : nullptr;
        out = std::string("runtime error: ") + (err ? err : "?");
      }
    }
    if (a.settop) a.settop(L, top);  // 无论成败都还原栈
  }
  if (result) *result = out;
  return ok;
}

void ExecJob(const std::shared_ptr<Job>& job, LuaState* L) {
  std::string out;
  const bool ok = ExecChunkCore(L, job->chunk, &out);

  InjectCallback cb = nullptr;
  void* user = nullptr;
  const int id = job->id;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    job->ok = ok;
    job->result = out;
    job->done = true;
    g_injecting = false;
    if (!ok) g_last_error = out;
    cb = job->cb;
    user = job->user;
  }
  g_cv.notify_all();
  if (!job->tag.empty()) {
    if (ok) {
      LOGI("lua: control %s ok: %s", job->tag.c_str(), out.c_str());
    } else {
      LOGW("lua: control %s failed: %s", job->tag.c_str(), out.c_str());
    }
  }
  if (cb) cb(id, ok, out.c_str(), user);  // 回调在 Lua 线程，文档要求不要阻塞
}

// pcallk 命中：计数 / arm / 选主 state / 取出一个 job 执行。
void OnPcallHit(LuaState* L) {
  std::shared_ptr<Job> job;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    ++g_hits;
    // 主 state = 命中次数最多的那个（协程/子 env 的 state 也会命中，取最常用的）。
    // 必须从装上 hook 的第一次命中就开始统计：旧实现只在 armed 之后计数，等于把
    // "armed 后第一个命中"的 state 永久当成主 state——它可能只是一次性协程 state，
    // 注入进去的 _G 不对，表现为"Lua 执行成功但没效果"（用户文档坑 1）。
    uint32_t& n = g_state_hits[L];
    if (n < 100000000u) ++n;
    if (!g_main_state || g_state_hits[L] > g_state_hits[g_main_state]) g_main_state = L;

    if (!g_armed) {
      const auto now = std::chrono::steady_clock::now();
      if (g_hits >= kArmHits &&
          now - g_hook_time >= std::chrono::milliseconds(kArmDelayMs)) {
        g_armed = true;
        if (!g_logged_arm) {
          g_logged_arm = true;
          LOGI("lua: armed（%llu 次 pcallk 命中后开始接受注入，主 state=%p）",
               (unsigned long long)g_hits, g_main_state);
        }
        g_cv.notify_all();
      }
      return;
    }
    if (g_injecting) return;
    if (L != g_main_state) return;

    if (!g_queue.empty()) {
      job = g_queue.front();
      g_queue.pop_front();
      g_injecting = true;
    }
  }
  if (job) {
    ExecJob(job, L);
    return;
  }
  // 没有用户命令时推进 lua_catalog（模块加载 / apply / schedule），每次命中最多一件。
  catalog::OnLuaThreadTick(L);
}

int PcallkDetour(LuaState* L, int nargs, int nresults, int errfunc, intptr_t ctx, void* k) {
  OnPcallHit(L);
  PcallkFn orig = g_pcallk_orig.load(std::memory_order_acquire);
  return orig ? orig(L, nargs, nresults, errfunc, ctx, k) : 0;
}

int PcallDetour(LuaState* L, int nargs, int nresults, int errfunc) {
  OnPcallHit(L);
  PcallFn orig = g_pcall_orig.load(std::memory_order_acquire);
  return orig ? orig(L, nargs, nresults, errfunc) : 0;
}

// ---------------------------------------------------------------- hook 安装
// 关键：xLua 的调用路径不止 lua_pcallk（游戏实测主要走 lua_pcall）。
// 两个都挂，谁命中都能 armed；只挂 pcallk 会永远收不到命中（日志只有 hooked 没有 armed）。
bool InstallHook() {
  if (!Api().handle) return false;
  MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
    LOGW("lua: MH_Initialize=%s", MH_StatusToString(st));
    return false;
  }
  bool any = false;
  if (Api().pcallk != nullptr) {
    void* orig = nullptr;
    st = MH_CreateHook(reinterpret_cast<void*>(Api().pcallk),
                       reinterpret_cast<void*>(&PcallkDetour), &orig);
    if (st == MH_OK && orig != nullptr) {
      g_pcallk_orig.store(reinterpret_cast<PcallkFn>(orig), std::memory_order_release);
      st = MH_EnableHook(reinterpret_cast<void*>(Api().pcallk));
      if (st == MH_OK || st == MH_ERROR_ENABLED) {
        any = true;
        LOGI("lua: hooked lua_pcallk @%p", reinterpret_cast<void*>(Api().pcallk));
      } else {
        MH_RemoveHook(reinterpret_cast<void*>(Api().pcallk));
        LOGW("lua: 启用 lua_pcallk hook 失败：%s", MH_StatusToString(st));
      }
    } else {
      LOGW("lua: MH_CreateHook(lua_pcallk)=%s", MH_StatusToString(st));
    }
  }
  if (Api().pcall != nullptr) {
    void* orig = nullptr;
    st = MH_CreateHook(reinterpret_cast<void*>(Api().pcall),
                       reinterpret_cast<void*>(&PcallDetour), &orig);
    if (st == MH_OK && orig != nullptr) {
      g_pcall_orig.store(reinterpret_cast<PcallFn>(orig), std::memory_order_release);
      st = MH_EnableHook(reinterpret_cast<void*>(Api().pcall));
      if (st == MH_OK || st == MH_ERROR_ENABLED) {
        any = true;
        LOGI("lua: hooked lua_pcall @%p", reinterpret_cast<void*>(Api().pcall));
      } else {
        MH_RemoveHook(reinterpret_cast<void*>(Api().pcall));
        LOGW("lua: 启用 lua_pcall hook 失败：%s", MH_StatusToString(st));
      }
    } else {
      LOGW("lua: MH_CreateHook(lua_pcall)=%s", MH_StatusToString(st));
    }
  }
  if (!any) {
    LOGW("lua: libxlua 没有可用的 lua_pcallk/lua_pcall");
    return false;
  }
  g_use_pcallk = Api().pcallk != nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_hook_installed = true;
    g_ready = true;
    g_hook_time = std::chrono::steady_clock::now();
    g_cv.notify_all();
  }
  LOGI("lua: hook 已安装（pcallk+pcall 双入口），等待 armed");
  return true;
}

void PollLoop() {
  while (true) {
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_stop) return;
    }
    // 离线自检（KIBO_LUA_LIB 指定库路径）不要求是游戏进程
    const bool forced = getenv("KIBO_LUA_LIB") != nullptr;
    if (!forced && !InGameProcess()) {
      SleepMs(kPollMs);
      continue;
    }
    if (!Api().handle) {
      if (!ResolveApi()) {
        SleepMs(kPollMs);
        continue;
      }
    }
    bool installed = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      installed = g_hook_installed;
    }
    if (!installed) {
      if (!InstallHook()) {
        SleepMs(1000);
        continue;
      }
    }
    SleepMs(kPollMs);
  }
}

void EnsureStarted() {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_started) return;
    g_started = true;
    g_stop = false;
  }
  std::thread(PollLoop).detach();
}

bool WaitReadyLocked(std::unique_lock<std::mutex>& lk, int timeout_ms) {
  if (g_ready) return true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!g_ready && !g_stop) {
    if (g_cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
  }
  return g_ready;
}

Outcome RunChunk(const std::string& chunk, int timeout_ms) {
  Outcome out;
  if (chunk.empty()) {
    out.text = "empty chunk";
    SetLastError(out.text);
    return out;
  }
  if (chunk.size() > kMaxChunkBytes) {
    out.text = "chunk too large (>64KB)";
    SetLastError(out.text);
    return out;
  }
  EnsureStarted();
  if (timeout_ms <= 0) timeout_ms = kDefaultTimeoutMs;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  std::unique_lock<std::mutex> lk(g_mu);
  if (!g_ready && !WaitReadyLocked(lk, timeout_ms)) {
    out.text = Api().handle ? "not ready: lua_pcallk hook 未安装"
                            : std::string("not ready: libxlua 未加载（") + ResolveError() + "）";
    SetLastErrorLocked(out.text);
    return out;
  }

  auto job = std::make_shared<Job>();
  job->id = g_next_id++;
  job->chunk = chunk;
  g_queue.push_back(job);

  while (!job->done) {
    if (g_cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
  }
  if (!job->done) {
    auto it = std::find(g_queue.begin(), g_queue.end(), job);
    if (it != g_queue.end()) {
      g_queue.erase(it);
      out.text = "timeout: 没有等到 lua_pcallk 命中（游戏暂停/未进 Lua？）";
    } else {
      out.text = "timeout: chunk 仍在执行（不要在 chunk 里阻塞）";
    }
    SetLastErrorLocked(out.text);
    return out;
  }
  out.ok = job->ok;
  out.text = job->result;
  if (!job->ok) {
    SetLastErrorLocked(out.text);
  } else {
    g_last_error.clear();
  }
  return out;
}

}  // namespace

// 直接通道（DoString）执行器：定义在下方匿名命名空间，这里前置声明。
namespace {
bool ExecDirect(const std::string& chunk, std::string* out);
}

// ---------------------------------------------------------------- 内部接口（lua_internal.hpp）
namespace detail {

int ExecChunkOnLuaThread(LuaState* L, const std::string& chunk, std::string* result) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_injecting) return 0;
    g_injecting = true;
  }
  std::string out;
  bool ok = false;
  if (L == nullptr && DirectMode()) {
    // catalog 在"直接通道"下传入 nullptr：走 DoString，不碰 lua_State API
    ok = ExecDirect(chunk, &out);
  } else {
    ok = ExecChunkCore(L, chunk, &out);
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_injecting = false;
    if (!ok) g_last_error = out;
  }
  g_cv.notify_all();
  if (result) *result = out;
  return ok ? 1 : 2;
}

void EnqueueChunk(const std::string& chunk, const std::string& tag) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto job = std::make_shared<Job>();
  job->id = g_next_id++;
  job->chunk = chunk;
  job->tag = tag;
  g_queue.push_back(job);
  g_cv.notify_all();
}

bool Armed() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_ready && g_armed;
}

}  // namespace detail

// ---------------------------------------------------------------- 对外 API
void Start() { EnsureStarted(); }

void Stop() {
  void* target = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_stop = true;
    g_ready = false;
    if (g_hook_installed) {
      target = g_use_pcallk ? reinterpret_cast<void*>(Api().pcallk)
                            : reinterpret_cast<void*>(Api().pcall);
      g_hook_installed = false;
    }
    g_cv.notify_all();
  }
  if (target) MH_RemoveHook(target);
}

bool Ready() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_ready;
}

std::string Status() {
  std::lock_guard<std::mutex> lk(g_mu);
  char buf[640];
  snprintf(buf, sizeof(buf),
           "lua: ready=%d armed=%d hook=%s path=%s ver=%s hits=%llu states=%zu main=%p queue=%zu "
           "err=%s",
           g_ready ? 1 : 0, g_armed ? 1 : 0,
           g_hook_installed ? (g_use_pcallk ? "lua_pcallk" : "lua_pcall") : "-",
           Api().path.c_str(), Api().version.c_str(), (unsigned long long)g_hits,
           g_state_hits.size(), g_main_state, g_queue.size(), g_last_error.c_str());
  return std::string(buf);
}

std::string RunSync(const char* chunk, int timeout_ms) {
  if (!chunk) {
    SetLastError("null chunk");
    return std::string();
  }
  const Outcome o = RunChunk(std::string(chunk), timeout_ms);
  return o.ok ? o.text : std::string();
}

std::string RunSync(const std::string& chunk, int timeout_ms) {
  const Outcome o = RunChunk(chunk, timeout_ms);
  return o.ok ? o.text : std::string();
}

const char* LastError() {
  static thread_local std::string tls;
  std::lock_guard<std::mutex> lk(g_mu);
  tls = g_last_error;
  return tls.c_str();
}

int Inject(const char* chunk, InjectCallback cb, void* user) {
  if (!chunk || !*chunk) {
    SetLastError("empty chunk");
    return 0;
  }
  if (strlen(chunk) > kMaxChunkBytes) {
    SetLastError("chunk too large (>64KB)");
    return 0;
  }
  EnsureStarted();
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_ready) {
    SetLastErrorLocked("not ready");
    return 0;
  }
  auto job = std::make_shared<Job>();
  job->id = g_next_id++;
  job->chunk = chunk;
  job->cb = cb;
  job->user = user;
  g_queue.push_back(job);
  g_cv.notify_all();
  return job->id;
}

bool TryEnableDirect() {
  if (g_direct.load()) return true;
  void* fn = kibo::game::Method("Lens.Framework.Managers.LuaManager::DoString", 1);
  if (fn == nullptr) return false;
  g_dostring.store(fn, std::memory_order_release);
  g_direct.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_ready = true;
    g_armed = true;
    g_hook_installed = true;
  }
  g_cv.notify_all();
  LOGI("lua: 直接通道就绪（LuaManager.DoString，无需 hook）");
  return true;
}

bool DirectMode() { return g_direct.load(std::memory_order_acquire); }

// 直接通道下的 catalog 驱动：catalog 不依赖 L（只用队列注入），传 nullptr 安全。
void CatalogTick() {
  if (!DirectMode()) return;
  catalog::OnLuaThreadTick(nullptr);
}

namespace {
bool ExecDirect(const std::string& chunk, std::string* out) {
  void* fn = g_dostring.load(std::memory_order_acquire);
  if (fn == nullptr) return false;
  using StrNewFn = void* (*)(const char*);
  static StrNewFn s_new = reinterpret_cast<StrNewFn>(kibo::api::RawExport("il2cpp_string_new"));
  void* str = s_new != nullptr ? s_new(chunk.c_str()) : nullptr;
  if (str == nullptr) { *out = "string_new 不可用"; return false; }
  const void* mi = kibo::game::MethodInfoForPointer(fn);
  try {
    auto f = reinterpret_cast<void* (*)(void*, const void*)>(fn);
    void* r = f(str, mi);
    // DoString 返回 object[]；把第一个字符串元素取出来（任务传送等需要 Lua 返回值）。
    std::string text;
    if (r != nullptr) {
      void* first = *reinterpret_cast<void**>(reinterpret_cast<char*>(r) + 0x20);
      if (first != nullptr) {
        const int32_t len = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(first) + 0x10);
        if (len > 0 && len < 4096) {
          const char16_t* chars =
              reinterpret_cast<const char16_t*>(reinterpret_cast<char*>(first) + 0x14);
          for (int32_t i = 0; i < len; ++i) {
            const char16_t c = chars[i];
            text.push_back(c < 0x80 ? static_cast<char>(c) : '?');
          }
        }
      }
    }
    *out = text.empty() ? "ok" : text;
    return true;
  } catch (...) {
    *out = "托管异常（Lua 错误）";
    return false;
  }
}
}  // namespace

// ---------------------------------------------------------------- 主线程 tick hook
// Lua VM 只能由游戏自己的线程调用；渲染线程直接 DoString 会崩（实测）。
// 方案：hook LuaManager::Tick（实例方法 argc=0，每帧主线程），在 detour 里执行排队的 Lua。
namespace {
using TickFn = void (*)(void* self, const void* method);

void RunQueueDirect(int budget) {
  for (int n = 0; n < budget; ++n) {
    std::shared_ptr<Job> job;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_queue.empty()) return;
      job = g_queue.front();
      g_queue.pop_front();
      g_injecting = true;
    }
    std::string out;
    const bool ok = ExecDirect(job->chunk, &out);
    InjectCallback cb = nullptr;
    void* user = nullptr;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      job->ok = ok;
      job->result = out;
      job->done = true;
      g_injecting = false;
      if (!ok) g_last_error = out;
      cb = job->cb;
      user = job->user;
    }
    g_cv.notify_all();
    if (!job->tag.empty()) {
      if (ok) LOGI("lua: control %s ok: %s", job->tag.c_str(), out.c_str());
      else LOGW("lua: control %s failed: %s", job->tag.c_str(), out.c_str());
    }
    if (cb) cb(job->id, ok, out.c_str(), user);
  }
}

std::atomic<kibo::lua::LuaTickFn> g_lua_tick_cb{nullptr};
std::atomic<void*> g_lua_tick_user{nullptr};

void TickDetour(void* self, const void* method) {
  TickFn orig = reinterpret_cast<TickFn>(g_tick_orig.load(std::memory_order_acquire));
  if (orig != nullptr) orig(self, method);
  // 借 LuaManager.Tick（游戏主线程、每帧）驱动全部功能 Tick
  kibo::driver::RunGameThreadTicks();
  if (DirectMode()) {
    RunQueueDirect(2);
    catalog::OnLuaThreadTick(nullptr);
    auto cb = g_lua_tick_cb.load(std::memory_order_acquire);
    if (cb != nullptr) cb(g_lua_tick_user.load(std::memory_order_acquire));
  }
}

bool InstallTickHook() {
  if (g_tick_installed.load()) return true;
  void* target = kibo::game::Method("Lens.Framework.Managers.LuaManager::Tick", 0);
  if (target == nullptr) return false;
  MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
  void* orig = nullptr;
  st = MH_CreateHook(target, reinterpret_cast<void*>(&TickDetour), &orig);
  if (st != MH_OK || orig == nullptr) {
    LOGW("lua: hook LuaManager.Tick 失败：%s", MH_StatusToString(st));
    return false;
  }
  g_tick_orig.store(orig, std::memory_order_release);
  st = MH_EnableHook(target);
  if (st != MH_OK && st != MH_ERROR_ENABLED) {
    MH_RemoveHook(target);
    LOGW("lua: 启用 LuaManager.Tick hook 失败：%s", MH_StatusToString(st));
    return false;
  }
  g_tick_installed.store(true);
  LOGI("lua: 已 hook LuaManager.Tick（主线程执行 Lua），target=0x%llx",
       static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)));
  return true;
}
}  // namespace

// 渲染线程只负责"准备好通道/装 tick hook"，绝不在这里执行 Lua
void SetLuaTickCallback(LuaTickFn fn, void* user) {
  g_lua_tick_user.store(user, std::memory_order_release);
  g_lua_tick_cb.store(fn, std::memory_order_release);
}

void TickDirect() {
  if (!DirectMode()) { TryEnableDirect(); return; }
  if (!g_tick_installed.load()) InstallTickHook();
}

std::string RunIpcJson(const std::string& code) {
  if (code.empty()) return "{\"ok\":false,\"error\":\"missing code\"}";
  const Outcome o = RunChunk(code, kIpcTimeoutMs);
  if (o.ok) return "{\"ok\":true,\"result\":\"" + json::Escape(o.text) + "\"}";
  return "{\"ok\":false,\"error\":\"" + json::Escape(o.text) + "\"}";
}

// ---------------------------------------------------------------- 菜单控件表
bool RegisterControl(const char* control_id, const char* chunk) {
  if (!control_id || !*control_id || !chunk) return false;
  if (strlen(chunk) > kMaxChunkBytes) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  g_controls[control_id] = chunk;
  return true;
}

int LoadCatalogJson(const char* json_text) {
  if (!json_text) return 0;
  // Kibo lua_catalog.json（modules/features/schedules 结构）交给 catalog 运行时；
  // 旧的扁平 {"id":"chunk"} 映射仍然支持。
  if (strstr(json_text, "\"features\"") && strstr(json_text, "\"modules\"")) {
    return catalog::LoadFromJson(json_text) ? 1 : 0;
  }
  kibo::json::Value v;
  std::string err;
  if (!kibo::json::Parse(json_text, &v, &err) || !v.isObject()) {
    LOGW("lua: catalog JSON 解析失败: %s", err.c_str());
    return 0;
  }
  int n = 0;
  for (const auto& kv : v.obj) {
    if (!kv.second.isString()) continue;
    if (RegisterControl(kv.first.c_str(), kv.second.str.c_str())) ++n;
  }
  LOGI("lua: catalog 注册 %d 个控件", n);
  return n;
}

std::string ControlChunk(const char* control_id) {
  if (!control_id) return std::string();
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_controls.find(control_id);
  return it == g_controls.end() ? std::string() : it->second;
}

bool RunControl(const char* control_id) {
  if (!control_id || !*control_id) return false;
  // 1) Kibo lua_catalog 的 action 控件：排进注入队列（不阻塞 IPC 线程），下一次 pcallk 命中执行。
  if (catalog::RunAction(control_id)) return true;
  // 2) 手动注册的 id -> chunk（旧接口，同步执行）
  const std::string chunk = ControlChunk(control_id);
  if (chunk.empty()) {
    bool first = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      first = g_warned_controls.insert(control_id).second;
    }
    if (first) LOGW("lua: action %s 未注册（后续不再重复告警）", control_id);
    return false;
  }
  const Outcome o = RunChunk(chunk, kDefaultTimeoutMs);
  if (o.ok) {
    LOGI("lua: control %s ok: %s", control_id, o.text.c_str());
    return true;
  }
  LOGW("lua: control %s failed: %s", control_id, o.text.c_str());
  return false;
}

// ---------------------------------------------------------------- lua_catalog 菜单接线
bool CatalogReady() { return catalog::Ready(); }

bool SetControl(const char* control_id, double value) { return catalog::SetValue(control_id, value); }

bool SetControlText(const char* control_id, const char* text) {
  return catalog::SetText(control_id, text);
}

bool ControlRegistered(const char* control_id) { return catalog::ControlRegistered(control_id); }

std::string RegisteredControlsJson() { return catalog::RegisteredControlsJson(); }

std::string CatalogStatus() { return catalog::StatusJson(); }

bool LoadKiboCatalog(const char* json_or_null) { return catalog::LoadFromJson(json_or_null); }

namespace bridge {

bool Injecting() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_injecting;
}

uintptr_t MainState() {
  std::lock_guard<std::mutex> lk(g_mu);
  return reinterpret_cast<uintptr_t>(g_main_state);
}

uint64_t PcallHits() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_hits;
}

}  // namespace bridge

}  // namespace lua
}  // namespace kibo
