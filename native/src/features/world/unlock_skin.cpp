// 本地英雄衣装/皮肤（world.unlockHeroSkins）—— PC 完整版。
// 逐条移植自 PC /storage/emulated/0/Kibo-main/src/features/world.cpp：
//   P5.1  2 个 hook：HasHeroHook 1702-1706 / SendHook hero 分支 1730-1739 /
//         EnsureSendHook 1771-1782 / ApplyHero(+ApplyHeroRecords) 700-760 /
//         CreateRecords 668-687 / IsLocalHero 694-700 / ValidateHeroSkin 689-703 /
//         CompletePacket 2265-2281 / Set(unlockHeroSkins) 2533-2553
//   P5.2  技能皮肤 8 连 hook：InstallSkillHooks 1163-1193 与各 Hook 函数：
//         UsingClothingHook 1103-1120 / SyncHeroHook 1121-1135 / GetSkillTwoHook 1136-1152 /
//         SkillPriorityHook 1153-1168 / SkillSlotHook 1169-1186 / NoSlotSkillHook 1187-1206 /
//         AddSkinMappingHook 1147-1152(实际 1207-1213) / IsSkinnedSkillHook 1214-1219 /
//         SkillFallback 1077-1101 / MappedSkill 1055-1066 / SkillInList 1067-1076 /
//         NoSlotLookup 1102-1112 / SelectedClothing 1113-1124
//   持久化：SaveSelections 2309-2318 / LoadSelections 2319-2360 / ApplySavedHeroes 2640-2650
//   清空：clearLocalSkins 的皮肤半边 2578-2585
//   HeroCreateData（队伍/预创建副本）：ApplyHeroRecords 731-739 + CreateRecords 668-687
//
// 数据安全：所有 detour 只在 g_enabled（用户打开 world.unlockHeroSkins）后改数据；
// 关闭后 detour 只做原子读 + MatchesMethod 后立即转发原函数。任何异常都被
// kibo::hook::SafeCallback 吞掉，绝不让异常逃回游戏代码。
#include "features/world/unlock_skin.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "features/world/common.hpp"
#include "hook/method_hook.hpp"
#include "json.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "log.hpp"
#include "names/rva_db.hpp"

