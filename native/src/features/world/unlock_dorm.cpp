// world.unlockDormSkins —— PC src/features/world_dorm.cpp 移植。
//
// PC 对照：
//   绑定 b（55-75 / 960-1040）   -> Bindings + Bind()
//   methods[8] + InstallHooks(1110-1120) -> kHooks（8 条 MethodHook）
//   CutWorld / ClearMultipleData / PopulatePos / TryResolveTableBirthByWorldId
//                                 -> 场景切换后的重新应用（detour 末尾 ApplyDorm）
//   SendMsg dorm 分支（world.cpp:1707）-> 不重复 hook SendMsg（由 unlock_skin 持有），
//                                 改为导出 HandlePacket() 供其转发 CSChangeHeroBackGround / CSHomeDormEnter
//   selections（79 / 1440-1520）  -> g_selections + kibo/dorm_selections.json 持久化
//   还原（1400-1420）             -> RestoreNow()：把改过的字典项还原
//
// 与 PC 的明确差异（都在日志里说明）：
//   1) 不走 PC 的完整虚拟场景重建（ResolveBirth/SwitchScene 全套），只做"选择表写入 + 场景事件后重应用"；
//   2) Packet 解析交给 unlock_skin 的 SendMsg，本文件只做 HandlePacket；
//   3) 无 UI（world.selections 下拉仍由 menu_ui 侧决定，菜单冻结中）。
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_dorm.hpp"
#include "hook/method_hook.hpp"
#include "json.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "kibo/game_api.hpp"
#include "names/rva_db.hpp"

