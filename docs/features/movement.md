# 视觉 + 自由移动（Kibo movement.cpp → 安卓）

移植来源：Kibo 1.0.0 `/storage/emulated/0/Kibo-main/src/features/movement.cpp`
（菜单排布 `src/menu_draw.inl` 第 2/3 页 352-353、361-376、387；控件元数据 `src/features/movement_catalog.json`）。
代码位置：`native/src/features/movement/`

| 文件 | 内容 |
| --- | --- |
| `common.hpp` / `common.cpp` | 名字缓存、可用性注册、菜单 id 分发、游戏线程命令队列、每帧驱动、日志去重 |
| `movement_visual.cpp` | 视觉页：帧率 / FOV / 去虚化 / 隐藏 UI（+ customUid、ESP 注册为不可用） |
| `movement_move.cpp` | 自由移动页：游戏速度 / 移速 / 无限冲刺 / 自由飞行 |

统一入口（Lead 的 `native/src/features/dispatch.cpp`）：

| 入口 | 行为 |
| --- | --- |
| `kibo::features::InitAll()` → `movement::RegisterFeatures()` | 注册 spec/menu.json 里全部相关控件 id 的可用性（幂等） |
| `kibo::features::ApplySet(id, value)` → `movement::Set()` | `movement.*` 前缀或裸 key 归本模块，其它页前缀静默放行给 battle/world |
| `kibo::features::ApplySetText(id, text)` → `movement::SetText()` | 同上 |
| `kibo::features::TickAll()`（150ms，普通线程）→ `movement::Tick()` | **只确保每帧驱动已装，不调用游戏方法**（见「线程模型」） |

id 归属规则：`movement.*` 与裸 key 先归本模块；`movement.teleportX/teleport/readPosition/tpSnapGround/collect*` 是**传送页**的 key，
本模块识别到但不处理，静默返回 false 让 `ApplySet` 继续问 world 模块（不会误 log、不会误接管）。
其它页前缀（`battle.` / `world.` / `utility.` / `story.` …）直接放行。

## 线程模型（与 Kibo 的差异，2026-12-09 更新）

Kibo 在 Windows 上所有功能都在游戏线程的 `Tick()` 里跑；安卓这边：

1. 命令入口（IPC）不在游戏线程：`Set/SetText` 只做「归属 + 依赖名字」的同步判断，然后压进队列；
2. 每帧驱动是 driver_present 的 **Present 帧**（包装 `vkQueuePresentKHR`，等价 PC 的 D3D Present hook）：
   每帧调 `movement::TickFrame(dt)` → 排空命令队列 + `move::TickMove(dt)` + `visual::TickVisual()`；
   dt 用两次 present 的间隔（同 PC 的 QueryPerformanceCounter，非法值退回 0.016）；
3. 首次 Present 之前的罕见情况下才退化为「调用线程直接应用」并只 log 一次；
4. `kibo::features::TickAll()` 的 150ms 线程只调 `movement::Tick()`，**绝不**在那里调用游戏方法；
5. 默认不 patch `UnityEngine.Time.get_deltaTime`（`kUseInlineHookDriver=false`，历史原因见下），
   但功能自身的 hook（FOV setter / AZSetFade / SetDodgeCoolDown / 体力 setter / 输入派发）照 PC 的时机安装。

## 控件 id 表

「菜单源码」= Kibo `src/menu_draw.inl` 行号；「Kibo 逻辑」= `src/features/movement.cpp` 行号。
名字一栏是安卓侧真正解析的 `命名空间.类::方法(argc)` / `命名空间.类::字段`（来源 `BindRuntimeMetadata` 1044-1176）。

### 视觉页（page `visual`）

