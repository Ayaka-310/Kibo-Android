// 大世界自动解密（Puzzle）：枚举 PlayableUnit、选最近的、启动/结算/领奖。
// 移植自 Kibo src/features/world_puzzle.cpp（Select / Start / Finish / Claim /
// ActivateNearby / TickAt / ActionForUnit / ReadSnapshot）。
//
// 名字依据（dump.cs @ com.manjuu.promilia，逐条用 tools/rvadb 核对）：
//   AzurWorld::get_PlayableUnitMgr(0) 静态 -> PlayableUnitManager
//     GetUnit(int) / IsPlayableRunning(int) / TryStartPlayable(unit,Action) /
//     get_runningPlayableIds(0):List<int> / m_UnitsCache @0x50:List<PlayableUnit>
//   PlayableUnit::get_id/get_worldmapId/get_Pos/get_initialized/get_createReason/
//     CheckCanStart(bool) / get_Config(0):TDPlayable（值类型，返回 ABI 用 runtime_invoke 装箱）
//   TDPlayable::get_statusReward(0):List<int>
//   PlayableUnitHelper::TryStartPlayable(unit,Action):bool 静态 /
//     SetPlayableUnitFinish(unit,int,Action,uint) / IsFinish / HasFinished /
//     IsAllRewardClaimed / GetFinishScore(unit):uint /
//     ClaimPlayableFinishRewards(unit,List<int>,int,Action<PlayableUnit,bool>):bool 静态
//   GameFlow::get_inLoading / AzurWorld::get_StoryMgr+StoryManager::get_IsPlaying /
//     AzurWorld::get_DungeonMgr+DungeonManager 三连（忙碌判定）
//   机关激活：AzurWorld::get_service 静态 -> SceneService::map @0x18 ->
//     MapService::GetObjectsIdByType(EWorldObjectType):List<int> / IsObjectComplete(int) /
//     TryInteractObject(11 参)；EntityManager::GetAllEntities(0):List<EntityHandle>；
//     Entity::get_transform -> RelativeTransform::get_worldPosition；BaseData::<configId> @0x148
//
// 枚举常量（dump.cs，Android/Windows 同版本一致）：
//   EPlayableCreateReason.Worldmap = 1
//   EWorldObjectType PuzzleItem=13 / PuzzleChestItem=18 / PetPuzzleAttrItem=161 /
//   PetPuzzleTalkItem=162；Protocal.Cs.WorldObjInteractType.InteractNormal = 0
//
// 与 PC 的差异（交付说明里逐项列出）：
//   1. 不发 TaskIds() 任务归属过滤（需要遍历 TaskManager/TaskCore/字典枚举器），
//      改用 createReason==Worldmap 过滤任务创建的玩法；因此任务中途的玩法可能被误触发。
//   2. 不做 TDPlayable 的 stepRewards 空判定与 excludedPlayableTypes profile 过滤
//      （需要读 TDPlayable 值类型字段）；Eligible 只校验 id/worldmap/initialized/createReason。
//   3. 领奖用 runtime_invoke 取 TDPlayable 装箱对象再读 statusReward；
//      PC 直接用 metadata 反射，两种实现等价但本路径依赖 kibo::api 就绪。
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "features/world/common.hpp"
#include "kibo/api.hpp"

