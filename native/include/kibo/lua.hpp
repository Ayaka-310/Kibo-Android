// 进程内 Lua 桥（Unity-xLua 的 libxlua.so + hook lua_pcallk）。
//
// 原理：libxlua.so 导出完整 Lua 5.3 C API。我们 dlsym 拿到 luaL_loadstring /
// lua_pcallk / lua_gettop / lua_tolstring / lua_settop 等，然后 hook lua_pcallk：
// 每当游戏自己调用 Lua（pcallk 命中），就顺手在同一个 lua_State、同一个线程上
// 执行我们排队的一小段 chunk（gettop -> loadstring -> pcallk -> tolstring -> settop），
// 从而拿到活的 lua_State 执行任意 Lua，不需要 Frida。
//
// 使用（IPC 侧）：
//   {"cmd":"lua","code":"return 1+2"} -> kibo::lua::RunIpcJson(code)
//     -> {"ok":true,"result":"3"} / {"ok":false,"error":"..."}
//
// 约束：chunk 里不要阻塞（等待/循环用 Timer/协程），单条不要超过 64KB；
// 执行线程就是游戏 Lua 线程；栈由桥负责还原（gettop/settop）。
#pragma once

#include <string>

namespace kibo {
namespace lua {

// 启动/停止（幂等，非阻塞）。Start 只起一个轮询线程：等 libxlua.so 加载 ->
// 解析 Lua C API -> hook lua_pcallk。通常无需显式调用（Ready/RunSync 会自动 Start）。
void Start();
void Stop();

// API 已解析 + lua_pcallk 已 hook。
bool Ready();

// 直接通道：游戏内部不调用导出符号时，改写 LuaManager.DoString（游戏帧线程调用 TickDirect）
bool DirectMode();
void TickDirect();   // 游戏帧线程：执行排队的 Lua（最多 4 条/帧）
// Lua 主线程（LuaManager.Tick）每帧回调：在这个上下文里调 LuaManager.DoString 才安全。
using LuaTickFn = void (*)(void*);
void SetLuaTickCallback(LuaTickFn fn, void* user);
void CatalogTick();  // 游戏帧线程：驱动 lua_catalog（加载/apply/schedule）

// 诊断串：路径 / Lua 版本 / hook 目标 / 命中数 / armed / 主 state。
std::string Status();

// 同步执行一段 Lua：排到游戏 Lua 线程，在下一次 lua_pcallk 命中时执行，最多等
// timeout_ms。成功返回 Lua 返回值转成的字符串；失败返回空串，原因见 LastError()。
std::string RunSync(const char* chunk, int timeout_ms = 4000);
std::string RunSync(const std::string& chunk, int timeout_ms = 4000);

// 最近一次失败原因（load error / runtime error / timeout / not ready）。
const char* LastError();

// 异步注入：返回 job id（>0）。完成时在 Lua 线程回调（回调里不要阻塞、不要再 RunSync）。
using InjectCallback = void (*)(int id, bool ok, const char* result, void* user);
int Inject(const char* chunk, InjectCallback cb, void* user);

// IPC {"cmd":"lua","code":"..."}：返回单行 JSON。
//   成功 {"ok":true,"result":"3"}；失败 {"ok":false,"error":"..."}
std::string RunIpcJson(const std::string& code);

// ---------------------------------------------------------------- 菜单控件对接
// ControlId -> Lua chunk 分发表（后续由 lua_catalog.json 对接；Lead 负责填表）。
// RegisterControl 覆盖同名项；LoadCatalogJson 接受 {"id":"chunk",...} 形式。
bool RegisterControl(const char* control_id, const char* chunk);
int LoadCatalogJson(const char* json);
// 执行一个控件：先查 Kibo lua_catalog 的 action 命令（异步排队），再查手动注册表。
// 未注册返回 false（不会动 Lua）。
bool RunControl(const char* control_id);
// 未注册返回空串。
std::string ControlChunk(const char* control_id);

// ---------------------------------------------------------------- Kibo lua_catalog 接线
// 游戏里加载完 Kibo 的 src/lua/*.lua 模块后为 true（菜单可用性从此开始报告）。
bool CatalogReady();
// 菜单值变更：catalog 里的 toggle/number/integer 控件（异步，在下一次 pcallk 命中时 apply）。
// 返回 false = 这个 id 不是 lua_catalog 控件（调用方继续兜底/告警）。
bool SetControl(const char* control_id, double value);
bool SetControlText(const char* control_id, const char* text);
// 这个 id 是否已注册且模块可用（菜单"已接入"用）。
bool ControlRegistered(const char* control_id);
// 已注册的 lua 控件 id JSON 数组（features::AvailableJson 追加用）。
std::string RegisteredControlsJson();
// 诊断 JSON：模块加载情况 / 注册数 / 待 apply 数 / 最近错误。
std::string CatalogStatus();
// 显式载入 Kibo lua_catalog.json；传 nullptr 用内嵌版本（assets/lua 编进来的）。
bool LoadKiboCatalog(const char* json_or_null);

}  // namespace lua
}  // namespace kibo