| 控件 id | 菜单源码 | Kibo 逻辑 | 安卓用到的名字 | 状态 |
| --- | --- | --- | --- | --- |
| `movement.fpsUnlock` | 361 | `ApplyFps` 339 / `RestoreFps` 344 | `UnityEngine.Application::set_targetFrameRate(1)`、`get_targetFrameRate(0)`、`UnityEngine.QualitySettings::set_vSyncCount(1)`、`get_vSyncCount(0)` | ✅ 已实现（开时存原值并关 vsync，目标 `unlimitedFps ? -1 : targetFps`；250ms 重放，同 Kibo） |
| `movement.unlimitedFps` | 361 | 同上 | 同上 | ✅ 已实现 |
| `movement.targetFps` | 362 | 同上 | 同上 | ✅ 已实现（30..360 校验） |
| `movement.fov` | 372 | `ApplyFov` 318 / `FovDetour` 304 / `RestoreFov` 310 | `UnityEngine.Camera::get_main(0)`、`get_fieldOfView(0)`、`set_fieldOfView(1)`、`get_usePhysicalProperties(0)`、`get_sensorSize(0)`、`get_focalLength(0)`、`set_focalLength(1)` | ✅ 已实现（hook `set_fieldOfView` 保持覆盖；物理相机按 `sensorSize.y/(2·tan(fov/2))` 同步焦距；每帧对齐） |
| `movement.fovValue` | 372 | 同上 | 同上 | ✅ 已实现（10..150） |
| `movement.noFade` | 372 | `EnableNoFade` 455 / `Fade3Detour` 447 / `Fade4Detour` 451 | `Lens.Gameplay.Managers.RendererSetterExtension::AZSetFade(3)`、`AZSetFade(4)` | ✅ 已实现（hook 两个重载；`fade<1` 且 layer∈{9,23} 时顶到 1；返回 16 字节 `SetterHandle` 原样透传） |
| `movement.hideUi` | 375 | `ApplyUi` 481 / `RestoreUi` 475 | `Lens.Framework.Managers.CameraManager::get_uiCamera(0)`、`UnityEngine.Camera::get_cullingMask(0)`、`set_cullingMask(1)`、`Lens.Gameplay.Modules.Azur.AzurWorld::get_HUDMgr(0)`、`Lens.Gameplay.Modules.Azur.WorldHud.WorldHudManager::SetAllVisible(2)` | ✅ 已实现两半：UI 相机 cullingMask=0 + `SetAllVisible(false, "KiboHideUI")`（managed string 用 `kibo::world::MakeString` 生成）。恢复时写回 mask 并 `SetAllVisible(true, "KiboHideUI")` |
| `movement.customUid` | 376 | `EnableUid` 615 / `ApplyUid` 647 / `ReplaceUid` 509 | —（未解析名字） | ❌ 未实现（缺 API，见下）；注册为不可用，`Set` 时只 log 一次 |
| `movement.customUidText` | 387 | `SetText` 1265 | — | ❌ 未实现（同上） |
| `movement.esp` / `espRange` / `espBox` / `espHp` / `espName` / `espDist` / `espToughness` / `espChests` / `espItems` / `espTeleport` / `espDirection` / `espShiny` / `espMonsters`（13 个） | 364-370 | `ApplyEsp` 1006 等 | — | ⛔ 不属本批次：ESP 需要每帧实体遍历 + 悬浮窗叠加渲染（M4），13 个 id 明确注册 `nullptr` |
| `utility.noCamera` | 373 | 属 utility 后端 | — | ⛔ 不属本模块：注册 `nullptr`（本批次无实现），菜单显示未接入 |
| `utility.hideDamage` | 375 | 属 utility 后端 | — | ⛔ 同上 |

### 自由移动页（page `movement`）

