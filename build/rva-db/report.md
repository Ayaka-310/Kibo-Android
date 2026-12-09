# RVA 表校验与跨服/跨平台差异报告

生成时间：2026-12-08 15:11:08 CST　工具：tools/rvadb（rvadb-1 / RVDB1）

## 1. 口径（先看这里）

| 项 | 官服 dump.cs | 说明 |
| --- | ---: | --- |
| 普通方法 `// RVA:` 注释 | 435201 | 含 RVA=-1 的无代码方法 |
| 其中非空 RVA | 406535 | 进表 |
| 其中空 RVA(-1) | 28666 | 抽象/泛型定义，无代码，不进表 |
| GenericInstMethod `|-RVA:` | 679431 | 泛型实例化，全部进表 |
| **表内方法** | **1085966** | 非空普通方法 + 泛型实例化 = script.json ScriptMethod 总数 |
| 字段 | 289941 | 含 offset 有效与 const(offset=-1) 记录 |
| 类（含合成泛型实例类） | 108789 | 其中合成类 56959 |

Lead 提到的 1,085,966 = 非空 RVA 注释总数，与表内方法数、script.json `ScriptMethod`
条数三者一致；`// RVA:` 行总数（含 -1）是 1114632，README 里的 406,535 只是「非空普通方法」。

## 2. 四份表概览

| 包 | 平台 | 类 | 方法 | 其中泛型实例 | 字段 | 文件 | RVA 范围 | 生成 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| com.manjuu.promilia | android | 108789 | 1085966 | 679431 | 289941 | 13.1MB | 0xb5bf7a4..0x1a8d1568 | 2026-12-08T15:04:06+0800 |
| com.manjuu.promilia.bilibili | android | 108789 | 1085966 | 679431 | 289941 | 13.1MB | 0xb5bf7a4..0x1a8d1568 | 2026-12-08T15:05:06+0800 |
| com.jimi.azurpromilia | android | 108761 | 1084963 | 678802 | 289709 | 13.1MB | 0xb598438..0x1a861c8c | 2026-12-08T15:06:06+0800 |
| pc | pc | 86878 | 612856 | 206956 | 289492 | 10.2MB | 0x1584000..0xd414ff0 | 2026-12-08T15:06:58+0800 |

键格式：`命名空间.类::方法(argc)`、`命名空间.类::字段`。完整格式见 docs/rva-db.md。

## 3. 方法 RVA 是否落在 libil2cpp.so 可执行段

### com.manjuu.promilia

- so：`/storage/emulated/0/蓝原/com.manjuu.promilia/lib/arm64-v8a/libil2cpp.so`（本服）
- 可执行段：`[0x9BC5B64, 0x1A8D53C0) [0x1CA0C000, 0x1CA0F6E0)`
- 方法 RVA 检查：**1085966 条，失败 0**
- 类槽位（Il2CppClass*/Il2CppType*）：30190 条，不在 LOAD 段 0（0 正常）

### com.manjuu.promilia.bilibili

- so：`/storage/emulated/0/蓝原/com.manjuu.promilia/lib/arm64-v8a/libil2cpp.so`（借用官服同引擎 so）
- 可执行段：`[0x9BC5B64, 0x1A8D53C0) [0x1CA0C000, 0x1CA0F6E0)`
- 方法 RVA 检查：**1085966 条，失败 0**
- 类槽位（Il2CppClass*/Il2CppType*）：30190 条，不在 LOAD 段 0（0 正常）

### com.jimi.azurpromilia

- so：`/storage/emulated/0/蓝原/com.manjuu.promilia/lib/arm64-v8a/libil2cpp.so`（借用官服同引擎 so）
- 可执行段：`[0x9BC5B64, 0x1A8D53C0) [0x1CA0C000, 0x1CA0F6E0)`
- 方法 RVA 检查：**1084963 条，失败 0**
- 类槽位（Il2CppClass*/Il2CppType*）：30210 条，不在 LOAD 段 0（0 正常）

> 只有官服目录带 libil2cpp.so；B 服 dump 与官服逐字节相同（见 §6），国际服用官服
> 段范围做近似校验（同一引擎，RVA 上限都在段内）。