namespace kibo {
namespace world {
namespace unlock_skin {
namespace {

bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }
api::Table& T() { return api::Get(); }

void AppendName(std::string* missing, const char* name) {
  if (missing == nullptr || name == nullptr) return;
  if (!missing->empty()) *missing += ", ";
  *missing += name;
}

// ---------------------------------------------------------------- 名字槽（字符串从 PC BindSkinMetadata 1830-1925 照抄）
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

// ---- P5.1 发包含 / 收包解码 / 本地数据
Fn fn_send{"Azur.Gameplay.Core.Net.NetManager::SendMsg", 2};
Fn fn_has_hero{"Azur.Gameplay.PlayerModule.HeroStore::HasHeroClothing", 1};
Fn fn_req_guid{"Protocal.Cs.CSUpdateSkin::get_heroGuid", 0};
Fn fn_req_skin{"Protocal.Cs.CSUpdateSkin::get_skinId", 0};
Fn fn_packet_callback{"NetMsgData::get_callback", 0};
Fn fn_callback_invoke{"Azur.Gameplay.Core.Net.OnNetMsgCallback::Invoke", 2};
Fn fn_player_mgr{"Lens.Gameplay.Modules.Azur.AzurWorld::get_playerMgr", 0};
Fn fn_player_data{"Azur.Gameplay.PlayerModule.PlayerManager::get_myPlayerData", 0};
Fn fn_player_id{"Azur.Gameplay.PlayerModule.PlayerManager::get_myPlayerId", 0};
Fn fn_get_hero{"Azur.Gameplay.PlayerModule.HeroStore::GetHero", 1};
Fld f_proto{"NetMsgData::protoData"};
Fld f_player_hero_data{"Azur.Gameplay.PlayerModule.MyPlayerData::heroData"};
Fld f_hero_guid{"Azur.Gameplay.PlayerModule.HeroData::guid"};
Fld f_hero_config{"Azur.Gameplay.PlayerModule.HeroData::configId"};
Fld f_hero_owner{"Azur.Gameplay.PlayerModule.HeroData::playerId"};
Fld f_hero_clothing{"Azur.Gameplay.PlayerModule.HeroData::clothingId"};

// ---- 队伍/预创建副本（PC CreateRecords 668-687 / ApplyHeroRecords 731-739）
Fn fn_adapter{"Azur.Gameplay.PlayerModule.PlayerManager::get_myPlayerUnitAdapter", 0};
Fld f_player_formations{"Azur.Gameplay.PlayerModule.MyPlayerData::formationHeroes"};
Fld f_adapter_creations{"Azur.Gameplay.PlayerModule.PlayerUnitAdapter::m_FormationCreateDataDic"};
Fld f_formation_creation{"Azur.Gameplay.PlayerModule.FormationHero::createData"};
Fld f_creation_hero_guid{"Azur.Gameplay.PlayerModule.HeroCreateData::heroGuid"};
Fld f_creation_hero_config{"Azur.Gameplay.PlayerModule.HeroCreateData::heroConfigId"};
Fld f_creation_clothing{"Azur.Gameplay.PlayerModule.HeroCreateData::clothingId"};
Fn fn_clothing_ids{"Azur.Gameplay.Table.TDHeroClothingTable::GetClothingIdsByHeroId", 1};

// ---- P5.2 技能皮肤（PC HeroSkillBindings 525-537）
Fn fn_using_clothing{"Azur.Gameplay.PlayerModule.HeroStore::GetUsingClothingId", 2};
Fn fn_sync_hero{"Azur.Gameplay.PlayerModule.HeroStore::SyncOneHeroBaseInfo", 1};
Fn fn_get_skill{"Lens.Gameplay.Modules.BigWorld.SkillProperty::GetSkill", 2};
Fn fn_skill_priority{"Lens.Gameplay.Modules.BigWorld.SkillProperty::GetSkillPriority", 1};
Fn fn_skill_slot{"Lens.Gameplay.Modules.BigWorld.SkillProperty::GetSlotBySkillID", 2};
Fn fn_no_slot_skill{"Lens.Gameplay.Modules.BigWorld.SkillProperty::GetNoSlotSkill", 1};
Fn fn_add_mapping{"Lens.Gameplay.Modules.BigWorld.SkillProperty::AddSkinSkillIdMapping", 2};
Fn fn_is_skinned{"Lens.Gameplay.Modules.BigWorld.HeroSkinHelper::IsSkinnedSkill", 3};
Fld f_skills{"Lens.Gameplay.Modules.BigWorld.SkillProperty::<skills>k__BackingField"};
Fld f_no_slot_skills{
    "Lens.Gameplay.Modules.BigWorld.SkillProperty::<m_noSlotSkillMapBySkillId>k__BackingField"};
Fld f_skin_forward{"Lens.Gameplay.Modules.BigWorld.SkillProperty::m_skinSkillIdMap"};
Fld f_skin_reverse{"Lens.Gameplay.Modules.BigWorld.SkillProperty::m_skinSkillIdReverseMap"};
Fld f_grade_reverse{"Lens.Gameplay.Modules.BigWorld.SkillProperty::m_gradeSkillReverseMap"};
Fld f_skill_id{"Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill::<id>k__BackingField"};
Fld f_skill_priority{"Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill::<priority>k__BackingField"};

// ---- 可选：主玩家模型刷新（PC dispatch_refresh 1899）
Fn fn_hero_mgr{"Lens.Gameplay.Modules.Azur.AzurWorld::get_heroMgr", 0};
Fn fn_dispatch_refresh{"Azur.Gameplay.PlayerModule.HeroManager::DispatchRefreshMainPlayer", 0};

// List<int>（衣装表）与 List<SkillProperty.Skill>：布局回退（common.cpp ListApi）。
const char* const kIntCountNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Count",
    "System.Collections.Generic.List`1<System.Int32>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kIntItemNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Item",
    "System.Collections.Generic.List`1<System.Int32>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
const char* const kSkillCountNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill>::get_Count",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kSkillItemNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill>::get_Item",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
ListApi kIntList{{kIntCountNames, 0}, {kIntItemNames, 1}, 4};
ListApi kSkillList{{kSkillCountNames, 0}, {kSkillItemNames, 1}};

void* g_cs_update_skin = nullptr;  // Protocal.Cs.CSUpdateSkin 类指针（PC sb.hero_request）

// ---------------------------------------------------------------- 运行时元数据（泛型实例方法）
void* ClassOf(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }

void* FindMi(void* klass, const char* name, int argc) {
  if (klass == nullptr || name == nullptr || T().class_get_method_from_name == nullptr) return nullptr;
  return T().class_get_method_from_name(klass, name, argc);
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

// PC Pairs()/Collect() 的等价物：Dictionary 只走托管枚举器，不读内部布局。
// KVP 的 get_Key/get_Value 需要 self=装箱对象 unbox 后的数据指针（PC Call() 同样 unbox）。
template <class F>
bool EachDict(void* dict, F&& callback) {
  if (dict == nullptr) return true;
  void* mi_begin = FindMi(ClassOf(dict), "GetEnumerator", 0);
  void* boxed_enumerator = nullptr;
  if (!RuntimeInvoke(mi_begin, dict, nullptr, &boxed_enumerator) || boxed_enumerator == nullptr) {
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
    if (++guard > 4096) { ok = false; break; }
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

bool PairKeyI32(void* pair_box, int32_t* out) {
  if (pair_box == nullptr) return false;
  void* data = UnboxOf(pair_box);
  return data != nullptr && InvokeI32(FindMi(ClassOf(pair_box), "get_Key", 0), data, nullptr, out);
}
void* PairValueObj(void* pair_box) {
  if (pair_box == nullptr) return nullptr;
  void* data = UnboxOf(pair_box);
  if (data == nullptr) return nullptr;
  void* value = nullptr;
  RuntimeInvoke(FindMi(ClassOf(pair_box), "get_Value", 0), data, nullptr, &value);
  return value;
}

bool DictContainsI32(void* dict, int32_t key) {
  if (dict == nullptr) return false;
  void* args[]{&key};
  bool found = false;
  return InvokeBool(FindMi(ClassOf(dict), "ContainsKey", 1), dict, args, &found) && found;
}
bool DictGetI32(void* dict, int32_t key, int32_t* out) {
  if (dict == nullptr || out == nullptr) return false;
  void* args[]{&key};
  return InvokeI32(FindMi(ClassOf(dict), "get_Item", 1), dict, args, out);
}
void* DictGetObj(void* dict, int32_t key) {
  if (dict == nullptr) return nullptr;
  void* args[]{&key};
  void* value = nullptr;
  RuntimeInvoke(FindMi(ClassOf(dict), "get_Item", 1), dict, args, &value);
  return value;
}

// ---------------------------------------------------------------- 状态
std::atomic<int> g_bind_gen{-1};
bool g_bound = false;
std::mutex g_mu;  // g_missing / g_error / g_changes / g_chosen_*
std::string g_missing;
std::string g_error;

// PC skin_changes（per-object journal）+ chosen_hero_skins/chosen_hero_configs（2309-2318）。
constexpr int32_t kOwnerHeroData = 0;
constexpr int32_t kOwnerCreation = 1;
struct Change {
  int32_t owner;  // kOwnerHeroData / kOwnerCreation
  uint64_t guid;
  int32_t config;
  int32_t original;
  int32_t applied;
};
std::vector<Change> g_changes;
std::unordered_map<uint64_t, uint32_t> g_chosen_guid;    // guid -> skin
std::unordered_map<uint32_t, uint32_t> g_chosen_config;  // config -> skin

kibo::hook::MethodHook g_hook_send;
kibo::hook::MethodHook g_hook_has_hero;
kibo::hook::MethodHook g_skill_hooks[8];
void* g_original_send = nullptr;
void* g_original_has_hero = nullptr;
void* g_original_skill[8] = {};
// SendMsg 单 hook 分发：unlock_pet 等模块注册的「非 hero 包」处理器（PC 只有一个 SendMsg hook）
constexpr int kMaxPacketHandlers = 4;
PacketHandler g_packet_handlers[kMaxPacketHandlers] = {};

bool DispatchPacketHandlers(void* packet) {
  for (int i = 0; i < kMaxPacketHandlers; ++i) {
    PacketHandler handler = g_packet_handlers[i];
    if (handler != nullptr && handler(packet)) return true;
  }
  return false;
}

std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_send_hits{0};
std::atomic<uint64_t> g_has_hits{0};
std::atomic<uint64_t> g_skill_hits{0};

// detour 签名（PC world.cpp:539-547 的 typedef 逐条照抄）
using SendFn = void (*)(void* packet, int32_t channel, const void* method);
using HasHeroFn = bool (*)(void* store, int32_t id, const void* method);
using UsingFn = int32_t (*)(void* store, uint64_t guid, int32_t config, const void* method);
using SyncHeroFn = void* (*)(void* store, void* proto, const void* method);
using SkillTwoFn = void* (*)(void* property, int32_t id, bool base_skill, const void* method);
using PriorityFn = int32_t (*)(void* property, int32_t id, const void* method);
using SlotFn = int32_t (*)(void* property, int32_t id, bool base_skill, const void* method);
using NoSlotFn = void* (*)(void* property, int32_t id, const void* method);
using MappingFn = void (*)(void* property, int32_t from, int32_t to, const void* method);
using SkinnedFn = bool (*)(int32_t hero, int32_t skill, int32_t* original, const void* method);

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

// PC world.cpp:694 IsLocalHero
bool IsLocalHero(uint64_t guid, uint32_t owner, uint32_t local_owner) {
  if (local_owner == 0 || (owner != 0 && owner != local_owner)) return false;
  const uint32_t guid_owner = static_cast<uint32_t>(guid);
  return guid == 0 || guid_owner == 0 || guid_owner == local_owner || (guid >> 56) == 5;
}

// ---------------------------------------------------------------- 存档（PC SaveSelections/LoadSelections 2309-2360 的文件版）
std::string StorePath() {
  const char* loaded = kibo::names::LoadedPath();
  if (loaded == nullptr || *loaded == 0) return std::string();
  std::string p(loaded);
  const size_t cut = p.find_last_of('/');
  if (cut == std::string::npos) return std::string();
  return p.substr(0, cut + 1) + "hero_skins.json";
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

// 写 hero_skins.json：{schemaVersion:2, heroes:{guid:skin}, heroConfigs:{config:skin}}
bool SaveSelections() {
  std::unordered_map<uint64_t, uint32_t> guids;
  std::unordered_map<uint32_t, uint32_t> configs;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    guids = g_chosen_guid;
    configs = g_chosen_config;
  }
  const std::string path = StorePath();
  if (path.empty()) return false;  // RVA 表目录未就绪：不写，保留内存态
  std::string text = "{\"schemaVersion\":2,\"heroes\":{";
  bool first = true;
  for (const auto& entry : guids) {
    if (!first) text += ",";
    first = false;
    text += "\"" + std::to_string(entry.first) + "\":" + std::to_string(entry.second);
  }
  text += "},\"heroConfigs\":{";
  first = true;
  for (const auto& entry : configs) {
    if (!first) text += ",";
    first = false;
    text += "\"" + std::to_string(entry.first) + "\":" + std::to_string(entry.second);
  }
  text += "}}\n";
  return WriteWholeFile(path, text);
}

// 读存档：只填内存 map，不调游戏（PC LoadSelections 的读侧）。没有存档视为空。
bool LoadSelections() {
  const std::string path = StorePath();
  if (path.empty()) return true;
  std::string text;
  if (!ReadWholeFile(path, &text) || text.empty()) return true;
  kibo::json::Value doc;
  std::string err;
  if (!kibo::json::Parse(text, &doc, &err) || !doc.isObject()) {
    SetError("hero_skins.json 不是合法 JSON（已忽略）");
    return false;
  }
  std::unordered_map<uint64_t, uint32_t> guids;
  std::unordered_map<uint32_t, uint32_t> configs;
  if (const kibo::json::Value* heroes = doc.Get("heroes")) {
    if (heroes->isObject()) {
      for (const auto& entry : heroes->obj) {
        const double value = entry.second.isNumber() ? entry.second.num : 0;
        const uint64_t guid = std::strtoull(entry.first.c_str(), nullptr, 10);
        if (guid != 0 && value > 0 && value <= 4294967295.0) {
          guids[guid] = static_cast<uint32_t>(value);
        }
      }
    }
  }
  if (const kibo::json::Value* configs_doc = doc.Get("heroConfigs")) {
    if (configs_doc->isObject()) {
      for (const auto& entry : configs_doc->obj) {
        const double value = entry.second.isNumber() ? entry.second.num : 0;
        const long long config = std::strtoll(entry.first.c_str(), nullptr, 10);
        if (config > 0 && config <= 2147483647LL && value > 0 && value <= 4294967295.0) {
          configs[static_cast<uint32_t>(config)] = static_cast<uint32_t>(value);
        }
      }
    }
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_chosen_guid = guids;
  g_chosen_config = configs;
  return true;
}

int32_t ChosenSkinForConfig(int32_t config) {
  std::lock_guard<std::mutex> lk(g_mu);
  const auto it = g_chosen_config.find(static_cast<uint32_t>(config));
  return it != g_chosen_config.end() ? static_cast<int32_t>(it->second) : 0;
}

void RecordChosen(uint64_t guid, int32_t config, uint32_t skin) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (guid != 0) g_chosen_guid[guid] = skin;
  if (config > 0) g_chosen_config[static_cast<uint32_t>(config)] = skin;
}

void EraseChosen(uint64_t guid, int32_t config) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (guid != 0) g_chosen_guid.erase(guid);
  if (config > 0) g_chosen_config.erase(static_cast<uint32_t>(config));
}

void ClearChosen() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_chosen_guid.clear();
  g_chosen_config.clear();
}

// ---------------------------------------------------------------- 玩家/Hero 上下文
struct HeroCtx {
  void* manager = nullptr;
  void* player = nullptr;
  void* adapter = nullptr;
  void* store = nullptr;
  uint32_t local_owner = 0;
};

bool PrepareHeroCtx(HeroCtx* ctx, bool set_error = true) {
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
  void* store = ReadObjF(player, f_player_hero_data);
  if (store == nullptr) {
    if (set_error) SetError("MyPlayerData.heroData（HeroStore）未就绪");
    return false;
  }
  void* adapter = Call<void*>(fn_adapter.fn, manager);
  if (adapter == nullptr) {
    if (set_error) SetError("PlayerUnitAdapter 未就绪");
    return false;
  }
  ctx->manager = manager;
  ctx->player = player;
  ctx->adapter = adapter;
  ctx->store = store;
  ctx->local_owner = Call<uint32_t>(fn_player_id.fn, manager);
  return true;
}

void DispatchRefresh() {
  if (fn_hero_mgr.fn == nullptr || fn_dispatch_refresh.fn == nullptr) return;
  void* manager = CallStatic<void*>(fn_hero_mgr.fn);
  if (manager != nullptr) Call<void>(fn_dispatch_refresh.fn, manager);
}

// PC world.cpp:689 ValidateHeroSkin
bool SkinBelongsToHero(int32_t config, uint32_t skin) {
  void* list = CallStatic<void*>(fn_clothing_ids.fn, config);
  if (list == nullptr) return false;
  const int count = kIntList.Size(list);
  if (count <= 0 || count > 4096) return false;
  for (int i = 0; i < count; ++i) {
    if (kIntList.AtI32(list, i) == static_cast<int32_t>(skin)) return true;
  }
  return false;
}

// ---------------------------------------------------------------- journal
void Journal(int32_t owner, uint64_t guid, int32_t config, int32_t original, int32_t applied) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto& change : g_changes) {
    if (change.owner != owner || change.guid != guid) continue;
    change.applied = applied;  // 保留最早的 original
    return;
  }
  g_changes.push_back(Change{owner, guid, config, original, applied});
}

bool MatchesCreation(void* record, uint64_t guid, int32_t config) {
  const uint64_t record_guid = ReadU64F(record, f_creation_hero_guid);
  if (record_guid != 0 && record_guid == guid) return true;
  const int32_t record_config = ReadI32F(record, f_creation_hero_config);
  return record_config != 0 && record_config == config;
}

// PC CreateRecords 668-687：formationHeroes 与 adapter.m_FormationCreateDataDic 两份
// 队伍/预创建副本都要写 clothingId。返回写入个数；false = 枚举失败（不影响已写部分）。
int ApplyCreationRecords(HeroCtx& ctx, uint64_t guid, int32_t config, int32_t skin, bool* ok) {
  int changed = 0;
  bool good = true;
  auto apply = [&](void* record) {
    if (record == nullptr || !MatchesCreation(record, guid, config)) return true;
    const int32_t before = ReadI32F(record, f_creation_clothing);
    if (before != skin) {
      WriteI32F(record, f_creation_clothing, skin);
      Journal(kOwnerCreation, guid, config, before, skin);
      ++changed;
    }
    return true;
  };
  void* formations = ReadObjF(ctx.player, f_player_formations);  // Dictionary<int,FormationHero>
  if (formations != nullptr) {
    if (!EachDict(formations, [&](void* pair) {
          void* formation = PairValueObj(pair);
          if (formation == nullptr) return true;
          return apply(ReadObjF(formation, f_formation_creation));
        })) {
      good = false;
    }
  }
  void* creations = ReadObjF(ctx.adapter, f_adapter_creations);  // Dictionary<int,HeroCreateData>
  if (creations != nullptr) {
    if (!EachDict(creations, [&](void* pair) { return apply(PairValueObj(pair)); })) {
      good = false;
    }
  }
  if (ok != nullptr) *ok = good;
  return changed;
}

// 还原 creation 写入（只还原"当前值 == 我们写入值"的记录，PC 同款保守策略）
bool RestoreCreationChanges() {
  std::vector<Change> targets;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& change : g_changes) {
      if (change.owner == kOwnerCreation) targets.push_back(change);
    }
  }
  if (targets.empty()) return true;
  HeroCtx ctx;
  if (!PrepareHeroCtx(&ctx, false)) return false;
  int restored = 0;
  auto restore = [&](void* record) {
    if (record == nullptr) return true;
    for (const auto& change : targets) {
      if (!MatchesCreation(record, change.guid, change.config)) continue;
      if (ReadI32F(record, f_creation_clothing) != change.applied) continue;
      WriteI32F(record, f_creation_clothing, change.original);
      ++restored;
      break;
    }
    return true;
  };
  void* formations = ReadObjF(ctx.player, f_player_formations);
  if (formations != nullptr) {
    EachDict(formations, [&](void* pair) {
      void* formation = PairValueObj(pair);
      return formation == nullptr ? true : restore(ReadObjF(formation, f_formation_creation));
    });
  }
  void* creations = ReadObjF(ctx.adapter, f_adapter_creations);
  if (creations != nullptr) EachDict(creations, [&](void* pair) { return restore(PairValueObj(pair)); });
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto it = g_changes.begin(); it != g_changes.end();) {
      if (it->owner == kOwnerCreation) it = g_changes.erase(it);
      else ++it;
    }
  }
  return restored >= 0;
}

