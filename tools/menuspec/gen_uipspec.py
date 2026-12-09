#!/usr/bin/env python3
"""由 spec/menu.json + Kibo 源码信息生成 docs/ui-spec.md（每页功能清单 + 源码位置 + 安卓实现难点）。
输出里用 ~ 作为反引号占位，最后统一替换。"""
import json, sys
from pathlib import Path

BT = chr(96)
HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import extract  # noqa: E402  仅复用 catalog 索引

CATS = extract.load_catalogs()

EXACT = {
    "app.master": ("低", "纯本地总开关，无游戏调用"),
    "app.storyFocus": ("低", "纯本地模式开关，只影响其它功能的门控"),
    "app.uiScale": ("低", "纯本地 ImGui/悬浮窗缩放"),
    "world.mapTeleport": ("低", "本地按键绑定；触发动作才需要传送能力"),
    "world.selections": ("高", "每角色动态下拉（world_dorm::Draw），依赖宿舍协议/场景数据；M1 只画占位"),
    "movement.readPosition": ("中", "读本地玩家坐标（每帧快照）"),
    "movement.tpSnapGround": ("中", "传送后贴地，需要场景射线/高度查询"),
    "movement.collectGroup": ("中", "采集点分类筛选，数据来自收集点扫描列表"),
    "movement.collectAvailable": ("中", "同上，按 available/completed 过滤"),
    "movement.collectKeyword": ("中", "同上，按名称/ID 过滤"),
    "movement.teleportX": ("中", "本地坐标读写 + 调用传送函数"),
    "movement.teleportY": ("中", "本地坐标读写 + 调用传送函数"),
    "movement.teleportZ": ("中", "本地坐标读写 + 调用传送函数"),
    "movement.teleport": ("中", "调用 IL2CPP 传送方法；坐标来自字段读取"),
    "movement.collectNext": ("中", "需要维护收集点列表并逐个瞬移（列表来自扫描）"),
    "movement.collectReset": ("低", "清空本地已传记录"),
    "utility.timeMinutes": ("中", "hook 环境时间 setter，1.5s 周期应用"),
    "utility.lockTime": ("中", "hook 环境时间 setter，1.5s 周期应用"),
    "utility.cycleWeather": ("中", "Lua utilities 模块 + 场景天气 API"),
    "utility.unlockFog": ("中", "Lua utilities 模块 + 迷雾/地图对象"),
    "utility.toggleGizmos": ("中", "Lua utilities 模块 + 采集物轮廓渲染开关"),
    "utility.starHeal": ("中", "Lua utilities 模块（队伍/星脉数值写入）"),
    "utility.noCamera": ("中", "hook 战斗大招镜头/相机切换"),
    "utility.hideDamage": ("中", "hook 伤害跳字 UI"),
    "radar.category": ("高", "Lua 雷达 150ms 轮询 + 结果列表"),
    "radar.autoTp": ("高", "雷达结果自动传送（依赖传送能力）"),
    "radar.scan": ("高", "Lua 雷达扫描 + 结果回传"),
    "radar.results": ("高", "Lua 雷达结果 dump"),
    "ui.collection.scan": ("高", "扫描当前地图收集点；需要场景对象遍历 + 每帧快照回传"),
    "ui.teleportPoints.save": ("低", "本地 tp 文件写入（需坐标快照）"),
    "ui.teleportPoints.refresh": ("低", "本地 tp 文件目录刷新"),
    "ui.config.save": ("低", "本地 kibo-settings.json（SharedPreferences）"),
    "ui.config.load": ("低", "本地配置读取 + 控件值回填"),
    "world.clearLocalSkins": ("高", "清空本地换装记录文件（skins.cfg）"),
    "world.restoreWardrobe": ("高", "恢复主角装扮，依赖换装拦截/协议"),
    "home.plantInventory": ("高", "Lua home_inventory 模块（库存读取 + 播种）"),
    "fishing.enabled": ("中", "Lua fishing 模块，900ms tick，免 QTE 连钓"),
}
PREFIX = [
    ("movement.esp", "高", "ESP：每帧遍历实体 + 世界坐标→屏幕投影 + 悬浮窗绘制（movement.cpp:887-1011）"),
    ("movement.customUid", "中", "hook UID 显示 setter（6 个方法），文本输入 + 应用按钮"),
    ("movement.freeMove", "高", "每帧写本地玩家位置/速度，需要字段 offset（名字库）"),
    ("movement.flightSpeed", "高", "自由飞行速度，每帧写移动参数"),
    ("movement.moveSpeed", "中", "移速倍率 hook，每帧/输入时应用"),
    ("movement.moveMultiplier", "中", "移速倍率参数"),
    ("movement.infiniteSprint", "中", "冲刺/耐力 hook（Dodge/Stamina）"),
    ("movement.fpsUnlock", "低", "hook 帧率上限（QualitySettings / targetFrameRate）"),
    ("movement.unlimitedFps", "低", "同上，取消上限"),
    ("movement.targetFps", "低", "同上，设置目标帧率"),
    ("movement.noFade", "中", "hook 后处理/淡入 setter（Fade3/Fade4）"),
    ("movement.fov", "中", "hook 相机 FOV setter"),
    ("movement.fovValue", "中", "FOV 数值"),
    ("movement.hideUi", "中", "hook UI 显隐（每帧或 UI 管理器）"),
    ("movement.gameSpeed", "中", "hook 游戏速度/Time.timeScale，每帧保持"),
    ("movement.gameMultiplier", "中", "游戏速度倍率"),
    ("movement.mapTeleport", "中", "大地图输入 hook + 传送，需大地图坐标转换"),
    ("battle.", "中", "hook 战斗伤害/破防/输出方法，部分每帧 tick（battle.cpp:72,841-872）"),
    ("aura.", "高", "Lua aura 模块，500ms 周期 tick + 内置伤害管线"),
    ("story.", "中高", "Lua story 模块 + 剧情节点/教学 hook（120ms~1.2s tick）"),
    ("tasks.", "高", "Lua tasks 模块 + 任务数据读取/寻路"),
    ("pickup.", "中", "Lua pickup 模块，周期扫描附近可拾取物"),
    ("exploration.", "高", "Lua exploration 模块：扫描+传送+玩法，90ms tick"),
    ("rewards.claim", "高", "Lua rewards 模块 + 日常/奖励 UI 自动化"),
    ("world.puzzle", "中高", "解谜对象 hook + 周期扫描，6 类玩法分别处理"),
    ("world.autoPuzzle", "中高", "靠近自动解密，需要每帧距离检测"),
    ("world.home", "中", "家园对象 hook + 周期操作（浇水/收获/生产队列）"),
    ("world.unlockAllHeroes", "高", "Hook HeroData + 本地试用记录 + 协议适配"),
    ("world.hero", "高", "Hook HeroData 字段 + 本地试用记录 + 协议适配"),
    ("world.refreshHeroes", "高", "刷新本地角色试用记录"),
    ("world.unlockHeroSkins", "高", "拦截 SendMsg 换装包 + 本地 skins.cfg 记录（协议随版本变）"),
    ("world.unlockWardrobe", "高", "拦截 SendMsg 换装包 + 本地记录"),
    ("world.unlockPetSkins", "高", "拦截 SendMsg 换装包 + 本地记录"),
    ("world.unlockDormSkins", "高", "拦截 SendMsg 换装包 + 场景切换，未实机验证"),
    ("world.mapTeleport", "中", "大地图输入 hook + 传送"),
    ("utility.page.", "中", "Lua utilities 模块，调用游戏 UI 打开指定页面"),
    ("hotkey.", "低", "本地按键绑定（M1 禁用）"),
    ("ui.", "低", "本地行为（配置/文件/扫描命令）"),
]
PAGE_NOTES = {
    "battle": "战斗类功能全靠 hook 战斗方法 + 每帧/分帧应用；M1 只画界面。",
    "movement": "自由飞行要每帧写坐标与速度，需要玩家对象字段 offset；先做菜单再谈实现。",
    "visual": "帧率/FOV/去虚化是低风险 hook；ESP 需要每帧实体遍历 + 世界→屏幕投影，是整页最重的部分。",
    "skin": "换装解锁、角色试用都要拦截网络发包并维护本地记录文件，协议随游戏版本变，风险最高。",
    "hero": "角色试用/属性覆写改本地 HeroData，服务端校验与实机效果未验证。",
    "story": "剧情跳过/自动播放走 Lua 模块 + 剧情节点 hook，属于「可能导致毁号」的高风险项。",
    "teleport": "坐标传送/贴地/采集列表依赖本地坐标读写与收集点扫描；大地图传送还要 hook 大地图输入。",
    "world": "本页最杂：Lua 模块（钓鱼/探索/拾取/解密/雷达/日常）+ 环境时间 hook + 家园生产队列。",
    "home": "家园自动化是周期扫描 + 对象交互，需要进入家园场景后才能验证。",
    "settings": "纯本地：缩放/热键/配置 JSON，无游戏调用，M1 里唯一不依赖游戏进程的部分。",
}