| 控件 id | 菜单源码 | Kibo 逻辑 | 安卓用到的名字 | 状态 |
| --- | --- | --- | --- | --- |
| `movement.moveSpeed` | 353 | `ApplySpeed` 279 / `RestoreSpeed` 271 | `Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity(0)`、`EntityHandle::IsValid(0)`、`EntityHandle::get_entity(0)`、`Entity::data`（字段）、`AliveData::<aliveProperty>k__BackingField`（字段）、`AliveProperty::GetBattlePropertyData(1)`、`AddBattlePropertyForceValue(2)`、`RemoveBattlePropertyForceValue(2)`、`BattlePropertyData::<ratio>/<useMaximumValue>/<maximumValue>`（字段） | ✅ 已实现（属性 45；`force=(倍率-1)*ratio`；原上限会压住 force 时先关 `useMaximumValue`，关闭时写回） |
| `movement.moveMultiplier` | 353 | 同上 | 同上 | ✅ 已实现（1..20） |
| `movement.infiniteSprint` | 353 | `EnableSprint` 425 / `SprintTick` 372 / 三个 detour 401,411,421 | `MountControlUtility::SetDodgeCoolDown(2)`（hook）、`MountData::SetParagliderStamina(1)`（hook）、`PetData::SetParagliderStamina(1)`（hook）；`SkillProperty::GetSkillBySlot(1)`、`SkillProperty.Skill::<coolDown>`、`CoolDown::get_currentChargeCount(0)`/`set_currentChargeCount(1)`/`SetCurrentCoolTime(1, MyFloat)`/`NotifySkillCooldownChanged(0)`/`chargeMaxCount`、`AliveData::<skillProperty>`、`MountData::<mountProperty>/<paragliderStamina>/<dodgeCoolDown>`、`BaseMountProperty::<paragliderMaxStamina>`、`PetData::<paragliderStamina>/<dodgeCoolDown>` | ✅ 全量逐行移植：`SprintTick` 技能槽 101/102/202/751/755/756/757/758/759 冷却清零（充能补满 + SetCurrentCoolTime(MyFloat) + 通知）+ MountData/PetData 闪避冷却 + 滑翔体力顶满；每帧（TickMove）与开启时各调一次，同 PC |
| `movement.freeMove` | 352 | `EnterFlight` 191 / `RestoreFlight` 175 / `FlightTick` 245 / `Position` 216 | `EntityManager::get_ControllingEntity(0)`、`EntityHandle::IsValid(0)`/`get_entity(0)`、`AliveEntity::get_characterMovement(0)`、`CharacterMovement::get_position(0)`/`SetPosition(2)`/`set_velocity(1)`/`ClearAccumulatedForces(0)`/`get|set_interpolation(0|1)`/`get|set_constrainToGround(0|1)`/`get|set_detectCollisions(0|1)`、`CharacterControlProperty::get_enableMovement(0)`/`EnableMovement(1)`/`get_applyGravity(0)`/`EnableGravity(1)`、`ControlProperty::SetCanUseGravity(1)`、`BaseData::get_CanBeCollisionChecked(0)`/`SetCanBeCollisionChecked(1)`/`SetPosition(1)`、`AzurWorld::get_positionMgr(0)`、`PositionManager::Set(2)`、`Camera::get_main(0)`、`Component::get_transform(0)`、`Transform::get_forward(0)`/`get_right(0)` + `Entity::data`、`AliveData` 三个属性字段、`MoveProperty::<ignoreBarrier>/<IsOpenORCA>/<gravity>/<Velocity>`、`ControlProperty::canUseGravityCounter`；输入/落位（jshook 同款）：`Lens.Framework.Managers.InputManager::OnKeyEvent(3)`（hook）、`InputManager::OnAxisEvent(2)`（hook）、`InputManager::GetKeyCache(1)`（轮询兜底）、`JoystickManager::GetPlayerJoystick(0)`→`LJoystick::get_Direction(0)`（轮询兜底）、`AliveEntity::SetPosition(2)`、`PlayerData::SetPlayerMoveAxis(1)` | ✅ 已实现：EnterFlight/RestoreFlight/FlightTick/Position 逐行照 PC；输入换安卓游戏原生输入（hook `OnKeyEvent`：跳跃=上升/闪避=下降/攻击=加速；hook `OnAxisEvent(EMainMoveMent)`：前后左右轴），详见「飞行输入（安卓）」；每帧再按 jshook 调 `PlayerData.SetPlayerMoveAxis(0,0)` 清摇杆 + `AliveEntity.SetPosition(pos, true)` 实体级落位。`ManualDestination`（落地吸附 NavMesh）是传送页用的，这里不需要 |
| `movement.flightSpeed` | 352 | `Set("flightSpeed")` 1217 | — | ✅ 已实现（0.1..200；按 `camera.forward/right` + 升降 位移，加速档 ×2） |

### 世界页但后端是 movement 的两项