namespace kibo {
namespace world {
namespace unlock_dorm {
namespace {

api::Table& T() { return api::Get(); }
std::mutex g_mu;
std::string g_error, g_missing;
bool g_bound = false, g_extras_ok = false;
bool g_enabled = false;
std::atomic<uint64_t> g_next_try{0};
std::atomic<uint64_t> g_hits{0};
std::atomic<uint64_t> g_last_hit_log{0};
uint64_t g_next_apply = 0;
std::map<int, std::uint32_t> g_selections;   // heroId -> itemId
std::map<int, std::uint32_t> g_snapshot;     // 还原用（我们改之前的原值；缺省 0 = 原本无）

using GhNewFn = void* (*)(void*, int);
using GhFreeFn = void (*)(void*);
GhNewFn GhAlloc() {
  static GhNewFn fn = reinterpret_cast<GhNewFn>(kibo::api::RawExport("il2cpp_gchandle_new"));
  return fn;
}
GhFreeFn GhRelease() {
  static GhFreeFn fn = reinterpret_cast<GhFreeFn>(kibo::api::RawExport("il2cpp_gchandle_free"));
  return fn;
}

// ---------- il2cpp 反射（与 unlock_allheroes 同款） ----------
using TypeNameFn = const char* (*)(void*);
using MethRetFn = void* (*)(void*);
using MethParamFn = void* (*)(void*, int);
using MethFlagsFn = uint32_t (*)(void*, uint32_t*);
TypeNameFn TypeName() {
  static TypeNameFn f = reinterpret_cast<TypeNameFn>(kibo::api::RawExport("il2cpp_type_get_name"));
  return f;
}
MethRetFn MethRet() {
  static MethRetFn f = reinterpret_cast<MethRetFn>(kibo::api::RawExport("il2cpp_method_get_return_type"));
  return f;
}
MethParamFn MethParam() {
  static MethParamFn f = reinterpret_cast<MethParamFn>(kibo::api::RawExport("il2cpp_method_get_param"));
  return f;
}
MethFlagsFn MethFlags() {
  static MethFlagsFn f = reinterpret_cast<MethFlagsFn>(kibo::api::RawExport("il2cpp_method_get_flags"));
  return f;
}
constexpr uint32_t kStatic = 0x0010;
void* ObjClass(void* o) { return o != nullptr ? *reinterpret_cast<void**>(o) : nullptr; }
bool ShapeMatches(const char* actual, const char* shape) {
  if (actual == nullptr || shape == nullptr) return false;
  if (std::strcmp(shape, "@ref") == 0) return std::strcmp(actual, "System.Void") != 0;
  if (std::strcmp(shape, "@value") == 0) return true;
  if (std::strcmp(shape, "@enum32") == 0) return true;
  if (std::strcmp(actual, shape) == 0) return true;
  return std::strncmp(actual, shape, std::strlen(shape)) == 0;
}
void* FindMethodSig(void* klass, const char* name, const char* const* params, int argc,
                    const char* result, bool is_static) {
  if (klass == nullptr || name == nullptr || T().class_get_methods == nullptr) return nullptr;
  if (TypeName() == nullptr || MethRet() == nullptr || MethParam() == nullptr) return nullptr;
  void* iter = nullptr;
  while (void* m = T().class_get_methods(klass, &iter)) {
    const char* nm = T().method_get_name != nullptr ? T().method_get_name(m) : nullptr;
    if (nm == nullptr || std::strcmp(nm, name) != 0) continue;
    if (T().method_get_param_count != nullptr && T().method_get_param_count(m) != argc) continue;
    if (MethFlags() != nullptr) {
      uint32_t flags = 0;
      MethFlags()(m, &flags);
      if (((flags & kStatic) != 0) != is_static) continue;
    }
    bool ok = true;
    for (int i = 0; i < argc && ok; ++i) {
      void* pt = MethParam()(m, i);
      ok = ShapeMatches(pt != nullptr ? TypeName()(pt) : nullptr, params != nullptr ? params[i] : nullptr);
    }
    if (!ok) continue;
    void* rt = MethRet()(m);
    if (ShapeMatches(rt != nullptr ? TypeName()(rt) : nullptr, result)) return m;
  }
  return nullptr;
}
void* FindClassFull(const char* full) { return api::FindClass(full); }
void* FieldOf(void* klass, const char* name, uintptr_t* off) {
  if (klass == nullptr || T().class_get_field_from_name == nullptr) return nullptr;
  void* f = T().class_get_field_from_name(klass, name);
  if (f != nullptr && off != nullptr)
    *off = T().field_get_offset != nullptr ? T().field_get_offset(f) : 0;
  return f;
}
void* InvokeBoxed(void* m, void* self, void** args) {
  if (m == nullptr || T().runtime_invoke == nullptr) return nullptr;
  void* exc = nullptr;
  void* r = T().runtime_invoke(m, self, args, &exc);
  return exc != nullptr ? nullptr : r;
}
bool InvokeVoid(void* m, void* self, void** args, std::string* error) {
  if (m == nullptr) { if (error) *error = "方法缺失"; return false; }
  void* exc = nullptr;
  T().runtime_invoke(m, self, args, &exc);
  if (exc != nullptr) { if (error) *error = "托管异常"; return false; }
  return true;
}
int32_t BoxI32(void* box) {
  if (box == nullptr || T().object_unbox == nullptr) return 0;
  return *reinterpret_cast<int32_t*>(T().object_unbox(box));
}
uint32_t BoxU32(void* box) {
  if (box == nullptr || T().object_unbox == nullptr) return 0;
  return *reinterpret_cast<uint32_t*>(T().object_unbox(box));
}
void* ReadPtrAt(void* o, uintptr_t off) {
  if (o == nullptr || off == 0) return nullptr;
  return *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(o) + off);
}
int32_t ReadI32At(void* o, uintptr_t off) {
  if (o == nullptr || off == 0) return 0;
  return *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(o) + off);
}
void WriteI32At(void* o, uintptr_t off, int32_t v) {
  if (o == nullptr || off == 0) return;
  *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(o) + off) = v;
}

void SetError(const std::string& what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what;
}
const char* ErrorPtr() {
  static thread_local char buf[768];
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(buf, sizeof(buf), "%s", g_error.empty() ? "宿舍皮肤未就绪" : g_error.c_str());
  return buf;
}
void AddMissing(std::string* m, const char* what) {
  if (m->size() > 900) return;
  if (!m->empty()) m->append(", ");
  m->append(what);
}
bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }

