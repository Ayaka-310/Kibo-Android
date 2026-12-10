// 战斗功能公共定义（Kibo src/features/battle.cpp 的安卓移植公共层）
//
// 设计要点：
//  - 全部游戏名字走 kibo::game（RVA/字段表由 native/src/names 提供），代码里不写偏移；
//  - 名字解析失败/调用失败 → RegisterFeature 报告"不可用" + 只 log 一次，绝不崩；
//  - 属性 token（AddBattlePropertyForceValue / RemoveBattlePropertyForceValue）按
//    movement.cpp 的 speed.data/add/remove 模式保存并在关闭时回收；
//  - 周期应用全部在后台线程（150ms，dispatch 后台线程驱动），不在渲染线程；
//  - 静态字段（EntityManager.<MainPlayer> / m_IsHeroIgnoreHurt、ECampType 枚举常量）
//    没有读取入口：相关处按注释降级处理，不硬读。
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
namespace battle {

// ---------------------------------------------------------------- 常量
// 游戏类名统一前缀
constexpr const char* kBigWorld = "Lens.Gameplay.Modules.BigWorld.";

// IL2CPP 对象/数组/List 的内存布局（Unity 2021+ arm64，与 dump 的 List<T> 布局一致；
// 名字库里泛型实例没有可调用 RVA，所以遍历 List 只能直接读布局，避免需要真实 MethodInfo）。
constexpr uintptr_t kListItemsOff = 0x10;   // List<T>._items
constexpr uintptr_t kListSizeOff = 0x18;    // List<T>._size
constexpr uintptr_t kArrayLenOff = 0x18;    // T[].max_length
constexpr uintptr_t kArrayDataOff = 0x20;   // T[].vector
constexpr uintptr_t kStringLenOff = 0x10;   // System.String.length
constexpr uintptr_t kStringDataOff = 0x14;  // System.String.chars (UTF-16)

// Kibo 使用的属性 id（battle.compatibility.profile.json）
constexpr int kPropertyEnergyMaximum = 6;
constexpr int kPropertyCriticalRate = 7;
constexpr float kCriticalRateValue = 10000.0f;
// Multi-hit 克隆时清零的 verify 前缀字节数（profile.verifyResetPrefixBytes）
constexpr int kVerifyResetPrefixBytes = 8;
// CustomBattleVerifyInfo / CollisionInfo 结构大小（profile.fields.*.size）
constexpr int kVerifyBytes = 40;
constexpr int kCollisionBytes = 48;
// ECampType 枚举值（dump.cs；Kibo 运行期读静态常量，这里没有静态字段入口，按 dump 固化）
constexpr int kCampMonster = 1;
constexpr int kCampBlue = 6;
constexpr int kCampMonster2 = 7;

// ---------------------------------------------------------------- 功能表
enum FeatureIndex : int {
  kGod = 0,
  kStealth,
  kMultiHit,
  kForceBreak,
  kAlwaysCrit,
  kNoSkillCd,
  kCatchNoCd,
  kInfiniteSp,
  kForceOutBattle,
  kDuelWin,
  kMonsterPassive,
  kFeatureCount
};

struct Feature {
  std::atomic<bool> available{false};  // 菜单显示"已接入"的依据
  std::atomic<bool> enabled{false};    // 用户开关（菜单线程写）
  std::atomic<bool> applied{false};    // 后台线程当前是否已生效（用于关闭时回收）
  std::atomic<bool> logged{false};     // 失败只 log 一次
  std::string reason;                  // 不可用原因（供文档/后续 IPC 使用，g.mu 保护）
};

// ---------------------------------------------------------------- 已解析绑定
struct EntityApi {
  void* controlling = nullptr;       // EntityManager::get_ControllingEntity
  void* controlling_hero = nullptr;  // EntityManager::get_ControllingHeroEntity
  void* handle_entity = nullptr;     // EntityHandle::get_entity
  uintptr_t data_off = 0;            // Entity::data
  bool data_ok = false;
  void* base_entity_id = nullptr;    // BaseData::get_entityId
  void* base_camp = nullptr;         // BaseData::get_campType
  void* alive_control = nullptr;     // AliveData::get_controlProperty
  void* alive_prop = nullptr;        // AliveData::get_aliveProperty
  void* alive_ai = nullptr;          // AliveData::get_aiProperty
  void* alive_owner = nullptr;       // AliveData::get_owner
  void* object_get_type = nullptr;   // System.Object::GetType
  void* type_full_name = nullptr;    // System.RuntimeType::get_FullName
  // AliveProperty / AliveData 通用字段
  uintptr_t off_hp = 0;              // AliveProperty::m_hp
  uintptr_t off_dmg_index = 0;       // AliveProperty::m_totalDamageIndexValue
  uintptr_t off_is_kill = 0;         // AliveData::IsBeKill
  bool alive_fields_ok = false;
};

struct GodApi {
  void* set_ignore_hurt = nullptr;   // EntityManager::SetHeroIgnoreHurt(bool) 静态
  void* mi = nullptr;                // 对应的 MethodInfo（IL2CPP 隐藏参数）
};

struct StealthApi {
  void* add = nullptr;               // ControlProperty::AddStealthCounter
  void* remove = nullptr;            // ControlProperty::RemoveStealthCounter
  void* mi_add = nullptr;
  void* mi_remove = nullptr;
  uintptr_t count_off = 0;           // ControlProperty::m_stealthCounter
  bool count_ok = false;
};

struct MultiHitApi {
  void* execute = nullptr;           // AliveElementSystem::OnExecuteDamageElement
  void* execute2 = nullptr;          // AliveElementSystem::ExecuteDamageElement（安卓实际走这个）
  void* original2 = nullptr;         // 第二个入口的原函数
  void* copy_to = nullptr;           // DamageElement::CopyTo(ref)
  void* set_executor = nullptr;      // BaseElement::SetExecutor(4)
  void* set_verify = nullptr;        // BaseElement::set_elementVerifyInfo(value)
  void* set_collision = nullptr;     // DamageElementBase::SetCurrentCollisionInfo(value)
  void* pool_get = nullptr;          // Lens.Framework.ClassManager::Get(Type) 静态
  void* pool_free = nullptr;         // Lens.Framework.ClassManager::Free(object) 静态
  void* damage_class = nullptr;      // 实际用到的是类型名比较，这里仅记录
  void* damage_type = nullptr;       // DamageElement 的 System.Type 缓存（detour 用）
  void* damage_klass = nullptr;      // DamageElement 的对象头 klass 指针缓存（detour 用）
  bool fields_ok = false;
  // BaseElement / DamageElementBase 字段
  uintptr_t off_attacker = 0, off_executor = 0, off_source = 0, off_creator = 0;
  uintptr_t off_verify = 0, off_collision = 0, off_layers = 0, off_parent_uid = 0;
  uintptr_t off_crit_random = 0, off_collision_type = 0;
  uintptr_t off_executed = 0, off_free = 0, off_remote = 0, off_use_shake = 0;
  uintptr_t off_system_alive_data = 0;
  bool system_alive_data_ok = false;
  // 运行期
  void* original = nullptr;          // trampoline
  bool hook_ready = false;           // MH_Create/Enable 成功
  bool hook_failed = false;
};

struct BreakApi {
  uintptr_t off_force = 0;     // AliveProperty::m_forceBreak
  uintptr_t off_lock = 0;      // AliveProperty::m_lockBreakWeakPoint
  uintptr_t off_cannot = 0;    // ControlProperty::cannotBreakCounter
  uintptr_t off_immune = 0;    // ControlProperty::immuneWeakPointDamageCouter
  bool fields_ok = false;
  void* get_monsters = nullptr;  // EntityManager::GetAllMonsters 静态
};

struct CritApi {
  void* add = nullptr;         // AliveProperty::AddBattlePropertyForceValue
  void* remove = nullptr;      // AliveProperty::RemoveBattlePropertyForceValue
  void* mi_add = nullptr;
  void* mi_remove = nullptr;
  void* data = nullptr;        // AliveProperty::GetBattlePropertyData
  uintptr_t off_use_max = 0;   // BattlePropertyData::<useMaximumValue>k__BackingField
  bool field_ok = false;
  // token 回收状态（只在后台线程访问）
  void* alive = nullptr;
  void* property = nullptr;
  int token = -1;
  bool saved_max = false;
};

struct CooldownApi {
  void* clear_all = nullptr;   // SkillCDManager::ClearAllSkillCoolDown 静态
  void* clear_uuid = nullptr;  // SkillCDManager::ClearCD(ulong) 静态
  void* min_set = nullptr;     // AliveProperty::SetSkillMinCdPer(int)
  uintptr_t off_min_cd = 0;    // AliveProperty::<skillMinCdPer>k__BackingField
  bool min_cd_ok = false;
  uintptr_t off_uuid = 0;      // AliveData::UUID
  bool uuid_ok = false;
  // 回收状态
  void* alive = nullptr;
  int saved_min_cd = 0;
};

struct CatchApi {
  void* update = nullptr;      // PlayerData::UpdateCatchCoolDown(float)
  uintptr_t off_cd = 0;        // PlayerData::m_catchCoolDown
  uintptr_t off_time = 0;      // PlayerData::<catchCdTime>k__BackingField
  uintptr_t off_break = 0;     // PlayerData::CatchCDBreakUpdate
  bool ok = false;
};

struct EnergyApi {
  void* get = nullptr;         // AliveProperty::GetBattlePropertyCurrentValue(3)
  void* setsp = nullptr;       // AliveProperty::SetSp(float,bool)
  void* get_maxsp = nullptr;   // AliveProperty::get_maxSp()（读上限用，可选）
  uintptr_t off_sp = 0;        // AliveProperty::m_sp
  bool ok = false;
};

struct OutApi {
  void* out_battle = nullptr;  // BattleManager::ForceOutBattle 静态
};

struct DuelApi {
  void* get_duel = nullptr;    // KiboDuelAPI::get_m_KiboDuelMgr
  void* get_ring = nullptr;    // KiboDuelAPI::get_m_KiboRingSimulatorMgr
  void* get_nest = nullptr;    // KiboDuelAPI::get_m_NestCoopKiboDuelMgr
  void* get_arena = nullptr;   // KiboDuelAPI::get_m_KiboDuelArenaMgr
  void* is_duel = nullptr;     // KiboDuelAPI::IsInKiBoDuel 静态
  void* is_nest = nullptr;     // KiboDuelAPI::IsInNestCoop 静态
  void* is_arena = nullptr;    // KiboDuelAPI::IsInKiBoArena 静态
  void* duel_is = nullptr;     // KiBoDuelSceneManager::IsInKiBoDuel
  void* duel_tower = nullptr;  // KiBoDuelSceneManager::GetEnemyTowerId
  void* duel_end = nullptr;    // KiBoDuelSceneManager::EndKiboDuel(bool)
  void* ring_is = nullptr;     // KiboRingSimulatorSceneManager::IsInKiBoDuel
  void* ring_force = nullptr;  // KiboRingSimulatorSceneManager::ForceEnd(bool)
  void* nest_is = nullptr;     // NestCoopKiboDuelMgr::IsInKiBoDuel
  void* nest_boss = nullptr;   // NestCoopKiboDuelMgr::GetBossEntityId
  void* arena_is = nullptr;    // KiboDuelArenaManager::IsInKiBoDuel
  void* arena_player = nullptr;  // GetEnemyPlayerControllingEntity
  void* arena_list = nullptr;    // GetEnemyListEnitityId
  void* api_end = nullptr;     // KiboDuelAPI::EndKiboDuel(bool) 静态
  void* kill = nullptr;        // EntityUtility::KillAliveEntity(2) 静态
  void* get_alive = nullptr;   // EntityManager::GetAliveEntity(int) 静态
};

struct PassiveApi {
  void* threat = nullptr;      // AIProperty::SetThreatDisabled(bool)
  void* alert = nullptr;       // AIProperty::SetAlertDisabled(bool)
  void* token = nullptr;       // AIProperty::SetHasAttackToken(bool)
  void* can_attack = nullptr;  // ControlProperty::SetCanAttack(bool)
  void* can_skill = nullptr;   // ControlProperty::SetCanSkill(bool)
  uintptr_t off_target = 0;    // AIProperty::<targetEntity>k__BackingField
  uintptr_t off_move_target = 0;
  uintptr_t off_bt_target = 0; // AIProperty::behaviorTreeTargetEntityId
  uintptr_t off_threat = 0;    // AIProperty::<isThreatDisabled>k__BackingField
  uintptr_t off_alert = 0;     // AIProperty::<isAlertDisabled>k__BackingField
  uintptr_t off_has_token = 0; // AIProperty::<hasAttackToken>k__BackingField
  uintptr_t off_freeze_map = 0;  // ControlProperty::m_skillSlotFreezeMap
  bool ok = false;
};

// 周期恢复用的快照（Kibo 用 GC handle 保活；这里没有 gchandle API，
// 只在对象仍出现在游戏实体列表里时才写回，避免写已释放对象）
struct BreakTarget {
  void* alive = nullptr;
  void* control = nullptr;
  bool force = false, locked = false;
  int cannot = 0, immune = 0;
};

struct PassiveTarget {
  void* ai = nullptr;
  void* control = nullptr;
  bool threat = false, alert = false;
  bool attack_blocked = false, skill_blocked = false;
};

struct Engine {
  std::mutex mu;                    // 保护 解析/设置/快照
  bool resolve_tried = false;
  std::atomic<bool> resolved{false};
  std::atomic<uint64_t> last_resolve_ms{0};

