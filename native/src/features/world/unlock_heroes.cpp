// P3.2：满级满命（world.heroMaxLevel / world.heroMaxTuning）。
//
// 逐条移植 PC src/features/world.cpp：
//   TuningAvailable()  637-640  -> Bind() 的绑定门（+ get_inLoading 门控）
//   ApplyTuning()      648-668  -> ApplyWrites()（遍历 HeroData，写 lv=100 / rank,star,grade=6）
//   WriteTuning()      613-620  -> WriteOne()（original/applied 快照规则与 PC 一致）
//   RestoreTuning()    628-636  -> RestoreKind()（保留当前仍开启那一类的记录）
//   Set 分支           2528-2531 -> SetFlag()（只改标志 + RestoreTuning + 下一帧重算）
//   HeroData 绑定名    1829-1872 -> Bind()（lv/heroRank/heroStar/heroGrade、
//                                  HeroStore.<heroDic>k__BackingField、MyPlayerData.heroData）
//   loading 门         1954      -> Loading()（Azur.Gameplay.Flows.GameFlow::get_inLoading 静态）
//
// 安全约束（Lead 2026-12-09 裁决）：
//   1) 默认关闭，只有显式打开才写；关闭时逐字段还原原值。
//   2) 写前快照原值 + 对象身份（klass/指针）并打日志。
//   3) 对象失效（重登/换角色/GC）跳过并 WARN，等用户重新点。
//   4) 日志明确"本地修改，服务器/重登后可能被覆盖"。
//   5) get_inLoading()==true 时不写，登记后由 Tick 补写。
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_heroes.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"

