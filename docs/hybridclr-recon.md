# 蓝色星原：旅谣 1.0.1 热更方案取证（HybridCLR / DHE / Hotfix）

> 目标：回答「原生模块里怎样拿到业务逻辑程序集（Assembly-CSharp / Lens.*）里的类、方法、字段」。
> 本报告为**只读调查**：没有修改 native 源码/构建脚本，没有删除任何文件。
> 取证对象：`com.manjuu.promilia` 1.0.1（用户提供的 CS/DLL/dump/lib 目录）+ 之前会话在
> `com.jimi.azurpromilia` 1.0.0 上抓到的运行时程序集表（同架构，仅渠道差）。

---

## 0. 结论速览

1. **热更方案 = HybridCLR 官方「差分混合执行 DHE（Differential Hybrid Execution）」+ 自研「热修复 Hotfix」两层**，
   不是 xLua 注入 C#，也不是自研 Assembly 加载器（xLua 只负责 UI/玩法脚本，见 `LUA/`）。
2. 5 个业务程序集 **Assembly-CSharp / AzurProto / AzurFramework / AzurLoader / ThirdPart 是 DHE 热更程序集**：
   它们在 AOT 元数据里**占着 image 槽位**（所以 dump.cs 有它们、有 1,085,966 条方法 RVA），
   但**启动时不会被实例化进 domain**；要等启动状态机 `FsmInitGameDll` 从 YooAsset raw 包读出
   dll + `.mv.bytes`，调 `Azur.AssemblyHotfixUtil.LoadDifferentialHybridAssemblyFromPackage()` 之后，
   才会把它们的 `Il2CppImage` **追加**注册进 `il2cpp_domain_get_assemblies()`。
3. 之前「枚举到 170 个程序集 / 22358 个类、没有 Assembly-CSharp」不是 il2cpp 坏了，而是**枚举发生在 DHE 加载之前**：
   jimi 1.0.0 实测「DHE 加载前 = 172 个 image / 22394 类」= 纯 AOT 部分，和你看到的 170/22358 完全对得上
   （差 2 个 image、36 个类 = 官服/B 服/Firebase 的渠道差）。
4. **直接根因在模块代码**：`native/src/names/il2cpp_api.cpp` 的 `BuildImagesOnce()` 是**一次性**的
   （`g_images_tried` 置位后永不重建）。第一次构建若早于 DHE 加载，业务 image 就永远进不了 `g_images`，
   之后所有 `FindClass("Lens.*")` 永久 miss。
5. 拿到 image 之后，**常规 il2cpp API 全部可用**：`class_from_name` / `class_get_method_from_name` /
   `class_get_field_from_name` + `field_get_offset` / `runtime_invoke`。
   但 DHE 里被 Hotfix 打过补丁的方法跑的是**解释器**，调用必须走 `il2cpp_runtime_invoke`，
   不要用 dump 里的 RVA 直接跳（那是 AOT 旧实现）。
6. HybridCLR 的 C 入口（`LoadMetadataForAOTAssembly` / `LoadDifferentialHybridAssemblyWithDHAO` …）
   **没有导出到 dynsym**（241 个 `il2cpp_*` 里没有，dlsym 拿不到）；但 `HybridCLR.RuntimeApi`
   （HybridCLR.Runtime.dll 是 AOT image）可以用 `runtime_invoke` 调。

---

## 1. 取证 A：CS / DLL 目录与热更方案身份

### 1.1 目录结构

