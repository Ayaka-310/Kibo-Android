// 传送（Teleport）：坐标传送 / 读坐标 / 贴地 / 两段式地面传送。
// 移植自 Kibo：
//   src/features/movement.cpp  Position() / ManualDestination() / Teleport() /
//                              GetPosition() / TeleportToGround() / Action(teleport|readPosition)
//   src/features/world_map.cpp HeightHint() / Surface() / Collision() / Sample() /
//                              Landing() / GroundTeleport() / CancelTransfer() / Tick()
//
// 名字依据（dump.cs @ com.manjuu.promilia，逐条用 tools/rvadb 核对过参数个数/类型/静态性）：
//   EntityManager::get_ControllingEntity(0) 静态 -> EntityHandle
//   EntityHandle::IsValid(0) / get_entity(0)
//   AliveEntity::get_characterMovement(0)
//   CharacterMovement::get_position(0) / SetPosition(Vector3,bool) / set_velocity(Vector3) /
//                     ClearAccumulatedForces(0) / get_interpolation(0) / set_interpolation(1)
//   AzurWorld::get_positionMgr(0) 静态 -> PositionManager::Set(EPosLedgerSource,Vector3)
//   BaseData::SetPosition(Vector3)
//   NavMeshManager::SamplePosition(Vector3,ref Vector3,float,int) 静态
//   NavMeshManager::VerticalSamplePosition(Vector3,ref Vector3,int,int,float) 静态
//   NavMeshManager::VerticalSamplePositionNavmesh(Vector3,float,ref Vector3) 静态
//   NavMeshManager::AlignCollisionPosition(Vector3,int) -> Vector3 静态
//   WorldSceneManager::GetPositionHeightIgnoreWaterDepth(Vector3) -> float 静态
//   WorldSceneManager::FindNearestNavGroundPoint(Vector3,ref Vector3,float,float) 静态
//
// 与 PC 的差异（风险点在交付说明里列出）：
//   1. 没有 hook MyPlayerPositionComponent.PlayerToOutStuck 来抑制客户端回拉
//      （PC world_map.cpp AcquireChecks/RestoreChecks）：两段式传送改为每帧 Move(hold)
//      与回拉对抗，落地后仍可能被拉回一次。
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include "features/world/common.hpp"

