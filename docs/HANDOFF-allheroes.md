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

## 9. 2026-12-09 修复记录（本轮）

- 崩溃根因（已证实）：用崩溃当时那份 code_cache/kibo/libkibo.so 反汇编 tombstone_12，
  pc = x23 = 0x781ea643e0 落在匿名堆；#01 帧在 Build 内的 DictEnum 枚举循环，blr x23
  直接把 class_get_method_from_name 返回的 MethodInfo* 当函数指针调用（PairKey/PairValue 同病）。
  il2cpp 里真正的代码指针在 MethodInfo 首字段（个别布局 +8）。
- 修法（native/src/features/world/unlock_allheroes.cpp）：
  - 新增 MethodCode()（MethodInfo* -> methodPointer，+0/+8 可执行段校验）；DictEnum 重写为
    home.cpp 同款：MoveNext/get_Key/get_Value 原始调用并带真实 MethodInfo 尾参，get_Current 走
    runtime_invoke；Key/Value 不再直接调 MethodInfo。
  - 按 PC world.cpp virtual_heroes 逐行对齐：GUID = (seed & 0xff000000ffffffff) | ((config & 0xffffff)<<32)；
    clothing_id==0 跳过（不再拿 config 冒充）、battle_id==0 用 config；borrowed 四个引用字段整对象复制；
    Skills 里 Key=slot、Value=skillId（旧实现写反）；临时对象加 GcRoot；BuildStamp 创建后重读 count/version；
    HeroStore 换对象先 Restore；已创建记录重建时只更新数值；自己造的虚拟记录不参与 owned/模板/owned-configs；
    GetAllHeroList 为空时等配置加载。
  - 熔断 kAllowCreateRecords 已移除（不再拦截创建）。
  - SetEnabled：Build 返回「等待…」时保留开关、由 Tick 继续推进；真实错误才回滚并关闭。
  - world.allheroProbe 增加 extras/soul/clothing/borrowed 偏移与 created/owned/seed。
- 构建：./tools/build_apk.sh 自检全绿。
  发布 APK：/sdcard/Download/DSH-Go/Kibo-M1/kibo-m1.apk
  SHA256：92e37f86ad43f8a9bbc753390680f6c4cce5d3e891546f334700f112304432ca
- 设备侧：新 APK 已安装（/data/app/.../base.apk 哈希一致），游戏启动后模块 IPC ping/status 正常。
  因用户要求自行测试，未完成「进世界→角色页→开开关」的功能验收。

## 10. 自测步骤（本轮交接）

1. 重装 APK 的两个设备坑：
   - system_server 读不了 /sdcard 上的 APK，必须 cp /sdcard/.../kibo-m1.apk /data/local/tmp/kibo-new.apk 再装；
   - 通过 jshook shell_exec 执行时必须给命令末尾加 2>&1，否则 cmd package install-create
     会假性报 Failure calling service package: Failed transaction（stderr 是管道时触发）。
   完整：cp ... /data/local/tmp/ && cmd package install -r -d /data/local/tmp/kibo-new.apk 2>&1
2. 重启游戏 -> 进大世界 -> 打开角色页停留几秒（等属性加载）-> 开「全角色解锁」。
3. 日志（/proc/1/root/data/data/com.manjuu.promilia/code_cache/kibo/kibo.log）应出现：
   [Kibo/allhero] 绑定成功... / 阶段：扫描完成 owned=N（template 非 0、seed 非 0） / 虚拟记录：创建 N 条...
4. 探针：TCP 127.0.0.1:39271 发 {"cmd":"action","id":"world.allheroProbe"}，下一帧打印
   store/map/created/owned/seed 与字段偏移（extras_ok=1 表示字段齐全）。
5. 若仍闪退：先拷出当时的 code_cache/kibo/libkibo.so（下次启动会被覆盖）与 /data/tombstones/tombstone_XX，
   再 addr2line -f -C -e <拷出的 libkibo.so> <pc>。

## 11. 2026-12-09 第二轮：为什么「没闪退但没解锁」

- 实机日志（20:14 那次）：Build 跑到扫描后 `虚拟记录：创建 0 条（配置总数 23，跳过 23，无表 0）`。
  即 23 个配置全部被跳过；绑定、hook、scan 都正常。
- 根因：dump.cs 里 `TDHero` / `TDHeroClothing` / `TDHeroBattleInfo` 都是 **struct**。
  表 GetData/GetHeroClothingData 经 runtime_invoke 返回的是**装箱值类型**；对 struct 的实例方法，
  runtime_invoke 的 `this` 必须传 unbox 后的数据指针。旧代码把装箱对象指针当 `this`，
  结果 get_isUsable / get_isCollect / get_clothingid 读到对象头/错位内存，恒为 0 → 全部跳过。
