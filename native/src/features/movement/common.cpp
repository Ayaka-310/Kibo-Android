// 「视觉」「自由移动」两页的公共实现：名字缓存、可用性注册、菜单分发、每帧驱动。
// 对应 Kibo src/features/movement.cpp 的 BindRuntimeMetadata / Initialize / Set / Tick / Stop。
//
// 线程模型（重要）：
//   * 菜单命令从 IPC 线程进来（kibo::features::ApplySet），游戏方法必须在游戏线程调用，
//     所以命令先进队列，由挂在 UnityEngine.Time::get_deltaTime 上的 detour 在游戏线程消费。
//   * kibo::features::TickAll() 走的是 150ms 的普通线程：movement::Tick() 只做「确保每帧驱动已装」，
//     不在该线程调用任何游戏方法（未解析名字时也只是惰性重试，不刷屏）。
#include "features/movement/common.hpp"
#include "kibo/vulkan_esp.hpp"

#include "features/movement/movement_uid.hpp"
#include "features/battle/common.hpp"
#include "features/world/world_features.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "log.hpp"

namespace kibo {
namespace features {
namespace movement {
namespace {

// ---------------------------------------------------------------- 名字缓存
struct MethodEntry {
  void* fn;
  std::uint64_t retry_ms;  // 0 = 已命中；否则到点前不再查
};
struct FieldEntry {
  bool has;
  uintptr_t offset;
  std::uint64_t retry_ms;
};

std::mutex g_method_mu;
std::map<std::string, MethodEntry> g_methods;
std::mutex g_field_mu;
std::map<std::string, FieldEntry> g_fields;

// ---------------------------------------------------------------- 日志去重
std::mutex g_log_mu;
std::map<std::string, bool> g_logged;

std::string MethodKey(const char* name, int argc) {
  return std::string(name ? name : "") + "#" + std::to_string(argc);
}

FieldEntry LookupField(const char* name) {
  if (name == nullptr || *name == '\0') return FieldEntry{false, 0, 0};
  const std::string key(name);
  {
    std::lock_guard<std::mutex> lock(g_field_mu);
    const auto it = g_fields.find(key);
    if (it != g_fields.end() && (it->second.has || NowMs() < it->second.retry_ms)) return it->second;
  }
  FieldEntry entry{false, 0, 0};
  if (game::Ready()) {
    entry.has = game::HasField(name);
    entry.offset = entry.has ? game::FieldOffset(name) : 0;
  }
  entry.retry_ms = entry.has ? 0 : NowMs() + 1000;
  {
    std::lock_guard<std::mutex> lock(g_field_mu);
    g_fields[key] = entry;
  }
  if (!entry.has) LogOnce((std::string("field:") + key).c_str(), "字段未解析到：%s，相关控件不可用", name);
  return entry;
}

const char* Bare(const char* key) {
  constexpr char kPrefix[] = "movement.";
  if (key == nullptr) return "";
  if (std::strncmp(key, kPrefix, sizeof(kPrefix) - 1) == 0) return key + sizeof(kPrefix) - 1;
  return key;
}

// 只接自己的 id：spec/menu.json 的 "movement.*"，以及没有前缀的裸 key（Kibo settings key）。
// 带别的页前缀（battle./world./story./teleport./...）的 id 直接放行给别的模块，不 log。
bool IsOwnKey(const char* key) {
  if (key == nullptr || *key == '\0') return false;
  if (std::strncmp(key, "movement.", 9) == 0) return true;
  return std::strchr(key, '.') == nullptr;
}

bool Enabled(double value) { return value != 0.0; }

// ---------------------------------------------------------------- 设置命令队列（游戏线程消费）
struct PendingOp {
  bool is_text;
  std::string key;
  double value;
  std::string text;
};

std::mutex g_pending_mu;
std::vector<PendingOp> g_pending;

void Enqueue(PendingOp op) {
  std::lock_guard<std::mutex> lock(g_pending_mu);
  g_pending.push_back(std::move(op));
}

std::vector<PendingOp> TakePending() {
  std::vector<PendingOp> ops;
  std::lock_guard<std::mutex> lock(g_pending_mu);
  ops.swap(g_pending);
  return ops;
}

bool ApplyNow(const char* key, double value);
bool ApplyTextNow(const char* key, const char* text);

void DrainPending() {
  std::vector<PendingOp> ops = TakePending();
  for (PendingOp& op : ops) {
    if (op.is_text) {
      ApplyTextNow(op.key.c_str(), op.text.c_str());
    } else {
      ApplyNow(op.key.c_str(), op.value);
    }
  }
}

// ---------------------------------------------------------------- 每帧驱动（get_deltaTime hook）
using DeltaTimeFn = float (*)(void* method_info);
DeltaTimeFn g_original_delta = nullptr;
std::atomic<bool> g_started{false};
std::atomic<bool> g_tick_hook{false};
std::atomic<bool> g_ticking{false};
std::atomic<std::uint64_t> g_last_tick_ns{0};
// Present/driver 每帧调用 TickFrame 后置位：命令队列从这里（游戏线程）排空。
// 没有每帧驱动时（理论上不会发生）才退化成"调用线程直接应用"。
std::atomic<bool> g_frame_driver{false};
std::atomic<bool> g_frame_driver_logged{false};

namespace {
void TickImpl(float dt) {
  DrainPending();
  move::TickMove(dt);
  visual::TickVisual();
}
}  // namespace

float DeltaTimeDetour(void* method_info) {
  const float dt = g_original_delta ? g_original_delta(method_info) : 0.016f;
  // 心跳：确认 detour 真的在被调用。若 ACE 检测后"悄悄还原"了 hook，这里会停止增长。
  {
    static std::atomic<uint64_t> s_calls{0};
    static std::atomic<uint64_t> s_last_log_ms{0};
    static std::atomic<uint64_t> s_last_count{0};
    const uint64_t n = ++s_calls;
    const uint64_t now = NowMs();
    const uint64_t last = s_last_log_ms.load(std::memory_order_relaxed);
    if (now - last >= 5000 && s_last_log_ms.compare_exchange_strong(
                                  const_cast<uint64_t&>(last), now)) {
      const uint64_t prev = s_last_count.exchange(n);
      LOGI("[Kibo/movement] detour 心跳：累计 %llu 次，最近 5s %llu 次",
           static_cast<unsigned long long>(n), static_cast<unsigned long long>(n - prev));
    }
  }
  const std::uint64_t now = NowNs();
  if (now - g_last_tick_ns.load(std::memory_order_relaxed) >= 1000000ULL) {
    bool expected = false;
    if (g_ticking.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      g_last_tick_ns.store(now, std::memory_order_relaxed);
      g_frame_driver.store(true, std::memory_order_release);  // 命令队列从这里排空（游戏线程）
      if (!g_frame_driver_logged.exchange(true)) {
        LOGI("[Kibo/movement] 每帧驱动已接入：UnityEngine.Time.get_deltaTime（dt=%.4f）", dt);
      }
      TickImpl((dt > 0.0f && dt < 0.1f) ? dt : 0.016f);
      // 传送/世界模块：动作队列与分帧必须在 Unity 游戏线程排空
      kibo::world::TickGameThread();
      // 战斗模块：Tick* 会读/写 IL2CPP 对象，必须在游戏线程跑（后台线程跑会 SIGSEGV，
      // 见 2026-12-08 15:44 crash: battle::TickProps <- features::TickAll）。
      static unsigned s_battle_tick = 0;
      ++s_battle_tick;
      kibo::battle::TickInvincible(s_battle_tick);
      kibo::battle::TickProps(s_battle_tick);
      kibo::battle::TickMonster(s_battle_tick);
      g_ticking.store(false, std::memory_order_release);
    }
  }
  return dt;
}

}  // namespace

// ---------------------------------------------------------------- 名字解析
void* Method(const char* name, int argc) {
  if (name == nullptr || *name == '\0' || argc < 0) return nullptr;
  const std::string key = MethodKey(name, argc);
  {
    std::lock_guard<std::mutex> lock(g_method_mu);
    const auto it = g_methods.find(key);
    if (it != g_methods.end() && (it->second.fn != nullptr || NowMs() < it->second.retry_ms)) {
      return it->second.fn;
    }
  }
  void* fn = game::Ready() ? game::Method(name, argc) : nullptr;
  {
    std::lock_guard<std::mutex> lock(g_method_mu);
    MethodEntry& entry = g_methods[key];
    entry.fn = fn;
    entry.retry_ms = fn ? 0 : NowMs() + 1000;
  }
  if (fn == nullptr) {
    LogOnce(("method:" + key).c_str(), "方法未解析到：%s(argc=%d)，相关控件注册为不可用", name, argc);
  }
  return fn;
}

bool HasMethod(const char* name, int argc) { return Method(name, argc) != nullptr; }
bool HasField(const char* name) { return LookupField(name).has; }

// IL2CPP 隐藏的 MethodInfo*：game::Method 解析成功时会把 fn -> MethodInfo 登记进表，
// 这里按函数指针反查（PC 端 Kibo 的每次 Invoke 都带真实 MethodInfo；传 nullptr 的方法
// 里如果有泛型/类型初始化就会失效甚至崩）。查不到只 log 前 8 次，不刷屏。
void* MethodInfoOf(void* fn) {
  if (fn == nullptr) return nullptr;
  void* mi = game::MethodInfoForPointer(fn);
  if (mi == nullptr) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) {
      LOGW("[Kibo/movement] MethodInfo 反查为空（fn=%p），按 nullptr 调用（该方法可能不生效）", fn);
    }
  }
  return mi;
}
uintptr_t Field(const char* name) {
  const FieldEntry entry = LookupField(name);
  return entry.has ? entry.offset : 0;
}

// ---------------------------------------------------------------- 日志
void LogOnce(const char* key, const char* fmt, ...) {
  if (key == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(g_log_mu);
    if (!g_logged.emplace(key, true).second) return;
  }
  char buffer[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  LOGW("[Kibo/movement] %s", buffer);
}

bool LogFailOnce(const char* key, const char* fmt, ...) {
  if (key == nullptr) return false;
  {
    std::lock_guard<std::mutex> lock(g_log_mu);
    if (!g_logged.emplace(key, true).second) return false;
  }
  char buffer[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  LOGW("[Kibo/movement] %s", buffer);
  return false;
}

std::uint64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec) / 1000000ULL;
}

std::uint64_t NowNs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

bool CheckNeeds(const char* key, std::initializer_list<Need> needs) {
  bool ok = true;
  for (const Need& need : needs) {
    const bool present = need.argc >= 0 ? HasMethod(need.name, need.argc) : HasField(need.name);
    if (!present) ok = false;
  }
  if (!ok) {
    LogOnce((std::string("needs:") + (key ? key : "")).c_str(),
            "%s 依赖的游戏名字未解析到（RVA 表未就绪时属预期），控件注册为不可用", key ? key : "");
  }
  return ok;
}

// ---------------------------------------------------------------- hook
bool EnsureHookRuntime() {
  static std::mutex mu;
  static int state = 0;  // 0=未初始化 1=可用 -1=失败
  std::lock_guard<std::mutex> lock(mu);
  if (state != 0) return state == 1;
  const MH_STATUS status = MH_Initialize();
  state = (status == MH_OK || status == MH_ERROR_ALREADY_INITIALIZED) ? 1 : -1;
  if (state < 0) {
    LogOnce("hook:init", "hook 后端初始化失败：%s（相关功能降级为不可用）",
            MH_StatusToString(status));
  }
  return state == 1;
}

bool InstallHook(void* target, void* detour, void** original, const char* key) {
  if (target == nullptr || detour == nullptr) {
    return LogFailOnce((std::string("hook:null:") + (key ? key : "")).c_str(),
                       "hook %s 目标为空（名字未解析到），功能降级为不可用", key ? key : "");
  }
  if (!EnsureHookRuntime()) return false;
  MH_STATUS status = MH_CreateHook(target, detour, original);
  if (status == MH_ERROR_ALREADY_CREATED) status = MH_OK;
  if (status == MH_OK) status = MH_EnableHook(target);
  if (status != MH_OK) {
    return LogFailOnce((std::string("hook:fail:") + (key ? key : "")).c_str(),
                       "hook %s 安装失败：%s，功能降级为可用但可能不生效",
                       key ? key : "", MH_StatusToString(status));
  }
  return true;
}

// ---------------------------------------------------------------- 菜单分发
bool Unavailable(const char* control_key) {
  return LogFailOnce((std::string("unavailable:") + (control_key ? control_key : "")).c_str(),
                     "%s 暂未实现（见 docs/features/movement.md：缺游戏侧能力）",
                     control_key ? control_key : "");
}

namespace {
// 真正的应用逻辑：只在游戏线程（get_deltaTime detour 或调用方本来就是游戏线程）执行。
bool ApplyNow(const char* key, double value) {
  const char* bare = Bare(key);
  if (std::strcmp(bare, "__restore_all") == 0) {  // Stop() 的排队形态
    visual::RestoreAll();
    move::RestoreAll();
    uid::RestoreAll();
    return true;
  }
  if (std::strcmp(bare, "fpsUnlock") == 0) return visual::SetFpsUnlock(Enabled(value));
  if (std::strcmp(bare, "targetFps") == 0) return visual::SetTargetFps(static_cast<int>(value));
  if (std::strcmp(bare, "unlimitedFps") == 0) return visual::SetUnlimitedFps(Enabled(value));
  if (std::strcmp(bare, "fov") == 0) return visual::SetFovEnabled(Enabled(value));
  if (std::strcmp(bare, "fovValue") == 0) return visual::SetFovValue(static_cast<float>(value));
  if (std::strcmp(bare, "noFade") == 0) return visual::SetNoFade(Enabled(value));
  if (std::strcmp(bare, "hideUi") == 0) return visual::SetHideUi(Enabled(value));
  // 自定义 UID（安卓版）：数值型 UID 字段写 PlayerInfoData.id（见 movement_uid.cpp）
  if (std::strcmp(bare, "customUid") == 0) return uid::SetEnabled(Enabled(value));
  if (std::strcmp(bare, "customUidText") == 0) {
    LogOnce("uid:setnum", "customUidText 是文本控件（十进制字符串），应走 SetText 下发");
    return false;
  }
  if (std::strncmp(bare, "esp", 3) == 0) return Unavailable(bare);
  if (std::strcmp(bare, "gameSpeed") == 0) return move::SetGameSpeed(Enabled(value));
  if (std::strcmp(bare, "gameMultiplier") == 0) {
    return move::SetGameMultiplier(static_cast<float>(value));
  }
  if (std::strcmp(bare, "moveSpeed") == 0) return move::SetMoveSpeed(Enabled(value));
  if (std::strcmp(bare, "moveMultiplier") == 0) {
    return move::SetMoveMultiplier(static_cast<float>(value));
  }
  if (std::strcmp(bare, "infiniteSprint") == 0) return move::SetInfiniteSprint(Enabled(value));
  if (std::strcmp(bare, "freeMove") == 0) return move::SetFreeMove(Enabled(value));
  if (std::strcmp(bare, "flightSpeed") == 0) return move::SetFlightSpeed(static_cast<float>(value));
  // movement.* 里也有传送页的 key（teleportX / readPosition / collect* …），那属 world 模块。
  // 这里静默返回 false 让 ApplySet 继续问 battle/world，避免误 log / 误接管。
  return false;
}

bool ApplyTextNow(const char* key, const char* value) {
  (void)value;
  const char* bare = Bare(key);
  if (std::strcmp(bare, "customUidText") == 0) return uid::SetText(value);
  return false;  // 其它文本 key（collectKeyword 等）属 world 模块，静默放行
}

// 本模块真正接管的裸 key（Kibo settings key）。必须在入队前同步判断归属：
// dispatch 的 ApplySet 按 world -> movement -> battle -> lua 顺序问，
// 不是我们的裸 key 必须立刻返回 false，否则会把别的模块的按钮吞掉。
bool OwnsApplyKey(const char* bare) {
  static const char* const kKeys[] = {
      "fpsUnlock", "targetFps", "unlimitedFps", "fov", "fovValue", "noFade",
      "hideUi", "customUid", "gameSpeed", "gameMultiplier", "moveSpeed",
      "moveMultiplier", "infiniteSprint", "freeMove", "flightSpeed", "__restore_all"};
  for (const char* key : kKeys) {
    if (std::strcmp(bare, key) == 0) return true;
  }
  // esp*（13 个控件）归本模块但当前注册为不可用：入队后 ApplyNow 只 log 一次
  return std::strncmp(bare, "esp", 3) == 0;
}
}  // namespace

bool Set(const char* key, double value) {
  if (!IsOwnKey(key)) return false;  // 别的页的 id：静默放行（ApplySet 会继续问 battle/world）
  if (!OwnsApplyKey(Bare(key))) return false;  // 不是本模块的裸 key：交回 dispatch 继续问
  if (!game::Ready()) {
    return LogFailOnce("game:notready",
                       "RVA 表/游戏进程未就绪，视觉与自由移动功能全部不可用（不崩、不重试刷屏）");
  }
  Start();
  PendingOp op{false, key, value, std::string()};
  if (g_frame_driver.load(std::memory_order_acquire)) {
    Enqueue(std::move(op));  // 游戏线程（Present 帧）下一帧消费，与 PC 的 Tick 一致
    return true;
  }
  // 每帧驱动还没跑起来（首次 Present 之前）：退化到调用线程直接应用，只 log 一次。
  LogOnce("apply:no-frame-driver",
          "每帧驱动（Present TickFrame）尚未运行：设置先在调用线程直接应用（非游戏线程时可能不安全）");
  return ApplyNow(key, value);
}

bool SetText(const char* key, const char* value) {
  if (!IsOwnKey(key)) return false;
  if (std::strcmp(Bare(key), "customUidText") != 0) return false;  // collectKeyword 属 world
  if (!game::Ready()) return false;
  Start();
  PendingOp op{true, key, 0.0, std::string(value ? value : "")};
  if (g_frame_driver.load(std::memory_order_acquire)) {
    Enqueue(std::move(op));
    return true;
  }
  LogOnce("applytext:no-frame-driver",
          "每帧驱动（Present TickFrame）尚未运行：文本设置先在调用线程直接应用（非游戏线程时可能不安全）");
  return ApplyTextNow(key, value);
}

// ---------------------------------------------------------------- 注册 / 驱动
void RegisterFeatures() {
  static std::once_flag once;
  std::call_once(once, [] {
    // 视觉页（spec/menu.json page visual）
    game::RegisterFeature("movement.fpsUnlock", &visual::AvailableFps);
    game::RegisterFeature("movement.unlimitedFps", &visual::AvailableFps);
    game::RegisterFeature("movement.targetFps", &visual::AvailableFps);
    game::RegisterFeature("movement.fov", &visual::AvailableFov);
    game::RegisterFeature("movement.fovValue", &visual::AvailableFov);
    game::RegisterFeature("movement.noFade", &visual::AvailableNoFade);
    game::RegisterFeature("movement.hideUi", &visual::AvailableHideUi);
    // 自定义 UID（安卓版）：写 PlayerInfoData.id（uint32），见 movement_uid.cpp
    game::RegisterFeature("movement.customUid", &uid::Available);
    game::RegisterFeature("movement.customUidText", &uid::Available);
    // 视觉页 ESP 一组：属 M4（实体遍历 + 悬浮窗叠加渲染），本批次明确注册为不可用
    for (const char* id : {"movement.esp", "movement.espRange", "movement.espMonsters",
                           "movement.espBox", "movement.espHp", "movement.espName",
                           "movement.espDist", "movement.espToughness", "movement.espChests",
                           "movement.espItems", "movement.espTeleport", "movement.espDirection",
                           "movement.espShiny"}) {
      game::RegisterFeature(id, &kibo::vesp::AvailableEsp);
    }
    // 视觉页里的 utility.* 两项不属本模块（Kibo 里是 utility 后端），本批次无实现：
    // 明确注册 nullptr，菜单显示"未接入"而不是凭空消失。若后续有人实现，RegisterFeature 会覆盖。
    game::RegisterFeature("utility.noCamera", nullptr);
    game::RegisterFeature("utility.hideDamage", nullptr);
    // 自由移动页（spec/menu.json page movement）
    game::RegisterFeature("movement.freeMove", &move::AvailableFlight);
    game::RegisterFeature("movement.flightSpeed", &move::AvailableFlight);
    game::RegisterFeature("movement.moveSpeed", &move::AvailableMoveSpeed);
    game::RegisterFeature("movement.moveMultiplier", &move::AvailableMoveSpeed);
    game::RegisterFeature("movement.infiniteSprint", &move::AvailableSprint);
    // 游戏速度在 Kibo 里是 movement 后端 + Movement 分组（设置 key 没有独立页）。
    game::RegisterFeature("movement.gameSpeed", &move::AvailableGameSpeed);
    game::RegisterFeature("movement.gameMultiplier", &move::AvailableGameSpeed);
  });
}

// 注意：这里**不能**放"静态注册器"。
// .so 加载（JNI_OnLoad）时 il2cpp API 还没就绪，此时 RegisterFeatures() 会把所有名字
// 解析成 null 并被 call_once 永久记住 → 之后 API 就绪也永远不会再解析。
// 注册统一由 features::InitAll()（API 就绪后）触发。

// 每帧驱动用哪种 hook（只影响「驱动」，不影响功能自身的 hook：FOV / 去虚化 / 无限冲刺 /
// 飞行输入都按 PC 的时机装各自的 hook，见 movement_visual.cpp / movement_move.cpp）。
// 实测：把 Time.get_deltaTime 当每帧驱动时，detour 里做重活会让游戏 ~1 分钟内被 SIGKILL
// （无 tombstone，怀疑 ACE 扫描 libil2cpp 代码段）。所以默认关闭，改由 Present 帧
// （driver_present: vkQueuePresentKHR 包装 = PC 的 D3D Present）每帧调 TickFrame。
//   - false：不装 deltaTime hook；菜单命令入队，由 TickFrame 在游戏线程消费
//   - true ：deltaTime detour 里按 1ms 节流跑同一套 TickImpl（保留作对照/排查）
constexpr bool kUseInlineHookDriver = false;

bool Start() {
  if (!game::Ready()) return false;
  if (!kUseInlineHookDriver) {
    LogOnce("start:no-hook-mode",
            "[Kibo/movement] 不 patch 游戏代码：每帧驱动走 Present 帧 TickFrame，菜单命令入队后由它消费");
    return true;
  }
  if (g_started.load(std::memory_order_acquire)) return g_tick_hook.load(std::memory_order_acquire);
  g_started.store(true, std::memory_order_release);
  void* delta_time = Method("UnityEngine.Time::get_deltaTime", 0);
  if (delta_time == nullptr) {
    // 名字没解析到：不装假驱动（Method 已经 log 过一次），等下次 Start 重试。
    g_started.store(false, std::memory_order_release);
    LogOnce("start:no-deltatime",
            "UnityEngine.Time::get_deltaTime 未解析到，暂无法每帧驱动（相关功能会等名字就绪）");
    return false;
  }
  if (InstallHook(delta_time, reinterpret_cast<void*>(&DeltaTimeDetour),
                  reinterpret_cast<void**>(&g_original_delta), "tick:deltaTime")) {
    g_tick_hook.store(true, std::memory_order_release);
    LOGI("[Kibo/movement] 每帧驱动已接入 UnityEngine.Time::get_deltaTime");
    return true;
  }
  g_started.store(false, std::memory_order_release);
  return false;
}

// 游戏线程每帧入口（driver_present / driver_egl / driver_vulkan 在 Present 之后调用）。
// 对应 PC 的 Application::FrameTick -> movement::Tick()：
//   1) 排空菜单命令队列；
//   2) move::TickMove(dt)（飞行/移速/无限冲刺）；
//   3) visual::TickVisual()（FOV 每帧对齐，帧率/隐藏 UI 每 250ms 重放）。
// dt 与 PC 的 QueryPerformanceCounter 一致：用两次 present 的间隔，非法值退回 0.016。
void TickFrame(float dt) {
  if (!game::Ready()) return;
  static std::uint64_t last_ns = 0;
  const std::uint64_t now = NowNs();
  float measured = dt;
  if (last_ns != 0 && now > last_ns) {
    measured = static_cast<float>(static_cast<double>(now - last_ns) / 1e9);
  }
  last_ns = now;
  g_frame_driver.store(true, std::memory_order_release);
  if (!g_frame_driver_logged.exchange(true)) {
    LOGI("[Kibo/movement] 每帧驱动已接入：Present 帧 TickFrame（dt 取自 present 间隔）");
  }
  // 自定义 UID：开关期间每 2s 校验一次（游戏线程；被服务器回写时补写）。
  uid::TickFrame();
  TickImpl(measured > 0.0f && measured < 0.1f ? measured : 0.016f);
}

// kibo::features::TickAll() 每 150ms 在普通线程调用：绝不在这里调用游戏方法。
void Tick() {
  if (!game::Ready()) return;
  if (g_frame_driver.load(std::memory_order_acquire)) return;  // 命令由 TickFrame 在游戏线程排空
  Start();
  DrainPending();
}

void Stop() {
  // 恢复也要在游戏线程做；有每帧驱动就排队，没有就退化直接做（通常是退出/关闭悬浮窗时）。
  if (g_frame_driver.load(std::memory_order_acquire)) {
    PendingOp op{false, "__restore_all", 1.0, std::string()};
    Enqueue(std::move(op));
    return;
  }
  visual::RestoreAll();
  move::RestoreAll();
  uid::RestoreAll();
}

void SetFlightInput(float forward, float strafe, float up, bool boost) {
  move::SetFlightInput(forward, strafe, up, boost);
}

}  // namespace movement
}  // namespace features
}  // namespace kibo