// ---------------------------------------------------------------- 应用/还原英雄皮肤
// PC ApplyHero/ApplyHeroRecords 700-760：HeroData.clothingId + creation 副本 + chosen 记录。
bool ApplyHeroSkin(uint64_t guid, uint32_t skin) {
  if (guid == 0 || skin == 0) return false;
  HeroCtx ctx;
  if (!PrepareHeroCtx(&ctx)) return false;
  void* hero = Call<void*>(fn_get_hero.fn, ctx.store, guid);
  if (hero == nullptr) {
    SetError("找不到该英雄的 HeroData（GetHero 返回空）");
    return false;
  }
  const uint64_t hero_guid = ReadU64F(hero, f_hero_guid);
  const uint32_t owner = static_cast<uint32_t>(ReadI32F(hero, f_hero_owner));
  if (!IsLocalHero(hero_guid, owner, ctx.local_owner)) {
    SetError("目标英雄记录不属于本地玩家（PC IsLocalHero 拒绝）");
    return false;
  }
  const int32_t config = ReadI32F(hero, f_hero_config);
  if (config <= 0) {
    SetError("HeroData.configId 无效");
    return false;
  }
  if (!SkinBelongsToHero(config, skin)) {
    SetError("皮肤不在该英雄的衣装表里（TDHeroClothingTable 校验失败）");
    return false;
  }
  const int32_t original = ReadI32F(hero, f_hero_clothing);
  const int32_t applied = static_cast<int32_t>(skin);
  if (original != applied) {
    WriteI32F(hero, f_hero_clothing, applied);
    Journal(kOwnerHeroData, guid, config, original, applied);
  }
  bool creation_ok = true;
  const int creation_changed = ApplyCreationRecords(ctx, guid, config, applied, &creation_ok);
  RecordChosen(guid, config, skin);
  ClearError();
  DispatchRefresh();
  SaveSelections();
  LogAction("unlock.heroSkins.apply",
            "[Kibo/skin] 换装 guid=%llu config=%d %d->%d（creation 改 %d 条%s）",
            static_cast<unsigned long long>(guid), config, original, applied, creation_changed,
            creation_ok ? "" : "，枚举未完成");
  return true;
}

