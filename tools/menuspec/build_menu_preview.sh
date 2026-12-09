#!/usr/bin/env bash
# 构建 CPU 预览器并每组生成一张 PNG（无需 GL，用于人工检查排版/字体/配色）。
# 用法: tools/menuspec/build_menu_preview.sh [预览器参数...]
set -euo pipefail
cd "$(dirname "$0")/../.."

CXX="${CXX:-g++}"
OUT="${OUT:-build/menu_ui_preview}"

"$CXX" -std=c++17 -O2 -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS \
  -I native/third_party/imgui -I native/include -I native/src -I tools/menuspec \
  tools/menuspec/menu_ui_preview.cpp native/src/menu_ui.cpp native/src/json.cpp \
  native/third_party/imgui/imgui.cpp native/third_party/imgui/imgui_draw.cpp \
  native/third_party/imgui/imgui_tables.cpp native/third_party/imgui/imgui_widgets.cpp \
  -o "$OUT"

if [ "$#" -gt 0 ]; then
  "$OUT" "$@"
  exit 0
fi

"$OUT" --page 0 --out build/menu_preview_battle.png
"$OUT" --page 6 --tab 0 --out build/menu_preview_teleport_map.png
"$OUT" --page 6 --tab 1 --out build/menu_preview_teleport_collect.png
"$OUT" --page 9 --out build/menu_preview_settings.png
"$OUT" --page 0 --scale 1.6 --out build/menu_preview_scale16.png
