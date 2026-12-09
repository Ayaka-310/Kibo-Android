# il2cpp API 动态解析（运行时 dlsym）：为什么之前看不到、现在怎么用

> 结论：**运行时**的 libil2cpp.so 导出完整 il2cpp_* API；磁盘上那份是条纹壳，静态看 dynsym 是假的。
> 现在名字解析策略 = **运行时 API 优先，离线 RVA 表兜底**。

## 1. 为什么静态看不到（之前的错误结论）

- 磁盘 `libil2cpp.so`（477MB）被条纹保护：dynstr 里有 `il2cpp_*` 名字，但 dynsym 条目是乱的，
  DT_HASH/GNU_HASH 查出来全是 miss → 之前判定"不导出 il2cpp API、dlsym 路线不可行"。
- 游戏启动后 libtprt 解密，进程里存在**多份** `r--p offset 0` 的 libil2cpp 映射；
  linker 实际使用的真实映像 `base=0x6db3109000`（Lead 用 jshook 实测）里 dynsym 是正常的：
  **2703 个导出，其中 243 个 il2cpp_***。
- 因此不能在磁盘 so 上找函数，要用 `dlopen("libil2cpp.so", RTLD_NOLOAD)` 拿 **linker 已加载的那份**
  句柄再 `dlsym`。RTLD_NOLOAD 只返回已加载库，不会重新从磁盘加载壳。
- **但游戏进程里 dlopen 也拿不到**（2026-12-08 15:03 实机）：libtprt 把 libil2cpp.so 加载在
  **私有 linker namespace**，`/proc/self/maps` 里看得到映射，默认 namespace 的 dlopen/dlsym
  找不到，`dlerror()` 还是 null（日志里是 "(null)"）。
- 所以最终是两条路：**dlopen 优先（快）；失败直接手动解析内存 ELF 的 dynsym**（见 2.5）。

## 2. 实现

| 文件 | 作用 |
| --- | --- |
| `native/src/names/il2cpp_api.cpp` | dlopen+dlsym 函数指针表、类/方法/字段名字查找（带缓存）、线程 attach、指针可执行校验、`ProbeJson()` |
| `native/include/kibo/api.hpp` | 公共契约：`kibo::api::Table`、`Init/Ready/FindClass/FindMethod/FindField`、`game::MethodInfo`、`game::Invoke` 模板、C ABI 自检函数 |
| `native/src/names/rva_db.cpp` | `kibo::game::Method/FieldOffset/HasField/Ready/MethodInfo` 改成 **API 优先 + RVA 表兜底** |

### 2.1 函数指针表（全部 dlsym，不硬编码 VA）

`kibo::api::Table` 里已解析 25 个常用符号（缺失的成员为 nullptr，命中数会 log）：

    domain_get / domain_get_assemblies / thread_attach / thread_current
    assembly_get_image / image_get_class_count / image_get_class
    class_from_name / class_from_il2cpp_type / class_get_name / class_get_namespace
    class_get_method_from_name / class_get_methods
    class_get_field_from_name / method_get_name / method_get_param_count
    field_get_offset / field_get_value / field_set_value
    runtime_invoke / object_new / string_new / array_new / gchandle_new / object_unbox

初始化失败只 log 一次（"[names] il2cpp API 解析失败…"），之后所有 game::* 自动回退 RVA 表。
`Init` 是幂等的（std::call_once）；早期 il2cpp 还没加载成功时，后续调用会等 `dlopen` 成功再解析。

### 2.2 类/方法/字段名字解析

- 类：`FindClass("命名空间.类")` —— 依次尝试 `il2cpp_class_from_name(image, ns, name)` 的
  各种 namespace/name 切法（嵌套类兼容），再兜底遍历 image 的类拼 `namespace.name` 比较；
  结果（含未命中）都缓存，未命中每个名字只 log 一次。
- 方法：`FindMethod("命名空间.类::方法", argc)` → `class_get_method_from_name`；
  `argc < 0` 时遍历 `class_get_methods` 按名字取第一个。
- 字段：`FindField("命名空间.类::字段", &field, &offset)` → `class_get_field_from_name` +
  `field_get_offset`。