| 路径 | 内容 |
| --- | --- |
| `CS/Assembly-CSharp/`（596 个包目录） | 从 **Assembly-CSharp.dll** 反编译：`Lens.*`、`Azur.Gameplay.*`、`Azur.HybridCLR.*`、`XLua.*` |
| `CS/AzurFramework/`、`CS/AzurLoader/`、`CS/AzurProto/`、`CS/ThirdPart/` | 另外 4 个业务程序集的反编译 |
| `DLL/` | 5 个**带真实 IL 方法体**的 DLL（见 1.2） |
| `DummyDll/`（176 个） | Il2CppDumper 的 dummy（含 `HybridCLR.Runtime.dll`，说明它被 AOT 编进 libil2cpp） |
| `LUA/` | xLua 脚本（`launcher.lua`、`hotupdate.lua`、`modules/`…），调 `CS.Lens.Framework.Managers.HotUpdateManager` —— 资源/脚本热更，与程序集加载无关 |
| `dump.cs` / `script.json` / `il2cpp.h` / `stringliteral.json` | 静态 dump（175 个 image，含业务程序集 + `__Generated`） |

**程序集名**：就是原始 5 个名字（`Assembly-CSharp.dll`、`AzurProto.dll`、`AzurFramework.dll`、`AzurLoader.dll`、`ThirdPart.dll`），
热更**没有改名**。`Lens.*` 类型全部在 `Assembly-CSharp.dll` 里。

### 1.2 HybridCLR 关键词命中（`strings Assembly-CSharp.dll`）

```
Azur.HybridCLR.HybridCLRHotfixLoader / HybridCLRHotfixPaths / HybridCLRHotfixAttribute
Assets\Scripts\Framework\HybridCLRHotfix\HybridCLRHotfixLoader.cs / .HybridCLRHotfixAttribute.cs / .CsHotfix.cs
HybridCLR.Runtime        RuntimeApi
```
> 注：`LoadMetadataForAOTAssembly` 的**调用点**不在这 5 个程序集里（在 `HybridCLR.Runtime.dll` 内），
> 但 `stringliteral.json` 与 libil2cpp `.rodata` 都能找到它（见第 3 节）。

### 1.3 关键代码（证明是「DHE + Hotfix」两层）

**第一层 DHE（谁把业务程序集塞进 domain）**
`CS/AzurLoader/Lens.Gameplay.Managers/FsmInitGameDll.cs:79-87`：

```csharp
private async UniTask ProcessHotfixAssemblies()
{
    string[] gameDependencies = AssemblyHotfixUtil.Assembly.GameDependencies;
    for (int i = 0; i < gameDependencies.Length; i++)
        await AssemblyHotfixUtil.LoadDifferentialHybridAssemblyFromPackage(gameDependencies[i]);
    await AssemblyHotfixUtil.LoadDifferentialHybridAssemblyFromPackage(AssemblyHotfixUtil.Assembly.AzurGame);
}
```

`AssemblyHotfixUtil` 本体在 **AzurShell.dll（AOT）**（dump.cs TypeDefIndex 43763-43767，RVA 0x11175D48+）：

```text
Azur.AssemblyHotfixUtil
  bool  IsHotfixEnabled(EPlayMode)
  UniTask<bool> LoadDifferentialHybridAssemblyFromPackage(string assName)
  bool  LoadDifferentialHybridAssemblyWithBytes(string assName, byte[] dllBytes,
                byte[] currentMetaVersionBytes, byte[] originalMetaVersionBytes)
Azur.AssemblyHotfixUtil.Assembly  // AzurShell / YooAsset / UniTaskYooAsset / AzurLoader /
                                  // AzurProto / AzurFramework / ThirdPart / AzurGame(=Assembly-CSharp)
Azur.AssemblyHotfixUtil.Path      // AOTDllPath / HotfixDllPath / HotfixDllPathPC
```

异步状态机里明确持有 **`RawFileHandle <dllHandle>` + `RawFileHandle <mvHandle>`**（YooAsset raw 文件），
即 dll 与 `.mv.bytes`（meta version）都从 YooAsset raw 包里读。

**第二层 Hotfix（补丁方法）**
`CS/Assembly-CSharp/Azur.HybridCLR/HybridCLRHotfixLoader.cs`：