// PC ResetHero 766-800（skin==0 卸下）：按 journal 还原 HeroData + creation。
bool ResetHeroSkin(uint64_t guid) {
  HeroCtx ctx;
  if (!PrepareHeroCtx(&ctx)) return false;
  Change hero_change{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& candidate : g_changes) {
      if (candidate.owner != kOwnerHeroData || candidate.guid != guid) continue;
      hero_change = candidate;
      found = true;
      break;
    }
  }
  void* hero = Call<void*>(fn_get_hero.fn, ctx.store, guid);
  bool changed = false;
  if (found && hero != nullptr && ReadI32F(hero, f_hero_clothing) == hero_change.applied) {
    WriteI32F(hero, f_hero_clothing, hero_change.original);
    changed = true;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto it = g_changes.begin(); it != g_changes.end();) {
      if (it->owner == kOwnerHeroData && it->guid == guid) it = g_changes.erase(it);
      else ++it;
    }
  }
  RestoreCreationChanges();  // 同 guid 的 creation 记录按 journal 还原
  EraseChosen(guid, found ? hero_change.config : 0);
  if (changed) DispatchRefresh();
  SaveSelections();
  if (changed) {
    ClearError();
    LogAction("unlock.heroSkins.reset",
              "[Kibo/skin] 卸下还原 guid=%llu -> %d",
              static_cast<unsigned long long>(guid), hero_change.original);
  }
  return true;
}

