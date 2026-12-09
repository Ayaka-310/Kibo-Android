// Kibo lua_catalog.json 运行时实现（见 lua_catalog.hpp 说明）。
#include "lua/lua_catalog.hpp"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "log.hpp"
#include "lua/kibo_lua_assets.hpp"
#include "lua/lua_internal.hpp"

namespace kibo {
namespace lua {
namespace catalog {
namespace {

using json::Value;
using Clock = std::chrono::steady_clock;

struct Setting {
  enum Kind { kBool, kNum, kStr } kind = kBool;
  bool b = false;
  double n = 0;
  std::string s;
};

struct Module {
  std::string name;
  std::string source;
  std::string apply;
  std::string stop;
  std::vector<std::string> deps;
  bool initialize = true;
  bool available = false;
  bool applied = false;
  bool attempted = false;      // 至少跑过一次加载（用于"首轮尝试完"的诊断日志）
  long long next_try_ms = 0;   // 失败/依赖未就绪后下一次重试时间（对齐 PC 每秒重试）
  std::string error;
  std::string logged_error;    // 上次打过日志的错误串（同一错误不重复刷）
};

struct Feature {
  std::string id;
  std::string kind;     // toggle | number | integer | action
  std::string backend;  // lua | pickup | ...
  std::string key;
  std::string module;
  std::string command;
  bool execute_source = false;
  bool available = true;  // catalog 的 feature.available（PC RefreshAvailability 初值）
};

struct Schedule {
  std::string id;
  std::string module;
  std::string tick;
  std::string enabled_key;
  std::vector<std::string> enabled_any;
  std::string interval_key;
  std::string status_feature;
  std::string result_action;
  std::vector<std::string> wake_ids;
  long long interval_ms = 1000;
  double interval_scale = 1000.0;
  bool sleep_when_idle = false;
  int max_consecutive_errors = 0;  // 0 = 失败即停（PC spec 默认值）
  long long retry_backoff_ms = 1000;
  long long next_due = 0;
  int errors = 0;
  bool failed = false;
  bool sleeping = false;
  std::string logged_error;  // 同一错误不重复刷日志
};

std::mutex g_mu;
bool g_parsed = false;
bool g_parse_failed = false;
bool g_booted = false;       // 所有 initialize 模块都加载成功（Ready() 语义）
bool g_boot_logged = false;  // 首轮尝试完/就绪时的一次性摘要
bool g_lua_ready = false;    // 已经在游戏 Lua 线程上跑过 tick（catalog 可执行）
size_t g_boot_steps = 0;     // 解析时算出的启动步骤数（只用于日志）

std::vector<Module> g_modules;
std::map<std::string, size_t> g_module_idx;
std::vector<Feature> g_features;
std::map<std::string, size_t> g_feature_idx;
std::vector<Schedule> g_schedules;
std::map<std::string, Setting> g_values;
std::set<std::string> g_dirty;        // 需要重跑 apply 的模块
std::set<std::string> g_warned_keys;  // 未知占位符只告警一次
std::string g_last_error;
Clock::time_point g_start;

long long NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_start).count();
}

std::string LuaLiteral(const Setting& v) {
  if (v.kind == Setting::kBool) return v.b ? "true" : "false";
  if (v.kind == Setting::kNum) {
    char buf[40];
    snprintf(buf, sizeof(buf), "%.17g", v.n);
    return std::string(buf);
  }
  std::string out = "\"";
  for (char c : v.s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 32) {
      char b[8];
      snprintf(b, sizeof(b), "\\%03o", static_cast<unsigned char>(c));
      out += b;
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}

// 调用方已持 g_mu。
std::string ExpandLocked(const std::string& command) {
  const std::string marker = "$" "{";
  std::string out;
  size_t pos = 0;
  while (true) {
    const size_t start = command.find(marker, pos);
    if (start == std::string::npos) {
      out.append(command, pos, std::string::npos);
      break;
    }
    out.append(command, pos, start - pos);
    const size_t end = command.find('}', start + 2);
    if (end == std::string::npos) {
      out.append(command, start, std::string::npos);
      break;
    }
    const std::string key = command.substr(start + 2, end - start - 2);
    const auto it = g_values.find(key);
    if (it != g_values.end()) {
      out += LuaLiteral(it->second);
    } else {
      out += "nil";
      if (g_warned_keys.insert(key).second) {
        LOGW("lua: catalog 未知占位符 %s%s}（按 nil 处理）", "$", key.c_str());
      }
    }
    pos = end + 1;
  }
  return out;
}

bool Truthy(const Setting& v) {
  if (v.kind == Setting::kBool) return v.b;
  if (v.kind == Setting::kNum) return v.n != 0;
  return !v.s.empty() && v.s != "false" && v.s != "0";
}

Setting SettingFromJson(const Value& v) {
  Setting out;
  if (v.isBool()) {
    out.kind = Setting::kBool;
    out.b = v.b;
  } else if (v.isNumber()) {
    out.kind = Setting::kNum;
    out.n = v.num;
  } else if (v.isString()) {
    out.kind = Setting::kStr;
    out.s = v.str;
  }
  return out;
}

// Kibo application.cpp FailureResult：Lua 执行成功但返回值表示业务失败。
bool ChunkFailed(const std::string& result) {
  return result.compare(0, 4, "ERR|") == 0 || result.compare(0, 6, "error|") == 0 ||
         result.compare(0, 4, "err|") == 0 || result == "fail";
}

bool ParseLocked(const char* text) {
  g_start = Clock::now();
  Value root;
  std::string err;
  if (!text || !json::Parse(text, &root, &err) || !root.isObject()) {
    g_last_error = "catalog parse: " + err;
    LOGE("lua: lua_catalog.json 解析失败: %s", err.c_str());
    return false;
  }

  const Value* mods = root.Get("modules");
  if (mods && mods->isArray()) {
    for (const Value& m : mods->arr) {
      if (!m.isObject()) continue;
      Module mod;
      mod.name = m.GetStr("name");
      if (mod.name.empty()) continue;
      mod.initialize = m.GetBool("initialize", true);
      mod.apply = m.GetStr("apply");
      mod.stop = m.GetStr("stop");
      if (const Value* deps = m.Get("dependencies")) {
        if (deps->isArray()) {
          for (const Value& d : deps->arr)
            if (d.isString()) mod.deps.push_back(d.str);
        }
      }
      for (int i = 0; i < assets::kModuleCount; ++i) {
        if (mod.name == assets::kModules[i].name) {
          mod.source = assets::kModules[i].source;
          break;
        }
      }
      if (mod.source.empty()) {
        LOGW("lua: catalog 模块 %s 缺少内嵌源码（assets/lua 少了？）", mod.name.c_str());
      }
      g_module_idx[mod.name] = g_modules.size();
      g_modules.push_back(mod);
    }
  }

  const Value* features = root.Get("features");
  if (features && features->isArray()) {
    for (const Value& f : features->arr) {
      if (!f.isObject()) continue;
      Feature feat;
      feat.id = f.GetStr("id");
      if (feat.id.empty()) continue;
      feat.kind = f.GetStr("kind");
      feat.backend = f.GetStr("backend");
      feat.key = f.GetStr("key");
      feat.module = f.GetStr("module");
      feat.command = f.GetStr("command");
      feat.execute_source = f.GetBool("executeSource", false);
      feat.available = f.GetBool("available", true);
      if (feat.key.empty()) feat.key = feat.id;
      g_feature_idx[feat.id] = g_features.size();
      g_features.push_back(feat);
    }
    // 值表：非 action 控件用 default 初始化（占位符展开用）
    for (const Value& f : features->arr) {
      if (!f.isObject()) continue;
      const auto it = g_feature_idx.find(f.GetStr("id"));
      if (it == g_feature_idx.end()) continue;
      Feature& feat = g_features[it->second];
      if (feat.kind == "action") continue;
      const Value* def = f.Get("default");
      if (def) g_values[feat.key] = SettingFromJson(*def);
    }
  }

  const Value* schedules = root.Get("schedules");
  if (schedules && schedules->isArray()) {
    for (const Value& s : schedules->arr) {
      if (!s.isObject()) continue;
      Schedule sc;
      sc.id = s.GetStr("id");
      sc.module = s.GetStr("module");
      sc.tick = s.GetStr("tick");
      sc.enabled_key = s.GetStr("enabled");
      sc.interval_key = s.GetStr("intervalKey");
      sc.status_feature = s.GetStr("statusFeature");
      const double iv = s.GetNum("intervalMs", 100);  // Kibo TickLua 默认 100ms
      sc.interval_ms = iv > 16 ? static_cast<long long>(iv) : 100;
      sc.interval_scale = s.GetNum("intervalScale", 1.0);  // Kibo 默认 1.0
      sc.sleep_when_idle = s.GetBool("sleepWhenIdle", false);
      sc.result_action = s.GetStr("resultAction");
      sc.max_consecutive_errors = static_cast<int>(s.GetNum("maxConsecutiveErrors", 0));
      sc.retry_backoff_ms = static_cast<long long>(s.GetNum("retryBackoffMs", 1000));
      if (const Value* wake = s.Get("wakeSchedules")) {
        if (wake->isArray()) {
          for (const Value& w : wake->arr)
            if (w.isString()) sc.wake_ids.push_back(w.str);
        }
      }
      if (const Value* any = s.Get("enabledAny")) {
        if (any->isArray()) {
          for (const Value& k : any->arr)
            if (k.isString()) sc.enabled_any.push_back(k.str);
        }
      }
      if (sc.tick.empty()) continue;
      g_schedules.push_back(sc);
    }
  }

  // 启动步骤数（只用于日志，和旧实现的 "boot=N" 保持一致）：
  // 先按 catalog 顺序加载 initialize=true 的模块，再各可用模块跑一次 apply。
  g_boot_steps = 0;
  for (const Module& m : g_modules) {
    if (m.initialize && !m.source.empty()) ++g_boot_steps;
  }
  for (const Module& m : g_modules) {
    if (!m.apply.empty()) ++g_boot_steps;
  }

  g_parsed = true;
  LOGI("lua: lua_catalog 解析完成 modules=%zu features=%zu schedules=%zu boot=%zu",
       g_modules.size(), g_features.size(), g_schedules.size(), g_boot_steps);
  return true;
}

void EnsureParsedLocked() {
  if (g_parsed || g_parse_failed) return;
  if (!ParseLocked(assets::kCatalogJson)) g_parse_failed = true;
}

bool ScheduleEnabledLocked(const Schedule& s) {
  if (!s.enabled_key.empty()) {
    const auto it = g_values.find(s.enabled_key);
    return it != g_values.end() && Truthy(it->second);
  }
  if (!s.enabled_any.empty()) {
    for (const auto& key : s.enabled_any) {
      const auto it = g_values.find(key);
      if (it != g_values.end() && Truthy(it->second)) return true;
    }
    return false;
  }
  // 没有 enabled/enabledAny 条件的（sleepWhenIdle / wakeSchedules 驱动）：由 sleeping 控制
  // （Kibo TickLua 只看 enabled/enabledAny，sleeping 是独立状态）
  return true;
}

long long IntervalLocked(const Schedule& s) {
  long long iv = s.interval_ms;
  if (!s.interval_key.empty()) {
    const auto it = g_values.find(s.interval_key);
    if (it != g_values.end() && it->second.kind == Setting::kNum) {
      const double scaled = it->second.n * s.interval_scale;
      if (scaled > 16) iv = static_cast<long long>(scaled);
    }
  }
  if (iv < 16) iv = 16;
  if (iv > 10000) iv = 10000;
  return iv;
}

// Kibo ResetSchedule/ResetModuleSchedules：动作/值变化时把该模块失败的 schedule 复位。
void ResetModuleSchedulesLocked(const std::string& module) {
  for (Schedule& s : g_schedules) {
    if (s.module != module || !s.failed) continue;
    s.failed = false;
    s.sleeping = false;
    s.next_due = 0;
    s.errors = 0;
    s.logged_error.clear();
  }
}

// Kibo WakeModuleSchedules：动作触发后唤醒该模块的 sleepWhenIdle 调度
// （exploration.tick / tasks.poll / utility.radar / story.pollGuide 靠这个开始轮询）。
void WakeModuleSchedulesLocked(const std::string& module) {
  for (Schedule& s : g_schedules) {
    if (s.module != module || !s.sleep_when_idle) continue;
    s.sleeping = false;
    s.next_due = 0;
  }
}

Schedule* FindScheduleLocked(const std::string& id) {
  for (Schedule& s : g_schedules) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

// 和 Kibo RefreshAvailability 的 lua 分支一致：
//   module.initialize=true  -> 看模块是否加载成功；
//   action_only（rewards/home_inventory，initialize=false）-> Lua 就绪即可。
// 不再等"全部启动步骤跑完"（旧实现要 g_booted），模块可用即可上报，菜单逐批变"已接入"。
bool FeatureAvailableLocked(const Feature& f) {
  if (!g_parsed || !g_lua_ready || !f.available) return false;
  if (f.backend != "lua") return false;
  const auto it = g_module_idx.find(f.module);
  if (it != g_module_idx.end() && g_modules[it->second].initialize) {
    return g_modules[it->second].available;
  }
  return true;
}

int RegisteredCountLocked() {
  int n = 0;
  for (const Feature& f : g_features) {
    if (FeatureAvailableLocked(f)) ++n;
  }
  return n;
}

void LogBootSummaryLocked() {
  int loaded = 0;
  std::string failed;
  for (const Module& m : g_modules) {
    if (m.available) ++loaded;
    else if (m.initialize) {
      if (!failed.empty()) failed += ",";
      failed += m.name;
    }
  }
  LOGI("lua: catalog ready modules=%d/%zu features=%d schedules=%zu%s%s", loaded, g_modules.size(),
       RegisteredCountLocked(), g_schedules.size(), failed.empty() ? "" : " failed=",
       failed.c_str());
}

// 首轮尝试完但仍有模块没起来：只打一次（之后靠 1s 重试，成功后再打 ready 摘要）。
void MaybeLogBootStateLocked() {
  bool all_available = true;
  bool all_attempted = true;
  for (const Module& m : g_modules) {
    if (!m.initialize) continue;
    if (!m.available) all_available = false;
    if (!m.attempted) all_attempted = false;
  }
  if (all_available) {
    if (!g_booted) {
      g_booted = true;
      if (!g_boot_logged) {
        g_boot_logged = true;
        LogBootSummaryLocked();
      }
    }
    return;
  }
  if (all_attempted && !g_boot_logged) {
    g_boot_logged = true;
    std::string failed;
    for (const Module& m : g_modules) {
      if (!m.initialize || m.available) continue;
      if (!failed.empty()) failed += ",";
      failed += m.name;
    }
    LOGW("lua: catalog 模块首轮未全部就绪（1s 间隔重试）failed=%s", failed.c_str());
  }
}

}  // namespace

bool LoadFromJson(const char* json_or_null) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_parsed || g_parse_failed) return g_parsed;
  const char* text = (json_or_null && *json_or_null) ? json_or_null : assets::kCatalogJson;
  if (!ParseLocked(text)) g_parse_failed = true;
  return g_parsed;
}

void OnLuaThreadTick(LuaState* L) {
  enum class Kind { kNone, kLoad, kApply, kDirty, kSchedule };
  Kind kind = Kind::kNone;
  size_t module_index = 0;
  size_t schedule_index = 0;
  std::string dirty_name;
  std::string chunk;
  long long schedule_interval = 1000;

  {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureParsedLocked();
    if (!g_parsed) return;
    // 第一次在游戏 Lua 线程上跑 tick = 桥已 armed、VM 可调用；从这一刻起 catalog 可执行。
    g_lua_ready = true;
    const long long now = NowMs();

    // 1) 模块加载（对齐 Kibo InitializeLua）：按 catalog 顺序，一个 tick 最多加载一个；
    //    失败的模块 1s 后重试，直到成功（PC 是每秒把未加载的模块重跑一遍）。
    for (size_t i = 0; i < g_modules.size(); ++i) {
      Module& m = g_modules[i];
      if (!m.initialize || m.available || m.source.empty()) continue;
      if (now < m.next_try_ms) continue;
      bool deps_ok = true;
      for (const std::string& dep : m.deps) {
        const auto d = g_module_idx.find(dep);
        if (d == g_module_idx.end() || !g_modules[d->second].available) {
          deps_ok = false;
          break;
        }
      }
      if (!deps_ok) continue;
      module_index = i;
      chunk = m.source;
      kind = Kind::kLoad;
      break;
    }

    // 2) 模块首次 apply（对齐 Kibo Apply 的 module.settings_applied=false 分支）
    if (kind == Kind::kNone) {
      for (size_t i = 0; i < g_modules.size(); ++i) {
        Module& m = g_modules[i];
        if (!m.available || m.applied || m.apply.empty()) continue;
        if (now < m.next_try_ms) continue;
        module_index = i;
        chunk = ExpandLocked(m.apply);
        kind = Kind::kApply;
        break;
      }
    }

    // 3) 菜单值变更 -> 该模块 apply 重跑（Kibo ResetModuleSchedules + settings_applied=false）
    if (kind == Kind::kNone) {
      for (auto it = g_dirty.begin(); it != g_dirty.end();) {
        const std::string name = *it;
        const auto mi = g_module_idx.find(name);
        if (mi == g_module_idx.end()) {
          it = g_dirty.erase(it);
          continue;
        }
        Module& m = g_modules[mi->second];
        // 模块还没起来：值表已记下新值，等模块可用后的首次 apply 自然带上，不必保留脏标记
        if (!m.available || m.apply.empty()) {
          it = g_dirty.erase(it);
          continue;
        }
        if (now < m.next_try_ms) {
          ++it;
          continue;
        }
        dirty_name = name;
        module_index = mi->second;
        chunk = ExpandLocked(m.apply);
        kind = Kind::kDirty;
        break;
      }
    }

    // 4) 周期任务（对齐 Kibo TickLua）：模块必须可用；sleepWhenIdle 的调度由动作唤醒。
    if (kind == Kind::kNone) {
      for (size_t i = 0; i < g_schedules.size(); ++i) {
        Schedule& s = g_schedules[i];
        if (s.failed || s.sleeping || now < s.next_due) continue;
        if (!ScheduleEnabledLocked(s)) continue;
        const auto mi = g_module_idx.find(s.module);
        if (mi == g_module_idx.end() || !g_modules[mi->second].available) continue;
        schedule_index = i;
        schedule_interval = IntervalLocked(s);
        chunk = ExpandLocked(s.tick);
        kind = Kind::kSchedule;
        break;
      }
    }
  }

  if (kind == Kind::kNone || chunk.empty()) return;
  std::string result;
  const int r = detail::ExecChunkOnLuaThread(L, chunk, &result);
  if (r == 0) return;  // 已在注入，本次放弃（状态不变，下次再试）

  // Kibo Evaluate()：Lua 跑通但返回 ERR|/error|/err|/fail 也算失败。
  const bool ok = (r == 1) && !ChunkFailed(result);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    const long long now = NowMs();
    if (kind == Kind::kLoad) {
      Module& m = g_modules[module_index];
      m.attempted = true;
      m.available = ok;
      if (ok) {
        m.error.clear();
        m.logged_error.clear();
        m.applied = false;
        m.next_try_ms = 0;
      } else {
        m.error = result;
        m.next_try_ms = now + 1000;
        if (result != m.logged_error) {
          m.logged_error = result;
          LOGE("lua: 模块 %s 加载失败（1s 后重试）: %s", m.name.c_str(), result.c_str());
        }
      }
      MaybeLogBootStateLocked();
    } else if (kind == Kind::kApply) {
      Module& m = g_modules[module_index];
      m.applied = ok;
      if (ok) {
        m.error.clear();
        m.logged_error.clear();
        m.next_try_ms = 0;
      } else {
        m.error = result;
        m.next_try_ms = now + 1000;
        if (result != m.logged_error) {
          m.logged_error = result;
          LOGW("lua: 模块 %s 初始 apply 失败（1s 后重试）: %s", m.name.c_str(), result.c_str());
        }
      }
    } else if (kind == Kind::kDirty) {
      Module& m = g_modules[module_index];
      if (ok) {
        m.applied = true;
        m.error.clear();
        m.logged_error.clear();
        g_dirty.erase(dirty_name);
      } else {
        m.error = result;
        m.next_try_ms = now + 1000;  // 保留脏标记，1s 后重试（PC 每帧重试，这里限流）
        if (result != m.logged_error) {
          m.logged_error = result;
          LOGW("lua: 模块 %s apply 失败（1s 后重试）: %s", m.name.c_str(), result.c_str());
        }
      }
    } else {
      Schedule& s = g_schedules[schedule_index];
      if (ok) {
        s.errors = 0;
        s.logged_error.clear();
        s.next_due = now + std::max<long long>(schedule_interval, 16);
        // Kibo TickLua：返回 idle/IDLE/IDLE|... 时 sleepWhenIdle 的调度进入休眠
        if (s.sleep_when_idle &&
            (result == "idle" || result == "IDLE" || result.compare(0, 5, "IDLE|") == 0)) {
          s.sleeping = true;
        }
        // Kibo wakeSchedules：本调度成功一次就唤醒依赖它的调度
        for (const std::string& wid : s.wake_ids) {
          Schedule* w = FindScheduleLocked(wid);
          if (w != nullptr) {
            w->sleeping = false;
            w->next_due = 0;
          }
        }
      } else {
        ++s.errors;
        // Kibo TickLua 的 terminal_result：explorationTick 返回失败即终止，不再退避重试
        const bool terminal = s.result_action == "explorationTick" && ChunkFailed(result);
        if (!terminal && s.max_consecutive_errors > 0 &&
            s.errors < s.max_consecutive_errors) {
          s.next_due = now + std::max<long long>(s.retry_backoff_ms, 1000);
          if (result != s.logged_error) {
            s.logged_error = result;
            LOGW("lua: schedule %s 失败(%d/%d): %s", s.id.c_str(), s.errors,
                 s.max_consecutive_errors, result.c_str());
          }
        } else {
          s.failed = true;
          LOGW("lua: schedule %s 连续失败，暂停: %s", s.id.c_str(), result.c_str());
        }
      }
    }
  }
}

