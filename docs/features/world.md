# 传送 / 世界 / 拾取 / 解密（功能移植 C）

对应任务：task-8。把 Kibo 的「传送」「世界」页里**不依赖 Lua** 的功能移植到
`native/src/features/world/`；依赖 Lua 模块的控件按约定注册为不可用，等 Lua 桥接入。

- 上游源码：`/storage/emulated/0/Kibo-main/src/features/`
  `world_pickup.cpp`(29KB)、`world_puzzle.cpp`(41KB)、`world_map.cpp`(27KB)、
  `movement.cpp`(94KB，teleport 段)、`world.cpp`(169KB，家园/皮肤/英雄，本任务未移植)、
  `*_catalog.json`、`lua_catalog.json`
- 本仓库文件（写范围）：`native/src/features/world/`
  `common.hpp/.cpp`（绑定槽、裸调用、List 读取、命令队列、线程判定）、
  `world_features.hpp`（对外接口）、`teleport.cpp`、`pickup.cpp`、`puzzle.cpp`、`map_teleport.cpp`
- 控件 id 全部取自 `spec/menu.json`，与菜单渲染器一致。

## 1. 集成契约（宿主 / 线程）

```
features::InitAll()            -> world::RegisterFeatures()      注册控件可用性（不调游戏方法）
features::ApplySet(id,value)   -> world::Set(id,value,&err)      只入队，不在调用线程执行
features::ApplySetText(id,text)-> world::SetText(id,text,&err)   只入队
features::TickAll()            -> world::Tick()                  见下：识别线程后再决定做什么
```

线程模型（重要）：

| 入口 | 调用线程 | 行为 |
| --- | --- | --- |
| `world::Set/SetText/Execute` | 任意线程 | 只把命令入队（≤64 条），返回控件是否归属本模块且当前可用 |
| `world::Tick()` | 宿主的 150ms 后台线程 | 读 `/proc/self/task/<tid>/comm` 判断是否 `UnityMain`：<br>是 → 排空命令 + 跑模块分帧；<br>否 → **只执行纯内存设置**（所有 Set 都只改模块状态），按钮动作留在队列，绝不调用游戏方法 |
| `world::TickGameThread()` | Unity 游戏线程 | 排空动作队列 + 跑各模块分帧。**当前宿主还没有游戏线程 hook，所以这是待补的调用点** |

结论：在游戏线程 hook 落地之前，功能层是「安全但惰性」的 —— 设置能保存、可用性能查询、
不崩不刷日志；真正的读坐标/传送/拾取/解密要等宿主在 Unity 主线程每帧调用
`kibo::world::TickGameThread()`（或把 `TickAll` 改为由游戏线程调用）。
宿主可以用 `kibo::world::IsGameThread()` 自检当前线程。挂载点建议：hook 一个每帧
必经的轻量方法（如 `UnityEngine.Time.get_deltaTime`）后调用 `TickGameThread()`。

## 2. 控件 id 表（传送页）

「状态」= 注册结果：**可用**（RVA 表就绪且名字全命中时 `FeatureAvailable=true`）/
**等 Lua 桥**（注册 `nullptr`，不可用）/ **未实现**（不注册）/ **他模块**。