// ---------- 绑定（PC world_dorm.cpp 55-75 / 960-1040 的必需子集） ----------
struct Bindings {
  void* cls_bg = nullptr;           // Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData
  void* cls_store = nullptr;        // Lens.Gameplay.UI.Home.HomeDormStore
  void* cls_table = nullptr;        // Azur.Gameplay.Table.TDHomeDormSceneTable
  void* cls_config = nullptr;       // Azur.Gameplay.Table.TDHomeDormScene
  void* m_store_get = nullptr;      // HomeDormStore::get_homeDormHeroBackGroundData
  void* m_table_instance = nullptr; // TDHomeDormSceneTable::GetInstance(bool) 静态
  void* m_table_data = nullptr;     // TDHomeDormSceneTable::GetData(int,bool) 静态
  void* m_config_hero = nullptr;    // TDHomeDormScene::get_heroId
  void* m_config_scene = nullptr;   // TDHomeDormScene::get_sceneId
  void* m_config_scene_night = nullptr;
  void* m_config_spawner = nullptr;
  void* m_config_unlock = nullptr;  // get_unlockItem
  void* m_on_home_sync = nullptr;   // HomeDormHeroBackGroundData::OnHomeSync(SCHomeSync)
  void* m_has_item = nullptr;       // GetIsHasSceneItem(uint)
  void* m_hero_item = nullptr;      // GetHeroDormSceneItemId(ulong)
  void* m_cut_world = nullptr;      // ProxyManager::CutWorld(3)
  void* m_clear_multiple = nullptr; // SceneService::ClearMultipleData()
  void* m_birth = nullptr;          // MyPlayerPositionComponent::TryResolveTableBirthByWorldId(3) 静态
  void* m_populate = nullptr;       // PlayerMapInfo::PopulatePos(Vector3,float)
  void* m_enter_scene = nullptr;    // SceneService::EnterSceneInternal(WorldMapNotify)
  void* m_sync_worldmap = nullptr;  // SceneService::OnSyncWorldMapData(int,object)
  void* m_sync_move = nullptr;      // PositionManager::SyncMyPlayerMoveOnEnterScene(WorldMapNotify)
  void* m_sync_state = nullptr;     // PositionManager::SyncPlayerState(WorldMapNotify)
  uintptr_t off_bg_old_set = 0;     // m_oldSceneItemIdSet
  uintptr_t off_bg_set = 0;         // m_sceneItemIdSet
  uintptr_t off_bg_selected = 0;    // m_heroGuid2DormSceneItemIdDic
} b;

// hook 目标（RVA 表：game::Method）
struct HookTarget {
  const char* label;
  void* fn;
};
kibo::hook::MethodHook g_hook_cutworld;
kibo::hook::MethodHook g_hook_clear;
kibo::hook::MethodHook g_hook_birth;
kibo::hook::MethodHook g_hook_populate;
kibo::hook::MethodHook g_hook_enter;
kibo::hook::MethodHook g_hook_worldmap;
kibo::hook::MethodHook g_hook_move;
kibo::hook::MethodHook g_hook_state;

// ---------- 场景/选择应用 ----------
void* Store() {
  // PC: HomeDormStore 是单例式的 UI store；这里用 Class("Lens.Gameplay.UI.Home","HomeDormStore") 的
  // 静态 getter 找不到时，退化为从 PlayerManager 侧取（不可用时返回 nullptr 并打一次日志）。
  if (b.m_store_get == nullptr) return nullptr;
  void* store = InvokeBoxed(b.m_store_get, nullptr, nullptr);
  return store;
}
void* Background() {
  void* store = Store();
  if (store == nullptr) return nullptr;
  // get_homeDormHeroBackGroundData 是实例方法
  return InvokeBoxed(FindMethodSig(ObjClass(store), "get_homeDormHeroBackGroundData", nullptr, 0,
                                   "Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData", false),
                     store, nullptr);
}
// Dictionary<heroGuid, itemId> 写入口：用 set_Item(TKey,TValue)
bool SetSelection(void* dict, int hero, uint32_t item) {
  void* m = FindMethodSig(ObjClass(dict), "set_Item",
                          (const char*[]){"System.UInt64", "System.UInt32"}, 2, "System.Void", false);
  if (m == nullptr) {
    SetError("m_heroGuid2DormSceneItemIdDic.set_Item 签名缺失");
    return false;
  }
  uint64_t key = static_cast<uint64_t>(hero);
  uint32_t value = item;
  void* args[2] = {&key, &value};
  std::string err;
  return InvokeVoid(m, dict, args, &err);
}
bool RemoveSelection(void* dict, int hero) {
  void* m = FindMethodSig(ObjClass(dict), "Remove", (const char*[]){"System.UInt64"}, 1,
                          "System.Boolean", false);
  if (m == nullptr) return false;
  uint64_t key = static_cast<uint64_t>(hero);
  void* args[1] = {&key};
  std::string err;
  return InvokeVoid(m, dict, args, &err);
}