- 线程：任何 API 调用前 `EnsureThreadAttached()`：thread_local 判断，首次
  `il2cpp_thread_attach(il2cpp_domain_get())`；domain 为空时返回 false（il2cpp 还没初始化）。

### 2.3 API 优先 + RVA 表兜底

    game::Method(name, argc):
      1) API: MethodInfo* = FindMethod(name, argc)；fn = *(void**)MethodInfo（methodPointer 首字段）
         用 dl_iterate_phdr 校验 fn 在某个 PT_LOAD 可执行段里 → 返回 fn
      2) 失败: names::LookupMethod(name, argc) 命中 → base + RVA（原有离线表路径）
      3) 都不行: nullptr（功能自行跳过）

    game::FieldOffset / HasField: API 的 field_get_offset 优先，失败查 RVA 表。
    game::Ready(): API 就绪或 RVA 表就绪任一为真。
    game::MethodInfo(name, argc): 只走 API（RVA 表给不了 MethodInfo*，失败返回 nullptr）。

### 2.4 新增 kibo::game::Invoke（runtime_invoke）

`kibo::game::Invoke<R>(name, argc, obj, args...)` 用真实 MethodInfo* + `il2cpp_runtime_invoke`，
能处理泛型实例化方法（RVA 表/裸函数指针处理不了的那类）。`obj` 是 this（静态方法传 nullptr）。

    auto* ent = ...;
    int hp = kibo::game::Invoke<int>("Lens.Foo::GetHp", 0, ent);
    kibo::game::Invoke<void>("Lens.Foo::SetHp", 1, ent, 100);

返回值约定：R 为 `void` 忽略；R 为指针直接转；R 为值类型按装箱对象 +16 字节
（Il2CppObject 头 = klass* + monitor*）取。异常（`exc != nullptr`）时返回 R{}。


### 2.5 内存 ELF 兜底（dlopen 失败时）

流程（全只读，不 mprotect、不写内存）：

    /proc/self/maps
      -> base 候选（去重）：
         1) 游戏侧 rva_db.cpp 从 maps 算出的 il2cpp base（SetBaseHint，最可靠，通常第一个就中）；
         2) libil2cpp.so 每行映射的 start 与 start-offset（私有 loader 两种映射方式都覆盖）；
         3) 无路径/匿名映射开头 4 字节是 ELF magic 的（真实解密映像可能没有路径）；
      -> 每个 base 先读前 16 字节校验：magic=7f454c46、EI_CLASS=2(ELF64)、
         e_machine=0xB7(aarch64)、phdr 参数合法；只有通过的才继续解析
      -> 读 Elf64_Ehdr（magic/class/machine/phdr）
         -> program headers：PT_LOAD（建 vaddr 区间，记录 PF_X 可执行段）+ PT_DYNAMIC
         -> dynamic：DT_SYMTAB / DT_STRTAB / DT_HASH(nchain) / DT_STRSZ / DT_GNU_HASH
         -> 逐条读 Elf64_Sym（24B）：st_name 非 0、st_shndx != SHN_UNDEF、
            地址 = base + st_value 必须落在某个 PF_X 的 PT_LOAD 段内
         -> 只收我们需要的 25 个 il2cpp_* 名字，建 name -> VA
      -> 每个候选都解析一遍，选**命中 il2cpp_* 数量最多**的那份 base
      -> 用 name->VA 填 kibo::api::Table（不经过 dlsym）

- dynsym 数量：优先 `DT_HASH.nchain`；没有就解析 `DT_GNU_HASH`（桶+链求最大符号号）；
  都没有才用 `(DT_STRTAB - DT_SYMTAB) / 24` 估算。
- 读内存：优先 `pread(/proc/self/mem)`（私有 namespace/权限下比直接解引用稳），
  只在映射本身可读且 pread 失败时退回 memcpy；读之前用 maps 区间校验（允许跨相邻映射拼接），
  非法地址直接失败，不会 SIGSEGV。
- 失败诊断（每 5s 尝试最多一条，含每个候选 addr + 前 16 字节 hex + 原因/errno）：
  `[names] 内存 ELF 解析失败（候选 N 组，pread /proc/self/mem）：0x... hdr=7f454c46... 没解析出目标符号；0x... hdr=... magic-bad`
  这样能直接区分"读失败/errno"、"magic 不对"、"header 对但 dynsym 里没符号"。
