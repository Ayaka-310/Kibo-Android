// 战斗 · 基础设施 + 资源/属性类功能
//
// 本文件负责：
//  1) 全局状态 Engine g / 名字解析 / 控件注册 / 后台周期线程（150ms，dispatch 后台线程驱动）
//  2) 资源类：battle.noSkillCd（技能无冷却）、battle.catchNoCd（捕捉球零冷却）、
//     battle.infiniteSp（无限能量）
//  3) battle.forceBreak（强制破防）：不 hook GetOutput（无法校验返回结构 ABI），
//     改为周期把所有怪物 aliveForceBreak/lock/counter 字段置为破防可触发状态。
//
// 对应 Kibo src/features/battle.cpp 的 Initialize/Tick/Set 与 ApplyCooldown/ApplyCatch/
// ApplyEnergy/ApplyBreak。静态字段（EntityManager.<MainPlayer>）不可读，capture 冷却
// 改为从当前控制角色的 data（PlayerData）读取；相关原因见 docs/features/battle.md。
#include "common.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace kibo {
namespace battle {

Engine g;

namespace {

// ---------------------------------------------------------------- 解析辅助
bool Field(const char* name, uintptr_t* out) {
  if (game::HasField(name)) {
    *out = game::FieldOffset(name);
    return true;
  }
  *out = 0;
  return false;
}

typedef std::initializer_list<std::pair<const void*, const char*>> NeedList;

std::string FirstMissing(NeedList needs) {
  for (const auto& item : needs) {
    if (!item.first) return std::string(item.second) + " 未解析到（RVA 表未就绪或版本差异）";
  }
  return std::string();
}

std::string FirstMissingField(std::initializer_list<std::pair<bool, const char*>> needs) {
  for (const auto& item : needs) {
    if (!item.first) return std::string(item.second) + " 字段未解析到（RVA 表未就绪或版本差异）";
  }
  return std::string();
}

void Mark(int index, bool ok, const std::string& reason) {
  Feature& f = g.features[index];
  f.available.store(ok);
  if (ok) {
    f.reason.clear();
  } else {
    f.reason = reason.empty() ? std::string("依赖名字缺失") : reason;
  }
}

uint64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

bool ReadLibIl2cppMapped() {
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return false;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    if (strstr(line, "libil2cpp.so") != nullptr) {
      fclose(f);
      return true;
    }
  }
  fclose(f);
  return false;
}

// 只在游戏进程里解析：悬浮窗进程 / 未映射 libil2cpp 时 game::Method 的基址无意义。
// 负结果最多缓存 2s（游戏进程里 libil2cpp 可能比 native 晚映射进来），避免菜单每帧读 maps。
bool InGameProcess() {
  if (g.proc_state.load(std::memory_order_relaxed) == 1) return true;
  const uint64_t now = NowMs();
  if (g.proc_state.load(std::memory_order_relaxed) == 0 &&
      now - g.proc_checked_ms.load(std::memory_order_relaxed) < 2000) {
    return false;
  }
  const bool mapped = ReadLibIl2cppMapped();
  g.proc_state.store(mapped ? 1 : 0, std::memory_order_relaxed);
  g.proc_checked_ms.store(now, std::memory_order_relaxed);
  return mapped;
}

template <int I>
bool Avail() {
  EnsureResolved();
  return g.features[I].available.load();
}

bool NeverAvailable() { return false; }

// ---------------------------------------------------------------- 解析（一次）
void ResolveAll() {
  // 通用实体访问
  g.entity.controlling = game::Method("Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity", 0);
  g.entity.controlling_hero = game::Method("Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingHeroEntity", 0);
  g.entity.handle_entity = game::Method("Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", 0);
  g.entity.data_ok = Field("Lens.Gameplay.Modules.BigWorld.Entity::data", &g.entity.data_off);
  g.entity.base_entity_id = game::Method("Lens.Gameplay.Modules.BigWorld.BaseData::get_entityId", 0);
  g.entity.base_camp = game::Method("Lens.Gameplay.Modules.BigWorld.BaseData::get_campType", 0);
  g.entity.alive_control = game::Method("Lens.Gameplay.Modules.BigWorld.AliveData::get_controlProperty", 0);
  g.entity.alive_prop = game::Method("Lens.Gameplay.Modules.BigWorld.AliveData::get_aliveProperty", 0);
  g.entity.alive_ai = game::Method("Lens.Gameplay.Modules.BigWorld.AliveData::get_aiProperty", 0);
  g.entity.alive_owner = game::Method("Lens.Gameplay.Modules.BigWorld.AliveData::get_owner", 0);
  g.entity.object_get_type = game::Method("System.Object::GetType", 0);
  g.entity.type_full_name = game::Method("System.RuntimeType::get_FullName", 0);
  g.entity.alive_fields_ok =
      Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::m_hp", &g.entity.off_hp) &&
      Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::m_totalDamageIndexValue", &g.entity.off_dmg_index) &&
      Field("Lens.Gameplay.Modules.BigWorld.AliveData::IsBeKill", &g.entity.off_is_kill);

  // battle.god
  g.god.set_ignore_hurt = game::Method("Lens.Gameplay.Modules.BigWorld.EntityManager::SetHeroIgnoreHurt", 1);
  g.god.mi = game::MethodInfoFor("Lens.Gameplay.Modules.BigWorld.EntityManager::SetHeroIgnoreHurt", 1);
  Mark(kGod, g.god.set_ignore_hurt != nullptr,
       FirstMissing({{g.god.set_ignore_hurt, "EntityManager::SetHeroIgnoreHurt"}}));

  // battle.stealth
  g.stealth.add = game::Method("Lens.Gameplay.Modules.BigWorld.ControlProperty::AddStealthCounter", 0);
  g.stealth.remove = game::Method("Lens.Gameplay.Modules.BigWorld.ControlProperty::RemoveStealthCounter", 0);
  g.stealth.count_ok = Field("Lens.Gameplay.Modules.BigWorld.ControlProperty::m_stealthCounter", &g.stealth.count_off);
  Mark(kStealth,
       g.stealth.add && g.stealth.remove && g.stealth.count_ok && g.entity.alive_control,
       FirstMissing({{g.stealth.add, "ControlProperty::AddStealthCounter"},
                     {g.stealth.remove, "ControlProperty::RemoveStealthCounter"},
                     {g.entity.alive_control, "AliveData::get_controlProperty"}})
           .empty()
           ? FirstMissingField({{g.stealth.count_ok, "ControlProperty::m_stealthCounter"}})
           : FirstMissing({{g.stealth.add, "ControlProperty::AddStealthCounter"},
                           {g.stealth.remove, "ControlProperty::RemoveStealthCounter"},
                           {g.entity.alive_control, "AliveData::get_controlProperty"}}));

  // battle.multiHit / battle.multiHitCount
  g.multi.execute = game::Method("Lens.Gameplay.Modules.BigWorld.AliveElementSystem::OnExecuteDamageElement", 1);
  g.multi.execute2 = game::Method("Lens.Gameplay.Modules.BigWorld.AliveElementSystem::ExecuteDamageElement", 1);
  g.multi.copy_to = game::Method("Lens.Gameplay.Modules.BigWorld.DamageElement::CopyTo", 1);
  g.multi.set_executor = game::Method("Lens.Gameplay.Modules.BigWorld.BaseElement::SetExecutor", 4);
  g.multi.set_verify = game::Method("Lens.Gameplay.Modules.BigWorld.BaseElement::set_elementVerifyInfo", 1);
  g.multi.set_collision = game::Method("Lens.Gameplay.Modules.BigWorld.DamageElementBase::SetCurrentCollisionInfo", 1);
  g.multi.pool_get = game::Method("Lens.Framework.ClassManager::Get", 1);
  g.multi.pool_free = game::Method("Lens.Framework.ClassManager::Free", 1);
  const bool multi_fields_ok =
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_attackerHandler", &g.multi.off_attacker) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_executorHandler", &g.multi.off_executor) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_sourceHandler", &g.multi.off_source) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_creatorHandler", &g.multi.off_creator) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::<elementVerifyInfo>k__BackingField", &g.multi.off_verify) &&
      Field("Lens.Gameplay.Modules.BigWorld.DamageElementBase::<collisionInfo>k__BackingField", &g.multi.off_collision) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_numberLayers", &g.multi.off_layers) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::<parentUniqueId>k__BackingField", &g.multi.off_parent_uid) &&
      Field("Lens.Gameplay.Modules.BigWorld.DamageElementBase::<criticalRandom>k__BackingField", &g.multi.off_crit_random) &&
      Field("Lens.Gameplay.Modules.BigWorld.DamageElementBase::collisionType", &g.multi.off_collision_type) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::p_executed", &g.multi.off_executed) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::m_free", &g.multi.off_free) &&
      Field("Lens.Gameplay.Modules.BigWorld.BaseElement::<isRemote>k__BackingField", &g.multi.off_remote) &&
      Field("Lens.Gameplay.Modules.BigWorld.DamageElementBase::m_useShake", &g.multi.off_use_shake);
  g.multi.fields_ok = multi_fields_ok;
  g.multi.system_alive_data_ok = Field("Lens.Gameplay.Modules.BigWorld.AliveElementSystem::m_aliveData",
                                       &g.multi.off_system_alive_data);
  {
    std::string reason = FirstMissing({{g.multi.execute, "AliveElementSystem::OnExecuteDamageElement"},
                                       {g.multi.copy_to, "DamageElement::CopyTo"},
                                       {g.multi.set_executor, "BaseElement::SetExecutor(4)"},
                                       {g.multi.set_verify, "BaseElement::set_elementVerifyInfo"},
                                       {g.multi.set_collision, "DamageElementBase::SetCurrentCollisionInfo"},
                                       {g.multi.pool_get, "ClassManager::Get"},
                                       {g.multi.pool_free, "ClassManager::Free"},
                                       {g.entity.object_get_type, "System.Object::GetType"},
                                       {g.entity.type_full_name, "System.RuntimeType::get_FullName"},
                                       {g.entity.handle_entity, "EntityHandle::get_entity"},
                                       {g.entity.base_entity_id, "BaseData::get_entityId"},
                                       {g.entity.base_camp, "BaseData::get_campType"},
                                       {g.entity.alive_owner, "AliveData::get_owner"},
                                       {g.entity.alive_prop, "AliveData::get_aliveProperty"}});
    if (reason.empty() && !multi_fields_ok) reason = "DamageElement 字段布局未解析到";
    if (reason.empty() && !g.entity.alive_fields_ok) reason = "AliveProperty/IsBeKill 字段未解析到";
    Mark(kMultiHit, reason.empty(), reason);
  }

  // battle.forceBreak
  const bool break_fields_ok =
      Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::m_forceBreak", &g.brk.off_force) &&
      Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::m_lockBreakWeakPoint", &g.brk.off_lock) &&
      Field("Lens.Gameplay.Modules.BigWorld.ControlProperty::cannotBreakCounter", &g.brk.off_cannot) &&
      Field("Lens.Gameplay.Modules.BigWorld.ControlProperty::immuneWeakPointDamageCouter", &g.brk.off_immune);
  g.brk.fields_ok = break_fields_ok;
  g.brk.get_monsters = game::Method("Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllMonsters", 0);
  Mark(kForceBreak,
       break_fields_ok && g.brk.get_monsters && g.entity.alive_prop && g.entity.alive_control,
       FirstMissing({{g.brk.get_monsters, "EntityManager::GetAllMonsters"},
                     {g.entity.alive_prop, "AliveData::get_aliveProperty"},
                     {g.entity.alive_control, "AliveData::get_controlProperty"}})
           .empty()
           ? FirstMissingField({{break_fields_ok, "破防字段"}})
           : FirstMissing({{g.brk.get_monsters, "EntityManager::GetAllMonsters"},
                           {g.entity.alive_prop, "AliveData::get_aliveProperty"},
                           {g.entity.alive_control, "AliveData::get_controlProperty"}}));

  // battle.alwaysCrit
  g.crit.add = game::Method("Lens.Gameplay.Modules.BigWorld.AliveProperty::AddBattlePropertyForceValue", 2);
  g.crit.remove = game::Method("Lens.Gameplay.Modules.BigWorld.AliveProperty::RemoveBattlePropertyForceValue", 2);
  g.crit.data = game::Method("Lens.Gameplay.Modules.BigWorld.AliveProperty::GetBattlePropertyData", 1);
  g.crit.field_ok = Field("Lens.Gameplay.Modules.BigWorld.BattlePropertyData::<useMaximumValue>k__BackingField",
                          &g.crit.off_use_max);
  Mark(kAlwaysCrit,
       g.crit.add && g.crit.remove && g.crit.data && g.crit.field_ok && g.entity.alive_prop,
       FirstMissing({{g.crit.add, "AliveProperty::AddBattlePropertyForceValue"},
                     {g.crit.remove, "AliveProperty::RemoveBattlePropertyForceValue"},
                     {g.crit.data, "AliveProperty::GetBattlePropertyData"},
                     {g.entity.alive_prop, "AliveData::get_aliveProperty"}})
           .empty()
           ? FirstMissingField({{g.crit.field_ok, "BattlePropertyData::<useMaximumValue>"}})
           : FirstMissing({{g.crit.add, "AliveProperty::AddBattlePropertyForceValue"},
                           {g.crit.remove, "AliveProperty::RemoveBattlePropertyForceValue"},
                           {g.crit.data, "AliveProperty::GetBattlePropertyData"},
                           {g.entity.alive_prop, "AliveData::get_aliveProperty"}}));

  // battle.noSkillCd
  g.cd.clear_all = game::Method("Lens.Gameplay.Modules.BigWorld.SkillCDManager::ClearAllSkillCoolDown", 1);
  g.cd.clear_uuid = game::Method("Lens.Gameplay.Modules.BigWorld.SkillCDManager::ClearCD", 1);
  g.cd.min_set = game::Method("Lens.Gameplay.Modules.BigWorld.AliveProperty::SetSkillMinCdPer", 1);
  g.cd.min_cd_ok = Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::<skillMinCdPer>k__BackingField",
                         &g.cd.off_min_cd);
  g.cd.uuid_ok = Field("Lens.Gameplay.Modules.BigWorld.AliveData::UUID", &g.cd.off_uuid);
  Mark(kNoSkillCd,
       g.cd.clear_all && g.cd.clear_uuid && g.cd.min_set && g.cd.min_cd_ok && g.cd.uuid_ok &&
           g.entity.alive_prop,
       FirstMissing({{g.cd.clear_all, "SkillCDManager::ClearAllSkillCoolDown"},
                     {g.cd.clear_uuid, "SkillCDManager::ClearCD"},
                     {g.cd.min_set, "AliveProperty::SetSkillMinCdPer"},
                     {g.entity.alive_prop, "AliveData::get_aliveProperty"}})
           .empty()
           ? FirstMissingField({{g.cd.min_cd_ok, "AliveProperty::<skillMinCdPer>"},
                                {g.cd.uuid_ok, "AliveData::UUID"}})
           : FirstMissing({{g.cd.clear_all, "SkillCDManager::ClearAllSkillCoolDown"},
                           {g.cd.clear_uuid, "SkillCDManager::ClearCD"},
                           {g.cd.min_set, "AliveProperty::SetSkillMinCdPer"},
                           {g.entity.alive_prop, "AliveData::get_aliveProperty"}}));

  // battle.catchNoCd
  g.catch_cd.update = game::Method("Lens.Gameplay.Modules.BigWorld.PlayerData::UpdateCatchCoolDown", 1);
  g.catch_cd.ok = Field("Lens.Gameplay.Modules.BigWorld.PlayerData::m_catchCoolDown", &g.catch_cd.off_cd) &&
                  Field("Lens.Gameplay.Modules.BigWorld.PlayerData::<catchCdTime>k__BackingField",
                        &g.catch_cd.off_time) &&
                  Field("Lens.Gameplay.Modules.BigWorld.PlayerData::CatchCDBreakUpdate", &g.catch_cd.off_break);
  Mark(kCatchNoCd, g.catch_cd.update && g.catch_cd.ok,
       FirstMissing({{g.catch_cd.update, "PlayerData::UpdateCatchCoolDown"}}).empty()
           ? FirstMissingField({{g.catch_cd.ok, "PlayerData 捕捉冷却字段"}})
           : FirstMissing({{g.catch_cd.update, "PlayerData::UpdateCatchCoolDown"}}));

  // battle.infiniteSp
  g.energy.get = game::Method(
      "Lens.Gameplay.Modules.BigWorld.AliveProperty::GetBattlePropertyCurrentValue", 3);
  g.energy.ok = Field("Lens.Gameplay.Modules.BigWorld.AliveProperty::m_sp", &g.energy.off_sp);
  Mark(kInfiniteSp, g.energy.get && g.energy.ok && g.entity.alive_prop,
       FirstMissing({{g.energy.get, "AliveProperty::GetBattlePropertyCurrentValue"},
                     {g.entity.alive_prop, "AliveData::get_aliveProperty"}})
           .empty()
           ? FirstMissingField({{g.energy.ok, "AliveProperty::m_sp"}})
           : FirstMissing({{g.energy.get, "AliveProperty::GetBattlePropertyCurrentValue"},
                           {g.entity.alive_prop, "AliveData::get_aliveProperty"}}));

  // battle.forceOutBattle
  g.out.out_battle = game::Method("Lens.Gameplay.Modules.BigWorld.BattleManager::ForceOutBattle", 1);
  Mark(kForceOutBattle, g.out.out_battle != nullptr,
       FirstMissing({{g.out.out_battle, "BattleManager::ForceOutBattle"}}));

  // battle.duelWin
  g.duel.get_duel = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::get_m_KiboDuelMgr", 0);
  g.duel.get_ring = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::get_m_KiboRingSimulatorMgr", 0);
  g.duel.get_nest = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::get_m_NestCoopKiboDuelMgr", 0);
  g.duel.get_arena = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::get_m_KiboDuelArenaMgr", 0);
  g.duel.is_duel = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::IsInKiBoDuel", 0);
  g.duel.is_nest = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::IsInNestCoop", 0);
  g.duel.is_arena = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::IsInKiBoArena", 0);
  g.duel.duel_is = game::Method("Lens.Gameplay.Modules.BigWorld.KiBoDuelSceneManager::IsInKiBoDuel", 0);
  g.duel.duel_tower = game::Method("Lens.Gameplay.Modules.BigWorld.KiBoDuelSceneManager::GetEnemyTowerId", 0);
  g.duel.duel_end = game::Method("Lens.Gameplay.Modules.BigWorld.KiBoDuelSceneManager::EndKiboDuel", 1);
  g.duel.ring_is = game::Method("Lens.Gameplay.Modules.BigWorld.KiboRingSimulatorSceneManager::IsInKiBoDuel", 0);
  g.duel.ring_force = game::Method("Lens.Gameplay.Modules.BigWorld.KiboRingSimulatorSceneManager::ForceEnd", 1);
  g.duel.nest_is = game::Method("Azur.Gameplay.NestCoop.NestCoopKiboDuelMgr::IsInKiBoDuel", 0);
  g.duel.nest_boss = game::Method("Azur.Gameplay.NestCoop.NestCoopKiboDuelMgr::GetBossEntityId", 0);
  g.duel.arena_is = game::Method("Azur.Gameplay.KiboDuelArena.KiboDuelArenaManager::IsInKiBoDuel", 0);
  g.duel.arena_player = game::Method("Azur.Gameplay.KiboDuelArena.KiboDuelArenaManager::GetEnemyPlayerControllingEntity", 0);
  g.duel.arena_list = game::Method("Azur.Gameplay.KiboDuelArena.KiboDuelArenaManager::GetEnemyListEnitityId", 0);
  g.duel.api_end = game::Method("Lens.Gameplay.Modules.BigWorld.KiboDuelAPI::EndKiboDuel", 1);
  g.duel.kill = game::Method("Lens.Gameplay.Modules.BigWorld.EntityUtility::KillAliveEntity", 2);
  g.duel.get_alive = game::Method("Lens.Gameplay.Modules.BigWorld.EntityManager::GetAliveEntity", 1);
  Mark(kDuelWin,
       g.duel.get_duel && g.duel.is_duel && g.duel.kill && g.duel.get_alive && g.brk.get_monsters &&
           g.entity.base_entity_id && g.entity.base_camp && g.entity.alive_prop && g.entity.data_ok,
       FirstMissing({{g.duel.get_duel, "KiboDuelAPI::get_m_KiboDuelMgr"},
                     {g.duel.is_duel, "KiboDuelAPI::IsInKiBoDuel"},
                     {g.duel.kill, "EntityUtility::KillAliveEntity"},
                     {g.duel.get_alive, "EntityManager::GetAliveEntity"},
                     {g.brk.get_monsters, "EntityManager::GetAllMonsters"},
                     {g.entity.base_entity_id, "BaseData::get_entityId"},
                     {g.entity.base_camp, "BaseData::get_campType"},
                     {g.entity.alive_prop, "AliveData::get_aliveProperty"}}));

  // battle.monsterPassive（Kibo battle.cpp key monsterPassive；菜单在世界页，id 用 catalog）
  g.passive.threat = game::Method("Lens.Gameplay.Modules.BigWorld.AIProperty::SetThreatDisabled", 1);
  g.passive.alert = game::Method("Lens.Gameplay.Modules.BigWorld.AIProperty::SetAlertDisabled", 1);
  g.passive.token = game::Method("Lens.Gameplay.Modules.BigWorld.AIProperty::SetHasAttackToken", 1);
  g.passive.can_attack = game::Method("Lens.Gameplay.Modules.BigWorld.ControlProperty::SetCanAttack", 1);
  g.passive.can_skill = game::Method("Lens.Gameplay.Modules.BigWorld.ControlProperty::SetCanSkill", 1);
  const bool passive_fields_ok =
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::<targetEntity>k__BackingField", &g.passive.off_target) &&
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::<moveTargetEntity>k__BackingField",
            &g.passive.off_move_target) &&
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::behaviorTreeTargetEntityId", &g.passive.off_bt_target) &&
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::<isThreatDisabled>k__BackingField", &g.passive.off_threat) &&
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::<isAlertDisabled>k__BackingField", &g.passive.off_alert) &&
      Field("Lens.Gameplay.Modules.BigWorld.AIProperty::<hasAttackToken>k__BackingField",
            &g.passive.off_has_token) &&
      Field("Lens.Gameplay.Modules.BigWorld.ControlProperty::m_skillSlotFreezeMap", &g.passive.off_freeze_map);
  g.passive.ok = passive_fields_ok;
  Mark(kMonsterPassive,
       g.passive.threat && g.passive.alert && g.passive.token && g.passive.can_attack &&
           g.passive.can_skill && passive_fields_ok && g.brk.get_monsters && g.entity.alive_ai &&
           g.entity.alive_control,
       FirstMissing({{g.passive.threat, "AIProperty::SetThreatDisabled"},
                     {g.passive.alert, "AIProperty::SetAlertDisabled"},
                     {g.passive.token, "AIProperty::SetHasAttackToken"},
                     {g.passive.can_attack, "ControlProperty::SetCanAttack"},
                     {g.passive.can_skill, "ControlProperty::SetCanSkill"},
                     {g.brk.get_monsters, "EntityManager::GetAllMonsters"},
                     {g.entity.alive_ai, "AliveData::get_aiProperty"},
                     {g.entity.alive_control, "AliveData::get_controlProperty"}})
           .empty()
           ? FirstMissingField({{passive_fields_ok, "AIProperty/ControlProperty 字段"}})
           : FirstMissing({{g.passive.threat, "AIProperty::SetThreatDisabled"},
                           {g.passive.alert, "AIProperty::SetAlertDisabled"},
                           {g.passive.token, "AIProperty::SetHasAttackToken"},
                           {g.passive.can_attack, "ControlProperty::SetCanAttack"},
                           {g.passive.can_skill, "ControlProperty::SetCanSkill"},
                           {g.brk.get_monsters, "EntityManager::GetAllMonsters"},
                           {g.entity.alive_ai, "AliveData::get_aiProperty"},
                           {g.entity.alive_control, "AliveData::get_controlProperty"}}));
}

