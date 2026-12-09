// 大世界收集 / 收集点传送 / 传送点保存（Collect）：
//   扫描全图收集点（宝箱/星瞳探索/采集物/奇波蛋/奇波/传送点/钓鱼特殊）、
//   按分类+关键词筛选后传送到最近的未访问目标、重置已访问；
//   另含 ui.collection.scan / ui.teleportPoints.save / ui.teleportPoints.refresh。
// 移植自 Kibo src/features/movement.cpp：
//   RefreshMap() / MapObjectName() / AppendCollectionCreatures() / CollectNext() /
//   Set(collectGroup|collectAvailable) / SetText(collectKeyword) / Action(collectNext|collectReset)
// 以及 src/menu_draw.inl 的三个 ui.* 命令（PC 由 application/game_snapshot 处理）。
//
// 名字依据（dump.cs @ com.manjuu.promilia，逐条用 tools/rvadb 核对参数个数/静态性/字段偏移）：
//   AzurWorld::get_Instance(0) 静态 / get_CurWorldId(0) / get_service(0) 静态
//   SceneService::get_inScene(0) / SceneService::map @0x18
//   MapService::GetObjectsIdByType(int,EWorldObjectType):List<int> /
//     IsObjectComplete(int):bool / IsObjectActive(int):bool /
//     GetDynamicData(int):WorldMapObjCfgData
//   TDWorldmapTable::GetData(int,int):TDWorldmap 静态 / TDWorldmap::get_Position/get_id/
//     get_cityId/get_spawnerId；WorldMapObjCfgData::worldMapId @0x0 / mapId @0x4 /
//     pos @0x8 / spawnerId @0x24
//   EntityManager::GetAllMonsters(0):List<EntityHandle>；EntityHandle::IsValid/get_entity；
//   Entity::data @0x18 -> BaseData::GetPosition(0):Vector3 / get_configName(0):string
//   UnityEngine 传送：common.hpp 的 PlayerPosition / GroundTeleport（PC world_map::GroundTeleport）
//
// EWorldObjectType（dump.cs @ Android 版）：分组沿用 PC movement.cpp 的 types[] 表：
//   宝箱1: ChestGold=35/ChestSilver=33/ChestIron=34/ChestWooden=32/Chest=30/PuzzleChestItem=18/
//          ChestEnemies=52
//   星瞳2: Oculus=37/Wumi=163/GuideNavigator=164/PuzzleItem=13/RepairItem=14/
//          PetPuzzleAttrItem=161/PetPuzzleTalkItem=162/Playable=101
//   采集3: Item=3/BreakableItem=12/PlayableBreakableItem=36
//   蛋4:   KiboEgg=31
//   奇波5: AffixBoss=53/KiboArea=500/FixedEnemies=50/RandomEnemies=51
//   传送6: TransferPointSmall=21/TransferPointSecondary=22/STP=24
//   钓鱼7: FishingPoint=309/WildBuffPoint=310/NestCoopPoint=311
//
// 与 PC 的差异（交付说明里逐项列出）：
//   1. 雷达/闪光奇波（PC game_snapshot Collection + PublishCollectionExtras）未移植：
//      Android 端没有对应快照服务；奇波只来自地图对象 + 在线怪物列表（无闪光标记）。
//   2. MapObjectName 的 spawner 名称表（TDWorldSpawnerTable::GetData 在泛型基类上，
//      本 so 的按类名查找不可达）退回 PC 自己的 fallback：类型名 + "#id"。
//   3. ui.teleportPoints.save/refresh 的 PC 版由桌面 App 管理 .\tp 文件；Android 端没有
//      该 UI 列表，改为把"当前坐标"追加到游戏 code_cache/kibo/tp-points.tsv，
//      refresh 重新计数并写 LastMessage（等后续菜单支持动态列表即可直接读这份文件）。
//   4. 收集点扫描结果缓存在内存（3s），不落盘。
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "features/world/common.hpp"

