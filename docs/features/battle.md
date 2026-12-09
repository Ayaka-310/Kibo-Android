# 战斗功能移植（native/src/features/battle/）

Kibo `src/features/battle.cpp`（911 行）→ 安卓 native 移植。控件 id 与 `spec/menu.json`
战斗页完全一致；名字全部走 `kibo::game`（构建期 RVA/offset 表），代码里没有硬编码地址。

- 源码：`native/src/features/battle/`（common.hpp + battle_invincible.cpp + battle_props.cpp + battle_monster.cpp）
- 集成入口（Lead 的统一层 `kibo::features`，见 `native/src/features/dispatch.cpp`）：
  - `features::InitAll()` → `battle::RegisterControls()` + `battle::EnsureResolved()`
  - `features::ApplySet(id, value)` → 依次试 `movement::Set` → `battle::SetValue` → `world::Set`；
    `battle::SetValue` 只认下面表里的 battle id（精确字符串匹配），movement/world 的 id 一律
    返回 false 且**不 log**，不会抢别人的命令；未知 id 直接 false，由 dispatch 统一记一次 warning。
  - 按钮：`battle::Action(id)`（`battle.forceOutBattle` / `battle.duelWin`），执行由下一次 Tick 完成。
  - `features::TickAll()`（`native/src/game/rva_init.cpp` 起的 150ms 后台线程）→
    `battle::TickInvincible/TickProps/TickMonster(g_tick)`。本模块**不再自起线程**（避免双驱动）。
- 可用性：`game::RegisterFeature` 注册上表全部 id；名字解析不到 → 不可用 + 一次 log，不崩；
  `aura.*` 6 项注册 `nullptr`（明确不可用，不是假接入）。
- 周期应用：150ms（由统一 tick 线程驱动，不在渲染线程）。tick 计数器 = dispatch 的 `g_tick`
  （从 1 开始递增）；Kibo 里"每 30 帧/每 2 帧"的节奏在这里换算成 `tick % N`（god 每 2 tick≈300ms），
  名字表未就绪时 `ResolveIfNeeded()` 最多每 2s 重试一次，解析成功后不再尝试。
- 已构建验证：`./tools/build_apk.sh` 通过（arm64 libkibo.so + APK 自检）。实机行为待验证。

## 控件 → Kibo 源码 → 安卓名字 → 状态

### 战斗页 17 个控件（`spec/menu.json` page=battle）

