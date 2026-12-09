# 剩余 10 项：hook 需求 / 绑定量 / rvadb 可核对性 / 工作量 / 风险

> 只读分析，未改代码、未编译。数据来源：PC 源码 `/storage/emulated/0/Kibo-main/src/features/`
> （world.cpp / world_dorm.cpp / world_wardrobe.cpp）+ 本仓库 RVA 表 `build/rva-db/*.rvdb`。
> RVA 表核对方法：按 docs/rva-db.md 的 RVDB1 格式解开（flags bit0 = zlib），在解压后的 body
> （类名/方法名/字段名/字符串池）里查名字；**官方服与国际服都命中**的才标 ✓。

## 0. 结论与建议顺序

原则：**能不用 hook（字段覆盖 / 直接调方法）就先做**；hook 按"数量 × 调用频率 × ACE 风险"升序。

| 顺序 | id | hook 数 | 绑定量 | 工作量 | ACE/崩溃风险 | 建议 |
|---|---|---|---|---|---|---|
| 1 | world.refreshHeroes | **0** | ~10 | 小 | 低（纯读校验 + 调一次 RefreshFormation） | 先做 |
| 2 | world.heroLevel / heroRank / heroStar / heroGrade | **0**（数据写入方案） | 0（复用 P3.2 绑定） | 小 | 中（真实数据修改，服务器可覆盖） | 紧接着做 |
| 3 | world.clearLocalSkins 的宿舍半边 | **0** | ~15 | 中 | 低 | 可做但价值低（依赖 dorm 已开过） |
| 4 | world.unlockAllHeroes | 1 | 40+ | 大 | 中高 | 等 hook 框架就绪 |
| 5 | world.unlockPetSkins | 4 | ~30 | 大 | 高 | 同上 |
| 6 | world.unlockHeroSkins | 10 | ~40 | 大 | 高（SendMsg 主路径） | 同上 |
| 7 | world.unlockDormSkins | 9 | 40+ | 最大 | 最高（场景/协议，PC 自标"未实机验证"） | 最后 |
| 8 | world.selections | 0 | dorm 40+ | 大（要改 menu_ui.cpp） | 低 | 暂缓（UI 依赖） |

已完成的对照：world.unlockWardrobe / restoreWardrobe / clearLocalSkins（衣装半边）/ heroMaxLevel / heroMaxTuning 已实装，不在本清单。

## 1. world.refreshHeroes（0 hook，小）

PC 对应：`world.cpp:963-987 RefreshModels()`、`Available` 2446 / `Reason` 2477。
关键点：PC 的 `RefreshHookCoverage()`（1801）**只在皮肤 hook 已启用时**才要求 hook 健康，功能本身不需要 patch 任何代码。

| 绑定 | 名字 | rvadb |
|---|---|---|
| 方法 | MyPlayerData::get_isMountMainControl | ✓ (2) |
| 字段 | MyPlayerData::formations（formationHeroes） | ✓ (4) |
| 字段 | FormationHero::heroEntityCreateStatus / petEntityCreateStatus | 需按名解析（FormationHero 在表内） |
| 方法 | PlayerManager::get_myPlayerUnitAdapter | ✓（P1 已用） |
| 方法 | PlayerUnitAdapter::RefreshFormation(Action,bool) | ✓ (12) |
| 可选 | HeroManager::DispatchRefreshMainPlayer() | ✓ (2) |

逻辑：挂载中 / 编队创建中 → 跳过；否则 `RefreshFormation(null,true)`，PC 有 100ms/900ms 节流。
风险：低。无 hook、只读字段 + 一次托管调用；失败只是不刷新。

## 2. world.heroLevel / heroRank / heroStar / heroGrade（0 hook，数据写入）

PC 用 virtual_heroes（1 hook + 40+ 绑定）做"虚拟值"；**等价的本地方案**是直接写 HeroData 字段，
复用 P3.2 已建好的绑定与还原日志：
- `HeroData.lv` = 1..100（PC 校验 `world.cpp:2508`），`heroRank/heroStar/heroGrade` = 0..6；
- 写前快照 original/applied，关掉/改值按 journal 还原（同一套 `WriteOne/RestoreKind`）；
- 默认关闭 + 明确日志"本地修改，服务器/重登后可能被覆盖"。

绑定量：0 新增。工作量：小（在 unlock_heroes.cpp 加 4 个 set 入口 + 范围校验）。
风险：中——与 PC 的虚拟化语义不同，这是**真实数据**修改；服务器下发会覆盖；四类值 × 全英雄会让还原记录变大（已有 2 万条上限）。
建议：做，但保持"每次只改一项、可单独还原"，并在菜单 reason 里注明"真实数据"。

## 3. world.clearLocalSkins 的宿舍半边（0 hook，中）

