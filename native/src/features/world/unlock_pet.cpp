// unlockPetSkins 完整版实现（见 unlock_pet.hpp 的 PC 行号对应）。
// 日志 tag：[Kibo/pet]
#include "features/world/unlock_pet.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_skin.hpp"
#include "hook/method_hook.hpp"
#include "json.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "log.hpp"
#include "names/rva_db.hpp"

namespace kibo {
namespace world {
namespace unlock_pet {
namespace {

bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }
api::Table& T() { return api::Get(); }

void AppendName(std::string* missing, const char* name) {
  if (missing == nullptr || name == nullptr) return;
  if (!missing->empty()) *missing += ", ";
  *missing += name;
}

struct Fn {
  const char* name;
  int argc;
  void* fn = nullptr;
  bool Resolve() {
    if (fn == nullptr && name != nullptr) fn = game::Method(name, argc);
    return fn != nullptr;
  }
};
struct Fld {
  const char* name;
  uintptr_t off = 0;
  bool ok = false;
  bool Resolve() {
    if (!ok && name != nullptr && game::HasField(name)) {
      off = game::FieldOffset(name);
      ok = true;
    }
    return ok;
  }
};

// ---- 收包（NetMsgData / CSWearPetSkinReq / SCPetWearPetSkinRsp）
Fld f_proto{"NetMsgData::protoData"};
Fn fn_packet_callback{"NetMsgData::get_callback", 0};
Fn fn_callback_invoke{"Azur.Gameplay.Core.Net.OnNetMsgCallback::Invoke", 2};
Fn fn_req_guid{"Protocal.Cs.CSWearPetSkinReq::get_petGuid", 0};
Fn fn_req_skin{"Protocal.Cs.CSWearPetSkinReq::get_skinId", 0};
Fn fn_resp_ctor{"Protocal.Cs.SCPetWearPetSkinRsp::.ctor", 0};
Fn fn_resp_guid{"Protocal.Cs.SCPetWearPetSkinRsp::set_petGuid", 1};
Fn fn_resp_skin{"Protocal.Cs.SCPetWearPetSkinRsp::set_skinId", 1};

// ---- 玩家 / 宠物存储
Fn fn_player_mgr{"Lens.Gameplay.Modules.Azur.AzurWorld::get_playerMgr", 0};
Fn fn_player_data{"Azur.Gameplay.PlayerModule.PlayerManager::get_myPlayerData", 0};
Fn fn_adapter{"Azur.Gameplay.PlayerModule.PlayerManager::get_myPlayerUnitAdapter", 0};
Fn fn_pet_store{"Azur.Gameplay.PlayerModule.MyPlayerData::get_petData", 0};
Fn fn_pet_entity{"Azur.Gameplay.PlayerModule.MyPlayerData::GetPetEntity", 0};
Fn fn_handle_entity{"Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", 0};
Fld f_entity_data{"Lens.Gameplay.Modules.BigWorld.Entity::data"};
Fld f_kibo_skin{"Lens.Gameplay.Modules.BigWorld.KiBoData::<skinId>k__BackingField"};
Fld f_alive_uuid{"Lens.Gameplay.Modules.BigWorld.AliveData::UUID"};
Fn fn_get_pet{"Lens.Gameplay.UI.PetStore::GetPet", 2};
Fld f_pet_guid{"Lens.Gameplay.UI.PetData::guid"};
Fld f_pet_config{"Lens.Gameplay.UI.PetData::configId"};
Fld f_pet_skin{"Lens.Gameplay.UI.PetData::wearSkinId"};
Fld f_pet_hero{"Lens.Gameplay.UI.PetData::heroId"};
Fld f_pet_skin_ids{"Lens.Gameplay.UI.PetStore::m_petSkinIds"};

// ---- 3 个同步 hook
Fn fn_pet_populate{"Lens.Gameplay.UI.PetData::Populate", 1};
Fn fn_pet_normal{"Lens.Gameplay.UI.PetData::SyncNormalPetInfo", 1};
Fn fn_pet_trial{"Lens.Gameplay.UI.PetData::SyncTrialPetInfo", 1};

// ---- 皮肤目录（TDPetSkin 行）
Fn fn_pet_table_id{"Azur.Gameplay.Table.TDPetSkin::get_id", 0};
Fn fn_pet_table_kibo{"Azur.Gameplay.Table.TDPetSkin::get_kiboId", 0};

// ---- 队伍/预创建副本（宠物半边，PC CreateRecords 668-687）
Fld f_formations{"Azur.Gameplay.PlayerModule.MyPlayerData::formationHeroes"};
Fld f_adapter_creations{"Azur.Gameplay.PlayerModule.PlayerUnitAdapter::m_FormationCreateDataDic"};
Fld f_formation_creation{"Azur.Gameplay.PlayerModule.FormationHero::createData"};
Fld f_creation_pet_guid{"Azur.Gameplay.PlayerModule.HeroCreateData::petGuid"};
Fld f_creation_pet_skin{"Azur.Gameplay.PlayerModule.HeroCreateData::petSkinId"};

// ---- ResolveHeroConfigId（PC 2266-2300 的简化等价：GetHero(guid).configId）
Fld f_player_hero_data{"Azur.Gameplay.PlayerModule.MyPlayerData::heroData"};
Fn fn_get_hero{"Azur.Gameplay.PlayerModule.HeroStore::GetHero", 1};
Fld f_hero_guid{"Azur.Gameplay.PlayerModule.HeroData::guid"};
Fld f_hero_config{"Azur.Gameplay.PlayerModule.HeroData::configId"};

// ---- 可选：模型刷新（PC RefreshModels 等）
Fn fn_mount_control{"Azur.Gameplay.PlayerModule.MyPlayerData::get_isMountMainControl", 0};
Fn fn_refresh_formation{"Azur.Gameplay.PlayerModule.PlayerUnitAdapter::RefreshFormation", 2};

// 类指针
void* g_cs_pet_request = nullptr;   // Protocal.Cs.CSWearPetSkinReq
void* g_pet_response = nullptr;     // Protocal.Cs.SCPetWearPetSkinRsp
void* g_pet_data_class = nullptr;   // Lens.Gameplay.UI.PetData
void* g_kibo_class = nullptr;       // Lens.Gameplay.Modules.BigWorld.KiBoData
void* g_pet_table_class = nullptr;  // Azur.Gameplay.Table.TDPetSkinTable

// ---------------------------------------------------------------- 运行时元数据
void* ClassOf(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }

void* FindMi(void* klass, const char* name, int argc) {
  if (klass == nullptr || name == nullptr || T().class_get_method_from_name == nullptr) return nullptr;
  return T().class_get_method_from_name(klass, name, argc);
}

void* MethodPointerOfMi(void* mi) {
  if (mi == nullptr) return nullptr;
  void* p0 = *reinterpret_cast<void**>(mi);
  if (p0 != nullptr) return p0;
  return *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mi) + 8);
}

// 泛型基类方法（TDBaseTable<object,TDPetSkin,int>::GetInstance/GetData）：
// PC 用 metadata 反射能拿到继承方法；本仓库 game::Method 只查声明类，
// 所以沿 il2cpp_class_get_parent 逐级找，并用 MethodInfo.methodPointer 调用。
struct DeepMethod {
  void* mi = nullptr;
  void* fn = nullptr;
  bool ok() const { return mi != nullptr && fn != nullptr; }
};

DeepMethod ResolveDeep(void* klass, const char* name, int argc) {
  DeepMethod out;
  using ParentFn = void* (*)(void*);
  static ParentFn parent_of =
      reinterpret_cast<ParentFn>(kibo::api::RawExport("il2cpp_class_get_parent"));
  for (void* k = klass; k != nullptr; k = parent_of != nullptr ? parent_of(k) : nullptr) {
    void* mi = FindMi(k, name, argc);
    if (mi == nullptr) continue;
    out.mi = mi;
    out.fn = MethodPointerOfMi(mi);
    if (out.ok()) return out;
  }
  return out;
}

// PetData::Populate 有 3 个 argc=1 重载（HeroAttrInfo / PetAttrInfo / PetbaseInfo），
// 只靠 name+argc 会命中错误的那个；这里按「第 0 个参数的类型名」精确匹配。
// 需要 il2cpp_method_get_param（RawExport）+ class_from_il2cpp_type/class_get_name。
void* FindMiByParam(void* klass, const char* name, int argc, const char* param_class_name) {
  if (klass == nullptr || name == nullptr || T().class_get_methods == nullptr ||
      T().method_get_name == nullptr) {
    return nullptr;
  }
  using ParamTypeFn = void* (*)(void*, int);
  static ParamTypeFn param_type_of =
      reinterpret_cast<ParamTypeFn>(kibo::api::RawExport("il2cpp_method_get_param"));
  void* iter = nullptr;
  while (void* candidate = T().class_get_methods(klass, &iter)) {
    const char* candidate_name = T().method_get_name(candidate);
    if (candidate_name == nullptr || std::strcmp(candidate_name, name) != 0) continue;
    if (T().method_get_param_count != nullptr &&
        T().method_get_param_count(candidate) != argc) {
      continue;
    }
    if (param_type_of == nullptr || T().class_from_il2cpp_type == nullptr ||
        T().class_get_name == nullptr) {
      return candidate;  // 没有参数类型 API：只能按 name+argc（调用方会记录风险）
    }
    void* type = param_type_of(candidate, 0);
    if (type == nullptr) continue;
    void* param_class = T().class_from_il2cpp_type(type);
    if (param_class == nullptr) continue;
    const char* class_name = T().class_get_name(param_class);
    if (class_name != nullptr && std::strcmp(class_name, param_class_name) == 0) return candidate;
  }
  return nullptr;
}

DeepMethod g_tbl_get_instance;  // GetInstance(bool) static -> TDBaseTable
DeepMethod g_tbl_get_data;      // GetData(int,bool) static -> TDPetSkin

template <class R, class... A>
inline R CallMi(void* fn, void* mi, void* self, A... args) {
  return reinterpret_cast<R (*)(void*, A..., void*)>(fn)(self, args..., mi);
}
template <class R, class... A>
inline R CallStaticMi(void* fn, void* mi, A... args) {
  return reinterpret_cast<R (*)(A..., void*)>(fn)(args..., mi);
}

bool RuntimeInvoke(void* mi, void* self, void** args, void** out) {
  if (mi == nullptr || T().runtime_invoke == nullptr) return false;
  void* exc = nullptr;
  void* result = T().runtime_invoke(mi, self, args, &exc);
  if (exc != nullptr) return false;
  if (out != nullptr) *out = result;
  return true;
}
bool UnboxI32(void* box, int32_t* out) {
  if (box == nullptr || out == nullptr || T().object_unbox == nullptr) return false;
  *out = *reinterpret_cast<int32_t*>(T().object_unbox(box));
  return true;
}
bool InvokeI32(void* mi, void* self, void** args, int32_t* out) {
  void* box = nullptr;
  if (!RuntimeInvoke(mi, self, args, &box)) return false;
  return UnboxI32(box, out);
}
bool InvokeBool(void* mi, void* self, void** args, bool* out) {
  void* box = nullptr;
  if (!RuntimeInvoke(mi, self, args, &box) || box == nullptr) return false;
  if (T().object_unbox == nullptr) return false;
  *out = *reinterpret_cast<uint8_t*>(T().object_unbox(box)) != 0;
  return true;
}
void* UnboxOf(void* box) {
  return (box != nullptr && T().object_unbox != nullptr) ? T().object_unbox(box) : nullptr;
}

// ---------------------------------------------------------------- 集合遍历
// Dictionary / TDBaseTable 都走托管枚举器（PC Collect/Pairs/PetCatalog 同款）。
template <class F>
bool EachEnumerator(void* collection, F&& callback) {
  if (collection == nullptr) return true;
  void* mi_begin = FindMi(ClassOf(collection), "GetEnumerator", 0);
  void* boxed_enumerator = nullptr;
  if (!RuntimeInvoke(mi_begin, collection, nullptr, &boxed_enumerator) || boxed_enumerator == nullptr) {
    return false;
  }
  void* enumerator = UnboxOf(boxed_enumerator);
  void* enum_class = ClassOf(boxed_enumerator);
  if (enumerator == nullptr || enum_class == nullptr) return false;
  void* mi_move = FindMi(enum_class, "MoveNext", 0);
  void* mi_current = FindMi(enum_class, "get_Current", 0);
  if (mi_move == nullptr || mi_current == nullptr) return false;
  bool ok = true;
  unsigned guard = 0;
  for (;;) {
    bool more = false;
    if (!InvokeBool(mi_move, enumerator, nullptr, &more) || !more) break;
    if (++guard > 8192) { ok = false; break; }
    void* pair_box = nullptr;
    if (!RuntimeInvoke(mi_current, enumerator, nullptr, &pair_box) || pair_box == nullptr) {
      ok = false;
      break;
    }
    if (!callback(pair_box)) { ok = false; break; }
  }
  void* mi_dispose = FindMi(enum_class, "Dispose", 0);
  if (mi_dispose != nullptr) {
    void* ignored = nullptr;
    RuntimeInvoke(mi_dispose, enumerator, nullptr, &ignored);
  }
  return ok;
}

void* PairValueObj(void* pair_box) {
  if (pair_box == nullptr) return nullptr;
  void* data = UnboxOf(pair_box);
  if (data == nullptr) return nullptr;
  void* value = nullptr;
  RuntimeInvoke(FindMi(ClassOf(pair_box), "get_Value", 0), data, nullptr, &value);
  return value;
}

bool HashSetAddInt(void* set, int32_t id) {
  if (set == nullptr) return false;
  void* args[]{&id};
  bool inserted = false;
  return InvokeBool(FindMi(ClassOf(set), "Add", 1), set, args, &inserted) && inserted;
}
bool HashSetRemoveInt(void* set, int32_t id) {
  if (set == nullptr) return false;
  void* args[]{&id};
  bool removed = false;
  InvokeBool(FindMi(ClassOf(set), "Remove", 1), set, args, &removed);
  return removed;
}

// ---------------------------------------------------------------- 状态
std::atomic<int> g_bind_gen{-1};
bool g_bound = false;
std::mutex g_mu;
std::string g_missing;
std::string g_error;

constexpr int32_t kOwnerPetWear = 0;
constexpr int32_t kOwnerCreation = 1;
constexpr int32_t kOwnerKiboSkin = 2;
struct Change {
  int32_t owner;
  uint64_t guid;
  int32_t original;
  int32_t applied;
};
std::vector<Change> g_changes;
std::unordered_map<uint64_t, uint32_t> g_chosen;  // guid -> skin（PC chosen_pet_skins）
struct PetIdentity {
  uint64_t guid = 0;
  uint64_t hero = 0;
  int32_t config = 0;
};
std::unordered_map<uint64_t, PetIdentity> g_identities;  // PC pet_identities

std::vector<int32_t> g_expanded_ids;  // ExpandPetSet 添加过的 id
void* g_expanded_set = nullptr;

kibo::hook::MethodHook g_hook_populate;
kibo::hook::MethodHook g_hook_normal;
kibo::hook::MethodHook g_hook_trial;
void* g_original_populate = nullptr;
void* g_original_normal = nullptr;
void* g_original_trial = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_send_hits{0};
std::atomic<uint64_t> g_populate_hits{0};
bool g_handler_registered = false;

using SyncFn = void (*)(void* pet, void* info, const void* method);

void SetError(const std::string& error) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = error;
}
void ClearError() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error.clear();
}