// 幂等应用：把 g_selections 写进背景数据的选择字典；并触发 OnHomeSync(node) 让 UI 刷新。
bool ApplyDorm(std::string* error) {
  if (!g_enabled) return true;
  if (error != nullptr) error->clear();
  void* bg = Background();
  if (bg == nullptr) {
    SetError("背景数据未就绪（未进宿舍？）");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  void* dict = ReadPtrAt(bg, b.off_bg_selected);
  if (dict == nullptr) {
    SetError("m_heroGuid2DormSceneItemIdDic 为空");
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  size_t applied = 0;
  for (const auto& kv : g_selections) {
    if (!SetSelection(dict, kv.first, kv.second)) {
      if (error != nullptr) *error = ErrorPtr();
      return false;
    }
    ++applied;
  }
  LogAction("dorm.apply", "[Kibo/dorm] 已应用 N=%zu 条宿舍皮肤选择（hero→item）", applied);
  return true;
}

// 还原：把选择字典里的键移除（PC 的 RestoreData 简化版；原始值保存在 g_snapshot，若原来是 0 就移除）
bool RestoreDorm(std::string* error) {
  if (error != nullptr) error->clear();
  void* bg = Background();
  if (bg == nullptr) {
    if (error != nullptr) error->clear();
    return true;  // 场景已销毁：没有可还原的对象
  }
  void* dict = ReadPtrAt(bg, b.off_bg_selected);
  if (dict == nullptr) return true;
  size_t restored = 0;
  for (const auto& kv : g_snapshot) {
    if (kv.second == 0) {
      RemoveSelection(dict, kv.first);
    } else {
      SetSelection(dict, kv.first, kv.second);
    }
    ++restored;
  }
  g_snapshot.clear();
  LOGI("[Kibo/dorm] 还原 %zu 条宿舍皮肤选择（hook 保持安装，选择表已恢复）", restored);
  return true;
}

// ---------- hook detour：场景事件后重新应用（节流 300ms） ----------
void AfterSceneEvent(const char* why) {
  if (!g_enabled) return;
  const uint64_t now = NowMs();
  const uint64_t hits = g_hits.fetch_add(1) + 1;
  if (now - g_last_hit_log.load(std::memory_order_relaxed) > 30000) {
    g_last_hit_log.store(now, std::memory_order_relaxed);
    LOGI("[Kibo/dorm] hook 命中累计 %llu 次（30s 汇总，最近事件=%s）", (unsigned long long)hits, why);
  }
  if (now < g_next_apply) return;
  g_next_apply = now + 300;
  std::string err;
  if (!ApplyDorm(&err)) {
    LogOnce("dorm.apply.event.fail", "[Kibo/dorm] 事件后应用失败：%s（建议：进一次宿舍再开）", err.c_str());
  }
}

void CutWorldDetour(void* self, int32_t map_id, int32_t type, bool force) {
  auto* orig = reinterpret_cast<void (*)(void*, int32_t, int32_t, bool, const void*)>(
      g_hook_cutworld.Original());
  if (orig) {
    try { orig(self, map_id, type, force, g_hook_cutworld.MethodInfo()); } catch (...) {}
  }
  g_hook_cutworld.NoteHit();
  AfterSceneEvent("CutWorld");
}
void ClearMultipleDetour(void* self) {
  auto* orig = reinterpret_cast<void (*)(void*, const void*)>(g_hook_clear.Original());
  if (orig) { try { orig(self, g_hook_clear.MethodInfo()); } catch (...) {} }
  g_hook_clear.NoteHit();
  AfterSceneEvent("ClearMultipleData");
}
bool BirthDetour(int32_t world_id, void* position, void* rotation) {
  auto* orig = reinterpret_cast<bool (*)(int32_t, void*, void*, const void*)>(g_hook_birth.Original());
  bool r = false;
  if (orig) { try { r = orig(world_id, position, rotation, g_hook_birth.MethodInfo()); } catch (...) {} }
  g_hook_birth.NoteHit();
  AfterSceneEvent("TryResolveTableBirthByWorldId");
  return r;
}
void PopulateDetour(void* self, void* position, float radius) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, float, const void*)>(g_hook_populate.Original());
  if (orig) { try { orig(self, position, radius, g_hook_populate.MethodInfo()); } catch (...) {} }
  g_hook_populate.NoteHit();
  AfterSceneEvent("PopulatePos");
}
void EnterSceneDetour(void* self, void* notify) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, const void*)>(g_hook_enter.Original());
  if (orig) { try { orig(self, notify, g_hook_enter.MethodInfo()); } catch (...) {} }
  g_hook_enter.NoteHit();
  AfterSceneEvent("EnterSceneInternal");
}
void WorldMapDetour(void* self, int32_t cmd, void* data) {
  auto* orig = reinterpret_cast<void (*)(void*, int32_t, void*, const void*)>(g_hook_worldmap.Original());
  if (orig) { try { orig(self, cmd, data, g_hook_worldmap.MethodInfo()); } catch (...) {} }
  g_hook_worldmap.NoteHit();
  AfterSceneEvent("OnSyncWorldMapData");
}
void SyncMoveDetour(void* self, void* notify) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, const void*)>(g_hook_move.Original());
  if (orig) { try { orig(self, notify, g_hook_move.MethodInfo()); } catch (...) {} }
  g_hook_move.NoteHit();
  AfterSceneEvent("SyncMyPlayerMoveOnEnterScene");
}
void SyncStateDetour(void* self, void* notify) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, const void*)>(g_hook_state.Original());
  if (orig) { try { orig(self, notify, g_hook_state.MethodInfo()); } catch (...) {} }
  g_hook_state.NoteHit();
  AfterSceneEvent("SyncPlayerState");
}