namespace kibo {
namespace world {
namespace unlock_heroes {
namespace {

api::Table& T() { return api::Get(); }

std::mutex g_mu;
std::string g_missing;
std::string g_error;
bool g_bound = false;
bool g_max_level = false;
bool g_max_tuning = false;
bool g_pending = false;
uint64_t g_next_retry = 0;

// 写入前快照：obj 用 il2cpp_gchandle 保活（防止 GC 后写野指针），klass 用于还原前校验身份。
struct Change {
  void* handle = nullptr;
  void* obj = nullptr;
  void* klass = nullptr;
  void* field = nullptr;
  int32_t original = 0;
  int32_t applied = 0;
  int kind = 0;  // 0=满级(lv)，1=满命(rank/star/grade)
};
std::vector<Change> g_changes;
void* g_session_player = nullptr;
void* g_session_handle = nullptr;

struct Bindings {
  void* player_mgr_fn = nullptr;   // AzurWorld::get_playerMgr() 静态
  void* player_fn = nullptr;       // PlayerManager::get_myPlayerData()
  void* loading_fn = nullptr;      // GameFlow::get_inLoading() 静态
  void* hero = nullptr;            // Azur.Gameplay.PlayerModule.HeroData
  void* hero_store_field = nullptr;   // MyPlayerData::heroData
  uintptr_t hero_store_off = 0;
  void* hero_dic_field = nullptr;     // HeroStore::<heroDic>k__BackingField
  uintptr_t hero_dic_off = 0;
  void* lv_field = nullptr;
  void* rank_field = nullptr;
  void* star_field = nullptr;
  void* grade_field = nullptr;
} b;

// ---------------------------------------------------------------- 基础工具
bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }

void SetError(const char* what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what != nullptr ? what : "未知错误";
}

void SetError(const std::string& what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what;
}

const char* ErrorPtr() {
  static thread_local char buf[1024];
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(buf, sizeof(buf), "%s", g_error.empty() ? "满级满命未就绪" : g_error.c_str());
  return buf;
}

void* ClassOf(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }

void* FindFn(void* klass, const char* name, int argc) {
  if (klass == nullptr || T().class_get_method_from_name == nullptr) return nullptr;
  return T().class_get_method_from_name(klass, name, argc);
}

void* FindFld(void* klass, const char* name) {
  if (klass == nullptr || T().class_get_field_from_name == nullptr) return nullptr;
  return T().class_get_field_from_name(klass, name);
}

bool Invoke(void* fn, void* self, void** args, void** out) {
  if (fn == nullptr) {
    SetError("满级满命方法缺失（绑定不完整）");
    return false;
  }
  if (T().runtime_invoke == nullptr) {
    SetError("il2cpp_runtime_invoke 不可用");
    return false;
  }
  void* exc = nullptr;
  void* result = T().runtime_invoke(fn, self, args, &exc);
  if (exc != nullptr) {
    SetError("满级满命调用抛托管异常");
    return false;
  }
  if (out != nullptr) *out = result;
  return true;
}

int32_t ReadI32(void* obj, void* field) {
  int32_t value = 0;
  if (obj != nullptr && field != nullptr && T().field_get_value != nullptr)
    T().field_get_value(obj, field, &value);
  return value;
}

void WriteI32(void* obj, void* field, int32_t value) {
  if (obj != nullptr && field != nullptr && T().field_set_value != nullptr)
    T().field_set_value(obj, field, &value);
}

bool ReadRef(void* obj, void* field, void** out) {
  if (obj == nullptr || field == nullptr || T().field_get_value == nullptr) return false;
  void* value = nullptr;
  T().field_get_value(obj, field, &value);
  if (value == nullptr) return false;
  if (out != nullptr) *out = value;
  return true;
}

using GhNewFn = void* (*)(void*, int);
using GhFreeFn = void (*)(void*);
GhNewFn GhNew() {
  static GhNewFn fn = reinterpret_cast<GhNewFn>(kibo::api::RawExport("il2cpp_gchandle_new"));
  return fn;
}
GhFreeFn GhFree() {
  static GhFreeFn fn = reinterpret_cast<GhFreeFn>(kibo::api::RawExport("il2cpp_gchandle_free"));
  return fn;
}

struct Root {
  void* obj = nullptr;
  void* handle = nullptr;
  Root() = default;
  explicit Root(void* o) { Reset(o); }
  ~Root() { Reset(nullptr); }
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  void Reset(void* o) {
    if (handle != nullptr && GhFree() != nullptr) GhFree()(handle);
    handle = nullptr;
    obj = o;
    if (o != nullptr && GhNew() != nullptr) handle = GhNew()(o, 0);
  }
  void* Get() const { return obj; }
};

// ---------------------------------------------------------------- 绑定
bool AddMethod(void* klass, const char* name, int argc, void** slot, std::string* missing) {
  void* fn = FindFn(klass, name, argc);
  if (fn == nullptr) {
    missing->append(missing->empty() ? "" : ", ");
    missing->append(name);
    return false;
  }
  *slot = fn;
  return true;
}

bool AddField(void* klass, const char* name, void** slot, std::string* missing) {
  void* f = FindFld(klass, name);
  if (f == nullptr) {
    missing->append(missing->empty() ? "" : ", ");
    missing->append(name);
    return false;
  }
  *slot = f;
  return true;
}

bool Bind() {
  if (g_bound) return true;
  if (!OnGameThread()) {
    SetError("满级满命绑定需要在游戏线程解析");
    return false;
  }
  std::string missing;
  void* world = api::FindClass("Lens.Gameplay.Modules.Azur.AzurWorld");
  void* mgr = api::FindClass("Azur.Gameplay.PlayerModule.PlayerManager");
  void* player = api::FindClass("Azur.Gameplay.PlayerModule.MyPlayerData");
  void* store = api::FindClass("Azur.Gameplay.PlayerModule.HeroStore");
  void* flow = api::FindClass("Azur.Gameplay.Flows.GameFlow");
  b.hero = api::FindClass("Azur.Gameplay.PlayerModule.HeroData");
  bool ok = b.hero != nullptr;
  if (!ok) missing.append("Azur.Gameplay.PlayerModule.HeroData");
  auto need_class = [&](void* k, const char* name) {
    if (k != nullptr) return true;
    missing.append(missing.empty() ? "" : ", ");
    missing.append(name);
    return false;
  };
  ok = need_class(world, "Lens.Gameplay.Modules.Azur.AzurWorld") && ok;
  ok = need_class(mgr, "Azur.Gameplay.PlayerModule.PlayerManager") && ok;
  ok = need_class(player, "Azur.Gameplay.PlayerModule.MyPlayerData") && ok;
  ok = need_class(store, "Azur.Gameplay.PlayerModule.HeroStore") && ok;
  ok = need_class(flow, "Azur.Gameplay.Flows.GameFlow") && ok;
  if (world != nullptr) ok = AddMethod(world, "get_playerMgr", 0, &b.player_mgr_fn, &missing) && ok;
  if (mgr != nullptr) ok = AddMethod(mgr, "get_myPlayerData", 0, &b.player_fn, &missing) && ok;
  if (flow != nullptr) ok = AddMethod(flow, "get_inLoading", 0, &b.loading_fn, &missing) && ok;
  if (player != nullptr) ok = AddField(player, "heroData", &b.hero_store_field, &missing) && ok;
  if (store != nullptr)
    ok = AddField(store, "<heroDic>k__BackingField", &b.hero_dic_field, &missing) && ok;
  if (b.hero != nullptr) {
    ok = AddField(b.hero, "lv", &b.lv_field, &missing) && ok;
    ok = AddField(b.hero, "heroRank", &b.rank_field, &missing) && ok;
    ok = AddField(b.hero, "heroStar", &b.star_field, &missing) && ok;
    ok = AddField(b.hero, "heroGrade", &b.grade_field, &missing) && ok;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = missing;
    if (!ok) g_error = std::string("满级满命绑定不完整: ") + g_missing;
  }
  if (!ok) {
    LogOnce("unlock.heroes.bind", "[Kibo/world] 满级满命绑定失败：%s", g_missing.c_str());
    g_bound = false;
    return false;
  }
  g_bound = true;
  LogOnce("unlock.heroes.bind.ok", "[Kibo/world] 满级满命绑定完成（HeroData=%p）", b.hero);
  return true;
}

// ---------------------------------------------------------------- 游戏调用
// PC world.cpp:1954：GameFlow.get_inLoading() 静态，返回 System.Boolean。
bool Loading() {
  if (b.loading_fn == nullptr) {
    SetError("缺少 GameFlow.get_inLoading（无法安全判断加载状态）");
    return true;  // 保守：当成加载中，不写
  }
  void* box = nullptr;
  if (!Invoke(b.loading_fn, nullptr, nullptr, &box) || box == nullptr) return true;
  if (T().object_unbox == nullptr) return true;
  return *reinterpret_cast<uint8_t*>(T().object_unbox(box)) != 0;
}

bool EnsurePlayer(Root* out) {
  void* manager = nullptr;
  if (!Invoke(b.player_mgr_fn, nullptr, nullptr, &manager) || manager == nullptr) {
    SetError("取不到 PlayerManager（未进大厅/加载中）");
    return false;
  }
  Root manager_root(manager);
  void* player = nullptr;
  if (!Invoke(b.player_fn, manager, nullptr, &player) || player == nullptr) {
    SetError("取不到 MyPlayerData（未进入世界）");
    return false;
  }
  out->Reset(player);
  return true;
}

// 取 player.heroData -> HeroStore，再取 <heroDic>k__BackingField（Dictionary）。
bool EnsureHeroes(Root* player_out, Root* store_out, void** dict_out, std::string* error) {
  Root player;
  if (!EnsurePlayer(&player)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  void* store = nullptr;
  if (!ReadRef(player.Get(), b.hero_store_field, &store) || store == nullptr) {
    SetError("取不到 player.heroData（HeroStore 未激活）");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  Root store_root(store);
  void* dict = nullptr;
  if (!ReadRef(store, b.hero_dic_field, &dict) || dict == nullptr) {
    SetError("HeroStore.<heroDic> 为空");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (player_out != nullptr) player_out->Reset(player.Get());
  if (store_out != nullptr) store_out->Reset(store);
  if (dict_out != nullptr) *dict_out = dict;
  return true;
}

// Dictionary<,HeroData> 的 Values -> CopyTo(HeroData[], int)。
bool CollectHeroes(void* dict, std::vector<void*>* out, std::string* error) {
  out->clear();
  void* values = nullptr;
  if (!Invoke(FindFn(ClassOf(dict), "get_Values", 0), dict, nullptr, &values) || values == nullptr) {
    SetError("取英雄字典 Values 失败");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  Root values_root(values);
  void* count_box = nullptr;
  if (!Invoke(FindFn(ClassOf(values), "get_Count", 0), values, nullptr, &count_box)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  int32_t count = 0;
  if (count_box != nullptr && T().object_unbox != nullptr)
    count = *reinterpret_cast<int32_t*>(T().object_unbox(count_box));
  if (count < 0 || count > 65536) {
    SetError("英雄数量超出上限");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (count == 0) return true;
  void* arr = T().array_new != nullptr ? T().array_new(b.hero, static_cast<size_t>(count)) : nullptr;
  if (arr == nullptr) {
    SetError("分配 HeroData[] 失败");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  Root arr_root(arr);
  int32_t zero = 0;
  void* args[2] = {arr, &zero};
  if (!Invoke(FindFn(ClassOf(values), "CopyTo", 2), values, args, nullptr)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  void** data = reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(arr) + 0x20);
  out->assign(data, data + count);
  return true;
}

// PC world.cpp:613 WriteTuning()：original 只在第一次记录；此后 current!=applied 视为服务器新值。
bool WriteOne(void* hero, void* field, int32_t target, int kind, std::string* error) {
  if (hero == nullptr || field == nullptr) return false;
  if (ClassOf(hero) != b.hero) {
    LogOnce("unlock.heroes.foreign", "[Kibo/world] 满级满命：跳过非 HeroData 对象（klass=%p）",
            ClassOf(hero));
    return false;
  }
  const int32_t current = ReadI32(hero, field);
  if (current == target) return false;
  if (g_changes.size() >= 20000) {  // 上限保护：正常是英雄数 × 4，远低于此
    LogOnce("unlock.heroes.journal.cap",
            "[Kibo/world] 满级满命：还原记录超过 20000 项，停止继续写入（先关开关还原）");
    return false;
  }
  auto it = std::find_if(g_changes.begin(), g_changes.end(), [&](const Change& c) {
    return c.obj == hero && c.field == field;
  });
  if (it != g_changes.end()) {
    if (current != it->applied) it->original = current;
    it->applied = target;
    it->kind = kind;
  } else {
    Change c;
    c.obj = hero;
    c.klass = ClassOf(hero);
    c.field = field;
    c.original = current;
    c.applied = target;
    c.kind = kind;
    c.handle = GhNew() != nullptr ? GhNew()(hero, 0) : nullptr;
    g_changes.push_back(c);
  }
  WriteI32(hero, field, target);
  if (error != nullptr) error->clear();
  return true;
}

void ClearJournal() {
  for (auto& c : g_changes) {
    if (c.handle != nullptr && GhFree() != nullptr) GhFree()(c.handle);
  }
  g_changes.clear();
}

// PC world.cpp:628 RestoreTuning()：只还原指定类别的记录；写失败/对象失效跳过并 WARN。
size_t RestoreKind(int kind) {
  size_t restored = 0;
  size_t skipped = 0;
  for (auto it = g_changes.begin(); it != g_changes.end();) {
    if (it->kind != kind) {
      ++it;
      continue;
    }
    const bool class_ok = it->obj != nullptr && ClassOf(it->obj) == b.hero;
    const bool value_ok = class_ok && ReadI32(it->obj, it->field) == it->applied;
    if (class_ok && value_ok) {
      WriteI32(it->obj, it->field, it->original);
      ++restored;
    } else {
      ++skipped;
      LOGW("[Kibo/world] 满级满命：还原跳过一项（对象失效或被服务器改写，obj=%p field=%p 现值=%d 期望=%d）",
           it->obj, it->field, class_ok ? ReadI32(it->obj, it->field) : -1, it->applied);
    }
    if (it->handle != nullptr && GhFree() != nullptr) GhFree()(it->handle);
    it = g_changes.erase(it);
  }
  if (restored != 0 || skipped != 0) {
    LogAction("unlock.heroes.restore", "[Kibo/world] 满级满命：还原 %zu 项，跳过 %zu 项", restored,
              skipped);
  }
  return restored;
}

void LogSnapshot() {
  if (g_changes.empty()) return;
  const size_t n = g_changes.size();
  LogOnce("unlock.heroes.snapshot",
          "[Kibo/world] 满级满命：快照 %zu 项（HeroData klass=%p，首个 obj=%p field=%p 原值=%d 写入=%d）",
          n, b.hero, g_changes[0].obj, g_changes[0].field, g_changes[0].original,
          g_changes[0].applied);
}

// PC world.cpp:648 ApplyTuning()
bool ApplyWrites(std::string* error) {
  if (error != nullptr) error->clear();
  if (!g_max_level && !g_max_tuning) return true;
  if (Loading()) {
    g_pending = true;
    LogOnce("unlock.heroes.loading",
            "[Kibo/world] 满级满命：游戏加载中，暂缓写入（加载完成后自动补写）");
    return true;
  }
  Root player;
  Root store;
  void* dict = nullptr;
  if (!EnsureHeroes(&player, &store, &dict, error)) return false;
  // 换角色/重登：旧记录属于上一个 MyPlayerData，直接丢弃并 WARN（不写野指针）。
  if (g_session_player != nullptr && g_session_player != player.Get()) {
    LOGW("[Kibo/world] 满级满命：PlayerData 已更换，丢弃旧还原记录 %zu 项", g_changes.size());
    ClearJournal();
  }
  if (GhNew() == nullptr) {
    LogOnce("unlock.heroes.nogcroot",
            "[Kibo/world] 满级满命：缺少 il2cpp_gchandle_new，还原记录无 GC 根（失效时按 WARN 跳过，不写野指针）");
  }
  if (g_session_handle == nullptr && GhNew() != nullptr) {
    g_session_handle = GhNew()(player.Get(), 0);
  }
  g_session_player = player.Get();

  std::vector<void*> heroes;
  if (!CollectHeroes(dict, &heroes, error)) return false;
  size_t written = 0;
  size_t foreign = 0;
  for (void* hero : heroes) {
    if (hero == nullptr || ClassOf(hero) != b.hero) {
      ++foreign;
      continue;
    }
    if (g_max_level && WriteOne(hero, b.lv_field, 100, 0, error)) ++written;
    if (g_max_tuning) {
      if (WriteOne(hero, b.rank_field, 6, 1, error)) ++written;
      if (WriteOne(hero, b.star_field, 6, 1, error)) ++written;
      if (WriteOne(hero, b.grade_field, 6, 1, error)) ++written;
    }
  }
  LogSnapshot();
  LogAction("unlock.heroes.apply",
            "[Kibo/world] 满级满命：本次写入 %zu 项（英雄 %zu 个，跳过非 HeroData %zu 个）；"
            "这是本地修改，服务器/重登后可能被覆盖（关闭开关可还原原值）",
            written, heroes.size(), foreign);
  g_pending = false;
  return true;
}

bool SetFlag(int kind, bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "满级满命必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  bool& flag = kind == 0 ? g_max_level : g_max_tuning;
  if (flag == on) return true;
  flag = on;
  if (!on) {
    RestoreKind(kind);
    if (!g_max_level && !g_max_tuning) {
      ClearJournal();
      if (g_session_handle != nullptr && GhFree() != nullptr) GhFree()(g_session_handle);
      g_session_handle = nullptr;
      g_session_player = nullptr;
      g_pending = false;
    }
    return true;
  }
  return ApplyWrites(error);
}

}  // namespace

// ---------------------------------------------------------------- 对外接口
// 绑定失败不要永久判死：业务程序集(HybridCLR DHE)加载前查类必然失败，
// 这里每 2 秒重试一次，直到成功（日志仍节流）。
std::atomic<int> g_bind_gen{-1};

bool EnsureBindings() {
  // 事件驱动重试：只有"镜像列表代数"变化（HybridCLR 业务程序集加载完成/热更）才重新绑定。
  // 按时间轮询没意义：AOT 阶段查不到业务类，等多久都一样，必须等程序集真正到位。
  if (!g_bound) {
    const int gen = kibo::api::ImageGeneration();
    if (gen == g_bind_gen.load()) return false;
    g_bind_gen.store(gen);
  }
  if (g_bound) return true;
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  return Bind();
}

bool Ready() { return g_bound && api::Ready(); }

const char* Reason() {
  static thread_local char buf[1024];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "满级满命绑定不完整（缺 %s）", g_missing.c_str());
      return buf;
    }
  }
  if (!api::Ready()) return "il2cpp API 未就绪（等 names/rva 表）";
  if (!g_bound) return "满级满命绑定尚未解析（需在游戏线程调用一次）";
  return "";
}

bool MaxLevelOn() { return g_max_level; }
bool MaxTuningOn() { return g_max_tuning; }
bool SetMaxLevel(bool on, std::string* error) { return SetFlag(0, on, error); }
bool SetMaxTuning(bool on, std::string* error) { return SetFlag(1, on, error); }

void Tick(uint64_t now_ms) {
  if (!g_pending) return;
  if (now_ms < g_next_retry) return;
  g_next_retry = now_ms + 1000;
  if (!EnsureBindings()) return;  // 失败保持 pending
  std::string error;
  if (ApplyWrites(&error) && error.empty()) {
    LogAction("unlock.heroes.retry", "[Kibo/world] 满级满命：加载完成，已补写");
  }
}

}  // namespace unlock_heroes
}  // namespace world
}  // namespace kibo