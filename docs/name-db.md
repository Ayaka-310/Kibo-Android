# 名字库（name-db）格式与使用说明

> 目标：运行期代码**只写名字**（`Lens.Foo::Bar(2)`），由名字库解析成 RVA / offset。
> 三个服务器包只需要 **2 套构建**（官服+B服同构建、国际服一套），换包 = 换 kdb，业务代码不动。

## 1. 为什么需要构建期名字库

游戏是 Unity IL2CPP，但 libil2cpp.so **不导出任何** il2cpp_* API
（实测见 `第 9 节`：2713 个动态符号里 0 个已定义符号），所以 dlsym("il2cpp_class_from_name")
这条常规路线不通。Kibo 的做法是**构建期**把 dump 里的名字→地址固化成表，
运行期只做「模块基址 + 查表 RVA」：

    hook 地址 = libil2cpp 模块基址 + kdb 查到的 RVA
    实例字段  = 对象地址 + kdb 查到的 offset

好处：不依赖 il2cpp 运行时元数据 API，不需要在游戏里解析 global-metadata，
各服务器包各带一份表即可。

## 2. 产物与目录

生成目录 `kibo-android/build/name-db/`：

| 路径 | 大小 | 用途 |
| --- | --- | --- |
| `cn/name.kdb` | 12.56 MB | **运行期用**：官服 + B 服（dump 逐字节相同） |
| `intl/name.kdb` | 12.55 MB | **运行期用**：国际服 |
| `cn/names.json.gz` / `intl/names.json.gz` | 13.9 MB | 人看/工具用：按名字排序的 JSON |
| `cn/meta.json` / `intl/meta.json` | ~2 KB | 输入 sha256、统计、自检结果 |
| `packages.json` | — | **包名 → 构建 映射表**（运行期入口） |
| `compare.md` | — | 两套构建的类/方法/字段差异报告 |
| `missing-*.txt` | — | 某构建缺哪些方法（全量清单） |
| `kdb_reader.h` | — | native 侧读表参考实现（可直接拷进 libkibo） |
| `kdb_reader_test.cpp` | — | native 读表自检（主机编译运行） |

`packages.json` 结构（运行期先读它，再按包名选库）：

    {
      "builds": {
        "cn":   {"kdb": "cn/name.kdb",   "packages": ["com.manjuu.promilia", "com.manjuu.promilia.bilibili"], ...},
        "intl": {"kdb": "intl/name.kdb", "packages": ["com.jimi.azurpromilia"], ...}
      },
      "packages": {
        "com.manjuu.promilia": "cn",
        "com.manjuu.promilia.bilibili": "cn",
        "com.jimi.azurpromilia": "intl"
      }
    }

工具源码在 `tools/bdb/`：

| 文件 | 作用 |
| --- | --- |
| `dbgen.py` | 主命令（build / build-all / compare / verify / get / info / elf） |
| `jsonscan.py` | 流式读 script.json（525 MB/包，逐行 + 只解析字符串值） |
| `dumpcs.py` | 流式读 dump.cs（类 / 字段 offset / 方法 RVA / 泛型实例化） |
| `kdb.py` | .kdb 格式读写的 Python 参考实现 |
| `elfdyn.py` | 手工解析 ELF64 动态导出表（不依赖 readelf） |
| `selftest.py` | 离线自检（不需要 dump，只读 kdb/json/packages.json） |
| `kdb_reader.h` + `kdb_reader_test.cpp` | native 读表实现与自检 |

## 3. .kdb 格式 v1（小端）

全部整数小端，字符串 UTF-8，偏移都是**相对 body 起点**的绝对偏移。

### 3.1 文件头（64 字节）

| 偏移 | 类型 | 含义 |
| --- | --- | --- |
| 0 | char[4] | magic `KDB1` |
| 4 | u16 | version = 1 |
| 6 | u16 | flags：bit0 = body 用 zlib 压缩 |
| 8 | u32 | n_classes |
| 12 | u32 | n_methods |
| 16 | u32 | n_fields |
| 20 | u32 | n_strings（去重后的字符串条数，仅统计用） |
| 24 | u32 | off_meta |
| 28 | u32 | len_meta |
| 32 | u32 | off_body |
| 36 | u32 | len_body（压缩后） |
| 40 | u32 | crc32（body **解压后**的 CRC32） |
| 44 | u32 | file_size |
| 48 | u32 | body 解压后大小（0 = 未知，读侧用流式 inflate） |
| 52 | u32[3] | 保留（0） |

