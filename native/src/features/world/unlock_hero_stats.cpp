// P4：0 hook 两组。
//
// 组 1：heroLevel / heroRank / heroStar / heroGrade
//   PC 用 virtual_heroes 做虚拟值（需 1 hook + 40+ 绑定，见 docs/remaining-hooks.md #2）；
//   这里用**等价的真实数据写入**：直接写 HeroData.lv / heroRank / heroStar / heroGrade，
//   写前快照 original/applied（复用 P3.2 的 journal 模式），可 RestoreAll 还原。
//   PC 的取值校验：level 1..100、其余 0..6（world.cpp:2508），必须是整数。
//   真实数据 → Reason/日志注明"服务器可覆盖"。
//
// 组 2：refreshHeroes
//   PC world.cpp:963-987 RefreshModels()（0 hook）：
//     player.get_isMountMainControl() 为 true → 跳过；
//     player.formations 任一 formation 的 heroEntityCreateStatus/petEntityCreateStatus != 0 → 跳过；
//     否则 PlayerUnitAdapter.RefreshFormation(null, true)（PC 另有 100ms/900ms 节流）。
//
// 安全：所有写前快照+日志；对象失效/换玩家 → 跳过并 WARN，不写野指针；加载中不写（get_inLoading 门控）。
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_hero_stats.hpp"
#include "features/world/unlock_heroes.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"

