# Kibo-Android 交接与结论（2026-12-08 收尾）

用户决定暂停。这份文档记录：做成了什么、卡在哪、以及以后要继续时的最短路径。

## 现在的状态

- **能装、能跑、能连**：LSPosed 模块加载 → 游戏进程内加载 `libkibo.so` → 抽象 socket `kibo.<包名>` → 悬浮窗每 2s 取状态。
- **菜单**：10 页 185 控件全部还原（Kibo 排布）、中英文/数字字体、拖动/缩放、已接入/未接入标注、默认不勾选。
- **数据层**：三服（官服/B服/国际服）+ PC 的 RVA 表（108789 类 / 1,085,966 方法 / 289,941 字段，越界 0、与 script.json 对拍不一致 0）；`tools/rvadb/gen.py` + `update.sh` 可一条命令重生成。
- **功能层**：movement/visual 14 项、battle 11 项、world/teleport/pickup/puzzle 41 项、Lua 类 50 项（catalog 已解析、模块已打包、离线真库自检通过），合计 94 项注册。
- **日志**：native+Java 双写 `/data/user/0/<包名>/code_cache/kibo/{kibo.log,boot.log}`（该进程 logcat 拿不到，这是主观测手段）。

## 卡住的核心问题（未解决）

1. **ACE 代码段检测**：实测只要对 `libil2cpp.so` 做 inline hook（哪怕只有一个 `Time.get_deltaTime`），游戏约 1 分钟内被 **SIGKILL**（无 tombstone，不是 SIGSEGV）。
   - 对比：lite 版（只加载、不 hook）稳定运行；功能版一装 hook 就死。
   - 结论：当前架构下 `inline hook` 不可用；需要"不 patch 代码"的方案，或先研究 ACE 的 ScanOpcode 绕过。
2. **启动即 hook 会把"连接"也带崩**：早几版在启动时装 hook → 进程被杀 → 看起来"连不上"。
3. **LSPosed 模块状态**：频繁覆盖安装后出现过 `enabled=0`（被关掉）与 lspd 不重新注入，需要用 LSPosed 管理器开回或重启手机。
4. **il2cpp API 内存 ELF 解析未通**：运行时确实导出 243 个 `il2cpp_*`（外部工具验证），但模块内解析在"真实 base 那份"上仍报"没解析出目标符号"（STRTAB 换算/候选选择曾修两轮，未根治）。影响：自定义 UID、泛型调用、托管字符串创建。

## 已改成的"无 hook"方向（可继续）

- `kibo::features::movement::Start()` 里 `kUseInlineHookDriver=false`：不装 `get_deltaTime` hook，菜单命令在调用线程直接应用。
- `battle_invincible.cpp` 里 `kAllowInlineHooks=false`：多段攻击等 hook 依赖功能标"不可用"，不 patch 代码。
- 启动不启动 Lua 桥（懒启动）。
- 这样游戏不会被 ACE 杀，但依赖每帧覆盖/hook 的功能（帧率、FOV、去虚化、多段攻击、Lua 类）暂不生效。
- **下一步最值得做的**：把剩下功能改造成"无 hook 实现"——一次调用 + 定时重新应用（后台线程 attach 后只做纯字段写/方法调用，不碰 Unity 渲染 API），优先 游戏速度/移速/传送/读坐标/拾取。

## 目录与命令

- 工作区：`/root/workspace/kibo-android`
- 构建：`./tools/build_apk.sh`（`--lite` 纯加载 / `--hookprobe` 单 hook 探测）
- 产物：`/sdcard/Download/DSH-Go/Kibo-M1/`（kibo-m1.apk 完整版、kibo-lite.apk 纯加载版）
- 文档：`docs/ARCHITECTURE.md`、`docs/status`、`docs/rva-db.md`、`docs/il2cpp-api.md`、`docs/lua-bridge.md`、`docs/features/*.md`、`spec/menu.json`

## 恢复手机正常（重要）

在 **LSPosed → 模块 → Kibo** 里把开关**关掉**（或卸载 Kibo APK），游戏就完全恢复到未改造状态；悬浮窗 App 不注入时不会影响游戏。