PC：`world.cpp:2580` `world_dorm::ClearSelections`（world_dorm.cpp:1511）。
需要 dorm 的 selections 表与持久化（world_dorm.cpp:79 / 1440-1520），绑定量 ~15（大部分与 #7 共用）。
无 hook、纯数据清理；但只有用户先开过 `unlockDormSkins` 才有数据可清，价值有限。

## 4. world.unlockAllHeroes（1 hook + 40+ 绑定，大）

PC：`virtual_heroes`（world.cpp:1193-1589）。
- hook：`formation_hook` 装在 `SyncMyPlayerFormationData`（1456 FormationHook、2519）；rvadb ✓ (2)。
- 绑定：`ready` 门（1589 行）要求 40+ 项齐全：`v.all / v.table / v.usable / v.collectible / v.clothing / v.clothing_id / v.battle_id / v.battle / v.attack / v.refresh_skill / v.info / v.attr / v.battle_info / v.sync_base / v.sync_attr / v.sync_battle / v.config_map / v.soul / v.skills / v.skill_info / v.formation_manager / v.sync_formation / v.get_formation / v.refresh_formation / v.dispatch / v.positions / v.control` 等，另有 MethodContract 逐条校验签名。
- 工作量：大（绑定 + 契约校验 + 虚拟记录/编队复活 + 还原）。
- 风险：中高——1 个 hook 但在编队同步主路径；40+ 绑定任一缺失即整体不可用（可先做"绑定体检"只报缺失）。

## 5. world.unlockPetSkins（4 hook，大）

PC：`Set(unlockPetSkins)` 2533-2552 + `InstallPetHooks` 1683-1700 + `ExpandPetSet` 937。
- hooks（4）：`NetManager::SendMsg`（静态，1889）、`PetData::Populate(PetbaseInfo)`、`PetData::SyncNormalPetInfo`、`PetData::SyncTrialPetInfo`。
- rvadb：SendMsg ✓ (6)、PetbaseInfo ✓ (4)、SyncNormalPetInfo ✓ (1)、SyncTrialPetInfo ✓ (1)、PetStore ✓ (17)。
- 绑定：~30（world.cpp:470-497 的 sb 段：pet_request/pet_response/guid/skin/ctor/pet_skin_ids/pet_table_* 等）。
- 风险：高——SendMsg 是网络主路径；宠物同步发生在进世界/切场景。

## 6. world.unlockHeroSkins（10 hook，大）

PC：`Set(unlockHeroSkins)` 2533-2552 + `HasHeroHook` 1702 + `InstallSkillHooks` 1163-1180 + `SendHook` 1707。
- hooks（10）：
  1) `NetManager::SendMsg(NetMsgData, NetChannel)` 静态 —— 改写换装包；
  2) `HeroStore::HasHeroClothing(Int32):Boolean`；
  3-10) 技能 8 连：`GetNoSlotSkill(Int32)`、`IsSkinnedSkill(Int32,Int32,ref Int32)`、`GetSkillTwo/priority/slot/add_mapping/using_clothing/sync_hero`（world.cpp:1893-1901）。
- rvadb：SendMsg ✓、HasHeroClothing ✓ (2)、IsSkinnedSkill ✓ (1)、GetNoSlotSkill ✓ (2)、m_noSlotSkillMapBySkillId ✓ (3)、SyncOneHeroBaseInfo ✓ (2)。
- 绑定：~40（sb 26 项 + kb 14 项 + 若干类）。
- 风险：最高档之一——SendMsg 每包都经过本 hook；8 个技能 hook 在战斗/UI 高频路径；需要重入保护（PC 用 skin_callbacks / CallbackLease）与 GC 根。

## 7. world.unlockDormSkins（9 hook，最大）

PC：world_dorm.cpp。hooks = `methods[8]`（69 行声明、1110-1120 InstallHooks）+ `SendMsg`。
已知目标名（world_dorm.cpp:1000-1035 附近）：`ProxyManager::CutWorld`、`ClearMultipleData`、`MyPlayerPositionComponent::TryResolveTableBirthByWorldId`、`PlayerMapInfo::PopulatePos`、`CSChangeHeroBackGround` 系列；另有 3 个场景流程名 `ServerSceneBirth / ServerSync / ClientPostTransfer`（1021）。
- rvadb：CutWorld ✓ (139)、ClearMultipleData ✓ (1)、PopulatePos ✓ (2)、TryResolveTableBirthByWorldId ✓ (1)、CSChangeHeroBackGround ✓ (1)。
- 绑定：40+（b 结构 100+ 项里 dorm 必需的子集：table_instance/table_data/table_count/table_keys/scene_info/hero_id/unlock_items/default_scene/spawner/cut_world/area_switch/change_table/clear_multiple/time_enter/process_stop/birth/position_set/player_data/populate/notify_*/map_*/packet_*/enter_hero 等）。
- 工作量：最大；风险：最高（场景切换 + 协议 + 还原；PC 自己也标 `"Live scene switching and restoration have not been game-validated"`）。
- 结论：不建议在没有实机验证窗口的排期里动。