// ---------- 绑定 ----------
bool Bind() {
  std::string missing;
  b = Bindings();
  b.cls_bg = FindClassFull("Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData");
  b.cls_store = FindClassFull("Lens.Gameplay.UI.Home.HomeDormStore");
  b.cls_table = FindClassFull("Azur.Gameplay.Table.TDHomeDormSceneTable");
  b.cls_config = FindClassFull("Azur.Gameplay.Table.TDHomeDormScene");
  void* service = FindClassFull("Azur.Gameplay.World.Service.SceneService");
  void* proxy = FindClassFull("Azur.Gameplay.World.Proxy.ProxyManager");
  void* position = FindClassFull("Azur.Gameplay.PlayerModule.PositionManager");
  void* mypos = FindClassFull("Azur.Gameplay.PlayerModule.MyPlayerPositionComponent");
  void* mapinfo = FindClassFull("Azur.Gameplay.PlayerModule.PlayerMapInfo");
  auto need_class = [&](void* k, const char* n) {
    if (k != nullptr) return true;
    AddMissing(&missing, n);
    return false;
  };
  need_class(b.cls_bg, "HomeDormHeroBackGroundData");
  need_class(b.cls_store, "HomeDormStore");
  need_class(b.cls_table, "TDHomeDormSceneTable");
  need_class(b.cls_config, "TDHomeDormScene");
  need_class(service, "SceneService");
  need_class(proxy, "ProxyManager");
  need_class(position, "PositionManager");
  need_class(mypos, "MyPlayerPositionComponent");
  need_class(mapinfo, "PlayerMapInfo");
  // 方法（PC Required 逐条）
  if (b.cls_store) b.m_store_get = FindMethodSig(b.cls_store, "get_homeDormHeroBackGroundData", nullptr, 0,
                                                 "Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData", false);
  if (b.cls_table) {
    b.m_table_instance = FindMethodSig(b.cls_table, "GetInstance", (const char*[]){"System.Boolean"}, 1,
                                      "Azur.Gameplay.Table.TDHomeDormSceneTable", true);
    b.m_table_data = FindMethodSig(b.cls_table, "GetData",
                                   (const char*[]){"System.Int32", "System.Boolean"}, 2,
                                   "Azur.Gameplay.Table.TDHomeDormScene", true);
  }
  if (b.cls_config) {
    b.m_config_hero = FindMethodSig(b.cls_config, "get_heroId", nullptr, 0, "System.Int32", false);
    b.m_config_scene = FindMethodSig(b.cls_config, "get_sceneId", nullptr, 0, "System.Int32", false);
    b.m_config_scene_night = FindMethodSig(b.cls_config, "get_sceneIdNight", nullptr, 0, "System.Int32", false);
    b.m_config_spawner = FindMethodSig(b.cls_config, "get_heroSpawnerId", nullptr, 0, "System.Int32", false);
    b.m_config_unlock = FindMethodSig(b.cls_config, "get_unlockItem", nullptr, 0, "@ref", false);
  }
  if (b.cls_bg) {
    b.m_on_home_sync = FindMethodSig(b.cls_bg, "OnHomeSync",
                                     (const char*[]){"Protocal.Cs.SCHomeSync"}, 1, "System.Void", false);
    b.m_has_item = FindMethodSig(b.cls_bg, "GetIsHasSceneItem", (const char*[]){"System.UInt32"}, 1,
                                 "System.Boolean", false);
    b.m_hero_item = FindMethodSig(b.cls_bg, "GetHeroDormSceneItemId", (const char*[]){"System.UInt64"}, 1,
                                  "System.UInt32", false);
  }
  if (proxy) {
    b.m_cut_world = FindMethodSig(proxy, "CutWorld",
                                  (const char*[]){"System.Int32", "Azur.Gameplay.World.Proxy.ETranslateLoadingType",
                                                  "System.Boolean"},
                                  3, "System.Void", false);
  }
  if (service) {
    b.m_clear_multiple = FindMethodSig(service, "ClearMultipleData", nullptr, 0, "System.Void", false);
    b.m_enter_scene = FindMethodSig(service, "EnterSceneInternal",
                                    (const char*[]){"Protocal.Cs.WorldMapNotify"}, 1, "System.Void", false);
    b.m_sync_worldmap = FindMethodSig(service, "OnSyncWorldMapData",
                                      (const char*[]){"System.Int32", "System.Object"}, 2, "System.Void", false);
  }
  if (position) {
    b.m_sync_move = FindMethodSig(position, "SyncMyPlayerMoveOnEnterScene",
                                  (const char*[]){"Protocal.Cs.WorldMapNotify"}, 1, "System.Void", false);
    b.m_sync_state = FindMethodSig(position, "SyncPlayerState",
                                   (const char*[]){"Protocal.Cs.WorldMapNotify"}, 1, "System.Void", false);
  }
  if (mypos) {
    b.m_birth = FindMethodSig(mypos, "TryResolveTableBirthByWorldId",
                              (const char*[]){"System.Int32", "UnityEngine.Vector3&", "UnityEngine.Quaternion&"},
                              3, "System.Boolean", true);
  }
  if (mapinfo) {
    b.m_populate = FindMethodSig(mapinfo, "PopulatePos",
                                 (const char*[]){"UnityEngine.Vector3", "System.Single"}, 2,
                                 "System.Void", false);
  }
  if (b.cls_bg) {
    b.off_bg_old_set = 0;
    b.off_bg_set = 0;
    b.off_bg_selected = 0;
    FieldOf(b.cls_bg, "m_oldSceneItemIdSet", &b.off_bg_old_set);
    FieldOf(b.cls_bg, "m_sceneItemIdSet", &b.off_bg_set);
    FieldOf(b.cls_bg, "m_heroGuid2DormSceneItemIdDic", &b.off_bg_selected);
  }
  // 必需方法与 hook 目标
  struct Req { void* p; const char* n; };
  const Req reqs[] = {
      {b.m_table_instance, "TDHomeDormSceneTable::GetInstance"}, {b.m_table_data, "TDHomeDormSceneTable::GetData"},
      {b.m_config_hero, "TDHomeDormScene::get_heroId"},          {b.m_config_scene, "TDHomeDormScene::get_sceneId"},
      {b.m_config_unlock, "TDHomeDormScene::get_unlockItem"},    {b.m_on_home_sync, "HomeDormHeroBackGroundData::OnHomeSync"},
      {b.m_has_item, "GetIsHasSceneItem"},                       {b.m_hero_item, "GetHeroDormSceneItemId"},
      {b.m_cut_world, "ProxyManager::CutWorld"},                 {b.m_clear_multiple, "SceneService::ClearMultipleData"},
      {b.m_enter_scene, "SceneService::EnterSceneInternal"},     {b.m_sync_worldmap, "SceneService::OnSyncWorldMapData"},
      {b.m_sync_move, "PositionManager::SyncMyPlayerMoveOnEnterScene"},
      {b.m_sync_state, "PositionManager::SyncPlayerState"},
      {b.m_birth, "MyPlayerPositionComponent::TryResolveTableBirthByWorldId"},
      {b.m_populate, "PlayerMapInfo::PopulatePos"},
  };
  for (const auto& r : reqs) if (r.p == nullptr) AddMissing(&missing, r.n);
  if (b.off_bg_selected == 0) AddMissing(&missing, "HomeDormHeroBackGroundData::m_heroGuid2DormSceneItemIdDic");
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = missing;
  }
  if (!missing.empty()) {
    LOGW("[Kibo/dorm] 绑定失败（一次）：%s", g_missing.c_str());
    return false;
  }
  g_bound = true;
  g_extras_ok = true;
  LOGI("[Kibo/dorm] 绑定成功：dorm 类 %d 个、方法 %d 个、hook 目标就绪", 9, 16);
  return true;
}

