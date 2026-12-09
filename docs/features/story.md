# 剧情（story）+ 游戏内时间预设（utility.timeMinutes.preset.*）

> 模块目录：`native/src/features/story/`（story_features.hpp / story_features.cpp）
> 移植来源：PC Kibo `src/features/story.cpp`（507 行）+ `story_catalog.json` +
> `src/menu_draw.inl:246,443,458-478,676-688` + `src/features/lua_catalog.json:702-731`。
> 名字依据：Android dump.cs（`/storage/emulated/0/蓝原/com.manjuu.promilia/dump.cs`），
> 每条 RVA / 字段 offset 都用 `tools/rvadb/dump.py --pkg com.manjuu.promilia` 核对过。

## 1. 控件清单（15 个，与 spec/menu.json 对齐）

| 控件 id | 类型 | PC 来源 | 本模块实现 |
| --- | --- | --- | --- |
| `app.storyFocus` | toggle | menu_draw.inl:246 / application.cpp:141,583 | SetFocus：本地门控 + 还原现场（不调游戏方法） |
| `story.storyUnlockSkip` | toggle | story_catalog.json + Unlock() | 字段覆盖（无 hook，见 §4） |
| `story.storySkipAnim` | toggle | DesiredSpeed/Animation/ForceSkip | 每片段一次 ForceSkip + 速度 4x 上限 |
| `story.storySkip` | button | Action() storySkip | Refresh + ForceSkip \|\| NextDialog |
| `story.storyStopSkipAll` | button | Action() storyStopSkipAll | bulk=false（纯内存） |
| `story.storySkipAll` | button | Action() storySkipAll + Bulk() | 连续跳过状态机（110ms 节拍 / 90s / 100 段 / 卡住 10s 自停） |
| `story.storyUnstuck` | button | Unstuck() | 全套脱困（见 §3） |
| `story.storySpeedOn` | toggle | ApplySpeed() | 写 m_StoredPlaySpeed + SetPlaySpeed |
| `story.storySpeedMultiplier` | slider 1.0-10.0 | Set() clamp(1.0,9.9) | 存 float，ApplySpeed 用 |
| `story.storyAutoPlay` | toggle | Auto() | IsAutoPlay/SetAutoPlay + 每 1.5s 下一句 |
| `story.storyAutoPick` | toggle | Pick() | 分支选项自动选（跳过 locked/greyed） |
| `utility.timeMinutes.preset.360` | button | menu_draw.inl:676-683 | 写 utility.timeMinutes=360 + lockTime=true（Lua）+ 立即 GameTime 拨时间 |
| `utility.timeMinutes.preset.720` | button | 同上 | 720（12:00） |
| `utility.timeMinutes.preset.1080` | button | 同上 | 1080（18:00） |
| `utility.timeMinutes.preset.0` | button | 同上 | 0（00:00） |

## 2. 名字 / 字段（全部用 Android dump 核对，rvdb 查询全部命中）

方法（`game::Method`，argc 为不含 this/MethodInfo 的参数个数）：