| 控件 id | Kibo 源码 | 安卓用到的名字（命名空间省略前缀 `Lens.Gameplay.Modules.BigWorld.`） | 状态 |
| --- | --- | --- | --- |
| `battle.god` | battle.cpp:210-220 `SetGod`、Tick 每 30 帧 | `EntityManager::SetHeroIgnoreHurt(1)`（静态） | 已实现：150ms 重设 true，关闭设 false。Kibo 保存的静态字段 `m_IsHeroIgnoreHurt` 没有读取入口，关闭固定恢复 false（正常流程即原值） |
| `battle.stealth` | battle.cpp:192-195/221-227 `ApplyStealth/RestoreStealth` | `ControlProperty::AddStealthCounter(0)`、`RemoveStealthCounter(0)`、字段 `m_stealthCounter` | 已实现：计数 ≤0 才补，关闭在仍存活的同一 ControlProperty 上 Remove |
| `battle.multiHit` | battle.cpp:436-480 `DamageDetour`、415-435 `Clone` | `AliveElementSystem::OnExecuteDamageElement(1)`（hook）、`DamageElement::CopyTo(1)`、`BaseElement::SetExecutor(4)`、`BaseElement::set_elementVerifyInfo(1)`、`DamageElementBase::SetCurrentCollisionInfo(1)`、`Lens.Framework.ClassManager::Get/Free`、`System.Object::GetType`、`System.RuntimeType::get_FullName`、`EntityHandle::get_entity`、`Entity::data`、`BaseElement::m_attackerHandler/m_executorHandler/m_sourceHandler/m_creatorHandler/<elementVerifyInfo>k__BackingField/m_numberLayers/<parentUniqueId>k__BackingField/p_executed/m_free/<isRemote>k__BackingField`、`DamageElementBase::<collisionInfo>k__BackingField/<criticalRandom>k__BackingField/collisionType/m_useShake`、`AliveProperty::m_hp/m_totalDamageIndexValue`、`AliveData::IsBeKill`、`AliveElementSystem::m_aliveData` | 已实现：hook 安装成功才可用；首段原样执行，其余段用对象池克隆 `DamageElement` 重复执行。**实机待验**（hook 后端 + 克隆 ABI） |
| `battle.multiHitCount` | battle.cpp:777-823 `Set(multiHitCount)` | 同上 | 已实现：2~1024 段（spec 最小值 2；Kibo 允许 1，这里按 spec 夹到 2） |
| `battle.forceBreak` | battle.cpp:263-282 `ApplyBreak/RestoreBreak`、384-408 `BreakDetour/OutputDetour` | `AliveProperty::m_forceBreak/m_lockBreakWeakPoint`、`ControlProperty::cannotBreakCounter/immuneWeakPointDamageCouter`、`EntityManager::GetAllMonsters(0)` | 已实现（周期字段版）：150ms 对所有怪物写破防字段，关闭按快照恢复。**未 hook** `WeakBreakSystem::get_UseLocalBreakLogic` / `CombatNumericalCalculationUtility::GetOutput`：GetOutput 返回结构体（>8 字节）的 ABI 无法用 game_api 校验，硬 hook 会破坏返回；周期字段已能覆盖"强制破防"效果，见"已知差异" |
| `battle.alwaysCrit` | battle.cpp:228-238 `ApplyCrit/RestoreCrit` | `AliveProperty::GetBattlePropertyData(1)`、`AddBattlePropertyForceValue(2)`、`RemoveBattlePropertyForceValue(2)`、`BattlePropertyData::<useMaximumValue>k__BackingField`；属性 id 7，值 10000 | 已实现：属性 token 模式，关闭/切实体时 Remove + 恢复 useMaximumValue |
| `battle.forceOutBattle` | battle.cpp:690,834 `BattleManager::ForceOutBattle` | `BattleManager::ForceOutBattle(1)`（静态，传 nullptr） | 已实现：按钮排队到后台线程执行；不在对决内调用由游戏侧自行忽略 |
| `battle.duelWin` | battle.cpp:524-598 `WinDuel` | `KiboDuelAPI::get_m_KiboDuelMgr/get_m_KiboRingSimulatorMgr/get_m_NestCoopKiboDuelMgr/get_m_KiboDuelArenaMgr/IsInKiBoDuel/IsInNestCoop/IsInKiBoArena/EndKiboDuel`、`KiBoDuelSceneManager::IsInKiBoDuel/GetEnemyTowerId/EndKiboDuel`、`KiboRingSimulatorSceneManager::IsInKiBoDuel/ForceEnd`、`Azur.Gameplay.NestCoop.NestCoopKiboDuelMgr::IsInKiBoDuel/GetBossEntityId`、`Azur.Gameplay.KiboDuelArena.KiboDuelArenaManager::IsInKiBoDuel/GetEnemyPlayerControllingEntity/GetEnemyListEnitityId`、`EntityUtility::KillAliveEntity(2)`、`EntityManager::GetAliveEntity(1)/GetAllMonsters(0)` | 已实现：4 个管理器（对决/环模拟/巢穴/竞技场）逐条完成路径 + 敌对怪兜底；无进行中对决时只 warning。**差异**：`m_CurKiboDuelMgr` 静态字段不可读，manager 判定改用各自 `IsInKiBoDuel`；`ECampType` 静态常量按 dump 固化为 1/6/7 |
| `battle.noSkillCd` | battle.cpp:239-247 `ApplyCooldown/RestoreCooldown` | `SkillCDManager::ClearAllSkillCoolDown(1)`、`SkillCDManager::ClearCD(1)`（静态）、`AliveProperty::SetSkillMinCdPer(1)`、`<skillMinCdPer>k__BackingField`、`AliveData::UUID` | 已实现：150ms 清空全部 CD + 最小 CD 置 0；关闭恢复原最小 CD |
| `battle.catchNoCd` | battle.cpp:254-262 `ApplyCatch` | `PlayerData::UpdateCatchCoolDown(1)`、`PlayerData::m_catchCoolDown/<catchCdTime>k__BackingField/CatchCDBreakUpdate` | 已实现：150ms 把捕捉冷却推进到 100s 后并清时间。**差异**：Kibo 从静态 `EntityManager.<MainPlayer>k__BackingField` 取 PlayerData，这里没有静态字段读取，改用"当前控制角色 data"，并且仅当 `GetType().FullName == ...PlayerData` 时才写字段（防止写到宠物/其它数据类） |
| `battle.infiniteSp` | battle.cpp:248-253 `ApplyEnergy` | `AliveProperty::GetBattlePropertyCurrentValue(3)`、`AliveProperty::m_sp`；属性 id 6 | 已实现：150ms 读取能量上限并写回当前 SP |
| `aura.enabled/radius/maxTargets/interval/killFlash/killColorful` | **不是 battle.cpp**：Kibo `src/lua/aura.lua` + `src/features/lua_catalog.json`（Lua 模块 `aura`，500ms tick `__kibo_aura.pass`） | 无（Lua 模块，需 Lua 桥 + 游戏内伤害管线入口） | **不可用**：等 Lua 桥。native 侧没有安全的"范围内秒杀"入口；注册为不可用，SetValue 返回 false，不崩 |

