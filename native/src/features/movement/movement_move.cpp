// 自由移动页（Kibo menu_draw.inl 第 2 页 / movement.cpp 的移动部分）
//   游戏速度：gameSpeed / gameMultiplier   ← ApplyTime / RestoreTime
//   移动速度：moveSpeed / moveMultiplier   ← ApplySpeed / RestoreSpeed
//   无限冲刺：infiniteSprint               ← EnableSprint + SprintTick + 三个 detour
//   自由飞行：freeMove / flightSpeed       ← EnterFlight / RestoreFlight / FlightTick / Position
//
// ABI 约定（与 PC 对齐）：
//   * 所有游戏方法调用都经 CallR / CallVoid：IL2CPP 方法体尾部恒有隐藏 MethodInfo*，
//     用 game::MethodInfoForPointer 反查真实 MethodInfo；实例方法第一个参数传 this。
//     值类型按值传（Vector2/Vector3 是 HFA，走 s0-s1 / s0-s2）。
//   * 字段偏移一律来自 Field("命名空间.类::字段")（PC 端 api->FindField 的等价物）；
//     字段查不到就不写，绝不猜偏移 / 拿对象头当字段。
//   * 每帧逻辑由 Present 帧的 movement::TickFrame(dt) 驱动，等价 PC 的 movement::Tick()。
//
// 安卓与 PC 的差异（只此三处，其余逐行照 PC）：
//   1) 输入源：PC 用 GetAsyncKeyState 读 WASD/Space/Ctrl；安卓按 jshook_ly_v10.js 接游戏
//      原生输入：hook InputManager.OnKeyEvent / OnAxisEvent（= 脚本里的 HookKey /
//      AddAxisListener 的派发点，见文件后半段），兜底轮询 InputManager.GetKeyCache 与
//      JoystickManager/LJoystick.Direction，最后才是手动 SetFlightInput。
//   2) 位置写入：除 PC 的 CharacterMovement.SetPosition/台账外，再按 jshook 同款调用
//      AliveEntity.SetPosition(pos, forceMovement=true) 做实体级落位，并清 PlayerData 摇杆轴。
//   3) 没有 GC 句柄 API：PC 的 Root 用 gchandle + <version> 判断保存对象是否还在；安卓改成
//      「对象头 klass 仍是进入飞行时记下的类 + 实体 Entity::data 仍指回同一个 data」双重校验，
//      校验不过就整批不写（宁可不还原，也不写野指针），并节流 log 一次。关闭时额外：摇杆轴
//      清零、MoveProperty.<Velocity> 再清零、插值残留在 None 时还原（PC 只在 Position/FlightTick 里做）。
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "features/movement/common.hpp"
#include "kibo/api.hpp"
#include "log.hpp"