// ---------------------------------------------------------------- 资源类：强制破防
void ApplyBreak(void* data) {
  void* alive = AliveOf(data);
  void* control = ControlOf(data);
  if (!alive || !control) return;
  auto it = std::find_if(g.break_targets.begin(), g.break_targets.end(),
                         [alive](const BreakTarget& t) { return t.alive == alive; });
  if (it == g.break_targets.end()) {
    BreakTarget target;
    target.alive = alive;
    target.control = control;
    target.force = ReadBoolRaw(alive, g.brk.off_force);
    target.locked = ReadBoolRaw(alive, g.brk.off_lock);
    target.cannot = ReadI32Raw(control, g.brk.off_cannot);
    target.immune = ReadI32Raw(control, g.brk.off_immune);
    g.break_targets.push_back(target);
  }
  WriteBoolRaw(alive, g.brk.off_force, true);
  WriteBoolRaw(alive, g.brk.off_lock, false);
  WriteI32Raw(control, g.brk.off_cannot, 0);
  WriteI32Raw(control, g.brk.off_immune, 0);
}

void RestoreBreakTargetsImpl() {
  if (g.break_targets.empty()) return;
  void* list = g.brk.get_monsters ? CallR<void*>(g.brk.get_monsters) : nullptr;
  // 只写回仍然在游戏实体列表里的对象；已销毁的怪物直接丢弃快照，避免写已释放内存。
  ForEachEntity(list, [](void* handle) {
    void* data = DataFromHandle(handle);
    if (!data) return;
    void* alive = AliveOf(data);
    void* control = ControlOf(data);
    if (!alive || !control) return;
    auto it = std::find_if(g.break_targets.begin(), g.break_targets.end(),
                           [alive](const BreakTarget& t) { return t.alive == alive; });
    if (it == g.break_targets.end()) return;
    WriteBoolRaw(alive, g.brk.off_force, it->force);
    WriteBoolRaw(alive, g.brk.off_lock, it->locked);
    WriteI32Raw(control, g.brk.off_cannot, it->cannot);
    WriteI32Raw(control, g.brk.off_immune, it->immune);
    it->alive = nullptr;  // 标记已恢复
  });
  g.break_targets.erase(
      std::remove_if(g.break_targets.begin(), g.break_targets.end(),
                     [](const BreakTarget& t) { return t.alive == nullptr; }),
      g.break_targets.end());
}