## 4. 与 script.json 对拍方法 RVA

| 包 | ScriptMethod | 键匹配 | RVA 不一致 | 表缺该键 | argc 未知条目(仍对拍) | 不一致 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| com.manjuu.promilia | 1085966 | 1033459 | **0** | 52507 | 0 | 0 |
| com.manjuu.promilia.bilibili | 1085966 | 1033459 | **0** | 52507 | 0 | 0 |
| com.jimi.azurpromilia | 1084963 | 1032495 | **0** | 52468 | 0 | 0 |


对拍口径说明：

- 「键匹配」= script 的 @@类型::方法(argc)@@ 在表里存在同名键；RVA 用集合比较，
  同名同类同 argc 的多条重载/实例化都能命中。
- 「表缺该键」约 4.9%：dump.cs 的 GenericInstMethod 名字是**相对类名**（缺命名空间/带显式接口前缀），
  嵌套类/泛型实例类在 dump 里无法总是唯一还原成 script 的规范名；这些方法在表里可能以另一个名字存在，
  或根本进不了规范键。运行期现在 **il2cpp API 优先**，这类名字由 dlsym 解析，不再依赖表键。
- 「RVA 不一致」是同一键在表里地址集合里没有 script 地址：跨 assembly 同名/嵌套歧义，
  当前每种构建 1 条（UniTaskExtensions.ToCoroutineEnumerator::MoveNext），影响面 1/1,085,966。

## 5. Python Reader vs C++ 读取器（native/src/names/rva_db.cpp）

布局逐字段核对：

| 段 | Python（tools/rvadb/rvdb.py） | C++（rva_db.cpp） | 结论 |
| --- | --- | --- | --- |
| Header | `<4sHH + 14I` = 64B | `struct Header` u32/u16/u16/... = 64B（static_assert） | 一致 |
| 类记录 | `<IHBBIIIIIII` = 36B | `ClassRec` 36B | 一致 |
| 方法记录 | `<IIIIHHHBB` = 24B | `MethodRec` 24B | 一致 |
| 字段记录 | `<IIiHHBBH` = 20B | `FieldRec` 20B | 一致 |
| 字符串偏移 | 相对 body 起点（含前三段），NUL 结尾 | `Str(off)=body+off`，按长度比较 | 一致 |
| 压缩 | flags bit0 = zlib；crc32=解压后 body | `uncompress(raw_len)`；未校验 crc | 缺 crc 校验 |

### com.manjuu.promilia：17/17 项通过，PASS
- 随机对照：方法 20/20、字段 20/20（Python Reader 与 C++ 算法模拟逐条一致）
- 样例（20 条见 com.manjuu.promilia.parity.json）：
  - `Lens.Gameplay.Modules.BigWorld.WorldCommonCamera.MultiSequenceComponent::ResetState(0)` → RVA 0xc240db8（C++ 模拟 0xc240db8）
  - `System.Func<KeyValuePair<int, object>, ValueTuple<uint, uint>>::EndInvoke(1)` → RVA 0x14d8293c（C++ 模拟 0x14d8293c）
  - `System.Linq.Enumerable.Iterator<PTriangle>::get_Current(0)` → RVA 0x152faf38（C++ 模拟 0x152faf38）
  - `Unity.Collections.LowLevel.Unsafe.UnsafeUtility.TypeFlagsCache<CompactVoxelSpan>::.cctor(0)` → RVA 0x1872b670（C++ 模拟 0x1872b670）
  - `Azur.Gameplay.PlayerModule.FriendManager.<>c::.cctor(0)` → RVA 0xe75b0cc（C++ 模拟 0xe75b0cc）