namespace kibo {
namespace world {
namespace {

const char* const kPlayableMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_PlayableUnitMgr", nullptr};
const char* const kGetUnitNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitManager::GetUnit", nullptr};
const char* const kRunningNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitManager::IsPlayableRunning", nullptr};
const char* const kTryStartNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitManager::TryStartPlayable", nullptr};
const char* const kRunningIdsNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitManager::get_runningPlayableIds", nullptr};
const char* const kHelperStartNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::TryStartPlayable", nullptr};
const char* const kFinishNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::SetPlayableUnitFinish", nullptr};
const char* const kIsFinishNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::IsFinish", nullptr};
const char* const kHasFinishedNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::HasFinished", nullptr};
const char* const kClaimedNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::IsAllRewardClaimed", nullptr};
const char* const kScoreNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::GetFinishScore", nullptr};
const char* const kClaimNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnitHelper::ClaimPlayableFinishRewards", nullptr};
const char* const kUnitIdNames[] = {"Lens.Gameplay.Modules.Azur.PlayableUnit::get_id", nullptr};
const char* const kUnitWorldmapNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnit::get_worldmapId", nullptr};
const char* const kUnitPosNames[] = {"Lens.Gameplay.Modules.Azur.PlayableUnit::get_Pos", nullptr};
const char* const kUnitInitializedNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnit::get_initialized", nullptr};
const char* const kUnitReasonNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnit::get_createReason", nullptr};
const char* const kCanStartNames[] = {
    "Lens.Gameplay.Modules.Azur.PlayableUnit::CheckCanStart", nullptr};
const char* const kStatusRewardNames[] = {
    "Azur.Gameplay.Table.TDPlayable::get_statusReward", nullptr};
const char* const kLoadingNames[] = {"Azur.Gameplay.Flows.GameFlow::get_inLoading", nullptr};
const char* const kStoryMgrNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_StoryMgr", nullptr};
const char* const kStoryPlayingNames[] = {
    "Lens.Gameplay.Story.StoryManager::get_IsPlaying", nullptr};
const char* const kDungeonMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_DungeonMgr", nullptr};
const char* const kDungeonTaskNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::IsInDungeonTask", nullptr};
const char* const kDungeonInstanceNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::IsInDungeonTaskInstance", nullptr};
const char* const kDungeonIdNames[] = {
    "Azur.Gameplay.Dungeon.DungeonManager::GetCurrentDungeonTaskId", nullptr};
// 机关激活
const char* const kServiceNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_service", nullptr};
const char* const kObjectsOfTypeNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::GetObjectsIdByType", nullptr};
const char* const kObjectCompleteNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::IsObjectComplete", nullptr};
const char* const kInteractNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::TryInteractObject", nullptr};
const char* const kAllEntitiesNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllEntities", nullptr};
const char* const kHandleValidNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid", nullptr};
const char* const kHandleEntityNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", nullptr};
const char* const kEntityTransformNames[] = {
    "Lens.Gameplay.Modules.BigWorld.Entity::get_transform", nullptr};
const char* const kWorldPositionNames[] = {
    "Lens.Gameplay.Modules.BigWorld.RelativeTransform::get_worldPosition", nullptr};

const char* const kUnitCountNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.Azur.PlayableUnit>::get_Count",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.Azur.PlayableUnit>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kUnitItemNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.Azur.PlayableUnit>::get_Item",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.Azur.PlayableUnit>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
const char* const kIntCountNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Count",
    "System.Collections.Generic.List`1<System.Int32>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kIntItemNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Item",
    "System.Collections.Generic.List`1<System.Int32>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
const char* const kEntityCountNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kEntityItemNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};

MethodSlot kPlayableMgr{kPlayableMgrNames, 0};
MethodSlot kGetUnit{kGetUnitNames, 1};
MethodSlot kRunning{kRunningNames, 1};
MethodSlot kTryStart{kTryStartNames, 2};
MethodSlot kRunningIds{kRunningIdsNames, 0};
MethodSlot kHelperStart{kHelperStartNames, 2};
MethodSlot kFinish{kFinishNames, 4};
MethodSlot kIsFinish{kIsFinishNames, 1};
MethodSlot kHasFinished{kHasFinishedNames, 1};
MethodSlot kClaimed{kClaimedNames, 1};
MethodSlot kScore{kScoreNames, 1};
MethodSlot kClaim{kClaimNames, 4};
MethodSlot kUnitId{kUnitIdNames, 0};
MethodSlot kUnitWorldmap{kUnitWorldmapNames, 0};
MethodSlot kUnitPos{kUnitPosNames, 0};
MethodSlot kUnitInitialized{kUnitInitializedNames, 0};
MethodSlot kUnitReason{kUnitReasonNames, 0};
MethodSlot kCanStart{kCanStartNames, 1};
MethodSlot kStatusReward{kStatusRewardNames, 0};
MethodSlot kLoading{kLoadingNames, 0};
MethodSlot kStoryMgr{kStoryMgrNames, 0};
MethodSlot kStoryPlaying{kStoryPlayingNames, 0};
MethodSlot kDungeonMgr{kDungeonMgrNames, 0};
MethodSlot kDungeonTask{kDungeonTaskNames, 0};
MethodSlot kDungeonInstance{kDungeonInstanceNames, 0};
MethodSlot kDungeonId{kDungeonIdNames, 0};
MethodSlot kService{kServiceNames, 0};
MethodSlot kObjectsOfType{kObjectsOfTypeNames, 1};
MethodSlot kObjectComplete{kObjectCompleteNames, 1};
MethodSlot kInteract{kInteractNames, 11};
MethodSlot kAllEntities{kAllEntitiesNames, 0};
MethodSlot kHandleValid{kHandleValidNames, 0};
MethodSlot kHandleEntity{kHandleEntityNames, 0};
MethodSlot kEntityTransform{kEntityTransformNames, 0};
MethodSlot kWorldPosition{kWorldPositionNames, 0};
ListApi kUnitList{{kUnitCountNames, 0}, {kUnitItemNames, 1}};
ListApi kIntList{{kIntCountNames, 0}, {kIntItemNames, 1}, 4};  // List<int> 元素宽 4
ListApi kEntityList{{kEntityCountNames, 0}, {kEntityItemNames, 1}};

FieldSlot kUnitsCache{"Lens.Gameplay.Modules.Azur.PlayableUnitManager::m_UnitsCache"};
FieldSlot kServiceMap{"Azur.Gameplay.World.Service.SceneService::map"};
FieldSlot kEntityData{"Lens.Gameplay.Modules.BigWorld.Entity::data"};
FieldSlot kConfigId{"Lens.Gameplay.Modules.BigWorld.BaseData::<configId>k__BackingField"};
FieldSlot kEntityId{"Lens.Gameplay.Modules.BigWorld.BaseData::<entityId>k__BackingField"};

// 前向声明：SetValue/Action 里要解释不可用原因。
const char* Reason(const char* id);
const char* ClaimReason();

constexpr int32_t kReasonWorldmap = 1;  // EPlayableCreateReason.Worldmap
constexpr int32_t kNormalInteract = 0;  // Protocal.Cs.WorldObjInteractType.InteractNormal
// EWorldObjectType（dump.cs 常量）
constexpr int32_t kMechanismTypes[4] = {13, 18, 161, 162};
constexpr uint64_t kSettleTimeoutMs = 11000;

struct State {
  bool automatic = false;
  bool claim_rewards = true;
  double range = 40.0;
  double delay = 1.8;
  int32_t selected_id = 0;
  int32_t selected_worldmap = 0;
  int32_t last_world = 0;
  unsigned frames = 0;
  uint64_t last_auto = 0;
  uint64_t last_claim = 0;
  std::unordered_set<int32_t> attempted;
  struct Pending {
    int phase = 0;  // 0=无, 1=等开始, 2=等结算
    int32_t id = 0;
    uint32_t result = 0;
    uint64_t started = 0;
    uint64_t due = 0;
  } pending;
} g;

bool CoreReady() {
  return kPlayableMgr.Ok() && kGetUnit.Ok() && kRunning.Ok() && kUnitId.Ok() &&
         kUnitWorldmap.Ok() && kUnitPos.Ok() && kUnitReason.Ok() && kUnitInitialized.Ok() &&
         kCanStart.Ok() && kIsFinish.Ok() && kHasFinished.Ok() && kClaimed.Ok() &&
         kHelperStart.Ok() && kFinish.Ok() && kUnitsCache.Get(nullptr);
}

// ClaimPlayableFinishRewards 需要：TDPlayable 装箱（api.runtime_invoke）+ statusReward 列表 +
// List<int> 分配（api.object_new/array_new）。
bool ClaimReady() {
  return CoreReady() && kClaim.Ok() && kStatusReward.Ok() && kIntList.Ready() && game::Ready() &&
         api::Ready() && api::Get().runtime_invoke != nullptr && api::Get().object_unbox != nullptr &&
         api::Get().object_new != nullptr && api::Get().array_new != nullptr &&
         game::MethodInfo("Lens.Gameplay.Modules.Azur.PlayableUnit::get_Config", 0) != nullptr;
}

bool ActivateReady() {
  return CoreReady() && kService.Ok() && kObjectsOfType.Ok() && kObjectComplete.Ok() &&
         kInteract.Ok() && kAllEntities.Ok() && kHandleValid.Ok() && kHandleEntity.Ok() &&
         kEntityTransform.Ok() && kWorldPosition.Ok() && kEntityList.Ready() && kIntList.Ready() &&
         kServiceMap.Get(nullptr) && kEntityData.Get(nullptr) && kConfigId.Get(nullptr);
}

bool SolveReady() { return CoreReady() && (kUnitList.Ready() || (kRunningIds.Ok() && kIntList.Ready())); }

bool Blocked() {
  if (void* fn = kLoading.Get()) {
    if (CallStatic<bool>(fn)) return true;
  }
  if (void* mgr_fn = kStoryMgr.Get()) {
    if (void* story = CallStatic<void*>(mgr_fn)) {
      if (void* playing = kStoryPlaying.Get()) {
        if (Call<bool>(playing, story)) return true;
      }
    }
  }
  if (void* dm = kDungeonMgr.Get()) {
    if (void* mgr = CallStatic<void*>(dm)) {
      if (void* fn = kDungeonTask.Get()) {
        if (Call<bool>(fn, mgr)) return true;
      }
      if (void* fn = kDungeonInstance.Get()) {
        if (Call<bool>(fn, mgr)) return true;
      }
      if (void* fn = kDungeonId.Get()) {
        if (Call<int32_t>(fn, mgr) > 0) return true;
      }
    }
  }
  return false;
}

struct Unit {
  void* ptr = nullptr;
  int32_t id = 0;
  int32_t worldmap = 0;
  Vec3 pos{};
  bool initialized = false;
  bool running = false;
  bool finished = false;
  bool claimed = false;
  bool can_start = false;
};

bool ReadUnit(void* manager, void* unit, Unit* out) {
  if (unit == nullptr) return false;
  out->ptr = unit;
  out->id = Call<int32_t>(kUnitId.Get(), unit);
  if (out->id <= 0) return false;
  out->worldmap = Call<int32_t>(kUnitWorldmap.Get(), unit);
  out->pos = Call<Vec3>(kUnitPos.Get(), unit);
  out->initialized = Call<bool>(kUnitInitialized.Get(), unit);
  out->running = Call<bool>(kRunning.Get(), manager, out->id);
  out->finished = Call<bool>(kIsFinish.Get(), unit) || Call<bool>(kHasFinished.Get(), unit);
  out->claimed = out->finished ? Call<bool>(kClaimed.Get(), unit) : false;
  if (!out->finished && out->initialized) {
    out->can_start = Call<bool>(kCanStart.Get(), unit, false);
  }
  return true;
}

void CollectUnits(void* manager, std::vector<void*>* out) {
  std::unordered_set<int32_t> seen;
  void* cache = ReadObj(manager, kUnitsCache);
  if (cache != nullptr && kUnitList.Ready()) {
    const int n = kUnitList.Size(cache);
    for (int i = 0; i < n; ++i) {
      void* unit = kUnitList.At(cache, i);
      if (unit == nullptr) continue;
      const int32_t id = Call<int32_t>(kUnitId.Get(), unit);
      if (id <= 0) continue;
      if (seen.insert(id).second) out->push_back(unit);
    }
  }
  if (kRunningIds.Ok() && kIntList.Ready()) {
    void* ids = Call<void*>(kRunningIds.Get(), manager);
    if (ids != nullptr) {
      const int n = kIntList.Size(ids);
      for (int i = 0; i < n; ++i) {
        const int32_t id = kIntList.AtI32(ids, i);
        if (id <= 0 || !seen.insert(id).second) continue;
        void* unit = Call<void*>(kGetUnit.Get(), manager, id);
        if (unit != nullptr) out->push_back(unit);
      }
    }
  }
}

bool Eligible(const Unit& u) { return u.id > 0 && u.worldmap > 0 && u.initialized; }

bool IsWorldmapReason(void* unit) {
  void* fn = kUnitReason.Get();
  if (fn == nullptr) return true;
  return Call<int32_t>(fn, unit) == kReasonWorldmap;
}

uint32_t ScoreOf(void* unit) {
  void* fn = kScore.Get();
  if (fn == nullptr) return 0;
  return CallStatic<uint32_t>(fn, unit);
}

void Finish(void* unit, uint32_t result) {
  void* fn = kFinish.Get();
  if (fn == nullptr) return;
  CallStatic<void>(fn, unit, static_cast<int32_t>(0), static_cast<void*>(nullptr), result);
}

// PC Claim()：statusReward 的下标列表 0..count-1 → ClaimPlayableFinishRewards(unit,list,-1,null)。
// TDPlayable 是值类型，get_Config 走 runtime_invoke 拿装箱对象再 unbox 取 statusReward。
bool ClaimUnit(void* unit, uint64_t now) {
  if (!ClaimReady()) return false;
  if (now - g.last_claim < 850) return false;
  if (!Call<bool>(kIsFinish.Get(), unit) && !Call<bool>(kHasFinished.Get(), unit)) return false;
  if (Call<bool>(kClaimed.Get(), unit)) return false;
  api::Table& t = api::Get();
  void* mi = game::MethodInfo("Lens.Gameplay.Modules.Azur.PlayableUnit::get_Config", 0);
  if (mi == nullptr) return false;
  void* exc = nullptr;
  void* boxed = t.runtime_invoke(mi, unit, nullptr, &exc);
  if (boxed == nullptr || exc != nullptr) return false;
  void* config = t.object_unbox(boxed);
  if (config == nullptr) return false;
  void* rewards = Call<void*>(kStatusReward.Get(), config);
  if (rewards == nullptr) return false;
  const int count = kIntList.Size(rewards);
  if (count <= 0) return false;
  const int n = count > 32 ? 32 : count;
  int32_t indices[32];
  for (int i = 0; i < n; ++i) indices[i] = i;
  void* list = AllocIntList(rewards, indices, n);
  if (list == nullptr) return false;
  const bool ok =
      CallStatic<bool>(kClaim.Get(), unit, list, static_cast<int32_t>(-1), static_cast<void*>(nullptr));
  g.last_claim = now;
  if (ok) {
    LogAction("world.puzzle.claim", "[Kibo] puzzle: 领取玩法奖励成功（%d 档）", n);
  }
  return ok;
}

Vec3 EntityWorldPosition(void* entity) {
  Vec3 zero{};
  if (entity == nullptr) return zero;
  void* transform_fn = kEntityTransform.Get();
  if (transform_fn == nullptr) return zero;
  void* transform = Call<void*>(transform_fn, entity);
  if (transform == nullptr) return zero;
  void* pos_fn = kWorldPosition.Get();
  if (pos_fn == nullptr) return zero;
  const Vec3 p = Call<Vec3>(pos_fn, transform);
  return Finite(p) ? p : zero;
}

// PC ActivateNearby()：把附近机关类地图对象（PuzzleItem/PuzzleChestItem/PetPuzzle*）用
// TryInteractObject(InteractNormal) 点掉，最多 4 个。
bool ActivateNearby(const Vec3& player) {
  if (!ActivateReady()) return false;
  void* service_fn = kService.Get();
  void* service = service_fn != nullptr ? CallStatic<void*>(service_fn) : nullptr;
  if (service == nullptr) return false;
  void* map = ReadObj(service, kServiceMap);
  if (map == nullptr) return false;
  std::unordered_set<int32_t> ids;
  void* objects_fn = kObjectsOfType.Get();
  for (int32_t type : kMechanismTypes) {
    void* list = Call<void*>(objects_fn, map, type);
    if (list == nullptr) continue;
    const int n = kIntList.Size(list);
    for (int i = 0; i < n; ++i) {
      const int32_t id = kIntList.AtI32(list, i);
      if (id > 0) ids.insert(id);
    }
  }
  if (ids.empty()) return false;
  void* all_fn = kAllEntities.Get();
  void* list = all_fn != nullptr ? CallStatic<void*>(all_fn) : nullptr;
  if (list == nullptr) return false;
  const int count = kEntityList.Size(list);
  const int limit = count > 512 ? 512 : count;
  const double r2 = g.range * g.range;
  int activated = 0;
  for (int i = 0; i < limit; ++i) {
    void* handle = kEntityList.At(list, i);
    if (handle == nullptr) continue;
    if (!Call<bool>(kHandleValid.Get(), handle)) continue;
    void* entity = Call<void*>(kHandleEntity.Get(), handle);
    if (entity == nullptr) continue;
    void* data = ReadObj(entity, kEntityData);
    if (data == nullptr) continue;
    const int32_t config = ReadI32(data, kConfigId);
    if (ids.find(config) == ids.end()) continue;
    if (Call<bool>(kObjectComplete.Get(), map, config)) continue;
    const Vec3 pos = EntityWorldPosition(entity);
    const double dx = pos.x - player.x;
    const double dy = pos.y - player.y;
    const double dz = pos.z - player.z;
    if (dx * dx + dy * dy + dz * dz > r2) continue;
    const int32_t entity_id = ReadI32(data, kEntityId);
    int32_t config_copy = config;
    int32_t zero = 0;
    bool no = false;
    uint32_t zero_u = 0;
    Call<void>(kInteract.Get(), map, config_copy, entity_id, no, kNormalInteract, no,
               static_cast<void*>(nullptr), zero, zero, static_cast<void*>(nullptr), zero_u, zero_u);
    if (++activated == 4) break;
  }
  if (activated > 0) {
    LogAction("world.puzzle.activate", "[Kibo] puzzle: 激活附近机关 %d 个", activated);
  }
  return activated != 0;
}

bool StartUnit(void* manager, void* unit, bool manual, uint64_t now, std::string* error) {
  Unit info;
  if (!ReadUnit(manager, unit, &info)) {
    if (error != nullptr) *error = "玩法单元读取失败";
    return false;
  }
  const uint32_t score = ScoreOf(unit);
  if (info.finished) {
    // PC: if(Finished) return claim_rewards && Claim(unit,now)
    if (g.claim_rewards && ClaimUnit(unit, now)) return true;
    if (error != nullptr) {
      *error = info.claimed ? "玩法已完成且奖励已领取" : "玩法已完成；领奖未成功（需要运行时装箱 TDPlayable）";
    }
    return false;
  }
  if (info.running && manual) {
    Finish(unit, score);
    g.pending = {2, info.id, score, now, now + 650};
    g.last_auto = now;
    return true;
  }
  if (!info.running) {
    if (!info.can_start) {
      if (error != nullptr) *error = "玩法当前不可开始（CheckCanStart=false）";
      return false;
    }
    bool started = false;
    if (void* fn = kTryStart.Get()) {
      started = Call<bool>(fn, manager, unit, static_cast<void*>(nullptr));
    }
    if (!started) {
      if (void* fn = kHelperStart.Get()) {
        started = CallStatic<bool>(fn, unit, static_cast<void*>(nullptr));
      }
    }
    if (!started && !Call<bool>(kRunning.Get(), manager, info.id)) {
      if (error != nullptr) *error = "玩法没有接受开始请求（可能被剧情/其他玩法占用）";
      return false;
    }
  }
  const double delay = info.running ? std::min(g.delay, 0.8) : g.delay;
  g.pending = {1, info.id, score, now, now + static_cast<uint64_t>(delay * 1000.0)};
  g.last_auto = now;
  return true;
}

bool Select(void* manager, bool manual, int32_t worldmap_id, uint64_t now, bool lookup_only,
            std::string* error) {
  std::vector<void*> units;
  CollectUnits(manager, &units);
  Vec3 player{};
  const bool have_player = PlayerPosition(&player, nullptr);
  const double r2 = g.range * g.range;
  void* best = nullptr;
  void* best_running = nullptr;
  double best_distance = r2;
  double best_running_distance = 1e30;
  for (void* unit : units) {
    if (unit == nullptr) continue;
    if (!IsWorldmapReason(unit)) continue;  // 任务创建的玩法（createReason!=Worldmap）跳过
    Unit info;
    if (!ReadUnit(manager, unit, &info)) continue;
    if (!Eligible(info)) continue;
    if (!manual && g.attempted.count(info.id) != 0) continue;
    if (info.finished && (!manual || !g.claim_rewards || info.claimed)) continue;
    if (worldmap_id > 0 && info.worldmap == worldmap_id) {
      best = unit;
      best_running = nullptr;
      break;
    }
    double distance = 0.0;
    if (have_player) {
      const double dx = info.pos.x - player.x;
      const double dy = info.pos.y - player.y;
      const double dz = info.pos.z - player.z;
      distance = dx * dx + dy * dy + dz * dz;
    }
    if (!lookup_only && info.running && distance < best_running_distance) {
      best_running = unit;
      best_running_distance = distance;
      if (!manual) break;
      continue;
    }
    if (distance <= best_distance && (info.running || info.can_start || info.finished)) {
      best = unit;
      best_distance = distance;
    }
  }
  if (best_running != nullptr) best = best_running;
  if (best == nullptr) {
    // PC: if(!best) return manual && !worldmap_lookup && ActivateNearby(player);
    if (manual && !lookup_only && have_player) {
      if (ActivateNearby(player)) return true;
      if (error != nullptr) *error = "附近没有可解密的玩法，也没有可激活的机关";
      return false;
    }
    if (error != nullptr) *error = "附近没有可解密的玩法（范围/是否已开始判定）";
    return false;
  }
  Unit info;
  if (ReadUnit(manager, best, &info)) g.attempted.insert(info.id);
  return StartUnit(manager, best, manual, now, error);
}

void TickAt(uint64_t now) {
  if (Blocked()) {
    if (g.pending.phase == 1) g.pending = {};
    return;
  }
  void* mgr_fn = kPlayableMgr.Get();
  void* manager = mgr_fn != nullptr ? CallStatic<void*>(mgr_fn) : nullptr;
  if (manager == nullptr) {
    g.pending = {};
    return;
  }
  if (g.pending.phase != 0) {
    if (now - g.pending.started > kSettleTimeoutMs) {
      g.pending = {};
      return;
    }
    void* unit = Call<void*>(kGetUnit.Get(), manager, g.pending.id);
    if (unit == nullptr) {
      g.pending = {};
      return;
    }
    if (g.pending.phase == 2) {
      if (now < g.pending.due) return;
      // PC: if(pending.claim) Claim(unit,now)
      if (g.claim_rewards) ClaimUnit(unit, now);
      g.last_auto = now;
      g.pending = {};
      return;
    }
    Unit info;
    if (!ReadUnit(manager, unit, &info) || !Eligible(info) || !IsWorldmapReason(unit)) {
      g.pending = {};
      return;
    }
    if (info.finished) {
      g.pending.phase = 2;
      g.pending.due = now + 300;
      return;
    }
    if (now >= g.pending.due && info.running) {
      Finish(unit, g.pending.result);
      g.pending.phase = 2;
      g.pending.due = now + 650;
      g.pending.started = now;
      g.last_auto = now;
      return;
    }
    if (now - g.pending.started > 4500) g.pending = {};
    return;
  }
  if (!g.automatic) return;
  if ((++g.frames % 20) != 0) return;
  if (now - g.last_auto < 2500) return;
  if (GroundTransferPending()) return;  // PC: world_map::Pending()
  std::string ignored;
  Select(manager, false, 0, now, false, &ignored);
}

const char* const kOwned[] = {
    "world.puzzleSolve",     "world.puzzleList",      "world.puzzleClearAttempts",
    "world.autoPuzzle",      "world.puzzleClaimRewards","world.puzzleRange",
    "world.puzzleDelay",     "world.puzzleCancel",    "world.puzzleId",
    "world.puzzleSolveId",   "world.puzzleWorldmapId","world.puzzleSolveWorldmap",
    "world.puzzleClaimNearby", "world.puzzleActivateNearby", nullptr};

bool Owns(const char* id) {
  for (const char* const* p = kOwned; *p != nullptr; ++p) {
    if (std::strcmp(id, *p) == 0) return true;
  }
  return false;
}

bool SetValue(const char* id, double value, std::string* error) {
  if (!std::isfinite(value)) {
    if (error != nullptr) *error = "解密参数必须是有限数";
    return false;
  }
  if (std::strcmp(id, "world.autoPuzzle") == 0) {
    const bool on = value != 0.0;
    if (on && !SolveReady()) {
      if (error != nullptr) *error = Reason(id);
      return false;
    }
    g.automatic = on;
    if (!on) g.pending = {};
    LogAction("world.autoPuzzle", "[Kibo] puzzle: 靠近自动解密 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "world.puzzleClaimRewards") == 0) {
    const bool on = value != 0.0;
    if (on && !ClaimReady()) {
      if (error != nullptr) *error = ClaimReason();
      return false;
    }
    g.claim_rewards = on;
    LogAction("world.puzzleClaimRewards", "[Kibo] puzzle: 自动领奖 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "world.puzzleRange") == 0) {
    g.range = value < 5.0 ? 5.0 : (value > 200.0 ? 200.0 : value);
    return true;
  }
  if (std::strcmp(id, "world.puzzleDelay") == 0) {
    g.delay = value < 0.2 ? 0.2 : (value > 8.0 ? 8.0 : value);
    return true;
  }
  if (std::strcmp(id, "world.puzzleId") == 0) {
    if (value < 0 || value > 2147483647.0 || std::floor(value) != value) {
      if (error != nullptr) *error = "玩法 ID 超出 Int32 范围";
      return false;
    }
    g.selected_id = static_cast<int32_t>(value);
    return true;
  }
  if (std::strcmp(id, "world.puzzleWorldmapId") == 0) {
    if (value < 0 || value > 2147483647.0 || std::floor(value) != value) {
      if (error != nullptr) *error = "地图对象 ID 超出 Int32 范围";
      return false;
    }
    g.selected_worldmap = static_cast<int32_t>(value);
    return true;
  }
  if (error != nullptr) *error = "未知解密设置";
  return false;
}

bool Action(const char* id, std::string* error) {
  if (std::strcmp(id, "world.puzzleCancel") == 0) {
    g.pending = {};
    LogAction("world.puzzleCancel", "[Kibo] puzzle: 已取消待结算");
    return true;
  }
  if (std::strcmp(id, "world.puzzleClearAttempts") == 0) {
    g.attempted.clear();
    LogAction("world.puzzleClearAttempts", "[Kibo] puzzle: 已重置跳过列表");
    return true;
  }
  if (!SolveReady()) {
    if (error != nullptr) *error = Reason(id);
    return false;
  }
  if (Blocked()) {
    if (error != nullptr) *error = "加载/剧情/副本任务中，解密不可用";
    return false;
  }
  void* mgr_fn = kPlayableMgr.Get();
  void* manager = mgr_fn != nullptr ? CallStatic<void*>(mgr_fn) : nullptr;
  if (manager == nullptr) {
    if (error != nullptr) *error = "玩法管理器未就绪";
    return false;
  }
  const uint64_t now = NowMs();
  if (std::strcmp(id, "world.puzzleSolve") == 0) {
    const bool ok = Select(manager, true, 0, now, false, error);
    if (ok) LogAction("world.puzzleSolve", "[Kibo] puzzle: 一键解密附近已发起");
    return ok;
  }
  if (std::strcmp(id, "world.puzzleSolveWorldmap") == 0) {
    const bool ok = Select(manager, true, g.selected_worldmap, now, true, error);
    if (ok) LogAction("world.puzzleSolveWorldmap", "[Kibo] puzzle: 结算地图对象 %d", g.selected_worldmap);
    return ok;
  }
  if (std::strcmp(id, "world.puzzleSolveId") == 0) {
    if (g.selected_id <= 0) {
      if (error != nullptr) *error = "请先填写正数的玩法 ID";
      return false;
    }
    if (g.pending.phase != 0) {
      if (error != nullptr) *error = "上一个解密还在结算";
      return false;
    }
    void* unit = Call<void*>(kGetUnit.Get(), manager, g.selected_id);
    if (unit == nullptr) {
      if (error != nullptr) *error = "该玩法 ID 当前不存在";
      return false;
    }
    if (!IsWorldmapReason(unit)) {
      if (error != nullptr) *error = "该玩法不是大世界玩法（createReason!=Worldmap）";
      return false;
    }
    const bool ok = StartUnit(manager, unit, true, now, error);
    if (ok) LogAction("world.puzzleSolveId", "[Kibo] puzzle: 结算玩法 %d 已发起", g.selected_id);
    return ok;
  }
  if (std::strcmp(id, "world.puzzleClaimNearby") == 0) {
    if (!ClaimReady()) {
      if (error != nullptr) *error = ClaimReason();
      return false;
    }
    Vec3 player{};
    if (!PlayerPosition(&player, nullptr)) {
      if (error != nullptr) *error = "读不到玩家坐标";
      return false;
    }
    const double r2 = g.range * g.range;
    std::vector<void*> units;
    CollectUnits(manager, &units);
    for (void* unit : units) {
      if (unit == nullptr || !IsWorldmapReason(unit)) continue;
      Unit info;
      if (!ReadUnit(manager, unit, &info) || !Eligible(info)) continue;
      const double dx = info.pos.x - player.x;
      const double dy = info.pos.y - player.y;
      const double dz = info.pos.z - player.z;
      if (dx * dx + dy * dy + dz * dz > r2) continue;
      if (ClaimUnit(unit, now)) return true;
    }
    if (error != nullptr) *error = "范围内没有可领奖的玩法";
    return false;
  }
  if (std::strcmp(id, "world.puzzleActivateNearby") == 0) {
    if (!ActivateReady()) {
      if (error != nullptr) *error = "机关激活名字未就绪（MapService/EntityManager/RelativeTransform）";
      return false;
    }
    Vec3 player{};
    if (!PlayerPosition(&player, nullptr)) {
      if (error != nullptr) *error = "读不到玩家坐标";
      return false;
    }
    if (!ActivateNearby(player)) {
      if (error != nullptr) *error = "附近没有可激活的机关";
      return false;
    }
    return true;
  }
  if (std::strcmp(id, "world.puzzleList") == 0) {
    std::vector<void*> units;
    CollectUnits(manager, &units);
    Vec3 player{};
    const bool have_player = PlayerPosition(&player, nullptr);
    struct Row {
      int32_t id;
      int32_t worldmap;
      double distance;
      bool running;
      bool finished;
      bool claimed;
    };
    std::vector<Row> rows;
    for (void* unit : units) {
      if (unit == nullptr || !IsWorldmapReason(unit)) continue;
      Unit info;
      if (!ReadUnit(manager, unit, &info) || !Eligible(info)) continue;
      double distance = 0.0;
      if (have_player) {
        const double dx = info.pos.x - player.x;
        const double dy = info.pos.y - player.y;
        const double dz = info.pos.z - player.z;
        distance = std::sqrt(dx * dx + dy * dy + dz * dz);
      }
      if (!info.running && distance > g.range) continue;
      rows.push_back({info.id, info.worldmap, distance, info.running, info.finished, info.claimed});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
      if (a.running != b.running) return a.running;
      return a.distance < b.distance;
    });
    if (rows.empty()) {
      if (error != nullptr) *error = "附近没有符合条件的解密玩法";
      return false;
    }
    std::string text;
    char line[160];
    for (const Row& r : rows) {
      std::snprintf(line, sizeof(line), "%d / map %d / %.1f m / %s\n", r.id, r.worldmap, r.distance,
                    r.claimed ? "已领奖" : r.finished ? "待领奖"
                    : r.running ? "进行中"
                                : "可开始");
      text += line;
    }
    SetLastMessage(text);
    LogAction("world.puzzleList", "[Kibo] puzzle: 附近玩法 %zu 个", rows.size());
    return true;
  }
  if (error != nullptr) *error = "未知解密动作";
  return false;
}

const char* ClaimReason() {
  if (!game::Ready()) return MissingMethodReason(kPlayableMgr);
  if (!kClaim.Ok()) return MissingMethodReason(kClaim);
  if (!kStatusReward.Ok()) return MissingMethodReason(kStatusReward);
  if (!kIntList.Ready()) return "缺少 List<int> 名字/布局";
  if (!api::Ready()) return "il2cpp API 未就绪（领奖需要 runtime_invoke 取 TDPlayable）";
  if (api::Get().object_new == nullptr || api::Get().array_new == nullptr) {
    return "缺少 il2cpp_object_new/array_new（领奖需要构造 List<int>）";
  }
  if (game::MethodInfo("Lens.Gameplay.Modules.Azur.PlayableUnit::get_Config", 0) == nullptr) {
    return "缺少 PlayableUnit.get_Config 的 MethodInfo";
  }
  return "领奖元数据未就绪";
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知解密控件";
  if (std::strcmp(id, "world.puzzleClaimNearby") == 0 ||
      std::strcmp(id, "world.puzzleClaimRewards") == 0) {
    if (!ClaimReady()) return ClaimReason();
  }
  if (std::strcmp(id, "world.puzzleActivateNearby") == 0 && !ActivateReady()) {
    return "机关激活名字未就绪（MapService/EntityManager/RelativeTransform）";
  }
  if (!game::Ready()) return MissingMethodReason(kPlayableMgr);
  if (!kPlayableMgr.Ok()) return MissingMethodReason(kPlayableMgr);
  if (!kGetUnit.Ok()) return MissingMethodReason(kGetUnit);
  if (!kRunning.Ok()) return MissingMethodReason(kRunning);
  if (!kUnitId.Ok()) return MissingMethodReason(kUnitId);
  if (!kUnitWorldmap.Ok()) return MissingMethodReason(kUnitWorldmap);
  if (!kUnitPos.Ok()) return MissingMethodReason(kUnitPos);
  if (!kUnitReason.Ok()) return MissingMethodReason(kUnitReason);
  if (!kUnitInitialized.Ok()) return MissingMethodReason(kUnitInitialized);
  if (!kCanStart.Ok()) return MissingMethodReason(kCanStart);
  if (!kIsFinish.Ok()) return MissingMethodReason(kIsFinish);
  if (!kHasFinished.Ok()) return MissingMethodReason(kHasFinished);
  if (!kClaimed.Ok()) return MissingMethodReason(kClaimed);
  if (!kHelperStart.Ok()) return MissingMethodReason(kHelperStart);
  if (!kFinish.Ok()) return MissingMethodReason(kFinish);
  if (!kUnitsCache.Get(nullptr)) return MissingFieldReason(kUnitsCache);
  if (!kUnitList.Ready() && !(kRunningIds.Ok() && kIntList.Ready())) {
    return "缺少 List 迭代名字（m_UnitsCache / runningPlayableIds）";
  }
  return "";
}

void Register() {
  bool (*core)() = [] { return SolveReady(); };
  RegFeature("world.puzzleSolve", core);
  RegFeature("world.puzzleList", core);
  RegFeature("world.puzzleClearAttempts", core);
  RegFeature("world.autoPuzzle", core);
  RegFeature("world.puzzleRange", core);
  RegFeature("world.puzzleDelay", core);
  RegFeature("world.puzzleCancel", core);
  RegFeature("world.puzzleId", core);
  RegFeature("world.puzzleSolveId", core);
  RegFeature("world.puzzleWorldmapId", core);
  RegFeature("world.puzzleSolveWorldmap", core);
  RegFeature("world.puzzleClaimRewards", [] { return ClaimReady(); });
  RegFeature("world.puzzleClaimNearby", [] { return ClaimReady(); });
  RegFeature("world.puzzleActivateNearby", [] { return ActivateReady(); });
}

bool Init(std::string* error) {
  if (!SolveReady()) {
    if (error != nullptr) *error = Reason("world.puzzleSolve");
    return false;
  }
  return true;
}

void Tick(uint64_t now_ms) {
  if (!SolveReady()) return;
  if (!g.automatic && g.pending.phase == 0) return;
  TickAt(now_ms);
}

// 菜单对 ID 类控件用输入框（文本下发）：解析成数字后走同一套 SetValue
bool SetText(const char* id, const char* text, std::string* error) {
  if (id == nullptr || text == nullptr) return false;
  if (std::strcmp(id, "world.puzzleId") != 0 && std::strcmp(id, "world.puzzleWorldmapId") != 0) {
    return false;
  }
  char* end = nullptr;
  const unsigned long long v = std::strtoull(text, &end, 10);
  if (end == text) {
    if (error != nullptr) *error = "ID 必须是十进制数字";
    return false;
  }
  return SetValue(id, static_cast<double>(v), error);
}

const Module kModule{Register, Init, Tick, Owns, SetValue, SetText, Action, Reason};

}  // namespace

const Module& PuzzleModule() { return kModule; }

}  // namespace world
}  // namespace kibo