bool Ready() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_booted;
}

bool SetValue(const char* control_id, double value) {
  if (!control_id || !*control_id) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  EnsureParsedLocked();
  if (!g_parsed) return false;
  const auto it = g_feature_idx.find(control_id);
  if (it == g_feature_idx.end()) return false;
  Feature& f = g_features[it->second];
  if (f.kind == "action") return false;

  Setting s;
  if (f.kind == "toggle") {
    s.kind = Setting::kBool;
    s.b = value != 0.0;
  } else if (f.kind == "integer") {
    s.kind = Setting::kNum;
    s.n = std::round(value);
  } else {
    s.kind = Setting::kNum;
    s.n = value;
  }
  g_values[f.key] = s;
  if (!f.module.empty()) {
    ResetModuleSchedulesLocked(f.module);  // Kibo Apply：值变化时复位该模块失败的 schedule
    g_dirty.insert(f.module);
  }
  return true;
}

bool SetText(const char* control_id, const char* text) {
  if (!control_id || !*control_id || !text) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  EnsureParsedLocked();
  if (!g_parsed) return false;
  const auto it = g_feature_idx.find(control_id);
  if (it == g_feature_idx.end()) return false;
  Feature& f = g_features[it->second];
  if (f.kind == "action") return false;
  Setting s;
  s.kind = Setting::kStr;
  s.s = text;
  g_values[f.key] = s;
  if (!f.module.empty()) {
    ResetModuleSchedulesLocked(f.module);
    g_dirty.insert(f.module);
  }
  return true;
}