// ---------------------------------------------------------------- 资源类：技能冷却
void ApplyCooldown(void* data, void* alive) {
  if (g.cd.alive != alive) {
    // 实体切换：旧 token 无法安全写回（没有 GC handle 校验），只丢弃。
    g.cd.alive = alive;
    g.cd.saved_min_cd = ReadI32Raw(alive, g.cd.off_min_cd);
  }
  CallVoid(g.cd.min_set, alive, 0);
  CallVoid(g.cd.clear_all, data);
  if (g.cd.clear_uuid && g.cd.uuid_ok) {
    const uint64_t uuid = ReadU64Raw(data, g.cd.off_uuid);
    CallVoid(g.cd.clear_uuid, uuid);
  }
}

// ---------------------------------------------------------------- 资源类：捕捉球冷却
void ApplyCatch() {
  void* data = ControlledData();
  if (!data) return;
  // 字段是 PlayerData 的；控制宠物/其它实体时不要按错误类型写字段。
  if (TypeName(data) != "Lens.Gameplay.Modules.BigWorld.PlayerData") return;
  const float time = ReadF32Raw(data, g.catch_cd.off_time);
  const float cool = ReadF32Raw(data, g.catch_cd.off_cd);
  WriteBoolRaw(data, g.catch_cd.off_break, false);
  if (time > 0.001f || cool > 0.001f) {
    const float elapsed = std::max(time, cool) + 100.0f;
    CallVoid(g.catch_cd.update, data, elapsed);
    WriteF32Raw(data, g.catch_cd.off_time, 0.0f);
  }
}

