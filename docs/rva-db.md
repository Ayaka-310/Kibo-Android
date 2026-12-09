# RVA 表（离线名字库）：格式、生成与换版本流程

> 目的：运行期代码只写名字（`Lens.Foo::Bar(2)`、`Lens.Foo::_hp`），由离线表解析成
> `libil2cpp.so 基址 + RVA` / 字段 offset。游戏不导出 `il2cpp_*` API（dlsym 路线实测不通），
> 所以名字→地址必须在构建期固化。换版本 = 重跑脚本，业务代码不动。

## 1. 产物

生成目录 `kibo-android/build/rva-db/`：

| 文件 | 用途 |
| --- | --- |
| `com.manjuu.promilia.rvdb` | 官服运行期表 |
| `com.manjuu.promilia.bilibili.rvdb` | B 服表（dump 与官服逐字节相同，body 完全一致） |
| `com.jimi.azurpromilia.rvdb` | 国际服（另一套构建） |
| `pc.rvdb` | **只做 PC/安卓名字对拍，绝不能打包进 Android**（RVA 是 Windows 构建的） |
| `<pkg>.meta.json` | 输入 sha256/大小、计数、口径、flags 含义、耗时/峰值内存 |
| `<pkg>.sample.json` | 每种表 2~4 条格式样例（人看）；完整查询用 `dump.py` |
| `<pkg>.validate.json` | validate.py 产物：ELF 段范围、RVA 越界、script.json 对拍结果 |
| `<pkg>.parity.json` | parity.py 产物：Python Reader 与 C++ 读取器逐项对拍 |
| `report.md` | 汇总报告（校验 + 三服差异 + PC 差异 + Kibo 名字覆盖） |
| `diff-official-vs-intl.txt` / `diff-pc-vs-official.txt` / `diff-pc-vs-intl.txt` | 全量名字差异清单 |

运行期选择：官服和 B 服共用官服表；国际服用 intl 表。PC 表只读不打包。

## 2. RVDB1 二进制格式（小端）

`body = classes[] | methods[] | fields[] | strings`，字符串偏移**相对 body 起点**（已含前三段大小），
每条字符串在池里 NUL 结尾（记录里的长度不含 NUL），native 可以直接返回 `const char*`。

### 2.1 文件头（64 字节）

| 偏移 | 类型 | 含义 |
| --- | --- | --- |
| 0 | char[4] | magic `RVDB` |
| 4 | u16 | version = 1 |
| 6 | u16 | flags：bit0 = body 用 zlib 压缩 |
| 8 | u32 | n_classes |
| 12 | u32 | n_methods |
| 16 | u32 | n_fields |
| 20 | u32 | n_strings（去重字符串数，仅统计） |
| 24 | u32 | off_meta / 28 len_meta（明文 JSON，构建信息） |
| 32 | u32 | off_body / 36 len_body（存储长度，压缩后） |
| 40 | u32 | crc32（**解压后** body） |
| 44 | u32 | file_size |
| 48 | u32 | body 解压后大小 |
| 52 | u32 | min_rva / 56 max_rva（方法 RVA 范围，native 做合理性过滤） |
| 60 | u32 | 保留 |

### 2.2 类记录（36 B，按类名 UTF-8 字节序升序）

`u32 name_off; u16 name_len; u8 flags; u8 image; u32 token; u32 type_info_slot_rva;
u32 type_var_slot_rva; u32 method_first; u32 method_count; u32 field_first; u32 field_count`

- `token`：`0x02000000 | (TypeDefIndex - image.typeStart + 1)`；合成泛型类为 0。
- `type_info_slot_rva`：script.json 里 `<类型>_TypeInfo` 的 Address —— metadata usage 槽位，
  槽位内容就是 `Il2CppClass*`；没有就 `0xFFFFFFFF`（dump.cs 本身不带类地址）。
- `type_var_slot_rva`：`<类型>_var` 的 Address，槽位内容是 `Il2CppType*`。
- 类 flags：bit0 abstract、1 sealed、2 valuetype(struct/enum)、3 interface、4 enum、
  5 static、6 from_dump、7 inst（泛型实例化合成类）、8 dupname（跨 assembly 同名合并）。
- 泛型实例化类名形如 `System.Collections.Generic.List<object>`，原样保留。

### 2.3 方法记录（24 B，类内按 (name, argc, rva) 升序）

`u32 name_off; u32 rva; u32 ret_off; u32 params_off; u16 name_len; u16 ret_len;
u16 params_len; u8 argc; u8 flags`

- `rva`：`0xFFFFFFFF` = 无代码（本表生成时已过滤空 RVA，正常不会出现）。
- `ret_off/ret_len`：C# 返回类型文本（`void`/`List<T>`…）；泛型实例化方法为空。
- `params_off/params_len`：参数类型列表，逗号分隔（`float,System.String`），已去掉
  `ref/out/in/params` 修饰与参数名；泛型实例化方法为空。
- `argc`：参数个数；`0xFF` = 未知（dump.cs 的 GenericInstMethod 块不带签名且
  script.json 也对不上，目前 1,526/679,431 条）。