- 动态段指针换算：内存里的 DT_SYMTAB/DT_STRTAB/DT_HASH 值可能是 link-time VA（要 base+值），
  也可能被私有 loader 重定位成绝对地址；`ResolveVa` 两种都试（先看原值是否已映射，再看 base+值），
  PT_LOAD/PT_DYNAMIC 的 p_vaddr 同样处理。st_value 也同时试 base+st_value 与 st_value 本身，
  再要求落在 PF_X 段内。
- base 校正：如果头里的第一个可执行 PT_LOAD 的期望地址（base+p_vaddr）不在任何可执行映射里，
  但附近有 libil2cpp 可执行映射，就按差值平移 base 重解析一次（libtprt 解密布局与磁盘 ELF
  可能差一个常量；日志会打 "[names] 内存 ELF base 校正 0x… -> 0x…"）。
- 候选提前跳过：通过 header 校验后先检查 PT_DYNAMIC 地址是否在可读映射内；
  不在就直接判"候选不完整，跳过（不读零）"——避免把 0 当 dynamic 数据解析。
  同理 DT_SYMTAB/DT_STRTAB/DT_HASH 换算后地址不在可读映射内也会报 (OUTSIDE-MAP)。
- 每个通过 header 校验的候选都打一行简版详情（内容变化才重打，避免刷屏）：
  `[names] 内存 ELF 候选详情 cand=0x… dyn=0x…(mapped) SYMTAB raw=…->…(mapped)
  STRTAB raw=…->… HASH raw=… nchain=… count=… read=… named=… defined=… il2cpp=… exec_ok=… matched=… -> 失败原因`
- 深度诊断（失败前 3 次会多打几行，之后只打一条聚合行）：
  `[names] 内存 ELF 详情 base=… e_phoff=… e_phnum=…`
  `[names] PT_LOAD vaddr=… filesz=… memsz=… flags=R-X`（逐段）
  `[names] PT_DYNAMIC vaddr=… memsz=… -> addr=…`
  `[names] dyn: SYMTAB raw=… -> …; STRTAB raw=… -> …; HASH raw=… -> …; GNU_HASH raw=…; STRSZ=…`
  `[names] dynsym: nchain=… count=…`
  `[names] dynsym[0..2] st_name=… name=… value=… shndx=…`
  `[names] dynsym 统计: read=… named=… defined=… il2cpp_named=… exec_ok=… matched=…`
  对照基准（外部工具读同类映像）：dynsym 2713、named 2711、defined 2388、il2cpp_* 243；
  DT_SYMTAB≈0x1ca1d790、DT_STRTAB≈0x4270b48、DT_HASH nchain=2699、DT_STRSZ=0x1bd54。
  DT_HASH nchain 可能比实际 dynsym 少（尾部符号只被 GNU_HASH 覆盖），
  count 取 max(nchain, (DT_STRTAB-DT_SYMTAB)/24)。
- 交叉验证：宿主上用同一份解析代码对 libz.so 做过烟雾测试，
  2 组候选的 hdr 都是 `7f454c46020101`，能走到 dynsym 扫描（因无 il2cpp_* 命中而报 
  "没解析出目标符号"），说明 maps→header→phdr→dynamic→dynsym 链路本身是通的。
- st_value 对 ET_DYN 是相对 base 的 vaddr，所以真实地址 = base + st_value；
  再用 PT_LOAD 的 PF_X 区间过滤，避免把数据/壳里的假符号当函数。
- 多 base 选择：外部工具实测过 base≈0x6db2985000 / 0x6db3109000 / 0x6db242e000 等解密映射，
  只有一份的 dynsym 能完整解析；代码对每个候选打分（命中 25 个 API 的个数），取最高。
- 成功后 g_api.mode = `memory-elf`，日志：

      [names] il2cpp API 就绪（内存 ELF）：25/25，base=0x6db3109000，候选 N 组

- 只用 dlopen 时 mode = `dlopen`；两条路都记日志，ProbeJson 里有 `mode` / `base` 字段。

