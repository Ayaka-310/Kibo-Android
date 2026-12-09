# Kibo 安卓移植版（LSPosed 模块 + 悬浮窗）

《蓝色星原：旅谣》游戏工具的 **Android 移植版**，基于开源项目 [Kibo](https://github.com/CabbirdAP/Kibo)（作者：Cabbird 开发团队）的窗口版逻辑逐项移植。

**移植与实现**：deepseek-v4.1-Flash（AI 协作开发，Human-in-the-loop）

- 运行方式：**LSPosed 模块**（免 root 注入游戏进程）+ 独立悬浮窗进程（ImGui 菜单）
- 适配：arm64-v8a / Android 14–15 / 游戏 1.0.1
- 状态：功能移植中，见 [docs/STATUS](docs/) 与 [docs/bug-audit.md](docs/bug-audit.md)

## 快速开始

1. 安装 APK（LSPosed 内勾选模块，作用域选游戏）
2. 打开游戏，启动后约 30–40 秒业务程序集（HybridCLR DHE）加载完成才会「已接入」
3. App 内点「打开悬浮窗」只显示小球，点小球展开菜单

## 日志与排障

游戏进程内日志（需要 root 或 adb）：

```
/data/data/<游戏包名>/code_cache/kibo/kibo.log
```

关键检索：

| 目的 | grep |
|---|---|
| 哪些功能没接入、原因 | `功能自检` |
| 命令是否被执行、归属模块 | `set ok:` / `exec:` |
| 功能模块日志 | `Kibo/allhero` `Kibo/skin` `Kibo/dorm` `Kibo/world` `Kibo/movement` |
| 崩溃前最后一条命令 | `exec:` 的最后一行 |

提交 issue 请附：设备/系统版本、游戏版本、`kibo.log` 中相关片段（**不要整份上传**，优先包含 `功能自检` 和最后一条 `exec:`）。

## 构建

需要：Android SDK(platform 35 / build-tools)、NDK r27、CMake、Ninja、Python3。

```bash
./tools/build_apk.sh          # 常规包
./tools/build_apk.sh --lite   # 仅注入/名字表，验证环境
```

产物：`build/kibo-module.apk`。

RVA 名字表：`tools/rva-db/` 由 `tools/rvadb` 从 dump 生成，`tools/rva-active.txt` 控制打包白名单。

## 功能

按 Kibo 的页面组织（战斗 / 移动 / 世界 / 传送 / 拾取 / 解密 / 剧情 / 视觉 / 家园 / 收集 / 外观解锁 …）。
具体可用状态在游戏内菜单中直接显示「已接入 / 未接入」，未接入项会给出具体原因（日志 `功能自检` 同步输出）。

## 已知限制

- 部分功能依赖 hook（皮肤/宿舍等），在部分设备上可能受反作弊扫描影响
- 大地图传送的「自动关闭地图」在关页面与写坐标同帧时可能触发游戏导航网格崩溃，已改为落地后关闭
- ESP 相关控件目前仅保留菜单占位，未实现绘制

## 许可

本项目为 **AGPL-3.0** 衍生作品（上游 Kibo 使用 AGPL-3.0）。
分发本项目的二进制时，必须同时向接收者提供完整对应源码。见 [LICENSE](LICENSE) 与 [NOTICE](NOTICE)。

## 致谢

- [CabbirdAP/Kibo](https://github.com/CabbirdAP/Kibo) — 原始窗口版与全部功能逻辑
- ImGui / LSPosed / ShadowHook / MinHook 等开源项目