// ---------------------------------------------------------------- 字段读写
int32_t ReadI32F(void* obj, const Fld& f) {
  if (obj == nullptr || !f.ok) return 0;
  return *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + f.off);
}
void WriteI32F(void* obj, const Fld& f, int32_t value) {
  if (obj == nullptr || !f.ok) return;
  *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + f.off) = value;
}
uint64_t ReadU64F(void* obj, const Fld& f) {
  if (obj == nullptr || !f.ok) return 0;
  return *reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(obj) + f.off);
}
void* ReadObjF(void* obj, const Fld& f) {
  if (obj == nullptr || !f.ok) return nullptr;
  return *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + f.off);
}

// ---------------------------------------------------------------- 存档（PC SaveSelections pet 段）
std::string StorePath() {
  const char* loaded = kibo::names::LoadedPath();
  if (loaded == nullptr || *loaded == 0) return std::string();
  std::string p(loaded);
  const size_t cut = p.find_last_of('/');
  if (cut == std::string::npos) return std::string();
  return p.substr(0, cut + 1) + "pet_skins.json";
}

bool ReadWholeFile(const std::string& path, std::string* out) {
  if (path.empty() || out == nullptr) return false;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  char buf[4096];
  size_t n = 0;
  out->clear();
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->append(buf, n);
  std::fclose(f);
  return true;
}