namespace kibo {
namespace world {
namespace {

// ---------------------------------------------------------------- 名字绑定
const char* const kControllingNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity", nullptr};
const char* const kHandleValidNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid", nullptr};
const char* const kHandleEntityNames[] = {
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", nullptr};
const char* const kMovementNames[] = {
    "Lens.Gameplay.Modules.BigWorld.AliveEntity::get_characterMovement", nullptr};
const char* const kGetPositionNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_position", nullptr};
const char* const kSetPositionNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::SetPosition", nullptr};
const char* const kSetVelocityNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_velocity", nullptr};
const char* const kClearForcesNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::ClearAccumulatedForces",
    nullptr};
const char* const kGetInterpNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_interpolation",
    nullptr};
const char* const kSetInterpNames[] = {
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_interpolation",
    nullptr};
const char* const kPositionMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_positionMgr", nullptr};
const char* const kPosSetNames[] = {
    "Azur.Gameplay.PlayerModule.PositionManager::Set", nullptr};
const char* const kBaseDataSetPosNames[] = {
    "Lens.Gameplay.Modules.BigWorld.BaseData::SetPosition", nullptr};
const char* const kSampleNames[] = {
    "Lens.Gameplay.Modules.BigWorld.NavMeshManager::SamplePosition", nullptr};
const char* const kVerticalNames[] = {
    "Lens.Gameplay.Modules.BigWorld.NavMeshManager::VerticalSamplePosition", nullptr};
const char* const kVerticalNavNames[] = {
    "Lens.Gameplay.Modules.BigWorld.NavMeshManager::VerticalSamplePositionNavmesh", nullptr};
const char* const kAlignNames[] = {
    "Lens.Gameplay.Modules.BigWorld.NavMeshManager::AlignCollisionPosition", nullptr};
const char* const kSceneHeightNames[] = {
    "Lens.Gameplay.Managers.WorldScene.WorldSceneManager::GetPositionHeightIgnoreWaterDepth",
    nullptr};
const char* const kNearestNavNames[] = {
    "Lens.Gameplay.Managers.WorldScene.WorldSceneManager::FindNearestNavGroundPoint", nullptr};
const char* const kProxyNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_proxyCenter", nullptr};
const char* const kCurWorldNames[] = {
    "Azur.Gameplay.World.Proxy.ProxyManager::get_curWorldId", nullptr};

MethodSlot kControlling{kControllingNames, 0};
MethodSlot kHandleValid{kHandleValidNames, 0};
MethodSlot kHandleEntity{kHandleEntityNames, 0};
MethodSlot kMovement{kMovementNames, 0};
MethodSlot kGetPosition{kGetPositionNames, 0};
MethodSlot kSetPosition{kSetPositionNames, 2};
MethodSlot kSetVelocity{kSetVelocityNames, 1};
MethodSlot kClearForces{kClearForcesNames, 0};
MethodSlot kGetInterp{kGetInterpNames, 0};
MethodSlot kSetInterp{kSetInterpNames, 1};
MethodSlot kPositionMgr{kPositionMgrNames, 0};
MethodSlot kPosSet{kPosSetNames, 2};
MethodSlot kBaseDataSetPos{kBaseDataSetPosNames, 1};
MethodSlot kSample{kSampleNames, 4};
MethodSlot kVertical{kVerticalNames, 5};
MethodSlot kVerticalNav{kVerticalNavNames, 3};
MethodSlot kAlign{kAlignNames, 2};
MethodSlot kSceneHeight{kSceneHeightNames, 1};
MethodSlot kNearestNav{kNearestNavNames, 4};
MethodSlot kProxy{kProxyNames, 0};
MethodSlot kCurWorld{kCurWorldNames, 0};

FieldSlot kEntityData{"Lens.Gameplay.Modules.BigWorld.Entity::data"};

constexpr uint32_t kPosLedgerLiveControlling = 128;  // EPosLedgerSource.LiveControlling
// map.collisionMask（Kibo il2cpp.compatibility.profile.json 的 integers 段：
// Windows/Android 同版本实测值；换版本要重跑 profile）。
constexpr int32_t kCollisionMask = 2101249;
constexpr float kMaxCoord = 50000.0f;   // world_map.cpp GroundTeleport 的合法范围
constexpr float kMaxHeight = 5000.0f;
constexpr uint64_t kGroundTimeoutMs = 3500;

struct State {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  bool snap = true;  // movement.tpSnapGround 默认 true（PC movement.cpp）
} g;

// PC world_map.cpp transfer 状态（去掉 hook 相关字段）。
struct Transfer {
  bool active = false;
  bool has_height = false;
  Vec3 target{};
  Vec3 hold{};
  float search_height = 200.0f;
  uint64_t started = 0;
  unsigned frame = 0;
  int world = 0;
};
Transfer g_transfer;

bool CoreReady() {
  return kControlling.Ok() && kHandleValid.Ok() && kHandleEntity.Ok() && kMovement.Ok() &&
         kGetPosition.Ok() && kSetPosition.Ok();
}
bool GroundReady() {
  return CoreReady() && kPositionMgr.Ok() && kPosSet.Ok() && kBaseDataSetPos.Ok() &&
         kEntityData.Get(nullptr);
}

bool AcquirePlayer(void** movement, void** data, std::string* error) {
  void* fn = kControlling.Get();
  if (fn == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kControlling);
    return false;
  }
  void* handle = CallStatic<void*>(fn);
  if (handle == nullptr) {
    if (error != nullptr) *error = "当前没有控制中的角色（未进世界/加载中）";
    return false;
  }
  void* valid = kHandleValid.Get();
  if (valid == nullptr || !Call<bool>(valid, handle)) {
    if (error != nullptr) *error = "控制中的角色句柄无效";
    return false;
  }
  void* entity_fn = kHandleEntity.Get();
  if (entity_fn == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kHandleEntity);
    return false;
  }
  void* entity = Call<void*>(entity_fn, handle);
  if (entity == nullptr) {
    if (error != nullptr) *error = "控制中的角色实体为空";
    return false;
  }
  void* move_fn = kMovement.Get();
  if (move_fn == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kMovement);
    return false;
  }
  void* move = Call<void*>(move_fn, entity);
  if (move == nullptr) {
    if (error != nullptr) *error = "角色没有 CharacterMovement（等进入大世界）";
    return false;
  }
  if (movement != nullptr) *movement = move;
  if (data != nullptr) *data = ReadObj(entity, kEntityData);
  return true;
}