| 控件 id | spec 标签 | 类型 | 上游实现 | 本仓库 | 状态 |
| --- | --- | --- | --- | --- | --- |
| `world.mapTeleportEnabled` | 启用地图传送 | toggle | world_map.cpp `Set("mapTeleportEnabled")` | map_teleport.cpp | 可用 |
| `world.mapTeleportClose` | 传送后自动关闭大地图 | toggle | world_map.cpp `close_map` | map_teleport.cpp | 可用（Close 名字缺失时置灰，传送不受影响） |
| `world.mapTeleport` | 触发快捷键 | input | world_map.cpp `Action("mapTeleport")` | map_teleport.cpp | 可用（Android 触屏无热键：当作「立即传送到地图光标」动作执行；输入文本仅保留） |
| `movement.teleportX/Y/Z` | X/Y/Z 坐标 | slider | movement.cpp `teleport_position` | teleport.cpp | 可用 |
| `movement.teleport` | 传送 | button | movement.cpp `Action("teleport")` / `Position()` | teleport.cpp | 可用 |
| `movement.readPosition` | 读取当前位置 | button | movement.cpp `Action("readPosition")` | teleport.cpp | 可用（文本写 `LastMessage()`，同时回填 X/Y/Z） |
| `movement.tpSnapGround` | 贴地 | toggle | movement.cpp `ManualDestination` | teleport.cpp | 可用 |
| `ui.teleportPoints.save` | 保存当前坐标 | button | world.cpp/菜单侧传送点列表 | — | 未实现（需要菜单↔功能进程的列表回传通道） |
| `ui.teleportPoints.refresh` | 刷新 | button | 同上 | — | 未实现（同上） |
| `tasks.teleport` | 瞬移到任务目标 | button | Lua `__kibo_task` | — | 等 Lua 桥 |
| `tasks.begin` `tasks.stop` `tasks.findPosition` | 推进/停止/查询任务 | button | Lua | — | 等 Lua 桥 |
| `ui.collection.scan` | 扫描全图 | button | movement.cpp `RefreshMap` + 雷达数据 | — | 未实现（属 M4 雷达/收集扫描） |
| `movement.collectNext` | 传送到最近 | button | movement.cpp `CollectNext()` | — | 未实现（依赖雷达收集列表 + `GroundTeleport`） |
| `movement.collectReset` | 重置已传 | button | movement.cpp `collect_visited` | — | 未实现（同上） |
| `movement.collectAvailable` | 仅显示未收集 | toggle | movement.cpp `collect_available` | — | 未实现（同上） |
| `movement.collectGroup` | 收集分类 | combo | movement.cpp `collect_group` | — | 未实现（同上） |
| `movement.collectKeyword` | 筛选关键词 | text | movement.cpp `collect_keyword` | — | 未实现（同上） |
| `radar.category` `radar.autoTp` `radar.scan` `radar.results` | 雷达 | — | Lua `lua_catalog: radar.*` | — | 等 Lua 桥 |

## 3. 控件 id 表（世界页）

| 控件 id | spec 标签 | 类型 | 上游实现 | 本仓库 | 状态 |
| --- | --- | --- | --- | --- | --- |
| `pickup.enabled` | 自动拾取 | toggle | Lua `pickup.enabled` + world_pickup.cpp `enabled` | pickup.cpp | 可用（原生总开关；Kibo 里也由 Lua 侧驱动） |
| `pickup.range` | 拾取范围 | slider | world_pickup.cpp `range` | pickup.cpp | 可用（1–70 m） |
| `pickup.interval` | 拾取间隔 | slider | world_pickup.cpp `interval` | pickup.cpp | 可用（0–3 s） |
| `pickup.items` | 地图采集物 | toggle | world_pickup.cpp `items` | pickup.cpp | 可用 |
| `pickup.material` `pickup.pet` `pickup.currency` `pickup.building` `pickup.egg` `pickup.equipment` `pickup.quest` `pickup.tool` | 分类过滤 | toggle | world_pickup.cpp `filters[]` + `EItemType` 枚举 | pickup.cpp | 可用（默认值与 Kibo 一致） |
| `pickup.maxSends` | 每轮交互数 | int | world_pickup.cpp `budget` | pickup.cpp | 可用（1–8） |
| `pickup.chests` | 自动开宝箱 | toggle | world_pickup.cpp `Interactions()` | — | 不可用：需要遍历 `WorldInteractManager.m_AllWorldInteracts`（Dictionary 枚举器 ABI），native 侧暂缺 |
| `pickup.books` | 书籍/探索语音 | toggle | world_pickup.cpp `Interactions()` | — | 不可用：同上（字典遍历） |
| `pickup.oculus` | 自动吸星瞳 | toggle | Lua `__kibo_pick`（`oculus` 参数） | — | 等 Lua 桥 |
| `pickup.breakable` | 矿石/破坏物 | toggle | Lua `__kibo_pick`（`breakable` 参数） | — | 等 Lua 桥 |
| `pickup.home` | 家园建筑 | toggle | world.cpp `PickupRanch`（脚本驱动） | — | 等 Lua 桥 |
| `world.autoPuzzle` | 靠近自动解密 | toggle | world_puzzle.cpp `automatic` | puzzle.cpp | 可用 |
| `world.puzzleRange` | 检测范围 | slider | world_puzzle.cpp `range` | puzzle.cpp | 可用（5–200 m） |
| `world.puzzleDelay` | 结算延时 | slider | world_puzzle.cpp `delay` | puzzle.cpp | 可用（0.2–8 s） |
| `world.puzzleSolve` | 一键解密附近 | button | world_puzzle.cpp `Action("puzzleSolve")` → `Select(manual)` | puzzle.cpp | 可用 |
| `world.puzzleList` | 刷新附近 | button | world_puzzle.cpp `ReadSnapshot/Action("puzzleList")` | puzzle.cpp | 可用（列表文本写 `LastMessage()`） |
| `world.puzzleClearAttempts` | 重置跳过 | button | world_puzzle.cpp `attempted.clear()` | puzzle.cpp | 可用 |
| `world.puzzleCancel` | 取消待结算解密 | button | world_puzzle.cpp `pending={}` | puzzle.cpp | 可用 |
| `world.puzzleId` | 玩法 ID | int | world_puzzle.cpp `selected_id` | puzzle.cpp | 可用 |
| `world.puzzleSolveId` | 结算指定玩法 ID | button | world_puzzle.cpp `ActionForUnit("solve",id)` | puzzle.cpp | 可用 |
| `world.puzzleWorldmapId` | 地图对象 ID | int | world_puzzle.cpp `selected_worldmap` | puzzle.cpp | 可用 |
| `world.puzzleSolveWorldmap` | 结算指定地图对象或附近玩法 | button | world_puzzle.cpp `Select(manual,worldmap_id,worldmap_lookup=true)` | puzzle.cpp | 可用 |
| `world.puzzleClaimRewards` | 自动领取满星/分档奖励 | toggle | world_puzzle.cpp `Claim()` | — | 不可用：`ClaimPlayableFinishRewards` 需要 `new List<int>`，本 so 无托管对象分配能力 |
| `world.puzzleClaimNearby` | 领取附近奖励 | button | world_puzzle.cpp `Action("puzzleClaimNearby")` | — | 不可用：同上 |
| `world.puzzleActivateNearby` | 激活附近机关 | button | world_puzzle.cpp `ActivateNearby()` | — | 不可用：需要实体类型判定（InstanceOf/class 指针），RVA 表未提供 |
| `movement.gameSpeed` `movement.gameMultiplier` | 游戏速度/倍率 | toggle/slider | movement.cpp | — | 他模块（移动，task-6） |
| `battle.monsterPassive` | 怪物不主动攻击 | toggle | battle.cpp | — | 他模块（战斗，task-7） |
| `utility.*`（starHeal / page.* / lockTime / timeMinutes / 时段预设 / unlockFog / cycleWeather / toggleGizmos） | 随身面板与环境 | — | Lua `lua_catalog: utility.*` | — | 等 Lua 桥 |
| `fishing.enabled` | 自动钓鱼 | toggle | Lua `fishing.*` | — | 等 Lua 桥 |
| `rewards.claim` | 一键日常与全奖励 | button | Lua `rewards.*` | — | 等 Lua 桥 |
| `exploration.*`（start/stop/waypoints/oculus/chests/puzzles/books/autoClaim/stepDelay/waypointsOnly） | 自动探索 | — | Lua `exploration.*` | — | 等 Lua 桥 |