// ---------------------------------------------------------------- 资源类：无限能量
void ApplyEnergy(void* alive) {
  const float value = CallR<float>(g.energy.get, alive, kPropertyEnergyMaximum, false,
                                          static_cast<void*>(nullptr));
  if (std::isfinite(value) && value > 0.0f) WriteF32Raw(alive, g.energy.off_sp, value);
}

// ---------------------------------------------------------------- 注册（库加载时执行一次）
void RegisterOnce() {
  game::RegisterFeature("battle.god", &Avail<kGod>);
  game::RegisterFeature("battle.stealth", &Avail<kStealth>);
  game::RegisterFeature("battle.multiHit", &Avail<kMultiHit>);
  game::RegisterFeature("battle.multiHitCount", &Avail<kMultiHit>);
  game::RegisterFeature("battle.forceBreak", &Avail<kForceBreak>);
  game::RegisterFeature("battle.alwaysCrit", &Avail<kAlwaysCrit>);
  game::RegisterFeature("battle.forceOutBattle", &Avail<kForceOutBattle>);
  game::RegisterFeature("battle.duelWin", &Avail<kDuelWin>);
  game::RegisterFeature("battle.noSkillCd", &Avail<kNoSkillCd>);
  game::RegisterFeature("battle.catchNoCd", &Avail<kCatchNoCd>);
  game::RegisterFeature("battle.infiniteSp", &Avail<kInfiniteSp>);
  game::RegisterFeature("battle.monsterPassive", &Avail<kMonsterPassive>);
  // 杀戮光环是 Kibo 的 Lua 模块（src/lua/aura.lua + lua_catalog.json），需要 Lua 桥；
  // 纯 native 侧没有伤害管线的安全入口。注册 nullptr（明确不可用，不是假接入）。
  game::RegisterFeature("aura.enabled", nullptr);
  game::RegisterFeature("aura.radius", nullptr);
  game::RegisterFeature("aura.maxTargets", nullptr);
  game::RegisterFeature("aura.interval", nullptr);
  game::RegisterFeature("aura.killFlash", nullptr);
  game::RegisterFeature("aura.killColorful", nullptr);
}