```csharp
public static void ApplyHotfix(string targetAssemblyName, string hotfixTypeFullName, IReadOnlyList<HotfixMethod> methods)
    => RuntimeApi.HotfixAssembly(targetAssemblyName, LoadPatchDllBytes(targetAssemblyName), types);

public static void ApplyHotfixFromResolvedPackage()
    => RuntimeApi.HotfixAssemblies(HotfixManifest.LoadFrom(manifestXml, assemblyBytesProvider));
```
`CS/Assembly-CSharp/CsHotfix.cs` → `HybridCLRHotfixLoader.ApplyHotfixFromResolvedPackage()`；
`HybridCLRHotfixAttribute` 标注可被补丁的构造/方法。
找包顺序：`persistentDataPath/…/hotfix_manifest.xml` → StreamingAssets → UWR。

### 1.4 结论

- `Azur.HybridCLR` 命名空间 + `RuntimeApi.HotfixAssembly(s)` + `HotfixManifest` + `AssemblyHotfixUtil`
  = **HybridCLR 魔改版（官方 DHE + 官方/魔改 Hotfix 运行时）**，不是 xLua C# 注入，也不是自己写的 Assembly 加载。
- 业务类的「类/方法/字段」在 **DHE image** 里是完整可用的（DHE 保留完整 dll 元数据，只对「有差异的方法」转解释执行）。

---

## 2. 取证 B：热更产物与磁盘位置

### 2.1 现场可读的产物（`/storage/emulated/0/蓝原/com.manjuu.promilia/`）

| 文件 | 大小 | 首字节 | 备注 |
| --- | ---: | --- | --- |
| `DLL/Assembly-CSharp.dll` | 43,048,960 | `4D 5A`（MZ，真实 IL） | 27,787 类型 / 229,456 方法 / 224,440 有体 |
| `DLL/AzurProto.dll` | 2,331,136 | `4D 5A` | 2,134 类型 / 30,225 方法 |
| `DLL/AzurFramework.dll` | 179,712 | `4D 5A` | 146 类型 / 1,396 方法 |
| `DLL/AzurLoader.dll` | 142,336 | `4D 5A` | 127 类型 / 617 方法 |
| `DLL/ThirdPart.dll` | 9,728 | `4D 5A` | 25 类型 / 65 方法 |

来源：**APK 内 `assets/.res/raw_base_package/*.r`（YooAsset raw 包，CDPH 容器）**，
由之前会话 `/sdcard/Download/DSH-Go/HybridCLR-restored/` 静态还原（README 有完整方法：
CLI 元数据按 256 字节分块解码、TypeDef 行 16 操作变换、IL 按 16 字节分块变换），5 个 DLL 全部通过 Cecil 校验。

### 2.2 DHE 的「meta version」文件（关键，DHE 必需）

APK 内 `assets/OriginalMetaVersions/`（早期扫描记录，文件本身不在本机）：

| 文件 | 大小 |
| --- | ---: |
| `Assembly-CSharp.mv.bytes` | 2,057,964 |
| `AzurProto.mv.bytes` | 258,892 |
| `AzurFramework.mv.bytes` | 12,356 |
| `AzurLoader.mv.bytes` | 5,972 |
| `ThirdPart.mv.bytes` | 740 |

对应字符串字面量：`"/OriginalMetaVersions/"`、`".mv.bytes"`。
DHE 运行时需要 `dllBytes + currentMetaVersionBytes + originalMetaVersionBytes`，
libil2cpp 里还有 `originalMetaVersionData is null` 的错误串 —— 说明这 3 份缺一不可。

### 2.3 运行时路径（由代码 + 字符串字面量确定）