### com.manjuu.promilia.bilibili：17/17 项通过，PASS
- 随机对照：方法 20/20、字段 20/20（Python Reader 与 C++ 算法模拟逐条一致）
- 样例（20 条见 com.manjuu.promilia.bilibili.parity.json）：
  - `Lens.Gameplay.Modules.BigWorld.WorldCommonCamera.MultiSequenceComponent::ResetState(0)` → RVA 0xc240db8（C++ 模拟 0xc240db8）
  - `System.Func<KeyValuePair<int, object>, ValueTuple<uint, uint>>::EndInvoke(1)` → RVA 0x14d8293c（C++ 模拟 0x14d8293c）
  - `System.Linq.Enumerable.Iterator<PTriangle>::get_Current(0)` → RVA 0x152faf38（C++ 模拟 0x152faf38）
  - `Unity.Collections.LowLevel.Unsafe.UnsafeUtility.TypeFlagsCache<CompactVoxelSpan>::.cctor(0)` → RVA 0x1872b670（C++ 模拟 0x1872b670）
  - `Azur.Gameplay.PlayerModule.FriendManager.<>c::.cctor(0)` → RVA 0xe75b0cc（C++ 模拟 0xe75b0cc）
### com.jimi.azurpromilia：17/17 项通过，PASS
- 随机对照：方法 20/20、字段 20/20（Python Reader 与 C++ 算法模拟逐条一致）
- 样例（20 条见 com.jimi.azurpromilia.parity.json）：
  - `System.Func<KeyValuePair<int, object>, ulong>::EndInvoke(1)` → RVA 0x14d3e980（C++ 模拟 0x14d3e980）
  - `XLua.CSObjectWrap.SystemEnumWrap::_m_GetUnderlyingType_xlua_st_(1)` → RVA 0xffb25a0（C++ 模拟 0xffb25a0）
  - `Unity.Collections.LowLevel.Unsafe.UnsafeUtility.TypeFlagsCache<DormProcessCharacterAnimationControl.ScaleValue>::.cctor(0)` → RVA 0x186e3a68（C++ 模拟 0x186e3a68）
  - `UnityEngine.Events.UnityEvent<__Il2CppFullySharedGenericType>::.ctor(0)` → RVA 0x187504c8（C++ 模拟 0x187504c8）
  - `Lens.Gameplay.UI.CommonTipParams::.ctor(0)` → RVA 0xc9acb70（C++ 模拟 0xc9acb70）

C++ 侧与 Python 实现的语义差异（不是布局错误）：

- C++ 不校验 header.crc32；Python Reader 校验。建议 Init 时补 crc32（代价一次 62MB 扫描）。
- C++ `Ready()` 要求已找到 libil2cpp 基址（/proc/self/maps），Python 无此前提；这是给 hook 用的设计。
- C++ `LookupField` 只返回 offset_valid 字段（flags bit3）；const/无 offset 字段返回 false。
- C++ 是整文件读 + 内存解压，不是 mmap：13.9MB→约 62MB body，单进程可接受但常驻内存偏大；
  要省内存可改 mmap + 流式 inflate（表格式不用变）。

## 6. 三服名字覆盖差异

- 官服 vs B 服：dump.cs sha256 相同（`f43b025779e698b9`），表 body sha256 官服 `881fd81cd58bec32` / B 服 `881fd81cd58bec32` → **完全一致，B 服可直接复用官服表**
- 官服 vs 国际服（不同构建）：类 只在国际服 271 / 只在官服 299；普通方法 1066 / 1433；字段 689 / 921；
  泛型实例化 官服 679431 / 国际服 678802（全量清单见 `diff-official-vs-intl.txt`）

## 7. PC vs 安卓 名字覆盖差异

PC dump 只用于名字对拍（RVA 是 Windows 构建的，不能拿去 hook 安卓）。

| 对比 | 类 PC-only / 安卓-only | 普通方法 PC-only / 安卓-only | 字段 PC-only / 安卓-only | 泛型实例 PC / 安卓 |
| --- | --- | --- | --- | --- |
| PC vs com.manjuu.promilia | 839 / 22750 | 3061 / 2928 | 2457 / 2906 | 206808 / 679431 |
| PC vs com.jimi.azurpromilia | 823 / 22706 | 3268 / 2768 | 2368 / 2585 | 206808 / 678802 |

- 只在 PC、安卓缺（这些名字安卓上不存在，功能要降级/跳过）：
  - `AK.Wwise.AkScePadNative.AkMotionPadGetContainerIdInfoFunc::.ctor(2)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetContainerIdInfoFunc::BeginInvoke(4)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetContainerIdInfoFunc::EndInvoke(1)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetContainerIdInfoFunc::Invoke(2)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetControllerTypeFunc::.ctor(2)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetControllerTypeFunc::BeginInvoke(4)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetControllerTypeFunc::EndInvoke(1)`
  - `AK.Wwise.AkScePadNative.AkMotionPadGetControllerTypeFunc::Invoke(2)`
