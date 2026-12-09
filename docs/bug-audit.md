# Kibo Android 低级 bug 审计（只读排查）

- 审计对象：/root/workspace/kibo-android（Java + C++/JNI + ImGui；不含 native/third_party 与 app/legacy）
- 方法：全量文件清单 + 危险模式检索（static 注册器 / call_once / sleep / isFile / length / cache / reinterpret_cast / mutex 顺序 / NewStringUTF）+ 关键文件逐行读
- 范围：app/src/**/*.java、native/src/**/*.cpp|hpp、tools/*.sh、CMakeLists、build/java-sources.txt
- 结论：共 8 严重 / 10 中等 / 8 轻微；其中 3 条与今晚已踩的 10 类真实 bug 完全同型（标注【同型#N】）

## 严重（直接导致功能不生效 / 崩溃 / 可被滥用）

| # | 位置 | 触发条件 | 后果 | 修法 |
|---|---|---|---|---|
| S1 | native/src/names/il2cpp_api.cpp:1454-1457 | 字段第一次查找发生在镜像/业务程序集就绪前（HybridCLR DHE 之前） | FindField 无条件把 fld=nullptr 写进 g_field_cache；1437-1440 命中即 return false，退避重试也永远命中毒缓存 → 该字段永久判死【同型#3】 | 只在 fld != nullptr 时写缓存（FindClass/FindMethod 已经是这么修的，FindField 漏了） |
| S2 | app/src/com/kibo/module/GameNative.java:128 | 换装新 APK 且 rva 表大小恰好相同（同尺寸重打包/只改内容） | rva.rvdb 只按 `out.length() != ze.getSize()` 判断，没有 .crc 标记 → 复用旧表，名字/RVA 与当前包不匹配，全功能错位甚至崩【同型#1】 | 复用 extractLib 的 `size:crc` marker 方案（GameNative.java:261-270） |
| S3 | GameNative.java:43-46、95-99；Probe.java:179-183 | 首次加载时 PackageManager 未就绪 / code_cache 不可写 / System.load 失败（注入很早，这些都真实会闪失败） | loadTried / startTried / nativeTried 在**尝试前**置 true，本进程永不再试 → 必须杀游戏重启【同型#3/#4】 | 改成「成功才置位」，失败按 1s/5s 退避重试，并区分致命错误（无 APK）与瞬时错误 |
| S4 | app/src/com/kibo/overlay/OverlayService.java:266、700-733（全仓无 replay 逻辑，grep replay/applyAll 无命中） | 游戏进程重启/被杀后 IPC 重新连上 | 悬浮窗 g_state 里勾选仍是 ON，游戏侧全部是关；命令只在"值变化"时下发 → 用户要点两次，界面与实际长期不一致【同型#7】 | 连接建立（onState(true)）后把当前菜单状态全量重放一次（按 id 逐个 sendSet/action），并让游戏侧回包 ACK |
| S5 | native/src/features/dispatch.cpp:187-192 + game_entry.cpp:331-334 | IPC 线程读 available JSON 与 Present 线程 RebuildAvailableCache 并发 | AvailableJson() 返回 g_available_json.c_str() 时已释放锁；Rebuild 用 g_mu，AvailableJsonSafe 用 g_avail_mu，两把锁互不相干 → 读 std::string 期间被重建 = 悬空指针/乱码 JSON（注释声称的串行化并不成立）【同型#6】 | RebuildAvailableCache 也持 g_avail_mu（或改成返回 std::string 值） |
| S6 | native/src/features/world/common.cpp:39-48 + dispatch.cpp:40-60 | 新增任何 world 子模块 / 新控件 id | Modules() 硬编码 4 个 + kModuleCount=4 → 新模块的 id 在 OwnerOf() 返回 nullptr，DrainImpl 直接 continue 静默丢命令（common.cpp:382-383）；dispatch.cpp 的 kIds 白名单不含新 id → 菜单永远"未接入"（两套来源必然漂移） | 模块列表改为注册表（各 .cpp 静态自注册到函数局部 vector）；kIds 白名单改为由 registry 导出，删除手写白名单 |
| S7 | native/src/game/ipc_server.cpp:252-271、275-279 | 任意本机 App 连 127.0.0.1:39271；或 StopIpc 后再次 StartIpc | TCP 回环通道**无任何鉴权**，可远程 set/action 改游戏状态（悬浮窗开启期间）；StopIpc 只 shutdown unix fd，TCP 监听 fd 不关/线程不退出 → Stop 后端口仍可连，重启时 bind 失败退化为无 TCP 通道【同型#8】 | ①启动时生成随机 token，命令必须带 token；②StopIpc 里 shutdown+close g_tcp_fd 并让 AcceptLoop 退出（close 唤醒 accept） |
| S8 | native/src/features/driver_present.cpp:152-157 | 安装 vkGetInstanceProcAddr hook 的瞬间游戏线程正好调用它 | 先 MH_EnableHook 生效、之后才赋值 g_original_gipa → 窗口期内 detour 里 original==null 返回 nullptr，Unity 拿到空函数指针可能直接崩（gdpa 分支顺序是对的，这里抄反了）【同型#4】 | 先 `g_original_gipa = original2;` 再 MH_EnableHook |

## 中等（边界 / 偶发 / 性能 / 安全边界）

| # | 位置 | 触发条件 | 后果 | 修法 |
|---|---|---|---|---|
| M1 | native/src/game/ipc_server.cpp:116-128、137-145 | 名字表还没就绪时用户点开关（world::Set 因 FeatureAvailable=false 返回 false） | 被当成"不支持"写进 30s 黑名单，之后 30s 内同 id 静默拒绝且不再进 features → 表现为"点了没反应，过一会儿又好了" | 区分 unsupported 与 temporarily-unavailable（后者不进黑名单） |
| M2 | app/src/com/kibo/overlay/OverlayService.java:717-729 | 每收到一次 status（约 200ms 一轮） | 用游戏实时坐标覆写 movement.teleportX/Y/Z 三个输入框 → 用户手输目标坐标立刻被改回，手动传送几乎不可用 | 显示值用独立字段（或仅在输入框非编辑态时更新） |
| M3 | native/src/game/ipc_server.cpp:178-182 | 客户端一次写入多行、累计超过 64KB（正常批量下发即可触发） | 只要缓冲超限就断开客户端，哪怕里面每条命令都合法 → 偶发"命令丢失/连接被踢" | 仅在「找不到 '\n' 且超限」时断开；否则先处理完已有整行 |
| M4 | app/src/com/kibo/overlay/OverlayService.java:99-133 | service 重建窗口期（ipcClient==null）changesPoller 恰好被调度 | 直接 return 且不再 postDelayed → 轮询永久停止，菜单改动不再下发（只有重新 showOverlay 才恢复） | return 前也 postDelayed，或把暂停逻辑改成下次一定重排 |
| M5 | native/src/features/movement/common.cpp:430-465 | RegisterFeatures 一旦在 game::Ready()==false 时被调用 | call_once 永久记住 nullptr 注册结果 → 视觉/移动 20+ 控件永久"未接入"【同型#2】；目前只靠调用时序（driver_present 里 InitAll 在 api::Ready 之后）保证，无防御 | 注册入口先判 game::Ready()，未就绪直接 return 不消耗 once；或改用可重复注册的 registry |
| M6 | app/src/com/kibo/overlay/KiboSocketClient.java:370-377 | Service 重启（新实例）后首次状态回包 | setState 用**静态** sConnected/sDetail 去重，新实例的 Listener 可能收不到首次 onState/onData（目前只影响状态展示，属隐患） | 去重状态改成实例字段，stop() 时重置静态标志 |
| M7 | native/src/game/ipc_server.cpp:213 | 反复连接（正常重连风暴或恶意） | 每个客户端 detach 一个线程、无并发上限/空闲超时 → 线程与 fd 可被耗尽 | 限制并发连接数 + recv 超时，超时关连接 |
| M8 | app/src/com/kibo/module/GameNative.java:287-293 | rename 失败进入 delete 回退分支 | out.delete() 失败时仍尝试 rename，失败只打日志；且写入无 fsync，断电/被杀可能留半截文件（当前靠 size 校验兜底） | 写 tmp → fsync → 原子 rename；失败清理并报错 |
| M9 | native/src/features/world/common.cpp:460-467 | 后台 150ms 线程跑 DrainMemoryOnly | "只执行纯内存 set"是隐式约定，任何模块的 set 一旦碰游戏对象就是在非游戏线程调 IL2CPP【同型#6】 | Module 增加 set_thread 标记，或在 DrainImpl 里校验 OnUnityGameThread() |
| M10 | app/src/com/kibo/module/KiboEntry.java:60-65 + GameNative.java:74-76 | 部分 ROM（Android 10+ W^X / 只读 code_cache） | 从可写 code_cache 直接 System.load 被拒，只有一行日志，无 memfd/进度提示 | 失败时回退 memfd 加载或提示用户；错误分类上报到悬浮窗 |

## 轻微（可读性 / 日志 / 规范）

| # | 位置 | 问题 | 修法 |
|---|---|---|---|
| L1 | native/src/features/dispatch.cpp:40-60 | kIds 白名单与真实注册表两套来源，新增功能忘记加 → 菜单永远"未接入"（结构性问题的直接表现） | 由 registry 直接导出可用 id |
| L2 | app/src/com/kibo/module/BootLog.java:36-45 | 每条日志 open/close 文件、无大小上限，长时间运行 boot.log 无界增长 | 进程内缓冲 + 单次追加，或超过 2MB 轮转 |
| L3 | native/src/game/rva_init.cpp:112-122 | 后台线程每 500ms 试 api::Init，20 分钟后放弃且不再重试，状态只进 logcat | 超时后改为低频（30s）重试并把原因暴露给 status JSON |
| L4 | native/src/jni/gl_overlay.cpp:241 | 源文件里有一个**裸 NUL 字节**（`!= '<0x00>'`，本意是 '\0'），导致工具判定为二进制、部分编辑器/脚本会截断文件 | 改成转义的 '\0' |
| L5 | native/src/hook.cpp:141-177 | MH_CreateHook 安装窗口期 target 会落到 HookPendingNoop（注释已说明），但 gate 默认就可能被调用 | 建 hook 时 gate 默认 disabled，Enable 时才放行 |
| L6 | native/src/names/il2cpp_api.cpp:1113-1122 | 持 g_attach_mu 时调 FindClass（会再拿 g_mu）；当前顺序安全，但后人加锁极易死锁 | 把样例解析挪到锁外 |
| L7 | app/src/com/kibo/overlay/OverlayService.java:92 | 主线程 Handler 上跑 200ms 轮询 + 同步 sendCommand，队列大时可能掉帧 | 轮询放单独线程，主线程只 post UI 更新 |
| L8 | native/src/game/ipc_server.cpp:72-85 | SendAll 未处理 n==0 的极端情况（对端已关） | n==0 时返回 false |

## 结构性结论（必须改，否则新功能永远进不来）

1. **world 模块列表不可扩展**：common.cpp:39-48 的 Modules()/kModuleCount 是常量数组，新 .cpp 无法接入；OwnerOf==nullptr 时命令被静默丢弃（382-383），没有任何日志，排查成本极高。
2. **可用性有两套真相**：game::RegisterFeature 的注册表（真实）与 dispatch.cpp:40-60 手写 kIds（菜单用）。两者不同步时，功能可用但菜单永远"未接入"，或菜单显示已接入但 ApplySet 落不到模块。
3. **"暂时不可用"被当成"永久不支持"**：M1（IPC 黑名单）、S1（字段毒缓存）、S3（加载失败缓存）是同一个反模式在不同层的三份实现 —— 建议统一成「只缓存成功 + 失败带 TTL」。
4. **连接生命周期没有状态重放**：S4；所有"菜单状态 vs 游戏状态"的错位都源自这里。