bool WriteWholeFile(const std::string& path, const std::string& text) {
  if (path.empty()) return false;
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  const size_t wrote = std::fwrite(text.data(), 1, text.size(), f);
  std::fclose(f);
  return wrote == text.size();
}

bool SaveSelections() {
  std::unordered_map<uint64_t, uint32_t> chosen;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    chosen = g_chosen;
  }
  const std::string path = StorePath();
  if (path.empty()) return false;
  std::string text = "{\"schemaVersion\":1,\"pets\":{";
  bool first = true;
  for (const auto& entry : chosen) {
    if (!first) text += ",";
    first = false;
    text += "\"" + std::to_string(entry.first) + "\":" + std::to_string(entry.second);
  }
  text += "}}\n";
  return WriteWholeFile(path, text);
}

bool LoadSelections() {
  const std::string path = StorePath();
  if (path.empty()) return true;
  std::string text;
  if (!ReadWholeFile(path, &text) || text.empty()) return true;
  kibo::json::Value doc;
  std::string err;
  if (!kibo::json::Parse(text, &doc, &err) || !doc.isObject()) {
    SetError("pet_skins.json 不是合法 JSON（已忽略）");
    return false;
  }
  std::unordered_map<uint64_t, uint32_t> chosen;
  if (const kibo::json::Value* pets = doc.Get("pets")) {
    if (pets->isObject()) {
      for (const auto& entry : pets->obj) {
        const double value = entry.second.isNumber() ? entry.second.num : 0;
        const uint64_t guid = std::strtoull(entry.first.c_str(), nullptr, 10);
        if (guid != 0 && value > 0 && value <= 4294967295.0) {
          chosen[guid] = static_cast<uint32_t>(value);
        }
      }
    }
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_chosen = chosen;
  return true;
}

void RecordChosen(uint64_t guid, uint32_t skin) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (guid != 0) g_chosen[guid] = skin;
}
void EraseChosen(uint64_t guid) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_chosen.erase(guid);
}
void ClearChosen() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_chosen.clear();
}
void RememberIdentity(uint64_t guid, const PetIdentity& identity) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_identities[guid] = identity;
}
void ForgetIdentity(uint64_t guid) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_identities.erase(guid);
}

void Journal(int32_t owner, uint64_t guid, int32_t original, int32_t applied) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto& change : g_changes) {
    if (change.owner != owner || change.guid != guid) continue;
    change.applied = applied;
    return;
  }
  g_changes.push_back(Change{owner, guid, original, applied});
}