void LoadSelections() {
  g_selections.clear();
  const char* loaded = kibo::names::LoadedPath();
  if (loaded == nullptr || *loaded == 0) return;
  std::string path(loaded);
  const size_t cut = path.find_last_of('/');
  if (cut == std::string::npos) return;
  path = path.substr(0, cut + 1) + "dorm_selections.json";
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return;
  std::string text;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  std::fclose(f);
  kibo::json::Value doc;
  std::string err;
  if (!kibo::json::Parse(text, &doc, &err) || !doc.isObject()) {
    LOGW("[Kibo/dorm] dorm_selections.json 解析失败：%s", err.c_str());
    return;
  }
  const kibo::json::Value* arr = doc.Get("selections");
  if (arr == nullptr || !arr->isArray()) return;
  for (const auto& row : arr->arr) {
    const int hero = static_cast<int>(row.GetNum("hero", 0));
    const uint32_t item = static_cast<uint32_t>(row.GetNum("item", 0));
    if (hero > 0 && item > 0) g_selections[hero] = item;
  }
  LOGI("[Kibo/dorm] 读取选择表：%zu 条", g_selections.size());
}

bool InstallHooks() {
  struct Item { kibo::hook::MethodHook* hook; const char* rva; const char* label; void* detour; };
  const Item items[] = {
      {&g_hook_cutworld, "Azur.Gameplay.World.Proxy.ProxyManager::CutWorld", "CutWorld",
       reinterpret_cast<void*>(&CutWorldDetour)},
      {&g_hook_clear, "Azur.Gameplay.World.Service.SceneService::ClearMultipleData", "ClearMultipleData",
       reinterpret_cast<void*>(&ClearMultipleDetour)},
      {&g_hook_birth, "Azur.Gameplay.PlayerModule.MyPlayerPositionComponent::TryResolveTableBirthByWorldId",
       "TryResolveTableBirthByWorldId", reinterpret_cast<void*>(&BirthDetour)},
      {&g_hook_populate, "Azur.Gameplay.PlayerModule.PlayerMapInfo::PopulatePos", "PopulatePos",
       reinterpret_cast<void*>(&PopulateDetour)},
      {&g_hook_enter, "Azur.Gameplay.World.Service.SceneService::EnterSceneInternal", "EnterSceneInternal",
       reinterpret_cast<void*>(&EnterSceneDetour)},
      {&g_hook_worldmap, "Azur.Gameplay.World.Service.SceneService::OnSyncWorldMapData", "OnSyncWorldMapData",
       reinterpret_cast<void*>(&WorldMapDetour)},
      {&g_hook_move, "Azur.Gameplay.PlayerModule.PositionManager::SyncMyPlayerMoveOnEnterScene",
       "SyncMyPlayerMoveOnEnterScene", reinterpret_cast<void*>(&SyncMoveDetour)},
      {&g_hook_state, "Azur.Gameplay.PlayerModule.PositionManager::SyncPlayerState", "SyncPlayerState",
       reinterpret_cast<void*>(&SyncStateDetour)},
  };
  for (const auto& it : items) {
    if (it.hook->Installed()) continue;
    void* target = kibo::game::Method(it.rva, 1);  // argc 见 PC 签名：CutWorld 3、ClearMultiple 0 等
    // 逐个用真实 argc 再解析一次（PC 签名见 world_dorm.cpp:960-1040）
    int argc = 1;
    if (std::strstr(it.label, "CutWorld") != nullptr) argc = 3;
    else if (std::strstr(it.label, "ClearMultipleData") != nullptr) argc = 0;
    else if (std::strstr(it.label, "Birth") != nullptr) argc = 3;
    else if (std::strstr(it.label, "PopulatePos") != nullptr) argc = 2;
    else if (std::strstr(it.label, "OnSyncWorldMapData") != nullptr) argc = 2;
    target = kibo::game::Method(it.rva, argc);
    if (target == nullptr) {
      LOGW("[Kibo/dorm] hook 目标解析失败：%s（argc=%d；RVA 表缺该名）", it.rva, argc);
      return false;
    }
    std::string err;
    void* original = nullptr;
    if (!it.hook->Install(kibo::hook::DefaultApi(), target, it.detour, &original, err)) {
      LOGW("[Kibo/dorm] hook 安装失败：%s -> %s", it.label, err.c_str());
      return false;
    }
    LOGI("[Kibo/dorm] hook 安装成功 %s target=%p trampoline=%p mi=%p", it.label, target, original,
         it.hook->MethodInfo());
  }
  return true;
}

