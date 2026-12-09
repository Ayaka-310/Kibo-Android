# Kibo 模块 App（M1 菜单骨架，v0.1.1）

**M1 只做菜单：所有功能控件都是禁用态（灰 +「暂未实现」），不实现任何游戏功能。**

## 产物

- build/kibo-module.apk（= out/kibo-module.apk = /sdcard/Download/DSH-Go/Kibo-M1/kibo-module.apk）
- 体积约 2.1MB（含 3.4MB 内置中文字体，arm64-v8a）
- 一键构建：tools/build_apk.sh（--clean 全量 / --skip-native 跳过 native）
- 构建链路：cmake+ninja 交叉编译 libkibo.so → javac --release 8 + dx → aapt2（manifest+assets：
  menu.json + 内置中文字体）→ zip 合并 dex/jniLibs → zipalign -p 4 → apksigner（v1+v2）→ 自检 40 项

## v0.1.1 修的两个实机问题

1. **中文变「?」**：Android 14/15 的 /system/fonts/NotoSansCJK-Regular.ttc 是 CFF2 轮廓（无 glyf），
   ImGui 自带 stb_truetype 不支持 → 之前静默回退成默认字体。现改为：
   - APK 内置 assets/font/DroidSansFallback.ttf（含 glyf 的 TTF，stb_truetype 可吃）；
   - 首次打开时 Java 把它解压到 filesDir/kibo/font.ttf，nativeInit 传真实路径；
   - native 字形范围从 MenuModel 动态收集（185 个控件 label/unit + 全部 UI 文案），
     tools/check_font_ranges.py 在构建期校验「一个不漏」；
   - 系统字体候选链保留（TTF 设备直接用系统字体，CFF2 的会被跳过）；
   - 失败时不再静默：菜单顶部 + 屏幕左上角用 ASCII 画「FONT FAIL: <原因/尝试过的路径>」，
     App 里也显示字体路径与 glyph 数。
2. **点 ✕ 后打不开**：✕ 不再销毁服务，而是折叠成悬浮小球（约 44dp、半透明、可拖动、贴边吸附、
   长按出「隐藏小球 / 退出」）；点小球重新展开菜单；Activity 的「打开/折叠/关闭」始终与真实状态一致
   （静态状态 + 监听器，onResume 拉真实状态）；Activity 退出后小球仍在（前台 Service）。
3. **屏内自适应**：窗口尺寸限制为 屏宽/屏高 减 12px 边距并夹紧位置；内容超高时页内容区可滚动。

## 自检（构建脚本自动，全 PASS 才出包）

- so：AArch64 ELF、JNI 符号（nativeInit/nativeRender/nativeTouch/nativeFontInfo）、无 libc++_shared、
  只依赖系统库、含中文文案 / 内置字体候选 / FONT FAIL 诊断串
- APK：manifest、classes.dex、assets/xposed_init、assets/menu.json、assets/font/DroidSansFallback.ttf、
  lib/arm64-v8a/libkibo.so；menu.json 是 10 页；内置字体是含 glyf 的 sfnt
- dex：KiboEntry、MainActivity、OverlayService、NativeBridge、KiboOverlayView、BallView
- manifest：包名 com.kibo.module、versionName 0.1.1、launcher、minSdk26/targetSdk29、arm64-v8a、
  SYSTEM_ALERT_WINDOW、xposedmodule / xposedscope(3 包) / OverlayService
- 字体字形范围覆盖检查（tools/check_font_ranges.py）
- apksigner verify 通过
- 额外：tools/menuspec/build_menu_stub.sh 无 GL 桌面桩验证 10 页 / 185 控件全部渲染 + 触摸可用

## 手机上验证（不需要游戏）