### 2.6 失败重试节流

- `Init()` 失败后每 **5 秒**才重试一次（不是每个调用点都打日志），日志一行并带第几次尝试：

      [names] il2cpp API 解析失败（第 3 次，每 5s 重试）：内存 ELF 解析失败（候选 2 组，...）

- 状态变化才额外打：dlopen 拿到句柄但符号不全 → 一条 WARN 后转内存 ELF；成功 → 一条就绪日志。
- 其余模块（feature tick、FindClass 等）调 Init 在节流窗口内直接返回 false，不再刷日志。

## 3. 自检（设备端）

桌面无法跑（依赖运行中游戏进程）。设备端看三种入口：

1. **开机日志**：进游戏后 logcat / `code_cache/kibo/kibo.log` 应出现：
   - `[names] il2cpp API 就绪（dlopen）：N/25，handle=0x...` 或
     `[names] il2cpp API 就绪（内存 ELF）：N/25，base=0x...`
   - `[names] il2cpp thread attached（domain=0x...）`
   - `[names] 样例解析：EntityManager=0x... get_ControllingEntity(0)=0x...`（内存 ELF 成功后会主动打）。
   失败只有一条：`"[names] il2cpp API 解析失败..."`。
2. **IPC api_probe**（推荐；需 gameproc 在 ipc_server.cpp 加一行，本任务写范围不含）：
   - 在 ipc_server.cpp 的 cmd 链里加：`if (cmd == "api_probe") return kibo_api_probe_json();`
   - 返回单行 JSON，例如：
     {"ready":true,"resolved":25,"total":25,"attached":1,"domain":"0x...","images":175,
      "samples":[{"class":"UnityEngine.Vector3","classFound":true,"methodFound":true,"fieldOffset":0}, ...]}
   - 同时会写一条 `[names] api_probe {...}` 日志。
3. C ABI：`kibo_api_probe_json()` / `kibo_api_probe(buf, cap)` /
   `kibo_api_resolved()` / `kibo_api_total()`（声明在 `kibo/api.hpp`）。

## 4. 已知限制 / 风险

- **多份映射**：进程里有多份 libil2cpp 映射，磁盘那份是壳。必须用 linker 返回的句柄
  （`dlopen(RTLD_NOLOAD)`）；不要用 `/proc/self/maps` 里第一份 `r--p` 地址当 base 去算符号。
  代码优先 `soname+NOLOAD`，失败才用 maps 路径 + NOLOAD，最后才普通 dlopen（普通 dlopen 可能拿到壳；
  若符号命中数异常会 log 出来）。
- **MethodInfo 首字段 = methodPointer**：Unity 2021/2022 各版本稳定，但换大版本要复核；
  取到指针后用 `dl_iterate_phdr` 校验落在可执行段，不合法就当失败（回退 RVA 表）。
- **泛型方法**：`class_get_method_from_name` 对泛型定义返回的是未实例化 MethodInfo，
  泛型调用请用 `game::Invoke` + 真实实例化名字（RVA 表里 `方法名<实参>` 那种键），
  或后续补泛型参数筛选（class_get_methods 里按名字 + 参数类型）。
- **返回值装箱**：`Invoke<R>` 对值类型按 +16 取是 arm64/IL2CPP 的常见布局，复杂结构体/字符串边界以后补
  单元自检；调用前建议先用简单 int/float 方法验证。
- **线程**：所有 API 调用都 attach 当前线程；但游戏对象访问仍应尽量在游戏线程，
  后台 tick 访问对象的既有风险不变（见 rva_init.cpp 注释）。
- **缓存**：类/方法/字段查找结果缓存且不失效；游戏同进程内重载 il2cpp 不存在，重启即可。

## 5. 与 RVA 表的关系

- RVA 表仍然有用：API 解析失败（壳/版本/符号改名）时兜底；离线工具/桌面分析也继续用。
- 表生成流程不变（见 `docs/rva-db.md`）；优先级别写在 `rva_db.cpp` 的 game::Method。
- 有 API 后，字段 offset 可以直接从 `field_get_offset` 拿，不再依赖 dump 的 offset；
  RVA 表里字段部分只作兜底。