# spec/menu.json v1 —— Kibo 菜单结构

由 `tools/menuspec/extract.py` 从 Kibo 源码**静态抽取**生成，供安卓悬浮窗 ImGui 菜单消费。
M1 阶段所有控件一律渲染为 disabled（原因：暂未实现），本 spec 只描述排布与元数据，不含实现。

## 生成

```bash
python3 tools/menuspec/extract.py        # 读取 Kibo 源码，重写 spec/menu.json 并自检
```

来源（只读，不修改 Kibo）：

| 用途 | 文件 |
| --- | --- |
| 10 页页名/图标 | `include/kibo/menu.hpp:39-40` |
| 页面/卡片/控件顺序与中文标签 | `src/menu_draw.inl:313-875`（`switch (state.ui_page)`） |
| 控件 id、kind、默认值、范围、options、可用后端 | `src/features/*_catalog.json`（`features` 数组，168 项） |
| 原生菜单项（总开关/界面缩放/热键） | `src/application.cpp:139-146` |
| 模块/tick 名称（仅用于实现标注） | `src/features/lua_catalog.json` 的 `modules`/`schedules` |

## 结构

```jsonc
{
  "version": 1,
  "source": "Kibo 1.0.0 (menu_draw.inl + *_catalog.json + lua_catalog.json)",
  "pages": [                    // 10 项，顺序 = menu.hpp pages[]
    {
      "id": "battle", "label": "战斗", "order": 0,
      "tabs": [                 // 无页内 tab 的页面固定一个 {"id":"main","label":""}
        {
          "id": "main", "label": "",
          "sections": [         // Kibo 的一张 Card = 一个 section（含扩展折叠卡）
            {
              "id": "cb_main", "label": "战斗",
              "controls": [
                {
                  "id": "battle.god", "type": "toggle", "label": "无敌",
                  "default": false,
                  "sourceRef": "src/menu_draw.inl:316"
                }
              ]
            }
          ]
        }
      ]
    }
  ]
}
```

- **页内 tab**：目前只有「传送」页有 2 个 tab：`map`（常规与地图）/ `collect`（大世界收集），
  标签取自 `menu_draw.inl:483-486`。
- **section = Card**：`id` 直接用 Kibo 的 `menu::Card` id（`cb_main`、`vs_esp`…）。
- **扩展折叠卡**：源码里 `if (extensions && CollapsingHeader("…（扩展）"))` 的块被提升为同级
  section，id 为 `<父卡>.ext`，label 为折叠标题。Kibo 默认 `ui.extensions=false` 时这些内容是
  隐藏的；本 spec 为了「控件不漏」仍然列出，消费方可自行决定是否按 `ui.extensions` 隐藏。
- **空 section**（`tp_col_list`、`tp_list`、`hm_timers`）：这些是数据驱动的动态列表，见下文「已知缺口」。

## 字段

| 字段 | 说明 |
| --- | --- |
| `id` | 与 Kibo 设置 key 一致（`kibo-settings.json` 的 key：`battle.god`、`movement.fpsUnlock`…） |
| `type` | `toggle` / `slider` / `int` / `combo` / `button` / `input` / `text` |
| `label` | Kibo 菜单内显示的中文原文（取自 `toggle()/number()/action_button()` 的实参）；失败时回退 catalog 英文标签 |
| `default` | catalog 的 `default`；原生项（`app.*`）取 application.cpp（master=true, storyFocus=false, uiScale=1.0）。button 无此字段 |
| `min`/`max`/`step` | 菜单实际使用的范围：`number(..., min, max)` 实参优先，缺省回退 catalog |
| `unit` | 从 `number()` 的格式串提取（`"%.0f m"`→`m`、`"%.1f x"`→`x`），无单位则省略 |
| `options` | combo 用：`[{"value":0,"label":"全部"}, …]`；`movement.collectGroup` 的 8 个分类来自 `menu_draw.inl:499` |
| `visibleWhen` | `{"id":"<另一控件 id>","equals":true}`；只用于源码中真的按开关显示的分支：`world.unlockAllHeroes`（角色页 5 项）、`world.unlockDormSkins`（宿舍换装） |
| `sourceRef` | `src/menu_draw.inl:<行号>`，行号指向 `toggle()/number()/…` 或数组定义行，便于逐项核对 |