namespace kibo {
namespace world {
namespace unlock_hero_stats {
namespace {

api::Table& T() { return api::Get(); }

std::mutex g_mu;
std::string g_stats_missing;
std::string g_refresh_missing;
std::string g_error;
bool g_stats_bound = false;
bool g_refresh_bound = false;
// 与 unlock_wardrobe.cpp / unlock_heroes.cpp 同款：绑定失败后每 2 秒才重试一次
// （HybridCLR 业务程序集加载前 HeroStore/HeroData 一定找不到，不能每帧重试）。
std::atomic<uint64_t> g_stats_next_try{0};
std::atomic<uint64_t> g_refresh_next_try{0};

struct Change {
  void* handle = nullptr;
  void* obj = nullptr;
  void* klass = nullptr;
  void* field = nullptr;
  int32_t original = 0;
  int32_t applied = 0;
  int stat = 0;  // 0=lv 1=rank 2=star 3=grade
};
std::vector<Change> g_changes;
void* g_session_player = nullptr;
void* g_session_handle = nullptr;

// 目标值：-1 = 未设置（未覆写）。四个 stat 各自独立。
int32_t g_target[4] = {-1, -1, -1, -1};

struct Bindings {
  void* player_mgr_fn = nullptr;  // AzurWorld::get_playerMgr() 静态
  void* player_fn = nullptr;      // PlayerManager::get_myPlayerData()
  void* loading_fn = nullptr;     // GameFlow::get_inLoading() 静态
  void* hero = nullptr;           // HeroData
  void* hero_store_field = nullptr;  // MyPlayerData::heroData
  void* hero_dic_field = nullptr;    // HeroStore::<heroDic>k__BackingField
  void* stat_fields[4] = {nullptr, nullptr, nullptr, nullptr};
  // refreshHeroes 追加
  void* adapter_fn = nullptr;   // PlayerManager::get_myPlayerUnitAdapter()
  void* refresh_fn = nullptr;   // PlayerUnitAdapter::RefreshFormation(Action,bool)
  void* mount_fn = nullptr;     // MyPlayerData::get_isMountMainControl()
  void* formations_field = nullptr;  // MyPlayerData::formations
  void* formation = nullptr;    // FormationHero
  void* hero_status_field = nullptr;  // FormationHero::heroEntityCreateStatus
  void* pet_status_field = nullptr;   // FormationHero::petEntityCreateStatus
  void* dispatch_fn = nullptr;  // HeroManager::DispatchRefreshMainPlayer() 静态（可选）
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
  std::snprintf(buf, sizeof(buf), "%s", g_error.empty() ? "英雄属性覆写未就绪" : g_error.c_str());
  return buf;
}

void* ClassOf(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }
void* ParentOf(void* klass) {
  using ParentFn = void* (*)(void*);
  static ParentFn fn = reinterpret_cast<ParentFn>(kibo::api::RawExport("il2cpp_class_get_parent"));
  return fn != nullptr && klass != nullptr ? fn(klass) : nullptr;
}
// 本类 → 基类（PlayerUnitAdapter/FormationHero 的部分成员在泛型/基类上）。
// 最终兜底：通用名字层解析（见 unlock_allheroes.cpp 注释）
void* FindByApiFallback(void* klass, const char* name, int argc) {
  using NameFn = const char* (*)(void*);
  static NameFn fn_name = reinterpret_cast<NameFn>(kibo::api::RawExport("il2cpp_class_get_name"));
  static NameFn fn_ns = reinterpret_cast<NameFn>(kibo::api::RawExport("il2cpp_class_get_namespace"));
  if (fn_name == nullptr || klass == nullptr || name == nullptr) return nullptr;
  const char* cn = fn_name(klass);
  if (cn == nullptr) return nullptr;
  const char* ns = fn_ns != nullptr ? fn_ns(klass) : nullptr;
  std::string full;
  if (ns != nullptr && *ns != 0) { full = ns; full += '.'; }
  full += cn; full += "::"; full += name;
  void* m = kibo::api::FindMethod(full.c_str(), argc);
  if (m != nullptr) LOGW("[Kibo/world] hero_refresh 走通用名字解析：%s(argc=%d)", full.c_str(), argc);
  return m;
}

void* FindFn(void* klass, const char* name, int argc) {
  if (klass == nullptr || T().class_get_method_from_name == nullptr) return nullptr;
  for (void* k = klass; k != nullptr; k = ParentOf(k)) {
    if (void* fn = T().class_get_method_from_name(k, name, argc)) {
      if (k != klass) LOGW("[Kibo/world] hero_refresh 绑定走基类：%s argc=%d", name, argc);
      return fn;
    }
  }
  if (void* m = FindByApiFallback(klass, name, argc)) return m;
  return nullptr;
}
void* FindFld(void* klass, const char* name) {
  if (klass == nullptr || T().class_get_field_from_name == nullptr) return nullptr;
  for (void* k = klass; k != nullptr; k = ParentOf(k)) {
    if (void* f = T().class_get_field_from_name(k, name)) return f;
  }
  return nullptr;
}
bool Invoke(void* fn, void* self, void** args, void** out) {
  if (fn == nullptr) {
    SetError("英雄方法缺失（绑定不完整）");
    return false;
  }
  if (T().runtime_invoke == nullptr) {
    SetError("il2cpp_runtime_invoke 不可用");
    return false;
  }
  void* exc = nullptr;
  void* result = T().runtime_invoke(fn, self, args, &exc);
  if (exc != nullptr) {
    SetError("英雄调用抛托管异常");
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

bool BindStats() {
  if (g_stats_bound) return true;
  if (!OnGameThread()) {
    SetError("英雄属性绑定需要在游戏线程解析");
    return false;
  }
  std::string missing;
  void* world = api::FindClass("Lens.Gameplay.Modules.Azur.AzurWorld");
  void* mgr = api::FindClass("Azur.Gameplay.PlayerModule.PlayerManager");
  void* player = api::FindClass("Azur.Gameplay.PlayerModule.MyPlayerData");
  void* store = api::FindClass("Azur.Gameplay.PlayerModule.HeroStore");
  void* flow = api::FindClass("Azur.Gameplay.Flows.GameFlow");
  b.hero = api::FindClass("Azur.Gameplay.PlayerModule.HeroData");
  bool ok = true;
  auto need = [&](void* k, const char* name) {
    if (k != nullptr) return true;
    missing.append(missing.empty() ? "" : ", ");
    missing.append(name);
    return false;
  };
  ok = need(world, "AzurWorld") && ok;
  ok = need(mgr, "PlayerManager") && ok;
  ok = need(player, "MyPlayerData") && ok;
  ok = need(store, "HeroStore") && ok;
  ok = need(flow, "GameFlow") && ok;
  ok = need(b.hero, "HeroData") && ok;
  if (world != nullptr) ok = AddMethod(world, "get_playerMgr", 0, &b.player_mgr_fn, &missing) && ok;
  if (mgr != nullptr) ok = AddMethod(mgr, "get_myPlayerData", 0, &b.player_fn, &missing) && ok;
  if (flow != nullptr) ok = AddMethod(flow, "get_inLoading", 0, &b.loading_fn, &missing) && ok;
  if (player != nullptr) ok = AddField(player, "heroData", &b.hero_store_field, &missing) && ok;
  if (store != nullptr) ok = AddField(store, "<heroDic>k__BackingField", &b.hero_dic_field, &missing) && ok;
  if (b.hero != nullptr) {
    ok = AddField(b.hero, "lv", &b.stat_fields[0], &missing) && ok;
    ok = AddField(b.hero, "heroRank", &b.stat_fields[1], &missing) && ok;
    ok = AddField(b.hero, "heroStar", &b.stat_fields[2], &missing) && ok;
    ok = AddField(b.hero, "heroGrade", &b.stat_fields[3], &missing) && ok;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_stats_missing = missing;
  }
  if (!ok) {
    LogOnce("unlock.hero.stats.bind", "[Kibo/world] 英雄属性覆写绑定失败：%s", g_stats_missing.c_str());
    return false;
  }
  g_stats_bound = true;
  LogOnce("unlock.hero.stats.bind.ok", "[Kibo/world] 英雄属性覆写绑定完成（HeroData=%p）", b.hero);
  return true;
}

bool BindRefresh() {
  if (g_refresh_bound) return true;
  if (!OnGameThread()) {
    SetError("refreshHeroes 绑定需要在游戏线程解析");
    return false;
  }
  std::string missing;
  void* world = api::FindClass("Lens.Gameplay.Modules.Azur.AzurWorld");
  void* player = api::FindClass("Azur.Gameplay.PlayerModule.MyPlayerData");
  void* mgr = api::FindClass("Azur.Gameplay.PlayerModule.PlayerManager");
  void* adapter = api::FindClass("Azur.Gameplay.PlayerModule.PlayerUnitAdapter");
  b.formation = api::FindClass("Azur.Gameplay.PlayerModule.FormationHero");
  bool ok = true;
  auto need = [&](void* k, const char* name) {
    if (k != nullptr) return true;
    missing.append(missing.empty() ? "" : ", ");
    missing.append(name);
    return false;
  };
  ok = need(player, "MyPlayerData") && ok;
  ok = need(mgr, "PlayerManager") && ok;
  ok = need(adapter, "PlayerUnitAdapter") && ok;
  ok = need(b.formation, "FormationHero") && ok;
  if (player != nullptr) {
    ok = AddMethod(player, "get_isMountMainControl", 0, &b.mount_fn, &missing) && ok;
    ok = AddField(player, "formations", &b.formations_field, &missing) && ok;
  }
  // refreshHeroes 独立可用（不必先做属性覆写）：这里补齐玩家链。
  if (world != nullptr && b.player_mgr_fn == nullptr)
    ok = AddMethod(world, "get_playerMgr", 0, &b.player_mgr_fn, &missing) && ok;
  if (mgr != nullptr) {
    if (b.player_fn == nullptr) ok = AddMethod(mgr, "get_myPlayerData", 0, &b.player_fn, &missing) && ok;
    ok = AddMethod(mgr, "get_myPlayerUnitAdapter", 0, &b.adapter_fn, &missing) && ok;
  }
  if (adapter != nullptr) ok = AddMethod(adapter, "RefreshFormation", 2, &b.refresh_fn, &missing) && ok;
  if (b.formation != nullptr) {
    ok = AddField(b.formation, "heroEntityCreateStatus", &b.hero_status_field, &missing) && ok;
    ok = AddField(b.formation, "petEntityCreateStatus", &b.pet_status_field, &missing) && ok;
  }
  // 玩家链是 refreshHeroes 的硬依赖（RefreshNow 里要调），缺了就不能算就绪。
  if (b.player_mgr_fn == nullptr) {
    missing.append(missing.empty() ? "" : ", ");
    missing.append("get_playerMgr");
    ok = false;
  }
  if (b.player_fn == nullptr) {
    missing.append(missing.empty() ? "" : ", ");
    missing.append("get_myPlayerData");
    ok = false;
  }
  // 可选：HeroManager::DispatchRefreshMainPlayer()（缺了只少一次刷新提示，不致命）
  {
    void* hm = api::FindClass("Azur.Gameplay.PlayerModule.HeroManager");
    if (hm != nullptr) b.dispatch_fn = FindFn(hm, "DispatchRefreshMainPlayer", 0);
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_refresh_missing = missing;
  }
  if (!ok) {
    LogOnce("unlock.refresh.bind", "[Kibo/world] refreshHeroes 绑定失败：%s", g_refresh_missing.c_str());
    return false;
  }
  g_refresh_bound = true;
  LogOnce("unlock.refresh.bind.ok", "[Kibo/world] refreshHeroes 绑定完成");
  return true;
}

// ---------------------------------------------------------------- 公共游戏调用
bool Loading() {
  if (b.loading_fn == nullptr) return true;  // 保守：没有门控就不写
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

bool EnsureDict(Root* store_out, void** dict_out, std::string* error) {
  Root player;
  if (!EnsurePlayer(&player)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  void* store = nullptr;
  if (!ReadRef(player.Get(), b.hero_store_field, &store) || store == nullptr) {
    SetError("取不到 player.heroData");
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
  if (store_out != nullptr) store_out->Reset(store);
  if (dict_out != nullptr) *dict_out = dict;
  return true;
}

// Dictionary<,T> 的 Values -> CopyTo(T[], int) -> 指针数组（引用类型元素，步长 8）。
bool CollectValues(void* dict, void* elem_klass, std::vector<void*>* out, std::string* error) {
  out->clear();
  void* values = nullptr;
  if (!Invoke(FindFn(ClassOf(dict), "get_Values", 0), dict, nullptr, &values) || values == nullptr) {
    SetError("取字典 Values 失败");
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
    SetError("集合数量超出上限");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (count == 0) return true;
  void* arr = T().array_new != nullptr ? T().array_new(elem_klass, static_cast<size_t>(count)) : nullptr;
  if (arr == nullptr) {
    SetError("分配元素数组失败");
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

// ---------------------------------------------------------------- 组 1：属性覆写
void ClearJournal() {
  for (auto& c : g_changes) {
    if (c.handle != nullptr && GhFree() != nullptr) GhFree()(c.handle);
  }
  g_changes.clear();
}

bool WriteStat(void* hero, int stat, int32_t target) {
  void* field = b.stat_fields[stat];
  if (hero == nullptr || field == nullptr) return false;
  if (ClassOf(hero) != b.hero) return false;
  const int32_t current = ReadI32(hero, field);
  if (current == target) return false;
  if (g_changes.size() >= 20000) {
    SetError("还原记录超过上限（先关掉覆写/清一次）");
    return false;
  }
  auto it = std::find_if(g_changes.begin(), g_changes.end(), [&](const Change& c) {
    return c.obj == hero && c.field == field;
  });
  if (it != g_changes.end()) {
    if (current != it->applied) it->original = current;
    it->applied = target;
    it->stat = stat;
  } else {
    Change c;
    c.obj = hero;
    c.klass = ClassOf(hero);
    c.field = field;
    c.original = current;
    c.applied = target;
    c.stat = stat;
    c.handle = GhNew() != nullptr ? GhNew()(hero, 0) : nullptr;
    g_changes.push_back(c);
  }
  WriteI32(hero, field, target);
  return true;
}

bool ApplyStats(std::string* error) {
  bool any = false;
  for (int i = 0; i < 4; ++i) any = any || g_target[i] >= 0;
  if (!any) return true;
  if (Loading()) {
    SetError("游戏加载中，属性覆写已登记，等加载完成后再写");
    return false;
  }
  Root store;
  void* dict = nullptr;
  if (!EnsureDict(&store, &dict, error)) return false;
  Root player;
  if (!EnsurePlayer(&player)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (g_session_player != nullptr && g_session_player != player.Get()) {
    LOGW("[Kibo/world] 英雄属性：PlayerData 已更换，丢弃旧还原记录 %zu 项", g_changes.size());
    ClearJournal();
  }
  if (g_session_handle == nullptr && GhNew() != nullptr) g_session_handle = GhNew()(player.Get(), 0);
  g_session_player = player.Get();
  std::vector<void*> heroes;
  if (!CollectValues(dict, b.hero, &heroes, error)) return false;
  size_t written = 0;
  for (void* hero : heroes) {
    if (hero == nullptr || ClassOf(hero) != b.hero) continue;
    for (int i = 0; i < 4; ++i) {
      if (g_target[i] < 0) continue;
      if (WriteStat(hero, i, g_target[i])) ++written;
    }
  }
  LogOnce("unlock.hero.stats.snapshot",
          "[Kibo/world] 英雄属性：快照 %zu 项（HeroData klass=%p，首个 obj=%p field=%p 原值=%d 写入=%d）",
          g_changes.size(), b.hero, g_changes.empty() ? nullptr : g_changes[0].obj,
          g_changes.empty() ? nullptr : g_changes[0].field,
          g_changes.empty() ? 0 : g_changes[0].original,
          g_changes.empty() ? 0 : g_changes[0].applied);
  LogAction("unlock.hero.stats.apply",
            "[Kibo/world] 英雄属性：本次写入 %zu 项（英雄 %zu 个）；"
            "这是本地真实数据修改，服务器/重登后可能被覆盖（clearLocalSkins 可还原）",
            written, heroes.size());
  return true;
}

// 供 unlock.cpp 的 clearLocalSkins 调用：还原全部属性覆写。
bool RestoreAllImpl(std::string* error) {
  size_t restored = 0;
  size_t skipped = 0;
  for (auto it = g_changes.begin(); it != g_changes.end();) {
    const bool class_ok = it->obj != nullptr && ClassOf(it->obj) == b.hero;
    const bool value_ok = class_ok && ReadI32(it->obj, it->field) == it->applied;
    if (class_ok && value_ok) {
      WriteI32(it->obj, it->field, it->original);
      ++restored;
    } else {
      ++skipped;
      LOGW("[Kibo/world] 英雄属性：还原跳过一项（对象失效或被服务器改写，obj=%p field=%p）",
           it->obj, it->field);
    }
    if (it->handle != nullptr && GhFree() != nullptr) GhFree()(it->handle);
    it = g_changes.erase(it);
  }
  for (int i = 0; i < 4; ++i) g_target[i] = -1;
  if (g_session_handle != nullptr && GhFree() != nullptr) GhFree()(g_session_handle);
  g_session_handle = nullptr;
  g_session_player = nullptr;
  if (error != nullptr) error->clear();
  if (restored != 0 || skipped != 0)
    LogAction("unlock.hero.stats.restore", "[Kibo/world] 英雄属性：还原 %zu 项，跳过 %zu 项", restored,
              skipped);
  return true;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口
bool EnsureBindings() {
  if (g_stats_bound) return true;
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  return BindStats();
}

bool StatsReady() { return g_stats_bound && api::Ready(); }

const char* StatsReason() {
  static thread_local char buf[1024];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_stats_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "英雄属性覆写绑定不完整（缺 %s）", g_stats_missing.c_str());
      return buf;
    }
  }
  if (!api::Ready()) return "il2cpp API 未就绪（等 names/rva 表）";
  if (!g_stats_bound) return "英雄属性覆写绑定尚未解析（需在游戏线程调用一次）";
  return "";
}

bool SetStat(int which, double value, std::string* error) {
  if (error != nullptr) error->clear();
  if (which < 0 || which > 3) {
    if (error != nullptr) *error = "未知英雄属性控件";
    return false;
  }
  if (!EnsureBindings()) {
    if (error != nullptr) *error = StatsReason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "英雄属性覆写必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  if (!std::isfinite(value) || std::floor(value) != value) {
    if (error != nullptr) *error = "英雄属性必须是整数";
    return false;
  }
  const double minimum = which == 0 ? 1.0 : 0.0;
  const double maximum = which == 0 ? 100.0 : 6.0;
  if (value < minimum || value > maximum) {
    if (error != nullptr) *error = which == 0 ? "等级范围 1..100" : "该属性范围 0..6";
    return false;
  }
  // 与满级满命互斥：两者写同一批字段，同时开会让 journal 互相覆盖。
  if (unlock_heroes::MaxLevelOn() || unlock_heroes::MaxTuningOn()) {
    if (error != nullptr) *error = "请先关闭『满级/满命』再调该项（同一批字段）";
    return false;
  }
  g_target[which] = static_cast<int32_t>(value);
  return ApplyStats(error);
}

bool RestoreAll(std::string* error) { return RestoreAllImpl(error); }

void Tick(uint64_t now_ms) {
  (void)now_ms;
  // ApplyStats 的失败（如加载中）由菜单下一次操作触发；这里不自动重写，避免与满级满命抢字段。
}

// ---------------------------------------------------------------- 组 2：refreshHeroes
bool EnsureRefreshBindings() {
  if (g_refresh_bound) return true;
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  return BindRefresh();
}

bool RefreshReady() { return g_refresh_bound && api::Ready(); }

const char* RefreshReason() {
  static thread_local char buf[1024];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_refresh_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "refreshHeroes 绑定不完整（缺 %s）", g_refresh_missing.c_str());
      return buf;
    }
  }
  if (!api::Ready()) return "il2cpp API 未就绪（等 names/rva 表）";
  if (!g_refresh_bound) return "refreshHeroes 绑定尚未解析（需在游戏线程调用一次）";
  return "";
}

bool RefreshNow(std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureRefreshBindings()) {
    if (error != nullptr) *error = RefreshReason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "refreshHeroes 必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  Root player;
  if (!EnsurePlayer(&player)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  // PC world.cpp:971-973：挂载/主控中不刷。
  {
    void* box = nullptr;
    if (!Invoke(b.mount_fn, player.Get(), nullptr, &box)) {
      if (error != nullptr) *error = ErrorPtr();
      return false;
    }
    if (box != nullptr && T().object_unbox != nullptr &&
        *reinterpret_cast<uint8_t*>(T().object_unbox(box)) != 0) {
      if (error != nullptr) *error = "骑乘/主控中，稍后再试";
      return false;
    }
  }
  // PC world.cpp:975-979：编队创建未完成不刷。
  {
    void* dict = nullptr;
    if (!ReadRef(player.Get(), b.formations_field, &dict) || dict == nullptr) {
      if (error != nullptr) *error = "取不到 player.formations";
      return false;
    }
    Root dict_root(dict);
    std::vector<void*> formations;
    if (!CollectValues(dict, b.formation, &formations, error)) return false;
    for (void* f : formations) {
      if (f == nullptr || ClassOf(f) != b.formation) continue;
      if (ReadI32(f, b.hero_status_field) != 0 || ReadI32(f, b.pet_status_field) != 0) {
        if (error != nullptr) *error = "编队创建中，稍后再试";
        return false;
      }
    }
  }
  void* manager = nullptr;
  if (!Invoke(b.player_mgr_fn, nullptr, nullptr, &manager) || manager == nullptr) {
    if (error != nullptr) *error = "取不到 PlayerManager";
    return false;
  }
  Root manager_root(manager);
  void* adapter = nullptr;
  if (!Invoke(b.adapter_fn, manager, nullptr, &adapter) || adapter == nullptr) {
    if (error != nullptr) *error = "取不到 PlayerUnitAdapter（未进入世界）";
    return false;
  }
  Root adapter_root(adapter);
  bool force = true;
  void* args[2] = {nullptr, &force};
  if (!Invoke(b.refresh_fn, adapter, args, nullptr)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (b.dispatch_fn != nullptr) {
    void* dbox = nullptr;
    if (!Invoke(b.dispatch_fn, nullptr, nullptr, &dbox)) {
      LogOnce("unlock.refresh.dispatch.fail", "[Kibo/world] refreshHeroes：DispatchRefreshMainPlayer 调用失败（已刷新编队）");
    }
  }
  LogAction("unlock.refresh.heroes", "[Kibo/world] refreshHeroes：已调用 RefreshFormation(null,true)%s",
            b.dispatch_fn != nullptr ? " + DispatchRefreshMainPlayer" : "");
  return true;
}

}  // namespace unlock_hero_stats
}  // namespace world
}  // namespace kibo