  EntityApi entity;
  GodApi god;
  StealthApi stealth;
  MultiHitApi multi;
  BreakApi brk;
  CritApi crit;
  CooldownApi cd;
  CatchApi catch_cd;
  EnergyApi energy;
  OutApi out;
  DuelApi duel;
  PassiveApi passive;

  Feature features[kFeatureCount];

  std::atomic<int> multi_count{3};
  std::atomic<int> pending_action{0};  // 0=无 1=强制脱战 2=对决秒胜
  std::atomic<int> proc_state{-1};              // -1 未知 / 0 非游戏进程 / 1 游戏进程
  std::atomic<uint64_t> proc_checked_ms{0};

  // 周期状态（只在后台线程访问）
  void* stealth_control = nullptr;
  std::vector<BreakTarget> break_targets;
  std::vector<PassiveTarget> passive_targets;
  unsigned tick = 0;
};
extern Engine g;

// ---------------------------------------------------------------- 内存辅助（offset 均来自 game::FieldOffset）
inline uint8_t* At(void* obj, uintptr_t off) {
  return reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(obj) + off);
}
inline bool ReadBoolRaw(void* obj, uintptr_t off) {
  return obj && off && (*At(obj, off) != 0);
}
inline int32_t ReadI32Raw(void* obj, uintptr_t off) {
  int32_t v = 0;
  if (obj) std::memcpy(&v, At(obj, off), sizeof(v));
  return v;
}
inline uint64_t ReadU64Raw(void* obj, uintptr_t off) {
  uint64_t v = 0;
  if (obj) std::memcpy(&v, At(obj, off), sizeof(v));
  return v;
}
inline void* ReadPtrRaw(void* obj, uintptr_t off) {
  void* v = nullptr;
  if (obj) std::memcpy(&v, At(obj, off), sizeof(v));
  return v;
}
inline void WritePtrRaw(void* obj, uintptr_t off, void* v) {
  if (obj) std::memcpy(At(obj, off), &v, sizeof(v));
}
inline void WriteBoolRaw(void* obj, uintptr_t off, bool v) {
  if (obj) std::memset(At(obj, off), v ? 1 : 0, 1);
}
inline void WriteI32Raw(void* obj, uintptr_t off, int32_t v) {
  if (obj) std::memcpy(At(obj, off), &v, sizeof(v));
}
inline void WriteU64Raw(void* obj, uintptr_t off, uint64_t v) {
  if (obj) std::memcpy(At(obj, off), &v, sizeof(v));
}
inline float ReadF32Raw(void* obj, uintptr_t off) {
  float v = 0.0f;
  if (obj) std::memcpy(&v, At(obj, off), sizeof(v));
  return v;
}
inline void WriteF32Raw(void* obj, uintptr_t off, float v) {
  if (obj) std::memcpy(At(obj, off), &v, sizeof(v));
}
inline void ReadBytesRaw(void* obj, uintptr_t off, void* dst, size_t n) {
  if (obj && dst) std::memcpy(dst, At(obj, off), n);
}
inline void WriteBytesRaw(void* obj, uintptr_t off, const void* src, size_t n) {
  if (obj && src) std::memcpy(At(obj, off), src, n);
}