namespace kibo {
namespace world {
namespace {

// ---------------------------------------------------------------- 名字绑定
const char* const kWorldNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_Instance", nullptr};
const char* const kCityNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_CurWorldId", nullptr};
const char* const kServiceNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_service", nullptr};
const char* const kInSceneNames[] = {
    "Azur.Gameplay.World.Service.SceneService::get_inScene", nullptr};
const char* const kObjectsOfTypeNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::GetObjectsIdByType", nullptr};
const char* const kCompleteNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::IsObjectComplete", nullptr};
const char* const kActiveNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::IsObjectActive", nullptr};
const char* const kRowNames[] = {
    "Azur.Gameplay.Table.TDWorldmapTable::GetData", nullptr};
const char* const kRowIdNames[] = {"Azur.Gameplay.Table.TDWorldmap::get_id", nullptr};
const char* const kRowCityNames[] = {"Azur.Gameplay.Table.TDWorldmap::get_cityId", nullptr};
const char* const kRowPosNames[] = {
    "Azur.Gameplay.Table.TDWorldmap::get_Position", nullptr};
const char* const kRowSpawnerNames[] = {
    "Azur.Gameplay.Table.TDWorldmap::get_spawnerId", nullptr};
const char* const kDynamicNames[] = {
    "Azur.Gameplay.World.Service.Map.MapService::GetDynamicData", nullptr};
const char* const kMonstersNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllMonsters", nullptr};
const char* const kHandleValidNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid", nullptr};
const char* const kHandleEntityNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", nullptr};
const char* const kGetPositionNames[] = {
    "Lens.Gameplay.Modules.BigWorld.BaseData::GetPosition", nullptr};
const char* const kEntityIdNames[] = {
    "Lens.Gameplay.Modules.BigWorld.BaseData::get_entityId", nullptr};

// List<int>（GetObjectsIdByType 返回值；不同 RVA 表拼写都试一遍，与 puzzle.cpp 一致）。
const char* const kIntCountNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Count",
    "System.Collections.Generic.List`1<System.Int32>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kIntItemNames[] = {
    "System.Collections.Generic.List<System.Int32>::get_Item",
    "System.Collections.Generic.List`1<System.Int32>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};

MethodSlot kWorld{kWorldNames, 0};
MethodSlot kCity{kCityNames, 0};
MethodSlot kService{kServiceNames, 0};
MethodSlot kInScene{kInSceneNames, 0};
MethodSlot kObjectsOfType{kObjectsOfTypeNames, 2};
MethodSlot kComplete{kCompleteNames, 1};
MethodSlot kActive{kActiveNames, 1};
MethodSlot kRow{kRowNames, 2};
MethodSlot kRowId{kRowIdNames, 0};
MethodSlot kRowCity{kRowCityNames, 0};
MethodSlot kRowPos{kRowPosNames, 0};
MethodSlot kRowSpawner{kRowSpawnerNames, 0};
MethodSlot kDynamic{kDynamicNames, 1};
MethodSlot kMonsters{kMonstersNames, 0};
MethodSlot kHandleValid{kHandleValidNames, 0};
MethodSlot kHandleEntity{kHandleEntityNames, 0};
MethodSlot kGetPosition{kGetPositionNames, 0};
MethodSlot kEntityId{kEntityIdNames, 0};
ListApi kIntList{{kIntCountNames, 0}, {kIntItemNames, 1}, 4};  // List<int> 元素宽 4

FieldSlot kServiceMap{"Azur.Gameplay.World.Service.SceneService::map"};
FieldSlot kEntityData{"Lens.Gameplay.Modules.BigWorld.Entity::data"};
FieldSlot kDynWorldMapId{
    "Azur.Gameplay.Table.WorldMapObjCfgData::worldMapId"};
FieldSlot kDynMapId{"Azur.Gameplay.Table.WorldMapObjCfgData::mapId"};
FieldSlot kDynSpawner{"Azur.Gameplay.Table.WorldMapObjCfgData::spawnerId"};
FieldSlot kDynPos{"Azur.Gameplay.Table.WorldMapObjCfgData::pos"};

// EWorldObjectType（dump.cs @ com.manjuu.promilia；PC types[] 表逐项对应）。
struct TypeEntry {
  int32_t type;
  int group;
  const char* name;
};
const TypeEntry kTypes[] = {
    {35, 1, "ChestGold"},          {33, 1, "ChestSilver"},
    {34, 1, "ChestIron"},          {32, 1, "ChestWooden"},
    {30, 1, "Chest"},              {18, 1, "PuzzleChestItem"},
    {52, 1, "ChestEnemies"},       {37, 2, "Oculus"},
    {163, 2, "Wumi"},              {164, 2, "GuideNavigator"},
    {13, 2, "PuzzleItem"},         {14, 2, "RepairItem"},
    {161, 2, "PetPuzzleAttrItem"}, {162, 2, "PetPuzzleTalkItem"},
    {101, 2, "Playable"},          {3, 3, "Item"},
    {12, 3, "BreakableItem"},      {36, 3, "PlayableBreakableItem"},
    {31, 4, "KiboEgg"},            {53, 5, "AffixBoss"},
    {500, 5, "KiboArea"},          {50, 5, "FixedEnemies"},
    {51, 5, "RandomEnemies"},      {21, 6, "TransferPointSmall"},
    {22, 6, "TransferPointSecondary"}, {24, 6, "STP"},
    {309, 7, "FishingPoint"},      {310, 7, "WildBuffPoint"},
    {311, 7, "NestCoopPoint"},
};

struct MapMark {
  Vec3 position{};
  int group = 0;
  std::string label;
  int id = 0;
  bool complete = false;
  bool active = true;
};

struct State {
  std::vector<MapMark> marks;
  int world = 0;
  uint64_t next_map = 0;
  std::map<int, std::set<int>> visited;
  int group = 0;              // 0..7（0=全部）
  bool available_only = true; // 仅未收集/可采集
  std::string keyword;
} g;

constexpr uint64_t kMapRefreshMs = 3000;
constexpr unsigned kMaxMarksPerType = 20000;

bool MapReady() {
  return kWorld.Ok() && kCity.Ok() && kService.Ok() && kInScene.Ok() && kObjectsOfType.Ok() &&
         kComplete.Ok() && kActive.Ok() && kRow.Ok() && kRowId.Ok() && kRowCity.Ok() &&
         kRowPos.Ok() && kDynamic.Ok() && kIntList.Ready() && kServiceMap.Get(nullptr) &&
         kDynWorldMapId.Get(nullptr) && kDynMapId.Get(nullptr) && kDynPos.Get(nullptr);
}


// ---------------------------------------------------------------- 地图收集点扫描（PC RefreshMap）
const char* const kEntityCountNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Count",
    "System.Collections.Generic.List`1::get_Count", nullptr};
const char* const kEntityItemNames[] = {
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1<Lens.Gameplay.Modules.BigWorld.EntityHandle>::get_Item",
    "System.Collections.Generic.List`1::get_Item", nullptr};
ListApi kEntityList{{kEntityCountNames, 0}, {kEntityItemNames, 1}};

// PC MapObjectName() 的 fallback：类型名 + "#id"（spawner 名称表在泛型基类上不可按名解析）。
std::string MapObjectName(int spawner, int id, const char* fallback) {
  (void)spawner;
  std::string name = fallback != nullptr ? fallback : "Object";
  name += " #";
  name += std::to_string(id);
  return name;
}

// PC RefreshMap()：按 EWorldObjectType 逐类枚举，map.row 优先、map.dynamic 兜底。
bool RefreshMap(bool force, std::string* error) {
  if (!MapReady()) {
    if (error != nullptr) *error = "地图收集点名字未就绪（MapService/TDWorldmap/List<int>）";
    return false;
  }
  void* world = CallStatic<void*>(kWorld.Get());
  if (world == nullptr) {
    if (error != nullptr) *error = "AzurWorld 未激活";
    return false;
  }
  const int32_t city = Call<int32_t>(kCity.Get(), world);
  if (city <= 0) {
    if (error != nullptr) *error = "当前不在大世界（CurWorldId <= 0）";
    return false;
  }
  const uint64_t now = NowMs();
  if (!force && city == g.world && now < g.next_map) return true;
  void* service = CallStatic<void*>(kService.Get());
  if (service == nullptr) {
    if (error != nullptr) *error = "SceneService 未激活";
    return false;
  }
  if (!Call<bool>(kInScene.Get(), service)) {
    if (error != nullptr) *error = "当前不在大世界场景（inScene=false）";
    return false;
  }
  void* map = ReadObj(service, kServiceMap);
  if (map == nullptr) {
    if (error != nullptr) *error = "MapService 未激活（SceneService.map 为空）";
    return false;
  }
  std::vector<MapMark> found;
  std::unordered_set<int32_t> seen;
  void* objects_fn = kObjectsOfType.Get();
  void* complete_fn = kComplete.Get();
  void* active_fn = kActive.Get();
  void* row_fn = kRow.Get();
  void* dyn_fn = kDynamic.Get();
  for (const TypeEntry& entry : kTypes) {
    void* list = Call<void*>(objects_fn, map, city, entry.type);
    if (list == nullptr) continue;
    const int total = kIntList.Size(list);
    if (total < 0) continue;
    const int limit = total > static_cast<int>(kMaxMarksPerType) ? static_cast<int>(kMaxMarksPerType)
                                                                : total;
    for (int i = 0; i < limit; ++i) {
      const int32_t id = kIntList.AtI32(list, i);
      if (id <= 0 || !seen.insert(id).second) continue;
      const bool complete = Call<bool>(complete_fn, map, id);
      const bool active = Call<bool>(active_fn, map, id);
      Vec3 position{};
      int32_t spawner = 0;
      void* row = CallStatic<void*>(row_fn, id, city);
      if (row != nullptr && Call<int32_t>(kRowId.Get(), row) == id &&
          Call<int32_t>(kRowCity.Get(), row) == city) {
        position = Call<Vec3>(kRowPos.Get(), row);
        if (void* spawner_fn = kRowSpawner.Get()) spawner = Call<int32_t>(spawner_fn, row);
      } else {
        void* dynamic = Call<void*>(dyn_fn, map, id);
        if (dynamic == nullptr) continue;
        if (ReadI32(dynamic, kDynWorldMapId) != id || ReadI32(dynamic, kDynMapId) != city) continue;
        position = ReadVec3(dynamic, kDynPos);
        spawner = ReadI32(dynamic, kDynSpawner);
      }
      if (!Finite(position)) continue;
      MapMark mark;
      mark.position = position;
      mark.group = entry.group;
      mark.label = MapObjectName(spawner, id, entry.name);
      mark.id = id;
      mark.complete = complete;
      mark.active = active;
      found.push_back(std::move(mark));
      if (found.size() >= 100000) break;
    }
    if (found.size() >= 100000) break;
  }
  g.marks.swap(found);
  g.world = city;
  g.next_map = now + kMapRefreshMs;
  // 冷却字典不随世界切换清空（visited 按 world id 分开存）。
  if (g.visited.size() > 16) g.visited.clear();
  return true;
}

// PC AppendCollectionCreatures()：在线怪物（奇波/敌人）追加到候选；visited 用负 entityId。
void AppendCollectionCreatures(std::vector<MapMark>* out, const Vec3& player) {
  if (out == nullptr || !(kMonsters.Ok() && kHandleValid.Ok() && kHandleEntity.Ok() &&
                          kEntityData.Get(nullptr) && kGetPosition.Ok())) {
    return;
  }
  void* list = CallStatic<void*>(kMonsters.Get());
  if (list == nullptr) return;
  const int total = kEntityList.Size(list);
  if (total <= 0) return;
  const int limit = total > 20000 ? 20000 : total;
  const float r2 = 500.0f * 500.0f;  // PC 奇波候选没有硬距离上限，这里只排除明显越界
  for (int i = 0; i < limit && out->size() < 100000; ++i) {
    void* handle = kEntityList.At(list, i);
    if (handle == nullptr) continue;
    if (!Call<bool>(kHandleValid.Get(), handle)) continue;
    void* entity = Call<void*>(kHandleEntity.Get(), handle);
    if (entity == nullptr) continue;
    void* data = ReadObj(entity, kEntityData);
    if (data == nullptr) continue;
    Vec3 position = Call<Vec3>(kGetPosition.Get(), data);
    if (!Finite(position)) continue;
    const float dx = position.x - player.x;
    const float dy = position.y - player.y;
    const float dz = position.z - player.z;
    if (dx * dx + dy * dy + dz * dz > r2) continue;
    // PC data.name（BaseData.get_configName）是托管字符串，本 so 没有 UTF-16 -> UTF-8
    // 的通用转换；名称只用于筛选/日志，统一用 "奇波"（关键词"奇波"仍可命中）。
    const std::string name = "奇波";
    // PC 用 entityId 取负避免与地图 id 冲突（PC movement.cpp AppendCollectionCreatures）。
    void* entity_id_fn = kEntityId.Get();
    if (entity_id_fn == nullptr) return;
    const int32_t entity_id = Call<int32_t>(entity_id_fn, data);
    if (entity_id <= 0) continue;
    MapMark mark;
    mark.position = position;
    mark.group = 5;
    mark.label = name + " #" + std::to_string(entity_id);
    mark.id = -entity_id;
    mark.complete = false;
    mark.active = true;
    out->push_back(std::move(mark));
  }
}

std::string Lower(std::string value) {
  for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

bool Matches(const MapMark& mark, const std::string& needle) {
  if (g.available_only && (mark.complete || !mark.active)) return false;
  if (g.group != 0 && mark.group != g.group) return false;
  if (!needle.empty()) {
    if (Lower(mark.label).find(needle) == std::string::npos &&
        std::to_string(mark.id).find(needle) == std::string::npos) {
      return false;
    }
  }
  return true;
}

// PC CollectNext()：刷新 -> 候选 -> 过滤 -> 最近 -> 两段式地面传送 -> 标记 visited。
bool CollectNext(std::string* output, std::string* error) {
  if (!RefreshMap(true, error)) return false;
  Vec3 player{};
  if (!PlayerPosition(&player, error)) {
    if (error != nullptr && error->empty()) *error = "读不到玩家坐标";
    return false;
  }
  std::vector<MapMark> candidates = g.marks;
  if (g.group == 0 || g.group == 5) AppendCollectionCreatures(&candidates, player);
  const std::string needle = Lower(g.keyword);
  const std::set<int>& visited = g.visited[g.world];
  const MapMark* best = nullptr;
  float nearest = 0.0f;
  for (const MapMark& mark : candidates) {
    if (visited.count(mark.id) != 0) continue;
    if (!Matches(mark, needle)) continue;
    const float dx = mark.position.x - player.x;
    const float dy = mark.position.y - player.y;
    const float dz = mark.position.z - player.z;
    const float distance = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distance)) continue;
    if (best == nullptr || distance < nearest) {
      nearest = distance;
      best = &mark;
    }
  }
  if (best == nullptr) {
    if (error != nullptr) *error = "没有符合条件的未访问收集点（可放宽分类/关键词或重置已传）";
    return false;
  }
  if (!GroundTeleport(best->position.x, best->position.y, best->position.z, true, 200.0, error)) {
    if (error != nullptr && error->empty()) *error = "两段式地面传送未发起";
    return false;
  }
  g.visited[g.world].insert(best->id);
  if (output != nullptr) {
    *output = best->label + " (" + std::to_string(best->id) + ")";
  }
  return true;
}

// ---------------------------------------------------------------- 传送点文件（ui.teleportPoints.*）
std::string PackageName() {
  FILE* f = std::fopen("/proc/self/cmdline", "rb");
  if (f == nullptr) return std::string();
  char buf[256] = {0};
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  if (n == 0) return std::string();
  std::string s(buf, n);
  const size_t colon = s.find(':');
  if (colon != std::string::npos) s.resize(colon);
  return s;
}

std::string TpFilePath() {
  const std::string pkg = PackageName();
  if (pkg.empty()) return std::string();
  return "/data/user/0/" + pkg + "/code_cache/kibo/tp-points.tsv";
}

bool EnsureTpDir() {
  const std::string pkg = PackageName();
  if (pkg.empty()) return false;
  const std::string dir = "/data/user/0/" + pkg + "/code_cache/kibo";
  const std::string cmd = "mkdir -p '" + dir + "' 2>/dev/null";
  return std::system(cmd.c_str()) == 0;
}

unsigned CountTpLines(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return 0;
  unsigned lines = 0;
  int c = 0;
  while ((c = std::fgetc(f)) != EOF) {
    if (c == '\n') ++lines;
  }
  std::fclose(f);
  return lines;
}


// ---------------------------------------------------------------- 模块接口
bool Owns(const char* id) {
  static const char* const kIds[] = {
      "movement.collectNext",   "movement.collectReset",  "movement.collectAvailable",
      "movement.collectGroup",  "movement.collectKeyword", "ui.collection.scan",
      "ui.teleportPoints.save", "ui.teleportPoints.refresh", nullptr};
  for (const char* const* p = kIds; *p != nullptr; ++p) {
    if (std::strcmp(id, *p) == 0) return true;
  }
  return false;
}

const char* KeyOf(const char* id) {
  if (id == nullptr) return "";
  const char* dot = std::strrchr(id, '.');
  return dot != nullptr ? dot + 1 : id;
}

bool Available(const char* id) {
  // ui.teleportPoints.* 是本地文件操作：保存按钮需要读玩家坐标（Action 里校验），
  // 刷新只是本地文件统计，不依赖地图元数据。
  if (std::strncmp(id, "ui.teleportPoints.", 18) == 0) return true;
  return MapReady();
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知收集控件";
  if (!game::Ready()) return "RVA 名字表未就绪（等 native/src/names）";
  if (!MapReady()) {
    if (!kWorld.Ok()) return MissingMethodReason(kWorld);
    if (!kCity.Ok()) return MissingMethodReason(kCity);
    if (!kService.Ok()) return MissingMethodReason(kService);
    if (!kInScene.Ok()) return MissingMethodReason(kInScene);
    if (!kObjectsOfType.Ok()) return MissingMethodReason(kObjectsOfType);
    if (!kComplete.Ok()) return MissingMethodReason(kComplete);
    if (!kActive.Ok()) return MissingMethodReason(kActive);
    if (!kRow.Ok()) return MissingMethodReason(kRow);
    if (!kRowId.Ok()) return MissingMethodReason(kRowId);
    if (!kRowCity.Ok()) return MissingMethodReason(kRowCity);
    if (!kRowPos.Ok()) return MissingMethodReason(kRowPos);
    if (!kDynamic.Ok()) return MissingMethodReason(kDynamic);
    if (!kServiceMap.Get(nullptr)) return MissingFieldReason(kServiceMap);
    if (!kDynWorldMapId.Get(nullptr)) return MissingFieldReason(kDynWorldMapId);
    if (!kDynMapId.Get(nullptr)) return MissingFieldReason(kDynMapId);
    if (!kDynPos.Get(nullptr)) return MissingFieldReason(kDynPos);
    return "List<int> 名字未就绪（GetObjectsIdByType 返回值）";
  }
  // 传送依赖 world/teleport 模块的两段式地面传送；名字缺失时在 Action 里给出具体错误。
  return "";
}

bool SetValue(const char* id, double value, std::string* error) {
  if (!std::isfinite(value)) {
    if (error != nullptr) *error = "收集参数必须是有限数";
    return false;
  }
  const char* key = KeyOf(id);
  if (std::strcmp(key, "collectAvailable") == 0) {
    g.available_only = value != 0.0;
    LogAction(id, "[Kibo] collect: 仅显示未收集/可采集 %s", g.available_only ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(key, "collectGroup") == 0) {
    if (value < 0.0 || value > 7.0 || value != std::floor(value)) {
      if (error != nullptr) *error = "收集分类必须是 0..7 的整数";
      return false;
    }
    g.group = static_cast<int>(value);
    LogAction(id, "[Kibo] collect: 收集分类 = %d", g.group);
    return true;
  }
  if (error != nullptr) *error = "未知收集控件";
  return false;
}

bool SetText(const char* id, const char* text, std::string* error) {
  if (std::strcmp(KeyOf(id), "collectKeyword") != 0) {
    if (error != nullptr) *error = "未知收集文本控件";
    return false;
  }
  const std::string value = text != nullptr ? text : "";
  if (value.size() > 255) {
    if (error != nullptr) *error = "筛选关键词过长（最多 255 字节）";
    return false;
  }
  g.keyword = value;
  LogAction(id, "[Kibo] collect: 筛选关键词 = \"%s\"", g.keyword.c_str());
  return true;
}

// ui.teleportPoints.save：把当前坐标追加到 code_cache/kibo/tp-points.tsv。
bool SaveTeleportPoint(std::string* error) {
  Vec3 player{};
  if (!PlayerPosition(&player, error)) {
    if (error != nullptr && error->empty()) *error = "读不到玩家坐标";
    return false;
  }
  if (!EnsureTpDir()) {
    if (error != nullptr) *error = "无法创建 tp 目录（code_cache/kibo）";
    return false;
  }
  const std::string path = TpFilePath();
  if (path.empty()) {
    if (error != nullptr) *error = "无法确定游戏包名（/proc/self/cmdline）";
    return false;
  }
  const unsigned index = CountTpLines(path) + 1;
  // 世界 id（PC 记录 scene；这里用 AzurWorld.CurWorldId）。
  int32_t world = 0;
  if (void* world_fn = kWorld.Get()) {
    if (void* instance = CallStatic<void*>(world_fn)) {
      world = Call<int32_t>(kCity.Get(), instance);
    }
  }
  FILE* f = std::fopen(path.c_str(), "ab");
  if (f == nullptr) {
    if (error != nullptr) *error = "无法写入 tp-points.tsv";
    return false;
  }
  std::fprintf(f, "%d\tpoint-%u\t%.3f\t%.3f\t%.3f\n", world, index,
               static_cast<double>(player.x), static_cast<double>(player.y),
               static_cast<double>(player.z));
  std::fclose(f);
  SetLastMessage("已保存传送点 point-" + std::to_string(index) + "（共 " +
                 std::to_string(index) + " 个）");
  LogAction("collect.tp.save", "[Kibo] collect: 保存传送点 #%u world=%d", index, world);
  LOGI("[Kibo] collect: 保存传送点 #%u world=%d at %.1f,%.1f,%.1f", index, world,
       static_cast<double>(player.x), static_cast<double>(player.y),
       static_cast<double>(player.z));
  return true;
}

bool RefreshTeleportPoints(std::string* error) {
  const std::string path = TpFilePath();
  if (path.empty()) {
    if (error != nullptr) *error = "无法确定游戏包名（/proc/self/cmdline）";
    return false;
  }
  const unsigned lines = CountTpLines(path);
  SetLastMessage("传送点已刷新：共 " + std::to_string(lines) + " 个");
  LogAction("collect.tp.refresh", "[Kibo] collect: 传送点刷新，共 %u 个", lines);
  LOGI("[Kibo] collect: 传送点刷新，共 %u 个", lines);
  return true;
}

// ui.collection.scan：强制重扫全图并汇报总数/可收集/当前筛选。
bool ScanCollection(std::string* error) {
  if (!RefreshMap(true, error)) return false;
  unsigned available = 0;
  unsigned filtered = 0;
  const std::string needle = Lower(g.keyword);
  for (const MapMark& mark : g.marks) {
    if (!mark.complete && mark.active) ++available;
    if (Matches(mark, needle)) ++filtered;  // Matches 用当前分类/关键词/可用筛选
  }
  SetLastMessage("全图共 " + std::to_string(g.marks.size()) + " 个点位 · 可收集 " +
                 std::to_string(available) + " 个 · 当前筛选 " + std::to_string(filtered) +
                 " 个（支持连续瞬移下一目标）");
  LogAction("collect.scan", "[Kibo] collect: 扫描完成 total=%zu available=%u filtered=%u",
            g.marks.size(), available, filtered);
  LOGI("[Kibo] collect: 扫描完成 total=%zu available=%u filtered=%u world=%d", g.marks.size(),
       available, filtered, g.world);
  return true;
}

bool Action(const char* id, std::string* error) {
  const char* key = KeyOf(id);
  std::string output;
  if (std::strcmp(key, "collectNext") == 0) {
    if (!CollectNext(&output, error)) return false;
    SetLastMessage("已传送到收集点 " + output);
    LogAction(id, "[Kibo] collect: 传送到 %s", output.c_str());
    LOGI("[Kibo] collect: 传送到收集点 %s", output.c_str());
    return true;
  }
  if (std::strcmp(key, "collectReset") == 0) {
    if (g.world > 0) g.visited[g.world].clear();
    g.next_map = 0;
    SetLastMessage("已重置已传收集点（当前地图）");
    LogAction(id, "[Kibo] collect: 重置已传列表 world=%d", g.world);
    LOGI("[Kibo] collect: 重置已传列表 world=%d", g.world);
    return true;
  }
  if (std::strcmp(key, "scan") == 0 && std::strcmp(id, "ui.collection.scan") == 0) {
    return ScanCollection(error);
  }
  if (std::strcmp(id, "ui.teleportPoints.save") == 0) return SaveTeleportPoint(error);
  if (std::strcmp(id, "ui.teleportPoints.refresh") == 0) return RefreshTeleportPoints(error);
  if (error != nullptr) *error = "未知收集动作";
  return false;
}

void RegisterFeatures() {
  bool (*map_ready)() = [] { return MapReady(); };
  RegFeature("movement.collectNext", map_ready);
  RegFeature("movement.collectReset", map_ready);
  RegFeature("movement.collectAvailable", map_ready);
  RegFeature("movement.collectGroup", map_ready);
  RegFeature("movement.collectKeyword", map_ready);
  RegFeature("ui.collection.scan", map_ready);
  RegFeature("ui.teleportPoints.save", [] { return game::Ready(); });
  RegFeature("ui.teleportPoints.refresh", [] { return true; });
}

bool Init(std::string* error) {
  if (!MapReady()) {
    if (error != nullptr) *error = Reason("movement.collectNext");
    return false;
  }
  return true;
}

const Module kModule{RegisterFeatures, Init, nullptr, Owns, SetValue, SetText, Action, Reason};

}  // namespace

const Module& CollectModule() { return kModule; }

}  // namespace world
}  // namespace kibo