## 8. world.selections（0 hook，但 UI 依赖，暂缓）

spec/menu.json:518 是 combo，`visibleWhen=world.unlockDormSkins`，PC 由 `world_dorm::Draw`（menu_draw.inl:418）每角色动态生成下拉。
- 数据侧：dorm selections（world_dorm.cpp:79 / 1440-1520）+ 场景/表绑定（同 #7 的子集）；
- UI 侧：必须改 `native/src/menu_ui.cpp`（自定义绘制 + 动态 options），当前不在授权范围。
结论：保持"未接入 + 原因"；等 menu_ui 授权 + dorm 绑定就绪再做。

## 9. 通用前置：hook 基础设施（所有 hook 项共用，必须先做）

本工程的 `native/src/hook.cpp` 只有 MinHook 语义（MH_CreateHook/Enable/Disable/Remove + ShadowHook），
**缺** PC 的 `MethodHook` 封装：`Install(api, method, detour, &original)` / `Installed()` / `Healthy()` /
`MatchesMethod()` / `CoverageError()`，以及 detour 里的托管异常兜底与"未启用时直达原函数"的 gate。
预计 +300~400 行（含 thunk 复用 hooktest/thunk.hpp），是所有 hook 项的共同前置，工作量按 1 项中等计。

## 10. 风险总则（ACE / 崩溃面）

1. 所有 hook 都是 patch **libil2cpp 代码段**（托管方法），与 ACE 的扫描面重叠；本仓库已有结论：
   `Time.get_deltaTime` hook 跑重活约 1 分钟被 SIGKILL（movement/common.cpp:473-480），所以默认不装代码 hook。
   → 建议：任何 P3 hook 前，先用 `KIBO_HOOKPROBE` 思路在**最不敏感**的目标（如 `HasHeroClothing`）单 hook 实测 30 分钟。
2. SendMsg hook 是网络主路径：detour 内禁止分配托管内存 / 抛异常 / 长时间持锁；PC 用固定签名 + 严格类型检查，本工程没有等价约束，崩溃面更大。
3. 技能 8 连 hook 在帧内高频调用，任何一次异常都会打断游戏逻辑；必须 try/catch 全包 + 失败直接走 original。
4. 所有 hook 目标都必须能通过 `game::Method("类::方法", argc)` 从 RVDB 解析（argc 必须精确）；本次核对已确认名字都在表里，但 **argc 需逐条对着 PC 签名填**，填错会 hook 到同名的另一个重载（如表里 `RefreshFormation` 有 12 处）。
5. 还原（journal）与 GC：托管对象必须 gchandle 保活；对象失效跳过并 WARN（P3.2 已按此实现，可复用同一套模式）。

## 11. rvadb 核对结果（本次实测，官方服 / 国际服一致）

| 名字 | official | intl | 用途 |
|---|---|---|---|
| SendMsg | 6 | 6 | 皮肤/衣装/宿舍发包 hook |
| HasHeroClothing | 2 | 2 | 英雄皮肤 hook |
| IsSkinnedSkill | 1 | 1 | 技能皮肤 hook |
| GetNoSlotSkill | 2 | 2 | 技能皮肤 hook |
| m_noSlotSkillMapBySkillId | 3 | 3 | 技能映射字段 |
| SyncMyPlayerFormationData | 2 | 2 | 全角色解锁 hook |
| SyncOneHeroBaseInfo | 2 | 2 | HeroData 同步 |
| RefreshFormation | 12 | 12 | 刷新（含多类同名重载，需按 argc 区分） |
| get_isMountMainControl | 2 | 2 | refreshHeroes 门控 |
| formationHeroes | 4 | 4 | refreshHeroes 字段 |
| DispatchRefreshMainPlayer | 2 | 2 | refreshHeroes 可选 |
| CutWorld / ClearMultipleData / PopulatePos / TryResolveTableBirthByWorldId / CSChangeHeroBackGround | ✓ | ✓ | 宿舍 hook |
| PetbaseInfo / SyncNormalPetInfo / SyncTrialPetInfo / PetStore | ✓ | ✓ | 宠物皮肤 hook |
| PopulateDecorate | 1 | 1 | 衣装（P2 已用） |
| <heroDic>k__BackingField | 1 | 1 | 满级满命（P3.2 已用） |

结论：**名字层不缺**，剩余 9 项的阻塞点不是 rvadb，而是 hook 基础设施 + 绑定量 + ACE 风险 + （selections 的）UI 授权。