| 用途 | 路径 | 依据 |
| --- | --- | --- |
| Hotfix 补丁包（包内 StreamingAssets） | `assets/CodeRes/HybridCLR/HotfixDlls/hotfix_manifest.xml` + `*.dll` | 字面量 `CodeRes/HybridCLR/HotfixDlls`、`hotfix_manifest.xml`、`HybridCLRHotfixPaths.BundledPatchDllPath` |
| Hotfix 补丁包（真机可写，优先） | `{persistentDataPath}/CodeRes/HybridCLR/HotfixDlls/hotfix_manifest.xml` + `*.dll` | `WritableOverridePatchDllPath`（`persistentDataPath` + 相对目录） |
| 补充元数据（AOT dll 的 metadata，给 `LoadMetadataForAOTAssembly` 用） | `CodeRes/HybridCLR/AOTDlls` | 字面量 `CodeRes/HybridCLR/AOTDlls` + `AssemblyHotfixUtil.Path.AOTDllPath` |
| DHE 程序集 dll / mv（内置） | `assets/.res/raw_base_package/*.r`、`assets/OriginalMetaVersions/*.mv.bytes` | 上面 2.1/2.2 + `raw_base_package` 字面量 |
| DHE 程序集 dll / mv（热更后） | YooAsset 沙盒（`RawFileHandle` / `LoadRawFileAsync`，根在 `persistentDataPath`） | 状态机字段 `RawFileHandle`、字面量 `.yoo`/`yoo`/`raw_base_package` |

`Application.persistentDataPath`（Android）= `/storage/emulated/0/Android/data/com.manjuu.promilia/files`。
游戏**没有**把热更产物放 `/data/data/com.manjuu.promilia/files`（Unity 在 Android 上 persistentDataPath 是外置卡目录；
`/data/data/` 下只有 `shared_prefs`、`code_cache` 这类）。

> **实测限制（如实记录）**：本机是 proot，无真实 root：
> `ls /data/data` → `No such file or directory`；`ls /sdcard/Android/data` → `Permission denied`（scoped storage）。
> 因此上面是**代码/字面量取证**，不是目录实测。模块内验证请打印
> `Application.persistentDataPath` 与 `streamingAssetsPath`，再拼 `CodeRes/HybridCLR/HotfixDlls` 判断是否存在。
> 全盘扫描补充：`/sdcard`（6 层）+ `/storage/emulated/0` 内**没有**任何 `hotfix_manifest.xml`、
> `*.mv.bytes`、`Hotfix.dll`、`CodeRes/`、`raw_base_package/` 的副本 —— 这些只存在于 APK 内，
> 用户提供的 `蓝原/` 只有反编译产物与 dump。
>
> 另外：早期对 APK assets 的扫描只命中了 `OriginalMetaVersions/`、`raw_base_package/`、`globalgamemanagers.assets`、
> `ScriptingAssemblies.json`，**没有命中 `CodeRes/HybridCLR/HotfixDlls/`**（APK 已不在本机，无法复核）。
> 最省事的判定：在运行时读静态字段 `AssemblyHotfixUtil.Path.HotfixDllPath`（见 5.3），不要猜。

---

## 3. 取证 C：libil2cpp 里的 HybridCLR 入口

### 3.1 磁盘 libil2cpp.so（477MB，条纹壳）仍然可静态读的部分

ELF 分区（脚本解析 → `.shstrtab`）：

| section | offset | size | 说明 |
| --- | --- | ---: | --- |
| `.dynsym` | 0x1c765790 | 0xfe58（2,713 条） | 磁盘版名字映射是乱的（docs/il2cpp-api.md 已证） |
| `.dynstr` | 0x4270b48 | 0x1bd54（114,004B） | **明文**，含 241 个 `il2cpp_*` 名字 |
| `.rodata` | 0x46e0740 | 0x1bd3fd3（29MB） | **明文**，含 C# 方法名表、错误串、日志串 |
| `.text` | 0x9bc1b64 | 0x19f9c40 | 壳/桩 |
| `il2cpp` | 0xb5bb7a4 | 0xf313648（255MB） | 生成代码 + 元数据 blob（dump 的 RVA 都落在这里） |

### 3.2 `.rodata` 里命中的 HybridCLR 入口（`0x46e0740 + delta`）

