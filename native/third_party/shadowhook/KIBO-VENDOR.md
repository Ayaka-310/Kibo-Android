# ShadowHook（vendor 说明）

- 上游：<https://github.com/bytedance/android-inline-hook>
- 版本：v2.0.1（commit 5a3721710b088435369fd79a2bb8f5b32df82dcd，2026-11-10）
- 本地目录只保留上游 `shadowhook/src/main/cpp`（C 源码 + arm64 汇编 + xdl）与 LICENSE；
  `native/CMakeLists.txt` 直接编成静态库 `shadowhook` 链进 `libkibo.so`，
  不使用上游 `CMakeLists.txt`（它要求 cmake 4.x 和 NDK 的 `ANDROID_ABI`）。
- 用途：arm64 inline hook（指令重定位 / trampoline / island 跳板），
  `native/src/hook.cpp` 在外面包一层 MinHook 风格 API（Enable/Disable 由 gate 蹦床控制）。

## 本地补丁（1 处）

静态集成没有辅助共享库 `libshadowhook_nothing.so`（上游用它触发一次 struct soinfo 内存扫描）。
`src/main/cpp/sh_linker.c` 里给这段加了 `#ifdef SH_CONFIG_STATIC_NO_NOTHING`：找不到
nothing 库时跳过扫描。该扫描只服务 `register_dl_init/fini_callback`（Kibo 不注册），
hook/unhook 本身不受影响。宏在 `native/CMakeLists.txt` 里定义；升级时搜 `Kibo 本地补丁` 重打。

## 升级步骤

1. 用新版本 `shadowhook/src/main/cpp` 整体替换本目录下 `src/main/cpp`；
2. 重打上面的补丁；
3. 跑 `native/src/hooktest/verify.sh`（桌面 gate 单测 + 手机端 hooktest_runner + readelf/objdump 校验）。