// 托管字符串（System.String）→ std::string（UTF-16LE → UTF-8）
inline std::string ManagedString(void* str) {
  std::string out;
  if (!str) return out;
  int32_t len = ReadI32Raw(str, kStringLenOff);
  if (len <= 0 || len > 4096) return out;
  const uint16_t* chars = reinterpret_cast<const uint16_t*>(At(str, kStringDataOff));
  for (int32_t i = 0; i < len; ++i) {
    uint32_t c = chars[i];
    if (c < 0x80) {
      out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (c >> 6)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len) {
      uint32_t lo = chars[++i];
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
      } else {
        out.push_back('?');
      }
    } else {
      out.push_back(static_cast<char>(0xE0 | (c >> 12)));
      out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
  }
  return out;
}

// IL2CPP 托管方法 ABI：实例方法 (this, args..., const MethodInfo*)，
// 静态方法 (args..., const MethodInfo*)。game_api.hpp 的 Invoke<R> 不追加 MethodInfo
// （且 R=void 时 R{} 不合法），这里统一追加 nullptr —— 非泛型 AOT 方法不会用到它，
// 与 game_api.hpp 注释「传 method_info=nullptr 通常可行」一致。
// 之前这里固定传 nullptr 作为 IL2CPP 隐藏的 MethodInfo 参数 —— 大多数方法不用它，
// 但用到的方法（泛型/类型初始化）会直接崩在游戏代码里（19:20 tombstone）。
// 现在用 MethodInfoForPointer 反查真实的 MethodInfo（game::Method 解析时自动登记）。
template <class R, class... A>
inline R CallR(void* fn, A... args) {
  if (!fn) return R{};
  try {
    return reinterpret_cast<R (*)(A..., const void*)>(fn)(
        args..., kibo::game::MethodInfoForPointer(fn));
  } catch (...) {  // 托管异常不能逃出 detour/帧回调，否则 abort
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/battle] 调用抛异常（已捕获）：fn=%p", fn);
    return R{};
  }
}
template <class... A>
inline void CallVoid(void* fn, A... args) {
  if (fn) {
    try {
      reinterpret_cast<void (*)(A..., const void*)>(fn)(
          args..., kibo::game::MethodInfoForPointer(fn));
    } catch (...) {
      static std::atomic<int> s_logged{0};
      if (s_logged.fetch_add(1) < 8) LOGW("[Kibo/battle] 调用抛异常（已捕获）：fn=%p", fn);
    }
  }
}

