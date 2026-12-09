# Kibo-Android 架构（v0.1 草案）

把 Kibo（Windows 上的 C++20 注入 DLL：ImGui 菜单 + MinHook + IL2CPP/Lua）移植成
**LSPosed 模块 + 悬浮窗 ImGui 菜单**，游戏功能在目标进程内用原生库实现，
支持三个服务器包：

| 服务器 | 包名 | 已有 dump |
| --- | --- | --- |
| 官服/国内 | com.manjuu.promilia | dump.cs / il2cpp.h / script.json / libil2cpp.so / 解包 LUA |
| B服 | com.manjuu.promilia.bilibili | DummyDll（缺 script.json，需补） |
| 国际/另一服 | com.jimi.azurpromilia | dump.cs / il2cpp.h / script.json / libil2cpp.so |

已完成的前期事实（Lead 已验证）：
- 游戏是 Unity IL2CPP；libil2cpp.so 在 `/storage/emulated/0/蓝原/<pkg>/lib/arm64-v8a/`（官服 477MB）。
- **libil2cpp.so 不导出 il2cpp_* API**（dynsym 2699 项里 0 个 il2cpp_ 名字，只有字符串残留），
  所以不能 dlsym("il2cpp_class_from_name")。名字解析走"构建期生成名字库 + 运行期按名查表"，
  长期再补运行期元数据解析（见 docs/resolver.md）。
- 三个包的 dump 都在手机存储，可离线生成 类名/方法名→RVA、字段名→offset 的名字库。

## 进程与组件

```
┌─────────────── 模块 App 进程（自己）────────────────┐
│ LSPosed 模块（Java）                                │
│  ├ Xposed 入口：钩目标包 Activity.onCreate/attach   │
│  ├ 悬浮窗 Service：WindowManager + SurfaceView      │
│  │    EGL + ImGui(GLES3)：10 页导航 + 页内 tab/卡片 │
│  └ 配置页（开关/关于/日志）                          │
│ IPC：抽象 Unix socket，JSON 行协议                   │
└──────────────┬──────────────────────────────────────┘
               │ 控制命令/状态回传
┌──────────────▼──── 游戏进程 ────────────────────────┐
│ libkibo.so（NDK r27, arm64）                        │
│  ├ il2cpp: 基址(/proc/self/maps) + 名字库查表        │
│  ├ hook: ShadowHook 2.0.1（封装成 MinHook 风格 API）            │
│  ├ features: 由 Kibo src/features + src/lua 移植     │
│  ├ lua bridge: 注入游戏 Lua VM 跑移植的 lua 脚本     │
│  └ 设置：/sdcard/Android/data/<pkg>/files/kibo/*.json│
└─────────────────────────────────────────────────────┘
```

悬浮窗自绘（不在游戏 GL 上下文里画）→ 不依赖游戏用 GLES 还是 Vulkan，
没有渲染 hook 风险；触摸由悬浮窗自己消费。

## 名字库（多服务器适配的核心）

`tools/dbgen`：输入 script.json（方法 RVA）+ dump.cs（字段 offset/类信息），
输出 `build/name-db/<pkg>.json`：
- `classes`: namespace.name → {token, rva}
- `methods`: "Namespace.Class::Method(argc)" → rva
- `fields`: "Namespace.Class::field" → offset

运行期代码只写名字（如 `Hook("Lens.Gameplay.Managers.X", "Method", 2, cb)`），
由名字库解析成 base+RVA 后 hook；字段同理。换版本只需重跑 dbgen（dump 更新）。

## 里程碑

- **M1 骨架**：APK 可装、LSP 注入成功、悬浮窗菜单（10 页/tab 照 Kibo）、IPC 通、
  3 个低风险功能（目标帧率 / 反虚化 / 时间天气）实机跑通。
- **M2 移动与画面**：移速、自由飞行、冲刺、游戏速度、FOV、自定义 UID。
- **M3 传送与探索 + 剧情**。
- **M4 ESP 与雷达**（每帧实体遍历，回传悬浮窗列表）。
- **M5 战斗**。
- **M6 外观/角色试用/家园/拾取解密/钓鱼**。

## 主要风险

1. **ACE（libtersafe2/TP2）**：已分析出 anti_xposed / anti_frida / ScanOpcode 等检测，
   命中自毁。LSPosed 注入是否被检测必须先验证，并准备 hook 检测函数的对策。**决定项目可行性。**
2. **名字库的服务器差异**：三包 dump 大小不同，需对比类/方法名集合，缺失名字要有别名表。
3. **Unity 版本/ABI**：arm64 only；IL2CPP 结构布局随版本变，字段访问必须走名字库 offset。
4. **构建环境**：手机 Ubuntu(proot) 里用 NDK r27 + javac/d8/aapt2 手工出 APK；
   没有本机 root，安装/日志需用户配合（或开 Android shell）。