struct Registrar {
  Registrar() { RegisterOnce(); }
};

}  // namespace

// ---------------------------------------------------------------- 公共入口
std::string TypeName(void* obj) {
  if (!obj || !g.entity.object_get_type || !g.entity.type_full_name) return std::string();
  void* type = CallR<void*>(g.entity.object_get_type, obj);
  if (!type) return std::string();
  void* str = CallR<void*>(g.entity.type_full_name, type);
  return ManagedString(str);
}

void RegisterControls() { RegisterOnce(); }

void EnsureResolved() {
  if (g.resolved.load(std::memory_order_relaxed)) return;
  if (!game::Ready()) return;
  if (!InGameProcess()) return;  // 悬浮窗进程 / 非游戏进程：不解析地址
  std::lock_guard<std::mutex> lock(g.mu);
  if (g.resolve_tried) return;
  g.resolve_tried = true;
  ResolveAll();
  g.resolved.store(true);
  int missing = 0;
  std::string first;
  for (int i = 0; i < kFeatureCount; ++i) {
    if (!g.features[i].available.load()) {
      ++missing;
      if (first.empty()) first = g.features[i].reason;
    }
  }
  if (missing > 0) {
    LOGE("[battle] 解析完成：%d/%d 可用；首个原因：%s", kFeatureCount - missing, kFeatureCount,
         first.c_str());
  } else {
    LOGI("[battle] 全部 %d 项功能名字已解析", kFeatureCount);
  }
}