// 运行期类型名（System.Object.GetType().FullName）。取不到返回空串。
std::string TypeName(void* obj);

// ---------------------------------------------------------------- 实体/数据访问（基于只读字段与属性 getter）
inline void* HandleEntity(void* handle) {
  if (!handle || !g.entity.handle_entity) return nullptr;
  return CallR<void*>(g.entity.handle_entity, handle);
}
inline void* DataFromHandle(void* handle) {
  void* entity = HandleEntity(handle);
  if (!entity || !g.entity.data_ok) return nullptr;
  return ReadPtrRaw(entity, g.entity.data_off);
}
inline void* OwnerHandle(void* data) {
  if (!data || !g.entity.alive_owner) return nullptr;
  return CallR<void*>(g.entity.alive_owner, data);
}
inline void* ControlledData() {
  void* handle = nullptr;
  if (g.entity.controlling_hero) handle = CallR<void*>(g.entity.controlling_hero);
  if (!handle && g.entity.controlling) handle = CallR<void*>(g.entity.controlling);
  return DataFromHandle(handle);
}
inline void* AliveOf(void* data) {
  if (!data || !g.entity.alive_prop) return nullptr;
  return CallR<void*>(g.entity.alive_prop, data);
}
inline void* ControlOf(void* data) {
  if (!data || !g.entity.alive_control) return nullptr;
  return CallR<void*>(g.entity.alive_control, data);
}
inline void* AiOf(void* data) {
  if (!data || !g.entity.alive_ai) return nullptr;
  return CallR<void*>(g.entity.alive_ai, data);
}
inline int32_t EntityId(void* data) {
  if (!data || !g.entity.base_entity_id) return 0;
  return CallR<int32_t>(g.entity.base_entity_id, data);
}
inline int32_t CampType(void* data) {
  if (!data || !g.entity.base_camp) return 0;
  return CallR<int32_t>(g.entity.base_camp, data);
}