meta 段是明文 JSON（构建名、覆盖的包、输入 sha256、计数、flags 含义、自检结果）。

### 3.2 body 布局

    body = classes[] | methods[] | fields[] | strings

- classes：`24 * n_classes` 字节，从 body+0 开始
- methods：`16 * n_methods` 字节，从 body + 24*n_classes 开始
- fields ：`20 * n_fields`  字节，从 body + 24*n_classes + 16*n_methods 开始
- strings：剩余部分，类名/方法名/字段名/字段类型字符串拼接

### 3.3 记录结构

类（24 B，按 name 升序）：

    u32 name_off;    // strings 内偏移
    u16 name_len;
    u8  flags;
    u8  image;       // IL2CPP image 序号，255 = 未知（script.json 独有类型）
    u32 method_first; u32 method_count;
    u32 field_first;  u32 field_count;

方法（16 B，**同一类内**按 (name, argc, rva) 升序）：

    u32 name_off; u32 rva;
    u16 name_len;
    u8  argc;        // 声明的参数个数（实例方法不算 __this，也不算 MethodInfo*）
    u8  flags;
    u16 sighash;     // FNV-1a 16bit(参数类型列表)，同名同 argc 重载时用来区分
    u16 pad;

字段（20 B，**同一类内**按 name 升序）：

    u32 name_off; u16 name_len;
    u8  flags; u8 pad;
    u32 type_off; u16 type_len; u16 pad2;   // 字段类型文本，如 System.Int32
    i32 offset;      // -1 = 无 offset（const/literal 或无意义）

### 3.4 flags 位

类：bit0 abstract、bit1 sealed、bit2 valuetype(struct/enum)、bit3 interface、
bit4 enum、bit5 static、bit6 from_dump（dump.cs 里有这个类）、
bit7 **dupname**（不同 assembly 里有同名类型，已合并，查表有歧义）。

方法：bit0 static、bit1 virtual、bit2 abstract、bit3 **dup**（同类同名同 argc 有多条）、
bit4 inst（来自泛型实例化类，类名带 `<>`）。

字段：bit0 static、bit1 const、bit2 readonly、bit3 offset_valid、
bit4 **thread_static**（dump.cs 里 offset 带 0x80000000 标记，已去掉标记位）。

## 4. 查表语义

### 4.1 名字格式

- 方法：`Namespace.Class::Method(argc)`，例如 `Lens.LRoundedImage::set_cornerRadius(1)`
- 字段：`Namespace.Class::field`，例如 `Lens.Foo::_cache`
- 嵌套类：`命名空间.外层类.内层类`（与 dump.cs 一致）
- 泛型实例化：类名带 `<...>`，如 `<>f__AnonymousType17<object>`、
  `System.Collections.Generic.List<object>`——名字里原样保留，不做规范化
- 运行期兜底：若精确名字查不到，可 `normalize_type()` 去掉类型名里的 `<...>` 再查一次
  （会命中泛型定义；同一实例化的多个 RVA 会合并成 dup 条目）

### 4.2 方法查找

1. 二分找类（按类名逐字节比较）；
2. 类内二分找 `(name, argc)`；
3. 若 `argc < 0`，返回该名字下**排序第一**的条目（= 最小 argc）；
4. 若目标条目 flags 带 dup，说明同类同名同 argc 有多个重载/实例化，
   取哪一个由表内顺序决定；要精确区分用 `sighash`（FNV-1a 16bit of 参数类型列表）。

### 4.3 字段查找

1. 二分找类，类内二分找字段名；返回 `(offset, flags, type_text)`；
2. 实例字段：`*(T*)(object + offset)`——offset 已包含 IL2CPP 对象头（16 字节）；
3. 静态字段：`*(T*)(klass->static_fields + offset)`，其中 klass 是类指针；
4. thread_static 字段：offset 是**线程静态块**内偏移，需先拿 thread static data；
5. `offset = -1`（const/literal）：没有运行时存储，直接读 dump.cs 里的常量值。

## 5. 运行期接入（native 侧）

1. 启动时读 `packages.json`，按 `android.content.pm.PackageManager` 拿到的包名选构建，
   加载对应 `name.kdb`（2 份里只加载 1 份，内存约 12.5 MB 解压后约 50 MB）。