int CurrentWorld() {
  if (void* proxy_fn = kProxy.Get()) {
    if (void* proxy = CallStatic<void*>(proxy_fn)) {
      if (void* id_fn = kCurWorld.Get()) return Call<int32_t>(id_fn, proxy);
    }
  }
  return 0;
}

bool Finite3(const Vec3& v) { return Finite(v); }

// PC movement.cpp Position()：关插值 → 清速度/力 → SetPosition → PositionManager.Set(128)
// → BaseData.SetPosition → 恢复插值（成功/失败都恢复）。
bool Apply(const Vec3& target, std::string* error) {
  if (!Finite3(target)) {
    if (error != nullptr) *error = "坐标必须是有限数";
    return false;
  }
  void* movement = nullptr;
  void* data = nullptr;
  if (!AcquirePlayer(&movement, &data, error)) return false;
  if (data == nullptr) {
    // PC PlayerNow() 要求 data 与 movement 同时可用。
    if (error != nullptr) *error = "角色 BaseData 未就绪（等进入大世界）";
    return false;
  }
  void* set_pos = kSetPosition.Get();
  if (set_pos == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kSetPosition);
    return false;
  }
  void* manager_fn = kPositionMgr.Get();
  void* manager = manager_fn != nullptr ? CallStatic<void*>(manager_fn) : nullptr;
  if (manager == nullptr) {
    if (error != nullptr) {
      *error = manager_fn == nullptr ? MissingMethodReason(kPositionMgr) : "位置账本（PositionManager）未就绪";
    }
    return false;
  }
  void* pos_set = kPosSet.Get();
  if (pos_set == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kPosSet);
    return false;
  }

  bool interp_saved = false;
  int32_t old_interp = 0;
  void* get_interp = kGetInterp.Get();
  void* set_interp = kSetInterp.Get();
  if (get_interp != nullptr && set_interp != nullptr) {
    old_interp = Call<int32_t>(get_interp, movement);
    Call<void>(set_interp, movement, static_cast<int32_t>(0));
    interp_saved = true;
  }

  bool ok = true;
  if (void* v = kSetVelocity.Get()) {
    Call<void>(v, movement, Vec3{0.0f, 0.0f, 0.0f});
  } else {
    ok = false;
  }
  if (void* c = kClearForces.Get()) {
    Call<void>(c, movement);
  } else {
    ok = false;
  }
  if (ok) {
    Call<void>(set_pos, movement, target, false);
    Call<void>(pos_set, manager, kPosLedgerLiveControlling, target);
    if (void* ds = kBaseDataSetPos.Get()) {
      if (data != nullptr) Call<void>(ds, data, target);
    } else {
      ok = false;
    }
  }
  if (interp_saved) Call<void>(set_interp, movement, old_interp);
  if (!ok) {
    if (error != nullptr) *error = "缺少 CharacterMovement.set_velocity/ClearAccumulatedForces/BaseData.SetPosition";
    return false;
  }
  SetLastPosition(target);
  return true;
}

// PC movement.cpp ManualDestination()：snap 时先用配置 X/Z + 当前 Y 做 SamplePosition
// （半径 500），成功且 y 有限就用采样；否则从 当前 Y+300 起 VerticalSamplePosition
// （depth 20 / step 0.5）；都失败保留 {配置 X, 当前 Y, 配置 Z}。
Vec3 ManualDestination(const Vec3& configured, bool snap) {
  if (!snap) return configured;
  Vec3 current{};
  std::string ignored;
  if (!PlayerPosition(&current, &ignored) || !std::isfinite(current.y)) return configured;
  const float y = current.y;
  Vec3 origin{configured.x, y, configured.z};
  Vec3 sampled = origin;
  float radius = 500.0f;
  int32_t areas = -1;
  if (void* fn = kSample.Get()) {
    if (CallStatic<bool>(fn, origin, &sampled, radius, areas) && std::isfinite(sampled.y)) {
      return sampled;
    }
  }
  if (void* fn = kVertical.Get()) {
    origin.y += 300.0f;
    sampled = origin;
    int32_t depth = 20;
    float step = 0.5f;
    if (CallStatic<bool>(fn, origin, &sampled, areas, depth, step) && std::isfinite(sampled.y)) {
      return sampled;
    }
  }
  return Vec3{configured.x, y, configured.z};
}

