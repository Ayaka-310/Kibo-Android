# 安卓悬浮窗菜单 UI spec（Kibo 菜单逐页对照）
> 由 `tools/menuspec/gen_uipspec.py` 从 `spec/menu.json` + Kibo 源码生成，与 `spec/menu.json` 同步更新；**M1 阶段所有控件只渲染 disabled + 「暂未实现」，不实现任何功能**。
## 怎么用
- 机读排布以 `spec/menu.json` 为准；本文件是给人看的逐页清单：功能、Kibo 源码位置、安卓实现难点。
- 控件 `id` 与 Kibo `kibo-settings.json` 的 key 一致；标「合成」的是菜单本地行为，见 `spec/README.md`。
- 难度：**低**=纯本地/单点 hook；**中**=需要 hook + 周期应用；**高**=需要每帧游戏数据、网络协议或 Lua 模块移植。
- 来源缩写：`inl`=`src/menu_draw.inl`，`cat`=`src/features/*_catalog.json`。

## 总览
| # | 页面 | tab | 卡片 | 控件 | 实现难点速记 |
| --- | --- | --- | --- | --- | --- |
| 0 | 战斗 | （main） | 3 | 17 | 战斗类功能全靠 hook 战斗方法 + 每帧/分帧应用；M1 只画界面。 |
| 1 | 自由移动 | （main） | 2 | 5 | 自由飞行要每帧写坐标与速度，需要玩家对象字段 offset；先做菜单再谈实现。 |
| 2 | 视觉 | （main） | 5 | 24 | 帧率/FOV/去虚化是低风险 hook；ESP 需要每帧实体遍历 + 世界→屏幕投影，是整页最重的部分。 |
| 3 | 皮肤 | （main） | 2 | 7 | 换装解锁、角色试用都要拦截网络发包并维护本地记录文件，协议随游戏版本变，风险最高。 |
| 4 | 角色 | （main） | 2 | 8 | 角色试用/属性覆写改本地 HeroData，服务端校验与实机效果未验证。 |
| 5 | 剧情 | （main） | 6 | 17 | 剧情跳过/自动播放走 Lua 模块 + 剧情节点 hook，属于「可能导致毁号」的高风险项。 |
| 6 | 传送 | 常规与地图（map）、大世界收集（collect） | 8 | 25 | 坐标传送/贴地/采集列表依赖本地坐标读写与收集点扫描；大地图传送还要 hook 大地图输入。 |
| 7 | 世界 | （main） | 9 | 65 | 本页最杂：Lua 模块（钓鱼/探索/拾取/解密/雷达/日常）+ 环境时间 hook + 家园生产队列。 |
| 8 | 家园 | （main） | 3 | 9 | 家园自动化是周期扫描 + 对象交互，需要进入家园场景后才能验证。 |
| 9 | 设置 | （main） | 5 | 8 | 纯本地：缩放/热键/配置 JSON，无游戏调用，M1 里唯一不依赖游戏进程的部分。 |

合计 **185** 个控件。

## 菜单外壳（不属于任何 page）
- 左侧 10 页导航（图标来自 `menu.hpp:40`）：战斗/自由移动/视觉/皮肤/角色/剧情/传送/世界/家园/设置。
- 顶栏：产品名 + 连接状态徽标（已连接/等待连接）、关闭/最小化按钮。
- 左栏底部：`app.storyFocus`（剧情专注）、`app.master`（全局总开关）两个常驻开关，spec 里放在「设置 → 全局开关（Kibo 侧栏）」。
- 底栏：连接状态、当前坐标、最近状态/错误文本。
- M1 渲染：所有控件 disabled；页面顶部状态行「菜单骨架 · 功能未启用」。

## 0. 战斗（battle）
战斗类功能全靠 hook 战斗方法 + 每帧/分帧应用；M1 只画界面。

### tab：（无页内 tab）（`main`）

**卡片 `cb_main` · 战斗**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 无敌 | toggle | `battle.god` | src/menu_draw.inl:316；`src/features/battle_catalog.json:4` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 原生隐身 | toggle | `battle.stealth` | src/menu_draw.inl:316；`src/features/battle_catalog.json:91` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 多段攻击 | toggle | `battle.multiHit` | src/menu_draw.inl:317；`src/features/battle_catalog.json:16` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 攻击段数 | int | `battle.multiHitCount` | src/menu_draw.inl:317；`src/features/battle_catalog.json:28` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 强制破防 | toggle | `battle.forceBreak` | src/menu_draw.inl:318；`src/features/battle_catalog.json:43` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 必定暴击 | toggle | `battle.alwaysCrit` | src/menu_draw.inl:318；`src/features/battle_catalog.json:79` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 强制脱战 | button | `battle.forceOutBattle` | src/menu_draw.inl:320；`src/features/battle_catalog.json:115` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 奇波对决秒胜 | button | `battle.duelWin` | src/menu_draw.inl:321；`src/features/battle_catalog.json:127` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |

**卡片 `cb_res` · 资源**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 技能无冷却 | toggle | `battle.noSkillCd` | src/menu_draw.inl:324；`src/features/battle_catalog.json:55` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 捕捉球零冷却 | toggle | `battle.catchNoCd` | src/menu_draw.inl:324；`src/features/battle_catalog.json:103` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |
| 无限能量 | toggle | `battle.infiniteSp` | src/menu_draw.inl:324；`src/features/battle_catalog.json:67` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |

**卡片 `cb_aura` · 杀戮光环**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 杀戮光环 | toggle | `aura.enabled` | src/menu_draw.inl:327；`src/features/lua_catalog.json:203` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |
| 作用范围 | slider | `aura.radius` | src/menu_draw.inl:327；`src/features/lua_catalog.json:216` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |
| 单次最大目标 | int | `aura.maxTargets` | src/menu_draw.inl:328；`src/features/lua_catalog.json:232` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |
| 触发间隔 | slider | `aura.interval` | src/menu_draw.inl:328；`src/features/lua_catalog.json:248` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |
| 击杀闪光奇波 | toggle | `aura.killFlash` | src/menu_draw.inl:330；`src/features/lua_catalog.json:264` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |
| 击杀异色 / 特殊奇波 | toggle | `aura.killColorful` | src/menu_draw.inl:332；`src/features/lua_catalog.json:277` | 高：Lua aura 模块，500ms 周期 tick + 内置伤害管线 |

## 1. 自由移动（movement）
自由飞行要每帧写坐标与速度，需要玩家对象字段 offset；先做菜单再谈实现。

### tab：（无页内 tab）（`main`）

**卡片 `mv_free` · 自由移动**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 自由移动 | toggle | `movement.freeMove` | src/menu_draw.inl:352；`src/features/movement_catalog.json:124` | 高：每帧写本地玩家位置/速度，需要字段 offset（名字库） |
| 移动速度 | slider | `movement.flightSpeed` | src/menu_draw.inl:352；`src/features/movement_catalog.json:137` | 高：自由飞行速度，每帧写移动参数 |

**卡片 `mv_speed` · 移动速度**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 移速倍率 | toggle | `movement.moveSpeed` | src/menu_draw.inl:353；`src/features/movement_catalog.json:153` | 中：移速倍率 hook，每帧/输入时应用 |
| 倍率 | slider | `movement.moveMultiplier` | src/menu_draw.inl:353；`src/features/movement_catalog.json:166` | 中：移速倍率参数 |
| 无限冲刺 | toggle | `movement.infiniteSprint` | src/menu_draw.inl:353；`src/features/movement_catalog.json:182` | 中：冲刺/耐力 hook（Dodge/Stamina） |

## 2. 视觉（visual）
帧率/FOV/去虚化是低风险 hook；ESP 需要每帧实体遍历 + 世界→屏幕投影，是整页最重的部分。

### tab：（无页内 tab）（`main`）

**卡片 `vs_fps` · 帧率**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 解锁帧率 | toggle | `movement.fpsUnlock` | src/menu_draw.inl:361；`src/features/movement_catalog.json:269` | 低：hook 帧率上限（QualitySettings / targetFrameRate） |
| 无上限 | toggle | `movement.unlimitedFps` | src/menu_draw.inl:361；`src/features/movement_catalog.json:298` | 低：同上，取消上限 |
| 帧率上限 | int | `movement.targetFps` | src/menu_draw.inl:362；`src/features/movement_catalog.json:282` | 低：同上，设置目标帧率 |

**卡片 `vs_esp` · ESP**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| ESP | toggle | `movement.esp` | src/menu_draw.inl:364；`src/features/movement_catalog.json:392` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| ESP 最大显示距离 | slider | `movement.espRange` | src/menu_draw.inl:364；`src/features/movement_catalog.json:405` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 方框 | toggle | `movement.espBox` | src/menu_draw.inl:365；`src/features/movement_catalog.json:434` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 血条 | toggle | `movement.espHp` | src/menu_draw.inl:365；`src/features/movement_catalog.json:447` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 名称 | toggle | `movement.espName` | src/menu_draw.inl:366；`src/features/movement_catalog.json:460` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 距离 | toggle | `movement.espDist` | src/menu_draw.inl:366；`src/features/movement_catalog.json:473` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 韧性条 | toggle | `movement.espToughness` | src/menu_draw.inl:367；`src/features/movement_catalog.json:486` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 宝箱 / 星瞳探索 | toggle | `movement.espChests` | src/menu_draw.inl:367；`src/features/movement_catalog.json:499` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 采集物 / 奇波蛋 | toggle | `movement.espItems` | src/menu_draw.inl:368；`src/features/movement_catalog.json:512` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 传送点（锚点 + 自定义） | toggle | `movement.espTeleport` | src/menu_draw.inl:368；`src/features/movement_catalog.json:525` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 朝向箭头 | toggle | `movement.espDirection` | src/menu_draw.inl:369；`src/features/movement_catalog.json:538` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |
| 闪光 / 异色奇波高亮提醒 | toggle | `movement.espShiny` | src/menu_draw.inl:369；`src/features/movement_catalog.json:551` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |

**卡片 `vs_esp.ext` · 更多显示设置（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 怪物 | toggle | `movement.espMonsters` | src/menu_draw.inl:370；`src/features/movement_catalog.json:421` | 高：ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011） |

**卡片 `vs_cam` · 视野**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 去虚化 | toggle | `movement.noFade` | src/menu_draw.inl:372；`src/features/movement_catalog.json:340` | 中：hook 后处理/淡入 setter（Fade3/Fade4） |
| 视野 FOV | toggle | `movement.fov` | src/menu_draw.inl:372；`src/features/movement_catalog.json:311` | 中：hook 相机 FOV setter |
| FOV 角度 | slider | `movement.fovValue` | src/menu_draw.inl:372；`src/features/movement_catalog.json:324` | 中：hook 相机 FOV setter |
| 屏蔽战斗大招抢镜头 | toggle | `utility.noCamera` | src/menu_draw.inl:373；`src/features/lua_catalog.json:731` | 中：hook 战斗大招镜头/相机切换 |

**卡片 `vs_ui` · 界面显示**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 隐藏 UI | toggle | `movement.hideUi` | src/menu_draw.inl:375；`src/features/movement_catalog.json:353` | 中：hook UI 显隐（每帧或 UI 管理器） |
| 隐藏战斗伤害跳字 | toggle | `utility.hideDamage` | src/menu_draw.inl:375；`src/features/lua_catalog.json:744` | 中：hook 伤害跳字 UI |
| 自定义 UID | toggle | `movement.customUid` | src/menu_draw.inl:376；`src/features/movement_catalog.json:366` | 中：hook UID 显示 setter（6 个方法），文本输入 + 应用按钮 |
| 自定义 UID 文本 | text | `movement.customUidText` | src/menu_draw.inl:387；`src/features/movement_catalog.json:379` | 中：hook UID 显示 setter（6 个方法），文本输入 + 应用按钮 |

## 3. 皮肤（skin）
换装解锁、角色试用都要拦截网络发包并维护本地记录文件，协议随游戏版本变，风险最高。

### tab：（无页内 tab）（`main`）

**卡片 `sk_all` · 外观解锁**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 英雄皮肤解锁 | toggle | `world.unlockHeroSkins` | src/menu_draw.inl:398；`src/features/world_catalog.json:110` | 高：拦截 SendMsg 换装包 + 本地 skins.cfg 记录（协议随版本变） |
| 主角装扮解锁 | toggle | `world.unlockWardrobe` | src/menu_draw.inl:398；`src/features/wardrobe_catalog.json:5` | 高：拦截 SendMsg 换装包 + 本地记录 |
| 奇波皮肤解锁 | toggle | `world.unlockPetSkins` | src/menu_draw.inl:399；`src/features/world_catalog.json:127` | 高：拦截 SendMsg 换装包 + 本地记录 |
| 宿舍换装解锁 | toggle | `world.unlockDormSkins` | src/menu_draw.inl:399；`src/features/world_catalog.json:144` | 高：拦截 SendMsg 换装包 + 场景切换，未实机验证 |
| 清空全部本地换装记录 | button | `world.clearLocalSkins` | src/menu_draw.inl:411；`src/features/world_catalog.json:273` | 高：清空本地换装记录文件（skins.cfg） |

**卡片 `sk_all.ext` · 更多外观设置（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 恢复主角装扮 | button | `world.restoreWardrobe` | src/menu_draw.inl:416；`src/features/wardrobe_catalog.json:20` | 高：恢复主角装扮，依赖换装拦截/协议 |
| 宿舍换装 | combo | `world.selections` | src/menu_draw.inl:418 | 高：每角色动态下拉（world_dorm::Draw），依赖宿舍协议/场景数据；M1 只画占位 |

## 4. 角色（hero）
角色试用/属性覆写改本地 HeroData，服务端校验与实机效果未验证。

### tab：（无页内 tab）（`main`）

**卡片 `hero_unlock` · 全角色解锁**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 开启全角色解锁 | toggle | `world.unlockAllHeroes` | src/menu_draw.inl:425；`src/features/world_catalog.json:193` | 高：Hook HeroData + 本地试用记录 + 协议适配 |
| 角色等级 | int | `world.heroLevel` | src/menu_draw.inl:433；`src/features/world_catalog.json:209` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |
| 角色突破 | int | `world.heroRank` | src/menu_draw.inl:433；`src/features/world_catalog.json:225` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |
| 角色星级 | int | `world.heroStar` | src/menu_draw.inl:434；`src/features/world_catalog.json:241` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |
| 角色命座 | int | `world.heroGrade` | src/menu_draw.inl:434；`src/features/world_catalog.json:257` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |
| 立即刷新角色 | button | `world.refreshHeroes` | src/menu_draw.inl:435；`src/features/world_catalog.json:284` | 高：刷新本地角色试用记录 |

**卡片 `hero_boost` · 角色属性覆写**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 满级覆写 | toggle | `world.heroMaxLevel` | src/menu_draw.inl:438；`src/features/world_catalog.json:161` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |
| 满命满破覆写 | toggle | `world.heroMaxTuning` | src/menu_draw.inl:438；`src/features/world_catalog.json:177` | 高：Hook HeroData 字段 + 本地试用记录 + 协议适配 |