// PC SelectedClothing（UsingClothing/SyncHero hook 用）：chosen_hero_configs[config]。
int32_t SelectedClothing(void* hero) {
  if (hero == nullptr || !OnGameThread()) return 0;
  HeroCtx ctx;
  if (!PrepareHeroCtx(&ctx, false)) return 0;
  if (!IsLocalHero(ReadU64F(hero, f_hero_guid), static_cast<uint32_t>(ReadI32F(hero, f_hero_owner)),
                   ctx.local_owner)) {
    return 0;
  }
  return ChosenSkinForConfig(ReadI32F(hero, f_hero_config));
}

// ---------------------------------------------------------------- 技能皮肤查找（PC 1055-1124）
int32_t MappedSkill(void* property, const Fld& field, int32_t id) {
  void* map = ReadObjF(property, field);
  if (map == nullptr || id <= 0) return 0;
  if (!DictContainsI32(map, id)) return 0;
  int32_t value = 0;
  if (!DictGetI32(map, id, &value)) return 0;
  return value;
}

void* SkillInList(void* list, int32_t id) {
  if (list == nullptr || id <= 0) return nullptr;
  const int count = kSkillList.Size(list);
  if (count <= 0 || count > 256) return nullptr;
  for (int i = 0; i < count; ++i) {
    void* skill = kSkillList.At(list, i);
    if (skill != nullptr && ReadI32F(skill, f_skill_id) == id) return skill;
  }
  return nullptr;
}

// PC SkillFallback 1077-1101：直接 -> skin 反向 -> grade 反向(skin 反向) -> grade 反向 -> skin 正向
void* SkillFallback(void* property, int32_t id) {
  void* list = ReadObjF(property, f_skills);
  if (list == nullptr || id <= 0) return nullptr;
  if (void* skill = SkillInList(list, id)) return skill;
  const int32_t reverse = MappedSkill(property, f_skin_reverse, id);
  if (reverse > 0 && reverse != id) {
    if (void* skill = SkillInList(list, reverse)) return skill;
    const int32_t graded = MappedSkill(property, f_grade_reverse, reverse);
    if (void* skill = SkillInList(list, graded)) return skill;
  }
  const int32_t graded = MappedSkill(property, f_grade_reverse, id);
  if (graded > 0 && graded != id) {
    if (void* skill = SkillInList(list, graded)) return skill;
  }
  const int32_t skinned = MappedSkill(property, f_skin_forward, id);
  if (skinned > 0 && skinned != id) return SkillInList(list, skinned);
  return nullptr;
}

void* NoSlotLookup(void* map, int32_t id) {
  if (map == nullptr || id <= 0) return nullptr;
  if (!DictContainsI32(map, id)) return nullptr;
  return DictGetObj(map, id);
}

// ---------------------------------------------------------------- 收包处理
bool CompletePacket(void* packet, int32_t code) {
  void* callback = Call<void*>(fn_packet_callback.fn, packet);
  if (callback == nullptr) return true;  // 无回调：PC 也视为完成
  Call<void>(fn_callback_invoke.fn, callback, code, static_cast<void*>(nullptr));
  return true;
}

struct ReentryGuard {
  bool& flag;
  explicit ReentryGuard(bool& value) : flag(value) { flag = true; }
  ~ReentryGuard() { flag = false; }
};

bool HandleOutgoing(void* packet) {
  static thread_local bool t_in_handle = false;
  if (t_in_handle) return false;
  ReentryGuard guard(t_in_handle);
  void* proto = ReadObjF(packet, f_proto);
  if (proto == nullptr) return false;
  void* klass = ClassOf(proto);
  if (klass == nullptr || klass != g_cs_update_skin) return false;  // PC: klass == sb.hero_request
  const uint64_t guid = Call<uint64_t>(fn_req_guid.fn, proto);
  const uint32_t skin = Call<uint32_t>(fn_req_skin.fn, proto);
  if (guid == 0) {
    SetError("CSUpdateSkin.heroGuid=0");
    LogOnce("skin.packet.guid0",
            "[Kibo/skin] 拦截到 CSUpdateSkin 但 heroGuid=0，已放行给服务器；"
            "建议：打开英雄界面重新选择皮肤后重试");
    return false;
  }
  const bool applied = (skin == 0) ? ResetHeroSkin(guid) : ApplyHeroSkin(guid, skin);
  // PC：hero_request 分支无论成败都不再转发，用 0/1 通知调用方。
  CompletePacket(packet, applied ? 0 : 1);
  LogAction("skin.packet", "[Kibo/skin] 拦截 CSUpdateSkin guid=%llu skin=%u applied=%d",
            static_cast<unsigned long long>(guid), skin, applied ? 1 : 0);
  return true;
}

// ---------------------------------------------------------------- detour 条件（PC HeroHookActive 1083-1086）
bool Active(const kibo::hook::MethodHook& hook, const void* method, bool managed) {
  if (!g_enabled.load(std::memory_order_acquire)) return false;
  if (!hook.MatchesMethod(method)) return false;
  if (managed && !OnGameThread()) return false;
  return true;
}

// ---------------------------------------------------------------- P5.1 detours
bool HasHeroClothingDetour(void* store, int32_t id, const void* method) {
  bool handled = false;
  kibo::hook::SafeCallback([&] {
    if (id <= 0 || !Active(g_hook_has_hero, method, false)) return;
    handled = true;
    const uint64_t hits = g_has_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hits == 1) {
      LOGI("[Kibo/skin] HasHeroClothing 首次拦截（id=%d，之后一律视为已拥有）", id);
    }
  });
  if (handled) return true;
  const HasHeroFn original = reinterpret_cast<HasHeroFn>(g_original_has_hero);
  return original != nullptr ? original(store, id, method) : false;
}

void SendMsgDetour(void* packet, int32_t channel, const void* method) {
  bool handled = false;
  kibo::hook::SafeCallback([&] {
    if (packet == nullptr) return;
    if (!OnGameThread()) return;
    // 注意：这里不再要求 hero 开关打开 —— SendMsg 是 hero/pet 共用的唯一 hook，
    // 未接管 hero 包时交给注册的其它皮肤模块（unlock_pet）判断。
    if (!g_bound || !g_hook_send.MatchesMethod(method)) return;
    if (g_enabled.load(std::memory_order_acquire)) handled = HandleOutgoing(packet);
    if (!handled) handled = DispatchPacketHandlers(packet);
    if (handled) g_send_hits.fetch_add(1, std::memory_order_relaxed);
  });
  if (handled) return;
  const SendFn original = reinterpret_cast<SendFn>(g_original_send);
  if (original != nullptr) original(packet, channel, method);
}