bool RunAction(const char* control_id) {
  if (!control_id || !*control_id) return false;
  std::string chunk;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureParsedLocked();
    if (!g_parsed) return false;
    const auto it = g_feature_idx.find(control_id);
    if (it == g_feature_idx.end()) return false;
    Feature& f = g_features[it->second];
    if (f.kind != "action") return false;
    // Kibo Action()：控件当前不可用（Lua 未就绪 / 模块没加载）时不执行
    if (!FeatureAvailableLocked(f)) return false;
    // Kibo Action()：动作前复位该模块失败的调度，并唤醒 sleepWhenIdle 的轮询
    // （exploration.tick / tasks.poll / utility.radar / story.pollGuide 靠这个开始跑）
    ResetModuleSchedulesLocked(f.module);
    WakeModuleSchedulesLocked(f.module);
    if (f.execute_source) {
      const auto mit = g_module_idx.find(f.module);
      if (mit == g_module_idx.end()) return false;
      chunk = g_modules[mit->second].source;
    } else {
      chunk = ExpandLocked(f.command);
    }
  }
  if (chunk.empty()) return false;
  // tag=控件 id：执行完由 bridge 打 "lua: control <id> ok/failed: <结果>"（上机验证用）
  detail::EnqueueChunk(chunk, control_id);
  LOGI("lua: action %s 已排队（游戏 Lua 线程执行）", control_id);
  return true;
}