void ResolveIfNeeded() {
  if (g.resolved.load(std::memory_order_relaxed)) return;
  if (!game::Ready()) return;
  const uint64_t now = NowMs();
  if (now - g.last_resolve_ms.load(std::memory_order_relaxed) < 2000) return;
  g.last_resolve_ms.store(now, std::memory_order_relaxed);
  EnsureResolved();
}

void StartWorker() {
  // 周期驱动统一交给 kibo::features::TickAll（150ms 后台线程），这里只保留兼容符号。
  ResolveIfNeeded();
}

void StopAll() {
  std::lock_guard<std::mutex> lock(g.mu);
  for (int i = 0; i < kFeatureCount; ++i) g.features[i].enabled.store(false);
  RestoreStealth();
  RestoreCritToken();
  RestoreCooldownToken();
  RestoreBreakTargets();
  RestorePassiveTargets();
}

namespace {

bool SetToggle(int index, double value) {
  if (!g.features[index].available.load()) return false;
  g.features[index].enabled.store(value != 0.0);
  return true;
}

}  // namespace

bool SetValue(const char* control_id, double value) {
  if (!control_id) return false;
  EnsureResolved();
  if (strcmp(control_id, "battle.multiHitCount") == 0) {
    if (!g.features[kMultiHit].available.load()) return false;
    double count = std::floor(value + 0.5);
    if (!std::isfinite(count)) return false;
    if (count < 2) count = 2;
    if (count > 1024) count = 1024;
    g.multi_count.store(static_cast<int>(count));
    return true;
  }
  if (strcmp(control_id, "battle.god") == 0) return SetToggle(kGod, value);
  if (strcmp(control_id, "battle.stealth") == 0) return SetToggle(kStealth, value);
  if (strcmp(control_id, "battle.multiHit") == 0) return SetToggle(kMultiHit, value);
  if (strcmp(control_id, "battle.forceBreak") == 0) return SetToggle(kForceBreak, value);
  if (strcmp(control_id, "battle.alwaysCrit") == 0) return SetToggle(kAlwaysCrit, value);
  if (strcmp(control_id, "battle.noSkillCd") == 0) return SetToggle(kNoSkillCd, value);
  if (strcmp(control_id, "battle.catchNoCd") == 0) return SetToggle(kCatchNoCd, value);
  if (strcmp(control_id, "battle.infiniteSp") == 0) return SetToggle(kInfiniteSp, value);
  if (strcmp(control_id, "battle.monsterPassive") == 0) return SetToggle(kMonsterPassive, value);
  return false;  // aura.* / 未知 id：不可用
}

