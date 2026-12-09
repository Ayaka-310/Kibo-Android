# 名字库交付物（name-db）

运行期只写名字（`Lens.Foo::Bar(2)`），由名字库解析成 RVA/offset。
三个服务器包 = **2 套构建**：官服+B服共用 `cn`，国际服用 `intl`。

## 文件

| 文件 | 说明 |
| --- | --- |
| `cn/name.kdb` | 官服 com.manjuu.promilia + B服 com.manjuu.promilia.bilibili（dump 逐字节相同） |
| `intl/name.kdb` | 国际服 com.jimi.azurpromilia |
| `packages.json` | 包名 -> 构建 映射表，运行期先读这个 |
| `kdb_reader.h` | native 读表实现（C++17 + zlib，可直接拷进 libkibo） |
| `kdb_reader_test.cpp` | native 读表自检 |
| `compare.md` | 两套构建差异报告 + B 服说明 |
| `missing-*.txt` | 某构建缺哪些方法（全量） |
| `cn/meta.json` `intl/meta.json` | 输入 sha256 / 统计 / 自检结果 |

生成器与格式文档：`tools/bdb/`、`docs/name-db.md`（含二进制格式、换版本流程、限制）。

## 自检结果（本机已跑）

    PASS packages.json  3 个包 -> 2 套构建
    PASS cn    classes=118747 methods=1085966 fields=289941  kdb=12.56MB
    PASS intl  classes=118730 methods=1084963 fields=289709  kdb=12.55MB
    PASS kdb_reader.h（C++）两份 kdb 各 2 万条随机回读 0 错
    PASS argc/RVA 交叉校验：0 错（cn 366169 条 / intl 365763 条）

定点验收：

    cn   SetFlashEffectActive(1) -> rva 196802164
    intl SetFlashEffectActive(1) -> rva 196436344   （同名不同构建，RVA 必不同）

## 手机上的验证方法

1. 本机自检：`python3 tools/bdb/selftest.py` → PASS 2/2 构建通过；
2. 查名字：`python3 tools/bdb/dbgen.py get --pkg cn --method '...'` →
   `{"rva": 196802164, ...}`；
3. 装 APK 后（桌面无法实机测试）：模块启动日志应打印
   `KDB: build=cn classes=118747 methods=1085966 fields=289941 base=0x…`；
   用目标帧率/反虚化/时间天气三个功能验证 hook 命中；
4. 查不到名字 = 包名映射错或 kdb 放错；hook 命中但崩溃 = kdb 与 libil2cpp.so 不是同版本。