| PC key | Android 名字 | argc | 备注 |
| --- | --- | --- | --- |
| manager | Lens.Gameplay.Modules.Azur.AzurWorld::get_StoryMgr | 0 | 静态 |
| page | Lens.Gameplay.Story.StoryManager::GetPageStory | 0 | 静态 |
| playing | Lens.Gameplay.Story.StoryManager::get_IsPlaying | 0 | |
| state | Lens.Gameplay.Story.StoryManager::get_CurrentState | 0 | 返回 EStoryState（int32） |
| skip | Lens.Gameplay.Story.StoryManager::SkipStory | 0 | 返回 bool |
| stop | Lens.Gameplay.Story.StoryManager::Stop | 0 | |
| cleanQte | Lens.Gameplay.Story.StoryManager::ForceCleanupQTE | 0 | |
| isAuto | Lens.Gameplay.Story.StoryManager::IsAutoPlay | 0 | |
| managerAuto | Lens.Gameplay.Story.StoryManager::SetAutoPlay | 1 | bool |
| maskOff / newMaskOff | StoryManager::StoryScreenMaskOff / StoryScreenNewMaskOff | 0 | 静态 |
| endMask / dispose / realEnd | StoryController::ForceCloseEndMask / ForceDispose / DoStoryRealEnd | 0 | |
| sectionSpeed | StorySection::SetPlaySpeed | 2 | float, bool |
| blocked | StorySection::get_isBlockAutoNext | 0 | |
| setSkip / skipColor / closeSkip | PageStory::SetSkipState / RefreshSkipButtonColor / CheckAndCloseSkipPage | 1/0/0 | |
| pageAuto / checkAuto / nextDialog | PageStory::SetAutoPlay / CheckAuto / DoPlayNextDialog | 1/0/0 | |
| pause / blackOff | PageStory::SetUIPause / HideBlackScreenImmediate | 1/0 | |
| pageMaskOff / pageNewMaskOff / closePage | PageStory::StoryScreenMaskOff / StoryScreenNewMaskOff / PlayHideAnimAndClose | 0/0/1 | closePage 参数 System.Action |
| branchOpts / pick | PageStoryBranch::get_opt / OnInteractClick | 0/1 | |
| mask / maskShowing / forceMaskClose | BlackMaskManager::get_Instance / get_IsAnyShowing / ForceCloseAll | 0/0/1 | ForceCloseAll 参数 string |
| loading | Azur.Gameplay.Flows.GameFlow::get_inLoading | 0 | 静态 |
| clearInput / forceDisable / activateInput | Lens.Framework.Managers.InputManager::ForceCleanForbidInput / SetForceDisable / ActivatePlayerInput | 1/1/0 | 前两个静态 |
| timeScale / setTimeScale | UnityEngine.Time::get_timeScale / set_timeScale | 0/1 | 静态 |
| unityAlive | UnityEngine.Object::op_Implicit | 1 | 静态，Object->bool |
| GameTime | Lens.Gameplay.Modules.Azur.GameTime::GetTimeOfDayTickFactor / SetTimeOfDayTickFactor / SetVirTimeWithMinute | 0/1/1 | 静态；PC 由 Lua applyEnv 调用 |

字段（`game::FieldOffset`，PC Initialize 的五张必需表 + Unstuck/分支用的字段）：

- StoryManager: `<controller>k__BackingField`、`m_StoredPlaySpeed`
- StoryController: `m_Section`、`<sectionPlayTime>k__BackingField`
- StorySection: `m_CurrentFragment`、`isSkip`、`<playSpeed>k__BackingField`、`m_IsPaused`、
  `m_IsDestroy`、`m_IsInitFinished`、`m_BPlusTimeline`、`StoryType`
- StoryFragment: `config_IsSkipBreak`、`config_IsCanSkip`、`noSkipDuration`、`IsEnding`、
  `m_IsReadyToEndInterrupted`、`m_IsDestroy`、`movieObj`、`m_fragmentState`
- PageStory: `m_IsBranchOpen`、`m_IsBranchVisible`、`m_IsUIPause`、`m_ExternalForbidSkip`、
  `m_canSkip`、`m_BranchModule`、`m_isCountdown`、`m_SkipPageState`、`m_currState`、
  `m_DialogWriter`、`m_BlackWriter`、`m_SubtitleWriter`
- PageStoryBranchParams: `textList`；StoryBranchOption: `isGreyed`、`isLocked`

枚举常量（dump.cs 固化，数值与 PC 一致；PC 读 literal 静态字段，本 so 读不到）：

```
EStoryState: None=0 PlaySectionStart=13 StoryEndMask=19 RecoverProcessStart=20 StoryRealEnd=22
FragmentState: kIdle=0 kDone=3
StoryFragmentType: kNone=0 kDialog=1 kVideo=3 kBranch=4 kShow=5 kALevel=6
StoryType: NormalStory=0 NpcDialog=1 FreedomDialog=2 TimelineStory=3 Video=4
PageStory.EDialogTextState: NONE=0 SHOWING=1 WAIT_FOR_CLICK=2 ENDING=3
InputManager.EForbidInputReason: PlayStory=4 PlayNoUIStory=5 LuaPageForbid=7 PlayTimeline=9 TaskPlayCamera=13
```