- 修法：新增 `IsValueTypeClass()`（优先 il2cpp_class_is_valuetype，兜底父类链 System.ValueType）
  与 `InvokeSelf()/InvokeBoxedOn()`；`v.usable`、`v.collectible`、`v.clothing_id`、`v.battle_id`、
  `v.attack`、`v.skill_lists[i]` 这些对表 struct 的调用改走 InvokeBoxedOn。
- 该轮 APK（带诊断日志）SHA256：543c5c30e17edf3e2045a74e55e9235960690cf8628b64dffa32c377dbca6ede
  固定路径 /sdcard/Download/DSH-Go/Kibo-M1/kibo-m1.apk 已更新；设备上 base.apk 哈希一致。
- 诊断日志（下一轮验证后应去掉）：`诊断：目录[i]=...`、`诊断：config=... clothing_id=0`、
  `跳过明细：special= own= clothing0= unusable=`。

## 12. 2026-12-09 第三轮：出战报「玩家没有该角色」= 缺 SendMsg 出战包分发（与 PC 的差异）

对比 PC world.cpp virtual_heroes 后确认的差异（本轮已补齐）：
1. **PC 的 Packet() 挂在唯一的 SendMsg hook（SendHook）里**；本工程 SendMsg 由 unlock_skin 持有，
   提供 RegisterPacketHandler 分发，但 allhero 的 HandlePacket 从没注册进分发 → 虚拟 guid 原样发给服务器
   → 服务端回「玩家没有该角色」。本轮在 SetEnabled 里 EnsurePacketHook + RegisterPacketHandler(PacketEntry)。
2. 4 个「对某角色动作」的包（CSLvUpHero/CSWearPet/CSSkillStart/SkillTimelinePosInfo）：
   PC 是**吞掉**（虚拟角色不能改写成别人再发给服务器）；旧实现误改为替换后转发。已按 PC 改。
3. Group()：PC 先把非虚拟 guid 放进 used 占位、按 (type<<32|index) 去重、生成后 ApplyFormation && Refresh；
   旧实现没占位/没去重/没 Refresh。已按 PC 改。
4. ApplyFormation：PC 只写到 posData.Count 为止（越界 set_Item 会抛托管异常）；已加截断。
5. PC RestoreFormations：关开关前把编队里虚拟 guid 换回真实 guid；已补并在 RestoreAll 里先调用。
6. CSDamageText 还要改 damageTextInfos 的 attackUid/receiveUid；BattleInfoReduce 要改 uint64Dics 数组 +
   battleInfoes 里的 elementInfo.tarId/hurtInfo；已补（数组 API 缺一个就整包放行，不半改）。

字段/方法偏移：全部运行时解析（FieldOffOf / api::FindField / class_get_method_from_name），不写死；
dump.cs 只用来确认 TDHero/TDHeroClothing 是 struct；struct 判定也已运行时（il2cpp_class_is_valuetype +
兜底父类链 System.ValueType）。

本轮 APK SHA256：4ddf172974a917207b70db944b549d9f437b563e0194cdcbcd52bc26391e4b57
（已装设备并更新 /sdcard/Download/DSH-Go/Kibo-M1/kibo-m1.apk）
验证点：日志应有「出战包处理器已注册=1（proto_off=40）」；出战时不再被服务器拒绝；
若仍失败，看「[Kibo/allhero] 出战包改写失败：<原因>」这一行。

## 13. 2026-12-09 第四轮结论：出战仍报「玩家没有该角色」→ 停止改动

本轮实机日志（20:49:36，APK 4ddf17…）：
- [Kibo/skin] hook 已装 SendMsg（20:49:29）
- [Kibo/allhero] 出战包处理器已注册=1（proto_off=40）
- 虚拟记录：创建 15 条；hook 命中正常；**没有任何「出战包改写失败」日志**
- 用户点出战仍报「玩家没有该角色」

与 PC 的对齐情况（virtual_heroes 全链路）：
已对齐：Build/CreateOne/Skills（含 struct unbox）、SetEnabled（formation hook + 出战包分发注册）、
Packet 全部分支（CSLvUpHero/CSWearPet/CSSkillStart/SkillTimelinePosInfo 吞掉、CSQuickChangeGroup/
CSChangeGroupIndex→Group、CSSwitchGroupControl、SwitchGroupControlEnd、MoveMsg、CSDamageText+
damageTextInfos、CSDamageDoge、CSBattleInfo、BattleInfoReduce）、Group（used 占位/去重/Refresh）、
ApplyFormation（posData.Count 截断）、Reapply、RestoreFormations、Restore。
仍不同（可能影响结论）：
1. 本工程是 unlock_skin 的共享 SendMsg hook + 注册分发（返回 true=吞包）；PC 是它自己 SendHook 内顺序调用
   dorm→wardrobe→virtual_heroes→skin。分发顺序/健康检查（PC TrialHookCoverage/Healthy）未完全等价。
