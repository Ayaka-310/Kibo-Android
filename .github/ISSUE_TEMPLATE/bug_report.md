---
name: Bug 报告
about: 功能不生效 / 闪退 / 菜单异常
title: "[BUG] "
labels: bug
---

## 环境
- 设备型号 / 系统版本（Android）：
- 游戏版本（如 1.0.1）：
- Kibo-Android 版本（APK SHA256 或构建时间）：

## 现象
<!-- 在哪一页、哪一项、做了什么操作、期望什么、实际什么 -->

## 日志
```
adb shell su -c 'grep -a -E "功能自检|exec:|Kibo/" /data/data/<包名>/code_cache/kibo/kibo.log | tail -40'
```
或者直接贴出 `功能自检` 段 + 最后一条 `exec:` 附近的内容（请勿上传整份日志）。
