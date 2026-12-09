#!/usr/bin/env bash
# RVA 表一键更新：重生成 -> 校验 -> 汇总报告
#   tools/rvadb/update.sh <包名|pc> [dump.cs 路径]
#   tools/rvadb/update.sh --all
# 只输出必要信息；出错退出非 0。
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SRC_ROOT="/storage/emulated/0/蓝原"
ANDROID_PKGS=("com.manjuu.promilia" "com.manjuu.promilia.bilibili" "com.jimi.azurpromilia")

die() { echo "ERROR: $*" >&2; exit 1; }

gen_one() {  # $1=pkg  $2=dump.cs
  echo "[1/3] 生成 $1"
  python3 "$HERE/gen.py" --pkg "$1" --dump "$2"
}

check_one() {  # $1=pkg；校验失败不中断，最后统一返回非 0
  local rc=0
  echo "[2/3] 校验 $1"
  python3 "$HERE/validate.py" --pkg "$1" || rc=1
  python3 "$HERE/parity.py" --pkg "$1" || rc=1
  return $rc
}

if [ "${1:-}" = "--all" ]; then
  for p in "${ANDROID_PKGS[@]}"; do
    d="$SRC_ROOT/$p/dump.cs"
    [ -f "$d" ] || die "缺 dump.cs: $d"
    gen_one "$p" "$d"
  done
  d="$SRC_ROOT/pc/dump.cs"
  [ -f "$d" ] || die "缺 dump.cs: $d"
  echo "[1/3] 生成 pc"
  python3 "$HERE/gen.py" --pkg pc --dump "$d" --platform pc
  for p in "${ANDROID_PKGS[@]}"; do
    check_one "$p"
  done
  echo "[3/3] 汇总报告"
  python3 "$HERE/report.py"
  exit 0
fi

pkg="${1:-}"
[ -n "$pkg" ] || die "用法: update.sh <包名|pc> [dump.cs 路径]，或 update.sh --all"
dump="${2:-}"
if [ -z "$dump" ]; then
  dump="$SRC_ROOT/$pkg/dump.cs"
elif [ -d "$dump" ]; then
  dump="$dump/dump.cs"
fi
[ -f "$dump" ] || die "缺 dump.cs: $dump"

if [ "$pkg" = "pc" ]; then
  echo "[1/2] 生成 pc"
  python3 "$HERE/gen.py" --pkg pc --dump "$dump" --platform pc
  echo "[2/2] 汇总报告（PC 只做名字对拍，不跑 ELF/script 校验）"
  python3 "$HERE/report.py"
else
  rc=0
  gen_one "$pkg" "$dump"
  check_one "$pkg" || rc=1
  echo "[3/3] 汇总报告"
  python3 "$HERE/report.py"
  exit $rc
fi