bool Action(const char* control_id) {
  if (!control_id) return false;
  EnsureResolved();
  if (strcmp(control_id, "battle.forceOutBattle") == 0) {
    if (!g.features[kForceOutBattle].available.load()) return false;
    g.pending_action.store(1);
    return true;
  }
  if (strcmp(control_id, "battle.duelWin") == 0) {
    if (!g.features[kDuelWin].available.load()) return false;
    g.pending_action.store(2);
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- Tick：资源/属性类
// 每 ~2 秒打一次状态快照：enabled/applied 位图（顺序：god/stealth/multiHit/forceBreak/
// alwaysCrit/noSkillCd/catchNoCd/infiniteSp/forceOutBattle/duelWin/monsterPassive）。
// applied=1 表示代码认为自己已经写进游戏了；enabled=1 但 applied=0 说明应用失败。
void LogStateSnapshot() {
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = ++s_n;
  if (n % 120 != 0) return;
  uint32_t en = 0, ap = 0;
  for (int i = 0; i < kFeatureCount; ++i) {
    if (g.features[i].enabled.load(std::memory_order_relaxed)) en |= (1u << i);
    if (g.features[i].applied.load(std::memory_order_relaxed)) ap |= (1u << i);
  }
  LOGI("[battle] 状态快照 resolved=%d enabled=0x%x applied=0x%x", g.resolved.load() ? 1 : 0, en, ap);
}

void TickProps(unsigned tick) {
  (void)tick;
  LogStateSnapshot();
  // 全部 battle 功能都关着时：不做任何名字解析 / il2cpp 调用（避免无谓的跨线程访问）
  {
    bool any = false;
    for (int i = 0; i < kFeatureCount; ++i) {
      if (g.features[i].enabled.load(std::memory_order_relaxed)) {
        any = true;
        break;
      }
    }
    if (!any) return;
  }
  ResolveIfNeeded();
  if (!g.resolved.load(std::memory_order_relaxed)) return;

  // battle.forceBreak
  {
    Feature& f = g.features[kForceBreak];
    if (f.enabled.load()) {
      void* list = CallR<void*>(g.brk.get_monsters);
      ForEachEntity(list, [](void* handle) {
        void* data = DataFromHandle(handle);
        if (data) ApplyBreak(data);
      });
      f.applied.store(true);
    } else if (f.applied.load()) {
      RestoreBreakTargetsImpl();
      f.applied.store(false);
    }
  }

  // battle.noSkillCd
  {
    Feature& f = g.features[kNoSkillCd];
    if (f.enabled.load()) {
      void* data = ControlledData();
      void* alive = AliveOf(data);
      if (data && alive) {
        ApplyCooldown(data, alive);
        f.applied.store(true);
      }
    } else if (f.applied.load()) {
      RestoreCooldownToken();
      f.applied.store(false);
    }
  }

  // battle.catchNoCd
  {
    Feature& f = g.features[kCatchNoCd];
    if (f.enabled.load()) {
      ApplyCatch();
      f.applied.store(true);
    } else {
      f.applied.store(false);
    }
  }

  // battle.infiniteSp
  {
    Feature& f = g.features[kInfiniteSp];
    if (f.enabled.load()) {
      void* data = ControlledData();
      void* alive = AliveOf(data);
      if (alive) {
        ApplyEnergy(alive);
        f.applied.store(true);
      }
    } else {
      f.applied.store(false);
    }
  }
}

void RestoreCooldownToken() {
  if (!g.cd.alive) return;
  void* data = ControlledData();
  void* current = AliveOf(data);
  if (current == g.cd.alive) {
    CallVoid(g.cd.min_set, g.cd.alive, g.cd.saved_min_cd);
  } else if (!g.features[kNoSkillCd].logged.exchange(true)) {
    LOGW("[battle] 技能冷却 token 所属实体已失效，跳过回收（不写已释放对象）");
  }
  g.cd.alive = nullptr;
  g.cd.saved_min_cd = 0;
}

void RestoreBreakTargets() { RestoreBreakTargetsImpl(); }

// 注册统一由 features::InitAll()（API 就绪后）触发；这里不能再放静态注册器，
// 否则 .so 加载时就会用未就绪的 API 注册，名字被永久标成"未解析到"。

}  // namespace battle
}  // namespace kibo