def annotate(cid):
    if cid in EXACT:
        return EXACT[cid]
    for pref, level, note in PREFIX:
        if cid.startswith(pref):
            return (level, note)
    if cid.startswith("utility.timeMinutes.preset."):
        return ("中", "时间快捷按钮（写 utility.timeMinutes）")
    return ("中", "类型未归类，按同类功能处理")

def main():
    spec = json.loads((ROOT / "spec/menu.json").read_text(encoding="utf-8"))
    out = []
    out.append("# 安卓悬浮窗菜单 UI spec（Kibo 菜单逐页对照）\n")
    out.append("> 由 ~tools/menuspec/gen_uipspec.py~ 从 ~spec/menu.json~ + Kibo 源码生成，"
               "与 ~spec/menu.json~ 同步更新；**M1 阶段所有控件只渲染 disabled + 「暂未实现」，不实现任何功能**。\n")
    out.append("## 怎么用\n")
    out.append("- 机读排布以 ~spec/menu.json~ 为准；本文件是给人看的逐页清单：功能、Kibo 源码位置、安卓实现难点。\n")
    out.append("- 控件 ~id~ 与 Kibo ~kibo-settings.json~ 的 key 一致；标「合成」的是菜单本地行为，见 ~spec/README.md~。\n")
    out.append("- 难度：**低**=纯本地/单点 hook；**中**=需要 hook + 周期应用；**高**=需要每帧游戏数据、网络协议或 Lua 模块移植。\n")
    out.append("- 来源缩写：~inl~=~src/menu_draw.inl~，~cat~=~src/features/*_catalog.json~。\n")
    total = 0
    out.append("\n## 总览\n")
    out.append("| # | 页面 | tab | 卡片 | 控件 | 实现难点速记 |")
    out.append("| --- | --- | --- | --- | --- | --- |")
    for p in spec["pages"]:
        tabs = "、".join((t["label"] + "（" + t["id"] + "）") if t["label"] else ("（" + t["id"] + "）") for t in p["tabs"])
        cards = sum(len(t["sections"]) for t in p["tabs"])
        ctrls = sum(len(s["controls"]) for t in p["tabs"] for s in t["sections"])
        total += ctrls
        out.append("| " + str(p["order"]) + " | " + p["label"] + " | " + tabs + " | " + str(cards) + " | " + str(ctrls) + " | " + PAGE_NOTES.get(p["id"], "") + " |")
    out.append("\n合计 **" + str(total) + "** 个控件。\n")

    out.append("\n## 菜单外壳（不属于任何 page）\n")
    out.append("- 左侧 10 页导航（图标来自 ~menu.hpp:40~）：战斗/自由移动/视觉/皮肤/角色/剧情/传送/世界/家园/设置。\n")
    out.append("- 顶栏：产品名 + 连接状态徽标（已连接/等待连接）、关闭/最小化按钮。\n")
    out.append("- 左栏底部：~app.storyFocus~（剧情专注）、~app.master~（全局总开关）两个常驻开关，"
               "spec 里放在「设置 → 全局开关（Kibo 侧栏）」。\n")
    out.append("- 底栏：连接状态、当前坐标、最近状态/错误文本。\n")
    out.append("- M1 渲染：所有控件 disabled；页面顶部状态行「菜单骨架 · 功能未启用」。\n")

    for p in spec["pages"]:
        out.append("\n## " + str(p["order"]) + ". " + p["label"] + "（" + p["id"] + "）\n")
        out.append(PAGE_NOTES.get(p["id"], "") + "\n")
        for t in p["tabs"]:
            tab_label = t["label"] or "（无页内 tab）"
            out.append("\n### tab：" + tab_label + "（~" + t["id"] + "~）\n")
            for s in t["sections"]:
                out.append("\n**卡片 ~" + s["id"] + "~ · " + s["label"] + "**\n")
                if not s["controls"]:
                    out.append("- （动态列表/静态文案占位，见文末「动态列表与占位」）\n")
                    continue
                out.append("\n| 控件 label | type | id | Kibo 源码 | 安卓实现难点 |")
                out.append("| --- | --- | --- | --- | --- |")
                for c in s["controls"]:
                    sr = c.get("sourceRef", "")
                    cat = CATS.get(c["id"])
                    if cat:
                        sr = sr + "；~" + cat["file"] + ":" + str(cat["line"]) + "~"
                    level, note = annotate(c["id"])
                    synth = ""
                    if c["id"].startswith("ui.") or ".preset." in c["id"] or c["id"].startswith("hotkey."):
                        synth = "（合成）"
                    out.append("| " + c["label"] + synth + " | " + c["type"] + " | ~" + c["id"] + "~ | " + sr + " | " + level + "：" + note + " |")

    out.append("\n## 动态列表与占位（spec 里保留空 section 或 combo 占位）\n")
    out.append("| 卡片 | 内容 | 数据来源 | M1 处理 |")
    out.append("| --- | --- | --- | --- |")
    out.append("| ~tp_col_list~ 收集点列表 | 按距离排序的收集点 + 行内「传送」 | 收集点扫描（game_snapshot） | 只画卡片标题 |")
    out.append("| ~tp_list~ 传送点 | tp 文件里的自定义点 + 行内「传送/×」；底部保存/刷新按钮已列入 spec | 本地 tp 目录 | 画两个按钮 |")
    out.append("| ~hm_timers~ 农田与建筑 | 农田状态徽标 + 生产队列倒计时 | 家园快照 | 只画卡片标题 |")
    out.append("| ~wd_puzzle~ 解密列表 | 附近玩法 + 「过去/解密/领奖」 | 解密扫描 | 只画卡片标题 |")
    out.append("| ~sk_all.ext~ 宿舍换装 | 每角色一个装扮下拉（~world_dorm::Draw~） | 宿舍协议/场景数据 | 画一个 disabled combo |")
    out.append("| ~st_about~ 关于 | 作者/声明/版本/GitHub 纯文案 | ~product.hpp~ | 空卡片 |")
    out.append("| 各卡片状态徽标 | ~wd_fps~ 实时 FPS、~cb_aura~ 击杀数、story/fishing/exploration 状态、skins 数量 | game_snapshot | M1 可不画或静态占位 |")

    out.append("\n## 手机上怎么验证（桌面装不了 APK，必须用户在手机上做）\n")
    out.append("1. 安装 infra 产出的 APK，按 README 开启 LSPosed 模块并勾选游戏包名，重启游戏/模块进程。\n")
    out.append("2. 悬浮窗出现后，依次点左侧 10 个页面，确认顺序为 战斗/自由移动/视觉/皮肤/角色/剧情/传送/世界/家园/设置。\n")
    out.append("3. 传送页确认有「常规与地图 / 大世界收集」两个 tab，且都能切换出内容。\n")
    out.append("4. 逐页展开卡片，对照本文件表格核对控件文案与数量；所有控件应为灰色禁用，悬停/副标题显示「暂未实现」。\n")
    out.append("5. 设置页应能看到：界面缩放、3 个热键行、保存/加载配置、关于卡片（空）；左栏底部应有剧情专注/全局总开关。\n")
    out.append("6. 验证交互：拖动悬浮窗、折叠、缩放 0.8~1.6，杀进程重开后应记住上次页面/位置/缩放。\n")
    out.append("7. 发现缺项时把「页面名 + 卡片名 + 控件文案」发给开发，按 sourceRef 回查 Kibo 源码。\n")
    out.append("\n> 说明：本文件只做静态抽取与实现难度标注，不含任何 C++/Java 实现代码。\n")
    doc = "\n".join(part.rstrip("\n") for part in out).replace("~", BT)
    (ROOT / "docs/ui-spec.md").write_text(doc, encoding="utf-8")
    print("wrote docs/ui-spec.md", (ROOT / "docs/ui-spec.md").stat().st_size, "bytes")

if __name__ == "__main__":
    main()
