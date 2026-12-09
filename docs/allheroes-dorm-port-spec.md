# unlockAllHeroes 块 2/3 与 unlockDormSkins：可执行移植规格（本轮未写代码）

> 状态：**未实现**。原因：这两块都是"创建托管对象 + 写游戏状态 + patch libil2cpp"的高危路径，
> PC 侧合计约 700+ 行（allheroes 块2/3）与 1200+ 行（dorm），且本工程缺少 PC 的 Il2cpp 包装层。
> 无编译/实机反馈盲写会直接搞坏包或崩游戏（与"核不到就停、不猜"冲突），故本轮只交付规格，
> 下一轮按此逐段落地，每段都能单独编译+日志验证。

## 1. allheroes 块 2：虚拟 HeroData 记录创建（PC world.cpp）

| 段 | PC 行 | 依赖的运行时能力 | Android 侧现状 |
|---|---|---|---|
| CreateRecords / 记录注册 | 673-760 | object_new + .ctor + set_*（runtime_invoke）、sync_base 返回 HeroData*、field_set_value | 有 |
| Skills 技能字典注入 | 1290-1330 | 战斗表 GetData → attack/skill_lists（List/Dictionary 两种形状）、GameUtil.RefreshSkill、SkillInfo 四字段、Dictionary.set_Item | **缺**：List<Dictionary> 的 Key/Value 取值（PC 用 GetEnumerator+get_Current 的 Pairs） |
| Registration 回滚 RAII | 1305-1315 | RemoveRecord（Dictionary.Remove(guid)/Remove(config)）+ 析构回滚 | 有（C++ RAII 可直译） |
| Build / owned 收集 / BuildStamp | 1330-1450 | 遍历 heroDic（get_Values→CopyTo）、读 _version/get_Count 判脏、GetAllHeroList 全量配置、TDHeroTable.GetData(config,bool) + get_isUsable/get_isCollect 过滤、拷贝 template 的 borrowed[4] 引用字段 | 有（部分已在 unlock_hero_stats 实现过） |
| 记录字段 | 1410-1447 | info.set_guid/confId/heroLv/heroRank/heroStar/heroGrade/heroSkin；attr.set_heroGuid/heroConfId/type；battle_info.set_uuid/hp/sp/reason/aliveState（hp=5000, sp=100） | 有 |
| Restore | 1330-1340 | 按 created 逐个 RemoveRecord + 清状态 | 有 |

**必须先补的 2 个 helper（约 80 行）**
1. `Pairs(Dictionary)`：PC 走 GetEnumerator/MoveNext/get_Current（@value），本工程需 RawExport `il2cpp_method_get_param` 取 get_Current 的返回类型 + 读 Key/Value 两个属性（用于 Skills 的 map 分支）。
2. `ClassFromType(Il2CppType*)`：`api::Table.class_from_il2cpp_type` 已有，可直接用；PC 用它从 `Dictionary.set_Item` 的第 2 参数反推 SkillInfo 类。

**建议实现顺序**：记录创建（不含 Skills，先让 heroDic 里出现全部配置）→ 编队可见性验证 → 补 Skills → 补 BuildStamp 增量刷新。

## 2. allheroes 块 3：FormationHook + 替换 + 还原

| 段 | PC 行 | 说明 |
|---|---|---|
| FormationHook | 1456-1464 | detour：先调 original → 再 Reapply；带 reentry 保护与 CallbackLease |
| Replacement / Map / Group | 1466-1520 | 把虚拟 GUID 换成 owned GUID（编队/协议层面） |
| ApplyFormation | 1496-1510 | GetFormation(type,index) → positions.set_Item(i, guid) + formation.mainControl 字段 |
| Refresh | 1488-1494 | RefreshMyPlayerFormationData() + TempDispatchSwitchToFormation(true)，期间 reentry=true |
| RestoreFormations | 1450-1475 | 只摘掉自己的虚拟 GUID 再删记录 |
| Set 语义 | 2515-2527 | 开：EnsureBindings → 装 hook（失败回滚）→ options.enabled=true；关：options.enabled=false → RestoreFormations → Restore |
| Packet 多路复用 | 1520-1560 | 换装/编队/伤害包里的虚拟 GUID 替换（约 40 行 switch，依赖上面所有绑定） |

