# 三服务器名字库对比报告

生成时间：2026-12-08T12:56:00+0800

## 输入指纹

| build | 覆盖的包 | script.json sha256 | dump.cs sha256 | 类 | 方法 | 字段 | kdb |
| --- | --- | --- | --- | --- | --- | --- | --- |
| cn | com.manjuu.promilia, com.manjuu.promilia.bilibili | f7d45e5f22d5 | f43b025779e6 | 118747 | 1085966 | 289941 | 12.6 MB |
| intl | com.jimi.azurpromilia | c36e342c9c96 | 2734ba57a1b6 | 118730 | 1084963 | 289709 | 12.5 MB |

## cn vs intl

| 集合 | cn | intl | 交集 | 仅 cn | 仅 intl | 覆盖 |
| --- | --- | --- | --- | --- | --- | --- |
| 类 | 118747 | 118730 | 118319 | 428 | 411 | 99.65% |
| 方法(名+argc) | 1045401 | 1044419 | 1042983 | 2418 | 1436 | 99.86% |
| 字段 | 289941 | 289709 | 289020 | 921 | 689 | 99.76% |

仅 cn 有的方法（前 25 个）：<>f__AnonymousType17<__Il2CppFullySharedGenericType>::.ctor(1), <>f__AnonymousType17<__Il2CppFullySharedGenericType>::Equals(1), <>f__AnonymousType17<__Il2CppFullySharedGenericType>::GetHashCode(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType>::ToString(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType>::get_SolarEngine(0), <>f__AnonymousType17<object>::.ctor(1), <>f__AnonymousType17<object>::Equals(1), <>f__AnonymousType17<object>::GetHashCode(0), <>f__AnonymousType17<object>::ToString(0), <>f__AnonymousType17<object>::get_SolarEngine(0), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh::IsEnterReadying(0), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh::TryClearBattleTeamDataAfterTeamLeave(0), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh.<>c__DisplayClass70_0::.ctor(0), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh.<>c__DisplayClass70_0::<UpdateRole>b__0(1), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh.<>c__DisplayClass73_0::.ctor(0), Assets.Scripts.Gameplay.UI.Page.TeamMatch.TeamMatchDataBeh.<>c__DisplayClass73_0::<DeleteRole>b__0(1), Azur.Gameplay.Core.Misc.StringTool::Format<object, int, object, int>(5), Azur.Gameplay.EEP.EEPStore::ClearExpiredRewardConfirmations(0), Azur.Gameplay.EEP.EEPStore::IsRewardConfirming(1), Azur.Gameplay.EEP.EEPStore::MarkRewardConfirmed(1), Azur.Gameplay.Graph.Blueprint.HanyouyouChaseNode::<RegisterPorts>b__13_0(0), Azur.Gameplay.Graph.Blueprint.HanyouyouChaseNode::<RegisterPorts>b__13_1(0), Azur.Gameplay.Graph.Blueprint.PlayableFarmOneStrokeControlLimit::OnStop(0), Azur.Gameplay.Graph.Blueprint.PlayableFarmOneStrokeControlLimit::SetControlLimit(3), Azur.Gameplay.Graph.Blueprint.PlayableSpeedNode::OnStartTimelineEnd(0)

仅 intl 有的方法（前 25 个）：<>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::.ctor(3), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::Equals(1), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::GetHashCode(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::ToString(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::get_AppsFlyer(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::get_Firebase(0), <>f__AnonymousType17<__Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType, __Il2CppFullySharedGenericType>::get_Meta(0), <>f__AnonymousType17<object, object, object>::.ctor(3), <>f__AnonymousType17<object, object, object>::Equals(1), <>f__AnonymousType17<object, object, object>::GetHashCode(0), <>f__AnonymousType17<object, object, object>::ToString(0), <>f__AnonymousType17<object, object, object>::get_AppsFlyer(0), <>f__AnonymousType17<object, object, object>::get_Firebase(0), <>f__AnonymousType17<object, object, object>::get_Meta(0), AnoSdk::AnoGetReportData(0), AnoSdk::AnoGetReportData2(0), AnoSdk::AnoGetReportData4(1), AnoSdk::AnoIoctl(1), AnoSdk::AnoOnRecvSignature(4), AnoSdk::AnoRegistAnoInfoReceiver(1), AnoSdk::AnoSDKDelReportData(1), AnoSdk::AnoSDKDelReportData4(1), AnoSdk::AnoSDKFree(1), AnoSdk::AnoSDKGetReportData(0), AnoSdk::AnoSDKGetReportData2(0)

### 顶层命名空间覆盖（按 cn 方法数排序，前 20）

| 命名空间 | cn | intl | 缺失率 |
| --- | --- | --- | --- |
| System | 512468 | 511929 | 0.1% |
| Lens | 142345 | 142081 | 0.2% |
| Azur | 121503 | 121449 | 0.0% |
| Unity | 61439 | 61439 | 0.0% |
| UnityEngine | 51787 | 51734 | 0.1% |
| Protocal | 29651 | 29629 | 0.1% |
| XLua | 23139 | 23140 | -0.0% |
| Cysharp | 20103 | 20028 | 0.4% |
| Pathfinding | 8268 | 8268 | 0.0% |
| AlibabaCloud | 5670 | 5670 | 0.0% |
| Proxima | 3840 | 3840 | 0.0% |
| MagicaCloth2 | 3649 | 3649 | 0.0% |
| AzurEngine | 3613 | 3613 | 0.0% |
| Gameplay | 3433 | 3434 | -0.0% |
| Runtime | 3330 | 3330 | 0.0% |
| Newtonsoft | 3304 | 3303 | 0.0% |
| CriWare | 2642 | 2642 | 0.0% |
| RenderHeads | 2221 | 2221 | 0.0% |
| Spine | 2218 | 2218 | 0.0% |
| YooAsset | 2050 | 2050 | 0.0% |

### 同名方法的 RVA 是否相同

两服都有的方法里，RVA 相同 0 / 不同 1042983（共 1042983 个同名键）。
- ProtoPoolBase::CheckDefault<uint>(1)：cn rva=309426540   intl rva=309175836
- UnityEngine.Rendering.RenderStateBlock::get_depthState(0)：cn rva=441812336   intl rva=441355412
- Cysharp.Threading.Tasks.Triggers.AsyncInitializePotentialDragTrigger::GetOnInitializePotentialDragAsyncHandler(1)：cn rva=435751308   intl rva=435297052

=> 名字可以一样，RVA 必须按包各自查表（所以 kdb 按包分发，不能混用）。

完整缺失清单：missing-cn-in-intl.txt（2418 条）、missing-intl-in-cn.txt（1436 条）

## 结论：同一套名字能否通吃三服

- 三个包只需要 **2 套构建**：cn 一套（官服 + B 服 dump 逐字节相同，共 2 个包），intl 一套；包到构建的映射见 build/name-db/packages.json。
- **一套代码可以通吃**：业务代码只写名字，运行期按包名查映射表选 kdb；同名方法在 cn / intl 的 RVA 不同（见上一节），所以必须按构建查表。
- 名字缺失只影响该构建：查表返回 None -> 功能自动跳过（不 hook、不崩）。fallback 最多两级：先按包名->构建选库，查不到再可选别名表（人工维护）。
- 缺名字的处理顺序：① 查表失败返回 None，功能自动跳过（不上 hook，不崩）；② 需要等价改名时手工维护 alias 表（docs/name-db.md 的 alias 段）；③ 长期由运行期元数据解析兜底。

## B 服（com.manjuu.promilia.bilibili）

B 服目录里 script.json / dump.cs / il2cpp.h 都存在，且与官服逐字节相同（sha256 见上表），因此**不需要单独生成名字库**：cn 构建同时服务官服和 B 服，映射写在 build/name-db/packages.json。

若将来 B 服换包、真的缺 script.json，按顺序处理：

1. 从 B 服 APK 取 libil2cpp.so + global-metadata.dat，用 Il2CppDumper 重跑，生成 script.json + dump.cs + il2cpp.h（DummyDll 只是它的副产品，单独无法反推 script.json）。
2. 只要 dump.cs 也能出库：python3 tools/bdb/dbgen.py build --build bili --from-dumpcs。退化模式的方法 RVA 来自 dump.cs 的 RVA 注释行和 GenericInstMethod 块，覆盖率和静态/虚函数标志略低，泛型实例化的 argc 只能从泛型定义推断。
3. 退化模式产物 meta.json 里 mode 会写成 dump.cs only，运行期可以据此提示名字库已降级。

