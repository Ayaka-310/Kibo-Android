// 战斗 · 无敌 / 隐身 / 多段攻击 / 必定暴击
//
// 对应 Kibo src/features/battle.cpp：SetGod/ApplyStealth/DamageDetour/Clone/ApplyCrit。
//
// 多段攻击：hook AliveElementSystem::OnExecuteDamageElement（实例 + 1 参数、返回 void）。
// 真实 IL2CPP ABI 是 (this, element, const MethodInfo*)，detour 原样转发 MethodInfo。
// 首段照原样执行；若元素类型是 DamageElement 且来源是自己、目标不是友方，则用
// ClassManager 池克隆元素并重复执行。克隆前的 verify/collision 快照按
// battle.compatibility.profile.json 的 40/48 字节结构整体拷贝，verify 前 8 字节清零。
//
// 与 Kibo 的差异（写进 docs/features/battle.md）：
//  - 没有 gc handle / 运行期 il2cpp API：类型判断用 Object.GetType().FullName；
//  - 不校验 MethodInfo（无法获取；非泛型 AOT 方法末位的 MethodInfo 参数不会被用到）；
//  - 目标存活判断用 IsBeKill + hp + damageIndex，Kibo 额外读的 EEntityAliveState.Alive
//    是静态字段，这里读不到。
#include "common.hpp"
#include "kibo/api.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace kibo {
namespace battle {
namespace {

// ---------------------------------------------------------------- 多段攻击
using DamageExecFn = void (*)(void* self, void* element, const void* method);

struct VerifyBytes {
  uint8_t b[kVerifyBytes];
};
struct CollisionBytes {
  uint8_t b[kCollisionBytes];
};

thread_local int tl_depth = 0;

bool Friendly(void* data, void* controlled) {
  if (!data || !controlled) return false;
  if (data == controlled) return true;
  const int32_t own = EntityId(controlled);
  if (own > 0 && EntityId(data) == own) return true;
  void* master = OwnerHandle(data);
  if (master && DataFromHandle(master) == controlled) return true;
  const int32_t own_camp = CampType(controlled);
  return own_camp != 0 && CampType(data) == own_camp;
}

// 与 Kibo DamageTarget 一致：优先 AliveElementSystem.m_aliveData，取不到再看 executor。
void* DamageTargetOf(void* system, void* executor) {
  if (system && g.multi.system_alive_data_ok) {
    void* victim = ReadPtrRaw(system, g.multi.off_system_alive_data);
    if (victim) return victim;
  }
  return DataFromHandle(executor);
}

bool VictimAlive(void* victim) {
  if (!victim || !g.entity.alive_fields_ok) return false;
  if (ReadBoolRaw(victim, g.entity.off_is_kill)) return false;
  void* alive = AliveOf(victim);
  if (!alive) return false;
  const float hp = ReadF32Raw(alive, g.entity.off_hp) + ReadF32Raw(alive, g.entity.off_dmg_index);
  return hp > 0.0f;
}

void* CloneDamage(void* source, void* const handles[4], const VerifyBytes& verify,
                  const CollisionBytes& collision, int32_t layers, uint64_t parent_uid,
                  int32_t crit_random, int32_t collision_type, void* type) {
  // ClassManager.Get 需要 System.Type：detour 里只对首个元素做一次 GetType 并缓存。
  if (!type) return nullptr;
  void* clone = CallR<void*>(g.multi.pool_get, type);
  if (!clone) return nullptr;
  // 与 PC 一致：CopyTo(source, &clone) —— 第一个参数是源元素，第二个是 clone 的引用（ref）
  void* copied = clone;
  CallVoid(g.multi.copy_to, source, &copied);
  if (!copied) {
    CallVoid(g.multi.pool_free, clone);
    return nullptr;
  }
  clone = copied;
  CallVoid(g.multi.set_executor, clone, handles[0], handles[1], handles[2], handles[3]);
  VerifyBytes reset = verify;
  std::memset(reset.b, 0, kVerifyResetPrefixBytes);
  CallVoid(g.multi.set_verify, clone, &reset);       // 传指针（PC: verify.data()）
  CallVoid(g.multi.set_collision, clone, &collision); // 传指针（PC: unbox 后的数据指针）
  WriteI32Raw(clone, g.multi.off_layers, layers);
  WriteU64Raw(clone, g.multi.off_parent_uid, parent_uid);
  WriteI32Raw(clone, g.multi.off_crit_random, crit_random);
  WriteI32Raw(clone, g.multi.off_collision_type, collision_type);
  WriteBoolRaw(clone, g.multi.off_executed, false);
  WriteBoolRaw(clone, g.multi.off_free, false);
  WriteBoolRaw(clone, g.multi.off_remote, false);
  WriteBoolRaw(clone, g.multi.off_use_shake, false);
  return clone;
}

// GC 保活：PC 用 ManagedRoot（gchandle）保证克隆期间对象不被回收。
// 我们直接用 il2cpp_gchandle_new / il2cpp_gchandle_free（导出表里有）。
using GchNewFn = uint32_t (*)(void*, int);
using GchFreeFn = void (*)(uint32_t);

uint32_t RootObj(void* obj) {
  static GchNewFn fn = reinterpret_cast<GchNewFn>(
      kibo::api::RawExport("il2cpp_gchandle_new"));
  if (fn == nullptr || obj == nullptr) return 0;
  return fn(obj, 0);
}
void UnrootObj(uint32_t handle) {
  if (handle == 0) return;
  static GchFreeFn fn = reinterpret_cast<GchFreeFn>(
      kibo::api::RawExport("il2cpp_gchandle_free"));
  if (fn != nullptr) fn(handle);
}

// 多段攻击过滤统计：跑一次打怪就能看出是哪道门在放行伤害
struct MultiStats {
  std::atomic<uint32_t> hits{0}, depth{0}, remote{0}, klass{0}, type{0};
  std::atomic<uint32_t> from{0}, victim{0}, friendly{0}, dead{0};
  std::atomic<uint32_t> clone_fail{0}, clone_ok{0};
};
MultiStats g_ms;

void LogMultiStats() {
  static std::atomic<uint32_t> s_n{0};
  if (s_n.fetch_add(1) % 200 != 0) return;
  LOGI("[battle] multi 统计: hits=%u depth=%u remote=%u klass=%u type=%u from=%u victim=%u friendly=%u dead=%u clone_fail=%u clone_ok=%u",
       g_ms.hits.load(), g_ms.depth.load(), g_ms.remote.load(), g_ms.klass.load(),
       g_ms.type.load(), g_ms.from.load(), g_ms.victim.load(), g_ms.friendly.load(),
       g_ms.dead.load(), g_ms.clone_fail.load(), g_ms.clone_ok.load());
}

void RunMultiHit(void* self, void* element, const void* method, DamageExecFn original, int count,
                 void* type) {
  void* handles[4] = {
      ReadPtrRaw(element, g.multi.off_attacker),
      ReadPtrRaw(element, g.multi.off_executor),
      ReadPtrRaw(element, g.multi.off_source),
      ReadPtrRaw(element, g.multi.off_creator),
  };
  void* me = ControlledData();
  void* victim = DamageTargetOf(self, handles[1]);
  const bool from_me =
      Friendly(DataFromHandle(handles[0]), me) || Friendly(DataFromHandle(handles[2]), me);
  if (!from_me) g_ms.from.fetch_add(1, std::memory_order_relaxed);
  if (!victim) g_ms.victim.fetch_add(1, std::memory_order_relaxed);
  if (victim && Friendly(victim, me)) g_ms.friendly.fetch_add(1, std::memory_order_relaxed);
  if (!from_me || !victim || Friendly(victim, me)) {
    original(self, element, method);
    return;
  }
  VerifyBytes verify{};
  ReadBytesRaw(element, g.multi.off_verify, verify.b, kVerifyBytes);
  CollisionBytes collision{};
  ReadBytesRaw(element, g.multi.off_collision, collision.b, kCollisionBytes);
  const int32_t layers = ReadI32Raw(element, g.multi.off_layers);
  const uint64_t parent_uid = ReadU64Raw(element, g.multi.off_parent_uid);
  const int32_t crit_random = ReadI32Raw(element, g.multi.off_crit_random);
  const int32_t collision_type = ReadI32Raw(element, g.multi.off_collision_type);

  {
    static std::atomic<int> s_c{0};
    if (s_c.fetch_add(1) < 8) LOGW("[battle] multi 进入克隆：count=%d victim=%p", count, victim);
  }
  const uint32_t h_elem = RootObj(element);
  const uint32_t h_victim = RootObj(victim);
  original(self, element, method);  // 首段（与 Kibo 相同：先原样执行一次）
  static std::atomic<int> s_iter_log{0};
  for (int i = 1; i < count; ++i) {
    const bool alive = VictimAlive(victim);
    if (s_iter_log.fetch_add(1) < 12) {
      LOGW("[battle] multi 迭代 i=%d/%d alive=%d", i, count, alive ? 1 : 0);
    }
    if (!alive) {
      g_ms.dead.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    void* clone = CloneDamage(element, handles, verify, collision, layers, parent_uid, crit_random,
                              collision_type, type);
    if (!clone) {
      g_ms.clone_fail.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    g_ms.clone_ok.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> s_exec{0};
    const int en = s_exec.fetch_add(1);
    if (en < 8) LOGW("[battle] multi 克隆执行前 i=%d clone=%p", i, clone);
    const uint32_t h_clone = RootObj(clone);  // 克隆体在结算期间也保活
    original(self, clone, method);
    UnrootObj(h_clone);
    if (en < 8) LOGW("[battle] multi 克隆执行后 i=%d", i);
  }
  UnrootObj(h_victim);
  UnrootObj(h_elem);
  {
    static std::atomic<int> s_done{0};
    if (s_done.fetch_add(1) < 5) LOGW("[battle] multi 循环结束（共执行 count=%d）", count);
  }
}

void HandleDamage(void* self, void* element, const void* method, DamageExecFn original) {
  if (!original) return;
  {
    static std::atomic<uint32_t> s_hits{0};
    const uint32_t n = ++s_hits;
    if (n % 20 == 1) {
      LOGI("[battle] 多段攻击 detour 命中 n=%u enabled=%d count=%d", n,
           g.features[kMultiHit].enabled.load() ? 1 : 0, g.multi_count.load());
    }
  }
  // 注意：这里**不要**再做"无敌拦截"。
  // 22:20 tombstone：在伤害回调里调 EntityManager::getControllingEntity/EntityHandle::get_entity
  // 会 SIGSEGV（该时机下这些托管对象状态不安全）。无敌已由 TickInvincible 的
  // SetHeroIgnoreHurt 实现（实测有效），hook 这里只保留多段攻击逻辑。
  g_ms.hits.fetch_add(1, std::memory_order_relaxed);
  LogMultiStats();
  if (tl_depth != 0 || !g.multi.hook_ready || !element ||
      !g.features[kMultiHit].enabled.load() || g.multi_count.load() <= 1) {
    g_ms.depth.fetch_add(1, std::memory_order_relaxed);
    original(self, element, method);
    return;
  }
  if (ReadBoolRaw(element, g.multi.off_remote)) {
    g_ms.remote.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> s_remote{0};
    if (s_remote.fetch_add(1) < 3) LOGW("[battle] multi 过滤：remote=true（跳过）");
    original(self, element, method);
    return;
  }
  // 与 PC 一致：用 Il2CppClass* 指针比较（不是类型名字符串）
  if (g.multi.damage_klass == nullptr) {
    g.multi.damage_klass =
        kibo::api::FindClass("Lens.Gameplay.Modules.BigWorld.DamageElement");
    if (g.multi.damage_klass == nullptr) {
      original(self, element, method);
      return;
    }
  }
  void* klass = *reinterpret_cast<void**>(element);
  // 类指针按"镜像代数"校验：HybridCLR 重载后会换指针，旧的 damage_klass 会全部不匹配
  // （日志里 klass 命中数从个位数暴涨到上千就是这个原因）。
  {
    static std::atomic<int> s_klass_gen{-1};
    const int gen = kibo::api::ImageGeneration();
    if (s_klass_gen.load() != gen) {
      void* resolved = kibo::api::FindClass("Lens.Gameplay.Modules.BigWorld.DamageElement");
      if (resolved != nullptr) {
        g.multi.damage_klass = resolved;
        s_klass_gen.store(gen);
      }
    }
  }
  if (klass != g.multi.damage_klass) {
    g_ms.klass.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> s_k{0};
    if (s_k.fetch_add(1) < 8) {
      using NameFn = const char* (*)(void*);
      auto cn = reinterpret_cast<NameFn>(kibo::api::RawExport("il2cpp_class_get_name"));
      const char* nm = cn ? cn(klass) : "?";
      LOGW("[battle] multi klass 不匹配：元素类='%s'（期望 DamageElement）", nm ? nm : "?");
    }
    original(self, element, method);
    return;
  }
  void* type = CallR<void*>(g.entity.object_get_type, element);
  if (type == nullptr) {
    g_ms.type.fetch_add(1, std::memory_order_relaxed);
    original(self, element, method);
    return;
  }
  ++tl_depth;
  RunMultiHit(self, element, method, original, g.multi_count.load(), type);
  --tl_depth;
}


// 两个入口：Kibo PC 只 hook OnExecuteDamageElement，但安卓这版实测它不被调用，
// 游戏伤害走的是 ExecuteDamageElement（同一类里另一个方法）——两个都挂上，哪个被调都能命中。
void DamageDetour(void* self, void* element, const void* method) {
  HandleDamage(self, element, method, reinterpret_cast<DamageExecFn>(g.multi.original));
}

void DamageDetour2(void* self, void* element, const void* method) {
  HandleDamage(self, element, method, reinterpret_cast<DamageExecFn>(g.multi.original2));
}

void MarkMultiHitBroken(const char* why) {
  g.multi.hook_failed = true;
  g.features[kMultiHit].available.store(false);
  g.features[kMultiHit].reason = why;
  if (!g.features[kMultiHit].logged.exchange(true)) {
    LOGE("[battle] 多段攻击 hook 安装失败：%s", why);
  }
}

// 全局开关：禁止任何 inline hook（ACE 会扫 libil2cpp 代码段，patch 后游戏被 SIGKILL）。
// 需要 hook 的功能（多段攻击）在无 hook 模式下标记为不可用，而不是去改代码。
constexpr bool kAllowInlineHooks = true;  // aceshield 已拦截自毁

void InstallMultiHook() {
  if (!kAllowInlineHooks) {
    MarkMultiHitBroken("无 hook 模式（ACE 代码段检测）");
    return;
  }
  kibo::MH_STATUS st = kibo::MH_Initialize();
  if (st != kibo::MH_OK && st != kibo::MH_ERROR_ALREADY_INITIALIZED) {
    MarkMultiHitBroken("MH_Initialize 失败");
    return;
  }
  if (!g.multi.execute) {
    MarkMultiHitBroken("OnExecuteDamageElement 未解析到");
    return;
  }
  void* original = nullptr;
  st = kibo::MH_CreateHook(g.multi.execute, reinterpret_cast<void*>(&DamageDetour), &original);
  if (st != kibo::MH_OK || !original) {
    MarkMultiHitBroken(kibo::MH_StatusToString(st));
    return;
  }
  st = kibo::MH_EnableHook(g.multi.execute);
  if (st != kibo::MH_OK) {
    kibo::MH_RemoveHook(g.multi.execute);
    MarkMultiHitBroken(kibo::MH_StatusToString(st));
    return;
  }
  g.multi.original = original;
  // 第二个入口：ExecuteDamageElement（实测游戏实际走这个）
  if (g.multi.execute2 != nullptr) {
    void* original2 = nullptr;
    if (kibo::MH_CreateHook(g.multi.execute2, reinterpret_cast<void*>(&DamageDetour2),
                            &original2) == kibo::MH_OK && original2 != nullptr &&
        kibo::MH_EnableHook(g.multi.execute2) == kibo::MH_OK) {
      g.multi.original2 = original2;
      LOGI("[battle] 多段攻击：ExecuteDamageElement 也已挂上");
    } else {
      LOGW("[battle] 多段攻击：ExecuteDamageElement 挂载失败（只挂 OnExecuteDamageElement）");
    }
  }
  g.multi.hook_ready = true;
  LOGI("[battle] 多段攻击 hook 已就绪 exec=%p exec2=%p", g.multi.execute, g.multi.execute2);
}

// ---------------------------------------------------------------- 必定暴击（属性 token）
bool ApplyCrit(void* alive) {
  void* property = CallR<void*>(g.crit.data, alive, kPropertyCriticalRate);
  if (!property) {
    if (!g.features[kAlwaysCrit].logged.exchange(true)) {
      LOGE("[battle] GetBattlePropertyData(%d) 返回空，必定暴击不可用", kPropertyCriticalRate);
    }
    return false;
  }
  const bool saved_max = ReadBoolRaw(property, g.crit.off_use_max);
  WriteBoolRaw(property, g.crit.off_use_max, false);
  const int token =
      CallR<int>(g.crit.add, alive, kPropertyCriticalRate, kCriticalRateValue);
  if (token < 0) {
    WriteBoolRaw(property, g.crit.off_use_max, saved_max);
    if (!g.features[kAlwaysCrit].logged.exchange(true)) {
      LOGE("[battle] AddBattlePropertyForceValue(暴击率) 被拒绝，必定暴击不可用");
    }
    return false;
  }
  g.crit.alive = alive;
  g.crit.property = property;
  g.crit.token = token;
  g.crit.saved_max = saved_max;
  return true;
}

}  // namespace

void RestoreCritToken() {
  if (!g.crit.alive) return;
  void* current = AliveOf(ControlledData());
  if (current == g.crit.alive) {
    CallVoid(g.crit.remove, g.crit.alive, kPropertyCriticalRate, g.crit.token);
    if (g.crit.property) WriteBoolRaw(g.crit.property, g.crit.off_use_max, g.crit.saved_max);
  } else if (!g.features[kAlwaysCrit].logged.exchange(true)) {
    LOGW("[battle] 暴击 token 所属实体已失效，跳过回收（不写已释放对象）");
  }
  g.crit.alive = nullptr;
  g.crit.property = nullptr;
  g.crit.token = -1;
  g.crit.saved_max = false;
}

void RestoreStealth() {
  if (!g.stealth_control) return;
  void* control = ControlOf(ControlledData());
  if (control == g.stealth_control) {
    CallVoid(g.stealth.remove, control);
  } else if (!g.features[kStealth].logged.exchange(true)) {
    LOGW("[battle] 隐身计数所属 ControlProperty 已失效，跳过回收（不写已释放对象）");
  }
  g.stealth_control = nullptr;
}

void TickInvincible(unsigned tick) {
  (void)tick;
  // 心跳：确认这个函数真的被"每帧驱动"调用；同时把关键状态打出来
  {
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = ++s_n;
    if (n % 200 == 1) {
      LOGI("[battle] TickInvincible 运行 n=%u resolved=%d god=%d", n,
           g.resolved.load() ? 1 : 0, g.features[kGod].enabled.load() ? 1 : 0);
    }
  }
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

  // battle.god：EntityManager.SetHeroIgnoreHurt(bool)。原静态字段 m_IsHeroIgnoreHurt
  // 没有读取入口，关闭时统一恢复 false（正常流程下这就是原值）。
  {
    Feature& f = g.features[kGod];
    if (f.enabled.load()) {
      CallVoid(g.god.set_ignore_hurt, true);
      f.applied.store(true);
    } else if (f.applied.load()) {
      CallVoid(g.god.set_ignore_hurt, false);
      f.applied.store(false);
    }
  }

  // battle.stealth：控制属性加隐身计数；计数 <=0 才补，避免无限增长。
  {
    Feature& f = g.features[kStealth];
    if (f.enabled.load()) {
      void* control = ControlOf(ControlledData());
      if (control) {
        g.stealth_control = control;
        if (ReadI32Raw(control, g.stealth.count_off) <= 0) {
          CallVoid(g.stealth.add, control);
        }
        f.applied.store(true);
      }
    } else if (f.applied.load()) {
      RestoreStealth();
      f.applied.store(false);
    }
  }

  // battle.multiHit：首次启用时安装 hook（失败 → 注册不可用 + 一次 log）
  {
    Feature& f = g.features[kMultiHit];
    if (f.enabled.load() && !g.multi.hook_ready && !g.multi.hook_failed) InstallMultiHook();
    if (g.multi.hook_ready) f.applied.store(true, std::memory_order_relaxed);
  }

  // battle.alwaysCrit：属性 token 模式（AddBattlePropertyForceValue / Remove...）
  {
    Feature& f = g.features[kAlwaysCrit];
    if (f.enabled.load()) {
      void* alive = AliveOf(ControlledData());
      if (alive) {
        if (g.crit.alive != alive) {
          RestoreCritToken();
          ApplyCrit(alive);
        }
        f.applied.store(true);
      }
    } else if (f.applied.load()) {
      RestoreCritToken();
      f.applied.store(false);
    }
  }
}

}  // namespace battle
}  // namespace kibo