## 4. 名字表（RVA 表按名字解析）

格式 `命名空间.类::方法(argc)` / `命名空间.类::字段`。下表已用
`tools/rvadb` 对 `build/rva-db/com.manjuu.promilia.rvdb` 实测：**全部命中**（S=静态，I=实例）。

### 4.1 坐标传送 / 贴地（teleport.cpp）

| 名字 | 类型 | 用途 |
| --- | --- | --- |
| `Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity(0)` | S | 当前控制角色 EntityHandle |
| `Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid(0)` / `::get_entity(0)` | I | 句柄→Entity |
| `Lens.Gameplay.Modules.BigWorld.AliveEntity::get_characterMovement(0)` | I | Entity→CharacterMovement |
| `Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement::get_position(0)` | I | 读坐标 |
| `…CharacterMovement.CharacterMovement::SetPosition(2)` | I | 写坐标(Vector3,bool) |
| `…CharacterMovement::set_velocity(1)` / `::ClearAccumulatedForces(0)` | I | 清速度/力 |
| `…CharacterMovement::get_interpolation(0)` / `::set_interpolation(1)` | I | 传送期间关插值再恢复 |
| `Lens.Gameplay.Modules.Azur.AzurWorld::get_positionMgr(0)` | S | PositionManager |
| `Azur.Gameplay.PlayerModule.PositionManager::Set(2)` | I | 位置账本 (EPosLedgerSource=128, pos) |
| `Lens.Gameplay.Modules.BigWorld.BaseData::SetPosition(1)` | I | BaseData 位置 |
| `Lens.Gameplay.Modules.BigWorld.Entity::data` | 字段 @0x18 | Entity→BaseData |
| `Lens.Gameplay.Modules.BigWorld.NavMeshManager::SamplePosition(4)` | S | 贴地采样（半径 500） |
| `…NavMeshManager::VerticalSamplePosition(5)` | S | 竖向采样（depth 20 / step 0.5） |
| `Lens.Gameplay.Managers.WorldScene.WorldSceneManager::GetPositionHeightIgnoreWaterDepth(1)` | S | 地形高度兜底 |
| `…WorldSceneManager::FindNearestNavGroundPoint(4)` | S | 最近导航面兜底 |