| 控件 id | 菜单源码 | Kibo 逻辑 | 安卓用到的名字 | 状态 |
| --- | --- | --- | --- | --- |
| `movement.gameSpeed` | 世界页 `wd_time` | `ApplyTime` 348 / `RestoreTime` 360 | `Lens.Gameplay.Modules.BigWorld.TimeScaleManager::SetGlobalTimeScaleForever(6)`、`RemoveGlobalTimeScale(1)` | ✅ 已实现（参数与 Kibo 一致：priority=0、campFilter=255、entityFilter=0x20000007ED17ED4E、syncCamera=false、callback=null；倍率≈1 时不注册） |
| `movement.gameMultiplier` | 世界页 `wd_time` | 同上 | 同上 | ✅ 已实现（0.1..10） |

> 可用性判定与 Kibo `BindRuntimeMetadata` 末尾的 `group()`（1161-1176）一致：所需方法/字段任缺一个 →
> 该控件注册为不可用（菜单显示未接入），只 log 一次缺失清单。RVA 表未就绪时全部不可用属预期。

## 飞行输入（安卓，2026-12-09 改为游戏原生输入 API）

PC 版在 `FlightTick` 里用 `GetAsyncKeyState` 读 WASD + Space/Ctrl；安卓没有键盘，按
`/storage/emulated/0/jshook_ly_v10.js`（同款游戏可用脚本）的做法接**游戏自己的输入系统**：

| 用途 | 游戏 API（安卓） | 用法 |
| --- | --- | --- |
| 按键 | `Lens.Framework.Managers.InputManager::OnKeyEvent(EInputKeyType, bool isPress, bool isUIOperation)`（实例，3 参） | **hook**；这就是脚本里 `InputManager.HookKey` 的派发点，hook 它等价于 HookKey，但不用构造 managed delegate（无 GC 回收风险，参数直接是枚举值） |
| 轴 | `InputManager::OnAxisEvent(InputManager.EInputAxisType, Vector2)`（实例，2 参） | **hook**；这就是 `AddAxisListener` 的派发点，`axisType == EMainMoveMent(1)` 时记录 axis（事件驱动，值粘住，收 0 回中） |
| 按键兜底 | `InputManager::GetKeyCache(EInputKeyType)`（静态，1 参） | 按键 hook 装不上时每帧轮询 |
| 轴兜底 | `JoystickManager::GetPlayerJoystick(0)` → `LJoystick::get_Direction(0)` / 字段 `input`(0xC8) | 轴 hook 没收到事件时轮询 |
| 落位 | `Lens.Gameplay.Modules.BigWorld.AliveEntity::SetPosition(Vector3, bool forceMovement)`（实例，2 参） | 每帧 `SetPosition(pos, true)`，脚本同款 |
| 清摇杆 | `Lens.Gameplay.Modules.BigWorld.PlayerData::SetPlayerMoveAxis(Vector2)`（实例，1 参） | 每帧 `(0,0)`，避免飞行时角色自己还在走（脚本同款） |

枚举值取自游戏 dump.cs（`/storage/emulated/0/蓝原/com.manjuu.promilia/dump.cs`，与脚本里的
`IK.EMainXXX` / `EInputAxisType` 是同一份）：

| 枚举 | 值 |
| --- | --- |
| `EInputKeyType.EMainEvade`（下降，PC 的 Ctrl） | 2 |
| `EInputKeyType.EMainJump`（上升，PC 的 Space） | 3 |
| `EInputKeyType.EMainAttack`（加速档，PC 的 Shift） | 38 |
| `EInputKeyType.EMainFlyUp` / `EMainFlyFall` / `EMainFlySprint` | 64 / 65 / 66 |
| `EInputAxisType.EMainMoveMent`（主移动轴，拼写就是 MoveMent） | 1 |

每帧（Present 帧的 `TickMove`）：读轴（OnAxisEvent 粘住值 > 摇杆轮询 > 手动）→ 读升降
（跳跃/飞行上升 = +1，闪避/飞行下降 = -1，再叠加手动 up）→ 按相机 forward/right 算位移 →
`Position()`（PC：清速度/插值 + CharacterMovement.SetPosition + 位置台账 + BaseData）→
`AliveEntity.SetPosition(pos, true)`（jshook 同款实体落位）→ 清 `MoveProperty.Velocity`。