### 额外（catalog 有、菜单在世界页）

| 控件 id | Kibo 源码 | 安卓用到的名字 | 状态 |
| --- | --- | --- | --- |
| `battle.monsterPassive` | battle.cpp:283-327 `ApplyPassive/RestorePassive`、329-347 `ApplyMonsterStates` | `AIProperty::SetThreatDisabled/SetAlertDisabled/SetHasAttackToken/SetBehaviorTarget` 中实际使用 `SetThreatDisabled(1)`、`SetAlertDisabled(1)`、`SetHasAttackToken(1)`、`ControlProperty::SetCanAttack(1)/SetCanSkill(1)`、`AIProperty::<targetEntity>/<moveTargetEntity>/behaviorTreeTargetEntityId/<isThreatDisabled>/<isAlertDisabled>/<hasAttackToken>`、`ControlProperty::m_skillSlotFreezeMap`、`EntityManager::GetAllMonsters(0)` | 已实现：150ms 对所有怪物关闭仇恨/警戒/攻击 token 并清目标；关闭时在仍存活的怪物上恢复。SetCanAttack 只在技能槽字典已存在时尝试一次（与 Kibo 注释一致） |

## 属性 token 回收（照 movement.cpp speed.data/add/remove 模式）

Kibo 的 `Retained{handle,field,token,...}` 用 GC handle 保活对象；安卓侧没有 gchandle API，
因此：

- **暴击**：`GetBattlePropertyData(alive, 7)` → 保存 `<useMaximumValue>` 旧值并置 false →
  `AddBattlePropertyForceValue(alive, 7, 10000.0f)` 拿 token；关闭/切实体时
  `RemoveBattlePropertyForceValue(alive, 7, token)` + 写回旧 `<useMaximumValue>`。
- **技能冷却**：保存 `<skillMinCdPer>` 旧值；关闭时 `SetSkillMinCdPer(alive, 旧值)`。
- 回收前用"当前控制角色的 alive 是否还是 token 绑定的那个对象"做存活判断；
  对象已被销毁/切换时**只丢弃 token 并 warning 一次**，绝不写已释放对象（避免 crash）。
  代价：极端情况下（实体在 token 生效期间被销毁）旧实体的 modifier 无法回收，
  该实体本身也已不存在，不会影响后续战斗。实机验证时应重点看"反复开关后属性是否回原值"。
- 隐身计数/破防字段/怪物 AI 快照同理：恢复时只处理仍出现在 `GetAllMonsters()` 里的对象，
  已销毁对象直接丢快照。

## 线程与日志

- 所有托管方法调用都在 dispatch 的 150ms 后台 tick 线程（或 hook detour 所在的游戏线程）执行；
  悬浮窗渲染/IPC 线程只调用 `SetValue/Action` 改原子标志，不直接进游戏。
- 名字解析只在游戏进程（`/proc/self/maps` 有 libil2cpp.so）里做一次；`ResolveIfNeeded()`
  在名字表晚就绪时每 2s 重试一次，成功后停止，不写负缓存、不反复解析。
- 日志策略：解析不完整 → 一行汇总（含首个原因）；hook 安装/属性 token 被拒 →
  每个功能一次；未知/不可用 id 不 log（由 dispatch 的 `未接入的设置` 统一记录）；正常不输出。

## 高风险点（需要真实 MethodInfo / 服务端校验 / 实机验证）

| 功能 | 风险 | 原因 |
| --- | --- | --- |
| `battle.multiHit` | **最高**，可能崩溃/无效 | hook `OnExecuteDamageElement` 后调用 `CopyTo/SetExecutor/set_elementVerifyInfo/SetCurrentCollisionInfo/ClassManager.Get` 等一串托管方法，全部靠"参数末尾追加 nullptr MethodInfo"的裸 ABI；克隆依赖 40B verify / 48B collision 结构布局和对象池。任何一处 ABI/布局不符都会崩或克隆失败（失败时只跳过追加段，首段仍正常） |
| `battle.god` / `battle.stealth` | 中 | 纯服务端是否二次校验（伤害/隐身）无法在客户端确认；god 只能恢复 false，不能恢复"原本就是 true"的状态（静态字段不可读）。有服务端校验时表现为"数值在本地变了但结算无效" |
| `battle.alwaysCrit` / `battle.infiniteSp` | 中 | 走 BattleProperty 强制值 / 能量属性，客户端表现正常但服务端结算可能有校验；token 回收在切实体时不写旧对象（防崩），极端场景旧实体 modifier 残留（实体已销毁，不影响后续） |
| `battle.forceBreak` | 中 | 每 150ms 写破防字段，时机比 Kibo 的伤害钩子慢；服务端韧性结算若有校验可能不生效 |
| `battle.duelWin` / `battle.forceOutBattle` | 中高 | 直接调用对决结束/脱战 API，属于**强服务端业务**：可能被服务器拒绝或判定异常；只在"确实在对决中"走兜底杀怪，仍有被反作弊注意的风险。建议最后再测 |
| `battle.catchNoCd` | 低 | 只改本地 PlayerData 冷却字段，服务端通常按本地时间校验捕捉；控制非玩家实体时不生效 |
| `battle.monsterPassive` | 低 | 只改怪物 AI 本地属性（仇恨/警戒/攻击 token），服务端少见校核 |
| `aura.*` | 不可用 | Lua 模块 + 内置伤害管线秒杀，需要 Lua 桥；且有服务端检测风险（Kibo 菜单也标了【高危】） |