- 方法 flags：bit0 static、1 virtual、2 abstract、3 dup（同类同名同 argc 多条）、4 inst（泛型实例化）。
- 方法名是 metadata 规范名：显式接口实现 `System.Collections.IEnumerator.get_Current`
  在表里存 `get_Current`（与 script.json 一致），普通方法名原样。

### 2.4 字段记录（20 B，类内按 name 升序）

`u32 name_off; u32 type_off; i32 offset; u16 name_len; u16 type_len; u8 flags; u8 pad; u16 pad2`

- `offset`：实例字段含对象头（16B）；静态字段相对 `klass->static_fields`；`-1` = 无存储（const）。
- 字段 flags：bit0 static、1 const、2 readonly、3 offset_valid、4 thread_static（dump 里
  offset 带 `0x80000000` 标记，已去掉标记位）。

## 3. 键与查找语义

| 查什么 | 键 | 返回 |
| --- | --- | --- |
| 方法 | `命名空间.类::方法(argc)` | rva + 返回类型 + 参数类型 + static/virtual/inst 标记 |
| 字段 | `命名空间.类::字段` | offset + 类型 + static/const/offset_valid 标记 |
| 类 | `命名空间.类` | token、Il2CppClass*/Il2CppType* 槽位 RVA、方法数/字段数 |

- `argc = -1`：同名方法任意参数个数都匹配（返回类内排序第一条 = 最小 argc）。
- 嵌套类：`命名空间.外层类.内层类`（与 dump.cs 一致）。
- 泛型实例化：类名带 `<...>`，泛型方法的实参也在方法名里，如
  `PrefabParentCollector::GetEffectControlComponents<object>(-1)`。
- 同名同类同 argc 多条（重载/实例化）用 method flags `dup` 标记；要精确区分目前看 rva 顺序。
- 查不到：运行期返回空（`kibo::game::Method` 返回 nullptr / `FieldOffset` 返回 0），
  功能自行跳过；**不崩、不盲 hook**。

## 4. 生成 / 更新

单包：

    python3 tools/rvadb/gen.py --pkg com.manjuu.promilia
    python3 tools/rvadb/gen.py --pkg pc --dump /storage/emulated/0/蓝原/pc/dump.cs --platform pc

一键（推荐，含校验和报告）：

    tools/rvadb/update.sh com.manjuu.promilia                 # 只重生成+校验这一个服
    tools/rvadb/update.sh com.manjuu.promilia /path/dump.cs   # dump 在别处时
    tools/rvadb/update.sh --all                               # 三服 + PC + 全部校验 + report.md

查询/自检：

    python3 tools/rvadb/dump.py --pkg com.manjuu.promilia \
        --method "Lens.LRoundedImage::set_cornerRadius(1)" \
        --field "UnityEngine.Vector3::x" --cls "UnityEngine.Vector3"
    python3 tools/rvadb/validate.py --all      # ELF 可执行段 + script.json 对拍
    python3 tools/rvadb/parity.py --pkg com.manjuu.promilia   # Python/C++ 读取器对拍
    python3 tools/rvadb/report.py              # 汇总 report.md（读已有产物）

时间/内存（官服实测）：解析 dump.cs 约 12s、扫 script.json 约 12s、写表 + 压缩约 25s，
单包约 50s、峰值 RSS 约 1.3GB；四份表共约 51MB。

## 5. 口径（为什么方法数是 1,085,966）

- dump.cs 普通方法 `// RVA:` 注释 **435,201** 条：非空 406,535 + 空(-1) 28,666；
  空 RVA 是抽象/泛型定义，没有代码，**不进表**。
- GenericInstMethod 块里 `|-RVA:` **679,431** 条：泛型实例化，全部进表。
- 406,535 + 679,431 = **1,085,966** = 表内方法数 = script.json `ScriptMethod` 条数。
- README 里的 406,535 只是「非空普通方法」，不是全部方法。
- 字段 289,941 条（含 const/无 offset 记录，查表时 C++ 只返回 offset_valid 的）。

## 6. 校验（report.md 自动汇总）

1. **ELF 可执行段**：只读 so 的 program headers，取 `PF_X` 的 PT_LOAD 区间；遍历表里所有
   方法 RVA，必须落在区间内。官服 so 可执行段见 report.md §3；B 服与官服同构建；
   国际服目录没拷 so，用官服段范围近似校验。
2. **script.json 对拍**：流式扫 `ScriptMethod`，用 `Type$$Method` + 签名 argc 组装键，
   和表内 RVA 逐条比对；只读不取 script 的 RVA 作为表数据。
3. **Python/C++ 读取器对拍**：`parity.py` 按 C++ 的字段布局/二分/memcmp/argc 通配重写一份
   纯 Python 模拟，和 Python Reader 随机抽 20 方法 + 20 字段比对；同时全表检查排序性、
   字符串 NUL 终止、header 字段与 meta 计数。
4. **三服/PC 差异**：名字集合求差（普通方法不含泛型实例化，泛型实例化只报数量），
   全量清单写 txt；Kibo Bind 名单（`tools/rvadb/bind-names.txt`）优先看覆盖。

## 7. 换版本流程（游戏更新后）

