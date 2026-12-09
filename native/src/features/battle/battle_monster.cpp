// 战斗 · 怪物行为 + 战斗动作
//
// 对应 Kibo src/features/battle.cpp：
//  - ApplyMonsterStates / ApplyPassive / RestorePassive（battle.monsterPassive，世界页开关）
//  - Action：battle.forceOutBattle（BattleManager.ForceOutBattle）
//    battle.duelWin（WinDuel：奇波对决 / 巢穴协作 / 竞技场的结束 & 击杀路径）
//
// 说明：Kibo 用 GC handle 保活快照对象；这里没有 gchandle API，恢复时只处理
// 仍出现在 EntityManager.GetAllMonsters() 里的对象，已销毁的直接丢快照。
// camp 枚举值（Monster=1 / Blue=6 / Monster2=7）来自 dump.cs；Kibo 运行期读
// ECampType 静态字段，这里没有静态字段入口，按 dump 固化。
#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace kibo {
namespace battle {
namespace {

bool IsHostileCamp(int32_t camp) {
  return camp == kCampMonster || camp == kCampBlue || camp == kCampMonster2;
}

void* MonsterList() {
  if (!g.brk.get_monsters) return nullptr;
  return CallR<void*>(g.brk.get_monsters);
}

PassiveTarget* FindPassive(void* ai) {
  for (auto& target : g.passive_targets) {
    if (target.ai == ai) return &target;
  }
  return nullptr;
}

void ApplyPassive(void* data) {
  void* ai = AiOf(data);
  void* control = ControlOf(data);
  if (!ai || !control) return;
  PassiveTarget* target = FindPassive(ai);
  if (!target) {
    PassiveTarget fresh;
    fresh.ai = ai;
    fresh.control = control;
    fresh.threat = ReadBoolRaw(ai, g.passive.off_threat);
    fresh.alert = ReadBoolRaw(ai, g.passive.off_alert);
    g.passive_targets.push_back(fresh);
    target = &g.passive_targets.back();
  }
  // SetCanAttack 需要技能槽字典；怪物 ControlProperty 初始化/回收期间该字段为空，
  // 只在字典存在时尝试一次（与 Kibo 的 retry 逻辑一致），不重复计数。
  if (!target->attack_blocked && ReadPtrRaw(control, g.passive.off_freeze_map) != nullptr) {
    CallVoid(g.passive.can_attack, control, false);
    target->attack_blocked = true;
  }
  if (!target->skill_blocked) {
    CallVoid(g.passive.can_skill, control, false);
    target->skill_blocked = true;
  }
  CallVoid(g.passive.threat, ai, true);
  CallVoid(g.passive.alert, ai, true);
  CallVoid(g.passive.token, ai, false);
  WriteI32Raw(ai, g.passive.off_bt_target, 0);
  WritePtrRaw(ai, g.passive.off_target, nullptr);
  WritePtrRaw(ai, g.passive.off_move_target, nullptr);
}

// ---------------------------------------------------------------- 奇波对决秒胜
bool KillDuelHandle(void* handle, int32_t fallback = 0) {
  void* data = DataFromHandle(handle);
  if (!data) return false;
  int32_t id = EntityId(data);
  if (id <= 0) id = fallback;
  if (id <= 0) return false;
  CallVoid(g.duel.kill, handle, id);
  return true;
}

bool KillDuelId(int32_t id) {
  if (id <= 0 || !g.duel.get_alive) return false;
  void* handle = CallR<void*>(g.duel.get_alive, id);
  return handle != nullptr && KillDuelHandle(handle, id);
}

int LoadMonsterHandles(std::vector<void*>* handles) {
  handles->clear();
  void* list = MonsterList();
  ForEachEntity(list, [handles](void* handle) { handles->push_back(handle); });
  return static_cast<int>(handles->size());
}

int KillDuelMonsterList() {
  std::vector<void*> handles;
  LoadMonsterHandles(&handles);
  int killed = 0;
  for (void* handle : handles) {
    void* data = DataFromHandle(handle);
    if (!data) continue;
    if (!IsHostileCamp(CampType(data))) continue;
    void* alive = AliveOf(data);
    if (!alive) continue;
    if (ReadF32Raw(alive, g.entity.off_hp) <= 0.0f) continue;
    if (KillDuelHandle(handle)) ++killed;
  }
  return killed;
}

bool ManagerActive(void* manager, void* is_method) {
  return manager && is_method && CallR<bool>(is_method, manager);
}

bool WinDuel() {
  void* duel_mgr = g.duel.get_duel ? CallR<void*>(g.duel.get_duel) : nullptr;
  void* ring_mgr = g.duel.get_ring ? CallR<void*>(g.duel.get_ring) : nullptr;
  void* nest_mgr = g.duel.get_nest ? CallR<void*>(g.duel.get_nest) : nullptr;
  void* arena_mgr = g.duel.get_arena ? CallR<void*>(g.duel.get_arena) : nullptr;

  const bool active_duel = ManagerActive(duel_mgr, g.duel.duel_is);
  const bool active_ring = ManagerActive(ring_mgr, g.duel.ring_is);
  const bool active_nest = ManagerActive(nest_mgr, g.duel.nest_is);
  const bool active_arena = ManagerActive(arena_mgr, g.duel.arena_is);

  bool in_duel = false;
  if (g.duel.is_duel && CallR<bool>(g.duel.is_duel)) in_duel = true;
  if (g.duel.is_nest && CallR<bool>(g.duel.is_nest)) in_duel = true;
  if (g.duel.is_arena && CallR<bool>(g.duel.is_arena)) in_duel = true;

  if (!in_duel && !active_duel && !active_ring && !active_nest && !active_arena) {
    LOGW("[battle] 奇波对决秒胜：当前没有进行中的奇波对决");
    return false;
  }

  int completed = 0;
  if (active_ring && g.duel.ring_force) {
    CallVoid(g.duel.ring_force, ring_mgr, false);
    ++completed;
  }
  if (active_duel) {
    const int32_t tower = g.duel.duel_tower ? CallR<int32_t>(g.duel.duel_tower, duel_mgr) : 0;
    if (tower > 0) {
      if (g.duel.duel_end) {
        CallVoid(g.duel.duel_end, duel_mgr, false);
        ++completed;
      } else if (KillDuelId(tower)) {
        ++completed;
      }
    }
  }
  if (active_nest && g.duel.nest_boss) {
    if (KillDuelId(CallR<int32_t>(g.duel.nest_boss, nest_mgr))) ++completed;
  }
  if (active_arena) {
    if (g.duel.arena_player) {
      void* handle = CallR<void*>(g.duel.arena_player, arena_mgr);
      if (handle && KillDuelHandle(handle)) ++completed;
    }
    if (g.duel.arena_list) {
      void* list = CallR<void*>(g.duel.arena_list, arena_mgr);
      ForEachInt(list, [&completed](int32_t id) {
        if (KillDuelId(id)) ++completed;
      });
    }
  }
  // 与 Kibo 一致：只有确认在对决中才回退到"杀敌对怪"。
  if (completed == 0 && in_duel) completed += KillDuelMonsterList();
  if (completed == 0 && g.duel.api_end) {
    CallVoid(g.duel.api_end, false);
    ++completed;
  }
  if (completed == 0) {
    LOGW("[battle] 奇波对决秒胜：没有找到可用的完成路径");
    return false;
  }
  LOGI("[battle] 奇波对决秒胜：已处理 %d 条完成路径", completed);
  return true;
}

}  // namespace

void RestorePassiveTargets() {
  if (g.passive_targets.empty()) return;
  if (g.brk.get_monsters) {
    ForEachEntity(MonsterList(), [](void* handle) {
      void* data = DataFromHandle(handle);
      if (!data) return;
      void* ai = AiOf(data);
      if (!ai) return;
      PassiveTarget* target = FindPassive(ai);
      if (!target) return;
      CallVoid(g.passive.threat, ai, target->threat);
      CallVoid(g.passive.alert, ai, target->alert);
      void* control = ControlOf(data);
      if (control) {
        if (target->attack_blocked && ReadPtrRaw(control, g.passive.off_freeze_map) != nullptr) {
          CallVoid(g.passive.can_attack, control, true);
        }
        if (target->skill_blocked) {
          CallVoid(g.passive.can_skill, control, true);
        }
      }
      target->ai = nullptr;
    });
  }
  g.passive_targets.erase(
      std::remove_if(g.passive_targets.begin(), g.passive_targets.end(),
                     [](const PassiveTarget& t) { return t.ai == nullptr; }),
      g.passive_targets.end());
}

void TickMonster(unsigned tick) {
  (void)tick;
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

  // battle.monsterPassive：怪物不主动攻击
  {
    Feature& f = g.features[kMonsterPassive];
    if (f.enabled.load()) {
      ForEachEntity(MonsterList(), [](void* handle) {
        void* data = DataFromHandle(handle);
        if (data) ApplyPassive(data);
      });
      f.applied.store(true);
    } else if (f.applied.load()) {
      RestorePassiveTargets();
      f.applied.store(false);
    }
  }

  // 按钮类动作：排队到后台线程执行，避免在 IPC/渲染线程直接调托管方法
  const int action = g.pending_action.exchange(0);
  if (action == 1) {
    if (g.out.out_battle) CallVoid(g.out.out_battle, static_cast<void*>(nullptr));
  } else if (action == 2) {
    WinDuel();
  }
}

}  // namespace battle
}  // namespace kibo