```text
0x3ea56  HybridCLR.RuntimeApi::PreJitClass(System.Type)
0x3ea85  HybridCLR.RuntimeApi::LoadDifferentialHybridAssemblyWithMetaVersionImpl(Byte[],Byte[],Byte[],Byte[])
0x39e22a HybridCLR.RuntimeApi::LoadDifferentialHybridAssemblyWithDHAOImpl(Byte[],Byte[],Byte[])
0x3806ea HybridCLR.RuntimeApi::LoadOriginalDifferentialHybridAssembly(System.String)
0x7a1c0  HybridCLR.RuntimeApi::LoadMetadataForAOTAssembly(Byte[],HybridCLR.HomologousImageMode)
0x28f387 HybridCLR.RuntimeApi::HotfixAssembly(System.Reflection.Assembly,System.Byte[],System.Int32[])
0xd12f0  [Assembly::LoadDifferentialHybridAssembly] exceed max image index
0x12b23d assembly:%s is loaded by RuntimeApi::LoadOriginalDifferentialHybridAssembly, it can't reference ...
0x20458  HotfixAssembly load failed. %d
0x10da44 HotfixAssembly assembly name not match. targetAssembly:%s hotfixAssembly:%s
0x1fb203 HotfixAssembly only support interpreter image or DHE image.
0x39d68e originalMetaVersionData is null
0x96f07  InterpreterImage::AllocImageIndex failed
0x10d99f InterpreterImage::GetClassFromToken token:%u class not exists
```

结论：
- 这是 **HybridCLR（含 DHE）**的运行时，且带 **Hotfix** 分支（`HotfixAssembly` 只接受
  interpreter image / DHE image —— 即只给热更程序集打补丁）。
- 这些是 **AOT 编进 libil2cpp 的托管方法名**，不是导出符号。

### 3.3 导出表里没有 HybridCLR 入口

- `.dynstr` 里 241 个 `il2cpp_*`（与你模块拿到的 241 一致），**没有** `LoadMetadataForAOTAssembly`、
  `LoadDifferentialHybridAssembly*`、`Hotfix*`（搜 `Hybrid` 只命中 `ELF_HOOK_BRIDGE_LoadMetadataFile` /
  `ELF_HOOK_LoadMetadataFile`，那是壳的钩子）。
- 原因：`DllImport("__Internal")` 在 IL2CPP 里是**链接期直调**，不进 dynsym；所以
  **dlsym / 内存 ELF 解析都拿不到这些 C 函数**，也不需要拿。
- 需要的话只能：`il2cpp_class_from_name(image=HybridCLR.Runtime.dll, "HybridCLR", "RuntimeApi")`
  → `class_get_method_from_name("LoadMetadataForAOTAssembly", 2)` → `runtime_invoke`（见 5.3）。

> 补充：这 241 个导出里**有** `il2cpp_domain_assembly_open`（std API，标准集里通常都有），
> 也有 `image_get_class` / `class_get_fields` / `runtime_invoke` / `field_get_value` 等 —— 见 5.2。

---

## 4. 取证 D：运行时程序集表到底长什么样（这是解开 170/22358 的钥匙）

数据：`/sdcard/Download/DSH-Go/HybridCLR-restored/runtime-jimi-1.0.0-assemblies.json`
（之前会话在 `com.jimi.azurpromilia` 1.0.0 上用本模块 API 抓的：`name / image / classCount`）。

### 4.1 结构

- 共 **177** 项，合计 **52,621** 类。
- **前 172 项**：`Il2CppImage` 地址从 `0x74b8319180` 起、基本每 0x50 一个（连续池），合计 **22,394 类**。
- **末 5 项**：地址在另一块（`0x741ce03590` 起），即 **DHE 加载后才追加**的 image：

| 名称 | image 指针 | classCount |
| --- | --- | ---: |
| AzurLoader.dll | 0x741ce03590 | 128 |
| AzurProto.dll | 0x741ce036d0 | 2,134 |
| AzurFramework.dll | 0x741ce037f0 | 146 |
| **Assembly-CSharp.dll** | **0x741ce03910** | **27,794** |
| ThirdPart.dll | 0x741ce03a30 | 25 |