// 遍历 List<EntityHandle> / List<int>（直接读 List/数组布局，避免泛型 MethodInfo）。
template <class F>
inline void ForEachEntity(void* list, F&& fn) {
  if (!list) return;
  void* items = ReadPtrRaw(list, kListItemsOff);
  int32_t size = ReadI32Raw(list, kListSizeOff);
  if (!items || size <= 0) return;
  int32_t cap = ReadI32Raw(items, kArrayLenOff);
  if (size > cap) size = cap;
  const uintptr_t base = reinterpret_cast<uintptr_t>(items) + kArrayDataOff;
  for (int32_t i = 0; i < size; ++i) {
    void* handle = *reinterpret_cast<void**>(base + static_cast<uint64_t>(i) * 8u);
    if (handle) fn(handle);
  }
}

template <class F>
inline void ForEachInt(void* list, F&& fn) {
  if (!list) return;
  void* items = ReadPtrRaw(list, kListItemsOff);
  int32_t size = ReadI32Raw(list, kListSizeOff);
  if (!items || size <= 0) return;
  int32_t cap = ReadI32Raw(items, kArrayLenOff);
  if (size > cap) size = cap;
  const uintptr_t base = reinterpret_cast<uintptr_t>(items) + kArrayDataOff;
  for (int32_t i = 0; i < size; ++i) {
    int32_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(base + static_cast<uint64_t>(i) * 4u), 4);
    fn(value);
  }
}