2. RestoreFormations 用本地 saved 编队，PC 读当前编队 positions 再替换。
3. BattleInfoReduce 依赖 il2cpp_array_length/GetValue/SetValue，缺一即整包放行。
4. Kibo-main 的 PC 版本与手机 1.0.1 是否同构建未知（PC 参考可能对应不同游戏版本）。

关键未决证据：没有出错日志 = 出战那一刻**要么没走到我们覆盖的包类型，要么客户端本地就拒绝了（没发包）**。
下一步若要继续，只需临时加「出站包名枚举」日志（SendMsg 内按类名 LogOnce 一次），点一次出战即可判定；
本轮按用户要求停止，不再改动。

## 14. 2026-12-09 第五轮：找到真正的出站发包入口（抓包脚本线索）

用户提供的 /sdcard/Download/DSH-Go/杀戮光环/ 抓包脚本（协议抓包UI.js / 协议hook.js / 协议dump.js /
协议收发dump.js）给出了关键事实：手机版真正被调用的出站入口是
  Azur.Gameplay.Core.Net.NetManager::SendMessage(CSProtoIDType protoId, IExtensible data,
      OnNetMsgCallback callback, bool isMask, NetChannel channel)   —— 5 参、静态
（SendMessageLua(int protoId, byte[] bytes, bool isMask, bool isLogin, NetChannel channel) 是 Lua 路径，
传的是已序列化 byte[]，不做对象级改写。）
抓包脚本 hook 的正是 SendMessage/SendMessageLua：args[0]=protoId、args[1]=proto 对象。

这解释了之前的日志现象：unlock_skin 持有的 NetManager::SendMsg（2 参私有）hook 永远没命中
（sendHit=0、没有任何出站包日志），所以 PC 的 Packet() 改写从没执行过。

本轮改动（unlock_allheroes.cpp）：
- Bind 里用 class_get_method_from_name(NetManager, "SendMessage", 5) + MethodCode 拿 MethodInfo/函数指针
  （运行时解析，无写死偏移/RVA）；
- 新增 g_send_hook + SendMessageDetour(a0..a4, mi)：enabled 且 created 非空时把 args[1] 交给 HandlePacket
  改写/接管（返回 true 则吞掉不转发，否则原样转发）；带 thread_local 重入保护与异常兜底（异常也吞）；
- SetEnabled 时安装该 hook；probe 增加 send_message mi/fn/hook_installed；
- 临时日志：出站协议类名（LogOnce）与已接管包名，便于验证钩子是否命中。

下一步（待用户验证）：重启游戏→进大世界→点出战，看日志是否出现
「出站包：CSChangeGroupIndex / CSQuickChangeGroup」与「已接管出站包」。

## 最终实现（2026-12-10，已实机验证：多角色编队/切换/伤害/技能均正常）
与 AP-ToolBox 1.8.1 同构，不再依赖 rva 表或硬编码偏移：
1. **角色/满命**：注入他的 make_full_heroes + __ap_constellation（1.8.1 原文），创建与 grade=6 全由他的 Lua 完成。
2. **对象桥**：LuaManager.DoString("return __ap_constellation.packet, __ap_constellation.synced") 取两个
   XLua.LuaFunction；FindMethodSig 返回的是 MethodInfo，必须 MethodCode() 取 methodPointer 后直接函数指针调用
   （用 runtime_invoke 会崩）；SendMsg(NetMsgData.protoData)/SendMessage(proto) hook 里 LuaFunction.Call(object[]{proto})。
3. **Lua 执行线程**：所有 DoString/LuaFunction.Call 只在 LuaManager.Tick 回调里执行；在 DeltaTime/TickGameThread
   直接 DoString 会崩（xLua 上下文不对）。重入用 g_reentry / g_in_lua_call 保护。
4. **编队**：Lua 包装记录意图并把真实 GUID 映射给服务器；本地只在 SyncMyPlayerFormationData 回调里写回
   posData（不写 mainControl，否则切换 2/3 会被改回 1），再 RefreshMyPlayerFormationData+TempDispatchSwitchToFormation(true)。
5. **技能就绪**：hook SkillCDManager.CastSkillCD，对本地受控单位 cast 后调 MakeSkillReady（对应 Glass skill=7）。
6. **伤害**：伤害包保留虚拟 attackUid（客户端把伤害数字挂到虚拟角色），只改 receiveUid。
7. **动态解析**：本功能全部 FindClass/FindMethodSig/FieldOffOf/api::FindField 运行时解析，无 RVA/偏移写死；
   仅 IL2CPP 数组数据区 0x20 属 ABI 固定布局。
8. 最终包：/sdcard/Download/DSH-Go/Kibo-M1/kibo-m1.apk，SHA256 5af338950f85f1b2c223e0acef064fb7128ecc4f74ca62f9e2ecdf76c372ebd8。