// ---------------------------------------------------------------- 玩家上下文
struct PetCtx {
  void* manager = nullptr;
  void* player = nullptr;
  void* adapter = nullptr;
  void* store = nullptr;
};

bool PrepareCtx(PetCtx* ctx, bool set_error = true) {
  if (ctx == nullptr) return false;
  void* manager = CallStatic<void*>(fn_player_mgr.fn);
  if (manager == nullptr) {
    if (set_error) SetError("PlayerManager 未就绪（未进大世界/加载中）");
    return false;
  }
  void* player = Call<void*>(fn_player_data.fn, manager);
  if (player == nullptr) {
    if (set_error) SetError("MyPlayerData 未就绪");
    return false;
  }
  void* adapter = Call<void*>(fn_adapter.fn, manager);
  void* store = Call<void*>(fn_pet_store.fn, player);
  if (store == nullptr) {
    if (set_error) SetError("PetStore 未就绪");
    return false;
  }
  ctx->manager = manager;
  ctx->player = player;
  ctx->adapter = adapter;
  ctx->store = store;
  return true;
}

void DispatchRefresh() {
  if (fn_mount_control.fn != nullptr) {
    // PC RefreshModels：坐骑主控时等待（避免刷新打断骑乘）
    PetCtx ctx;
    if (PrepareCtx(&ctx, false) && Call<bool>(fn_mount_control.fn, ctx.player)) return;
  }
  if (fn_refresh_formation.fn == nullptr) return;
  PetCtx ctx;
  if (!PrepareCtx(&ctx, false) || ctx.adapter == nullptr) return;
  Call<void>(fn_refresh_formation.fn, ctx.adapter, static_cast<void*>(nullptr), true);
}

// PC 2266-2300 ResolveHeroConfigId（用 HeroStore.GetHero 直接取 configId，等价且更短）
uint32_t ResolveHeroConfigId(uint64_t hero_guid) {
  if (hero_guid == 0) return 0;
  const uint32_t fallback = static_cast<uint32_t>((hero_guid >> 32) & 0x00ffffffULL);
  PetCtx ctx;
  if (!PrepareCtx(&ctx, false)) return fallback;
  void* heroes = ReadObjF(ctx.player, f_player_hero_data);
  if (heroes == nullptr) return fallback;
  void* hero = Call<void*>(fn_get_hero.fn, heroes, hero_guid);
  if (hero == nullptr) return fallback;
  const int32_t config = ReadI32F(hero, f_hero_config);
  return config > 0 ? static_cast<uint32_t>(config) : fallback;
}

// PC SelectedPetSkin 1634-1657
uint32_t SelectedPetSkin(void* pet) {
  if (pet == nullptr || !OnGameThread()) return 0;
  const uint64_t guid = ReadU64F(pet, f_pet_guid);
  const uint64_t owner = ReadU64F(pet, f_pet_hero);
  const int32_t config = ReadI32F(pet, f_pet_config);
  std::unordered_map<uint64_t, uint32_t> chosen;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    chosen = g_chosen;
  }
  for (const auto& entry : chosen) {
    const uint64_t selected_guid = entry.first;
    const uint32_t skin = entry.second;
    if (skin == 0) continue;
    if (selected_guid == guid || ((selected_guid & 0x00ffffffffffffffULL) == (guid & 0x00ffffffffffffffULL))) {
      return skin;
    }
    PetIdentity identity;
    bool found = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      const auto it = g_identities.find(selected_guid);
      if (it != g_identities.end()) {
        identity = it->second;
        found = true;
      }
    }
    if (!found) continue;
    if (identity.guid == guid) return skin;
    if (owner == 0 || identity.hero == 0 || identity.config != config) continue;
    if (owner == identity.hero) return skin;
    const uint32_t owner_config = ResolveHeroConfigId(owner);
    if (owner_config != 0 && owner_config == ResolveHeroConfigId(identity.hero)) return skin;
  }
  return 0;
}

// PC CreateRecords 668-687 的宠物半边：formationHeroes / m_FormationCreateDataDic 里的
// HeroCreateData.petSkinId。
int ApplyPetCreation(PetCtx& ctx, uint64_t pet_guid, int32_t skin) {
  int changed = 0;
  auto apply = [&](void* record) {
    if (record == nullptr) return true;
    const uint64_t record_guid = ReadU64F(record, f_creation_pet_guid);
    if (record_guid == 0 || record_guid != pet_guid) return true;
    const int32_t before = ReadI32F(record, f_creation_pet_skin);
    if (before != skin) {
      WriteI32F(record, f_creation_pet_skin, skin);
      Journal(kOwnerCreation, pet_guid, before, skin);
      ++changed;
    }
    return true;
  };
  void* formations = ReadObjF(ctx.player, f_formations);
  if (formations != nullptr) {
    EachEnumerator(formations, [&](void* pair) {
      void* formation = PairValueObj(pair);
      return formation == nullptr ? true : apply(ReadObjF(formation, f_formation_creation));
    });
  }
  void* creations = ctx.adapter != nullptr ? ReadObjF(ctx.adapter, f_adapter_creations) : nullptr;
  if (creations != nullptr) EachEnumerator(creations, [&](void* pair) { return apply(PairValueObj(pair)); });
  return changed;
}

// PC ApplyPet 843-891 的 live KiBoData 半边
void ApplyLiveKibo(PetCtx& ctx, uint64_t pet_guid, uint64_t canonical_guid, int32_t skin) {
  if (fn_pet_entity.fn == nullptr) return;
  void* handle = Call<void*>(fn_pet_entity.fn, ctx.player);
  if (handle == nullptr) return;
  void* entity = Call<void*>(fn_handle_entity.fn, handle);
  if (entity == nullptr) return;
  void* data = ReadObjF(entity, f_entity_data);
  if (data == nullptr || ClassOf(data) != g_kibo_class) return;
  const uint64_t live_guid = ReadU64F(data, f_alive_uuid);
  const bool matches = live_guid == pet_guid || live_guid == canonical_guid ||
                       ((live_guid & 0x00ffffffffffffffULL) == (pet_guid & 0x00ffffffffffffffULL));
  if (!matches) return;
  const int32_t before = ReadI32F(data, f_kibo_skin);
  if (before != skin) {
    WriteI32F(data, f_kibo_skin, skin);
    Journal(kOwnerKiboSkin, pet_guid, before, skin);
  }
}