bool ControlRegistered(const char* control_id) {
  if (!control_id || !*control_id) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_parsed) return false;
  const auto it = g_feature_idx.find(control_id);
  if (it == g_feature_idx.end()) return false;
  return FeatureAvailableLocked(g_features[it->second]);
}

std::string RegisteredControlsJson() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_parsed || !g_lua_ready) return "[]";
  std::string out = "[";
  bool first = true;
  for (const Feature& f : g_features) {
    if (!FeatureAvailableLocked(f)) continue;
    if (!first) out += ',';
    first = false;
    out += '"';
    out += json::Escape(f.id);
    out += '"';
  }
  out += ']';
  return out;
}

std::string StatusJson() {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string out = "{\"booted\":";
  out += g_booted ? "true" : "false";
  out += ",\"luaReady\":";
  out += g_lua_ready ? "true" : "false";
  out += ",\"modules\":[";
  for (size_t i = 0; i < g_modules.size(); ++i) {
    if (i) out += ',';
    out += "{\"name\":\"";
    out += json::Escape(g_modules[i].name);
    out += "\",\"available\":";
    out += g_modules[i].available ? "true" : "false";
    if (!g_modules[i].error.empty()) {
      out += ",\"error\":\"";
      out += json::Escape(g_modules[i].error);
      out += '"';
    }
    out += '}';
  }
  out += "],\"registered\":";
  out += std::to_string(RegisteredCountLocked());
  out += ",\"dirty\":";
  out += std::to_string(g_dirty.size());
  out += ",\"error\":\"";
  out += json::Escape(g_last_error);
  out += "\"}";
  return out;
}

}  // namespace catalog
}  // namespace lua
}  // namespace kibo
