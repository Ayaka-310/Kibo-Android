#!/usr/bin/env bash
# hook 后端自检（ShadowHook 2.0.1 静态集成）
#   1) 桌面侧：编译并运行 gate 蹦床单测（宿主 aarch64），校验机器码布局与开关分支
#   2) 手机侧：构建 hooktest_runner，用 /system/bin/linker64 直接跑
#      （hook 本地函数 / 函数中间地址 / libc getpid + trampoline + 批量卸载）
#   3) 产物校验：libkibo.so 静态链入 ShadowHook 与 trampoline/island 机制
# 前置：已跑过 tools/build_apk.sh（build/native 已 configure），否则本脚本先配置。
set -eo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
BUILD=$ROOT/build/native
NDK=$ANDROID_NDK_HOME
[ -n "$NDK" ] || NDK=/root/workspace/ndk/android-ndk-r27c
SO=$BUILD/libkibo.so

step() { printf '\n== %s\n' "$*"; }
ok()   { printf '   ok  %s\n' "$*"; }
die()  { printf '   FAIL %s\n' "$*" >&2; exit 1; }

if [ ! -f "$BUILD/build.ninja" ]; then
  step "配置 build/native"
  cmake -S "$ROOT/native" -B "$BUILD" -G Ninja \
    -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/native/cmake/android-aarch64.cmake" \
    -DKIBO_NDK="$NDK" \
    -DCMAKE_ASM_COMPILER=clang -DCMAKE_ASM_COMPILER_TARGET=aarch64-linux-android26 \
    -DCMAKE_BUILD_TYPE=Release > "$BUILD/hooktest-configure.log" 2>&1 \
    || { tail -20 "$BUILD/hooktest-configure.log" >&2; die "cmake 配置失败"; }
fi

# ---------------------------------------------------------------- 1. 桌面侧
step "桌面侧：gate 蹦床单测"
if [ "$(uname -m)" = "aarch64" ]; then
  clang++ -O2 -std=c++17 -I "$ROOT/native/src" \
    "$ROOT/native/src/hooktest/desktop/desktop_selftest.cpp" -o "$BUILD/desktop_hooktest" \
    || die "桌面单测编译失败"
  "$BUILD/desktop_hooktest" | sed 's/^/   /'
else
  printf '   skip（宿主 %s != aarch64）\n' "$(uname -m)"
fi

# ---------------------------------------------------------------- 2. 手机侧
step "手机侧：hooktest_runner"
ninja -C "$BUILD" hooktest_runner > "$BUILD/hooktest-runner-build.log" 2>&1 \
  || { grep -E 'error:|FAILED|undefined' "$BUILD/hooktest-runner-build.log" | head -20 >&2; die "hooktest_runner 编译失败"; }
ok "hooktest_runner $(du -h "$BUILD/hooktest_runner" | cut -f1)"
if [ -x /system/bin/linker64 ]; then
  if ! /system/bin/linker64 "$BUILD/hooktest_runner" 2>"$BUILD/hooktest-stderr.log" \
      | tee "$BUILD/hooktest-report.json"; then
    cat "$BUILD/hooktest-stderr.log" >&2
    die "hooktest_runner 运行失败（报告见上）"
  fi
  python3 - "$BUILD/hooktest-report.json" <<'EOF' || die "自检报告不含 ok:true"
import json, sys
runs = [json.loads(line) for line in open(sys.argv[1]) if line.strip()]
if not runs or not all(d.get("ok") for d in runs):
    sys.exit(1)
print("   ok  %d 项自检全部通过（%s，连跑 %d 次）" %
      (len(runs[-1].get("tests", [])), runs[-1].get("backend", "?"), len(runs)))
EOF
else
  printf '   skip（无 /system/bin/linker64，不在 Android 上）\n'
fi

# ---------------------------------------------------------------- 3. 产物校验
step "产物校验：libkibo.so"
[ -f "$SO" ] || die "缺少 $SO（先跑 tools/build_apk.sh）"
readelf -h "$SO" | grep -q 'Machine:.*AArch64' || die "libkibo.so 不是 AArch64"
ok "AArch64 ELF"
nm "$SO" > "$BUILD/hooktest-nm.txt" 2>/dev/null || true
for sym in shadowhook_hook_func_addr shadowhook_unhook sh_trampo_alloc_between sh_enter_alloc sh_switch_hook; do
  grep -q " $sym\$" "$BUILD/hooktest-nm.txt" || die "静态链接缺少符号 $sym"
done
ok "ShadowHook + trampoline/island 机制已静态链入"
grep -aq 'shadowhook version 2.0.1' "$SO" || die "缺少 ShadowHook 版本串"
ok "版本串 shadowhook version 2.0.1"
objdump -d --disassemble=sh_trampo_alloc_between "$SO" > "$BUILD/hooktest-objdump.txt" 2>/dev/null || true
grep -qE '\bret\b' "$BUILD/hooktest-objdump.txt" || die "objdump 未找到 sh_trampo_alloc_between 的代码"
ok "objdump: sh_trampo_alloc_between 是可执行跳板分配代码"
readelf -d "$SO" > "$BUILD/hooktest-dynamic.txt"
if grep -q 'libc++_shared' "$BUILD/hooktest-dynamic.txt"; then
  die "引入 libc++_shared 依赖"
fi
ok "无 libc++_shared 依赖"

printf '\nhook 后端自检通过\n'