### 4.2 自动拾取（pickup.cpp）

| 名字 | 类型 | 用途 |
| --- | --- | --- |
| `Azur.Gameplay.Modules.Azur.AzurWorld::get_Instance(0)` / `::get_CurWorldId(0)` | S/I | 当前世界 id（切世界清缓存） |
| `…AzurWorld::get_service(0)` → `Azur.Gameplay.World.Service.SceneService::get_inScene(0)` | S/I | 场景就绪 |
| `Azur.Gameplay.World.Service.SceneService::map` | 字段 @0x18 | MapService |
| `Azur.Gameplay.Flows.GameFlow::get_inLoading(0)` | S | 加载中跳过 |
| `Lens.Framework.Managers.InputManager::IsForbid(0)` | S | 输入禁用（过场）跳过 |
| `AzurWorld::get_StoryMgr(0)` → `Lens.Gameplay.Story.StoryManager::get_IsPlaying(0)` | S/I | 剧情中跳过 |
| `Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllItems(0)` | S | List<EntityHandle> 掉落物 |
| `Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid(0)`/`::get_entity(0)` | I | 句柄→Entity |
| `Lens.Gameplay.Modules.BigWorld.Entity::data` | 字段 @0x18 | Entity→BaseData |
| `Lens.Gameplay.Modules.BigWorld.BaseData::GetPosition(0)` | I | 掉落物坐标 |
| `BaseData::<entityId>k__BackingField` @0x130 / `<configId>k__BackingField` @0x148 | 字段 | 去重/交互参数 |
| `Azur.Gameplay.Modules.ItemHelper::GetItemConfig(2)` | S | `EItemType`+configId → GenericItemInfo(0x20 结构体) 分类 |
| `Azur.Gameplay.World.Service.Map.MapService::TryInteractObject(11)` | I | 发起拾取 |

分类枚举值来自 dump.cs：`CommonItem=3, Pet=5, Currency=10, HomeBuilding=13, PetEgg=14,
Accessory=15, TaskItem=20, CollectionTool=24`（与 Kibo `enum_names` 顺序一致）。

### 4.3 解密（puzzle.cpp）

| 名字 | 类型 | 用途 |
| --- | --- | --- |
| `Lens.Gameplay.Modules.Azur.AzurWorld::get_PlayableUnitMgr(0)` | S | PlayableUnitManager |
| `PlayableUnitManager::GetUnit(1)` / `::IsPlayableRunning(1)` / `::TryStartPlayable(2)` / `::get_runningPlayableIds(0)` | I | 取/启动/运行中 |
| `PlayableUnitManager::m_UnitsCache` | 字段 @0x50 | List<PlayableUnit> |
| `Lens.Gameplay.Modules.Azur.PlayableUnit::get_id(0)` / `get_worldmapId(0)` / `get_Pos(0)` / `get_initialized(0)` / `get_createReason(0)` / `CheckCanStart(1)` | I | 单元信息 |
| `PlayableUnitHelper::TryStartPlayable(2)` / `SetPlayableUnitFinish(4)` | S | 启动/结算 |
| `PlayableUnitHelper::IsFinish(1)` / `HasFinished(1)` / `IsAllRewardClaimed(1)` / `GetFinishScore(1)` | S | 状态与得分 |
| `GameFlow::get_inLoading(0)` / `AzurWorld::get_StoryMgr`+StoryManager::get_IsPlaying / `AzurWorld::get_DungeonMgr`+DungeonManager 三连 | 混合 | 忙碌判定 |

`EPlayableCreateReason.Worldmap = 1`（硬编码，来自 dump.cs 枚举常量）。

### 4.4 大地图传送（map_teleport.cpp）