## 实机自检顺序（建议）

先低风险、可单独验证的，再动 hook/业务 API：

1. **基础链路**：logcat `[battle] 全部 11 项功能名字已解析`（或汇总不可用原因）；
   `AvailableJson()` 里出现 `battle.god` 等 id。
2. `battle.monsterPassive` → 怪物不再主动攻击；关闭恢复（只字段写，风险最低）。
3. `battle.catchNoCd` → 连丢捕捉球无冷却；关闭后冷却回来。
4. `battle.infiniteSp` → 能量条保持满；关闭后正常消耗。
5. `battle.noSkillCd` → 技能连发；关闭后 CD 正常。
6. `battle.alwaysCrit` → 暴击率满；**反复开关 5 次**后属性面板恢复原值（检查 token 回收）。
7. `battle.forceBreak` → 怪物韧性快速破；关闭后恢复。
8. `battle.god` → 受击不掉血；关闭后正常掉血。
9. `battle.stealth` → 怪物不索敌；关闭后恢复。
10. `battle.multiHit`（**先段数 2 试**）→ 单次攻击 2 次伤害跳字；再试 3~5 段；异常则立刻关闭。
11. `battle.forceOutBattle` → 脱战；`battle.duelWin` → 对决内秒结束（最后测）。
12. `aura.*`：预期全部显示未接入（等 Lua 桥），不需要测。

## 已知差异 / 风险

1. **MethodInfo**：game_api 的 `Invoke<R>` 不含 MethodInfo；本模块统一用
   `CallR/CallVoid` 在参数末尾追加 `nullptr`（非泛型 AOT 方法不使用它，
   与 game_api.hpp 注释一致）。需要真实 MethodInfo 的共享泛型/解释器方法不具备条件。
2. **静态字段不可读**：`EntityManager.<MainPlayer>`、`m_IsHeroIgnoreHurt`、
   `ECampType` 常量、`KiboDuelAPI.m_CurKiboDuelMgr` 都没有读取入口，对应位置已降级（见上表）。
3. **List<T> 遍历**：泛型实例方法需要 MethodInfo，名字库里也拿不到可调用 RVA；
   因此 `GetAllMonsters()` 等返回的 `List<EntityHandle>` 直接按 IL2CPP 内存布局读取
   （`_items@0x10`、`_size@0x18`、数组 data@0x20）——布局随 Unity 版本变化时要复核。
4. **多段攻击**：依赖 hook 后端（hookbe 的 ShadowHook/Dobby）与 `DamageElement` 40 字节
   verify / 48 字节 collision 结构大小（来自 battle.compatibility.profile.json，随版本变化要复核）；
   克隆对象没有 GC root，但宿主元素在同一调用栈上被引用，GC 不会回收。
5. **强制破防**不 hook `GetOutput`（返回大结构体，ABI 无法校验），改为周期字段应用；
   因此"破防时机"比 Kibo 稍慢（≤150ms），且不会在单次伤害输出瞬间强制 one-break。
6. **捕获冷却**用当前控制角色 data 代替静态 MainPlayer：控制非玩家实体（宠物/载具）时不生效。
7. **杀戮光环 6 项**依赖 Lua 桥（`src/lua/aura.lua`），本批不实现。

## 实机自检清单（待有游戏环境时执行）

1. logcat 里 `[battle] 全部 11 项功能名字已解析`（或汇总不可用原因）。
2. `battle.god` 开启后受击不掉血，关闭后恢复。
3. `battle.alwaysCrit` 反复开关 5 次，暴击率/属性面板恢复原值（token 回收）。
4. `battle.noSkillCd` 技能连发；关闭后 CD 恢复正常。
5. `battle.multiHit` + 段数 3：单次攻击出现 3 次伤害跳字，无崩溃；关闭后 1 段。
6. `battle.forceBreak`：怪物韧性条快速清零；关闭后恢复。
7. `battle.monsterPassive`：怪物不再主动攻击；关闭后恢复。
8. 奇波对决中 `battle.duelWin`：对决立即结束；不在对决中只出现一次 warning。
