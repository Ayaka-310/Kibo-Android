// 自动拾取（Pickup）：扫描附近掉落物（Items）、世界交互（宝箱/书籍 Interactions）、
// 并把 breakable/oculus 交给 Kibo 的 Lua 模块 __kibo_pick（与 PC 完全一致的分工）。
// 移植自 Kibo src/features/world_pickup.cpp：
//   Items() / Interactions() / Category() / LuaTick() / StopLua() / Set() / Tick()
//
// 名字依据（dump.cs @ com.manjuu.promilia，逐条用 tools/rvadb 核对参数个数/类型/静态性）：
//   AzurWorld::get_Instance(0) 静态 / get_CurWorldId(0) 实例 / get_service(0) 静态
//   SceneService::get_inScene(0) 实例 / SceneService::map @0x18
//   GameFlow::get_inLoading(0) 静态 / InputManager::IsForbid(0) 静态
//   AzurWorld::get_StoryMgr(0) 静态 -> StoryManager::get_IsPlaying(0)
//   EntityManager::GetAllItems(0) 静态 -> List<EntityHandle>
//   EntityHandle::IsValid(0) / get_entity(0)；Entity::data @0x18
//   BaseData::GetPosition(0) / <entityId> @0x130 / <configId> @0x148
//   ItemData::<registeredID> @0x4D0；WorldEntityData::<worldMapId> @0x3CC / <worldType> @0x3E0
//   ItemHelper::GetItemConfig(EItemType,int) 静态 -> GenericItemInfo(32B)
//   MapService::TryInteractObject(int,int,bool,WorldObjInteractType,bool,OnNetMsgCallback,int,int,
//                                 ExtWorldContext,uint,uint) 实例（11 参，逐项照 PC 传参）
//   AzurWorld::get_InteractMgr(0) 静态 -> WorldInteractManager::GetAllWorldInteracts(ref List)（1 参）
//     ↑ PC 遍历 m_AllWorldInteracts 的 Dictionary 枚举器；本 so 用 game 自带的
//       GetAllWorldInteracts(ref List)（传 nullptr 让游戏分配，等价 Lua 侧 item:GetAllWorldInteracts(nil)）
//   WorldInteractObject::m_IsEnabled @0x60 / m_Action @0x18 / GetSID(0) / get_CanTrigger(0) /
//     GetInteractType(0) / GetWorldPosition(0) / TriggerInteractEvt(InteractReason)
//   WorldInteractActionBase::get_Host(0) / TriggerInteractEvt(InteractReason)
//   WorldInteractHost::GetWorldEntity(0)；WorldEntity::worldData @0x208
//   FoundVoiceOnceAction::m_Played @0x4C
//   MapService::IsObjectComplete(1) / IsObjectActive(1)
//   AzurWorld::get_DungeonMgr(0) 静态 -> IsInDungeonTask/IsInDungeonTaskInstance/GetCurrentDungeonTaskId
//   AzurWorld::get_HomeMgr(0) 静态 -> HomeManager::get_isInHome(0)
//
// 枚举常量来自 dump.cs（Android/Windows 同版本一致）：EItemType CommonItem=3/Pet=5/Currency=10/
// HomeBuilding=13/PetEgg=14/Accessory=15/TaskItem=20/CollectionTool=24；InteractType pickUpBook=30/
// FoundVoiceOnce=78；InteractReason BtnClick=1；WorldObjInteractType InteractNormal=0；
// 宝箱类型来自 Kibo il2cpp.compatibility.profile.json 的 integers 段（版本相关，换版本要重跑 profile）。
//
// 未移植（明细见交付说明）：NetErrCodeIgnoreSet 错误码过滤、__kibo_pick.activeIds 同步查询、
// 家园 ranch 拾取（PC world.cpp PickupRanch，需要家园对象枚举）。
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "features/world/common.hpp"
#include "kibo/lua.hpp"