// ---------------------------------------------------------------- 地面采样（world_map.cpp）
bool GroundValid(const Vec3& p, const Vec3& origin, float max_horizontal_squared = 400.0f) {
  if (!Finite3(p)) return false;
  if (p.y <= -500.0f || p.y >= 2000.0f) return false;
  const float dx = p.x - origin.x;
  const float dz = p.z - origin.z;
  return dx * dx + dz * dz < max_horizontal_squared;
}

// PC Collision()：短距离逐段 AlignCollisionPosition，否则 VerticalSamplePosition。
bool Collision(const Vec3& from, float bottom, Vec3* out) {
  if (from.y - bottom <= 0.1f) return false;
  if (void* align = kAlign.Get(); align != nullptr && from.y - bottom <= 14.0f) {
    for (float y = from.y; y > bottom; y -= 1.2f) {
      const Vec3 probe{from.x, y, from.z};
      const Vec3 result = CallStatic<Vec3>(align, probe, kCollisionMask);
      if (GroundValid(result, from, 256.0f) && result.y < y - 0.005f && result.y >= bottom) {
        *out = result;
        return true;
      }
    }
  }
  void* vertical = kVertical.Get();
  if (vertical == nullptr) return false;
  const int depth = std::clamp(static_cast<int>(std::ceil(from.y - bottom)), 2, 120);
  const float step = 0.5f;
  Vec3 result = from;
  int32_t area = -1;
  if (CallStatic<bool>(vertical, from, &result, area, depth, step) && GroundValid(result, from, 256.0f) &&
      result.y >= bottom && result.y < from.y - 0.005f) {
    *out = result;
    return true;
  }
  return false;
}

// PC Surface()：VerticalSamplePositionNavmesh → FindNearestNavGroundPoint → SamplePosition。
bool Surface(const Vec3& target, float search, bool hint_known, float hint, Vec3* out) {
  Vec3 origin{target.x, 0.0f, target.z};
  Vec3 result = target;
  if (void* nav = kVerticalNav.Get()) {
    if (CallStatic<bool>(nav, origin, search, &result) && GroundValid(result, target)) {
      *out = result;
      return true;
    }
  }
  origin = Vec3{target.x, hint_known ? hint : target.y, target.z};
  result = origin;
  if (void* nearest = kNearestNav.Get()) {
    float radius = 18.0f;
    float precision = 1.5f;
    if (CallStatic<bool>(nearest, origin, &result, radius, precision) && GroundValid(result, target)) {
      *out = result;
      return true;
    }
  }
  if (void* sample = kSample.Get()) {
    result = origin;
    int32_t all_areas = -1;
    if (CallStatic<bool>(sample, origin, &result, search, all_areas) && GroundValid(result, target)) {
      *out = result;
      return true;
    }
  }
  return false;
}

bool Sample(const Vec3& target, bool known_height, float search, bool require_collision, Vec3* out) {
  if (known_height) {
    if (Collision(target, target.y - 3.0f, out)) return true;
    if (!require_collision) {
      *out = target;
      return true;
    }
    return false;
  }
  float hint = 0.0f;
  const bool hinted = WorldHeightHint(target.x, target.z, &hint);
  Vec3 surface = target;
  if (Surface(target, search, hinted, hint, &surface)) {
    if (Collision(surface, surface.y - 2.4f, out)) return true;
    if (!require_collision) {
      *out = surface;
      return true;
    }
    return false;
  }
  if (hinted) {
    surface = Vec3{target.x, hint, target.z};
    if (Collision(surface, hint - 3.6f, out)) return true;
    if (!require_collision) {
      *out = surface;
      return true;
    }
    return false;
  }
  return Collision(target, target.y - 60.0f, out);
}