**hook 前置**：本工程 `hook.cpp` 只有 MH_* + gate thunk，需要 ~60 行封装：Install(target,detour,&orig) / Installed / Healthy / MatchesMethod / 命中计数（每 30s 一条 `[Kibo/allhero] hook 命中 N 次`）。目标已解析：`v.sync_formation_target`。

## 3. unlockDormSkins（PC world_dorm.cpp）

| 组 | PC 行 | 内容 |
|---|---|---|
| 绑定 b | 55-75 | 100+ 项里的必需子集（table_instance/table_data/table_count/table_keys/scene_info/hero_id/unlock_items/default_scene/spawner/cut_world/area_switch/change_table/clear_multiple/time_enter/process_stop/birth/position_set/player_data/populate/notify_*/map_*/packet_*/enter_hero…） |
| hooks[8] | 69 / 1110-1120 | 8 个方法 hook；已知目标：ProxyManager.CutWorld、ClearMultipleData、TryResolveTableBirthByWorldId、PlayerMapInfo.PopulatePos、CSChangeHeroBackGround 系列、ServerSceneBirth/ServerSync/ClientPostTransfer |
| SendMsg dorm 分支 | world.cpp:1707-1770 | 拦截 CSChangeHeroBackGround / 换装包，改写 item id |
| selections | 79 / 1440-1520 | 每角色选择表 + legacy 导入 + 持久化 |
| 场景还原 | 1400-1420 | 切场景后恢复原始 scene/birth |

**工作量**：约 1200-1500 行 + 2 个 helper 组（List/Dictionary 遍历、packet 反射取值），且 PC 自身标注 "Live scene switching and restoration have not been game-validated"。

## 4. 日志规范落地表（写代码时逐条对照）

| 时机 | 行格式 | 节流 |
|---|---|---|
| 绑定成功 | `[Kibo/allhero] 绑定成功：v.* 34 项 + 契约 71 条全部命中` | 一次 |
| 绑定失败 | `[Kibo/allhero] 绑定失败：缺失清单（一次）：…` | 2s 退避重试，日志一次 |
| 创建记录 | `[Kibo/allhero] 虚拟记录：创建 N 条（config=… guid=0x…），跳过 M（不可用/已拥有）` | 每次 Build 一次 |
| 记录回滚 | `[Kibo/allhero] 回滚 N 条（原因：…）` | 一次 |
| hook 安装 | `[Kibo/allhero] hook 安装成功 target=0x… trampoline=0x… mi=0x…` / 失败带 MH 错误码 | 一次 |
| hook 命中 | `[Kibo/allhero] hook 命中 N 次（30s）` | 30s |
| 开关 | `[Kibo/allhero] 开启（配置 N/等级 100/…）` / `关闭：还原 formations=N 条，记录=M 条` | 每次 |
| 跳过/失败 | `[Kibo/allhero] 跳过：<原因>；建议：<动作>` | LogOnce |
| dorm 对应 | 同格式，前缀 `[Kibo/dorm]` | 同上 |

## 5. 上机判定 grep
- `adb logcat -s Kibo | grep 'Kibo/allhero'`：绑定是否成功、创建多少记录、hook 是否装上、命中计数
- `grep 'Kibo/dorm'`：dorm（当前无输出）
- `grep 'set ok:'`：哪些控件真的被接住

## 6. 风险（写代码前必须知道）
1. 记录创建写的是**游戏内可见数据**（heroDic 里新增 HeroData）；服务器同步/重登会覆盖，重复创建需 BuildStamp 去重，否则 heroDic 会被撑大。
2. Skills 注入错一个字段会让战斗/UI 崩（PC 特意注释了引用字段赋值方式）。
3. FormationHook 在编队同步主路径，detour 内任何托管异常都会打断游戏 → 必须 try/catch 全包并且失败走 original。
4. dorm 的 CutWorld/CSChangeHeroBackGround 在场景切换路径，ACE 扫描与崩溃面最高。