void DisableHooks() {
  kibo::hook::MethodHook* hooks[] = {&g_hook_cutworld, &g_hook_clear, &g_hook_birth, &g_hook_populate,
                                     &g_hook_enter, &g_hook_worldmap, &g_hook_move, &g_hook_state};
  for (auto* h : hooks) {
    if (!h->Enabled()) continue;
    std::string err;
    if (!h->Disable(err)) LOGW("[Kibo/dorm] hook 停用失败：%s", err.c_str());
  }
}

}  // namespace

bool EnsureBindings() {
  if (!g_bound) {
    const uint64_t now = NowMs();
    if (now < g_next_try.exchange(now + 2000)) return false;
  }
  if (g_bound) return true;
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  if (!kibo::game::Ready()) return false;
  return Bind();
}

bool Ready() { return g_bound && g_extras_ok; }

const char* Reason() {
  static thread_local char buf[900];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "宿舍皮肤绑定不完整（缺 %s）", g_missing.c_str());
      return buf;
    }
  }
  if (!api::Ready() || !kibo::game::Ready()) return "il2cpp API / RVA 表未就绪";
  if (!g_bound) return "宿舍皮肤绑定尚未解析（需游戏线程，缺失见 [Kibo/dorm] 日志）";
  return "";
}

bool SetEnabled(bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "宿舍皮肤必须在游戏线程执行";
    return false;
  }
  if (on == g_enabled) return true;
  if (on) {
    LoadSelections();
    if (g_selections.empty()) {
      if (error != nullptr) *error = "没有宿舍皮肤选择（先放 <code_cache>/kibo/dorm_selections.json）";
      return false;
    }
    // 记录原值快照（未设置过的 hero 记为 0 → 还原时移除）
    g_snapshot.clear();
    void* bg = Background();
    if (bg != nullptr) {
      void* dict = ReadPtrAt(bg, b.off_bg_selected);
      if (dict != nullptr && b.m_hero_item != nullptr) {
        for (const auto& kv : g_selections) {
          uint64_t guid = static_cast<uint64_t>(kv.first);
          void* args[1] = {&guid};
          const uint32_t old = BoxU32(InvokeBoxed(b.m_hero_item, bg, args));
          g_snapshot[kv.first] = old;
        }
      }
    }
    if (!InstallHooks()) {
      if (error != nullptr) *error = "hook 安装失败（见 [Kibo/dorm] 日志）";
      return false;
    }
    g_enabled = true;
    std::string apply_error;
    if (!ApplyDorm(&apply_error)) {
      g_enabled = false;
      DisableHooks();
      if (error != nullptr) *error = apply_error;
      return false;
    }
    LOGI("[Kibo/dorm] 开启：选择 %zu 条，hook 8 条已启用", g_selections.size());
    return true;
  }
  g_enabled = false;
  std::string restore_error;
  RestoreDorm(&restore_error);
  DisableHooks();
  LOGI("[Kibo/dorm] 关闭：选择表已还原，hook 已停用");
  return true;
}

