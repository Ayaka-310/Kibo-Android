#!/usr/bin/env bash
# Lua 桥离线自检：用游戏同款 libxlua.so 在独立进程里跑 hook + 注入。
# 验证：return 1+2 -> "3"、字符串返回、error 错误串、栈还原。
# 前置：libxlua.so 路径可用 KIBO_XLUA_SRC 指定（默认官服安装目录）。
set -eo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
BUILD=$ROOT/build/native
SRC=${KIBO_XLUA_SRC:-/storage/emulated/0/蓝原/com.manjuu.promilia/lib/arm64-v8a/libxlua.so}
LIB=$BUILD/luatest/libxlua.so

step() { printf '\n== %s\n' "$*"; }
ok()   { printf '   ok  %s\n' "$*"; }
die()  { printf '   FAIL %s\n' "$*" >&2; exit 1; }

[ -f "$BUILD/build.ninja" ] || die "先跑 tools/build_apk.sh（build/native 未配置）"
[ -f "$SRC" ] || die "找不到 libxlua.so: $SRC（用 KIBO_XLUA_SRC=... 指定）"

step "构建 luatest_runner"
flock /tmp/kibo-build.lock ninja -C "$BUILD" luatest_runner > "$BUILD/luatest-build.log" 2>&1 \
  || { grep -E 'error:|FAILED|undefined' "$BUILD/luatest-build.log" | head -20 >&2; die "luatest_runner 编译失败"; }
ok "luatest_runner"

step "运行（真实 libxlua：hook lua_pcallk + 注入）"
mkdir -p "$BUILD/luatest"
cp -f "$SRC" "$LIB"
[ -x /system/bin/linker64 ] || die "不在 Android 上（缺 /system/bin/linker64）"
KIBO_LUA_LIB="$LIB" /system/bin/linker64 "$BUILD/luatest_runner" 2>"$BUILD/luatest-stderr.log" \
  | tee "$BUILD/luatest-report.json"
python3 - "$BUILD/luatest-report.json" <<'EOF' || die "Lua 桥自检未通过（报告见上）"
import json, sys
d = json.load(open(sys.argv[1]))
if not d.get("ok"):
    sys.exit(1)
print("   ok  %d 项全过（Lua %s）" % (len(d.get("cases", [])), d.get("luaVersion", "?")))
EOF

printf '\nLua 桥离线自检通过\n'