namespace kibo {
namespace features {
namespace movement {
namespace move {
namespace {

// 前向声明：EnterFlight 失败回滚会调用（定义在本文件后半段）
// 返回 false = 保存的角色对象已失效（切角色/死亡回收），本次一个字节都没写回。
bool RestoreFlight();

// ---------------------------------------------------------------- 名字（Kibo BindRuntimeMetadata）
constexpr const char* kControlling = "Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity";
constexpr const char* kHandleValid = "Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid";
constexpr const char* kHandleEntity = "Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity";
constexpr const char* kEntityMovement = "Lens.Gameplay.Modules.BigWorld.AliveEntity::get_characterMovement";

constexpr const char* kMovementPosition =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_position";
constexpr const char* kMovementSetPosition =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::SetPosition";
constexpr const char* kMovementVelocity =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_velocity";
constexpr const char* kMovementClear =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::ClearAccumulatedForces";
constexpr const char* kMovementInterpGet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_interpolation";
constexpr const char* kMovementInterpSet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_interpolation";
constexpr const char* kMovementGroundGet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_constrainToGround";
constexpr const char* kMovementGroundSet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_constrainToGround";
constexpr const char* kMovementCollisionGet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_detectCollisions";
constexpr const char* kMovementCollisionSet =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::set_detectCollisions";
// 地面约束的原始字段：get_constrainToGround 是「_isConstrainedToGround && _unconstrainedTimer == 0」，
// 落地缓冲期里 getter 会返回 false（≠ 字段原值），setter 也只写 _isConstrainedToGround；
// PC 只用 getter/setter 恢复（会把 false 残留下来 = 关闭后不再贴地），安卓额外按字段精确还原。
constexpr const char* kMovementConstrainedField =
    "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::_isConstrainedToGround";

constexpr const char* kCharacterGetEnable =
    "Lens.Gameplay.Modules.BigWorld.CharacterControlProperty::get_enableMovement";
constexpr const char* kCharacterEnable =
    "Lens.Gameplay.Modules.BigWorld.CharacterControlProperty::EnableMovement";
constexpr const char* kCharacterGetGravity =
    "Lens.Gameplay.Modules.BigWorld.CharacterControlProperty::get_applyGravity";
constexpr const char* kCharacterGravity =
    "Lens.Gameplay.Modules.BigWorld.CharacterControlProperty::EnableGravity";
constexpr const char* kControlGravity =
    "Lens.Gameplay.Modules.BigWorld.ControlProperty::SetCanUseGravity";

constexpr const char* kDataGetCollision =
    "Lens.Gameplay.Modules.BigWorld.BaseData::get_CanBeCollisionChecked";
constexpr const char* kDataCollision =
    "Lens.Gameplay.Modules.BigWorld.BaseData::SetCanBeCollisionChecked";
constexpr const char* kDataPosition = "Lens.Gameplay.Modules.BigWorld.BaseData::SetPosition";

constexpr const char* kWorldPosition = "Lens.Gameplay.Modules.Azur.AzurWorld::get_positionMgr";
constexpr const char* kPositionSet = "Azur.Gameplay.PlayerModule.PositionManager::Set";

constexpr const char* kCameraMain = "UnityEngine.Camera::get_main";
constexpr const char* kComponentTransform = "UnityEngine.Component::get_transform";
constexpr const char* kTransformForward = "UnityEngine.Transform::get_forward";
constexpr const char* kTransformRight = "UnityEngine.Transform::get_right";

// PC 的 UnityAlive()（movement.cpp:129/178）：UnityEngine.Object.op_Implicit，对象被 Destroy 后
// 返回 false。名字缺失时本实现保守返回 true（不阻塞恢复；PC 的 freeMove 依赖清单里也没有它）。
constexpr const char* kObjectAlive = "UnityEngine.Object::op_Implicit";

constexpr const char* kSpeedData = "Lens.Gameplay.Modules.BigWorld.AliveProperty::GetBattlePropertyData";
constexpr const char* kSpeedAdd =
    "Lens.Gameplay.Modules.BigWorld.AliveProperty::AddBattlePropertyForceValue";
constexpr const char* kSpeedRemove =
    "Lens.Gameplay.Modules.BigWorld.AliveProperty::RemoveBattlePropertyForceValue";

constexpr const char* kTimeAdd =
    "Lens.Gameplay.Modules.BigWorld.TimeScaleManager::SetGlobalTimeScaleForever";
constexpr const char* kTimeRemove =
    "Lens.Gameplay.Modules.BigWorld.TimeScaleManager::RemoveGlobalTimeScale";

// 无限冲刺：Kibo EnableSprint / SprintTick 用到的全部名字
constexpr const char* kDodgeCooldown =
    "Lens.Gameplay.Modules.BigWorld.MountControlUtility::SetDodgeCoolDown";
constexpr const char* kMountStaminaSet =
    "Lens.Gameplay.Modules.BigWorld.MountData::SetParagliderStamina";
constexpr const char* kPetStaminaSet =
    "Lens.Gameplay.Modules.BigWorld.PetData::SetParagliderStamina";
constexpr const char* kSkillSlot = "Lens.Gameplay.Modules.BigWorld.SkillProperty::GetSkillBySlot";
constexpr const char* kCooldownGetCharge =
    "Lens.Gameplay.Modules.BigWorld.CoolDown::get_currentChargeCount";
constexpr const char* kCooldownCharge =
    "Lens.Gameplay.Modules.BigWorld.CoolDown::set_currentChargeCount";
constexpr const char* kCooldownTime =
    "Lens.Gameplay.Modules.BigWorld.CoolDown::SetCurrentCoolTime";
constexpr const char* kCooldownNotify =
    "Lens.Gameplay.Modules.BigWorld.CoolDown::NotifySkillCooldownChanged";

// ---------------------------------------------------------------- 字段（offset 由名字层给）
constexpr const char* kEntityData = "Lens.Gameplay.Modules.BigWorld.Entity::data";
constexpr const char* kAliveProperty =
    "Lens.Gameplay.Modules.BigWorld.AliveData::<aliveProperty>k__BackingField";
constexpr const char* kCharacterControl =
    "Lens.Gameplay.Modules.BigWorld.AliveData::<characterControlProperty>k__BackingField";
constexpr const char* kControlProperty =
    "Lens.Gameplay.Modules.BigWorld.AliveData::<controlProperty>k__BackingField";
constexpr const char* kMoveProperty =
    "Lens.Gameplay.Modules.BigWorld.AliveData::<moveProperty>k__BackingField";
constexpr const char* kSkillProperty =
    "Lens.Gameplay.Modules.BigWorld.AliveData::<skillProperty>k__BackingField";

constexpr const char* kMoveIgnoreBarrier =
    "Lens.Gameplay.Modules.BigWorld.MoveProperty::<ignoreBarrier>k__BackingField";
constexpr const char* kMoveOpenOrca =
    "Lens.Gameplay.Modules.BigWorld.MoveProperty::<IsOpenORCA>k__BackingField";
constexpr const char* kMoveGravity = "Lens.Gameplay.Modules.BigWorld.MoveProperty::<gravity>k__BackingField";
constexpr const char* kMoveVelocity =
    "Lens.Gameplay.Modules.BigWorld.MoveProperty::<Velocity>k__BackingField";
constexpr const char* kControlGravityCounter =
    "Lens.Gameplay.Modules.BigWorld.ControlProperty::canUseGravityCounter";

constexpr const char* kBattleRatio =
    "Lens.Gameplay.Modules.BigWorld.BattlePropertyData::<ratio>k__BackingField";
constexpr const char* kBattleUseMax =
    "Lens.Gameplay.Modules.BigWorld.BattlePropertyData::<useMaximumValue>k__BackingField";
constexpr const char* kBattleMax =
    "Lens.Gameplay.Modules.BigWorld.BattlePropertyData::<maximumValue>k__BackingField";

constexpr const char* kMountProperty =
    "Lens.Gameplay.Modules.BigWorld.MountData::<mountProperty>k__BackingField";
constexpr const char* kMountStamina =
    "Lens.Gameplay.Modules.BigWorld.MountData::<paragliderStamina>k__BackingField";
constexpr const char* kMountMaxStamina =
    "Lens.Gameplay.Modules.BigWorld.BaseMountProperty::<paragliderMaxStamina>k__BackingField";
constexpr const char* kPetStamina =
    "Lens.Gameplay.Modules.BigWorld.PetData::<paragliderStamina>k__BackingField";
constexpr const char* kMountDodgeCooldown =
    "Lens.Gameplay.Modules.BigWorld.MountData::<dodgeCoolDown>k__BackingField";
constexpr const char* kPetDodgeCooldown =
    "Lens.Gameplay.Modules.BigWorld.PetData::<dodgeCoolDown>k__BackingField";
// SkillProperty 是嵌套类：IL2CPP 里"命名空间.外层类"+"内层类"能直接解析。
constexpr const char* kSkillCoolDown =
    "Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill::<coolDown>k__BackingField";
constexpr const char* kCooldownChargeMax = "Lens.Gameplay.Modules.BigWorld.CoolDown::chargeMaxCount";

constexpr const char* kMountClass = "Lens.Gameplay.Modules.BigWorld.MountData";
constexpr const char* kPetClass = "Lens.Gameplay.Modules.BigWorld.PetData";
constexpr const char* kPlayerDataClass = "Lens.Gameplay.Modules.BigWorld.PlayerData";

// ---------------------------------------------------------------- 受控角色
struct Player {
  void* entity = nullptr;
  void* data = nullptr;
  void* movement = nullptr;
};

// PC: PlayerNow() —— EntityManager.get_ControllingEntity -> EntityHandle.IsValid
//     -> EntityHandle.get_entity -> Entity.data + AliveEntity.get_characterMovement
bool ReadPlayer(Player& player) {
  void* controlling = Method(kControlling, 0);
  void* handle_valid = Method(kHandleValid, 0);
  void* handle_entity = Method(kHandleEntity, 0);
  void* entity_movement = Method(kEntityMovement, 0);
  if (controlling == nullptr || handle_valid == nullptr || handle_entity == nullptr ||
      entity_movement == nullptr) {
    return false;
  }
  void* handle = CallR<void*>(controlling);
  if (handle == nullptr) return false;
  if (!CallR<bool>(handle_valid, handle)) return false;  // 实例方法：this = handle
  void* entity = CallR<void*>(handle_entity, handle);
  if (entity == nullptr) return false;
  if (!HasField(kEntityData)) return false;
  void* data = game::ReadPtr(entity, Field(kEntityData));
  void* movement = CallR<void*>(entity_movement, entity);
  if (data == nullptr || movement == nullptr) return false;
  player.entity = entity;
  player.data = data;
  player.movement = movement;
  return true;
}

// 类指针缓存：FindClass 失败不缓存（API 可能还没就绪），5s 重试一次，
// 避免每帧在全部镜像里扫类名。
struct ClassSlot {
  const char* name;
  void* klass;
  std::uint64_t retry_ms;
};
ClassSlot g_mount_class{kMountClass, nullptr, 0};
ClassSlot g_pet_class{kPetClass, nullptr, 0};
ClassSlot g_player_data_class{kPlayerDataClass, nullptr, 0};

void* ClassRef(ClassSlot& slot) {
  if (slot.klass != nullptr) return slot.klass;
  const std::uint64_t now = NowMs();
  if (now < slot.retry_ms) return nullptr;
  slot.klass = kibo::api::FindClass(slot.name);
  if (slot.klass == nullptr) slot.retry_ms = now + 5000;
  return slot.klass;
}

// ---------------------------------------------------------------- 游戏速度（gameSpeed / gameMultiplier）
// PC: ApplyTime / RestoreTime
std::atomic<bool> g_game_speed_on{false};
float g_game_speed = 1.5f;  // movement_catalog.json 默认 1.5
int g_time_token = -1;

bool ApplyTime() {
  void* add = Method(kTimeAdd, 6);
  void* remove = Method(kTimeRemove, 1);
  if (add == nullptr || remove == nullptr) return false;
  if (g_time_token >= 0) {
    CallVoid(remove, g_time_token);
    g_time_token = -1;
  }
  if (std::fabs(g_game_speed - 1.0f) < 0.01f) return true;  // 1.0 不需要注册
  // 参数与 PC 完全一致（0x18001ea20 反推）：
  // priority=0 / campFilter=255 / entityFilter=0x20000007ED17ED4E / syncCamera=false / callback=null
  const int priority = 0;
  const int camp_filter = 255;
  const std::uint64_t entity_filter = 0x20000007ed17ed4eULL;
  const bool sync_camera = false;
  g_time_token = CallR<int>(add, g_game_speed, priority, camp_filter, entity_filter,
                            sync_camera, static_cast<void*>(nullptr));
  if (g_time_token < 0) {
    return LogFailOnce("time:add", "全局时间倍率注册失败（token=%d），游戏速度暂不生效", g_time_token);
  }
  return true;
}

void RestoreTime() {
  if (g_time_token < 0) return;
  if (void* remove = Method(kTimeRemove, 1)) CallVoid(remove, g_time_token);
  g_time_token = -1;
}

// ---------------------------------------------------------------- 移动速度（moveSpeed / moveMultiplier）
// PC: ApplySpeed / RestoreSpeed（战斗属性 45 + ForceValue）
std::atomic<bool> g_speed_on{false};
float g_move_multiplier = 3.0f;  // movement_catalog.json 默认 3
void* g_speed_owner = nullptr;   // AliveProperty（PC 用 Root 保活，这里仅做地址比较）
void* g_speed_property = nullptr;
int g_speed_token = -1;
bool g_speed_limit_saved = false;
bool g_speed_old_limit = false;

void RestoreSpeedForce() {
  if (g_speed_token >= 0 && g_speed_owner != nullptr) {
    if (void* remove = Method(kSpeedRemove, 2)) {
      CallVoid(remove, g_speed_owner, 45, g_speed_token);
    }
  }
  g_speed_token = -1;
  if (g_speed_limit_saved && g_speed_property != nullptr && HasField(kBattleUseMax)) {
    WriteBool(g_speed_property, Field(kBattleUseMax), g_speed_old_limit);
  }
  g_speed_limit_saved = false;
  g_speed_owner = nullptr;
  g_speed_property = nullptr;
}

bool ApplySpeed() {
  Player player;
  if (!ReadPlayer(player)) {
    return LogFailOnce("speed:player", "读取受控角色失败，移速倍率暂不生效");
  }
  if (!HasField(kAliveProperty) || !HasField(kBattleRatio)) return false;
  void* alive = game::ReadPtr(player.data, Field(kAliveProperty));
  if (alive == nullptr) {
    return LogFailOnce("speed:alive", "AliveProperty 为空，移速倍率暂不生效");
  }
  void* get_data = Method(kSpeedData, 1);
  void* add = Method(kSpeedAdd, 2);
  if (get_data == nullptr || add == nullptr) return false;
  RestoreSpeedForce();
  if (g_move_multiplier <= 1.01f) return true;  // PC: 倍率≈1 时不注册 Force
  void* property = CallR<void*>(get_data, alive, 45);
  if (property == nullptr) {
    return LogFailOnce("speed:data", "战斗属性 45 不可用，移速倍率暂不生效");
  }
  const float ratio = game::ReadF32(property, Field(kBattleRatio));
  if (!std::isfinite(ratio) || ratio <= 0.0f) {
    return LogFailOnce("speed:ratio", "移速 ratio 非法（%f），移速倍率暂不生效", ratio);
  }
  const float force = (g_move_multiplier - 1.0f) * ratio;
  // 与 PC 一样：原有上限会压住 force 时先关掉 useMaximumValue，恢复时写回。
  if (HasField(kBattleUseMax)) {
    g_speed_old_limit = ReadBool(property, Field(kBattleUseMax));
    g_speed_limit_saved = true;
    const int maximum = HasField(kBattleMax) ? game::ReadI32(property, Field(kBattleMax)) : 0;
    if (g_speed_old_limit && force > static_cast<float>(maximum)) {
      WriteBool(property, Field(kBattleUseMax), false);
    }
  }
  g_speed_owner = alive;
  g_speed_property = property;
  g_speed_token = CallR<int>(add, alive, 45, force);
  if (g_speed_token < 0) {
    RestoreSpeedForce();
    return LogFailOnce("speed:add", "移速 Force 注册失败（token=%d），移速倍率暂不生效", g_speed_token);
  }
  return true;
}

// ---------------------------------------------------------------- 无限冲刺（infiniteSprint）
// PC: EnableSprint（三个 hook）+ SprintTick（技能槽冷却 + 坐骑/奇波体力），
//     Tick 里每帧调 SprintTick，Set("infiniteSprint",1) 时也立即调一次。
std::atomic<bool> g_sprint_on{false};
std::atomic<bool> g_dodge_hook{false};
std::atomic<bool> g_mount_hook{false};
std::atomic<bool> g_pet_hook{false};
float g_pet_max_stamina = 0.0f;
void* g_pet_owner = nullptr;

using DodgeFn = void (*)(void* handle, int state, void* method_info);
DodgeFn g_original_dodge = nullptr;
using StaminaFn = void (*)(void* self, float value, void* method_info);
StaminaFn g_original_mount_stamina = nullptr;
StaminaFn g_original_pet_stamina = nullptr;

// PC DodgeDetour：开关打开时直接吞掉 SetDodgeCoolDown，闪避就不会进冷却。
void DodgeDetour(void* handle, int state, void* method_info) {
  if (g_sprint_on.load(std::memory_order_relaxed)) return;
  if (g_original_dodge) g_original_dodge(handle, state, method_info);
}

// PC MountStaminaDetour：坐骑滑翔体力顶到 paragliderMaxStamina。
void MountStaminaDetour(void* self, float value, void* method_info) {
  if (g_sprint_on.load(std::memory_order_relaxed) && self != nullptr && HasField(kMountStamina)) {
    float maximum = 0.0f;
    if (HasField(kMountProperty) && HasField(kMountMaxStamina)) {
      void* property = game::ReadPtr(self, Field(kMountProperty));
      if (property != nullptr) maximum = game::ReadF32(property, Field(kMountMaxStamina));
    }
    const float current = game::ReadF32(self, Field(kMountStamina));
    value = std::max(value, maximum > 0.1f ? maximum : current);
  }
  if (g_original_mount_stamina) g_original_mount_stamina(self, value, method_info);
}

// PC PetStaminaDetour：奇波体力上限会随成长变化，先记录见过的最大值，再顶满。
void PetStaminaDetour(void* self, float value, void* method_info) {
  if (self != nullptr && HasField(kPetStamina)) {
    const float current = game::ReadF32(self, Field(kPetStamina));
    if (value > g_pet_max_stamina && value < 100000.0f) g_pet_max_stamina = value;
    if (current > g_pet_max_stamina && current < 100000.0f) g_pet_max_stamina = current;
    if (g_sprint_on.load(std::memory_order_relaxed)) {
      value = std::max(value, std::max(current, g_pet_max_stamina));
    }
  }
  if (g_original_pet_stamina) g_original_pet_stamina(self, value, method_info);
}

// PC ResetCooldown：充能数补满 + 冷却时间清零 + 通知 UI。
void ResetCooldown(void* cd) {
  if (cd == nullptr) return;
  void* get_charge = Method(kCooldownGetCharge, 0);
  void* set_charge = Method(kCooldownCharge, 1);
  void* set_time = Method(kCooldownTime, 1);
  void* notify = Method(kCooldownNotify, 0);
  if (get_charge == nullptr || set_charge == nullptr || set_time == nullptr || notify == nullptr) {
    return;
  }
  if (!HasField(kCooldownChargeMax)) return;
  const int maximum = game::ReadI32(cd, Field(kCooldownChargeMax));
  const int current = CallR<int>(get_charge, cd);
  if (maximum > 0 && current < maximum) {
    int count = maximum;
    CallVoid(set_charge, cd, count);
  }
  const MyFloat zero{0};
  CallVoid(set_time, cd, zero);  // SetCurrentCoolTime(MyFloat)，值类型按值传
  CallVoid(notify, cd);
}

// PC SprintTick：101/102/202/751/755/756/757/758/759 号技能槽冷却清零；
// 坐骑（MountData）/奇波（PetData）额外清闪避冷却并顶满滑翔体力。
void SprintTick() {
  Player player;
  if (!ReadPlayer(player)) return;
  void* get_skill = Method(kSkillSlot, 1);
  if (get_skill != nullptr && HasField(kSkillProperty) && HasField(kSkillCoolDown)) {
    void* skill = game::ReadPtr(player.data, Field(kSkillProperty));
    if (skill != nullptr) {
      for (int slot : {101, 102, 202, 751, 755, 756, 757, 758, 759}) {
        if (void* value = CallR<void*>(get_skill, skill, slot)) {
          ResetCooldown(game::ReadPtr(value, Field(kSkillCoolDown)));
        }
      }
    }
  } else {
    LogOnce("sprint:skill",
            "技能槽冷却重置不可用（缺 <skillProperty>/<coolDown> 名字），只保留闪避冷却与体力");
  }
  void* klass = ObjectClass(player.data);
  void* mount_klass = ClassRef(g_mount_class);
  void* pet_klass = ClassRef(g_pet_class);
  if (klass != nullptr && mount_klass != nullptr && klass == mount_klass) {
    if (HasField(kMountDodgeCooldown)) {
      ResetCooldown(game::ReadPtr(player.data, Field(kMountDodgeCooldown)));
    }
    if (HasField(kMountProperty) && HasField(kMountMaxStamina)) {
      void* property = game::ReadPtr(player.data, Field(kMountProperty));
      if (property != nullptr) {
        const float stamina = game::ReadF32(property, Field(kMountMaxStamina));
        if (stamina > 0.0f) {
          if (void* set = Method(kMountStaminaSet, 1)) CallVoid(set, player.data, stamina);
        }
      }
    }
  } else if (klass != nullptr && pet_klass != nullptr && klass == pet_klass) {
    if (HasField(kPetDodgeCooldown)) {
      ResetCooldown(game::ReadPtr(player.data, Field(kPetDodgeCooldown)));
    }
    if (HasField(kPetStamina)) {
      const float stamina = game::ReadF32(player.data, Field(kPetStamina));
      // PC 用 GC 句柄的 pet_owner 判断是不是同一只奇波；这里用地址比较。
      if (g_pet_owner != player.data) {
        g_pet_owner = player.data;
        g_pet_max_stamina = stamina;
      }
      g_pet_max_stamina = std::max(g_pet_max_stamina, stamina);
      if (g_pet_max_stamina > 0.0f && stamina < g_pet_max_stamina) {
        if (void* set = Method(kPetStaminaSet, 1)) CallVoid(set, player.data, g_pet_max_stamina);
      }
    }
  }
}

bool EnableSprint() {
  void* dodge = Method(kDodgeCooldown, 2);
  void* mount = Method(kMountStaminaSet, 1);
  void* pet = Method(kPetStaminaSet, 1);
  if (dodge == nullptr || mount == nullptr || pet == nullptr) return false;
  // PC EnableSprint 的顺序：dodge -> mount stamina -> pet stamina，逐个装、失败即返回。
  if (!g_dodge_hook.load(std::memory_order_relaxed)) {
    if (!InstallHook(dodge, reinterpret_cast<void*>(&DodgeDetour),
                     reinterpret_cast<void**>(&g_original_dodge), "sprint:dodge")) {
      return false;
    }
    g_dodge_hook.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] 无限冲刺 hook：MountControlUtility.SetDodgeCoolDown 已装上");
  }
  if (!g_mount_hook.load(std::memory_order_relaxed)) {
    if (!InstallHook(mount, reinterpret_cast<void*>(&MountStaminaDetour),
                     reinterpret_cast<void**>(&g_original_mount_stamina), "sprint:mount")) {
      return false;
    }
    g_mount_hook.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] 无限冲刺 hook：MountData.SetParagliderStamina 已装上");
  }
  if (!g_pet_hook.load(std::memory_order_relaxed)) {
    if (!InstallHook(pet, reinterpret_cast<void*>(&PetStaminaDetour),
                     reinterpret_cast<void**>(&g_original_pet_stamina), "sprint:pet")) {
      return false;
    }
    g_pet_hook.store(true, std::memory_order_relaxed);
    LOGI("[Kibo/movement] 无限冲刺 hook：PetData.SetParagliderStamina 已装上");
  }
  return true;
}

// ---------------------------------------------------------------- 自由飞行（freeMove / flightSpeed）
// PC: EnterFlight / RestoreFlight / FlightTick / Position
struct SavedField {
  void* owner;
  void* klass;  // owner 的对象头 klass：写回前比对，防止写进被回收后复用的对象
  uintptr_t offset;
  std::size_t size;
  std::uint8_t bytes[16];
};

struct FlightRoots {
  void* data = nullptr;
  void* entity = nullptr;
  void* movement = nullptr;
  void* character = nullptr;
  void* control = nullptr;
  void* move = nullptr;
  // 进入飞行时各对象的对象头 klass。安卓没有 gchandle，恢复前用它确认地址上还是同一类对象。
  void* klass_data = nullptr;
  void* klass_entity = nullptr;
  void* klass_movement = nullptr;
  void* klass_character = nullptr;
  void* klass_control = nullptr;
  void* klass_move = nullptr;
};

std::atomic<bool> g_flying{false};
std::atomic<float> g_flight_speed{15.0f};  // movement_catalog.json 默认 15
std::atomic<float> g_input_forward{0.0f};
std::atomic<float> g_input_strafe{0.0f};
std::atomic<float> g_input_up{0.0f};
std::atomic<bool> g_input_boost{false};
FlightRoots g_roots;
Vec3 g_flight_position{0.0f, 0.0f, 0.0f};
std::vector<SavedField> g_saved_fields;
bool g_flags_saved = false;
bool g_old_ground = false;
bool g_old_collision = false;
bool g_old_movement = false;
bool g_old_gravity = false;
bool g_old_data_collision = false;
// ControlProperty.SetCanUseGravity(false) 在反编译里就是 canUseGravityCounter++（useGravity = counter<=0），
// 关闭时必须逆操作一次，否则 useGravity 永久为 false = 角色悬空/不受重力。
bool g_control_gravity_disabled = false;
bool g_control_counter_saved = false;  // counter 字段是否已进 g_saved_fields（进了就用字节精确写回）
// Position() 每帧都会临时把插值设成 None 再还原（PC movement.cpp:218-229）；
// 这里额外记一份原值，关闭时若发现残留 None 再兜底还原。
int g_old_interpolation = 0;
bool g_interp_saved = false;

// ---------------------------------------------------------------- 飞行输入（安卓：游戏原生输入 API）
// PC 端 FlightTick 用 GetAsyncKeyState 读 WASD/Space/Ctrl；安卓没有键盘，按
// /storage/emulated/0/jshook_ly_v10.js 的做法接游戏自己的输入系统：
//   * 按键：hook InputManager.OnKeyEvent(EInputKeyType, bool isPress, bool isUIOperation)
//     —— 这就是 jshook 里 InputManager.HookKey 的派发点，hook 它等价于 HookKey，
//        但不需要构造 managed delegate（没有 GC 回收风险，回调参数直接是枚举值）。
//   * 轴：  hook InputManager.OnAxisEvent(InputManager.EInputAxisType, Vector2)
//     —— 这就是 AddAxisListener 的派发点，axisType == EMainMoveMent(1) 时记录 axis。
//   * 兜底：InputManager.GetKeyCache(EInputKeyType) 静态轮询按键；
//          JoystickManager.GetPlayerJoystick().Direction 轮询摇杆。
// 枚举值取自游戏 dump.cs（与 jshook 脚本里的 IK.EMainXXX / EInputAxisType 同一份）：
//   EInputKeyType: EMainEvade=2, EMainJump=3, EMainAttack=38,
//                  EMainFlyUp=64, EMainFlyFall=65, EMainFlySprint=66
//   InputManager.EInputAxisType.EMainMoveMent = 1
constexpr int kKeyEvade = 2;
constexpr int kKeyJump = 3;
constexpr int kKeyAttack = 38;
constexpr int kKeyParry = 39;  // EMainCountermeasures（弹反/格挡）
constexpr int kKeyFlyUp = 64;
constexpr int kKeyFlyFall = 65;
constexpr int kKeyFlySprint = 66;
constexpr int kAxisMainMovement = 1;

constexpr const char* kKeyEvent = "Lens.Framework.Managers.InputManager::OnKeyEvent";
constexpr const char* kAxisEvent = "Lens.Framework.Managers.InputManager::OnAxisEvent";
constexpr const char* kGetKeyCache = "Lens.Framework.Managers.InputManager::GetKeyCache";
constexpr const char* kGetPlayerJoystick =
    "Lens.Framework.Managers.JoystickManager::GetPlayerJoystick";
constexpr const char* kLJoystickDirection = "Lens.Framework.UI.LJoystick::get_Direction";
constexpr const char* kLJoystickInputField = "Lens.Framework.UI.LJoystick::input";
constexpr const char* kLJoystickValidField = "Lens.Framework.UI.LJoystick::IsValid";
// jshook 同款实体位移与摇杆清零（Lens.Gameplay.Modules.BigWorld）
constexpr const char* kEntitySetPosition =
    "Lens.Gameplay.Modules.BigWorld.AliveEntity::SetPosition";
constexpr const char* kSetPlayerMoveAxis =
    "Lens.Gameplay.Modules.BigWorld.PlayerData::SetPlayerMoveAxis";
constexpr const char* kHeroGetPlayer = "Lens.Gameplay.Modules.BigWorld.AliveEntity::GetPlayer";
constexpr const char* kHandleEntityField =
    "Lens.Gameplay.Modules.BigWorld.EntityHandle::<entity>k__BackingField";

// 按键状态（OnKeyEvent 回调写，TickFlight 读）
std::atomic<bool> g_key_jump{false};
std::atomic<bool> g_key_evade{false};
std::atomic<bool> g_key_attack{false};
std::atomic<bool> g_key_fly_up{false};
std::atomic<bool> g_key_fly_fall{false};
std::atomic<bool> g_key_fly_sprint{false};
// 主移动轴（OnAxisEvent 回调写）。输入系统只在变化时回调，所以值要"粘住"：
// 收到新的 axis 就覆盖，收到 0 才回中（与 jshook 脚本 binding.x/z 的行为一致）。
std::atomic<bool> g_axis_seen{false};
std::atomic<float> g_axis_x{0.0f};
std::atomic<float> g_axis_y{0.0f};

// 摇杆轮询兜底状态
std::atomic<bool> g_joystick_poll_logged{false};
std::atomic<bool> g_input_hooks_tried{false};
std::atomic<bool> g_input_hooks_ok{false};
std::atomic<bool> g_key_hook{false};
std::atomic<bool> g_axis_hook{false};

bool JoystickPollAvailable() {
  return HasMethod(kGetPlayerJoystick, 0) &&
         (HasMethod(kLJoystickDirection, 0) || HasField(kLJoystickInputField));
}

// 返回 true = 轮询链路可用（axis 已写入，0 也合法：菜单/剧情里没有摇杆）；false = 名字不全。
bool PollJoystickAxis(Vec2& axis) {
  void* get_joystick = Method(kGetPlayerJoystick, 0);
  if (get_joystick == nullptr) return false;
  void* joystick = CallR<void*>(get_joystick);  // 静态方法
  if (joystick == nullptr) {
    axis = Vec2{0.0f, 0.0f};  // 当前没有可用摇杆
    return true;
  }
  if (HasField(kLJoystickValidField) && !ReadBool(joystick, Field(kLJoystickValidField))) {
    axis = Vec2{0.0f, 0.0f};
    return true;
  }
  if (void* get_direction = Method(kLJoystickDirection, 0)) {
    axis = CallR<Vec2>(get_direction, joystick);  // 实例方法：this = joystick
  } else if (HasField(kLJoystickInputField)) {
    axis = ReadVec2(joystick, Field(kLJoystickInputField));
  } else {
    return false;
  }
  if (!g_joystick_poll_logged.exchange(true)) {
    LOGI("[Kibo/movement] 飞行输入：轮询 JoystickManager/LJoystick 已接入 axis=(%.2f, %.2f)",
         axis.x, axis.y);
  }
  return true;
}

// InputManager.OnKeyEvent(EInputKeyType type, bool isPress, bool isUIOperation)
using KeyEventFn = void (*)(void* self, int key_type, bool is_press, bool is_ui_operation,
                            void* method_info);
KeyEventFn g_original_key_event = nullptr;

void KeyEventDetour(void* self, int key_type, bool is_press, bool is_ui_operation,
                    void* method_info) {
  if (g_original_key_event) g_original_key_event(self, key_type, is_press, is_ui_operation, method_info);
  switch (key_type) {
    case kKeyJump: g_key_jump.store(is_press, std::memory_order_relaxed); break;
    case kKeyEvade: g_key_evade.store(is_press, std::memory_order_relaxed); break;
    case kKeyAttack: g_key_attack.store(is_press, std::memory_order_relaxed); break;
    case kKeyFlyUp: g_key_fly_up.store(is_press, std::memory_order_relaxed); break;
    case kKeyFlyFall: g_key_fly_fall.store(is_press, std::memory_order_relaxed); break;
    case kKeyFlySprint: g_key_fly_sprint.store(is_press, std::memory_order_relaxed); break;
    default: break;
  }
}

// InputManager.OnAxisEvent(InputManager.EInputAxisType axisType, Vector2 axis)
using AxisEventFn = void (*)(void* self, int axis_type, Vec2 axis, void* method_info);
AxisEventFn g_original_axis_event = nullptr;

void AxisEventDetour(void* self, int axis_type, Vec2 axis, void* method_info) {
  if (g_original_axis_event) g_original_axis_event(self, axis_type, axis, method_info);
  if (axis_type != kAxisMainMovement) return;
  g_axis_x.store(axis.x, std::memory_order_relaxed);
  g_axis_y.store(axis.y, std::memory_order_relaxed);
  if (!g_axis_seen.exchange(true)) {
    LOGI("[Kibo/movement] 飞行输入：InputManager.OnAxisEvent(EMainMoveMent) 已接入 axis=(%.2f, %.2f)",
         axis.x, axis.y);
  }
}

// 装输入 hook（自由飞行开启时装一次）：OnKeyEvent（按键）+ OnAxisEvent（轴）。
bool EnsureInputHooks() {
  if (g_input_hooks_tried.load(std::memory_order_acquire)) {
    return g_input_hooks_ok.load(std::memory_order_acquire);
  }
  if (!g_input_hooks_tried.exchange(true, std::memory_order_acq_rel)) {
    bool ok = false;
    if (void* fn = Method(kKeyEvent, 3)) {
      if (InstallHook(fn, reinterpret_cast<void*>(&KeyEventDetour),
                      reinterpret_cast<void**>(&g_original_key_event), "input:InputManager.OnKeyEvent")) {
        g_key_hook.store(true, std::memory_order_release);
        ok = true;
        LOGI("[Kibo/movement] 飞行输入：InputManager.OnKeyEvent hook 已装上（跳跃=上升/闪避=下降/攻击=加速）");
      }
    }
    if (void* fn = Method(kAxisEvent, 2)) {
      if (InstallHook(fn, reinterpret_cast<void*>(&AxisEventDetour),
                      reinterpret_cast<void**>(&g_original_axis_event), "input:InputManager.OnAxisEvent")) {
        g_axis_hook.store(true, std::memory_order_release);
        ok = true;
        LOGI("[Kibo/movement] 飞行输入：InputManager.OnAxisEvent hook 已装上（EMainMoveMent 轴）");
      }
    }
    if (!g_key_hook.load()) {
      LogOnce("input:keycache",
              "按键 hook 不可用：退化为轮询 InputManager.GetKeyCache（跳跃/闪避/攻击仍可用）");
    }
    g_input_hooks_ok.store(ok, std::memory_order_release);
  }
  return g_input_hooks_ok.load(std::memory_order_acquire);
}

// 按键是否按下：**始终轮询静态 GetKeyCache**，并 OR 上 hook 回调缓存。
// 原因：OnKeyEvent 是实例方法，hook 即使"装上"也可能因 this/参数 ABI 不符而永不回调
// （2026-12-09 实测：hook 日志有、但跳跃/闪避完全没反应）。轮询不依赖 hook。
bool KeyDown(int key_type, const std::atomic<bool>& cached) {
  void* fn = Method(kGetKeyCache, 1);
  if (fn != nullptr && CallR<bool>(fn, key_type)) return true;
  return cached.load(std::memory_order_relaxed);
}

// 解出本帧飞行方向（前后 / 左右）：
//   游戏输入轴（OnAxisEvent hook）> 轮询摇杆 > 手动 SetFlightInput。
// 每帧会把游戏摇杆轴清零（防角色自己走），导致下一帧读不到输入；
// 用 250ms 的"粘性缓存"保住用户刚推的方向。
std::atomic<float> g_axis_cache_x{0.0f};
std::atomic<float> g_axis_cache_y{0.0f};
std::atomic<uint64_t> g_axis_cache_ms{0};

void ResolveFlightAxis(float& forward, float& strafe) {
  // 始终先轮询摇杆（OnAxisEvent hook 同为实例方法，可能不回调）
  Vec2 pad{0.0f, 0.0f};
  if (JoystickPollAvailable() && PollJoystickAxis(pad) &&
      (std::fabs(pad.x) > 0.01f || std::fabs(pad.y) > 0.01f)) {
    g_axis_cache_x.store(pad.x);
    g_axis_cache_y.store(pad.y);
    g_axis_cache_ms.store(NowMs());
    forward = pad.y;
    strafe = pad.x;
    return;
  }
  const uint64_t cached = g_axis_cache_ms.load();
  if (cached != 0 && NowMs() - cached < 250) {
    forward = g_axis_cache_y.load();
    strafe = g_axis_cache_x.load();
    return;
  }
  if (g_axis_seen.load(std::memory_order_relaxed)) {
    forward = g_axis_y.load(std::memory_order_relaxed);  // 轴向上 = 前
    strafe = g_axis_x.load(std::memory_order_relaxed);
    return;
  }
  forward = g_input_forward.load();
  strafe = g_input_strafe.load();
}

// 升降（按用户要求）：弹反键(39, EMainCountermeasures)/飞行上升(64) = +1，
// 闪避(2)/飞行下降(65) = -1。跳跃/攻击键都不参与。
float ResolveFlightVertical() {
  float vertical = 0.0f;
  // 按用户要求：上升用弹反键(EMainCountermeasures=39)，跳跃/攻击都不参与
  if (KeyDown(kKeyParry, g_key_attack)) vertical += 1.0f;
  if (KeyDown(kKeyFlyUp, g_key_fly_up)) vertical += 1.0f;
  if (KeyDown(kKeyEvade, g_key_evade)) vertical -= 1.0f;
  if (KeyDown(kKeyFlyFall, g_key_fly_fall)) vertical -= 1.0f;
  if (vertical > 1.0f) vertical = 1.0f;
  if (vertical < -1.0f) vertical = -1.0f;
  return vertical + g_input_up.load();
}

// 加速档：PC 的 Shift；安卓用飞行冲刺键(66)（攻击键已改为上升，不再兼任加速）。
bool ResolveFlightBoost() {
  return KeyDown(kKeyFlySprint, g_key_fly_sprint) || g_input_boost.load();
}

// 关飞行/退出时清掉输入状态，避免下次开启沿用上次按下的键。
void ResetFlightInput() {
  g_axis_seen.store(false);
  g_axis_x.store(0.0f);
  g_axis_y.store(0.0f);
  g_key_jump.store(false);
  g_key_evade.store(false);
  g_key_attack.store(false);
  g_key_fly_up.store(false);
  g_key_fly_fall.store(false);
  g_key_fly_sprint.store(false);
  g_input_forward.store(0.0f);
  g_input_strafe.store(0.0f);
  g_input_up.store(0.0f);
  g_input_boost.store(false);
}

// jshook 同款：把玩家摇杆输入清零，避免自由飞行时角色自己还在走。
// 脚本链路：hero.entity:GetPlayer() -> EntityHandle -> .entity -> .data(PlayerData) -> SetPlayerMoveAxis(0,0)。
// 受控实体本身的 data 若已是 PlayerData 就直接用，否则按脚本链路再取一次玩家 PlayerData。
void ClearPlayerMoveAxis(const Player& player) {
  void* data = player.data;
  if (ObjectClass(data) != ClassRef(g_player_data_class)) {
    // 没有实体就拿不到 PlayerData；绝不能拿 nullptr 当 this 去调托管方法。
    if (player.entity == nullptr) return;
    if (void* get_player = Method(kHeroGetPlayer, 0)) {
      void* handle = CallR<void*>(get_player, player.entity);
      if (handle != nullptr && HasField(kHandleEntityField) && HasField(kEntityData)) {
        void* entity = game::ReadPtr(handle, Field(kHandleEntityField));
        data = entity != nullptr ? game::ReadPtr(entity, Field(kEntityData)) : nullptr;
      } else {
        data = nullptr;
      }
    }
  }
  // 只有 PlayerData 有 SetPlayerMoveAxis（HeroData/ControllableData/MountData/PetData 都没有）
  if (data == nullptr || ObjectClass(data) != ClassRef(g_player_data_class)) return;
  if (void* fn = Method(kSetPlayerMoveAxis, 1)) CallVoid(fn, data, Vec2{0.0f, 0.0f});
}

// PC HoldField：保存原值再写新值，RestoreFlight 时按逆序写回。
template <class T>
bool HoldField(void* owner, const char* field, T value) {
  if (owner == nullptr || !HasField(field)) return false;
  const uintptr_t offset = Field(field);
  SavedField saved{};
  saved.owner = owner;
  saved.klass = ObjectClass(owner);
  saved.offset = offset;
  saved.size = sizeof(T);
  std::memcpy(saved.bytes, reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(owner) + offset),
              sizeof(T));
  g_saved_fields.push_back(saved);
  std::memcpy(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(owner) + offset), &value, sizeof(T));
  return true;
}

// 对象头 klass 还是进入飞行时记下的那个 → 地址上仍是同一类对象（不是被回收后复用成别的类型）。
bool SameClass(void* object, void* klass) {
  return object != nullptr && klass != nullptr && ObjectClass(object) == klass;
}

// PC 的 UnityAlive（object.alive = UnityEngine.Object.op_Implicit）：
// CharacterMovement 是 MonoBehaviour，被 Destroy 之后再调 setter 可能抛托管异常直接拖死进程，
// 所以和 PC movement.cpp:178 一样，恢复前先确认它没被销毁。
bool UnityAlive(void* object) {
  if (object == nullptr) return false;
  void* fn = Method(kObjectAlive, 1);
  if (fn == nullptr) return true;  // 名字缺失时不阻塞恢复（PC 的 freeMove 清单里也没有它）
  return CallR<bool>(fn, object);
}

// 恢复后回读开关（getter 口径），实机日志核对用；方法/对象缺失返回 false。
bool ReadSwitch(const char* method, void* self) {
  if (self == nullptr) return false;
  void* fn = Method(method, 0);
  return fn != nullptr ? CallR<bool>(fn, self) : false;
}

void VoidMethod1(const char* method, void* self, bool value) {
  if (void* fn = Method(method, 1)) CallVoid(fn, self, value);
}

void SetFlightInputInternal(float forward, float strafe, float up, bool boost) {
  g_input_forward.store(forward);
  g_input_strafe.store(strafe);
  g_input_up.store(up);
  g_input_boost.store(boost);
}

// PC Position()：关插值 -> 清速度/累积力 -> SetPosition -> 位置台账 -> BaseData -> 恢复插值。
bool Position(const Player& player, Vec3 target) {
  if (!std::isfinite(target.x) || !std::isfinite(target.y) || !std::isfinite(target.z)) return false;
  void* set_position = Method(kMovementSetPosition, 2);
  void* set_velocity = Method(kMovementVelocity, 1);
  void* clear = Method(kMovementClear, 0);
  if (set_position == nullptr || set_velocity == nullptr || clear == nullptr) return false;
  void* get_interp = Method(kMovementInterpGet, 0);
  void* set_interp = Method(kMovementInterpSet, 1);
  int interpolation = 0;
  if (get_interp) interpolation = CallR<int>(get_interp, player.movement);
  if (set_interp) CallVoid(set_interp, player.movement, 0);  // RigidbodyInterpolation.None
  const Vec3 zero{0.0f, 0.0f, 0.0f};
  CallVoid(set_velocity, player.movement, zero);
  CallVoid(clear, player.movement);
  const bool update_ground = false;
  CallVoid(set_position, player.movement, target, update_ground);
  // 位置台账：PC 会同步 PositionManager（地图/存档一致性）；名字缺了也能飞，只差台账。
  if (void* get_manager = Method(kWorldPosition, 0)) {
    void* manager = CallR<void*>(get_manager);
    if (void* set = Method(kPositionSet, 2); manager != nullptr && set != nullptr) {
      const int ledger_source = 128;  // PC 里写死的 EPosLedgerSource 实参，不是布局
      CallVoid(set, manager, ledger_source, target);
    }
  }
  if (void* data_position = Method(kDataPosition, 1)) {
    CallVoid(data_position, player.data, target);
  }
  if (set_interp) CallVoid(set_interp, player.movement, interpolation);
  return true;
}

// PC EnterFlight（movement.cpp:191-215）：先读 5 个开关 + 当前位置，再保存对象身份，
// 然后 HoldField 四个字段，最后关掉 control 重力 / 移动输入 / 重力 / 地面约束 / 碰撞。
// 与 PC 的差别只有「保存对象身份」的方式（见文件头 3)）。
bool EnterFlight(const Player& player) {
  if (!g_saved_fields.empty()) {
    return LogFailOnce("flight:state", "飞行状态未恢复，拒绝重复进入");
  }
  if (!HasField(kCharacterControl) || !HasField(kControlProperty) || !HasField(kMoveProperty)) {
    return false;
  }
  void* character = game::ReadPtr(player.data, Field(kCharacterControl));
  void* control = game::ReadPtr(player.data, Field(kControlProperty));
  void* move = game::ReadPtr(player.data, Field(kMoveProperty));
  if (character == nullptr || control == nullptr || move == nullptr) {
    return LogFailOnce("flight:props", "角色运动属性不完整，自由移动不可用");
  }
  void* get_position = Method(kMovementPosition, 0);
  if (get_position == nullptr) return false;

  // PC 用 Value<bool>(...) 读这 5 个开关，名字缺失会抛异常 → EnterFlight 整体失败。
  // 安卓必须同样严格：读不到旧值却按 false 存下去，关闭时就会把「禁用重力/碰撞/移动」
  // 写回去（= 关闭后悬空 / 走不动 / 穿墙），所以缺一个都不进飞行。
  void* get_ground = Method(kMovementGroundGet, 0);
  void* get_collision = Method(kMovementCollisionGet, 0);
  void* get_enable = Method(kCharacterGetEnable, 0);
  void* get_gravity = Method(kCharacterGetGravity, 0);
  void* get_data_collision = Method(kDataGetCollision, 0);
  if (get_ground == nullptr || get_collision == nullptr || get_enable == nullptr ||
      get_gravity == nullptr || get_data_collision == nullptr) {
    return LogFailOnce("flight:getters",
                       "读不到地面约束/碰撞/移动/重力开关的旧值，自由移动不可用（避免关闭后写错状态）");
  }
  g_old_ground = CallR<bool>(get_ground, player.movement);
  g_old_collision = CallR<bool>(get_collision, player.movement);
  g_old_movement = CallR<bool>(get_enable, character);
  g_old_gravity = CallR<bool>(get_gravity, character);
  g_old_data_collision = CallR<bool>(get_data_collision, player.data);
  g_flags_saved = true;
  g_flight_position = CallR<Vec3>(get_position, player.movement);
  // 插值模式（PC 在 Position() 里成对开关；这里额外记一份，供关闭时清残留）
  g_interp_saved = false;
  if (void* get_interp = Method(kMovementInterpGet, 0)) {
    g_old_interpolation = CallR<int>(get_interp, player.movement);
    g_interp_saved = true;
  }

  g_roots.data = player.data;
  g_roots.entity = player.entity;
  g_roots.movement = player.movement;
  g_roots.character = character;
  g_roots.control = control;
  g_roots.move = move;
  // 对象身份（安卓没有 gchandle）：恢复前比对对象头 klass + Entity::data 链路。
  g_roots.klass_data = ObjectClass(player.data);
  g_roots.klass_entity = ObjectClass(player.entity);
  g_roots.klass_movement = ObjectClass(player.movement);
  g_roots.klass_character = ObjectClass(character);
  g_roots.klass_control = ObjectClass(control);
  g_roots.klass_move = ObjectClass(move);

  // PC EnterFlight 的 HoldField 三个核心字段；缺任何一个整体回滚，不半开状态。
  const bool held_barrier = HoldField<bool>(move, kMoveIgnoreBarrier, true);
  const bool held_orca = HoldField<bool>(move, kMoveOpenOrca, false);
  const bool held_gravity = HoldField<MyFloat>(move, kMoveGravity, MyFloat{0});
  // 地面约束的原始字段也存一份（kMovementConstrainedField 的注释：getter 带落地缓冲期，
  // 只靠 getter/setter 会把 false 残留成「关闭后不再贴地」）。
  if (HasField(kMovementConstrainedField)) {
    HoldField<bool>(player.movement, kMovementConstrainedField,
                    ReadBool(player.movement, Field(kMovementConstrainedField)));
  }
  if (!held_barrier || !held_orca || !held_gravity) {
    LogFailOnce("flight:fields",
                "自由移动缺少 MoveProperty 的 ignoreBarrier/IsOpenORCA/gravity 字段，已回滚");
    RestoreFlight();
    return false;
  }
  // PC 这里也 HoldField(canUseGravityCounter)（存原值、写回原值），保留以对齐行为。
  // 反编译：ControlProperty.SetCanUseGravity(false) => canUseGravityCounter++（useGravity = counter<=0），
  // 所以这个字段就是它的逆操作；字段没解析到时 RestoreFlight 补调 SetCanUseGravity(true)。
  g_control_counter_saved = false;
  if (HasField(kControlGravityCounter)) {
    g_control_counter_saved = HoldField<int>(
        control, kControlGravityCounter, game::ReadI32(control, Field(kControlGravityCounter)));
  }
  // 只在实际调用了 SetCanUseGravity(false) 时才置位，恢复时的逆操作才和它配对。
  g_control_gravity_disabled = false;
  if (void* set_gravity = Method(kControlGravity, 1)) {
    CallVoid(set_gravity, control, false);
    g_control_gravity_disabled = true;
  }
  VoidMethod1(kCharacterEnable, character, false);
  VoidMethod1(kCharacterGravity, character, false);
  VoidMethod1(kMovementGroundSet, player.movement, false);
  VoidMethod1(kMovementCollisionSet, player.movement, false);
  VoidMethod1(kDataCollision, player.data, false);
  return true;
}

// PC RestoreFlight（movement.cpp:175-190）的恢复顺序，逐行对应：
//   1) CharacterMovement：set_velocity(0,0,0) → ClearAccumulatedForces
//      → set_constrainToGround(旧 getter) → set_detectCollisions(旧 getter)
//   2) CharacterControlProperty：EnableGravity(旧) → EnableMovement(旧)
//   3) BaseData：SetCanBeCollisionChecked(旧)
//   4) g_saved_fields 逆序写回（PC 的 HoldField：MoveProperty.ignoreBarrier / IsOpenORCA / gravity、
//      ControlProperty.canUseGravityCounter；安卓多一个 CharacterMovement._isConstrainedToGround）
//   5) 清空保存表 / 对象身份（PC 的 flight_*.Reset()）
// 安卓补充（PC 没有的步骤）：
//   a) PlayerData.SetPlayerMoveAxis(0,0)：摇杆轴会粘住，关闭不清角色会自己走 / 朝向异常；
//   b) MoveProperty.<Velocity> 再清零一次（PC 只在 FlightTick 末尾清，关闭这一帧不在 TickFlight 里）；
//   c) 插值残留成 None 时还原（Position() 中途失败时的唯一泄漏点）。
// 与 PC 的差异：PC 用 gchandle + <version> 判断对象回收；安卓用 klass + Entity::data 链路校验，
// 不过就整批不写（不写野指针），并节流 log 一次。
bool RestoreFlight() {
  // 没进过飞行（或已经恢复过）：什么都不用做。
  if (g_roots.data == nullptr && g_saved_fields.empty() && !g_flags_saved) {
    g_roots = FlightRoots{};
    return true;
  }

  // ---- 对象身份校验（PC Root.Get() / UnityAlive 的安卓等价物）
  // 1) 对象头 klass 仍是进入时记下的类：排除「对象被回收、地址复用成别的类型」；
  // 2) Entity::data 仍指回同一个 data：排除「地址被复用成同类型的另一个实例」。
  const bool data_ok = SameClass(g_roots.data, g_roots.klass_data);
  const bool entity_ok =
      g_roots.entity != nullptr && SameClass(g_roots.entity, g_roots.klass_entity) &&
      (!HasField(kEntityData) || game::ReadPtr(g_roots.entity, Field(kEntityData)) == g_roots.data);
  if (!data_ok) {
    LogOnce("flight:restore:stale",
            "[Kibo/movement] 自由移动关闭：保存的角色对象已失效（切角色/死亡回收），跳过恢复（不写已回收对象）");
    g_saved_fields.clear();
    g_roots = FlightRoots{};
    g_flags_saved = false;
    g_interp_saved = false;
    g_control_gravity_disabled = false;
    g_control_counter_saved = false;
    return false;
  }
  if (!entity_ok) {
    LogOnce("flight:restore:entity",
            "[Kibo/movement] 自由移动关闭：实体链路已变（Entity::data 不是保存的那个），跳过实体级清零，其余开关照常恢复");
  }

  bool full = true;

  // (a) 安卓补充：关闭时把 PlayerData 摇杆轴清零（必须在 roots 清空之前）。
  if (entity_ok) {
    Player saved;
    saved.entity = g_roots.entity;
    saved.data = g_roots.data;
    saved.movement = g_roots.movement;
    ClearPlayerMoveAxis(saved);
  }

  // 1) CharacterMovement（PC movement.cpp:178-181；PC 还要求 UnityAlive(movement)）
  const bool movement_ok =
      SameClass(g_roots.movement, g_roots.klass_movement) && UnityAlive(g_roots.movement);
  if (movement_ok) {
    if (void* set_velocity = Method(kMovementVelocity, 1)) {
      CallVoid(set_velocity, g_roots.movement, Vec3{0.0f, 0.0f, 0.0f});
    } else {
      full = false;
    }
    if (void* clear = Method(kMovementClear, 0)) {
      CallVoid(clear, g_roots.movement);
    } else {
      full = false;
    }
    if (g_flags_saved) {
      VoidMethod1(kMovementGroundSet, g_roots.movement, g_old_ground);
      VoidMethod1(kMovementCollisionSet, g_roots.movement, g_old_collision);
    }
  } else {
    full = false;
  }

  // 2) CharacterControlProperty（PC movement.cpp:182-184：先 gravity 再 enable）
  if (g_flags_saved && SameClass(g_roots.character, g_roots.klass_character)) {
    VoidMethod1(kCharacterGravity, g_roots.character, g_old_gravity);
    VoidMethod1(kCharacterEnable, g_roots.character, g_old_movement);
  } else if (g_flags_saved) {
    full = false;
  }

  // 3) BaseData（PC movement.cpp:185：CanBeCollisionChecked=旧）
  if (g_flags_saved) {
    VoidMethod1(kDataCollision, g_roots.data, g_old_data_collision);
  }

  // (c) 插值残留还原：只在读到 None(0) 时写回，不覆盖游戏飞行途中自己设的模式。
  if (g_interp_saved && g_old_interpolation != 0 && movement_ok) {
    if (void* get_interp = Method(kMovementInterpGet, 0); get_interp != nullptr &&
        CallR<int>(get_interp, g_roots.movement) == 0) {
      if (void* set_interp = Method(kMovementInterpSet, 1)) {
        CallVoid(set_interp, g_roots.movement, g_old_interpolation);
      }
    }
  }

  // (b) 安卓补充：MoveProperty.<Velocity> 再清零一次。
  if (SameClass(g_roots.move, g_roots.klass_move) && HasField(kMoveVelocity)) {
    WriteVec3(g_roots.move, Field(kMoveVelocity), Vec3{0.0f, 0.0f, 0.0f});
  }

  // 4) PC 的逆序写回（movement.cpp:186-187）。写之前逐条比对对象头 klass，
  //    对象已被回收复用的条目直接跳过（宁可不还原，也不写野指针）。
  bool fields_restored = true;
  for (auto it = g_saved_fields.rbegin(); it != g_saved_fields.rend(); ++it) {
    if (it->owner == nullptr || it->klass == nullptr || it->size > sizeof(it->bytes) ||
        ObjectClass(it->owner) != it->klass) {
      fields_restored = false;
      continue;
    }
    std::memcpy(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(it->owner) + it->offset),
                it->bytes, it->size);
  }
  if (!fields_restored) {
    LogOnce("flight:restore:fields",
            "[Kibo/movement] 自由移动关闭：部分保存字段所属对象已失效，已跳过写回（不写已回收对象）");
    full = false;
  }