bool MoveTo(const Vec3& p, std::string* error) { return Apply(p, error); }

}  // namespace

// ---------------------------------------------------------------- 对外：采样与两段式传送
bool WorldHeightHint(float x, float z, float* out) {
  if (out == nullptr) return false;
  void* fn = kSceneHeight.Get();
  if (fn == nullptr) return false;
  const Vec3 origin{x, 0.0f, z};
  const float value = CallStatic<float>(fn, origin);
  if (!std::isfinite(value) || value <= -500.0f || value >= 2000.0f) return false;
  *out = value;
  return true;
}

bool WorldGroundSample(const Vec3& target, bool known_height, float search,
                       bool require_collision, Vec3* out) {
  if (out == nullptr) return false;
  if (!GroundReady()) return false;
  return Sample(target, known_height, search, require_collision, out);
}

Vec3 WorldGroundLanding(const Vec3& target, const Vec3& sampled, bool known_height, bool immediate) {
  if (known_height) {
    Vec3 result = target;
    result.y = (std::fabs(sampled.y - target.y) > 3.0f || sampled.y < target.y - 0.5f)
                   ? target.y + 0.55f
                   : sampled.y + 0.35f;
    return result;
  }
  Vec3 result = sampled;
  result.y += immediate ? 0.45f : 0.55f;
  return result;
}

bool GroundTransferPending() { return g_transfer.active; }

void GroundTeleportCancel() {
  g_transfer = Transfer{};
}

bool GroundTeleport(double x, double y, double z, bool has_height, double search_height,
                    std::string* error) {
  if (!GroundReady()) {
    if (error != nullptr) *error = "传送名字未就绪（CharacterMovement/PositionManager/NavMesh）";
    return false;
  }
  if (g_transfer.active) {
    if (error != nullptr) *error = "上一个地面传送还在等待落地";
    return false;
  }
  if (!std::isfinite(x) || !std::isfinite(z) || std::fabs(x) > kMaxCoord || std::fabs(z) > kMaxCoord) {
    if (error != nullptr) *error = "传送坐标超出合法范围（|x|,|z|<=50000）";
    return false;
  }
  if (!std::isfinite(y) || std::fabs(y) > kMaxHeight) has_height = false;
  Vec3 current{};
  std::string ignored;
  const bool have_current = PlayerPosition(&current, &ignored);
  const float height = has_height ? static_cast<float>(y)
                                  : (have_current && std::isfinite(current.y) ? current.y : static_cast<float>(y));
  const float search =
      (std::isfinite(search_height) && search_height > 1.0 && search_height < 2000.0)
          ? static_cast<float>(search_height)
          : 200.0f;
  Vec3 target{static_cast<float>(x), height, static_cast<float>(z)};
  Vec3 sampled = target;
  if (Sample(target, has_height, search, true, &sampled)) {
    const Vec3 landing = WorldGroundLanding(target, sampled, has_height, true);
    if (!MoveTo(landing, error)) return false;
    LogAction("world.ground.immediate", "[Kibo] world: 地面传送(直落) %.1f %.1f %.1f", landing.x,
              landing.y, landing.z);
    return true;
  }
  // 即时采样失败：先抬到空中保持，再逐帧试落地（PC GroundTeleport 的等待分支）。
  float hold = 0.0f;
  if (has_height) {
    hold = target.y + 1.2f;
  } else {
    float hint = 0.0f;
    const bool known = WorldHeightHint(target.x, target.z, &hint);
    Vec3 surface = target;
    if (Surface(target, search, known, hint, &surface)) {
      hold = surface.y + 3.0f;
    } else {
      hold = known ? hint + 25.0f : std::clamp(target.y + 40.0f, 80.0f, 180.0f);
    }
  }
  g_transfer.active = true;
  g_transfer.has_height = has_height;
  g_transfer.target = target;
  g_transfer.hold = Vec3{target.x, hold, target.z};
  g_transfer.search_height = search;
  g_transfer.started = NowMs();
  g_transfer.frame = 0;
  g_transfer.world = CurrentWorld();
  if (!MoveTo(g_transfer.hold, error)) {
    g_transfer = Transfer{};
    return false;
  }
  LogAction("world.ground.hold", "[Kibo] world: 地面传送进入等待落地（保持 %.1f,%.1f,%.1f）",
            g_transfer.hold.x, g_transfer.hold.y, g_transfer.hold.z);
  return true;
}