换游戏版本时：`python3 tools/rvadb/dump.py --pkg com.manjuu.promilia --method ...` 复核名字，
`--field ...` 复核字段；枚举值到新 dump.cs 的 `public const ...` 行对一遍。

## 3. PC 函数 -> 本模块函数对照

| PC story.cpp | 本模块 | 说明 |
| --- | --- | --- |
| Initialize（375-422） | ResolveNames + MetaWhy/SkipWhy/... | 五张字段表 + 必需方法，全都"名字在就可用" |
| Context（88-98） | BuildContext | manager→controller→section→fragment→page，判活 |
| Refresh（169-174） | RefreshContext | 上下文变化 → RestoreAll + 重置计时 |
| Playing/PlayState/Blocked/Eligible/Cinema/Animation/DesiredSpeed | 同名函数 | 逐行照抄 |
| Unlock（175-178） | Unlock | 字段覆盖（差异 1） |
| ApplySpeed（179-184） | ApplySpeed | 写 m_StoredPlaySpeed + SetPlaySpeed |
| ForceSkip（185-189） | ForceSkip | closeSkip→Unlock→SkipStory |
| NextDialog（190-193） | NextDialog | DoPlayNextDialog |
| Pick（194-203） | Pick | get_opt→textList→选项判定→OnInteractClick |
| Auto（204-212） | Auto | IsAutoPlay/SetAutoPlay + 1.5s 推进 |
| Bulk（218-226） | Bulk | 110ms 节拍；90s/100 段/空转 2.2s/卡住 10s 停 |
| Unstuck（273-298） | Unstuck | 见下 |
| RestoreSkip/RestoreSpeed/RestoreAuto/RestoreAll | 同名 | SavedField 存原值 |
| Set（460-474） | SetStory | 含 disabling 放行 + 尾部还原 |
| Action（475-484） | ActionStory | skip / skipAll / stopSkipAll / unstuck |
| Tick（485-494） | StoryTick | 多了 focus 门控（PC 在 application 层做） |
| Available/Reason | Available/ReasonOf | 按 PC 的 Mark() 分组 |
| Tutorial（213-217） | 无（恒 0） | 差异 3 |

Unstuck 覆盖：section 速度/暂停、page 三种 writer 判 pause、closeSkip、页面/管理器遮罩关闭、
endMask/dispose/realEnd、BlackMask ForceCloseAll("KiboUnstuck")、非播放时 closePage、
5 个禁用输入原因 clearInput、forceDisable(false)、activateInput、timeScale<0.05 时恢复 1。
重复点击（6s 内）会多打一次 realEnd（PC 同）。

## 4. 与 PC 的差异（重要）

1. **没有 inline hook**（ACE 检测会杀进程，见 docs/HANDOFF.md）。PC 4 个 hook
   （CanSkipStory / PageStory.get_canSkip / OnSkipChanged / GetCurrentStoryPlaySpeed）
   换成"字段覆盖 + 每帧复写"：Unlock 写 section.isSkip / fragment.config_IsCanSkip /
   noSkipDuration=0 / page.m_canSkip + SetSkipState + RefreshSkipButtonColor；
   ApplySpeed 写 manager.m_StoredPlaySpeed + section.SetPlaySpeed。
   **风险**：SkipStory 内部走 SkipToStop（反汇编 0x103B5520 会读 fragment.config_IsSkipBreak
   并遍历片段列表），若游戏在别处缓存了旧判定，跳过/加速可能不生效或只对部分片段生效。
   上机若发现"开了跳过但没跳过"，先看 kibo.log 是否有执行日志，再考虑在游戏线程补
   CanSkipStory 的调用结果（不做 hook 的替代方案）。
2. **FragmentKind 按类名判断**（object_get_virtual_method 不可用）：BranchFragment=kBranch、
   DialogFragment=kDialog、ShowFragment=kShow；kVideo/kALevel 在本版本没有具体子类。
   依赖 `world::IsClassNamed`（il2cpp api FindClass / class_get_name），api 不可用时
   退化为 kNone（只影响 Animation 判定与速度 4x 上限，不影响解锁跳过）。