| 名字 | 类型 | 用途 |
| --- | --- | --- |
| `Azur.Gameplay.UI.UIManager::IsPageShowed(1)` / `::GetPage(1)` / `::Close(4)` | S | 大地图页面是否打开/取实例/关闭 |
| `Lens.Gameplay.UI.PageBigMap::mapData` @0xA78 / `::m_imgMap` @0x9A8 | 字段 | 地图数据 / 地图 RectTransform |
| `Lens.Gameplay.UI.Map.MapBuilderData::sceneId` @0x18 / `::l2WMatrix` @0x98 | 字段 | 所属场景 / 局部→世界矩阵 |
| `Lens.Gameplay.UI.Map.MapBuilderData::LocalToWorld(1)` | I | 局部坐标→世界坐标（失败退矩阵） |
| `Lens.Framework.Managers.CameraManager::get_uiCamera(0)` | S | UI 相机（可为空） |
| `UnityEngine.Screen::get_width(0)` / `::get_height(0)` | S | 屏幕尺寸 |
| `UnityEngine.RectTransformUtility::ScreenPointToLocalPointInRectangle(4)` | S | 屏幕点→地图局部点 |
| `UnityEngine.Input::get_mousePosition(0)` | S | 光标来源（Android=最后触摸，取不到用屏幕中心） |
| `AzurWorld::get_proxyCenter(0)` → `Azur.Gameplay.World.Proxy.ProxyManager::get_curWorldId(0)` | S/I | 当前世界（与地图 sceneId 校验） |
| `System.String::CreateStringFromEncoding(3)`（byte*,int,Encoding）+ `System.Text.Encoding::get_UTF8(0)` | S | 生成托管字符串 "pageBigMap"（本 so 不导出 il2cpp_string_new） |

## 5. 实现细节 / 与 Kibo 原版的差异

1. **贴地**：`SampleGround()` 依次尝试 NavMeshManager.SamplePosition → 地形高度 →
   VerticalSamplePosition → FindNearestNavGroundPoint；全失败才报错。原版还有碰撞
   `AlignCollisionPosition` 的细采样（0x10C60），本移植简化掉（手机端无鼠标、对精度要求低）。
2. **传送写入顺序**：与 Kibo `Position()` 一致 —— 关插值 → 清速度/力 →
   `SetPosition(pos,false)` → `PositionManager.Set(128,pos)` → `BaseData.SetPosition(pos)` → 恢复插值。
3. **回拉抑制未接入**：原版 hook `MyPlayerPositionComponent.PlayerToOutStuck` 并
   `CheckPlayerPos(false)` 防止客户端把人拉回。本移植没有挂这个 hook，
   传送后可能被地形/服务器拉回；等 hook 方案确定后补（`world_map.cpp` 的
   `AcquireChecks/RestoreChecks` 思路可直接搬）。
4. **自动拾取只做 items 路径**：`Items()` 的扫描/分类/去重/预算完整移植；
   `Interactions()`（宝箱/书籍）依赖遍历 `WorldInteractManager.m_AllWorldInteracts`
   这个 Dictionary，raw RVA 下没有托管枚举器 ABI，故未实现，对应开关注册不可用。
   另：原版还做 `NetDefine.NetErrCodeIgnoreSet` 错误码过滤与 `WorldMapBusy` Lua 排除
   （`__kibo_pick.activeIds`），都没有移植（等 Lua 桥）。
5. **解密不含任务归属过滤**：原版 `TaskIds()` 需要托管类型判定来遍历任务树，
   本移植改用 `createReason==Worldmap` 过滤任务创建的玩法；任务中途的玩法可能被
   跳过或误触发，建议只在明确操作时使用「一键解密附近」。
6. **解密领奖不可用**：`ClaimPlayableFinishRewards(unit, List<int>, int, Action)` 需要
   `new List<int>()`，本 so 没有 `il2cpp_object_new`/GC API，无法构造托管 List；
   因此 `world.puzzleClaimRewards`、`world.puzzleClaimNearby` 注册不可用。
   结算（SetPlayableUnitFinish）本身是完成的，奖励需要玩家手动领或等托管分配能力。
7. **大地图光标**：原版 Windows 用 `GetCursorPos/ScreenToClient`；Android 用
   `Input.mousePosition`（触屏上是最后一次触摸位置），越界/为 0 时退化为屏幕中心。
   所以手机上用法是：打开大地图 → 把目标拖到屏幕中央（或手指停在目标上）→ 点「传送到地图光标」。
8. **大地图关闭**：用 `UIManager.Close("pageBigMap", null, null, true)`，best-effort。

## 6. List 布局回退（非名字路径）

RVA 表里只有泛型定义 `System.Collections.Generic.List<T>`（方法 RVA 为空），
没有 `List<EntityHandle>.get_Count/get_Item` 这类闭合实例化方法。因此 `ListApi`：