void GroundTeleportTick(uint64_t now_ms) {
  if (!g_transfer.active) return;
  if (!GroundReady()) {
    g_transfer = Transfer{};
    return;
  }
  const int world = CurrentWorld();
  if (world != 0 && g_transfer.world != 0 && world != g_transfer.world) {
    g_transfer = Transfer{};  // 切世界：放弃本次落地（PC 同样比对 world）
    return;
  }
  std::string ignored;
  Vec3 sampled = g_transfer.target;
  if (now_ms - g_transfer.started > kGroundTimeoutMs) {
    Vec3 probe = g_transfer.target;
    if (!g_transfer.has_height) probe.y = g_transfer.hold.y;
    if (Sample(probe, g_transfer.has_height, g_transfer.search_height, false, &sampled)) {
      if (g_transfer.has_height) sampled = g_transfer.target;
      sampled.y += 0.55f;
      MoveTo(sampled, &ignored);
      LogAction("world.ground.timeout", "[Kibo] world: 地面传送超时探测落点 %.1f %.1f %.1f",
                sampled.x, sampled.y, sampled.z);
    }
    g_transfer = Transfer{};
    return;
  }
  ++g_transfer.frame;
  if (g_transfer.frame % 3 == 0 &&
      Sample(g_transfer.target, g_transfer.has_height, g_transfer.search_height, true, &sampled)) {
    const Vec3 landing =
        WorldGroundLanding(g_transfer.target, sampled, g_transfer.has_height, false);
    MoveTo(landing, &ignored);
    LogAction("world.ground.landed", "[Kibo] world: 地面传送落地 %.1f %.1f %.1f", landing.x,
              landing.y, landing.z);
    g_transfer = Transfer{};
    return;
  }
  MoveTo(g_transfer.hold, &ignored);
}