// PC ApplyPet：GetPet -> 目录校验 -> 写 wearSkinId -> creation 副本 -> live KiBoData
bool ApplyPet(uint64_t guid, uint32_t skin) {
  if (guid == 0) return false;
  PetCtx ctx;
  if (!PrepareCtx(&ctx)) return false;
  bool own_only = false;
  void* pet = Call<void*>(fn_get_pet.fn, ctx.store, guid, own_only);
  if (pet == nullptr) {
    SetError("找不到该宠物记录（GetPet 返回空）");
    return false;
  }
  const int32_t pet_config = ReadI32F(pet, f_pet_config);
  if (skin != 0) {
    if (!g_tbl_get_data.ok()) {
      SetError("宠物皮肤目录未绑定（TDPetSkinTable.GetData 解析失败），本次不做校验");
      LOGW("[Kibo/pet] 跳过皮肤目录校验：GetData 未解析（建议：确认 TDBaseTable 基类方法可解析）");
    } else {
      void* config =
          CallStaticMi<void*>(g_tbl_get_data.fn, g_tbl_get_data.mi, static_cast<int32_t>(skin), false);
      int32_t actual = 0;
      int32_t kibo = 0;
      const bool valid =
          config != nullptr &&
          (actual = Call<int32_t>(fn_pet_table_id.fn, config)) == static_cast<int32_t>(skin) &&
          (kibo = Call<int32_t>(fn_pet_table_kibo.fn, config)) == pet_config;
      if (!valid) {
        SetError("皮肤不属于该宠物的可用目录（id/kiboId 不匹配）");
        return false;
      }
    }
  }
  RememberIdentity(guid, PetIdentity{ReadU64F(pet, f_pet_guid), ReadU64F(pet, f_pet_hero), pet_config});
  const int32_t before = ReadI32F(pet, f_pet_skin);
  const int32_t applied = static_cast<int32_t>(skin);
  if (before != applied) {
    WriteI32F(pet, f_pet_skin, applied);
    Journal(kOwnerPetWear, guid, before, applied);
  }
  const int creation_changed = ApplyPetCreation(ctx, guid, applied);
  const uint64_t canonical = ReadU64F(pet, f_pet_guid);
  ApplyLiveKibo(ctx, guid, canonical, applied);
  if (canonical != 0 && canonical != guid) {
    ApplyPetCreation(ctx, canonical, applied);
    ApplyLiveKibo(ctx, canonical, canonical, applied);
  }
  RecordChosen(guid, skin);
  ClearError();
  DispatchRefresh();
  SaveSelections();
  const uint64_t hits = g_populate_hits.fetch_add(1, std::memory_order_relaxed) + 1;
  LogAction("pet.apply",
            "[Kibo/pet] 换装 petGuid=%llu skin=%u（wear %d->%d，creation 改 %d 条，累计 %llu）",
            static_cast<unsigned long long>(guid), skin, before, applied, creation_changed,
            static_cast<unsigned long long>(hits));
  return true;
}

// PC SendHook pet 分支：完成包（构造 SCPetWearPetSkinRsp 作为 response）
bool CompletePacket(void* packet, void* response, int32_t code) {
  void* callback = Call<void*>(fn_packet_callback.fn, packet);
  if (callback == nullptr) return true;
  Call<void>(fn_callback_invoke.fn, callback, code, response);
  return true;
}

// PC SendHook pet 分支 1740-1766
bool PetPacketHandler(void* packet) {
  static thread_local bool t_in = false;
  if (t_in) return false;
  t_in = true;
  struct Guard {
    bool& flag;
    explicit Guard(bool& value) : flag(value) {}
    ~Guard() { flag = false; }
  } guard(t_in);
  if (!g_enabled.load(std::memory_order_acquire) || !g_bound || packet == nullptr) return false;
  if (!OnGameThread()) return false;
  void* proto = ReadObjF(packet, f_proto);
  if (proto == nullptr) return false;
  if (ClassOf(proto) != g_cs_pet_request) return false;
  const uint64_t guid = Call<uint64_t>(fn_req_guid.fn, proto);
  const uint32_t skin = Call<uint32_t>(fn_req_skin.fn, proto);
  if (guid == 0) {
    SetError("CSWearPetSkinReq.petGuid=0");
    LogOnce("pet.packet.guid0",
            "[Kibo/pet] 拦截到 CSWearPetSkinReq 但 petGuid=0，已放行给服务器；"
            "建议：打开宠物界面重新选择皮肤后重试");
    return false;
  }
  const bool applied = ApplyPet(guid, skin);
  void* response = nullptr;
  if (applied && g_pet_response != nullptr && T().object_new != nullptr) {
    response = T().object_new(g_pet_response);
    if (response != nullptr) {
      Call<void>(fn_resp_ctor.fn, response);
      Call<void>(fn_resp_guid.fn, response, guid);
      Call<void>(fn_resp_skin.fn, response, skin);
    }
  }
  CompletePacket(packet, response, applied ? 0 : 1);
  g_send_hits.fetch_add(1, std::memory_order_relaxed);
  LogAction("pet.packet", "[Kibo/pet] 拦截 CSWearPetSkinReq guid=%llu skin=%u applied=%d",
            static_cast<unsigned long long>(guid), skin, applied ? 1 : 0);
  return true;
}

// ---------------------------------------------------------------- 皮肤目录（ExpandPetSet）
bool PetCatalogIds(std::vector<int32_t>* ids) {
  if (ids == nullptr) return false;
  if (!g_tbl_get_instance.ok()) return false;
  void* table = CallStaticMi<void*>(g_tbl_get_instance.fn, g_tbl_get_instance.mi, true);
  if (table == nullptr) return false;
  const bool ok = EachEnumerator(table, [&](void* pair) {
    void* skin = PairValueObj(pair);
    if (skin == nullptr) return true;
    const int32_t id = Call<int32_t>(fn_pet_table_id.fn, skin);
    if (id > 0) ids->push_back(id);
    return true;
  });
  return ok;
}

// PC ExpandPetSet 937-977：把目录里所有宠物皮肤 id 塞进 PetStore.m_petSkinIds
bool ExpandPetSet() {
  PetCtx ctx;
  if (!PrepareCtx(&ctx)) return false;
  void* set = ReadObjF(ctx.store, f_pet_skin_ids);
  if (set == nullptr) {
    SetError("PetStore.m_petSkinIds 未就绪");
    return false;
  }
  if (g_expanded_set == set) return true;
  std::vector<int32_t> ids;
  if (!PetCatalogIds(&ids) || ids.empty()) {
    SetError("宠物皮肤目录为空/不可枚举（TDPetSkinTable.GetInstance+枚举器）");
    return false;
  }
  g_expanded_set = set;
  g_expanded_ids.clear();
  for (int32_t id : ids) {
    if (HashSetAddInt(set, id)) g_expanded_ids.push_back(id);
  }
  LogAction("pet.expand", "[Kibo/pet] 已把 %zu 个宠物皮肤加入本地已拥有集合（新增 %zu）", ids.size(),
            g_expanded_ids.size());
  return true;
}

