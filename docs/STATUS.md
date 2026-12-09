# 进度板（Lead 维护）

- [x] 摸清 Kibo 结构：10 页菜单（战斗/自由移动/视觉/皮肤/角色/剧情/传送/世界/家园/设置）、77k 行、launcher 附带
- [x] 确认三个包的 dump / libil2cpp.so 位置
- [x] 确认 libil2cpp.so 不导出 il2cpp_* API
- [ ] NDK + 构建流水线（infra）
- [ ] LSPosed 模块骨架 + 悬浮窗 ImGui 菜单（infra）
- [ ] 名字库生成器 dbgen（bdb）
- [ ] Kibo 菜单结构 machine-readable spec（menuspec）
- [ ] ACE 检测对抗方案（待定，需用户确认态度）
## 用户已确认（2026-12-08）
- 形态：独立 LSPosed 模块 + 自己进程的悬浮窗 ImGui 菜单（不 hook 游戏渲染）
- 多服务器：靠"构建期名字库"，代码只写名字
- **M1 只要菜单**：界面照 Kibo，功能控件**全部禁用**（灰掉+“暂未实现”），不实现功能
- 后续功能批次待定
## 名字解析路线（2026-12-08 实测定案）
- /storage/emulated/0/dump/libil2cpp.so 与 APK 内那份 md5 相同（57bd68b2…），/proc/maps 显示 libil2cpp.so 就是从 APK 文件直接映射 → 运行时镜像来自同一文件。
- 用 DT_HASH/ELF hash 查 `il2cpp_*`：命中 0（只有 memcpy 等导入符号），**dlsym 路线不可行**。
- 定案：**离线名字库（script.json 406,535 条方法 RVA + dump.cs 字段 offset）**，代码只写名字，构建期解析成 RVA/offset；三服各生成一份。
- 需要 MethodInfo* 的调用：先裸函数指针；M2+ 可选做"运行期定位 MetadataRegistration 自建最小 il2cpp API"。
- metadata dump magic=dafe5713（加密/自定义外层头），需 dumper 的还原逻辑。