### 4.2 「170 / 22358」的完整解释

- 22,394（jimi 1.0.0 的纯 AOT 类数）− 渠道差 36 ≈ **22,358**（你看到的数），
  image 数 172 − 2 ≈ **170**（官服 `AntiCheatExpert` vs 国际服 3 个 `Firebase.*` 的差异）。
- 也就是说：**你那次枚举 = DHE 5 个程序集还没加载的「AOT-only」快照**，不是元数据没有它们。

### 4.3 更硬的证据：AOT image 池里给它们留了「洞」

前 172 项里相邻地址有 4 处是 `0xa0`（= 2×0x50，跳过一个槽），正好对应 dump.cs 的 image 序号：

| 相邻项 | 跳过的槽位 | dump.cs 里的 image |
| --- | --- | --- |
| (起始前) mscorlib | slot 0 | **Image 0: Assembly-CSharp.dll** |
| mscorlib → Unity.RenderPipelines… | slot 2 | **Image 2: AzurProto.dll** |
| AzurEngine → RenderHeads… | slot 38 | **Image 38: AzurFramework.dll** |
| RuntimeInspector → Unity.Splines | slot 51 | **Image 51: AzurLoader.dll** |
| NReco.Csv → ScreenCaptureModule | slot 147 | **Image 147: ThirdPart.dll** |

结论：**AOT 元数据照样定义了这 5 个 image（所以 dump.cs 有完整类表和 RVA），
但启动时 il2cpp 故意不实例化它们；DHE 加载后才以新分配的 Il2CppImage 追加进 domain。**

### 4.4 所以"识别业务程序集"的办法

- 名字不变：`il2cpp_image_get_name(img) == "Assembly-CSharp.dll"`（**不要按 image 序号/地址猜**）。
- 时序特征：它们出现在 `domain_get_assemblies` 列表**末尾**、地址不在 AOT 连续池里。
- 只要看到这 5 个名字，就可以用它们的 image 指针做 `class_from_name`。

---

## 5. 可落地方案（按成本从小到大）

### 5.1 路线 1（推荐，~25 行）：把镜像缓存改成「可增长 + 可刷新」

现状（`native/src/names/il2cpp_api.cpp`）：

- `BuildImagesOnce()`（L1199 起）一次性建 `g_images`：`g_images_tried` 置位后**永不重建**；
- `FindClassUncached()` 只遍历这个快照；`FindClass` 只缓存成功结果（失败不缓存，这点是对的）。

必改点（**只需这一个函数**）：

```cpp
// 现在：if (g_images_tried) return;   ← 一次性
// 改成：
//   1) 每次进来都 domain_get_assemblies(domain,&n)（177 个指针，代价可忽略）；
//   2) 若 n != s_last_asm_count → 重建 built，并把 g_images 换成 built（或增量 append）；
//   3) 新增 image 时打日志 name/classes（现成代码 L1266-1281 就能复用）；
//   4) 节流：至少 1s 一次，避免 FindClass 热路径每帧扫。
```

这样第一次 `FindClass` 仍旧可能早于 DHE（照旧 miss），但**下一次**就会补上；
配合 `FindClassUncached` 在 miss 时"若 assembly 数变化就重建并重试一次"，可做到
「DHE 加载完 → 第一次查业务类就命中」。
该项改动不 patch 任何代码、不 hook，**ACE 风险为 0**（符合 docs/HANDOFF.md 的「无 hook」方向）。

### 5.2 路线 2（更直接）：`il2cpp_domain_assembly_open`