3. **Tutorial() 恒 0**：PC 走 Lua `__kibo_story.stepTutorial()`；本模块不接 Lua，
   连续跳过时不会检测教学弹窗（时间上限 90s / 100 段仍生效）。
4. **无 gchandle 保活**：保存裸指针 + `UnityEngine.Object.op_Implicit` 判活（IL2CPP GC 不移动）。
5. **时间预设**：PC 按钮只写两个 Lua 控件（utility.timeMinutes / utility.lockTime），
   真正写游戏时间是 Lua applyEnv 的 1.5s 周期任务（SetTimeOfDayTickFactor(0) +
   SetVirTimeWithMinute）。本模块：Lua 控件已注册就用 `lua::SetControl` 原样转发（= PC），
   同时直接调 `GameTime.SetVirTimeWithMinute` 让效果立即出现；Lua 不可用时只做一次性拨时间，
   **不写 tickFactor 0**（utility.lockTime 不归本模块，写了就没有安全的解除入口）。
   另提供 `HoldGameTimeMinutes/ReleaseGameTimeHold` 给以后接 utility.lockTime 的模块复用。

## 5. 集成（Lead 侧，需改 2 个文件）

1. `native/src/features/dispatch.cpp`
   - include：`#include "features/story/story_features.hpp"`
   - InitAll()/Refresh()：加 `kibo::story::RegisterFeatures();`
   - ApplySet：world 之后、movement 之前加一个分支
     `else if (kibo::story::SetValue(control_id, value, &err)) { ok = true; owner = "story"; }`
   - ApplyAction：world::Execute 之后加
     `else if (kibo::story::Action(control_id, &err)) return true;`
   - ApplySetText：加 `else if (kibo::story::SetText(control_id, text, &err)) return true;`
   - RebuildAvailableJsonLocked 的 kIds 表：补 story 的 15 个 id（或遍历
     `kibo::story::ControlIds()`），否则菜单永远显示"未接入"。
2. `native/src/features/driver_present.cpp` RunFrameTicks()：
   `kibo::story::TickGameThread();`（**必须**，自动播放/连续跳过/速度复写/时间锁全靠它；
   150ms 后台线程的 `story::Tick()` 只做惰性日志）。

## 6. 上机验证与日志

- 打开任意剧情，菜单开「解锁跳过」→ kibo.log 出现
  `[Kibo] story: 解锁跳过 开启`；游戏内出现跳过按钮/可跳过。
- 「立即跳过」→ `[Kibo] story: 已跳过当前剧情片段`；失败时菜单/日志给
  `当前剧情无法安全跳过或推进（不在可跳过状态）`。
- 「连续跳过全部」→ `[Kibo] story: 连续跳过开始`，结束/卡住/到时各有一条汇总日志。
- 「剧情卡死脱困」→ `[Kibo] story: 剧情脱困已执行（repeat=0 状态=13 播放=1）`。
- 「自动选对话」→ 分支时 `[Kibo] story: 自动选择剧情分支 N`。
- 时间预设 → `[Kibo] util: 设置游戏内时间 06:00（lua=1/0）`，游戏内天色变化。
- 控件"未接入"时看 Reason：`缺少名字: ...` / `缺少字段: ...` / `RVA 名字表未就绪`。

## 7. 风险清单

- 无 hook 的跳过/加速可能不生效（差异 1，最需要上机确认）。
- 每帧 Tick 走 il2cpp 调用（StoryMgr/GetPageStory/IsPlaying/CurrentState + 若干字段读），
  与 battle/world 的每帧 tick 同量级；Present 线程已承担同类调用。
- 上下文对象裸指针：每帧 Refresh 重建并判活；游戏销毁 section 时 RestoreSkip 会跳过写。
- `app.storyFocus` 目前只门控本模块；其它模块的 gate=focus 语义需要 Lead 在 dispatch 层
  用 `kibo::story::StoryFocus()` 统一处理（PC application.cpp:583）。
- 时间预设与 Lua utilities 模块共用 GameTime 状态：都写 utility.timeMinutes/lockTime 时
  以最后一次为准（与 PC 一致）。