// ---------------------------------------------------------------- P5.2 技能皮肤 detours
int32_t UsingClothingDetour(void* store, uint64_t guid, int32_t config, const void* method) {
  const UsingFn original = reinterpret_cast<UsingFn>(g_original_skill[0]);
  const int32_t result = original != nullptr ? original(store, guid, config, method) : config;
  int32_t selected = 0;
  kibo::hook::SafeCallback([&] {
    if (store == nullptr || guid == 0 || !Active(g_skill_hooks[0], method, true)) return;
    void* hero = Call<void*>(fn_get_hero.fn, store, guid);
    selected = SelectedClothing(hero);
    if (selected > 0) g_skill_hits.fetch_add(1, std::memory_order_relaxed);
  });
  return selected > 0 ? selected : result;
}

void* SyncHeroDetour(void* store, void* proto, const void* method) {
  const SyncHeroFn original = reinterpret_cast<SyncHeroFn>(g_original_skill[1]);
  void* hero = original != nullptr ? original(store, proto, method) : nullptr;
  kibo::hook::SafeCallback([&] {
    if (hero == nullptr || !Active(g_skill_hooks[1], method, true)) return;
    const int32_t selected = SelectedClothing(hero);
    if (selected > 0) {
      WriteI32F(hero, f_hero_clothing, selected);
      g_skill_hits.fetch_add(1, std::memory_order_relaxed);
    }
  });
  return hero;
}

void* GetSkillDetour(void* property, int32_t id, bool base_skill, const void* method) {
  const SkillTwoFn original = reinterpret_cast<SkillTwoFn>(g_original_skill[2]);
  void* result = original != nullptr ? original(property, id, base_skill, method) : nullptr;
  kibo::hook::SafeCallback([&] {
    if (result != nullptr || property == nullptr || id <= 0) return;
    if (!Active(g_skill_hooks[2], method, true)) return;
    if (!base_skill && original != nullptr) result = original(property, id, true, method);
    if (result != nullptr) return;
    result = SkillFallback(property, id);
    if (result != nullptr) g_skill_hits.fetch_add(1, std::memory_order_relaxed);
  });
  return result;
}

int32_t SkillPriorityDetour(void* property, int32_t id, const void* method) {
  const PriorityFn original = reinterpret_cast<PriorityFn>(g_original_skill[3]);
  const int32_t result = original != nullptr ? original(property, id, method) : 1;
  int32_t priority = result;
  kibo::hook::SafeCallback([&] {
    if (result != 1 || property == nullptr || id <= 0) return;
    if (!Active(g_skill_hooks[3], method, true)) return;
    void* skill = SkillFallback(property, id);
    if (skill == nullptr) return;
    priority = ReadI32F(skill, f_skill_priority);
    g_skill_hits.fetch_add(1, std::memory_order_relaxed);
  });
  return priority;
}

int32_t SkillSlotDetour(void* property, int32_t id, bool base_skill, const void* method) {
  const SlotFn original = reinterpret_cast<SlotFn>(g_original_skill[4]);
  int32_t result = original != nullptr ? original(property, id, base_skill, method) : 0;
  kibo::hook::SafeCallback([&] {
    if (result != 0 || property == nullptr || id <= 0 || original == nullptr) return;
    if (!Active(g_skill_hooks[4], method, true)) return;
    if (!base_skill) result = original(property, id, true, method);
    if (result != 0) return;
    int32_t mapped = MappedSkill(property, f_skin_reverse, id);
    if (mapped > 0 && mapped != id) result = original(property, mapped, true, method);
    if (result == 0) {
      mapped = MappedSkill(property, f_grade_reverse, id);
      if (mapped > 0 && mapped != id) result = original(property, mapped, true, method);
    }
    if (result != 0) g_skill_hits.fetch_add(1, std::memory_order_relaxed);
  });
  return result;
}

void* NoSlotSkillDetour(void* property, int32_t id, const void* method) {
  const NoSlotFn original = reinterpret_cast<NoSlotFn>(g_original_skill[5]);
  void* result = original != nullptr ? original(property, id, method) : nullptr;
  kibo::hook::SafeCallback([&] {
    if (result != nullptr || property == nullptr || id <= 0) return;
    if (!Active(g_skill_hooks[5], method, true)) return;
    void* map = ReadObjF(property, f_no_slot_skills);
    if (map == nullptr) return;
    result = NoSlotLookup(map, id);
    if (result != nullptr) return;
    int32_t mapped = MappedSkill(property, f_skin_reverse, id);
    if (mapped > 0 && mapped != id) result = NoSlotLookup(map, mapped);
    if (result != nullptr) return;
    mapped = MappedSkill(property, f_grade_reverse, id);
    if (mapped > 0 && mapped != id) result = NoSlotLookup(map, mapped);
    if (result != nullptr) g_skill_hits.fetch_add(1, std::memory_order_relaxed);
  });
  return result;
}

void AddSkinMappingDetour(void* property, int32_t from, int32_t to, const void* method) {
  bool suppress = false;
  kibo::hook::SafeCallback([&] { suppress = Active(g_skill_hooks[6], method, false); });
  if (suppress) return;  // PC: original 0x18002BDC0 在本地衣装激活时是 no-op
  const MappingFn original = reinterpret_cast<MappingFn>(g_original_skill[6]);
  if (original != nullptr) original(property, from, to, method);
}

bool IsSkinnedSkillDetour(int32_t hero, int32_t skill, int32_t* original_out, const void* method) {
  bool suppress = false;
  kibo::hook::SafeCallback([&] { suppress = Active(g_skill_hooks[7], method, false); });
  if (suppress) {
    if (original_out != nullptr) *original_out = 0;
    return false;
  }
  const SkinnedFn original = reinterpret_cast<SkinnedFn>(g_original_skill[7]);
  return original != nullptr ? original(hero, skill, original_out, method) : false;
}

