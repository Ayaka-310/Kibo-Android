# Lua 功能接线（lua_catalog.json + Kibo lua 模块）

把菜单里原本"未接入"的 Lua 类控件真正接上：加载 Kibo 的 `src/lua/*.lua` 模块，
解析 `src/features/lua_catalog.json`，菜单值/动作走 Lua 桥在游戏 Lua 线程执行。

## 1. 数据来源与打包

- 源：`/storage/emulated/0/Kibo-main/src/lua/*.lua`（10 个）+ `src/features/lua_catalog.json`
- 仓库内：`assets/lua/`（原样拷贝）；`tools/build_apk.sh` 把它们打进 **APK assets/lua/**。
- **游戏进程运行时用编译期内嵌副本**：游戏进程没有模块 APK 的 AssetManager，读不到
  assets；所以 `native/src/lua/gen_kibo_assets.py` 把 10 个 .lua + catalog 生成成
  `native/src/lua/kibo_lua_assets.cpp` 编进 `libkibo.so`。改过 assets/lua 后必须重跑：

  ```bash
  python3 native/src/lua/gen_kibo_assets.py
  ```

## 2. catalog 结构与解析（不是简单的 id->chunk）

`lua_catalog.json` schemaVersion=1，三大块：

| 块 | 数量 | 用途 |
| --- | --- | --- |
| `modules` | 10 | Lua 模块 {name, initialize, apply, stop, dependencies, gate}；启动时按顺序执行 |
| `features` | 58 | 菜单控件 {id, kind, backend, key, default, module, command?, executeSource?} |
| `schedules` | 9 | 周期任务 {id, module, tick, enabled/enabledAny, intervalMs, intervalKey} |

其中 **lua backend 的控件 50 个**（pickup.* 的 8 个是原生 pickup 后端，不归 Lua 管）：

| 模块 | 控件数 | 例子 |
| --- | --- | --- |
| aura | 6 | aura.enabled / aura.radius / aura.maxTargets / aura.killFlash ... |
| fishing | 1 | fishing.enabled |
| exploration | 10 | exploration.start（action）/ exploration.waypoints / stepDelay ... |
| story | 5 | story.autoTutorial / autoGuide / closeTutorial / skipGuide / dismissOverlays |
| tasks | 5 | tasks.begin / stop / rescue / findPosition / teleport |
| utilities | 21 | utility.lockTime / noCamera / hideDamage / page.* / radar.* ... |
| rewards | 1 | rewards.claim（action，executeSource，不在启动初始化） |
| home_inventory | 1 | home.plantInventory（action，executeSource，不在启动初始化） |

占位符：catalog 的命令/apply/tick 里有 `${key}`，运行时用值表替换成 Lua 字面量
（bool/number/string）。值表初值来自每个非 action 控件的 `default`；菜单改值时更新。

## 3. 加载与执行顺序（对齐 Kibo application.cpp）

1. `kibo::lua` 桥 hook 住 `lua_pcallk` 且 armed 之后，桥在每次 pcallk 命中时调
   `catalog::OnLuaThreadTick()`，**每次命中最多执行一件事**（避免卡游戏线程）。
2. 启动计划（`initializationPolicy`：只有 `initialize=true` 的模块进初始化）：
   - 按 catalog 顺序加载模块源码：aura → fishing → exploration → pickup → story →
     tasks → utilities（7 个 initialize=true；rewards/home_inventory/cleanup 不在启动初始化）；
   - 模块源码只定义 `__kibo_*` API，不获取资源；加载失败（Lua 报错）记为不可用并继续；
   - 全部加载后，对每个可用模块跑一次 `apply`（占位符展开，按当前值表）。
3. 之后：
   - **菜单值**（toggle/number/integer，走 `features::ApplySet` 最后兜底 →
     `lua::SetControl`）：只改值表 + 标记模块"脏"，下一次 Lua 线程命中时重跑该模块 `apply`；
   - **菜单动作**（action，走 `features::ApplyAction` 最后兜底 → `lua::RunControl`）：
     把 `command`（或 `executeSource` 时的模块源码）排进注入队列，下一次 pcallk 命中执行；
   - **schedules**：有 `enabled/enabledAny` 条件的按 `intervalMs` 定时跑 `tick`（aura.pass、
     fishing.tick、story.tutorial、utility.environment）。`sleepWhenIdle`/`wakeSchedules`
     驱动的调度（exploration.tick、tasks.poll、story.pollGuide、utility.radar）M1 不主动驱动，
     只能靠按钮动作触发（见限制）。
4. 动作执行结果（返回值/错误串）写 logcat；失败只告警一次/限流，不阻塞菜单。

## 4. 菜单可用性（"已接入"）

`features::AvailableJson()` 在原有原生控件之后追加 `lua::RegisteredControlsJson()`；
规则同 Kibo RefreshAvailability：

- 模块 `initialize=true` 的控件：模块加载成功才可用（模块失败时该组显示未接入）；
- action_only 模块（rewards/home_inventory）：Lua 桥 ready 即可用；
- 桥/catalog 未就绪时返回空数组，菜单显示"未接入"，就绪后下一次 avail 请求自动变"已接入"。

## 5. API（`native/include/kibo/lua.hpp`）

```cpp
kibo::lua::CatalogReady();                 // 模块加载 + 注册完成
kibo::lua::SetControl(id, value);          // toggle/number/integer（异步 apply）
kibo::lua::SetControlText(id, text);       // 预留（catalog 暂无 text 控件）
kibo::lua::RunControl(id);                 // action（异步执行）
kibo::lua::ControlRegistered(id);          // 该 lua 控件当前是否可用
kibo::lua::RegisteredControlsJson();       // 可用 lua 控件 id 的 JSON 数组
kibo::lua::CatalogStatus();                // 诊断 JSON：模块加载/注册数/待 apply/错误
kibo::lua::LoadKiboCatalog(nullptr);       // 显式加载（默认用内嵌 catalog）
```

## 6. 自检 / 排查

**离线（无需进游戏）**：`./native/src/lua/verify.sh` —— 用游戏同款 libxlua 起一个
lua_State，泵 pcallk 让 catalog 完成初始化，断言：`CatalogReady()`、`__kibo_util ~= nil`、
已注册控件数 50、`SetControl("aura.enabled",1)` 生效、`SetControl("battle.god",1)` 返回 false、
栈还原。实测 7 项全过。

**进游戏看 logcat（tag=Kibo）**：

```text
lua: lua_catalog 解析完成 modules=10 features=58 schedules=9 boot=11
lua: catalog ready modules=7/10 features=50 schedules=9
lua: module ... 加载失败: ...          （某模块失败时）
lua: schedule fishing.tick 失败(N): ... （周期任务失败时，连续 5 次暂停）
lua: action exploration.start 未注册    （id 不在 catalog 时只警告一次）
```

再用 IPC 验证：

```json
{"cmd":"lua","code":"return tostring(__kibo_util ~= nil)"}   -> {"ok":true,"result":"true"}
{"cmd":"avail"}                                              -> ids 里出现 aura.enabled 等
```

## 7. 限制（M1）

- **gate 未实现**：catalog 的 `gate: master/focus`（app.master / app.storyFocus）在 Android
  菜单里没有对应开关，当前一律视为允许。
- **requiresBackend/requiresKey 未校验**：例如 exploration 动作要求 map 后端可用，当前不拦。
- **resultAction 未接**：如 explorationStart 的"禁止遣返"、radar 传送、task 传送等原生副作用
  未执行，Lua 命令本身照常跑。
- **sleepWhenIdle/wakeSchedules 调度不主动驱动**：依赖这些的 exploration/tasks 自动轮询需要
  后续在 tick 里接 result 语义。
- 值表只在内存里，不落盘；重启游戏回到 catalog default。
- Kibo 的 hotkey/telemetry 逻辑未移植。