1. 先试名字（`System.Collections.Generic.List<...>::get_Count(0)` / `get_Item(1)` 的多种拼写），
   命中就用方法调用；
2. 否则回退到 **IL2CPP arm64 的 List<T> 固定布局**：
   `Il2CppObject 头 0x10 | T[] _items @0x10 | int _size @0x18 | int _version @0x1C`，
   数组元素从 `0x20` 开始（引用类型 8 字节、int32 4 字节）。
   读取前校验 `0 <= _size <= 200000`、`_items != null`，越界返回失败。

这是通用 Corlib 布局，跟游戏版本无关，但属于「已知布局」而非常量名解析；
换 Unity 大版本（改变对象头/数组布局）时需重新确认。若后续 `tools/rvadb` 补上
闭合泛型实例化方法，`ListApi` 会自动优先走名字路径。

## 7. 等 Lua 桥清单（注册不可用）

`pickup.oculus`、`pickup.breakable`、`pickup.home`、`tasks.teleport`、`tasks.begin`、
`tasks.stop`、`tasks.findPosition`、`radar.category`、`radar.autoTp`、`radar.scan`、
`radar.results`、`fishing.enabled`、`rewards.claim`、`exploration.*`、
`utility.*`（含 10 个 `utility.page.*`）。

这些在 Kibo 里由 `src/lua/` 模块（`__kibo_pick`/`__kibo_exp`/`__kibo_task`/`__kibo_daily` 等）
或 Lua 桥直接执行，本移植不硬写，等 `lua_bridge` 就绪后接（接口在
`docs/ARCHITECTURE.md` 的 lua bridge 一节）。

## 8. 实测步骤（真机）

1. `./tools/build_apk.sh` → `build/kibo-module.apk`（自带 `assets/rva/<pkg>.rvdb`）。
2. 安装 APK，LSPosed 勾选目标包（`com.manjuu.promilia` / `...bilibili` / `com.jimi.azurpromilia`）。
3. 打开游戏进大世界，等 logcat `Kibo` tag 出现：
   `[names] RVA 表就绪 classes=… methods=… base=0x…` 和 `features tick thread started`。
4. 悬浮窗菜单 → 传送页：
   - 「读取当前位置」→ 观察 logcat / `LastMessage`（宿主可用 `nativeAvailableJson` 与后续
     IPC 查询看输出）；X/Y/Z 应被回填。
   - 填 X/Y/Z → 「传送」；勾选「贴地」时先 NavMesh 采样再落点。
   - 打开大地图 → 「启用地图传送」→ 地图上把目标放到屏幕中央 → 点「触发快捷键」格
     （`world.mapTeleport`）执行传送。
5. 世界页：
   - 勾「自动拾取」+ 分类，站到掉落物附近；下一轮（间隔 0.5s）应自动交互。
   - 「刷新附近」输出附近解密列表；「一键解密附近」启动最近玩法；
     「取消待结算解密」「重置跳过」可复位。
6. 失败时只在 logcat 打一条：`[Kibo] world: <控件id> 失败: <原因>`；
   菜单可用性查询返回 false 时端口提示原因（缺哪个名字）。

**当前实测阻塞**：宿主 150ms 线程不是 Unity 主线程，`world::Tick()` 只做纯内存设置；
需要先补「游戏线程每帧调用 `world::TickGameThread()`」的 hook 点（见 §1），
否则步骤 4–5 中所有游戏读写都不会真正执行（安全惰性，不崩）。

## 9. 已知风险

1. **无 hook 时惰性**：见 §1，必须补游戏线程入口。
2. **回拉**：传送后可能被拉回（§5.3）。
3. **裸调用 ABI**：IL2CPP 方法体尾部有 `const MethodInfo*`，本模块统一补 `nullptr`；
   对泛型/虚方法可能不够，调用失败表现为游戏内无效果（不是崩溃），需要按函数逐个验证。
4. **字段偏移依赖 dump 版本**：全部走 RVA 表名字，换版本重跑 `tools/rvadb/gen.py` 即可；
   硬编码的只有枚举常量（`EItemType` / `EPlayableCreateReason`）和 List<T> 布局。
5. **List 布局回退**：见 §6。
6. **拾取/解密频率**：拾取按 `interval`（默认 0.5s）分帧，每轮最多 `maxSends` 次交互；
   解密自动模式每 20 帧、间隔 ≥2.5s，与原版一致；都可能有风控影响，自行调大间隔。