```cpp
Assembly* a = il2cpp_domain_assembly_open(domain, "Assembly-CSharp"); // 已加载才返回非空
Il2CppImage* img = il2cpp_assembly_get_image(a);
```
- `il2cpp_domain_assembly_open` 在 241 个 `il2cpp_*` 导出里**存在**（已核 dynstr），
  只是模块的 `Table` 还没解析它（`il2cpp_api.cpp:75` 附近的 dlsym 列表加一行即可）。
- 优点：不用遍历、不用管顺序；缺点：一样要等 DHE 加载完，且"没加载时返回 null"，
  仍需 5.1 的刷新/重试逻辑兜底。
- 建议：**5.1 + 5.2 一起做**（刷新循环用 `domain_get_assemblies`，精确取 image 用 `domain_assembly_open`）。

### 5.3 路线 3（可选/更激进）：主动提前加载 DHE 程序集

拿到 dll 字节 + `.mv.bytes` 后，用 `runtime_invoke` 调 AOT 的托管入口，把业务程序集**提前**注册：

- `HybridCLR.RuntimeApi.LoadMetadataForAOTAssembly(byte[] dllBytes, HomologousImageMode.SuperSet)`
  —— 只补 AOT 泛型元数据，不加载程序集；
- `Azur.AssemblyHotfixUtil.LoadDifferentialHybridAssemblyWithBytes(assName, dllBytes, currMv, origMv)`
  —— 真正加载 DHE 程序集（AzurShell AOT，可直接调；注意返回 `UniTask<bool>`，是异步）；
- 读路径常量可以先读静态字段：`Azur.AssemblyHotfixUtil.Path.HotfixDllPath / AOTDllPath`
  （嵌套类在 il2cpp 里的全名是 `AssemblyHotfixUtil.Path`，namespace 为空）。

代价：要从 APK 的 `raw_base_package` 取 dll（CDPH 容器需解码）、要拷 mv 文件、要在合适线程调，
而且与游戏自己的加载流程竞争。**不建议先做**，除非确实需要在"加载完成前"访问业务类。
顺带说明：`Hotfix` 层（`hotfix_manifest.xml` + 补丁 dll）只影响方法体，不影响类/字段查找，
模块没有理由去调 `RuntimeApi.HotfixAssembly`。

### 5.4 拿到 image 之后：类 / 方法 / 字段怎么取

| 目标 | API | 说明 |
| --- | --- | --- |
| 类 | `il2cpp_class_from_name(img, "Lens.Gameplay.Modules.BigWorld", "EntityManager")` | 首选；`ns` 可空串 |
| 类（按 dump 序号） | `il2cpp_image_get_class(img, typeDefIndex - typeStart)` | typeStart 见 dump.cs 每行 `// Image N: name - typeStart`；每个类有 `// TypeDefIndex:`。业务 5 个的 typeStart：Assembly-CSharp **0**、AzurProto **29820**、AzurFramework **46839**、AzurLoader **48591**、ThirdPart **52373** |
| 方法 | `il2cpp_class_get_method_from_name(k, "名字", argc)`；重载/泛型用 `class_get_methods` 按名+参数筛 | 返回 MethodInfo* |
| **调用** | `il2cpp_runtime_invoke(mi, obj, args, &exc)` | **DHE/Hotfix 方法必须走这个**：被补丁的方法 `methodPointer` 指向解释器桥，直接跳 RVA 会执行 AOT 旧实现（dump 的 RVA 就是旧实现） |
| 字段 | `il2cpp_class_get_field_from_name` + `il2cpp_field_get_offset`；静态字段用 `field_get_value` | 字段布局由 AOT 元数据决定，DHE 不动布局 → offset 可信 |
| 枚举全部 | `class_get_fields` / `class_get_methods` | |

**注意（重要）**：
- `dump.cs` 里 Assembly-CSharp 的方法 RVA（1,085,966 条）是 **AOT 实现**；运行的 DHE 版本里
  **有差异的方法被替换成解释执行**。所以 RVA 表对业务类只能当"字段/结构参考"，
  调用一律 `runtime_invoke`（模块已有 `kibo::game::Invoke`，直接复用）。
