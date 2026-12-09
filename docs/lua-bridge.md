# Lua 桥（进程内执行任意 Lua）

目标：在游戏进程里执行任意 Lua 并读回结果，**不需要 Frida**。原理和用户文档
`/storage/emulated/0/Download/DSH-Go/xLua执行任意Lua-说明.md` 的 Frida 方案等价，
只是把「Frida hook lua_pcall」换成了进程内的 ShadowHook。

## 1. 原理

游戏（Unity + xLua）自带 `libxlua.so`，导出完整 Lua 5.3 C API（实测官服 5.3.5，
167 个 `lua*` 符号）。Lua 是运行时编译的：任意字符串经 `luaL_loadstring` 编译成
函数，`lua_pcallk` 执行。所以只要**拿到活着的 `lua_State*`**，就能执行任意 Lua。

拿 state 的办法：hook `lua_pcallk`（`lua_pcall` 兜底）。游戏自己每次调 Lua 都会
经过它，detour 的第一个参数就是 `lua_State*`，而且此时一定是 Lua 线程、VM 可调用。

执行链路（全部在游戏 Lua 线程上）：

```text
lua_pcallk 命中
  ├─ 计数/arm/main-state 判定
  ├─ 队列非空 -> 执行一条 chunk：
  │    top  = lua_gettop(L)
  │    rc   = luaL_loadstring(L, chunk)
  │    rc2  = lua_pcallk(L, 0, 1, 0, 0, NULL)
  │    out  = lua_tolstring(L, -1)        // 失败时是错误串
  │    lua_settop(L, top)                // 成败都还原栈
  └─ 调原 lua_pcallk（游戏自己的调用继续，不受影响）
```

为什么必须排队（异步注入）：IPC 在别的线程进来，而 Lua 状态不是线程安全的，
只能在调用 `lua_pcallk` 的线程里操作。`RunSync` 把 chunk 放进队列后等待，
下一次 `lua_pcallk` 命中时由 detour 执行并唤醒调用方。

### 为什么不会在 loading 时注入

- hook 装上后先只计数：**至少命中 6 次 `lua_pcallk` 且距离安装 ≥800ms 才 armed**；
- 未 armed / 队列为空时，detour 只做计数后放行，不碰游戏栈；
- 拿到的主 state = 命中次数最多的那个 `lua_State`（协程 state 也会命中，取最常用的）。

## 2. 文件与接口

| 文件 | 作用 |
| --- | --- |
| `native/include/kibo/lua.hpp` | 对外 API（`Ready/Start/RunSync/Inject/RunIpcJson/RunControl`） |
| `native/src/lua/lua_api.hpp/.cpp` | dlopen(`libxlua.so`, RTLD_NOLOAD) / maps 找路径，dlsym Lua C API；失败 log 一次 |
| `native/src/lua/lua_bridge.hpp/.cpp` | hook `lua_pcallk`、注入队列、执行/还原栈、错误读取、控件分发表 |
| `native/src/lua/standalone/luatest_main.cpp` | 离线自检：自己 new 一个 lua_State 触发注入 |
| `native/src/lua/verify.sh` | 离线自检一键脚本（需要游戏 libxlua.so） |

对外 API（`kibo/lua.hpp`）：

```cpp
kibo::lua::Start();                                  // 幂等，起轮询线程等 libxlua + 装 hook
kibo::lua::Ready();                                  // 已解析 + 已 hook
kibo::lua::RunSync("return 1+2");                    // -> "3"；失败返回 ""，原因 LastError()
kibo::lua::RunSync(chunk, 4000);                     // 毫秒超时（默认 4000）
kibo::lua::Inject(chunk, cb, user);                  // 异步，返回 job id；回调在 Lua 线程
kibo::lua::RunIpcJson(code);                         // {"ok":true,"result":"3"} / {"ok":false,"error":"..."}
kibo::lua::Status();                                 // 诊断串（路径/版本/命中/armed/主 state）
kibo::lua::RegisterControl("battle.god", "return ...");
kibo::lua::LoadCatalogJson(R"({"battle.god":"return ..."})");
kibo::lua::RunControl("battle.god");
```

## 3. IPC 协议

游戏进程侧 IPC（`native/src/game/ipc_server.cpp`）加一个分支：

```cpp
if (cmd == "lua") {
  return kibo::lua::RunIpcJson(v.GetStr("code"));
}
```

请求 / 响应示例：

```json
{"cmd":"lua","code":"return 1+2"}
{"ok":true,"result":"3"}

{"cmd":"lua","code":"return tostring(CS.UnityEngine.Time.time)"}
{"ok":true,"result":"123.456"}

{"cmd":"lua","code":"error('boom')"}
{"ok":false,"error":"runtime error: [string \"error('boom')\"]:1: boom"}
```