## 5. 剧情（story）
剧情跳过/自动播放走 Lua 模块 + 剧情节点 hook，属于「可能导致毁号」的高风险项。

### tab：（无页内 tab）（`main`）

**卡片 `story_focus` · 剧情专注（防卡死）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 开启剧情专注模式（关闭所有干扰剧情的功能） | toggle | `app.storyFocus` | src/menu_draw.inl:443 | 低：纯本地模式开关，只影响其它功能的门控 |

**卡片 `story_skip` · 剧情跳过**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 解锁跳过 | toggle | `story.storyUnlockSkip` | src/menu_draw.inl:458；`src/features/story_catalog.json:5` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 跳过动画与教学 | toggle | `story.storySkipAnim` | src/menu_draw.inl:458；`src/features/story_catalog.json:20` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 自动跳过操作引导 | toggle | `story.autoGuide` | src/menu_draw.inl:459；`src/features/lua_catalog.json:135` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 立即跳过 | button | `story.storySkip` | src/menu_draw.inl:460；`src/features/story_catalog.json:95` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 停止连续跳过 | button | `story.storyStopSkipAll` | src/menu_draw.inl:462；`src/features/story_catalog.json:126` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 连续跳过全部 | button | `story.storySkipAll` | src/menu_draw.inl:462；`src/features/story_catalog.json:110` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |

**卡片 `story_rescue` · 卡死脱困与自救**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 跳过操作引导 | button | `story.skipGuide` | src/menu_draw.inl:467；`src/features/lua_catalog.json:582` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 剧情卡死脱困 | button | `story.storyUnstuck` | src/menu_draw.inl:469；`src/features/story_catalog.json:141` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 卡任务强制自救（刷新丢失物件并补推） | button | `tasks.rescue` | src/menu_draw.inl:471；`src/features/lua_catalog.json:634` | 高：Lua tasks 模块 + 任务数据读取/寻路 |

**卡片 `story_rescue.ext` · 更多教学操作（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 自动关闭教学 | toggle | `story.autoTutorial` | src/menu_draw.inl:474；`src/features/lua_catalog.json:543` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 关闭教学 | button | `story.closeTutorial` | src/menu_draw.inl:474；`src/features/lua_catalog.json:569` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 解除剧情遮罩 | button | `story.dismissOverlays` | src/menu_draw.inl:474；`src/features/lua_catalog.json:595` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |

**卡片 `story_speed` · 剧情速度**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 剧情速度 | toggle | `story.storySpeedOn` | src/menu_draw.inl:477；`src/features/story_catalog.json:35` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 倍率 | slider | `story.storySpeedMultiplier` | src/menu_draw.inl:477；`src/features/story_catalog.json:50` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |

**卡片 `story_dialog` · 对话**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 自动播放 | toggle | `story.storyAutoPlay` | src/menu_draw.inl:478；`src/features/story_catalog.json:65` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |
| 自动选对话 | toggle | `story.storyAutoPick` | src/menu_draw.inl:478；`src/features/story_catalog.json:80` | 中高：Lua story 模块 + 剧情节点/教学 hook（120ms`1.2s tick） |

## 6. 传送（teleport）
坐标传送/贴地/采集列表依赖本地坐标读写与收集点扫描；大地图传送还要 hook 大地图输入。

### tab：常规与地图（`map`）

**卡片 `tp_map` · 地图传送**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 启用地图传送 | toggle | `world.mapTeleportEnabled` | src/menu_draw.inl:593；`src/features/map_catalog.json:5` | 中：大地图输入 hook + 传送 |
| 传送后自动关闭大地图 | toggle | `world.mapTeleportClose` | src/menu_draw.inl:593；`src/features/map_catalog.json:19` | 中：大地图输入 hook + 传送 |
| 触发快捷键 | input | `world.mapTeleport` | src/menu_draw.inl:595；`src/features/map_catalog.json:33` | 低：本地按键绑定；触发动作才需要传送能力 |

**卡片 `tp_coord` · 坐标传送**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| X 坐标 | slider | `movement.teleportX` | src/menu_draw.inl:600；`src/features/movement_catalog.json:195` | 中：本地坐标读写 + 调用传送函数 |
| Y 坐标 | slider | `movement.teleportY` | src/menu_draw.inl:600；`src/features/movement_catalog.json:211` | 中：本地坐标读写 + 调用传送函数 |
| Z 坐标 | slider | `movement.teleportZ` | src/menu_draw.inl:600；`src/features/movement_catalog.json:227` | 中：本地坐标读写 + 调用传送函数 |
| 传送 | button | `movement.teleport` | src/menu_draw.inl:608；`src/features/movement_catalog.json:256` | 中：调用 IL2CPP 传送方法；坐标来自字段读取 |
| 读取当前位置 | button | `movement.readPosition` | src/menu_draw.inl:610；`src/features/movement_catalog.json:243` | 中：读本地玩家坐标（每帧快照） |
| 贴地 | toggle | `movement.tpSnapGround` | src/menu_draw.inl:615；`src/features/movement_catalog.json:4` | 中：传送后贴地，需要场景射线/高度查询 |

**卡片 `tp_list` · 传送点**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 保存当前坐标（合成） | button | `ui.teleportPoints.save` | src/menu_draw.inl:640 | 低：本地 tp 文件写入（需坐标快照） |
| 刷新（合成） | button | `ui.teleportPoints.refresh` | src/menu_draw.inl:642 | 低：本地 tp 文件目录刷新 |

**卡片 `tp_task` · 任务传送**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 瞬移到任务目标 | button | `tasks.teleport` | src/menu_draw.inl:648；`src/features/lua_catalog.json:660` | 高：Lua tasks 模块 + 任务数据读取/寻路 |

**卡片 `tp_task.ext` · 任务推进（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 推进当前任务目标 | button | `tasks.begin` | src/menu_draw.inl:651；`src/features/lua_catalog.json:608` | 高：Lua tasks 模块 + 任务数据读取/寻路 |
| 停止任务推进 | button | `tasks.stop` | src/menu_draw.inl:651；`src/features/lua_catalog.json:621` | 高：Lua tasks 模块 + 任务数据读取/寻路 |
| 查询任务位置 | button | `tasks.findPosition` | src/menu_draw.inl:651；`src/features/lua_catalog.json:647` | 高：Lua tasks 模块 + 任务数据读取/寻路 |

### tab：大世界收集（`collect`）

**卡片 `tp_col_ctrl` · 大世界收集传送**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 扫描全图（合成） | button | `ui.collection.scan` | src/menu_draw.inl:490 | 高：扫描当前地图收集点；需要场景对象遍历 + 每帧快照回传 |
| 传送到最近 | button | `movement.collectNext` | src/menu_draw.inl:491；`src/features/movement_catalog.json:17` | 中：需要维护收集点列表并逐个瞬移（列表来自扫描） |
| 重置已传 | button | `movement.collectReset` | src/menu_draw.inl:492；`src/features/movement_catalog.json:30` | 低：清空本地已传记录 |
| 仅显示未收集 / 可采集 | toggle | `movement.collectAvailable` | src/menu_draw.inl:495；`src/features/movement_catalog.json:69` | 中：同上，按 available/completed 过滤 |
| 收集分类 | combo | `movement.collectGroup` | src/menu_draw.inl:513；`src/features/movement_catalog.json:43` | 中：采集点分类筛选，数据来自收集点扫描列表 |
| 筛选关键词 | text | `movement.collectKeyword` | src/menu_draw.inl:524；`src/features/movement_catalog.json:82` | 中：同上，按名称/ID 过滤 |

**卡片 `tp_col_ctrl.ext` · 雷达设置（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 目标类别（1 蛋 / 2 特殊 / 3 全部） | int | `radar.category` | src/menu_draw.inl:540；`src/features/lua_catalog.json:926` | 高：Lua 雷达 150ms 轮询 + 结果列表 |
| 传送到最近结果 | toggle | `radar.autoTp` | src/menu_draw.inl:541；`src/features/lua_catalog.json:942` | 高：雷达结果自动传送（依赖传送能力） |
| 雷达扫描 | button | `radar.scan` | src/menu_draw.inl:541；`src/features/lua_catalog.json:957` | 高：Lua 雷达扫描 + 结果回传 |
| 读取雷达结果 | button | `radar.results` | src/menu_draw.inl:541；`src/features/lua_catalog.json:970` | 高：Lua 雷达结果 dump |

**卡片 `tp_col_list` · 收集点列表（按距离排序）**
- （动态列表/静态文案占位，见文末「动态列表与占位」）

## 7. 世界（world）
本页最杂：Lua 模块（钓鱼/探索/拾取/解密/雷达/日常）+ 环境时间 hook + 家园生产队列。

### tab：（无页内 tab）（`main`）

**卡片 `wd_time` · 世界**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 游戏速度 | toggle | `movement.gameSpeed` | src/menu_draw.inl:658；`src/features/movement_catalog.json:95` | 中：hook 游戏速度/Time.timeScale，每帧保持 |
| 倍率 | slider | `movement.gameMultiplier` | src/menu_draw.inl:658；`src/features/movement_catalog.json:108` | 中：游戏速度倍率 |
| 怪物不主动攻击 | toggle | `battle.monsterPassive` | src/menu_draw.inl:658；`src/features/battle_catalog.json:139` | 中：hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872） |

**卡片 `wd_quick` · 随身面板与星脉恢复**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 随身星脉满血 / 复活全队 | button | `utility.starHeal` | src/menu_draw.inl:661；`src/features/lua_catalog.json:757` | 中：Lua utilities 模块（队伍/星脉数值写入） |
| 随身商城 | button | `utility.page.shop` | src/menu_draw.inl:664；`src/features/lua_catalog.json:809` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 委托商店 | button | `utility.page.entrust_shop` | src/menu_draw.inl:664；`src/features/lua_catalog.json:822` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 随身烹饪锅 | button | `utility.page.cook` | src/menu_draw.inl:664；`src/features/lua_catalog.json:835` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 随身邮箱 | button | `utility.page.mail` | src/menu_draw.inl:664；`src/features/lua_catalog.json:848` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 随身编队 | button | `utility.page.formation` | src/menu_draw.inl:664；`src/features/lua_catalog.json:861` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 随身奇波箱 | button | `utility.page.pet_box` | src/menu_draw.inl:664；`src/features/lua_catalog.json:874` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 家园中枢 | button | `utility.page.home_center` | src/menu_draw.inl:664；`src/features/lua_catalog.json:887` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 家园科技台 | button | `utility.page.home_science` | src/menu_draw.inl:664；`src/features/lua_catalog.json:900` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |
| 快捷制作台 | button | `utility.page.quick_product` | src/menu_draw.inl:664；`src/features/lua_catalog.json:913` | 中：Lua utilities 模块，调用游戏 UI 打开指定页面 |

**卡片 `wd_env` · 大世界环境与地图**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 锁定大世界时间 | toggle | `utility.lockTime` | src/menu_draw.inl:669；`src/features/lua_catalog.json:702` | 中：hook 环境时间 setter，1.5s 周期应用 |
| 清晨 06:00（合成） | button | `utility.timeMinutes.preset.360` | src/menu_draw.inl:676 | 中：时间快捷按钮（写 utility.timeMinutes） |
| 正午 12:00（合成） | button | `utility.timeMinutes.preset.720` | src/menu_draw.inl:676 | 中：时间快捷按钮（写 utility.timeMinutes） |
| 黄昏 18:00（合成） | button | `utility.timeMinutes.preset.1080` | src/menu_draw.inl:676 | 中：时间快捷按钮（写 utility.timeMinutes） |
| 午夜 00:00（合成） | button | `utility.timeMinutes.preset.0` | src/menu_draw.inl:676 | 中：时间快捷按钮（写 utility.timeMinutes） |
| 时间点 | slider | `utility.timeMinutes` | src/menu_draw.inl:688；`src/features/lua_catalog.json:715` | 中：hook 环境时间 setter，1.5s 周期应用 |
| 点亮全图迷雾 | button | `utility.unlockFog` | src/menu_draw.inl:693；`src/features/lua_catalog.json:770` | 中：Lua utilities 模块 + 迷雾/地图对象 |
| 切换天气 | button | `utility.cycleWeather` | src/menu_draw.inl:694；`src/features/lua_catalog.json:783` | 中：Lua utilities 模块 + 场景天气 API |
| 采集物轮廓 | button | `utility.toggleGizmos` | src/menu_draw.inl:695；`src/features/lua_catalog.json:796` | 中：Lua utilities 模块 + 采集物轮廓渲染开关 |

**卡片 `wd_fish` · 自动钓鱼**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 自动钓鱼（免等待 / 免 QTE 自动连钓） | toggle | `fishing.enabled` | src/menu_draw.inl:697；`src/features/lua_catalog.json:190` | 中：Lua fishing 模块，900ms tick，免 QTE 连钓 |

**卡片 `wd_explore` · 地图探索与一键日常**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 一键日常与全奖励 | button | `rewards.claim` | src/menu_draw.inl:715；`src/features/lua_catalog.json:676` | 高：Lua rewards 模块 + 日常/奖励 UI 自动化 |
| 解锁全部星脉节点 | button | `exploration.waypointsOnly` | src/menu_draw.inl:716；`src/features/lua_catalog.json:513` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 停止自动探索 | button | `exploration.stop` | src/menu_draw.inl:718；`src/features/lua_catalog.json:529` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 当前地图探索全自动毕业 | button | `exploration.start` | src/menu_draw.inl:718；`src/features/lua_catalog.json:497` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 每站间隔（防风控） | slider | `exploration.stepDelay` | src/menu_draw.inl:744；`src/features/lua_catalog.json:481` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 星脉节点 | toggle | `exploration.waypoints` | src/menu_draw.inl:745；`src/features/lua_catalog.json:403` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 星瞳 | toggle | `exploration.oculus` | src/menu_draw.inl:745；`src/features/lua_catalog.json:416` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 免费宝箱 | toggle | `exploration.chests` | src/menu_draw.inl:745；`src/features/lua_catalog.json:429` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 玩法解密 | toggle | `exploration.puzzles` | src/menu_draw.inl:745；`src/features/lua_catalog.json:442` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 沿途书籍语音 | toggle | `exploration.books` | src/menu_draw.inl:745；`src/features/lua_catalog.json:455` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |
| 完结自动领奖 | toggle | `exploration.autoClaim` | src/menu_draw.inl:745；`src/features/lua_catalog.json:468` | 高：Lua exploration 模块：扫描+传送+玩法，90ms tick |

**卡片 `wd_pick` · 自动拾取**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 自动拾取 | toggle | `pickup.enabled` | src/menu_draw.inl:752；`src/features/lua_catalog.json:290` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 拾取范围 | slider | `pickup.range` | src/menu_draw.inl:752；`src/features/lua_catalog.json:355` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 拾取间隔 | slider | `pickup.interval` | src/menu_draw.inl:752；`src/features/lua_catalog.json:371` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 自动开宝箱 | toggle | `pickup.chests` | src/menu_draw.inl:755；`src/features/lua_catalog.json:329` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 自动吸星瞳 | toggle | `pickup.oculus` | src/menu_draw.inl:755；`src/features/lua_catalog.json:342` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 矿石 / 破坏物 | toggle | `pickup.breakable` | src/menu_draw.inl:755；`src/features/lua_catalog.json:316` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 书籍 / 探索语音 | toggle | `pickup.books` | src/menu_draw.inl:755；`src/features/world_pickup_catalog.json:5` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 材料 / 料理 | toggle | `pickup.material` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:35` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 奇波 | toggle | `pickup.pet` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:50` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 货币 | toggle | `pickup.currency` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:65` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 家园建筑 | toggle | `pickup.building` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:80` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 奇波蛋 | toggle | `pickup.egg` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:95` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 装备 | toggle | `pickup.equipment` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:110` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 任务道具 | toggle | `pickup.quest` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:125` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 采集道具 | toggle | `pickup.tool` | src/menu_draw.inl:762；`src/features/world_pickup_catalog.json:140` | 中：Lua pickup 模块，周期扫描附近可拾取物 |