// ---------------------------------------------------------------- 菜单
namespace {

bool Owns(const char* id) {
  return std::strcmp(id, "movement.teleportX") == 0 || std::strcmp(id, "movement.teleportY") == 0 ||
         std::strcmp(id, "movement.teleportZ") == 0 || std::strcmp(id, "movement.teleport") == 0 ||
         std::strcmp(id, "movement.readPosition") == 0 ||
         std::strcmp(id, "movement.tpSnapGround") == 0;
}

bool SetValue(const char* id, double value, std::string* error) {
  if (!std::isfinite(value) || std::fabs(value) > 3.4028234663852886e38) {
    if (error != nullptr) *error = "坐标超出 Single 范围";
    return false;
  }
  if (std::strcmp(id, "movement.teleportX") == 0) {
    g.x = value;
  } else if (std::strcmp(id, "movement.teleportY") == 0) {
    g.y = value;
  } else if (std::strcmp(id, "movement.teleportZ") == 0) {
    g.z = value;
  } else if (std::strcmp(id, "movement.tpSnapGround") == 0) {
    g.snap = value != 0.0;
  } else {
    if (error != nullptr) *error = "未知传送控件";
    return false;
  }
  return true;
}

namespace {
std::atomic<bool> g_pos_changed{false};
}

bool Action(const char* id, std::string* error) {
  if (std::strcmp(id, "movement.readPosition") == 0) {
    Vec3 p{};
    std::string e;
    if (!PlayerPosition(&p, &e)) {
      if (error != nullptr) *error = e;
      return false;
    }
    g.x = p.x;
    g.y = p.y;
    g.z = p.z;
    char text[160];
    std::snprintf(text, sizeof(text), "X %.3f  Y %.3f  Z %.3f", p.x, p.y, p.z);
    SetLastMessage(text);
    g_pos_changed.store(true);
    LogAction("movement.readPosition", "[Kibo] 读坐标: %s", text);
    return true;
  }
  if (std::strcmp(id, "movement.teleport") == 0) {
    if (!CoreReady()) {
      if (error != nullptr) *error = MissingMethodReason(kSetPosition);
      return false;
    }
    const Vec3 configured{static_cast<float>(g.x), static_cast<float>(g.y), static_cast<float>(g.z)};
    const Vec3 target = ManualDestination(configured, g.snap);
    if (!Apply(target, error)) return false;
    g.x = target.x;
    g.y = target.y;
    g.z = target.z;
    g_pos_changed.store(true);
    LogAction("movement.teleport", "[Kibo] 传送: %.1f %.1f %.1f (snap=%d)", target.x, target.y,
              target.z, g.snap ? 1 : 0);
    return true;
  }
  if (error != nullptr) *error = "未知传送动作";
  return false;
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知传送控件";
  if (!game::Ready()) return MissingMethodReason(kControlling);
  if (!kControlling.Ok()) return MissingMethodReason(kControlling);
  if (!kHandleValid.Ok()) return MissingMethodReason(kHandleValid);
  if (!kHandleEntity.Ok()) return MissingMethodReason(kHandleEntity);
  if (!kMovement.Ok()) return MissingMethodReason(kMovement);
  if (!kGetPosition.Ok()) return MissingMethodReason(kGetPosition);
  if (!kSetPosition.Ok()) return MissingMethodReason(kSetPosition);
  if (!kPositionMgr.Ok()) return MissingMethodReason(kPositionMgr);
  if (!kPosSet.Ok()) return MissingMethodReason(kPosSet);
  if (!kBaseDataSetPos.Ok()) return MissingMethodReason(kBaseDataSetPos);
  return "";
}

void Register() {
  // PC movement.cpp 的 teleport 组依赖 {controlling, entity.movement, movement.position,
  // movement.setPosition, world.position, position.set, data.position}，名字齐才可用。
  RegFeature("movement.teleportX", [] { return GroundReady(); });
  RegFeature("movement.teleportY", [] { return GroundReady(); });
  RegFeature("movement.teleportZ", [] { return GroundReady(); });
  RegFeature("movement.teleport", [] { return GroundReady(); });
  RegFeature("movement.readPosition", [] { return CoreReady(); });
  RegFeature("movement.tpSnapGround", [] { return GroundReady(); });
  // PC world.cpp 的 Available("groundTeleport")：大地图/雷达/收集传送入场券。
  // 本模块没有 hook 回拉抑制，因此只要名字齐就报告可用。
  RegFeature("groundTeleport", [] { return GroundReady(); });
}

bool Init(std::string* error) {
  if (!CoreReady()) {
    if (error != nullptr) *error = Reason("movement.teleport");
    return false;
  }
  return true;
}

void Tick(uint64_t now_ms) { (void)now_ms; }

const Module kModule{Register, Init, Tick, Owns, SetValue, nullptr, Action, Reason};

}  // namespace

// ---------------------------------------------------------------- 供其它模块复用
// 只在"读取坐标/传送"后回传一次，避免每 200ms status 覆盖用户手输的数值。
// 必须在匿名命名空间之外定义，否则是内部链接（so 里会留下未定义符号）。
bool ConsumeLastPosition(double* x, double* y, double* z) {
  if (!g_pos_changed.exchange(false)) return false;
  if (x != nullptr) *x = g.x;
  if (y != nullptr) *y = g.y;
  if (z != nullptr) *z = g.z;
  return true;
}

bool PlayerPosition(Vec3* out, std::string* error) {
  void* movement = nullptr;
  if (!AcquirePlayer(&movement, nullptr, error)) return false;
  void* fn = kGetPosition.Get();
  if (fn == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kGetPosition);
    return false;
  }
  const Vec3 p = Call<Vec3>(fn, movement);
  if (!Finite(p)) {
    if (error != nullptr) *error = "读取坐标失败（结果不是有限数）";
    return false;
  }
  if (out != nullptr) *out = p;
  SetLastPosition(p);
  return true;
}

bool TeleportTo(double x, double y, double z, std::string* error) {
  return Apply(Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}, error);
}

bool TeleportManual(double x, double y, double z, bool snap, std::string* error) {
  const Vec3 configured{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
  if (!Finite(configured)) {
    if (error != nullptr) *error = "坐标必须是有限数";
    return false;
  }
  return Apply(ManualDestination(configured, snap), error);
}

const Module& TeleportModule() { return kModule; }

}  // namespace world
}  // namespace kibo