// PC RestorePetSet 892-903
bool RestorePetSet() {
  if (g_expanded_set == nullptr) return true;
  // 切世界/重登后 PetStore 会换实例：对旧集合调用 Remove 有 use-after-free 风险，
  // 直接放弃并清状态（集合本身由服务器同步重建）。
  {
    PetCtx ctx;
    if (PrepareCtx(&ctx, false)) {
      void* current = ReadObjF(ctx.store, f_pet_skin_ids);
      if (current != nullptr && current != g_expanded_set) {
        LogOnce("pet.restore.stale",
                "[Kibo/pet] PetStore 已更换实例，跳过旧集合还原（服务器会同步重建）");
        g_expanded_ids.clear();
        g_expanded_set = nullptr;
        return true;
      }
    }
  }
  for (int32_t id : g_expanded_ids) HashSetRemoveInt(g_expanded_set, id);
  if (!g_expanded_ids.empty()) {
    LogAction("pet.restore", "[Kibo/pet] 已从已拥有集合移除 %zu 个本地皮肤", g_expanded_ids.size());
  }
  g_expanded_ids.clear();
  g_expanded_set = nullptr;
  return true;
}

// ---------------------------------------------------------------- 还原
bool RestoreChanges() {
  std::vector<Change> changes;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    changes.swap(g_changes);
  }
  if (changes.empty()) return true;
  PetCtx ctx;
  if (!PrepareCtx(&ctx, false)) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& change : changes) g_changes.push_back(change);
    return false;
  }
  bool changed = false;
  for (auto it = changes.rbegin(); it != changes.rend(); ++it) {
    if (it->owner == kOwnerPetWear) {
      bool own_only = false;
      void* pet = Call<void*>(fn_get_pet.fn, ctx.store, it->guid, own_only);
      if (pet == nullptr) continue;
      if (ReadI32F(pet, f_pet_skin) != it->applied) continue;
      WriteI32F(pet, f_pet_skin, it->original);
      changed = true;
    } else if (it->owner == kOwnerCreation) {
      auto restore = [&](void* record) {
        if (record == nullptr) return true;
        if (ReadU64F(record, f_creation_pet_guid) != it->guid) return true;
        if (ReadI32F(record, f_creation_pet_skin) != it->applied) return true;
        WriteI32F(record, f_creation_pet_skin, it->original);
        changed = true;
        return true;
      };
      void* formations = ReadObjF(ctx.player, f_formations);
      if (formations != nullptr) {
        EachEnumerator(formations, [&](void* pair) {
          void* formation = PairValueObj(pair);
          return formation == nullptr ? true : restore(ReadObjF(formation, f_formation_creation));
        });
      }
      void* creations = ctx.adapter != nullptr ? ReadObjF(ctx.adapter, f_adapter_creations) : nullptr;
      if (creations != nullptr) EachEnumerator(creations, [&](void* pair) { return restore(PairValueObj(pair)); });
    } else if (it->owner == kOwnerKiboSkin) {
      void* handle = fn_pet_entity.fn != nullptr ? Call<void*>(fn_pet_entity.fn, ctx.player) : nullptr;
      if (handle == nullptr) continue;
      void* entity = Call<void*>(fn_handle_entity.fn, handle);
      if (entity == nullptr) continue;
      void* data = ReadObjF(entity, f_entity_data);
      if (data == nullptr || ClassOf(data) != g_kibo_class) continue;
      const uint64_t live = ReadU64F(data, f_alive_uuid);
      if (live != it->guid && ((live & 0x00ffffffffffffffULL) != (it->guid & 0x00ffffffffffffffULL))) {
        continue;
      }
      if (ReadI32F(data, f_kibo_skin) != it->applied) continue;
      WriteI32F(data, f_kibo_skin, it->original);
      changed = true;
    }
  }
  if (changed) DispatchRefresh();
  return true;
}

// ---------------------------------------------------------------- 同步 hook（3 个）
void ApplyPetSkinAfterSync(void* pet, const kibo::hook::MethodHook& hook, const void* method) {
  if (pet == nullptr || !OnGameThread()) return;
  if (!g_enabled.load(std::memory_order_acquire)) return;
  if (!hook.MatchesMethod(method)) return;
  if (ClassOf(pet) != g_pet_data_class) return;
  const uint32_t skin = SelectedPetSkin(pet);
  if (skin == 0) return;
  const int32_t before = ReadI32F(pet, f_pet_skin);
  if (before == static_cast<int32_t>(skin)) return;
  WriteI32F(pet, f_pet_skin, static_cast<int32_t>(skin));
  Journal(kOwnerPetWear, ReadU64F(pet, f_pet_guid), before, static_cast<int32_t>(skin));
  g_populate_hits.fetch_add(1, std::memory_order_relaxed);
  LogAction("pet.sync", "[Kibo/pet] 同步包改皮肤 petGuid=%llu %d->%u",
            static_cast<unsigned long long>(ReadU64F(pet, f_pet_guid)), before, skin);
}

void PopulateDetour(void* pet, void* info, const void* method) {
  const SyncFn original = reinterpret_cast<SyncFn>(g_original_populate);
  if (original != nullptr) original(pet, info, method);
  kibo::hook::SafeCallback([&] { ApplyPetSkinAfterSync(pet, g_hook_populate, method); });
}
void NormalDetour(void* pet, void* info, const void* method) {
  const SyncFn original = reinterpret_cast<SyncFn>(g_original_normal);
  if (original != nullptr) original(pet, info, method);
  kibo::hook::SafeCallback([&] { ApplyPetSkinAfterSync(pet, g_hook_normal, method); });
}
void TrialDetour(void* pet, void* info, const void* method) {
  const SyncFn original = reinterpret_cast<SyncFn>(g_original_trial);
  if (original != nullptr) original(pet, info, method);
  kibo::hook::SafeCallback([&] { ApplyPetSkinAfterSync(pet, g_hook_trial, method); });
}