**卡片 `wd_pick.ext` · 更多拾取设置（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 地图采集物 | toggle | `pickup.items` | src/menu_draw.inl:767；`src/features/lua_catalog.json:303` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 每轮交互数 | int | `pickup.maxSends` | src/menu_draw.inl:767；`src/features/lua_catalog.json:387` | 中：Lua pickup 模块，周期扫描附近可拾取物 |

**卡片 `wd_puzzle` · 大世界自动解密**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 一键解密附近 | button | `world.puzzleSolve` | src/menu_draw.inl:769；`src/features/puzzle_catalog.json:58` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 刷新附近 | button | `world.puzzleList` | src/menu_draw.inl:770；`src/features/puzzle_catalog.json:70` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 重置跳过 | button | `world.puzzleClearAttempts` | src/menu_draw.inl:770；`src/features/puzzle_catalog.json:146` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 靠近自动解密 | toggle | `world.autoPuzzle` | src/menu_draw.inl:771；`src/features/puzzle_catalog.json:4` | 中高：靠近自动解密，需要每帧距离检测 |
| 自动领取满星 / 分档奖励 | toggle | `world.puzzleClaimRewards` | src/menu_draw.inl:771；`src/features/puzzle_catalog.json:46` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 检测范围 | slider | `world.puzzleRange` | src/menu_draw.inl:772；`src/features/puzzle_catalog.json:16` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 结算延时（防风控） | slider | `world.puzzleDelay` | src/menu_draw.inl:772；`src/features/puzzle_catalog.json:31` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |

**卡片 `wd_puzzle.ext` · 更多解密操作（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 取消待结算解密 | button | `world.puzzleCancel` | src/menu_draw.inl:805；`src/features/puzzle_catalog.json:81` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 玩法 ID | int | `world.puzzleId` | src/menu_draw.inl:805；`src/features/puzzle_catalog.json:92` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 结算指定玩法 ID | button | `world.puzzleSolveId` | src/menu_draw.inl:806；`src/features/puzzle_catalog.json:107` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 地图对象 ID | int | `world.puzzleWorldmapId` | src/menu_draw.inl:806；`src/features/puzzle_catalog.json:119` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 结算指定地图对象或附近玩法 | button | `world.puzzleSolveWorldmap` | src/menu_draw.inl:807；`src/features/puzzle_catalog.json:134` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 领取附近奖励 | button | `world.puzzleClaimNearby` | src/menu_draw.inl:807；`src/features/puzzle_catalog.json:157` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |
| 激活附近机关 | button | `world.puzzleActivateNearby` | src/menu_draw.inl:808；`src/features/puzzle_catalog.json:168` | 中高：解谜对象 hook + 周期扫描，6 类玩法分别处理 |

## 8. 家园（home）
家园自动化是周期扫描 + 对象交互，需要进入家园场景后才能验证。

### tab：（无页内 tab）（`main`）

**卡片 `hm_auto` · 家园自动化**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 家园自动浇水 | toggle | `world.homeAutoWater` | src/menu_draw.inl:815；`src/features/world_catalog.json:5` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 家园自动收获 | toggle | `world.homeAutoHarvest` | src/menu_draw.inl:815；`src/features/world_catalog.json:20` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 家园自动播种 | toggle | `world.homeAutoReplant` | src/menu_draw.inl:816；`src/features/world_catalog.json:35` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 牧场自动拾取 | toggle | `world.homeAutoRanch` | src/menu_draw.inl:816；`src/features/world_catalog.json:50` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 建筑自动收取 | toggle | `world.homeAutoCollect` | src/menu_draw.inl:817；`src/features/world_catalog.json:65` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 家园物件拾取 | toggle | `pickup.home` | src/menu_draw.inl:817；`src/features/world_pickup_catalog.json:20` | 中：Lua pickup 模块，周期扫描附近可拾取物 |
| 一键收取全部产出 | button | `world.homeCollectNow` | src/menu_draw.inl:818；`src/features/world_catalog.json:95` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |
| 一键播种 / 浇水 / 收获 | button | `world.homeFarmNow` | src/menu_draw.inl:818；`src/features/world_catalog.json:80` | 中：家园对象 hook + 周期操作（浇水/收获/生产队列） |

