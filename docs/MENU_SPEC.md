# 菜单 spec 契约（M1 阶段）

用户已确认 M1 只做**菜单**：界面照 Kibo 排布，**所有功能控件一律禁用**（灰色 + 原因"暂未实现"），不实现任何游戏功能。

## 文件
- `spec/menu.json`：机器可读菜单结构（menuspec 产出，infra 消费）
- `spec/README.md`：来源与抽取说明

## menu.json 结构（v1）

```jsonc
{
  "version": 1,
  "source": "Kibo 1.0.0 (menu_draw.inl + *_catalog.json + lua_catalog.json)",
  "pages": [
    {
      "id": "battle", "label": "战斗", "order": 0,
      "tabs": [                       // 无 tab 的页面给一个默认 tab {"id":"main","label":""}
        {
          "id": "main", "label": "",
          "sections": [
            {
              "id": "cb_main", "label": "战斗",
              "controls": [
                {
                  "id": "battle.god",        // 与 Kibo 设置 key 一致
                  "type": "toggle",          // toggle|slider|int|combo|button|input|text
                  "label": "无敌",
                  "default": false,          // slider/int 为数值
                  "min": 1, "max": 20, "step": 1, "unit": "%",   // slider/int 用
                  "options": [ {"value": 0, "label": "选项"} ],  // combo 用
                  "visibleWhen": {"id": "battle.god", "equals": true}, // 可选
                  "sourceRef": "src/menu_draw.inl:315"              // 可选，便于核对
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

## 页面顺序（Kibo include/kibo/menu.hpp:39）
战斗 / 自由移动 / 视觉 / 皮肤 / 角色 / 剧情 / 传送 / 世界 / 家园 / 设置

## M1 渲染规则
1. 左侧页面导航（10 项），页内有 tab 时显示 tab 条，下面是卡片分区。
2. 所有 toggle/slider/combo/button/input 一律渲染成 disabled 态；点击不生效。
3. 每个禁用控件悬停/副标题显示原因：`暂未实现`。
4. 页面顶部显示一行状态：`菜单骨架 · 功能未启用`。
5. 支持拖动、折叠、缩放（0.8~1.6），记忆上次位置/页面/缩放（存 SharedPreferences）。
6. 中文字体：优先 /system/fonts/NotoSansCJK-Regular.ttc，缺失时回退系统字体族。