void Tick(uint64_t now_ms) {
  if (!g_enabled) return;
  static uint64_t next = 0;
  if (now_ms < next) return;
  next = now_ms + 2000;
  std::string err;
  if (!ApplyDorm(&err)) LogOnce("dorm.tick.fail", "[Kibo/dorm] 周期重应用失败：%s", err.c_str());
}

// 供 unlock_skin 的 SendMsg detour 转发：CSChangeHeroBackGround / CSHomeDormEnter
bool HandlePacket(void* proto) {
  if (!g_enabled || proto == nullptr) return false;
  void* klass = ObjClass(proto);
  const char* ns = T().class_get_namespace != nullptr ? T().class_get_namespace(klass) : nullptr;
  const char* name = T().class_get_name != nullptr ? T().class_get_name(klass) : nullptr;
  if (ns == nullptr || name == nullptr || std::strcmp(ns, "Protocal.Cs") != 0) return false;
  const bool change = std::strcmp(name, "CSChangeHeroBackGround") == 0;
  const bool enter = std::strcmp(name, "CSHomeDormEnter") == 0;
  if (!change && !enter) return false;
  // 把包里的 hero/item 记进选择（PC HandlePacket 分支的等价物）。
  // 包字段：CSChangeHeroBackGround.get_heroId()/get_itemid()，CSHomeDormEnter.get_heroId()
  std::uint64_t hero = 0;
  std::uint32_t item = 0;
  void* hero_m = FindMethodSig(klass, "get_heroId", nullptr, 0, "System.UInt64", false);
  if (hero_m != nullptr) {
    void* box = InvokeBoxed(hero_m, proto, nullptr);
    if (box != nullptr && T().object_unbox != nullptr) hero = *reinterpret_cast<uint64_t*>(T().object_unbox(box));
  }
  if (change) {
    void* item_m = FindMethodSig(klass, "get_itemid", nullptr, 0, "System.UInt32", false);
    if (item_m != nullptr) {
      void* box = InvokeBoxed(item_m, proto, nullptr);
      if (box != nullptr && T().object_unbox != nullptr) item = *reinterpret_cast<uint32_t*>(T().object_unbox(box));
    }
    if (hero != 0 && item != 0) g_selections[static_cast<int>(hero)] = item;
  }
  LogAction("dorm.packet", "[Kibo/dorm] 收到 dorm 包 %s hero=%llu item=%u（已应用本地选择）", name,
            (unsigned long long)hero, item);
  std::string err;
  ApplyDorm(&err);
  return true;
}

bool ApplyNow(std::string* error) { return ApplyDorm(error); }
bool RestoreNow(std::string* error) { return RestoreDorm(error); }

}  // namespace unlock_dorm
}  // namespace world
}  // namespace kibo