**卡片 `hm_auto.ext` · 更多播种操作（扩展）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 用库存最多的种子播种 | button | `home.plantInventory` | src/menu_draw.inl:819；`src/features/lua_catalog.json:689` | 高：Lua home_inventory 模块（库存读取 + 播种） |

**卡片 `hm_timers` · 农田与建筑生产倒计时**
- （动态列表/静态文案占位，见文末「动态列表与占位」）

## 9. 设置（settings）
纯本地：缩放/热键/配置 JSON，无游戏调用，M1 里唯一不依赖游戏进程的部分。

### tab：（无页内 tab）（`main`）

**卡片 `sidebar_globals` · 全局开关（Kibo 侧栏）**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 剧情专注 | toggle | `app.storyFocus` | src/menu_draw.inl:246 | 低：纯本地模式开关，只影响其它功能的门控 |
| 全局总开关 | toggle | `app.master` | src/menu_draw.inl:248 | 低：纯本地总开关，无游戏调用 |

**卡片 `st_ui` · 界面**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 界面缩放 | slider | `app.uiScale` | src/menu_draw.inl:855 | 低：纯本地 ImGui/悬浮窗缩放 |

**卡片 `st_key` · 热键**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 呼出菜单（合成） | input | `hotkey.app.menu` | src/menu_draw.inl:856 | 低：本地按键绑定（M1 禁用） |
| 全局总开关（合成） | input | `hotkey.app.master` | src/menu_draw.inl:856 | 低：本地按键绑定（M1 禁用） |
| 剧情专注（防卡死）（合成） | input | `hotkey.app.storyFocus` | src/menu_draw.inl:856 | 低：本地按键绑定（M1 禁用） |

**卡片 `st_cfg` · 配置**

| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |
| --- | --- | --- | --- | --- |
| 保存配置（合成） | button | `ui.config.save` | src/menu_draw.inl:858 | 低：本地 kibo-settings.json（SharedPreferences） |
| 加载配置（合成） | button | `ui.config.load` | src/menu_draw.inl:859 | 低：本地配置读取 + 控件值回填 |

**卡片 `st_about` · 关于**
- （动态列表/静态文案占位，见文末「动态列表与占位」）

## 动态列表与占位（spec 里保留空 section 或 combo 占位）
| 卡片 | 内容 | 数据来源 | M1 处理 |
| --- | --- | --- | --- |
| `tp_col_list` 收集点列表 | 按距离排序的收集点 + 行内「传送」 | 收集点扫描（game_snapshot） | 只画卡片标题 |
| `tp_list` 传送点 | tp 文件里的自定义点 + 行内「传送/×」；底部保存/刷新按钮已列入 spec | 本地 tp 目录 | 画两个按钮 |
| `hm_timers` 农田与建筑 | 农田状态徽标 + 生产队列倒计时 | 家园快照 | 只画卡片标题 |
| `wd_puzzle` 解密列表 | 附近玩法 + 「过去/解密/领奖」 | 解密扫描 | 只画卡片标题 |
| `sk_all.ext` 宿舍换装 | 每角色一个装扮下拉（`world_dorm::Draw`） | 宿舍协议/场景数据 | 画一个 disabled combo |
| `st_about` 关于 | 作者/声明/版本/GitHub 纯文案 | `product.hpp` | 空卡片 |
| 各卡片状态徽标 | `wd_fps` 实时 FPS、`cb_aura` 击杀数、story/fishing/exploration 状态、skins 数量 | game_snapshot | M1 可不画或静态占位 |

## 手机上怎么验证（桌面装不了 APK，必须用户在手机上做）
1. 安装 infra 产出的 APK，按 README 开启 LSPosed 模块并勾选游戏包名，重启游戏/模块进程。
2. 悬浮窗出现后，依次点左侧 10 个页面，确认顺序为 战斗/自由移动/视觉/皮肤/角色/剧情/传送/世界/家园/设置。
3. 传送页确认有「常规与地图 / 大世界收集」两个 tab，且都能切换出内容。
4. 逐页展开卡片，对照本文件表格核对控件文案与数量；所有控件应为灰色禁用，悬停/副标题显示「暂未实现」。
5. 设置页应能看到：界面缩放、3 个热键行、保存/加载配置、关于卡片（空）；左栏底部应有剧情专注/全局总开关。
6. 验证交互：拖动悬浮窗、折叠、缩放 0.8`1.6，杀进程重开后应记住上次页面/位置/缩放。
7. 发现缺项时把「页面名 + 卡片名 + 控件文案」发给开发，按 sourceRef 回查 Kibo 源码。

> 说明：本文件只做静态抽取与实现难度标注，不含任何 C++/Java 实现代码。