**为什么不用 HookKey / AddAxisListener 本身**：那两个 API 的参数是 managed delegate
（`InputManager.KeyCallback : MulticastDelegate` / `AxisCallback`），native 侧要自己造 delegate
对象（`.ctor(object, IntPtr)` + `invoke_impl` 布局 + gchandle 保活），没有实机验证手段，ABI 猜错就是崩。
hook 同一套输入管线更上游的派发方法，语义等价、参数全是值类型，风险低一个数量级。

### 实机确认（自由飞行）

1. 进游戏到可操作角色，打开「自由移动」。
2. logcat（tag `Kibo`）应出现：
   - `每帧驱动已接入：Present 帧 TickFrame`（每进程一次）
   - `自由移动已开启：位置=(x,y,z) 速度=15.0m/s 按键=OnKeyEvent 轴=OnAxisEvent`
   - `飞行输入：InputManager.OnKeyEvent hook 已装上（跳跃=上升/闪避=下降/攻击=加速）`
   - `飞行输入：InputManager.OnAxisEvent hook 已装上（EMainMoveMent 轴）`
   - 有摇杆输入时（首次）：`飞行输入：InputManager.OnAxisEvent(EMainMoveMent) 已接入 axis=(x, y)`
3. 推移动摇杆 → 角色沿相机朝向平移；按跳跃 → 上升；按闪避 → 下降；按住攻击 → 2 倍速。
4. 松开摇杆 → 停住（轴事件回 0）；关闭「自由移动」→ 落回地面、碰撞/重力恢复。
5. 如果日志里是「按键 hook 不可用：退化为轮询 InputManager.GetKeyCache」→ 按键走轮询，仍可用；
   若再看到「按键 hook 未解析到」类日志，说明名字层没命中，发日志回来。

## 未实现部分（缺什么）

1. **customUid / customUidText**（Kibo 509-696）
   需要：`UnityEngine.Object::FindObjectsOfType(System.Type, bool)` 返回数组并按元素遍历、
   `TMPro.TMP_Text::get_text/set_text`、`SetTextInternal`、`OnEnable` 系列 hook、
   **构造 managed System.String**（Kibo `string_new_len`）、GC 句柄（`gchandle_new/free`）保住对象。
   `native/include/kibo/game_api.hpp` 目前只提供方法/字段解析 + `Invoke` + 指针/数值读写，
   没有数组遍历、字符串构造、GC 句柄 API，所以做不了；强行写会崩。
   → 需要 `game_api` 增补：`StringNew/NewLen`、`StringLength/StringUtf8`、`ObjectClass`、
   `ArrayLength/ArrayElement`、`GCHandleNew/Free`（或者在 `game_api` 层拿 `FindObjectsOfType` 结果数组）。
2. **ESP 13 个控件**：M4 范围（每帧实体遍历 + 悬浮窗叠加渲染），不是本任务。

> 2026-12-09 已补完：hideUi 的 HUD 半段（`WorldHudManager.SetAllVisible` + managed string）、
> infiniteSprint 的技能冷却重置（技能槽 101/102/202/751/755/756/757/758/759）、
> freeMove 的按键升降/加速（`InputManager.OnKeyEvent`，跳跃=上升/闪避=下降/攻击=加速）。

## 实测步骤（等实机）

前提：LSPosed 勾选目标包 → 进游戏（登录到可操作角色）→ 悬浮窗菜单 → 视觉/自由移动页。

1. 看 logcat（tag `Kibo`，同时写 `code_cache/kibo/kibo.log`）：
   - 正常：`[Kibo/movement] 每帧驱动已接入：Present 帧 TickFrame（dt 取自 present 间隔）`（一次）
   - hook 失败：`hook <key> 安装失败：<MH_STATUS>，功能降级为可用但可能不生效`（每个 hook 一次）；
     装成功：`[Kibo/movement] FOV hook：… 已装上` / `无限冲刺 hook：… 已装上` /
     `去虚化 hook：… 已装上` / `飞行输入：InputManager.OnKeyEvent hook 已装上`。
   - 名字缺失：`方法未解析到：…(argc=N)，相关控件注册为不可用`（每个名字一次）、
     `… 依赖的游戏名字未解析到（RVA 表未就绪时属预期），控件注册为不可用`（每个控件一次）；
     这类情况下菜单应显示「未接入」，且**不应有重复刷屏**。