// ---------------------------------------------------------------- 绑定
bool Bind() {
  std::string missing;
  int want = 0;
  int got = 0;
  auto need_fn = [&](Fn& fn) {
    ++want;
    if (!fn.Resolve()) {
      AppendName(&missing, fn.name);
      return;
    }
    ++got;
  };
  auto need_fld = [&](Fld& fld) {
    ++want;
    if (!fld.Resolve()) {
      AppendName(&missing, fld.name);
      return;
    }
    ++got;
  };
  // 类指针先解析（PetData 类指针用于 Populate 的 3 个 argc=1 重载精确匹配）
  g_cs_pet_request = kibo::api::FindClass("Protocal.Cs.CSWearPetSkinReq");
  g_pet_response = kibo::api::FindClass("Protocal.Cs.SCPetWearPetSkinRsp");
  g_pet_data_class = kibo::api::FindClass("Lens.Gameplay.UI.PetData");
  g_kibo_class = kibo::api::FindClass("Lens.Gameplay.Modules.BigWorld.KiBoData");
  g_pet_table_class = kibo::api::FindClass("Azur.Gameplay.Table.TDPetSkinTable");

  need_fld(f_proto);
  need_fn(fn_packet_callback);
  need_fn(fn_callback_invoke);
  need_fn(fn_req_guid);
  need_fn(fn_req_skin);
  need_fn(fn_resp_ctor);
  need_fn(fn_resp_guid);
  need_fn(fn_resp_skin);
  need_fn(fn_player_mgr);
  need_fn(fn_player_data);
  need_fn(fn_adapter);
  need_fn(fn_pet_store);
  need_fn(fn_pet_entity);
  need_fn(fn_handle_entity);
  need_fld(f_entity_data);
  need_fld(f_kibo_skin);
  need_fld(f_alive_uuid);
  need_fn(fn_get_pet);
  need_fld(f_pet_guid);
  need_fld(f_pet_config);
  need_fld(f_pet_skin);
  need_fld(f_pet_hero);
  need_fld(f_pet_skin_ids);
  // 3 个同步方法按「参数类型 = PetbaseInfo」精确匹配：PetData.Populate 有 3 个 argc=1 重载
  // （HeroAttrInfo / PetAttrInfo / PetbaseInfo），只按 name+argc 会挂错方法。
  auto need_sync = [&](Fn& fn, const char* method_name) {
    ++want;
    void* mi = FindMiByParam(g_pet_data_class, method_name, 1, "PetbaseInfo");
    void* ptr = MethodPointerOfMi(mi);
    if (ptr == nullptr) {
      AppendName(&missing, fn.name);
      LOGW("[Kibo/pet] 重载解析失败：%s(PetbaseInfo)（argc=1 的多个重载无法按参数类型区分）",
           method_name);
      return;
    }
    fn.fn = ptr;
    ++got;
  };
  need_sync(fn_pet_populate, "Populate");
  need_sync(fn_pet_normal, "SyncNormalPetInfo");
  need_sync(fn_pet_trial, "SyncTrialPetInfo");
  need_fn(fn_pet_table_id);
  need_fn(fn_pet_table_kibo);
  need_fld(f_formations);
  need_fld(f_adapter_creations);
  need_fld(f_formation_creation);
  need_fld(f_creation_pet_guid);
  need_fld(f_creation_pet_skin);
  need_fld(f_player_hero_data);
  need_fn(fn_get_hero);
  need_fld(f_hero_guid);
  need_fld(f_hero_config);
  // 类指针计数 + 缺失检查
  auto need_class = [&](void* klass, const char* label) {
    ++want;
    if (klass != nullptr) {
      ++got;
      return;
    }
    AppendName(&missing, label);
  };
  need_class(g_cs_pet_request, "class Protocal.Cs.CSWearPetSkinReq");
  need_class(g_pet_response, "class Protocal.Cs.SCPetWearPetSkinRsp");
  need_class(g_pet_data_class, "class Lens.Gameplay.UI.PetData");
  need_class(g_kibo_class, "class Lens.Gameplay.Modules.BigWorld.KiBoData");
  need_class(g_pet_table_class, "class Azur.Gameplay.Table.TDPetSkinTable");
  // 泛型基类方法（TDBaseTable<object,TDPetSkin,int>）深查找
  g_tbl_get_instance = ResolveDeep(g_pet_table_class, "GetInstance", 1);
  g_tbl_get_data = ResolveDeep(g_pet_table_class, "GetData", 2);
  if (!g_tbl_get_instance.ok()) {
    AppendName(&missing, "TDBaseTable<object,TDPetSkin,int>::GetInstance(bool)（需 class_get_parent 深查找）");
  }
  if (!g_tbl_get_data.ok()) {
    AppendName(&missing, "TDBaseTable<object,TDPetSkin,int>::GetData(int,bool)（需 class_get_parent 深查找）");
  }
  // 可选：模型刷新
  fn_mount_control.Resolve();
  fn_refresh_formation.Resolve();

  const bool bound = missing.empty();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = missing;
    if (bound) g_error.clear();
  }
  g_bound = bound;
  if (bound) {
    LOGI("[Kibo/pet] 绑定就绪：%d/%d 个方法+字段命中（目录深查找 GetInstance=%d GetData=%d；refresh=%d）",
         got, want, g_tbl_get_instance.ok() ? 1 : 0, g_tbl_get_data.ok() ? 1 : 0,
         (fn_refresh_formation.fn != nullptr) ? 1 : 0);
  } else {
    LogOnce("pet.bind.missing",
            "[Kibo/pet] 绑定缺失 %d/%d（一次提示）：%s｜建议：确认游戏版本与 rva 表匹配，"
            "或等程序集加载完成后重新开关一次",
            want - got, want, missing.c_str());
  }
  return bound;
}