返回值的字符串化：字符串原样；数字（Lua 5.3 的 `lua_tolstring` 会转成字符串）；
`nil` -> `nil`；`true/false` -> `true/false`；表/函数/userdata -> `<table>` 之类。

## 4. 栈安全约束（必须遵守）

1. **不要在 chunk 里阻塞**：等待/循环用 `Timer.once` / 协程，让 chunk 立刻返回；
   阻塞会卡住游戏 Lua 线程，也会让 IPC 超时。
2. chunk ≤ 64KB；大脚本拆成多条，或写文件后 `io.open` 读。
3. 桥自己保证 `gettop`/`settop` 成对（成功、load 失败、运行错误都还原），
   不要在 chunk 里长期压栈/弹栈（正常 Lua 代码没问题）。
4. 只能通过桥执行，不要自己从别的线程调 `lua_*`（state 非线程安全）。
5. 同一个 chunk 内 `_G` 取决于抓到的主 state；多 env 游戏里不同 state 的
   `_G` 可能不同（用户文档坑 1）。桥固定选命中次数最多的 state。

## 5. 如何加新的 Lua 功能

1. 在 Kibo 的 `lua_catalog.json`（菜单控件 id -> Lua chunk）里写一条，例如：
   ```json
   {"battle.god": "local f=_G.__tpSetGod; if type(f)=='function' then f(true) end return 'ok'"}
   ```
2. 启动/加载菜单时把这份 JSON 喂给桥（或编译期用 `RegisterControl` 注册）：
   ```cpp
   kibo::lua::LoadCatalogJson(lua_catalog_json);
   ```
3. 菜单命令分发里调用 `kibo::lua::RunControl(id)`（`id` 与 `spec/menu.json` 的控件
   id 一致），返回是否成功；详细结果在 logcat（`lua: control <id> ok: ...`）。
4. 想先验证 chunk：IPC `{"cmd":"lua","code":"..."}` 或 `kibo::lua::RunIpcJson`。

## 6. 自检 / 实测

**离桌面/离线（不需要进游戏，需要一台能读到 libxlua.so 的机器）：**

```bash
./native/src/lua/verify.sh            # 默认用官服安装目录的 libxlua.so
# 或 KIBO_XLUA_SRC=/path/libxlua.so ./native/src/lua/verify.sh
```

脚本会：构建 `luatest_runner` -> 用自己的进程 dlopen 真实 libxlua -> new 一个
`lua_State` -> 反复调 `lua_pcallk` 触发 hook -> 验证 `return 1+2` == `3`、字符串、
`error('boom')` 错误串、栈还原。实测输出（Android 15 / Lua 5.3.5）：

```text
lua: libxlua 就绪 version=503 path=.../libxlua.so
lua: hooked lua_pcallk @0x...，等待 armed（避开 loading）
lua: armed（295 次 pcallk 命中后开始接受注入）
{"ok":true,...,"cases":[{"name":"return 1+2","ok":true,...},{"name":"stack restore","ok":true}]}
```

**进游戏验证（看 logcat tag=Kibo）：**

1. 游戏起来后应看到 `lua: libxlua 就绪 ...` → `lua: hooked lua_pcallk @...` → `lua: armed ...`；
2. 悬浮窗触发 IPC `{"cmd":"lua","code":"return 1+2"}` → 回 `{"ok":true,"result":"3"}`；
3. `{"cmd":"lua","code":"return tostring(CS.UnityEngine.Time.time)"}` → 数字串，
   说明 xLua 的 CS 绑定可用；
4. 失败时 IPC 回 `{"ok":false,"error":"..."}`（含 `not ready` / `timeout` / Lua 错误串）。

## 7. 限制与风险

- **ACE 反作弊**：hook `lua_pcallk` 是 inline patch，可能被扫描到；M1 只在用户主动
  发 lua 命令时才有流量，但 hook 在 native 启动后一段时间就装上了。目标包若被 ACE
  检测，需要先评估（和 hook 后端同一个风险面）。
- **Lua 版本**：当前按 Lua 5.3 的 ABI（`lua_pcallk` 的 `lua_KContext` = `intptr_t`、
  `luaL_loadstring`）。换 Lua 5.4 也能用（`lua_pcallk` 签名相同）；LuaJIT/5.1 不行。
- **主 state 选择是启发式**：多 LuaEnv 的游戏可能注入到非 UI 的 env（`_G` 不同），
  表现为「成功但没有效果」；后续可加指定 state/从 il2cpp 取 LuaEnv。
- **hook 失败**（libxlua 加载晚/被 strip）：只在 logcat 打一次 warning，IPC 返回
  `not ready: ...`，不影响游戏本身。