2. 帧率：开 `解锁帧率`（无上限默认开）→ 观感应无 60 上限；关掉 → 恢复原帧率与 vsync。
   可用 `帧率上限=30` 看是否明显降帧。
3. FOV：开 `视野 FOV`，拖 `FOV 角度` 30/80/150 → 画面视角变化；关掉 → 恢复原 FOV。
4. 去虚化：找会「角色变半透明」的镜头（贴近墙体/树、对话镜头），开 `去虚化` → 角色保持不透明。
5. 隐藏 UI：开 → HUD/按钮消失；关 → 回来（若 HUD 还在，是上面第 2 条未实现的 HUD 半段）。
6. 游戏速度：`gameSpeed` 开 + 倍率 2.0 → 动作/计时明显加速；关 → 恢复；倍率 1.0 时应无变化。
7. 移速：`moveSpeed` 开 + 倍率 3 → 跑动明显变快；关 → 恢复；换角色/坐骑后应继续生效（Tick 会重挂）。
8. 无限冲刺：开 → 连续闪避不进入冷却、坐骑/奇波滑翔体力不掉。
9. 自由移动：开 `自由移动` → 角色悬停、不再下落/穿墙；推游戏内移动摇杆 → 角色沿相机朝向飞（抬头+前推=上升）；
   松开摇杆 → 停住；关 → 落回地面、碰撞恢复。日志确认见「飞行输入（安卓）」一节的实机确认步骤。
10. 关主开关 / 退出菜单：所有改动应恢复（帧率、FOV、时间倍率、移速、飞行、隐藏 UI）。

## 已知风险

1. **无 GC 句柄 API**：主相机 / UI 相机 / 角色 data 只保存裸指针做身份比较。所以
   - FOV、hideUi 恢复前都先比 `Camera.get_main()` / `CameraManager.get_uiCamera()` 是不是同一台，
     不是就跳过恢复（宁可少还原，也不写已回收对象）；
   - 飞行保存的字段只在「当前受控角色 data 仍是当初那个」时写回，否则直接丢弃。
   切场景/切角色时可能残留少量未还原状态（重力/碰撞由角色自身数据生命周期兜底）。
2. **IL2CPP 异常无法捕获**：`game::Invoke` 是裸函数指针调用，managed 异常会直接穿过 native 帧；
   所以每个功能入口都先检查名字/空指针，宁可返回 false 也不硬调。首次实机若某功能崩，
   先按 docs 里的名字逐个用 `feature status` / 日志核对。
3. **调用时机**：`get_deltaTime` detour 会在游戏主循环里调用 `Position` 等重方法（与 Kibo 的 Tick 频率一致）；
   若某机型 Unity 把 `get_deltaTime` 内联掉（hook 失败），会退化成「命令在 IPC 线程直接应用」，
   此时可能不安全——日志里能看到 `每帧驱动不可用：设置在调用线程直接应用…`。
4. **隐藏 UI 只遮了 cullingMask**：游戏若用其它相机/Overlay 画 HUD，可能仍可见（待实测）。
5. **freeMove 与传送/剧情镜头**同时开启时，位置每帧被飞行覆盖，属预期（Kibo 同样行为）。

## 自检

- `./tools/build_apk.sh`：native（含本目录 4 个 .cpp）编译通过、APK 出包、`apksigner verify` 通过。
- 本目录不依赖其它页代码；所有跨模块调用只经过 `kibo::game`（方法/字段/Invoke/RegisterFeature）
  与 `kibo::hook`（`MH_*`，hookbe 已换 ShadowHook 后端，接口不变）。
- 失败路径：名字解析不到 → 控件不可用 + 每个名字只 log 一次；hook 失败 → log 一次并降级
  （FOV 仍每帧硬写、去虚化/冲刺降级为不生效）；无 hook 后端 → `EnsureHookRuntime` 只 log 一次。