2. **模块基址**：读 `/proc/self/maps`，找 `libil2cpp.so` 的第一段映射
   （通常是 `r--p` 且偏移 00000000），其起始地址就是基址（等价 ELF 第一个 PT_LOAD 的 vaddr=0）。
3. **校验**：kdb 的 RVA 上限必须小于 so 文件大小。官服实测最大 RVA 约 445 MB，
   so 文件 477.6 MB，成立。若对不上，说明 kdb 和 so 不是同一次构建，直接拒绝 hook。
4. **hook 地址** = base + rva；字段同理按 4.3。
5. **查表失败**：返回空，功能静默跳过（不要崩溃、不要盲 hook）。
6. 建议封装（已按此实现 `build/name-db/kdb_reader.h`）：

       class NameDb {
       public:
           static NameDb* Open(const void* data, size_t size, std::string* err);
           int  FindClass(const char* name) const;              // -1 = 没有
           bool FindMethod(const char* cls, const char* meth, int argc,
                           uint32_t* rva, uint8_t* flags, uint16_t* sighash) const;
           bool FindField(const char* cls, const char* fld,
                          int32_t* offset, uint8_t* flags, std::string* type) const;
       };

## 6. 生成命令

    cd /root/workspace/kibo-android

    # 两套构建全量（约 2 分钟，峰值内存约 1.6 GB）
    python3 tools/bdb/dbgen.py build-all

    # 单套（cn = 官服+B服，intl = 国际服；也接受包名） 
    python3 tools/bdb/dbgen.py build --build cn
    python3 tools/bdb/dbgen.py build --pkg com.jimi.azurpromilia
    python3 tools/bdb/dbgen.py build --build cn --no-json     # 不要 json.gz，快一点

    # 退化模式：只有 dump.cs，没有 script.json
    python3 tools/bdb/dbgen.py build --build bili --from-dumpcs --src /path/to/dumpdir

    # 两套构建差异报告 + 缺失清单
    python3 tools/bdb/dbgen.py compare

    # 查表（手机上也直接能跑，用来核对名字）
    python3 tools/bdb/dbgen.py get --pkg cn --method 'Lens.LRoundedImage::set_cornerRadius(1)'
    python3 tools/bdb/dbgen.py get --pkg cn --field 'UnityEngine.Object::m_CachedPtr'
    python3 tools/bdb/dbgen.py get --pkg intl --method 'Lens.LRoundedImage::set_cornerRadius(1)'
    python3 tools/bdb/dbgen.py info --pkg cn --samples 5

    # 离线自检（不读 dump，只读 kdb/json/packages.json）+ libil2cpp 导出检查
    python3 tools/bdb/selftest.py
    python3 tools/bdb/dbgen.py elf

    # native 读表自检（主机 g++，验证 kdb_reader.h）
    g++ -O2 -std=c++17 -I build/name-db tools/bdb/kdb_reader_test.cpp -lz -o /tmp/kdb_test
    /tmp/kdb_test build/name-db/cn/name.kdb
    /tmp/kdb_test build/name-db/intl/name.kdb

实测（官服）：解析 script.json 21 s、dump.cs 10 s、全流程 42 s、峰值 RSS 1.25 GB
（含脚本缓存时最高 1.6 GB）；手机 14 GB 内存无压力。

输入固定路径：`/storage/emulated/0/蓝原/<dump目录>/{script.json,dump.cs}`（可用 `--src` 覆盖）。

### 6.1 为什么 script.json 仍是方法主源（而不是只用 dump.cs）

dump.cs 里直接带 RVA 的方法只有 405,746 条 + 20,180 个 GenericInstMethod 块；
script.json 的 ScriptMethod 有 1,085,966 条，**多出的部分是全部泛型实例化方法**，
这些正是 hook 泛型代码时要用的。两者解析时间相当（21 s vs 10 s），所以：

- 方法表主源：script.json（全量 RVA + 参数类型算 argc）；
- dump.cs：类/字段 offset/静态·虚函数标志/泛型实例化，且**做交叉校验**（见第 7 节）；
- 没有 script.json 时 `--from-dumpcs` 退回 dump.cs 单遍解析。

## 7. 自检结果（本次生成）