// ---------------------------------------------------------------- 绑定解析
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
  need_fn(fn_send);
  need_fn(fn_has_hero);
  need_fn(fn_req_guid);
  need_fn(fn_req_skin);
  need_fn(fn_packet_callback);
  need_fn(fn_callback_invoke);
  need_fn(fn_player_mgr);
  need_fn(fn_player_data);
  need_fn(fn_player_id);
  need_fn(fn_get_hero);
  need_fn(fn_clothing_ids);
  need_fn(fn_adapter);
  need_fld(f_proto);
  need_fld(f_player_hero_data);
  need_fld(f_hero_guid);
  need_fld(f_hero_config);
  need_fld(f_hero_owner);
  need_fld(f_hero_clothing);
  need_fld(f_player_formations);
  need_fld(f_adapter_creations);
  need_fld(f_formation_creation);
  need_fld(f_creation_hero_guid);
  need_fld(f_creation_hero_config);
  need_fld(f_creation_clothing);
  // P5.2：8 个技能 hook + 字段（PC SkillBindingsReady 1206-1212）
  need_fn(fn_using_clothing);
  need_fn(fn_sync_hero);
  need_fn(fn_get_skill);
  need_fn(fn_skill_priority);
  need_fn(fn_skill_slot);
  need_fn(fn_no_slot_skill);
  need_fn(fn_add_mapping);
  need_fn(fn_is_skinned);
  need_fld(f_skills);
  need_fld(f_no_slot_skills);
  need_fld(f_skin_forward);
  need_fld(f_skin_reverse);
  need_fld(f_grade_reverse);
  need_fld(f_skill_id);
  need_fld(f_skill_priority);
  g_cs_update_skin = kibo::api::FindClass("Protocal.Cs.CSUpdateSkin");
  if (g_cs_update_skin == nullptr) AppendName(&missing, "class Protocal.Cs.CSUpdateSkin");
  // 可选：模型刷新
  fn_hero_mgr.Resolve();
  fn_dispatch_refresh.Resolve();

  const bool bound = missing.empty();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = missing;
    if (bound) g_error.clear();
  }
  g_bound = bound;
  if (bound) {
    LOGI("[Kibo/skin] 绑定就绪：%d/%d 个方法+字段命中（12 hook：SendMsg/HasHeroClothing+技能 8 连；"
         "refresh=%d）",
         got, want, (fn_dispatch_refresh.fn != nullptr) ? 1 : 0);
  } else {
    LogOnce("skin.bind.missing",
            "[Kibo/skin] 绑定缺失 %d/%d（一次提示）：%s｜建议：确认游戏版本与 rva 表匹配，"
            "或等程序集加载完成后重新开关一次",
            want - got, want, missing.c_str());
  }
  return bound;
}

bool InstallHooks(std::string* error) {
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  // SendMsg 是 hero/pet 共用的单 hook：统一走 EnsurePacketHook（pet 开启时也会调）。
  if (!EnsurePacketHook(error)) return false;
  if (!g_hook_has_hero.Installed()) {
    std::string hook_error;
    if (!g_hook_has_hero.Install(kibo::hook::DefaultApi(), fn_has_hero.fn,
                                 reinterpret_cast<void*>(&HasHeroClothingDetour),
                                 &g_original_has_hero, hook_error)) {
      SetError("HasHeroClothing hook 安装失败：" + hook_error);
      if (error != nullptr) *error = "HasHeroClothing hook 安装失败：" + hook_error;
      LOGW("[Kibo/skin] HasHeroClothing hook 安装失败：%s",
           hook_error.c_str());
      return false;
    }
    LOGI("[Kibo/skin] hook 已装 HasHeroClothing target=%p trampoline=%p mi=%p",
         fn_has_hero.fn, g_original_has_hero, game::MethodInfoForPointer(fn_has_hero.fn));
  }
  // P5.2：8 连（顺序与 PC InstallSkillHooks 1163-1193 一致）
  struct SkillEntry {
    kibo::hook::MethodHook* hook;
    Fn* fn;
    void* detour;
    const char* label;
  };
  const SkillEntry entries[8] = {
      {&g_skill_hooks[0], &fn_using_clothing, reinterpret_cast<void*>(&UsingClothingDetour),
       "GetUsingClothingId"},
      {&g_skill_hooks[1], &fn_sync_hero, reinterpret_cast<void*>(&SyncHeroDetour),
       "SyncOneHeroBaseInfo"},
      {&g_skill_hooks[2], &fn_get_skill, reinterpret_cast<void*>(&GetSkillDetour), "GetSkill"},
      {&g_skill_hooks[3], &fn_skill_priority, reinterpret_cast<void*>(&SkillPriorityDetour),
       "GetSkillPriority"},
      {&g_skill_hooks[4], &fn_skill_slot, reinterpret_cast<void*>(&SkillSlotDetour),
       "GetSlotBySkillID"},
      {&g_skill_hooks[5], &fn_no_slot_skill, reinterpret_cast<void*>(&NoSlotSkillDetour),
       "GetNoSlotSkill"},
      {&g_skill_hooks[6], &fn_add_mapping, reinterpret_cast<void*>(&AddSkinMappingDetour),
       "AddSkinSkillIdMapping"},
      {&g_skill_hooks[7], &fn_is_skinned, reinterpret_cast<void*>(&IsSkinnedSkillDetour),
       "IsSkinnedSkill"},
  };
  for (int i = 0; i < 8; ++i) {
    if (entries[i].hook->Installed()) continue;
    std::string hook_error;
    if (!entries[i].hook->Install(kibo::hook::DefaultApi(), entries[i].fn->fn,
                                  entries[i].detour, &g_original_skill[i], hook_error)) {
      const std::string what = std::string(entries[i].label) + " hook 安装失败：" + hook_error;
      SetError(what);
      if (error != nullptr) *error = what;
      LOGW("[Kibo/skin] %s", what.c_str());
      return false;
    }
    LOGI("[Kibo/skin] 技能皮肤 hook 已装 %s target=%p trampoline=%p mi=%p", entries[i].label,
         entries[i].fn->fn, g_original_skill[i], game::MethodInfoForPointer(entries[i].fn->fn));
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
  if (gen == g_bind_gen.load()) return g_bound;  // 本代已尝试过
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
    std::snprintf(buf, sizeof(buf), "unlockHeroSkins 绑定不完整（%s）", g_missing.c_str());
    return buf;
  }
  if (!g_error.empty()) {
    std::snprintf(buf, sizeof(buf), "unlockHeroSkins：%s", g_error.c_str());
    return buf;
  }
  if (!kibo::api::Ready()) return "il2cpp API 未就绪";
  if (!g_bound) return "绑定尚未解析（等游戏线程下一次 Tick）";
  if (g_enabled.load(std::memory_order_acquire)) {
    return "本地皮肤已开启（只改本机内存；选择已存档，重登后自动重新应用）";
  }
  return "";
}

bool RestoreAllChanges();  // 定义在本文件下方（SetEnabled/RestoreNow 先用到）