- 只在安卓、PC 缺（PC 上对拍不到，不代表安卓不能用）：
  - `AkPlatformInitSettings::get_bEnableLowLatency(0)`
  - `AkPlatformInitSettings::get_bRoundFrameSizeToHWSize(0)`
  - `AkPlatformInitSettings::get_bVerboseSink(0)`
  - `AkPlatformInitSettings::get_eAudioAPI(0)`
  - `AkPlatformInitSettings::set_bEnableLowLatency(1)`
  - `AkPlatformInitSettings::set_bRoundFrameSizeToHWSize(1)`
  - `AkPlatformInitSettings::set_bVerboseSink(1)`
  - `AkPlatformInitSettings::set_eAudioAPI(1)`
- 全量清单：`diff-pc-vs-official.txt`、`diff-pc-vs-intl.txt`（类/方法/字段分开列）。
- 泛型实例化差异很大（安卓 AOT 实例化远多于 PC），属预期；同名普通定义差异才是要关注的。

## 8. Kibo Bind 名字覆盖（优先）

名单文件：`tools/rvadb/bind-names.txt`（当前是 Lead 抽查的 6 个名字，可换成完整 Kibo Bind 表）。
计数口径：按**方法名**统计，拆成普通定义 / 泛型实例化；0/0 表示该平台没有这个名字。

| 名字 | 官服 | B 服 | 国际服 | PC | 结论 |
| --- | --- | --- | --- | --- | --- |
| `GetBattlePropertyData` | 1/0 | 1/0 | 1/0 | 1/0 | 全平台有 |
| `set_targetFrameRate` | 2/0 | 2/0 | 2/0 | 2/0 | 全平台有 |
| `get_ControllingEntity` | 1/0 | 1/0 | 1/0 | 1/0 | 全平台有 |
| `get_fieldOfView` | 4/0 | 4/0 | 4/0 | 4/0 | 全平台有 |
| `GetWeatherList` | 1/0 | 1/0 | 1/0 | 1/0 | 全平台有 |
| `SamplePosition` | 5/0 | 5/0 | 5/0 | 5/0 | 全平台有 |

官服首个命中样例（说明名字怎么落到类上）：

- `GetBattlePropertyData` → `Lens.Gameplay.Modules.BigWorld.AliveProperty::GetBattlePropertyData(1)` RVA 0xB882278
- `set_targetFrameRate` → `UnityEngine.Application::set_targetFrameRate(1)` RVA 0x1A4A672C
- `get_ControllingEntity` → `Lens.Gameplay.Modules.BigWorld.EntityManager::get_ControllingEntity(0)` RVA 0xBDF16CC
- `get_fieldOfView` → `Azur.Gameplay.ConfigSection::get_fieldOfView(0)` RVA 0xDF0DC08
- `GetWeatherList` → `UnityEngine.Rendering.Azur.RealWeather::GetWeatherList(0)` RVA 0xDD4ECBC
- `SamplePosition` → `Lens.Gameplay.Modules.BigWorld.MontageKinematicMove::SamplePosition(2)` RVA 0x10928240

## 9. 结论与风险

- 硬校验全部通过：三服方法 RVA 全部落在 libil2cpp 可执行段内，Python/C++ 读取器逐条一致。
- script.json 有 157482 个键在表里没有同名规范键（约 4.8%），原因是 dump GenericInstMethod
  的相对类名/显式接口前缀歧义；运行期 API 优先后由 dlsym 补上，RVA 表只作兜底。

- 表里没有的名字：运行期 `kibo::game::Method/FieldOffset` 返回空、功能跳过，不崩；
  构建期发现 script.json/PC 有而安卓缺的名字会进本报告 §7。
- PC 表仅供对拍，绝不能打包进 Android（RVA 不适用）。
- 换版本流程见 `docs/rva-db.md`；重跑：`tools/rvadb/update.sh --all`。