| 检查项 | cn（官服+B服） | intl（国际服） |
| --- | --- | --- |
| 类 | 118747 | 118730 |
| 方法记录（含重载/实例化） | 1085966 | 1084963 |
| 方法去重键（类+名+argc） | 1045401 | 1044419 |
| 字段 | 289941 | 289709 |
| kdb 大小 | 12.56 MB | 12.55 MB |
| 回读查表抽样 bad | 0 / 2482 | 0 / 2467 |
| 与 dump.cs RVA 交叉校验 | 0 错 / 676 | 0 错 / 704 |
| 与 ScriptMetadataMethod.MethodAddress 交叉 | 0 错 / 3000 | 0 错 / 3000 |
| 字段查表抽样 bad | 0 / 1049 | 0 / 1025 |
| argc 与 dump.cs 定义比对 | 0 错 / 366169 | 0 错 / 365763 |
| 同名类型跨 assembly（dupname） | 137 | 136 |

定点验收（两个独立来源必须一致）：

    cn:   Lens.Gameplay.Modules.BigWorld.ControllableEntity::SetFlashEffectActive(1)
          -> rva = 196802164   （script.json 的 Address 与 ScriptMetadataMethod.MethodAddress 都一致）
    intl: 同一名字 -> rva = 196436344  （换构建 RVA 必变，正好证明必须按构建查表）

## 8. 两套构建对比结论

完整报告见 `build/name-db/compare.md`，结论：

1. **官服与 B 服输入 dump 逐字节相同**（script.json/dump.cs 的 sha256 一致），
   名字集合与 RVA 100% 相同 → 合成一份 `cn` 构建，两个包共用。
2. **国际服与国服**：类重合 99.65%、方法 99.86%、字段 99.76%。
   差异集中在 SDK（AnoSdk、AppsFlyer/Firebase/Meta 匿名类型）和少量版本改动
   （如 TeamMatchDataBeh、EEPStore、蓝图节点）。
3. 两套构建**同名方法 1,042,983 个，RVA 相同 0 个**——名字一样、地址必不同，
   所以 kdb 必须按构建分发，绝不能跨服混用。
4. **一套代码写名字 = 通吃**：运行期 `packages.json` 按包名选 cn/intl 两份库；
   名字缺失才需要别名表（fallback 最多两级：映射选库 → 可选 alias）。
5. B 服不需要补 dump；若将来 B 服换包且缺 script.json，见 compare.md 的
   「B 服」一节（重跑 Il2CppDumper，或 `--from-dumpcs` 退化模式）。

## 9. libil2cpp.so 导出核查

工具：`tools/bdb/elfdyn.py`（不依赖 readelf，直接走 ELF header → program headers →
PT_DYNAMIC → DT_SYMTAB/DT_STRTAB/DT_HASH/DT_GNU_HASH；因为手机包的 section header
和 hash 表可能被动过，符号数取三种来源的最大值并报差异）。

官服（唯一在设备上的 .so）：`/蓝原/com.manjuu.promilia/lib/arm64-v8a/libil2cpp.so`，477.6 MB

| 项 | 值 |
| --- | --- |
| 动态符号数 | 2713（DT_HASH nchain=2699、DT_GNU_HASH 推到 2699、.dynsym 段头 2713，**三者不一致**） |
| 有名字的符号 | 323 |
| **已定义（导出）符号** | **0** |
| 名字含 il2cpp_ 的已定义符号 | **0** |
| 未定义（导入）符号 | 323（memcpy/memset/__cxa_* 之类） |
| strtab 里出现 il2cpp_ 字符串 | 246 处（只是字符串残留，不是符号） |

结论：**该 so 不导出任何 il2cpp_* API，也没有任何已定义动态符号**，dlsym 路线确实走不通；
反过来也说明「构建期名字库 + 运行期算基址」是唯一稳定方案。
DT_HASH 与段头的 14 条差异说明头表可能被工具处理过，所以 elfdyn 不用段头当唯一依据。

国际服 / B 服：设备上**没有**它们的 libil2cpp.so（`蓝原` 下只有 cn 有 `lib/arm64-v8a/`，
全盘也没有对应 APK/so）。因此这两包的导出情况暂时无法核对，也**无法用 so 校验 RVA 基址**。
补齐办法：

1. 有 root/Shizuku：`ls -l /data/app/*promilia*/lib/arm64/`；否则用 MT 管理器提 APK 解压
   `lib/arm64-v8a/libil2cpp.so`；
2. 放到 `/storage/emulated/0/蓝原/<包名>/lib/arm64-v8a/libil2cpp.so`；
3. 运行 `python3 tools/bdb/dbgen.py elf --so <路径>` 对比三包导出；
4. 同时用 `sha256sum` 比对 cn 的 so：与官服一致则 RVA 可直接复用。