// ---------------------------------------------------------------- hook 安装
bool InstallPetHooks(std::string* error) {
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  struct Entry {
    kibo::hook::MethodHook* hook;
    Fn* fn;
    void* detour;
    void** original;
    const char* label;
  };
  const Entry entries[3] = {
      {&g_hook_populate, &fn_pet_populate, reinterpret_cast<void*>(&PopulateDetour),
       &g_original_populate, "PetData.Populate"},
      {&g_hook_normal, &fn_pet_normal, reinterpret_cast<void*>(&NormalDetour), &g_original_normal,
       "PetData.SyncNormalPetInfo"},
      {&g_hook_trial, &fn_pet_trial, reinterpret_cast<void*>(&TrialDetour), &g_original_trial,
       "PetData.SyncTrialPetInfo"},
  };
  for (const Entry& entry : entries) {
    if (entry.hook->Installed()) continue;
    std::string hook_error;
    if (!entry.hook->Install(kibo::hook::DefaultApi(), entry.fn->fn, entry.detour, entry.original,
                             hook_error)) {
      const std::string what = std::string(entry.label) + " hook 安装失败：" + hook_error;
      SetError(what);
      if (error != nullptr) *error = what;
      LOGW("[Kibo/pet] %s｜建议：确认该方法是 AOT 可 patch（非热更解释执行）",
           what.c_str());
      return false;
    }
    LOGI("[Kibo/pet] hook 已装 %s target=%p trampoline=%p mi=%p", entry.label, entry.fn->fn,
         *entry.original, game::MethodInfoForPointer(entry.fn->fn));
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口
bool EnsureBindings() {
  if (g_bound) return true;
  if (!kibo::api::Ready()) return false;
  if (!OnGameThread()) return false;
  const int gen = kibo::api::ImageGeneration();
  if (gen == g_bind_gen.load()) return g_bound;
  g_bind_gen.store(gen);
  return Bind();
}

bool Ready() { return g_bound && kibo::api::Ready(); }

bool Available() {
  EnsureBindings();
  return Ready();
}

const char* Reason() {
  static thread_local char buf[1024];
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_missing.empty()) {
    std::snprintf(buf, sizeof(buf), "unlockPetSkins 绑定不完整（%s）", g_missing.c_str());
    return buf;
  }
  if (!g_error.empty()) {
    std::snprintf(buf, sizeof(buf), "unlockPetSkins：%s", g_error.c_str());
    return buf;
  }
  if (!kibo::api::Ready()) return "il2cpp API 未就绪";
  if (!g_bound) return "绑定尚未解析（等游戏线程下一次 Tick）";
  if (g_enabled.load(std::memory_order_acquire)) {
    return "本地宠物皮肤已开启（只改本机内存；选择已存档，重登后自动重新应用）";
  }
  return "";
}

bool SetEnabled(bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!OnGameThread()) {
    if (error != nullptr) *error = "本地宠物皮肤必须在游戏线程执行（等下一帧）";
    return false;
  }
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (on) {
    if (g_enabled.load(std::memory_order_acquire)) return true;
    // PC Set(unlockPetSkins)：EnsureSendHook + InstallPetHooks + ExpandPetSet
    if (!unlock_skin::EnsurePacketHook(error)) {
      if (error != nullptr) *error = std::string("SendMsg 共用 hook 不可用：") + *error;
      return false;
    }
    if (!InstallPetHooks(error)) return false;
    if (!ExpandPetSet()) {
      std::string ignored;
      RestorePetSet();
      if (error != nullptr) *error = Reason();
      return false;
    }
    if (!g_handler_registered) {
      g_handler_registered = unlock_skin::RegisterPacketHandler(&PetPacketHandler);
      if (!g_handler_registered) {
        if (error != nullptr) *error = "SendMsg 包处理器注册失败（handler 表已满？）";
        return false;
      }
    }
    g_enabled.store(true, std::memory_order_release);
    // PC ApplySaved：按存档重新应用已选宠物皮肤
    if (LoadSelections()) {
      std::unordered_map<uint64_t, uint32_t> saved;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = g_chosen;
      }
      int applied = 0;
      for (const auto& entry : saved) {
        if (ApplyPet(entry.first, entry.second)) ++applied;
      }
      if (!saved.empty()) {
        LogAction("pet.restore", "[Kibo/pet] 从存档重新应用 %d/%zu 个宠物皮肤", applied, saved.size());
      }
    }
    LogAction("pet.enable", "[Kibo/pet] unlockPetSkins 开启（SendMsg pet 分支 + 3 同步 hook + 全皮肤集合）");
    return true;
  }
  g_enabled.store(false, std::memory_order_release);
  const bool restored = RestoreChanges();
  const bool set_restored = RestorePetSet();
  if (!restored || !set_restored) {
    if (error != nullptr) *error = "已关闭本地宠物皮肤，但还原未完全成功（journal 保留，稍后可再试）";
    LOGW("[Kibo/pet] 关闭时还原未完全成功（journal 保留）｜建议：重新开关一次或重进大世界");
    return false;
  }
  LogAction("pet.enable", "[Kibo/pet] unlockPetSkins 关闭（已还原 wearSkinId/creation/KiBoData + 集合）");
  return true;
}

bool RestoreNow(std::string* error) {
  if (error != nullptr) error->clear();
  if (!OnGameThread()) {
    if (error != nullptr) *error = "还原本地宠物皮肤必须在游戏线程执行（等下一帧）";
    return false;
  }
  if (!g_bound) {
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_changes.clear();
      g_identities.clear();
    }
    ClearChosen();
    SaveSelections();
    return true;
  }
  if (!RestoreChanges()) {
    if (error != nullptr) *error = "本地宠物数据还原失败（journal 保留）";
    return false;
  }
  RestorePetSet();
  ClearChosen();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_identities.clear();
  }
  SaveSelections();
  return true;
}

void Tick(uint64_t now_ms) {
  EnsureBindings();
  static uint64_t next_status = 0;
  if (!g_bound || now_ms < next_status) return;
  next_status = now_ms + 30000;
  const uint64_t send_hits = g_send_hits.load(std::memory_order_relaxed);
  const uint64_t sync_hits = g_populate_hits.load(std::memory_order_relaxed);
  const bool enabled = g_enabled.load(std::memory_order_acquire);
  if (!enabled && send_hits == 0 && sync_hits == 0) return;
  int installed = 0;
  if (g_hook_populate.Installed()) ++installed;
  if (g_hook_normal.Installed()) ++installed;
  if (g_hook_trial.Installed()) ++installed;
  size_t journal = 0;
  size_t expanded = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    journal = g_changes.size();
  }
  expanded = g_expanded_ids.size();
  LOGI("[Kibo/pet] 状态 enabled=%d hooks=%d/3 sendHook=%d packetHit=%llu syncHit=%llu "
       "journal=%zu expanded=%zu",
       enabled ? 1 : 0, installed, unlock_skin::PacketHookReady() ? 1 : 0,
       static_cast<unsigned long long>(send_hits), static_cast<unsigned long long>(sync_hits),
       journal, expanded);
}

uint64_t SendHits() { return g_send_hits.load(std::memory_order_relaxed); }
uint64_t PopulateHits() { return g_populate_hits.load(std::memory_order_relaxed); }

}  // namespace unlock_pet
}  // namespace world
}  // namespace kibo