bool SetEnabled(bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!OnGameThread()) {
    if (error != nullptr) *error = "本地皮肤必须在游戏线程执行（等下一帧）";
    return false;
  }
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (on) {
    if (g_enabled.load(std::memory_order_acquire)) return true;
    if (!InstallHooks(error)) return false;
    g_enabled.store(true, std::memory_order_release);
    // PC ApplySavedHeroes（2640-2650）：按存档重新应用已选皮肤
    if (LoadSelections()) {
      std::unordered_map<uint64_t, uint32_t> saved;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = g_chosen_guid;
      }
      int applied = 0;
      for (const auto& entry : saved) {
        if (ApplyHeroSkin(entry.first, entry.second)) ++applied;
      }
      if (!saved.empty()) {
        LogAction("unlock.heroSkins.restore",
                  "[Kibo/skin] 从存档重新应用 %d/%zu 个英雄皮肤", applied,
                  saved.size());
      }
    }
    LogAction("unlock.heroSkins", "[Kibo/skin] 开启（12 个 hook 就绪）");
    return true;
  }
  // PC Set(): hero_enabled=false; RestoreChanges(false)
  g_enabled.store(false, std::memory_order_release);
  const bool restored = RestoreAllChanges();
  if (!restored) {
    if (error != nullptr) *error = "已关闭本地皮肤，但本地数据还原失败（journal 保留，稍后可再试）";
    LOGW("[Kibo/skin] 关闭时还原失败（journal 保留）");
    return false;
  }
  LogAction("unlock.heroSkins", "[Kibo/skin] 关闭（已还原本地数据）");
  return true;
}

bool RestoreAllChanges() {
  // 先还原 creation 记录（它会从 journal 里删掉 creation 条目，需要 journal 还在），
  // 再处理 HeroData 记录。
  RestoreCreationChanges();
  std::vector<Change> hero_changes;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& change : g_changes) {
      if (change.owner == kOwnerHeroData) hero_changes.push_back(change);
    }
    g_changes.clear();
  }
  if (!hero_changes.empty()) {
    HeroCtx ctx;
    if (!PrepareHeroCtx(&ctx, false)) {
      std::lock_guard<std::mutex> lk(g_mu);
      for (const auto& change : hero_changes) g_changes.push_back(change);
      return false;
    }
    bool changed = false;
    for (auto it = hero_changes.rbegin(); it != hero_changes.rend(); ++it) {
      void* hero = Call<void*>(fn_get_hero.fn, ctx.store, it->guid);
      if (hero == nullptr) continue;
      if (ReadI32F(hero, f_hero_clothing) != it->applied) continue;  // 不覆盖用户之后的改动
      WriteI32F(hero, f_hero_clothing, it->original);
      changed = true;
    }
    if (changed) DispatchRefresh();
  }
  return true;
}

bool RestoreNow(std::string* error) {
  if (error != nullptr) error->clear();
  if (!OnGameThread()) {
    if (error != nullptr) *error = "还原本地皮肤必须在游戏线程执行（等下一帧）";
    return false;
  }
  if (!g_bound) {
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_changes.clear();
    }
    ClearChosen();
    SaveSelections();
    return true;
  }
  if (!RestoreAllChanges()) {
    if (error != nullptr) *error = "本地数据还原失败（journal 保留）";
    return false;
  }
  ClearChosen();
  SaveSelections();
  return true;
}

void Tick(uint64_t now_ms) {
  EnsureBindings();
  // 每 30 秒一条状态/命中汇总（不刷屏）：开启中或有过命中才打，便于 grep 判断 hook 是否生效。
  static uint64_t next_status = 0;
  if (!g_bound || now_ms < next_status) return;
  next_status = now_ms + 30000;
  const uint64_t send_hits = g_send_hits.load(std::memory_order_relaxed);
  const uint64_t has_hits = g_has_hits.load(std::memory_order_relaxed);
  const uint64_t skill_hits = g_skill_hits.load(std::memory_order_relaxed);
  const bool enabled = g_enabled.load(std::memory_order_acquire);
  if (!enabled && send_hits == 0 && has_hits == 0 && skill_hits == 0) return;
  int installed = 0;
  if (g_hook_send.Installed()) ++installed;
  if (g_hook_has_hero.Installed()) ++installed;
  for (int i = 0; i < 8; ++i) {
    if (g_skill_hooks[i].Installed()) ++installed;
  }
  size_t journal = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    journal = g_changes.size();
  }
  LOGI("[Kibo/skin] 状态 enabled=%d hooks=%d/12 sendHit=%llu hasHeroHit=%llu skillHit=%llu journal=%zu",
       enabled ? 1 : 0, installed, static_cast<unsigned long long>(send_hits),
       static_cast<unsigned long long>(has_hits), static_cast<unsigned long long>(skill_hits),
       journal);
}

uint64_t SendHits() { return g_send_hits.load(std::memory_order_relaxed); }
uint64_t HasHeroHits() { return g_has_hits.load(std::memory_order_relaxed); }
uint64_t SkillHits() { return g_skill_hits.load(std::memory_order_relaxed); }

bool RegisterPacketHandler(PacketHandler handler) {
  if (handler == nullptr) return false;
  for (int i = 0; i < kMaxPacketHandlers; ++i) {
    if (g_packet_handlers[i] == handler) return true;
    if (g_packet_handlers[i] == nullptr) {
      g_packet_handlers[i] = handler;
      LOGI("[Kibo/skin] 已注册包处理器 #%d（其它皮肤模块接管 SendMsg 分支）", i);
      return true;
    }
  }
  LOGW("[Kibo/skin] 包处理器注册失败：已满 %d 个（建议：检查模块重复注册）", kMaxPacketHandlers);
  return false;
}

bool PacketHookReady() { return g_hook_send.Installed(); }

// SendMsg hook 的独立安装入口：hero 与 pet 谁先开启都能装上。
bool EnsurePacketHook(std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (g_hook_send.Installed()) return true;
  std::string hook_error;
  if (!g_hook_send.Install(kibo::hook::DefaultApi(), fn_send.fn,
                           reinterpret_cast<void*>(&SendMsgDetour), &g_original_send,
                           hook_error)) {
    SetError("SendMsg hook 安装失败：" + hook_error);
    if (error != nullptr) *error = "SendMsg hook 安装失败：" + hook_error;
    LOGW("[Kibo/skin] SendMsg hook 安装失败：%s｜建议：重启游戏或确认游戏版本与 rva 表匹配",
         hook_error.c_str());
    return false;
  }
  LOGI("[Kibo/skin] hook 已装 SendMsg target=%p trampoline=%p mi=%p（hero/pet 共用）",
       fn_send.fn, g_original_send, game::MethodInfoForPointer(fn_send.fn));
  return true;
}

}  // namespace unlock_skin
}  // namespace world
}  // namespace kibo
