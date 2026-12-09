#!/usr/bin/env bash
# 构建并运行菜单渲染桌面桩（无 GL；只验证结构化 ImGui 调用覆盖）。
# 用法: tools/menuspec/build_menu_stub.sh [spec/menu.json]
set -euo pipefail
cd "$(dirname "$0")/../.."

CXX="${CXX:-g++}"
OUT="${OUT:-build/menu_ui_stub}"
SPEC="${1:-spec/menu.json}"

"$CXX" -std=c++17 -O1 -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS -DKIBO_MENU_UI_STATS \
  -I native/third_party/imgui -I native/include -I native/src \
  tools/menuspec/menu_ui_stub.cpp native/src/menu_ui.cpp native/src/json.cpp \
  native/third_party/imgui/imgui.cpp native/third_party/imgui/imgui_draw.cpp \
  native/third_party/imgui/imgui_tables.cpp native/third_party/imgui/imgui_widgets.cpp \
  -o "$OUT"

"$OUT" "$SPEC"