  // ControlProperty.SetCanUseGravity(false) 的逆操作兜底：只有 counter 字段没进保存表时才补，
  // 否则会和上面按字节写回的 counter 冲突（SetCanUseGravity(true) 就是 counter--）。
  if (g_control_gravity_disabled && !g_control_counter_saved &&
      SameClass(g_roots.control, g_roots.klass_control)) {
    VoidMethod1(kControlGravity, g_roots.control, true);
  }

  // 关闭日志：回读刚写回的开关，实机一眼能核对（正常应与「进入飞行前」一致）。
  if (g_flags_saved) {
    void* movement_read = movement_ok ? g_roots.movement : nullptr;
    void* character_read = SameClass(g_roots.character, g_roots.klass_character) ? g_roots.character
                                                                                : nullptr;
    // 地面约束的 getter 带 _unconstrainedTimer 条件，可能读 0；字段值才是真正写回去的东西，
    // 两个都打出来便于区分「没恢复」和「在落地缓冲期」。
    const bool constrained_raw = movement_read != nullptr && HasField(kMovementConstrainedField) &&
                                 ReadBool(movement_read, Field(kMovementConstrainedField));
    LOGI("[Kibo/movement] 自由移动关闭恢复回读：碰撞=%d 可移动=%d 重力=%d 数据碰撞=%d 地面约束(getter/字段)=%d/%d（进入飞行前：地面=%d 碰撞=%d 可移动=%d 重力=%d 数据碰撞=%d）",
         ReadSwitch(kMovementCollisionGet, movement_read) ? 1 : 0,
         ReadSwitch(kCharacterGetEnable, character_read) ? 1 : 0,
         ReadSwitch(kCharacterGetGravity, character_read) ? 1 : 0,
         ReadSwitch(kDataGetCollision, g_roots.data) ? 1 : 0,
         ReadSwitch(kMovementGroundGet, movement_read) ? 1 : 0, constrained_raw ? 1 : 0,
         g_old_ground ? 1 : 0, g_old_collision ? 1 : 0, g_old_movement ? 1 : 0,
         g_old_gravity ? 1 : 0, g_old_data_collision ? 1 : 0);
  }