## 10. 换版本 / 更新流程

1. 新 dump 覆盖到 `/storage/emulated/0/蓝原/<dump目录>/`（保持 script.json、dump.cs 文件名）；
2. `python3 tools/bdb/dbgen.py build --build <cn|intl>`；
3. `python3 tools/bdb/dbgen.py compare` 看 `compare.md` 缺失清单里是否出现
   这次版本改动涉及的名字（重点关注工具功能依赖的 Lens/Azur 命名空间）；
4. `python3 tools/bdb/selftest.py` 必须全绿（含定点验收 RVA，换版本后要同步更新
   selftest.py 里的期望值，或改成“只要求能查到”）；
5. 把新的 `name.kdb` + `packages.json` 打进模块 assets（或放
   `/sdcard/Android/data/<包名>/files/kibo/`），重启游戏；
6. meta.json 里记录的输入 sha256 与设备上 so 的 sha256 不一致时，表现为「名字查得到但
   hook 地址不对」——所以运行期必须做一次 RVA 上限校验（见第 5 节第 3 条）。

## 11. 已知限制

- **重载歧义**：同类同名同 argc 的重载/泛型实例化有多条（cn 25320 个键），
  查表默认取排序第一条；需要精确命中时用 sighash。
- **跨 assembly 同名类**：cn 有 137 个类名在两个 assembly 里都出现（如 `SR`、`<Module>`），
  已合并并打 dupname 标记；其中只有 `Lens.Gameplay.Managers.FsmUpdaterDone` 属于游戏命名空间，
  用到它时要注意歧义。合并后字段表是两边并集。
- **泛型实例化类**：类名带 `<...>`，与 dump.cs 的泛型定义是两条记录；
  查不到时用 `normalize_type()` 去尖括号重试。cn 有 66917 个 script.json 独有类型
  （基本都是泛型实例化），这些类没有字段表。
- **静态字段**：dump.cs 给的是静态存储块内 offset（IL2CPP FieldInfo.offset），
  不是模块 RVA；需要先拿到类指针。thread_static 字段带 0x80000000 标记，已去掉。
- **const/literal 字段** offset 为 -1，没有运行时存储。
- **方法静态标志**只对 dump.cs 能对上的方法有效（cn 366169 / 1085966，约 34%），
  其余（泛型实例化/编译器生成）没有静态标志位。
- **json.gz 的 methods 是 dict**：同名同类同 argc 的重载会合并，所以 1,085,966 条记录
  在 JSON 里是 1,045,401 个键；需要全量记录用 kdb。
- 国际服 / B 服的 libil2cpp.so 不在设备上，RVA 基址没做过 so 侧校验。
- alias（跨服改名映射）表需要人工维护；工具只产出全量缺失清单。

## 12. 手机上下怎么验证

本机（proot Ubuntu）可以直接跑，不需要另装工具：

    cd /root/workspace/kibo-android
    python3 tools/bdb/selftest.py                     # 应输出 PASS 2/2 构建通过
    python3 tools/bdb/dbgen.py get --pkg cn --method 'Lens.Gameplay.Modules.BigWorld.ControllableEntity::SetFlashEffectActive(1)'
    # 应输出 rva 196802164
    python3 tools/bdb/dbgen.py get --pkg intl --method 'Lens.Gameplay.Modules.BigWorld.ControllableEntity::SetFlashEffectActive(1)'
    # 应输出 rva 196436344（同一名字，不同构建）
    ls -l build/name-db/*/name.kdb                   # 各 ~12.5 MB，< 20 MB 目标达成
    g++ -O2 -std=c++17 -I build/name-db tools/bdb/kdb_reader_test.cpp -lz -o /tmp/kdb_test && /tmp/kdb_test build/name-db/cn/name.kdb

等 APK 装到游戏机上后（桌面无法实机测试）：

1. 模块启动时读 packages.json 选库并 `NameDb::Open`，日志打印
   `KDB: build=cn classes=118747 methods=1085966 fields=289941 base=0x…`；
2. 用前 3 个低风险功能（目标帧率 / 反虚化 / 时间天气）验证：
   能查到名字且 hook 命中 → 说明基址计算正确；
3. 如果 `FindMethod` 返回 false，先核对设备包名对应的构建（官服/B服 → cn，国际服 → intl）；
4. 如果 hook 命中但游戏崩，优先怀疑 kdb 与 so 版本不一致（见第 10 节）。