- 镜像里的 `class_from_name` 对 interpreted/DHE 类型可用（HybridCLR 的 `InterpreterImage::GetClassFromToken`
  就是要按 token 建 Il2CppClass；DHE 二者兼容）。
- 类初始化：首次调用前无需手动 `class_init`（该导出也没有），`runtime_invoke` 会触发。

### 5.5 最快落地路径（建议顺序）

1. 改 `native/src/names/il2cpp_api.cpp` 的 `BuildImagesOnce()`：可刷新（5.1），并在 `FindClassUncached` miss 时
   触发一次重建+重试。
2. `Table` 增加 `domain_assembly_open` 解析（`il2cpp_api.cpp` 顶部 dlsym 列表），提供
   `ImageForAssembly("Assembly-CSharp")` 小工具。
3. 首次拿到业务 image 后打一条自检日志（沿用 L1127 的样例）：
   `EntityManager=…`、`get_ControllingEntity(0)=…`、`某字段 offset=…`；同时把
   `images=%zu / 5 个业务程序集是否在场` 写进 `api_probe` 的 JSON（`docs/il2cpp-api.md` §3 的格式）。
4. 把 `docs/il2cpp-api.md` 的「已知限制：类/方法/字段查找结果缓存且不失效」更新为
   「镜像快照随 DHE 加载增长；命中结果缓存；负结果不缓存」。

---

## 6. 尚未验证 / 需要实机一步

| 项 | 状态 | 怎么验 |
| --- | --- | --- |
| DHE 加载后 `class_from_name` 命中业务类 | 高置信，**未实机** | 5.5 的自检日志（`EntityManager`） |
| `.mv.bytes` 内部格式 | 未验证（APK 不在本机） | 从 APK `assets/OriginalMetaVersions/` 取出看头（预期是 HybridCLR DHE 的哈希/版本 blob，非 PE、非 BSJB） |
| `CodeRes/HybridCLR/HotfixDlls` 在 1.0.1 包里是否存在 | 未验证 | 运行时读 `AssemblyHotfixUtil.Path.HotfixDllPath` + 试 `File.Exists` |
| 业务程序集是否在 `domain_get_assemblies` 里按加载顺序追加 | 已由 jimi 1.0.0 JSON 证实 | 官服复测一次同一 JSON 即可 |
| libil2cpp 是否导出 HybridCLR C 函数 | 已证**未导出**（241 个 `il2cpp_*` 内无） | 若要复核，运行时扫 dynsym 全名即可 |

---

## 7. 附：本次取证用到的命令/文件索引

- `CS/Assembly-CSharp/Azur.HybridCLR/{HybridCLRHotfixLoader,HybridCLRHotfixPaths,HybridCLRHotfixAttribute}.cs`、`CS/Assembly-CSharp/CsHotfix.cs`
- `CS/AzurLoader/Lens.Gameplay.Managers/FsmInitGameDll.cs`
- `dump.cs`：`// Image N: … - typeStart`、`AssemblyHotfixUtil`（L3889438+）、`// TypeDefIndex:`
- `stringliteral.json`：`CodeRes/HybridCLR/HotfixDlls`、`CodeRes/HybridCLR/AOTDlls`、`/OriginalMetaVersions/`、`.mv.bytes`、`raw_base_package`、`yoo`
- `lib/arm64-v8a/libil2cpp.so`：`.rodata`（HybridCLR 入口串）、`.dynstr`（241 个 `il2cpp_*`）
- `/sdcard/Download/DSH-Go/HybridCLR-restored/runtime-jimi-1.0.0-assemblies.json`（177 项运行时程序集表）
- 模块侧：`native/src/names/il2cpp_api.cpp`（`BuildImagesOnce` L1199、`FindClassUncached` L1304、`EnsureAttachedImpl` L1127 样例）、`docs/il2cpp-api.md`

> 本次**未修改**任何 native 源码 / 构建脚本；**未删除**任何文件。
