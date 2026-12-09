# 交接：全角色解锁（world.unlockAllHeroes）崩溃修复

## 0. 一句话
绑定/契约/UI 已就绪，开关能触发，但进入虚拟记录创建（Build）后 UnityMain SIGSEGV；目前用熔断挡着（不崩但也无效）。本轮任务 = 修好 Build / CreateOne，然后放开熔断。

## 1. 环境与路径
- 工程根：/root/workspace/kibo-android（git 已初始化；远程 https://github.com/Ayaka-310/Kibo-Android ；AGPL-3.0）
- PC 参考：/storage/emulated/0/Kibo-main
  - src/features/world.cpp：CreateRecords(673)、BuildStamp(1222)、New(1256)、Build(1342)
- 构建：cd /root/workspace/kibo-android && ./tools/build_apk.sh
  - 发布：cp build/kibo-module.apk /sdcard/Download/DSH-Go/Kibo-M1/kibo-m1.apk
  - 构建自带自检（未定义符号 nm -D | grep ' U .*kibo'、字体覆盖）
- 设备 MCP(jshook)：http://192.168.1.2:19820/mcp，header X-Api-Key: 05159b7abefafacb3c3df080615a24c66c07f3a4bb3dffbedc954e0b291e336e，工具 shell_exec（root）
- 日志：/proc/1/root/data/data/com.manjuu.promilia/code_cache/kibo/kibo.log
- tombstone：/data/tombstones/tombstone_XX；addr2line -f -C -e build/stage/lib/arm64-v8a/libkibo.so <pc>
- 游戏 IPC：TCP 127.0.0.1:39271..39290，每行 JSON：{"cmd":"ping"} / {"cmd":"status"} / {"cmd":"action","id":"..."}
- 探针（已接好）：{"cmd":"action","id":"world.allheroProbe"} → 下一帧游戏线程打印绑定指针与偏移

## 2. 相关文件
- native/src/features/world/unlock_allheroes.cpp（约1531行，主战场：Bind/Build/CreateOne/DictEnum/InvokeBoxed/LogProbe）
- native/src/features/world/unlock_allheroes.hpp（接口）
- native/src/features/world/unlock.cpp（Set→SetEnabled / Tick / RegFeature / 探针 action）
- native/src/features/dispatch.cpp（命令路由；kibo.probe.method、world.allheroProbe）
- native/src/features/driver_present.cpp（主线程驱动：hook Time.get_deltaTime，失败切 get_frameCount → RunGameThreadTicksImpl，每功能 try/catch）
- native/src/hook/method_hook.hpp/.cpp（MethodHook）
- native/src/names/il2cpp_api.cpp（api::FindClass/FindMethod/ImageGeneration）
- native/src/names/rva_db.cpp（game::Method = RVA→函数指针；MethodInfoForPointer）

## 3. 当前状态
- 绑定成功：日志 [Kibo/allhero] 绑定成功：v.* 34 项 + 契约 N 条全部命中（Group::* 4 条放宽为可选项）
- 熔断：unlock_allheroes.cpp 顶部 constexpr bool kAllowCreateRecords = false;（修好后改 true）
- 主线程驱动正常：[Kibo] 功能帧心跳（主线程）：累计 N 帧
- 其它功能可用：无敌/多段、移动/传送、衣装/皮肤/宠物/宿舍、家园/收集/拾取、Lua 50 项、保存/读取配置、自定义 UID

## 4. 崩溃证据
signal 11 SIGSEGV tid UnityMain
#00 pc 0000000008a643e0 <anonymous:7816000000>   ← 跳到非法地址（x23==pc 同一个非函数指针）
#01 unlock_allheroes::Build
#02 unlock_allheroes::SetEnabled
#03 world::DrainImpl → world::TickGameThread
#04 driver::RunGameThreadTicksImpl
#05 lua::TickDetour（LuaManager.Tick hook，游戏主线程）

## 5. 关键代码事实
1. InvokeBoxed(method,self,args) 走 T().runtime_invoke —— method 必须是 MethodInfo*，不能是函数指针。
2. FindMethodSig 返回 MethodInfo*；game::Method 返回函数指针；不可混用。
3. Binding v：all/table/usable/collectible/clothing/clothing_id/battle_id/battle/attack/skill_lists[5]/refresh_skill 等 = MethodInfo*；sync_formation_target = 函数指针（hook 用）。
4. RawMethodByArgc(klass,name,argc) 返回 MethodInfo*（供 DictEnum）。
5. PlayerObj()：AzurWorld.get_playerMgr()（静态）→ PlayerManager.get_myPlayerData()（实例），均 InvokeBoxed。
6. Build 前置：player → Read(player, MyPlayerData.heroData @0x98) → HeroMap()；rvadb：MyPlayerData.heroData=HeroStore@0x98。
7. 探针输出示例：store=0x0/map=0x0 表示当时未进世界；有值后继续才崩。
8. DictEnum：GetEnumerator(0)→boxed enumerator→gchandle→MoveNext(0)→get_Current(0)→unbox→get_Key/get_Value(0)。
9. Build 用 BoxI32(InvokeBoxed(count_m, map, nullptr)) 取 heroDic count；_version 字段按 FieldOffOf 读。

## 6. 最可能原因（按概率）
1. 函数指针/MethodInfo 混用（某 v.* 或 game::Method 结果进了 InvokeBoxed，或被当调用地址）。
2. DictEnum 的 MethodInfo 为空仍继续调用。
3. object_new 的类指针错（PC 的 New 用 object_new(Class("Protocal.Cs.HeroInfo"))，不是 Method）。
4. 创建时字段偏移写错，写坏托管对象。
5. GetAllHeroList 静态调用缺少/错传参数。

## 7. 建议步骤
1. 加分段日志与指针断言（不改逻辑）：Build 每阶段、CreateOne 每步前打印 mi/fn 与来源；确保 InvokeBoxed 只收 MethodInfo。
2. 跑一次，定位第一个非法/空指针调用点。
3. 对照 PC CreateRecords(673-760) 与 New(1256) 逐行修正：
   - HeroInfo 用 object_new 建对象，字段 field_set_value（guid/level/rank/star/grade…）
   - Skills 注入用 List<Dictionary> + set_Item（PC 1290-1330）
   - clothing/battle_id 空则 return（PC 同款）
4. 修好后 kAllowCreateRecords=true → 编译 → 安装 → 按 PC 顺序测试（进大世界 → 打开角色页等属性加载 → 开开关）。
5. 校验：world.allheroProbe；崩溃读 tombstone + addr2line。

## 8. 硬性规则
- 逐行对照 PC，不猜；参数顺序/指针/this/MethodInfo/字段偏移都要对。
- 不用时间节流做重试（不按时间）；事件驱动或每次调用尝试。
- 不假装可用：没实现的保持“未接入 + 具体原因”。
- 不删除文件；不整文件 read+write 回写（会截断），用 edit 或 python 分段改。
- 队友串行：同一文件不要两人同时改；Lead 审 diff 后再编译。
- 日志：开关/动作/失败原因，LogOnce 或 ≥5s 节流，tag [Kibo/allhero]。
- 构建自检必须全绿；发布固定路径并报 SHA256。