1. 安装：文件管理器打开 /sdcard/Download/DSH-Go/Kibo-M1/kibo-module.apk（或 adb install -r out/kibo-module.apk）。
2. 打开 Kibo App → 授权悬浮窗 →「打开悬浮窗菜单」→ 回桌面看菜单：
   - 中文应正常显示（页面标题/控件文案/底栏「字体 <名字> · N/N glyph」）；
   - 左侧 10 页导航、页内 tab、卡片分区，控件全灰并标「暂未实现」；
   - 标题栏拖动、折叠按钮、底部滑块缩放 0.8~1.6、位置/页面/缩放记忆；
   - 右上 x → 折叠成小圆球（可拖、贴边、长按出菜单）；点小球重新展开菜单；
   - App 里「折叠成悬浮小球 / 关闭悬浮窗（退出服务）」随时可用，状态显示与真实一致。
3. 如果菜单顶部出现红色 FONT FAIL: ... ：截该图 + logcat -s Kibo | grep -i font 反馈。

## LSPosed 注入验证（需要游戏）

1. LSPosed 里启用 Kibo 模块，作用域勾选：com.manjuu.promilia、com.manjuu.promilia.bilibili、com.jimi.azurpromilia。
2. 启动游戏后：adb shell logcat -s Kibo，按顺序应看到
   [Kibo] injected <包名> (process=..., first=true)
   [Kibo] libkibo.so loaded into <包名> pid=...            <- 从模块 APK 解到目标进程 code_cache/kibo
   [Kibo] game native start pkg=<包名> pid=...
   [Kibo] ipc listening @kibo.<包名> (abstract)
   [Kibo] nativeSetRvaPath ok=1 already=0 path=...         <- RVA 表 assets/rva/<包名>.rvdb 已加载
   [Kibo] features tick thread started (150 ms, background: ...)
   [Kibo] game native ready base=0x... size=0x... path=...  <- **进游戏后看这行算 native 跑起来**
   - 悬浮窗菜单底部：「IPC: 已连接 · <包名> · pid … · il2cpp 0x… · 表就绪 · N 项已接入」；
     没有游戏时显示「IPC: 未连接」，只打一条 warning，菜单照常可用。
   - 游戏侧上报的 features（RVA 表 + 功能注册）会转给 native 菜单：已接入的控件不再显示「未接入」。
   - 没有 game native ready：看前一行错误（模块 APK 解压 / System.load / ipc bind）。
     "libil2cpp.so not in /proc/self/maps" 是等 120 秒后的 warning。
3. IPC 冒烟（游戏进程在跑时，抽象 socket kibo.<包名>，JSON 行协议）：
   {"cmd":"ping"}   -> {"ok":true,"pid":..,"il2cppBase":"0x.."}
   {"cmd":"status"} -> 含 names/features/tickOnBg/tickMs/hooks
   {"cmd":"hooktest"} -> ShadowHook 自检单行 JSON（同时 logcat "hooktest OK: ..."）
   {"cmd":"lua","code":"return 1+2"} -> {"ok":true,"result":"3"}（在游戏 Lua 线程执行）

## 已知限制 / 下一步

- hook 后端：**ShadowHook 2.0.1**（源码 vendor 在 native/third_party/shadowhook，静态链进 libkibo.so，
  无 libc++_shared 依赖）；对外仍是 MinHook 风格 `MH_CreateHook/MH_EnableHook/MH_RemoveHook`，
  `MH_CreateHook` 后 `*original` 立刻可用，支持函数中间地址 hook 与批量卸载。
  手机端自检：`./native/src/hooktest/verify.sh`（桌面 gate 单测）＋ `/system/bin/linker64 hooktest_runner`（5 项全过）。
  旧的残缺 Dobby 快照已删除。
- 功能 tick 线程是后台线程（150ms），battle/world 的 Tick 会直接访问 IL2CPP 对象、没有排队到
  游戏线程；status 里 tickOnBg=true 标注，后续阶段补游戏线程驱动（movement 已有 g_tick_hook）。
- RVA 表按包名取 assets/rva/<包名>.rvdb；某服没生成表时该服功能全部「未接入」，不影响菜单/IPC。
- Lua 桥：IPC {"cmd":"lua","code":"..."} 在游戏 Lua 线程执行（等 libxlua.so + hook lua_pcallk，
  默认 4s 超时）；没进 Lua 或超时返回 {"ok":false,"error":"..."}。
。