  // 5) PC movement.cpp:188-189 的 flight_*.Reset()
  g_saved_fields.clear();
  g_roots = FlightRoots{};
  g_flags_saved = false;
  g_interp_saved = false;
  g_control_gravity_disabled = false;
  g_control_counter_saved = false;
  if (!full) {
    LogOnce("flight:restore:partial",
            "[Kibo/movement] 自由移动关闭：部分恢复未完成（方法/对象缺失），已按可用的部分写回");
  }
  return full;
}

// PC FlightTick：相机 forward/right 决定平面方向，升降 = 跳跃/闪避键（PC 的 Space/Ctrl），
// 位移 = speed * (加速档?2:1) * dt * direction / |direction|，然后写位置，最后清 Velocity。
bool TickFlight(float dt) {
  if (!g_flying.load(std::memory_order_relaxed)) return true;
  Player player;
  if (!ReadPlayer(player)) return LogFailOnce("flight:player", "读取受控角色失败，自由飞行本帧跳过");
  if (player.data != g_roots.data) {
    RestoreFlight();
    if (!EnterFlight(player)) return false;
  }
  Vec3 forward{0.0f, 0.0f, 1.0f};
  Vec3 right{1.0f, 0.0f, 0.0f};
  if (void* get_main = Method(kCameraMain, 0)) {
    void* camera = CallR<void*>(get_main);
    if (void* get_transform = Method(kComponentTransform, 0); camera != nullptr && get_transform != nullptr) {
      void* transform = CallR<void*>(get_transform, camera);
      if (transform != nullptr) {
        if (void* get_forward = Method(kTransformForward, 0)) {
          forward = CallR<Vec3>(get_forward, transform);
        }
        if (void* get_right = Method(kTransformRight, 0)) {
          right = CallR<Vec3>(get_right, transform);
        }
      }
    }
  }
  float f = 0.0f;
  float r = 0.0f;
  ResolveFlightAxis(f, r);  // 游戏输入轴（OnAxisEvent）> 轮询摇杆 > 手动 SetFlightInput
  const float u = ResolveFlightVertical();  // 跳跃/飞行上升 = +1，闪避/飞行下降 = -1（PC 的 Space/Ctrl）
  // jshook 同款：先清掉玩家自己的摇杆输入，避免自由飞行时角色仍在走。
  ClearPlayerMoveAxis(player);
  const Vec3 direction{forward.x * f + right.x * r, forward.y * f + right.y * r + u,
                       forward.z * f + right.z * r};
  const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y +
                                 direction.z * direction.z);
  if (length > 0.0001f) {
    const float boost = ResolveFlightBoost() ? 2.0f : 1.0f;  // PC 的 Shift 加速档
    const float scale = g_flight_speed.load() * boost * dt / length;
    g_flight_position.x += direction.x * scale;
    g_flight_position.y += direction.y * scale;
    g_flight_position.z += direction.z * scale;
  }
  if (!Position(player, g_flight_position)) return false;
  // jshook 同款：实体级落位（forceMovement=true），保证模型/实体同步跟上目标点；
  // 与上面 PC Position() 写的是同一个坐标，不会互相拉扯。
  if (void* set_position = Method(kEntitySetPosition, 2)) {
    CallVoid(set_position, player.entity, g_flight_position, true);
  }
  // MoveProperty.<Velocity> 清零，避免被物理继续拖走（同 PC FlightTick 末尾）。
  if (HasField(kMoveProperty) && HasField(kMoveVelocity)) {
    void* move = game::ReadPtr(player.data, Field(kMoveProperty));
    if (move != nullptr) WriteVec3(move, Field(kMoveVelocity), Vec3{0.0f, 0.0f, 0.0f});
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------- 可用性（与 PC BindRuntimeMetadata 末尾的 group() 一致）
bool AvailableGameSpeed() {
  return CheckNeeds("movement.gameSpeed", {{kTimeAdd, 6}, {kTimeRemove, 1}});
}

bool AvailableMoveSpeed() {
  return CheckNeeds("movement.moveSpeed", {{kControlling, 0},
                                            {kHandleValid, 0},
                                            {kHandleEntity, 0},
                                            {kSpeedData, 1},
                                            {kSpeedAdd, 2},
                                            {kSpeedRemove, 2},
                                            {kEntityData, -1},
                                            {kAliveProperty, -1},
                                            {kBattleRatio, -1}});
}

// PC group({"infiniteSprint"},{"skill.slot","cooldown.charge","cooldown.time","cooldown.notify",
//                             "mount.dodge","mount.stamina","pet.stamina"})
bool AvailableSprint() {
  return CheckNeeds("movement.infiniteSprint", {{kSkillSlot, 1},
                                                 {kCooldownCharge, 1},
                                                 {kCooldownTime, 1},
                                                 {kCooldownNotify, 0},
                                                 {kDodgeCooldown, 2},
                                                 {kMountStaminaSet, 1},
                                                 {kPetStaminaSet, 1},
                                                 {kMountProperty, -1},
                                                 {kMountStamina, -1},
                                                 {kMountMaxStamina, -1},
                                                 {kPetStamina, -1}});
}

// PC group({"freeMove","flightSpeed"}, {...,"position.set"})；其余是本实现额外用到的 getter。
bool AvailableFlight() {
  return CheckNeeds("movement.freeMove", {{kControlling, 0},
                                           {kHandleValid, 0},
                                           {kHandleEntity, 0},
                                           {kEntityMovement, 0},
                                           {kMovementPosition, 0},
                                           {kMovementSetPosition, 2},
                                           {kMovementVelocity, 1},
                                           {kMovementClear, 0},
                                           {kMovementInterpGet, 0},
                                           {kMovementInterpSet, 1},
                                           {kMovementGroundGet, 0},
                                           {kMovementGroundSet, 1},
                                           {kMovementCollisionGet, 0},
                                           {kMovementCollisionSet, 1},
                                           {kCharacterGetEnable, 0},
                                           {kCharacterEnable, 1},
                                           {kCharacterGetGravity, 0},
                                           {kCharacterGravity, 1},
                                           {kControlGravity, 1},
                                           {kDataGetCollision, 0},
                                           {kDataCollision, 1},
                                           {kDataPosition, 1},
                                           {kWorldPosition, 0},
                                           {kPositionSet, 2},
                                           {kEntityData, -1},
                                           {kCharacterControl, -1},
                                           {kControlProperty, -1},
                                           {kMoveProperty, -1},
                                           {kMoveIgnoreBarrier, -1},
                                           {kMoveOpenOrca, -1},
                                           {kMoveGravity, -1}});
}

// ---------------------------------------------------------------- 控件
bool SetGameSpeed(bool on) {
  if (on) {
    if (!AvailableGameSpeed()) return false;
    if (!ApplyTime()) return false;
    g_game_speed_on.store(true);
    return true;
  }
  g_game_speed_on.store(false);
  RestoreTime();
  return true;
}

bool SetGameMultiplier(float value) {
  if (!(value >= 0.1f && value <= 10.0f)) {
    return LogFailOnce("time:range", "游戏速度倍率必须在 0.1..10");
  }
  g_game_speed = value;
  if (g_game_speed_on.load()) {
    if (!ApplyTime()) return false;
  }
  return true;
}

bool SetMoveSpeed(bool on) {
  if (on) {
    if (!AvailableMoveSpeed()) return false;
    g_speed_on.store(true);
    if (!ApplySpeed()) {
      g_speed_on.store(false);
      return false;
    }
    return true;
  }
  g_speed_on.store(false);
  RestoreSpeedForce();
  return true;
}

bool SetMoveMultiplier(float value) {
  if (!(value >= 1.0f && value <= 20.0f)) {
    return LogFailOnce("speed:range", "移速倍率必须在 1..20");
  }
  g_move_multiplier = value;
  if (g_speed_on.load()) {
    if (!ApplySpeed()) return false;
  }
  return true;
}

bool SetInfiniteSprint(bool on) {
  if (on) {
    if (!AvailableSprint()) return false;
    if (!EnableSprint()) return false;
    g_sprint_on.store(true);
    SprintTick();  // PC: Set("infiniteSprint",1) -> EnableSprint(); SprintTick(PlayerNow());
    return true;
  }
  g_sprint_on.store(false);
  return true;
}

bool SetFreeMove(bool on) {
  if (on) {
    if (!AvailableFlight()) return false;
    // 已经在飞行：直接返回成功（菜单可能重复下发同一开关；PC 的 EnterFlight 遇到
    // 「状态未恢复」会抛错，这里幂等，避免重复打开时刷失败日志 / 半状态）。
    if (g_flying.load(std::memory_order_relaxed) && g_roots.data != nullptr) return true;
    // 输入源：装 InputManager.OnKeyEvent/OnAxisEvent hook（jshook 同款），
    // 轮询（GetKeyCache / LJoystick.Direction）作兜底；实机从下面那行日志确认哪条链路生效。
    const bool poll_ok = JoystickPollAvailable();
    const bool hooks_ok = EnsureInputHooks();
    if (!poll_ok && !hooks_ok) {
      LogOnce("flight:no-input",
              "未找到游戏摇杆输入源（JoystickManager/LJoystick 与输入事件 hook 都不可用），自由移动保持悬停");
    }
    Player player;
    if (!ReadPlayer(player)) {
      return LogFailOnce("flight:player:enable", "没有受控角色，自由移动暂不可用");
    }
    if (!EnterFlight(player)) return false;
    g_flying.store(true);
    LOGI("[Kibo/movement] 自由移动已开启：位置=(%.1f, %.1f, %.1f) 速度=%.1fm/s 按键=%s 轴=%s",
         g_flight_position.x, g_flight_position.y, g_flight_position.z, g_flight_speed.load(),
         g_key_hook.load() ? "OnKeyEvent" : "GetKeyCache轮询",
         g_axis_hook.load() ? "OnAxisEvent" : (JoystickPollAvailable() ? "摇杆轮询" : "手动"));
    return true;
  }
  // 先停飞行：之后 TickFlight 首行直接 return，不再每帧 SetPosition。
  g_flying.store(false);
  const bool restored = RestoreFlight();
  ResetFlightInput();
  if (restored) {
    LOGI("[Kibo/movement] 自由移动已关闭：不再每帧写位置，速度/累积力/摇杆轴已清零，碰撞+重力+移动已恢复（角色随重力落地）");
  } else {
    LOGW("[Kibo/movement] 自由移动已关闭：保存的角色对象已失效，本次跳过写回（不写已回收对象），详见 flight:restore:* 日志");
  }
  return true;
}

bool SetFlightSpeed(float value) {
  if (!(value >= 0.1f && value <= 200.0f)) {
    return LogFailOnce("flight:range", "飞行速度必须在 0.1..200");
  }
  g_flight_speed.store(value);
  return true;
}

void SetFlightInput(float forward, float strafe, float up, bool boost) {
  SetFlightInputInternal(forward, strafe, up, boost);
}

// ---------------------------------------------------------------- 每帧 / 恢复
// PC Tick(): flying -> speed_on -> sprint_on（顺序一致）
void TickMove(float dt) {
  if (!(dt > 0.0f) || dt > 0.1f) dt = 0.016f;
  if (g_flying.load(std::memory_order_relaxed)) TickFlight(dt);
  if (g_speed_on.load(std::memory_order_relaxed)) {
    Player player;
    if (ReadPlayer(player) && HasField(kAliveProperty)) {
      void* alive = game::ReadPtr(player.data, Field(kAliveProperty));
      if (alive != nullptr && alive != g_speed_owner) ApplySpeed();
    }
  }
  if (g_sprint_on.load(std::memory_order_relaxed)) SprintTick();
}

void RestoreAll() {
  g_flying.store(false);
  RestoreFlight();
  ResetFlightInput();
  g_speed_on.store(false);
  RestoreSpeedForce();
  g_game_speed_on.store(false);
  RestoreTime();
  g_sprint_on.store(false);
  g_pet_owner = nullptr;
  g_pet_max_stamina = 0.0f;
}

}  // namespace move
}  // namespace movement
}  // namespace features
}  // namespace kibo