namespace kibo {
namespace world {

// 家园牧场拾取（world/home.cpp；PC world.cpp PickupRanch）。pickup.home 子类开关路由到它，
// 与家园自动化的牧场调度共用 per-ranch 冷却。声明放在这里避免改 common.hpp。
bool HomePickupRanchAvailable();
const char* HomePickupRanchReason();
bool HomePickupRanch(unsigned limit, unsigned* sent, std::string* error);

namespace {

const char* const kInstanceNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_Instance", nullptr};
const char* const kCurWorldNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_CurWorldId", nullptr};
const char* const kServiceNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_service", nullptr};
const char* const kInSceneNames[] = {
    "Azur.Gameplay.World.Service.SceneService::get_inScene", nullptr};
const char* const kLoadingNames[] = {"Azur.Gameplay.Flows.GameFlow::get_inLoading", nullptr};
const char* const kForbidNames[] = {"Lens.Framework.Managers.InputManager::IsForbid", nullptr};
const char* const kStoryMgrNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_StoryMgr", nullptr};
const char* const kStoryPlayingNames[] = {
    "Lens.Gameplay.Story.StoryManager::get_IsPlaying", nullptr};
const char* const kAllItemsNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllItems", nullptr};
const char* const kHandleValidNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid", nullptr};
const char* const kHandleEntityNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", nullptr};
const char* const kGetPositionNames[] = {
    "Lens.Gameplay.Modules.BigWorld.BaseData::GetPosition", nullptr};
const char* const kItemConfigNames[] = {"Azur.Gameplay.Modules.ItemHelper::GetItemConfig", nullptr};
const char* const kInteractNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::TryInteractObject", nullptr};
const char* const kInteractMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_InteractMgr", nullptr};
const char* const kAllInteractsNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractManager::GetAllWorldInteracts", nullptr};
const char* const kInteractSidNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractObject::GetSID", nullptr};
const char* const kInteractCanTriggerNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractObject::get_CanTrigger", nullptr};
const char* const kInteractTypeNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractObject::GetInteractType", nullptr};
const char* const kInteractPosNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractObject::GetWorldPosition", nullptr};
const char* const kInteractTriggerNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractObject::TriggerInteractEvt", nullptr};
const char* const kActionHostNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase::get_Host", nullptr};
const char* const kActionTriggerNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase::TriggerInteractEvt", nullptr};
const char* const kHostEntityNames[] = {
    "Azur.Gameplay.World.WorldInteract.WorldInteractHost::GetWorldEntity", nullptr};
const char* const kObjectCompleteNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::IsObjectComplete", nullptr};
const char* const kObjectActiveNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::IsObjectActive", nullptr};
const char* const kDungeonMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_DungeonMgr", nullptr};
const char* const kDungeonTaskNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::IsInDungeonTask", nullptr};
const char* const kDungeonInstanceNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::IsInDungeonTaskInstance", nullptr};
const char* const kDungeonIdNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::GetCurrentDungeonTaskId", nullptr};
const char* const kHomeMgrNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_HomeMgr", nullptr};
const char* const kInHomeNames[] = {"Lens.Gameplay.Home.HomeManager::get_isInHome", nullptr};

// List<Lens.Gameplay.Modules.BigWorld.EntityHandle>（不同 RVA 表拼写都试一遍）。
const char* const kListCountNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kListItemNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
// List<WorldInteractObject>
const char* const kInteractCountNames[] = {
    "System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>::get_Count",
    "System.Collections.Generic.List`1<Azur.Gameplay.World.WorldInteract.WorldInteractObject>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kInteractItemNames[] = {
    "System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>::get_Item",
    "System.Collections.Generic.List`1<Azur.Gameplay.World.WorldInteract.WorldInteractObject>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};

MethodSlot kInstance{kInstanceNames, 0};
MethodSlot kCurWorld{kCurWorldNames, 0};
MethodSlot kService{kServiceNames, 0};
MethodSlot kInScene{kInSceneNames, 0};
MethodSlot kLoading{kLoadingNames, 0};
MethodSlot kForbid{kForbidNames, 0};
MethodSlot kStoryMgr{kStoryMgrNames, 0};
MethodSlot kStoryPlaying{kStoryPlayingNames, 0};
MethodSlot kAllItems{kAllItemsNames, 0};
MethodSlot kHandleValid{kHandleValidNames, 0};
MethodSlot kHandleEntity{kHandleEntityNames, 0};
MethodSlot kGetPosition{kGetPositionNames, 0};
MethodSlot kItemConfig{kItemConfigNames, 2};
MethodSlot kInteract{kInteractNames, 11};
MethodSlot kInteractMgr{kInteractMgrNames, 0};
MethodSlot kAllInteracts{kAllInteractsNames, 1};
MethodSlot kInteractSid{kInteractSidNames, 0};
MethodSlot kInteractCanTrigger{kInteractCanTriggerNames, 0};
MethodSlot kInteractType{kInteractTypeNames, 0};
MethodSlot kInteractPos{kInteractPosNames, 0};
MethodSlot kInteractTrigger{kInteractTriggerNames, 1};
MethodSlot kActionHost{kActionHostNames, 0};
MethodSlot kActionTrigger{kActionTriggerNames, 1};
MethodSlot kHostEntity{kHostEntityNames, 0};
MethodSlot kObjectComplete{kObjectCompleteNames, 1};
MethodSlot kObjectActive{kObjectActiveNames, 1};
MethodSlot kDungeonMgr{kDungeonMgrNames, 0};
MethodSlot kDungeonTask{kDungeonTaskNames, 0};
MethodSlot kDungeonInstance{kDungeonInstanceNames, 0};
MethodSlot kDungeonId{kDungeonIdNames, 0};
MethodSlot kHomeMgr{kHomeMgrNames, 0};
MethodSlot kInHome{kInHomeNames, 0};
ListApi kItemList{{kListCountNames, 0}, {kListItemNames, 1}};
ListApi kInteractList{{kInteractCountNames, 0}, {kInteractItemNames, 1}};

FieldSlot kEntityData{"Lens.Gameplay.Modules.BigWorld.Entity::data"};
FieldSlot kEntityId{"Lens.Gameplay.Modules.BigWorld.BaseData::<entityId>k__BackingField"};
FieldSlot kConfigId{"Lens.Gameplay.Modules.BigWorld.BaseData::<configId>k__BackingField"};
FieldSlot kRegisteredId{"Lens.Gameplay.Modules.BigWorld.ItemData::<registeredID>k__BackingField"};
FieldSlot kWorldMapId{"Lens.Gameplay.Modules.BigWorld.WorldEntityData::<worldMapId>k__BackingField"};
FieldSlot kWorldType{"Lens.Gameplay.Modules.BigWorld.WorldEntityData::<worldType>k__BackingField"};
FieldSlot kServiceMap{"Azur.Gameplay.World.Service.SceneService::map"};
FieldSlot kInteractEnabled{"Azur.Gameplay.World.WorldInteract.WorldInteractObject::m_IsEnabled"};
FieldSlot kInteractAction{"Azur.Gameplay.World.WorldInteract.WorldInteractObject::m_Action"};
FieldSlot kWorldEntityData{"Lens.Gameplay.Modules.BigWorld.WorldEntity::worldData"};
FieldSlot kVoicePlayed{"Azur.Gameplay.World.WorldInteract.FoundVoiceOnceAction::m_Played"};

// EItemType（dump.cs 常量；顺序对应 filters）。
constexpr int32_t kItemTypes[8] = {3, 5, 10, 13, 14, 15, 20, 24};
const char* const kCategoryKeys[8] = {"material", "pet",      "currency", "building",
                                      "egg",      "equipment", "quest",   "tool"};

// InteractType / InteractReason / WorldObjInteractType 常量（dump.cs）。
constexpr int32_t kInteractPickUpBook = 30;
constexpr int32_t kInteractVoiceOnce = 78;
constexpr int32_t kInteractReasonBtnClick = 1;
constexpr int32_t kNormalInteract = 0;
// 宝箱类型（Kibo il2cpp.compatibility.profile.json integers：
// pickup.chest.direct/classified/worldType；版本相关）。
// 风险开关：GetAllWorldInteracts(ref List) 传 nullptr 让游戏分配 List
// （与 Kibo Lua 侧 item:GetAllWorldInteracts(nil) 同款用法）。如果上机在开宝箱/书籍时
// 出现 NullReference 崩溃，把这里改 false 即回退为「宝箱/书籍不可用」（其余拾取不受影响）。
constexpr bool kAllowAllInteracts = true;
constexpr int32_t kChestDirect[2] = {67, 10019};
constexpr int32_t kChestClassified[3] = {0, 75, 100};
constexpr int32_t kChestWorldTypes[8] = {11, 18, 30, 32, 33, 34, 35, 52};

struct State {
  bool enabled = false;
  bool items = true;
  bool breakable = true;
  bool chests = true;
  bool oculus = true;
  bool books = true;
  bool home = true;
  bool filters[8] = {true, false, true, false, false, true, false, true};
  float range = 10.0f;
  float interval = 0.5f;
  unsigned budget = 3;
  int32_t last_world = 0;
  uint64_t next_tick = 0;
  bool lua_used = false;
  std::unordered_map<int32_t, int> category_cache;         // configId -> 分类下标(-1 未知)
  std::unordered_map<int32_t, uint64_t> item_due;          // entityId -> 冷却到期
  std::unordered_map<int32_t, uint64_t> book_due;          // sid -> 冷却到期
  std::unordered_map<int32_t, uint64_t> lua_exclude_due;   // worldMapId -> 到期
} g;

bool CoreReady() {
  return kInstance.Ok() && kCurWorld.Ok() && kService.Ok() && kInScene.Ok() && kAllItems.Ok() &&
         kHandleValid.Ok() && kHandleEntity.Ok() && kGetPosition.Ok() && kItemConfig.Ok() &&
         kInteract.Ok() && kItemList.Ready() && kServiceMap.Get(nullptr) && kEntityData.Get(nullptr) &&
         kEntityId.Get(nullptr) && kConfigId.Get(nullptr);
}

// Interactions()（宝箱/书籍）需要的名字。
bool InteractReady() {
  if (!kAllowAllInteracts) return false;
  return CoreReady() && kInteractMgr.Ok() && kAllInteracts.Ok() && kInteractList.Ready() &&
         kInteractSid.Ok() && kInteractCanTrigger.Ok() && kInteractType.Ok() && kInteractPos.Ok() &&
         kInteractTrigger.Ok() && kInteractEnabled.Get(nullptr) && kInteractAction.Get(nullptr) &&
         kActionHost.Ok() && kActionTrigger.Ok() && kHostEntity.Ok() && kObjectComplete.Ok() &&
         kObjectActive.Ok() && kWorldEntityData.Get(nullptr) && kWorldMapId.Get(nullptr) &&
         kWorldType.Get(nullptr) && kVoicePlayed.Get(nullptr);
}

bool LuaReady() { return lua::Ready(); }

bool WorldBlocked() {
  if (void* fn = kLoading.Get()) {
    if (CallStatic<bool>(fn)) return true;
  }
  if (void* fn = kForbid.Get()) {
    if (CallStatic<bool>(fn)) return true;
  }
  if (void* mgr_fn = kStoryMgr.Get()) {
    if (void* story = CallStatic<void*>(mgr_fn)) {
      if (void* playing = kStoryPlaying.Get()) {
        if (Call<bool>(playing, story)) return true;
      }
    }
  }
  return false;
}

// PC AutomationBusy()：大地图传送等待 + 探索 Lua 运行中。我们只能查前者（探索由 Lua 模块自管）。
bool AutomationBusy() { return GroundTransferPending(); }

bool InDungeon() {
  void* mgr_fn = kDungeonMgr.Get();
  if (mgr_fn == nullptr) return false;
  void* mgr = CallStatic<void*>(mgr_fn);
  if (mgr == nullptr) return false;
  if (void* fn = kDungeonTask.Get()) {
    if (Call<bool>(fn, mgr)) return true;
  }
  if (void* fn = kDungeonInstance.Get()) {
    if (Call<bool>(fn, mgr)) return true;
  }
  if (void* fn = kDungeonId.Get()) {
    if (Call<int32_t>(fn, mgr) > 0) return true;
  }
  return false;
}

bool Near(const Vec3& a, const Vec3& b) {
  const float x = a.x - b.x;
  const float y = a.y - b.y;
  const float z = a.z - b.z;
  return x * x + y * y + z * z <= g.range * g.range;
}

// WorldMapBusy：PC 还会查 Lua __kibo_pick.activeIds（同步查询），本移植只保留
// 原生自己刚交互过的 worldMapId 冷却（避免自己重复提交），Lua 自己另有一份。
bool WorldMapBusy(int32_t worldmap_id, uint64_t now) {
  if (worldmap_id <= 0) return false;
  auto it = g.lua_exclude_due.find(worldmap_id);
  return it != g.lua_exclude_due.end() && now < it->second;
}

int Category(int32_t config) {
  auto it = g.category_cache.find(config);
  if (it != g.category_cache.end()) return it->second;
  void* fn = kItemConfig.Get();
  int found = -1;
  if (fn != nullptr) {
    for (int i = 0; i < 8; ++i) {
      const int32_t type = kItemTypes[i];
      const GenericItemInfo info = CallStatic<GenericItemInfo>(fn, type, config);
      if (info.itemId == config && info.itemBigType == type) {
        found = i;
        break;
      }
    }
  }
  g.category_cache[config] = found;
  return found;
}

// PC Items()：掉落物扫描 + 分类过滤 + 2s 去重 + 每轮预算。
unsigned ScanItems(void* map, const Vec3& player, uint64_t now, unsigned budget) {
  if (budget == 0) return 0;
  void* all_fn = kAllItems.Get();
  void* list = all_fn != nullptr ? CallStatic<void*>(all_fn) : nullptr;
  if (list == nullptr) return 0;
  const int count = kItemList.Size(list);
  if (count <= 0) return 0;
  const float r2 = g.range * g.range;
  unsigned sent = 0;
  for (int i = 0; i < count && sent < budget; ++i) {
    void* handle = kItemList.At(list, i);
    if (handle == nullptr) continue;
    void* valid_fn = kHandleValid.Get();
    if (valid_fn == nullptr || !Call<bool>(valid_fn, handle)) continue;
    void* entity = Call<void*>(kHandleEntity.Get(), handle);
    if (entity == nullptr) continue;
    void* data = ReadObj(entity, kEntityData);
    if (data == nullptr) continue;
    const int32_t entity_id = ReadI32(data, kEntityId);
    if (entity_id <= 0) continue;
    // PC：ItemEntity 且 registeredID>0 的已注册掉落物跳过（避免重复拾取）。
    if (IsClassNamed(entity, "Lens.Gameplay.Modules.BigWorld.ItemEntity") &&
        ReadI32(data, kRegisteredId) > 0) {
      continue;
    }
    const Vec3 pos = Call<Vec3>(kGetPosition.Get(), data);
    if (!Finite(pos)) continue;
    const float dx = pos.x - player.x;
    const float dy = pos.y - player.y;
    const float dz = pos.z - player.z;
    if (dx * dx + dy * dy + dz * dz > r2) continue;
    const int32_t config = ReadI32(data, kConfigId);
    if (config <= 0) continue;
    const int category = Category(config);
    if (category >= 0 && !g.filters[category]) continue;
    auto due_it = g.item_due.find(entity_id);
    if (due_it != g.item_due.end() && now < due_it->second) continue;
    int32_t worldmap = 0;
    if (IsClassNamed(data, "Lens.Gameplay.Modules.BigWorld.WorldEntityData")) {
      worldmap = ReadI32(data, kWorldMapId);
    }
    if (WorldMapBusy(worldmap, now)) continue;
    g.item_due[entity_id] = now + 2000;
    if (worldmap > 0) g.lua_exclude_due[worldmap] = now + 2000;
    // MapService.TryInteractObject(worldObjectId=config, entityId, isAddList=false,
    //   isOperation=InteractNormal, isCache=false, callBack=null, toolTypeId=0, toolCfgId=0,
    //   extraContext=null, elementId=0u, dropType=0u) —— 与 PC 逐项同序。
    Call<void>(kInteract.Get(), map, config, entity_id, false, kNormalInteract, false,
               static_cast<void*>(nullptr), static_cast<int32_t>(0), static_cast<int32_t>(0),
               static_cast<void*>(nullptr), static_cast<uint32_t>(0), static_cast<uint32_t>(0));
    ++sent;
  }
  return sent;
}

// PC Interactions()：宝箱 / 书籍 / 探索语音。返回本轮触发的交互数（0 或 1）。
unsigned Interactions(void* map, const Vec3& player, uint64_t now) {
  if (!kAllowAllInteracts) return 0;
  const bool pick_books = g.books && InteractReady();
  const bool pick_chests = g.chests && InteractReady();
  if (!pick_books && !pick_chests) return 0;
  if (InDungeon()) return 0;
  void* mgr_fn = kInteractMgr.Get();
  void* manager = mgr_fn != nullptr ? CallStatic<void*>(mgr_fn) : nullptr;
  if (manager == nullptr) return 0;
  void* list = nullptr;  // PC 用 Dictionary 枚举；这里让游戏自己分配 List（Lua 同款 call(nil)）
  Call<void>(kAllInteracts.Get(), manager, &list);
  if (list == nullptr) return 0;
  const int count = kInteractList.Size(list);
  if (count <= 0) return 0;
  const int limit = count > 4096 ? 4096 : count;
  for (int i = 0; i < limit; ++i) {
    void* object = kInteractList.At(list, i);
    if (object == nullptr) continue;
    if (!ReadBool(object, kInteractEnabled)) continue;
    const int32_t sid = Call<int32_t>(kInteractSid.Get(), object);
    if (sid <= 0) continue;
    auto due_it = g.book_due.find(sid);
    if (due_it != g.book_due.end() && now < due_it->second) continue;
    const bool can_trigger = Call<bool>(kInteractCanTrigger.Get(), object);
    const int32_t type = Call<int32_t>(kInteractType.Get(), object);
    void* action = ReadObj(object, kInteractAction);
    bool selected = pick_books && can_trigger &&
                    (type == kInteractPickUpBook || type == kInteractVoiceOnce);
    if (selected && type == kInteractVoiceOnce && action != nullptr &&
        ReadBool(action, kVoicePlayed)) {
      selected = false;  // 已播放过的语音不重复触发
    }
    int32_t worldmap = 0;
    bool direct = false;
    for (int32_t value : kChestDirect) {
      if (type == value) direct = true;
    }
    bool classified = false;
    for (int32_t value : kChestClassified) {
      if (type == value) classified = true;
    }
    if (pick_chests && (direct || classified)) {
      void* host = action != nullptr ? Call<void*>(kActionHost.Get(), action) : nullptr;
      void* entity = host != nullptr ? Call<void*>(kHostEntity.Get(), host) : nullptr;
      void* data = entity != nullptr ? ReadObj(entity, kWorldEntityData) : nullptr;
      if (data != nullptr) {
        worldmap = ReadI32(data, kWorldMapId);
        const int32_t world_type = ReadI32(data, kWorldType);
        bool matched = direct;
        for (int32_t value : kChestWorldTypes) {
          if (world_type == value) matched = true;
        }
        selected = matched;
      } else if (direct) {
        selected = can_trigger;
      }
    }
    if (!selected) continue;
    if (worldmap > 0) {
      if (WorldMapBusy(worldmap, now) || Call<bool>(kObjectComplete.Get(), map, worldmap) ||
          !Call<bool>(kObjectActive.Get(), map, worldmap)) {
        continue;
      }
    } else if (!can_trigger) {
      continue;
    }
    const Vec3 position = Call<Vec3>(kInteractPos.Get(), object);
    if (!Near(position, player)) continue;
    g.book_due[sid] = now + 3500;
    if (worldmap > 0) g.lua_exclude_due[worldmap] = now + 3500;
    if (can_trigger) {
      Call<void>(kInteractTrigger.Get(), object, kInteractReasonBtnClick);
    } else if (action != nullptr) {
      Call<void>(kActionTrigger.Get(), action, kInteractReasonBtnClick);
    } else {
      continue;
    }
    return 1;
  }
  return 0;
}

// ---------------------------------------------------------------- Lua 侧（breakable / oculus）
// PC world_pickup.cpp LuaTick()/StopLua()：把剩余预算交给 Kibo 的 Lua 模块 __kibo_pick。
// 本 so 的 Lua 桥是「排队到下一次 lua_pcallk」异步执行（lua::Inject），不发同步等待，
// 因此这里用 fire-and-forget 注入（与 PC 的 Evaluate 语义等价：结果只用于报错）。
void InjectLua(const char* chunk, const char* what) {
  int id = lua::Inject(
      chunk,
      [](int, bool ok, const char* result, void* user) {
        const char* what = user != nullptr ? static_cast<const char*>(user) : "lua";
        if (!ok) {
          LogOnce(what, "[Kibo] pickup: Lua 调用失败（%s）%s", what, result != nullptr ? result : "");
          return;
        }
        if (result != nullptr && std::strncmp(result, "ERR", 3) == 0) {
          LogOnce(what, "[Kibo] pickup: Lua 返回错误（%s）%s", what, result);
        }
      },
      const_cast<char*>(what));
  (void)id;
}

void StopLua() {
  if (!g.lua_used) return;
  g.lua_used = false;
  if (!LuaReady()) return;
  InjectLua("local s=rawget(_G,'__kibo_pick'); return s and s.stop() or 'ok'", "pickup.lua.stop");
  LogAction("pickup.lua.stop", "[Kibo] pickup: 已请求 Lua __kibo_pick.stop()");
}

void LuaTick(unsigned remaining) {
  if (remaining == 0 || !LuaReady()) return;
  const bool item_on = g.items && (g.filters[0] || g.filters[7]);
  std::ostringstream code;
  code << "local s=rawget(_G,'__kibo_pick'); if not s then return 'missing' end return s.tick({range="
       << g.range << ",items=" << (item_on ? "true" : "false")
       << ",breakable=" << (g.breakable ? "true" : "false")
       << ",chests=" << (g.chests ? "true" : "false")
       << ",oculus=" << (g.oculus ? "true" : "false") << ",maxSends=" << remaining
       << ",excludeIds={";
  for (const auto& entry : g.lua_exclude_due) {
    code << '[' << entry.first << "]=true,";
  }
  code << "}})";
  g.lua_used = true;
  InjectLua(code.str().c_str(), "pickup.lua.tick");
}

// ---------------------------------------------------------------- 清理
void Cleanup() {
  StopLua();
  g.item_due.clear();
  g.book_due.clear();
  g.lua_exclude_due.clear();
  g.category_cache.clear();
  g.last_world = 0;
  g.next_tick = 0;
}

bool Owns(const char* id) {
  static const char* const kIds[] = {
      "pickup.enabled",  "pickup.items",     "pickup.range",    "pickup.interval",
      "pickup.maxSends", "pickup.books",     "pickup.chests",   "pickup.oculus",
      "pickup.breakable","pickup.home",      "pickup.material", "pickup.pet",
      "pickup.currency", "pickup.building",  "pickup.egg",      "pickup.equipment",
      "pickup.quest",    "pickup.tool",      nullptr};
  for (const char* const* p = kIds; *p != nullptr; ++p) {
    if (std::strcmp(id, *p) == 0) return true;
  }
  return false;
}

bool SetValue(const char* id, double value, std::string* error) {
  if (!std::isfinite(value)) {
    if (error != nullptr) *error = "拾取参数必须是有限数";
    return false;
  }
  const bool on = value != 0.0;
  const bool disabling = !on && (std::strcmp(id, "enabled") == 0 ||
                                 std::strcmp(id, "pickup.enabled") == 0 ||
                                 std::strcmp(id, "pickup.items") == 0 ||
                                 std::strcmp(id, "pickup.breakable") == 0 ||
                                 std::strcmp(id, "pickup.chests") == 0 ||
                                 std::strcmp(id, "pickup.oculus") == 0 ||
                                 std::strcmp(id, "pickup.books") == 0 ||
                                 std::strcmp(id, "pickup.home") == 0);
  (void)disabling;
  if (std::strcmp(id, "pickup.enabled") == 0) {
    g.enabled = on;
    g.next_tick = 0;
    if (!on) Cleanup();
    LogAction("pickup.enabled", "[Kibo] pickup: 自动拾取 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "pickup.items") == 0) {
    g.items = on;
    if (!on) StopLua();
    return true;
  }
  if (std::strcmp(id, "pickup.breakable") == 0) {
    if (on && !LuaReady()) {
      if (error != nullptr) *error = "Lua 桥未就绪（breakable 由 __kibo_pick 驱动）";
      return false;
    }
    g.breakable = on;
    if (!on) StopLua();
    LogAction("pickup.breakable", "[Kibo] pickup: 矿石/破坏物 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "pickup.chests") == 0) {
    if (on && !InteractReady()) {
      if (error != nullptr) *error = "世界交互名字未就绪（WorldInteractManager/WorldInteractObject）";
      return false;
    }
    g.chests = on;
    if (!on) StopLua();
    LogAction("pickup.chests", "[Kibo] pickup: 自动开宝箱 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "pickup.oculus") == 0) {
    if (on && !LuaReady()) {
      if (error != nullptr) *error = "Lua 桥未就绪（星瞳由 __kibo_pick 驱动）";
      return false;
    }
    g.oculus = on;
    if (!on) StopLua();
    LogAction("pickup.oculus", "[Kibo] pickup: 自动吸星瞳 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "pickup.books") == 0) {
    if (on && !InteractReady()) {
      if (error != nullptr) *error = "世界交互名字未就绪（WorldInteractManager/WorldInteractObject）";
      return false;
    }
    g.books = on;
    return true;
  }
  if (std::strcmp(id, "pickup.home") == 0) {
    // 子类开关路由：PC Available("home") 要求 world::Available("pickupRanch")。
    if (on && !HomePickupRanchAvailable()) {
      if (error != nullptr) {
        const char* why = HomePickupRanchReason();
        *error = (why != nullptr && *why != 0) ? why : "家园牧场拾取元数据未就绪";
      }
      return false;
    }
    g.home = on;
    LogAction(id, "[Kibo] pickup: 家园物件拾取 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "pickup.range") == 0) {
    const double clamped = value < 1.0 ? 1.0 : (value > 70.0 ? 70.0 : value);
    g.range = static_cast<float>(clamped);
    return true;
  }
  if (std::strcmp(id, "pickup.interval") == 0) {
    const double clamped = value < 0.0 ? 0.0 : (value > 3.0 ? 3.0 : value);
    g.interval = static_cast<float>(clamped);
    return true;
  }
  if (std::strcmp(id, "pickup.maxSends") == 0) {
    const double clamped = value < 1.0 ? 1.0 : (value > 8.0 ? 8.0 : value);
    g.budget = static_cast<unsigned>(clamped);
    return true;
  }
  // 子类开关路由：8 个 EItemType 分类各自落到 g.filters[i]（PC Set -> filters[key])。
  for (int i = 0; i < 8; ++i) {
    char full[32];
    std::snprintf(full, sizeof(full), "pickup.%s", kCategoryKeys[i]);
    if (std::strcmp(id, full) != 0) continue;
    if (on && !CoreReady()) {
      if (error != nullptr) *error = "拾取元数据未就绪（ItemHelper/EntityManager/List）";
      return false;
    }
    g.filters[i] = on;
    LogAction(id, "[Kibo] pickup: 分类 %s（EItemType=%d）%s", kCategoryKeys[i], kItemTypes[i],
              on ? "开启" : "关闭");
    return true;
  }
  if (error != nullptr) *error = "未知拾取控件";
  return false;
}

bool Action(const char* id, std::string* error) {
  (void)id;
  if (error != nullptr) *error = "自动拾取没有立即动作（开关在 pickup.enabled）";
  return false;
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知拾取控件";
  if (std::strcmp(id, "pickup.home") == 0 && !HomePickupRanchAvailable()) {
    const char* why = HomePickupRanchReason();
    return (why != nullptr && *why != 0) ? why : "家园牧场拾取元数据未就绪";
  }
  if ((std::strcmp(id, "pickup.breakable") == 0 || std::strcmp(id, "pickup.oculus") == 0) &&
      !LuaReady()) {
    return "Lua 桥未就绪（Kibo __kibo_pick 驱动）";
  }
  if ((std::strcmp(id, "pickup.chests") == 0 || std::strcmp(id, "pickup.books") == 0) &&
      !InteractReady()) {
    return "世界交互名字未就绪（WorldInteractManager/WorldInteractObject/WorldEntityData）";
  }
  if (!game::Ready()) return MissingMethodReason(kInstance);
  if (!kInstance.Ok()) return MissingMethodReason(kInstance);
  if (!kCurWorld.Ok()) return MissingMethodReason(kCurWorld);
  if (!kService.Ok()) return MissingMethodReason(kService);
  if (!kInScene.Ok()) return MissingMethodReason(kInScene);
  if (!kAllItems.Ok()) return MissingMethodReason(kAllItems);
  if (!kHandleValid.Ok()) return MissingMethodReason(kHandleValid);
  if (!kHandleEntity.Ok()) return MissingMethodReason(kHandleEntity);
  if (!kGetPosition.Ok()) return MissingMethodReason(kGetPosition);
  if (!kItemConfig.Ok()) return MissingMethodReason(kItemConfig);
  if (!kInteract.Ok()) return MissingMethodReason(kInteract);
  if (!kItemList.Ready()) return "缺少 List<EntityHandle>.get_Count/get_Item（泛型实例化名字）";
  if (!kServiceMap.Get(nullptr)) return MissingFieldReason(kServiceMap);
  if (!kEntityData.Get(nullptr)) return MissingFieldReason(kEntityData);
  if (!kEntityId.Get(nullptr)) return MissingFieldReason(kEntityId);
  if (!kConfigId.Get(nullptr)) return MissingFieldReason(kConfigId);
  return "";
}

void Register() {
  bool (*core)() = [] { return CoreReady(); };
  RegFeature("pickup.enabled", core);
  RegFeature("pickup.items", core);
  RegFeature("pickup.range", core);
  RegFeature("pickup.interval", core);
  RegFeature("pickup.maxSends", core);
  for (int i = 0; i < 8; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "pickup.%s", kCategoryKeys[i]);
    RegFeature(id, core);
  }
  RegFeature("pickup.chests", [] { return InteractReady(); });
  RegFeature("pickup.books", [] { return InteractReady(); });
  RegFeature("pickup.breakable", [] { return CoreReady() && LuaReady(); });
  RegFeature("pickup.oculus", [] { return CoreReady() && LuaReady(); });
  // 家园 pickupRanch（PC world.cpp PickupRanch）：路由到 home.cpp 的牧场存仓奖励领取。
  RegFeature("pickup.home", [] { return HomePickupRanchAvailable(); });
}

bool Init(std::string* error) {
  if (!CoreReady()) {
    if (error != nullptr) *error = Reason("pickup.enabled");
    return false;
  }
  return true;
}

void Tick(uint64_t now_ms) {
  if (!g.enabled) {
    if (g.lua_used) Cleanup();
    return;
  }
  if (!CoreReady()) return;
  if (now_ms < g.next_tick) return;
  const uint64_t interval_ms = static_cast<uint64_t>(
      g.interval * 1000.0f < 50.0f ? 50.0f : g.interval * 1000.0f);
  g.next_tick = now_ms + interval_ms;
  if (AutomationBusy() || WorldBlocked()) return;

  void* inst = CallStatic<void*>(kInstance.Get());
  if (inst == nullptr) return;
  const int32_t city = Call<int32_t>(kCurWorld.Get(), inst);
  if (city <= 0) return;
  if (city != g.last_world) {
    g.item_due.clear();
    g.book_due.clear();
    g.lua_exclude_due.clear();
    g.category_cache.clear();
    g.last_world = city;
  }
  void* service = CallStatic<void*>(kService.Get());
  if (service == nullptr) return;
  if (!Call<bool>(kInScene.Get(), service)) return;
  void* map = ReadObj(service, kServiceMap);
  if (map == nullptr) return;
  Vec3 player{};
  if (!PlayerPosition(&player, nullptr)) return;

  // 清理到期冷却，避免 map 无界增长。
  for (auto it = g.item_due.begin(); it != g.item_due.end();) {
    if (now_ms >= it->second) it = g.item_due.erase(it);
    else ++it;
  }
  for (auto it = g.book_due.begin(); it != g.book_due.end();) {
    if (now_ms >= it->second) it = g.book_due.erase(it);
    else ++it;
  }
  for (auto it = g.lua_exclude_due.begin(); it != g.lua_exclude_due.end();) {
    if (now_ms >= it->second) it = g.lua_exclude_due.erase(it);
    else ++it;
  }

  unsigned sent = g.items ? ScanItems(map, player, now_ms, g.budget) : 0;
  if (sent < g.budget) sent += Interactions(map, player, now_ms);
  // 子类开关路由（PC Tick：home && Available("home") -> world::PickupRanch(budget-sent)）。
  if (sent < g.budget && g.home && HomePickupRanchAvailable()) {
    unsigned home_sent = 0;
    std::string home_error;
    if (HomePickupRanch(g.budget - sent < 4 ? g.budget - sent : 4, &home_sent, &home_error)) {
      sent += home_sent;
    } else if (!home_error.empty()) {
      LogOnce("pickup.home", "[Kibo] pickup: 家园牧场拾取失败 %s", home_error.c_str());
    }
  }
  if (sent > 0) {
    LogAction("pickup.sent", "[Kibo] pickup: 本轮交互 %u 次（预算 %u）", sent, g.budget);
  }
  // 剩余预算交给 Lua（breakable / oculus）。
  LuaTick(g.budget - sent);
}

const Module kModule{Register, Init, Tick, Owns, SetValue, nullptr, Action, Reason};

}  // namespace

const Module& PickupModule() { return kModule; }

}  // namespace world
}  // namespace kibo