1. 用 Il2CppDumper 对新包重新出 dump：`dump.cs` / `script.json` / `libil2cpp.so`
   （B 服没有独立 so 的话，至少要有 dump.cs；PC 更新只出 `pc/dump.cs`）。
2. 放到 `/storage/emulated/0/蓝原/<包名>/`（或传路径给 update.sh）。
3. 跑 `tools/rvadb/update.sh <包名>` 或 `--all`。
4. 看 `build/rva-db/report.md`：
   - §3 失败必须为 0（否则 so 和 dump 不是同一次构建，别上车）；
   - §4 RVA 不一致应为 0（当前官服/国际服各有 1 条跨 assembly 同名歧义，见 report §4）；
     「表缺该键」约 4.9%，是 dump 的 GenericInstMethod 相对类名歧义，运行期 il2cpp API 优先兜底。
   - §7/§8 出现「安卓缺」的名字：功能降级/跳过，或到 Kibo 侧换等价名字。
5. 新表随模块 APK 发布；运行期看 logcat tag `Kibo` 的 `[names] RVA 表就绪` / `il2cpp base`。
6. 只改了 PC dump 时：`update.sh pc`，只更新对拍报告，安卓表不动。

## 8. 缺名字告警策略

构建期：

- script.json 不存在：gen.py 打 `[warn]`，类槽位/泛型 argc 会缺，仍出表（退化模式）。
- PC/安卓、官服/国际服名字差异：report.md §6/§7 + 全量 diff txt；Kibo Bind 名单在 §8，
  某平台 0/0 会标「缺」。
- 运行期用到的名字建议全部进 `tools/rvadb/bind-names.txt`（或完整 Kibo Bind 表），
  每次换版本先看 §8。

运行期（`kibo::game`）：

- `Method()` 未命中返回 nullptr，`FieldOffset()` 未命中返回 0，`HasField()` 区分 0 偏移；
  菜单/功能自己跳过，不崩、不盲 hook。
- **当前 native 读取器未命中时没有日志**（rva_db.cpp 只返回 false）。原要求是「未命中 log 一次」，
  建议下一轮在 `LookupMethod/LookupField` 未命中处加一次性日志（同一名字只打一次），
  方便进游戏后定位「功能没反应是不是名字没解析到」。暂时用 report.md + bind 名单代替。

## 9. native 读取器（native/src/names/rva_db.cpp）

接口（`rva_db.hpp`）：

    bool Init(const char* path);          // 读表 + 找 libil2cpp 基址
    bool Ready();                        // 基址晚到会每秒重试一次
    bool LookupMethod(const char* "类::方法", int argc, uint32_t* rva);
    bool LookupField(const char* "类::字段", int32_t* offset);

- 布局与 Python 完全一致（见 report.md §5 的逐字段表）：header 64B、类 36B、方法 24B、字段 20B，
  字符串偏移相对 body；zlib 用 NDK sysroot 的 libz 解压（CMake 已链 `z`）。
- 与 Python 的语义差异：C++ 不校验 crc32、查找要求已拿到 il2cpp 基址、字段只返回 offset_valid；
  这些是运行期合理取舍，不是格式不一致。
- 表可以放 APK assets 或解包到文件后 `Init(path)`；目前是文件路径读取。

## 10. 工具一览（tools/rvadb/）

| 文件 | 作用 |
| --- | --- |
| `gen.py` | dump.cs -> RVDB1 表（唯一写表入口） |
| `rvdb.py` | RVDB1 Python 读写参考实现（格式权威） |
| `validate.py` | ELF 可执行段校验 + script.json RVA 对拍 |
| `parity.py` | Python Reader vs C++ 读取器算法/布局对拍 |
| `report.py` | 汇总 report.md + 全量差异清单 |
| `dump.py` | 按名字查询/自检 |
| `elfseg.py` | 只读 ELF64 program headers（不整文件读 so） |
| `update.sh` | 一键重生成 + 校验 + 报告 |
| `bind-names.txt` | Kibo Bind 名字名单（当前抽查 6 个，可替换） |

## 11. 已知限制

- 泛型实例化方法的返回类型/参数类型为空、argc 有 0xFF 未知（1,526 条），hook 这类方法请按名 +
  实际调用点确认。
- 同名同类同 argc 的多条 RVA 只能返回第一条（dup 标记）；需要精确区分时后续给方法加
  sighash（参数类型哈希）与重载匹配。
- script.json 的 `ScriptMethod` 与 dump.cs 的泛型实例化目前一一对应；如果换版本出现两边条数
  不一致，先看 report.md §4 的「表缺该键」。
- PC 表 RVA 与安卓无关，只用于名字对拍。
- script.json 对拍时约 4.9% 的键在表里没有同名规范键（嵌套/泛型实例类在 dump 里的相对类名
  无法唯一还原）；这些名字运行期由 il2cpp API（dlsym / 内存 ELF）解析，RVA 表只作兜底。
- 方法记录数 1,085,966 = 非空普通方法 + 泛型实例化；其中 1,526 条泛型实例化 argc 未知（0xFF，
  查表时用 argc=-1）。