类型映射：catalog `kind` → `toggle/number/integer/action/text` = `toggle/slider/int/button/text`。
菜单展示方式导致的覆盖见 `extract.py` 的 `TYPE_OVERRIDE`（`collectGroup`→combo、`timeMinutes`→slider、
坐标→slider、快捷键行→input）。

## 非 Kibo 设置 key 的合成 id（消费方按 button 渲染即可）

| id | 来源 |
| --- | --- |
| `ui.collection.scan` | 传送页「扫描全图」（`menu_draw.inl:490`） |
| `ui.teleportPoints.save` / `.refresh` | 传送页「保存当前坐标」「刷新」（640/642） |
| `ui.config.save` / `.load` | 设置页「保存配置」「加载配置」（858/859） |
| `hotkey.app.menu` / `hotkey.app.master` / `hotkey.app.storyFocus` | 设置页热键行；对应 Kibo 持久化 key `hotkey.<id>.vk/.mod/.hold`（856-857） |
| `utility.timeMinutes.preset.360/720/1080/0` | 世界页时间快捷按钮（清晨/正午/黄昏/午夜，676 行） |

`movement.readPosition` 虽是 catalog 里的 action，但菜单里由「读取当前位置」按钮触发（610 行）。

## 已知缺口（不影响 M1 出菜单，消费方需要时再补）

1. **动态列表**：`tp_col_list`（收集点）、`tp_list`（自定义传送点）、`hm_timers`（农田/生产队列）、
   `wd_puzzle`（附近解密列表）的行数据来自 game_snapshot，行内还有「传送/删除/领奖」按钮；
   v1 只保留卡片壳（`tp_list` 保留保存/刷新按钮）。宿舍换装由 `world_dorm::Draw()` 每角色动态
   生成下拉，spec 用 `world.selections`（combo，无 options）占位。
2. **一按钮两态**：`story.storySkipAll/stopSkipAll`、`exploration.start/stop` 在 Kibo 是同一按钮
   随状态换文案，spec 里列成两个 button，消费方可自行按状态二选一。
3. **侧栏全局开关**：`app.master/app.storyFocus` 在 Kibo 是左栏常驻开关（246-248 行），不在任何
   页面里；spec 放在「设置 → 全局开关（Kibo 侧栏）」section。剧情页另有一个 `app.storyFocus` 开关
   （443 行），因此该 id 在 spec 中出现两次，属 Kibo 原样。
4. **热键绑定**：除 `world.mapTeleport`（input 行）与设置页 3 个热键行外，其余带热键的
   toggle/button 在 Kibo 里内嵌按键绑定组件；M1 全部禁用，spec 不单列绑定控件。
5. **关于页**：只有静态文案（作者/版本/GitHub），无控件，保留空 section `st_about`。

## 自检（extract.py 每次运行都会做）

- 10 页页名与 `menu.hpp` 一致；
- 168 个 catalog 菜单项 + 4 个原生项 + `world.selections` 全部出现在 spec 中（当前共 185 个控件）；
- 每个 `sourceRef` 行号在 1..935 内且该行确实含对应 id（合成 id 除外）；
- slider/int 的 `min<=max`、`default` 在范围内；combo 至少带 options（动态宿舍除外）。

当前结果：`pages=10 controls=185 unique=184 dup=1`（dup 为上述 `app.storyFocus`）。

## 配套文档

- `docs/ui-spec.md`：逐页功能清单 + Kibo 源码位置 + 安卓实现难点标注（ESP/每帧 hook/协议/Lua 模块），
  由 `python3 tools/menuspec/gen_uipspec.py` 从 `spec/menu.json` 生成，改动 spec 后重跑即可。
- `menu.json` 是确定性的：同一份 Kibo 源码重跑 `extract.py` 输出字节一致（已校验）。

## 消费方注意（infra）

- 顶层/页/tab/section/control 的字段严格按 `docs/MENU_SPEC.md`，没有额外字段；
  `spec/menu.json` 里的 `sourceRef` 可忽略，`visibleWhen` 目前只依赖 `world.unlockAllHeroes` 与
  `world.unlockDormSkins` 两个开关（M1 都是 disabled，按默认值渲染即可）。
- 空 `sections[].controls`（`tp_list` 除外有 2 个按钮）表示动态列表，M1 建议只画卡片标题。