// ---------------------------------------------------------------- 对外/模块接口
// 注册 17 个菜单控件 + battle.monsterPassive 的可用性（幂等；库加载时自动执行一次）。
void RegisterControls();
// RVA 表就绪后解析一次名字。未就绪时不解析、不写负缓存。
void EnsureResolved();
// 周期驱动的重试入口：名字表晚就绪时每 2s 试一次，成功后不再解析。
void ResolveIfNeeded();
// 菜单/设置层入口：control_id 与 spec/menu.json 一致。不可用/未知返回 false（不 log）。
bool SetValue(const char* control_id, double value);
// 按钮类控件：battle.forceOutBattle / battle.duelWin（排队，由下一次 Tick 执行）
bool Action(const char* control_id);
// 兼容入口：周期驱动统一由 kibo::features::TickAll（150ms 后台线程）调用，
// 这里不再起自己的线程。
void StartWorker();
// 关闭：回收所有 token、恢复字段
void StopAll();

// 各模块（battle_invincible.cpp / battle_props.cpp / battle_monster.cpp）
void TickInvincible(unsigned tick);
void TickProps(unsigned tick);
void TickMonster(unsigned tick);
void RestoreCritToken();
void RestoreCooldownToken();
void RestoreBreakTargets();
void RestorePassiveTargets();
void RestoreStealth();

}  // namespace battle
}  // namespace kibo
