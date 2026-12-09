#!/usr/bin/env bash
# Kibo LSPosed 模块 · M1 菜单骨架 一键构建（v0.1.1）
#   产物: build/kibo-module.apk + out/kibo-module.apk + /sdcard/Download/DSH-Go/Kibo-M1/
#   流程: native(libkibo.so) -> Xposed stub -> javac/dx -> aapt2(assets+menu.json+内置中文字体)
#         -> zip(jniLibs+dex) -> zipalign -> apksigner -> 自检
#   用法: tools/build_apk.sh [--clean] [--skip-native] [--verbose]
set -eo pipefail

# 构建串行化：多人/多进程同时构建会互相踩 build/ 目录（flock 阻塞等待）
if command -v flock >/dev/null 2>&1; then
  exec 9>/tmp/kibo-build.lock
  flock 9
fi

ROOT=$(cd "$(dirname "$0")/.." && pwd)
NDK=$ANDROID_NDK_HOME
[ -n "$NDK" ] || NDK=/root/workspace/ndk/android-ndk-r27c
SDK=$ANDROID_SDK_ROOT
[ -n "$SDK" ] || SDK=/usr/lib/android-sdk
BT=$SDK/build-tools/29.0.3
ANDROID_JAR=$SDK/platforms/android-23/android.jar
BUILD=$ROOT/build
PKG=com.kibo.module
APK_NAME=kibo-module.apk
FINAL_APK=$BUILD/$APK_NAME
OUT_APK=$ROOT/out/$APK_NAME
VERSION=0.1.1
VERSION_CODE=2
SHARE_DIR=/sdcard/Download/DSH-Go/Kibo-M1

CLEAN=0
SKIP_NATIVE=0
VERBOSE=0
for arg in "$@"; do
  case "$arg" in
    --clean) CLEAN=1 ;;
    --skip-native) SKIP_NATIVE=1 ;;
    --verbose) VERBOSE=1 ;;
    --lite) LITE=1 ;;
    --hookprobe) HOOKPROBE=1 ;;
    *) echo "未知参数: $arg" >&2; exit 2 ;;
  esac
done
if [ "${HOOKPROBE:-0}" = "1" ]; then
  APK_NAME=kibo-hookprobe.apk
elif [ "${LITE:-0}" = "1" ]; then
  APK_NAME=kibo-lite.apk
fi
FINAL_APK=$BUILD/$APK_NAME
OUT_APK=$ROOT/out/$APK_NAME

step() { printf '\n== %s\n' "$*"; }
ok()   { printf '   ok  %s\n' "$*"; }
die()  { printf '   FAIL %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- 环境
step "环境"
[ -f "$NDK/source.properties" ] || die "找不到 NDK: $NDK（可用 ANDROID_NDK_HOME 指定）"
[ -f "$ANDROID_JAR" ] || die "找不到 android.jar: $ANDROID_JAR"
for t in cmake ninja javac jar zip unzip readelf keytool clang++ sha256sum python3; do
  command -v "$t" >/dev/null 2>&1 || die "缺少工具: $t"
done
for t in "$BT/dx" "$BT/aapt2" "$BT/zipalign" "$BT/apksigner"; do
  [ -x "$t" ] || die "缺少 build-tools 工具: $t"
done
[ -f "$ROOT/assets/font/DroidSansFallback.ttf" ] || die "缺少内置中文字体 assets/font/DroidSansFallback.ttf"
ok "NDK $(grep -m1 Pkg.ReleaseName "$NDK/source.properties" | cut -d= -f2 | tr -d ' ') / $(basename "$BT")"

if [ "$CLEAN" = 1 ]; then
  rm -rf "$BUILD/native" "$BUILD/classes" "$BUILD/stub-classes" "$BUILD/assets" \
         "$BUILD/stage" "$BUILD/base.apk" "$BUILD/aligned.apk" "$BUILD/classes.dex" \
         "$FINAL_APK" "$OUT_APK"
fi
mkdir -p "$BUILD" "$BUILD/assets" "$BUILD/stage/lib/arm64-v8a" "$ROOT/out"

# ---------------------------------------------------------------- 1. libkibo.so
SO=$BUILD/native/libkibo.so
if [ "$SKIP_NATIVE" = 1 ]; then
  step "native: 跳过（--skip-native）"
  [ -f "$SO" ] || die "缺少已有产物 $SO"
else
  step "native: libkibo.so (arm64-v8a, EGL+ImGui+内置中文字体)"
  cmake -S "$ROOT/native" -B "$BUILD/native" -G Ninja -DKIBO_LITE=$([ "${LITE:-0}" = "1" ] && echo ON || echo OFF) -DKIBO_HOOKPROBE=$([ "${HOOKPROBE:-0}" = "1" ] && echo ON || echo OFF) \
    -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/native/cmake/android-aarch64.cmake" \
    -DKIBO_NDK="$NDK" \
    -DCMAKE_ASM_COMPILER=clang \
    -DCMAKE_ASM_COMPILER_TARGET=aarch64-linux-android26 \
    -DCMAKE_BUILD_TYPE=Release > "$BUILD/native-configure.log" 2>&1 \
    || { tail -30 "$BUILD/native-configure.log" >&2; die "cmake 配置失败"; }
  ninja -C "$BUILD/native" > "$BUILD/native-build.log" 2>&1 \
    || { grep -E 'error:|FAILED' "$BUILD/native-build.log" | head -25 >&2; die "libkibo.so 编译失败"; }
  [ -f "$SO" ] || die "libkibo.so 未生成"
  ok "libkibo.so $(du -h "$SO" | cut -f1)"
fi

# ---------------------------------------------------------------- 2. Xposed stub
step "XposedBridge API stub（compileOnly）"
XP_JAR=$BUILD/xposed-api-stub.jar
mkdir -p "$BUILD/stub-classes"
find "$ROOT/app/stub" -name '*.java' > "$BUILD/stub-sources.txt"
javac -nowarn --release 8 -Xlint:-options -cp "$ANDROID_JAR" -d "$BUILD/stub-classes" \
  @"$BUILD/stub-sources.txt" > "$BUILD/stub-javac.log" 2>&1 \
  || { tail -20 "$BUILD/stub-javac.log" >&2; die "stub 编译失败"; }
jar cf "$XP_JAR" -C "$BUILD/stub-classes" . >/dev/null
ok "xposed-api-stub.jar（$(wc -l < "$BUILD/stub-sources.txt") 个类）"

# ---------------------------------------------------------------- 3. Java -> dex
step "Java -> dex（javac --release 8 + dx）"
rm -rf "$BUILD/classes"; mkdir -p "$BUILD/classes"
find "$ROOT/app/src" -name '*.java' > "$BUILD/java-sources.txt"
javac -nowarn --release 8 -Xlint:-options -encoding UTF-8 \
  -cp "$ANDROID_JAR:$XP_JAR" -d "$BUILD/classes" @"$BUILD/java-sources.txt" \
  > "$BUILD/javac.log" 2>&1 \
  || { grep -E 'error:|错误:' "$BUILD/javac.log" | head -25 >&2; die "javac 失败"; }
rm -f "$BUILD/classes.dex"
"$BT/dx" --dex --output="$BUILD/classes.dex" "$BUILD/classes" > "$BUILD/dx.log" 2>&1 \
  || { tail -20 "$BUILD/dx.log" >&2; die "dx 失败"; }
[ -f "$BUILD/classes.dex" ] || die "classes.dex 未生成"
ok "$(wc -l < "$BUILD/java-sources.txt") 个 java 源文件 / classes.dex $(du -k "$BUILD/classes.dex" | cut -f1)KB"

# ---------------------------------------------------------------- 4. assets + aapt2
step "aapt2: manifest + assets（menu.json + 内置中文字体）"
cp -f "$ROOT/app/assets/xposed_init" "$BUILD/assets/xposed_init"
[ -s "$BUILD/assets/xposed_init" ] || die "app/assets/xposed_init 为空"
if [ -f "$ROOT/spec/menu.json" ]; then
  cp -f "$ROOT/spec/menu.json" "$BUILD/assets/menu.json"
  ok "assets/menu.json（spec/，$(du -k "$ROOT/spec/menu.json" | cut -f1)KB）"
else
  die "缺少 spec/menu.json"
fi

# RVA 表：运行期按包名取用（build/rva-db/*.rvdb，由 tools/rvadb/gen.py 生成）。
# 只打包 tools/rva-active.txt 里列出的表；其它 .rvdb 保留在磁盘上、不参与编译（不删除任何文件）。
mkdir -p "$BUILD/assets/rva"
if [ -f "$ROOT/tools/rva-active.txt" ]; then
  RVDB_LIST=$(grep -v '^[[:space:]]*#' "$ROOT/tools/rva-active.txt" | grep -v '^[[:space:]]*$')
else
  RVDB_LIST="com.manjuu.promilia com.manjuu.promilia.bilibili com.jimi.azurpromilia"
fi
for p in $RVDB_LIST; do
  src="$ROOT/build/rva-db/$p.rvdb"
  if [ -f "$src" ]; then cp -f "$src" "$BUILD/assets/rva/$p.rvdb"; fi
done
ok "assets/rva/（$(ls "$BUILD/assets/rva" 2>/dev/null | wc -l) 个表）"

mkdir -p "$BUILD/assets/font"
cp -f "$ROOT/assets/font/DroidSansFallback.ttf" "$BUILD/assets/font/DroidSansFallback.ttf"
cp -f "$ROOT/assets/font/ascii.ttf" "$BUILD/assets/font/ascii.ttf"
ok "assets/font/DroidSansFallback.ttf（$(du -k "$ROOT/assets/font/DroidSansFallback.ttf" | cut -f1)KB）"
# Kibo Lua 模块 + lua_catalog.json（运行时另一份编在 libkibo.so 里，见 native/src/lua/gen_kibo_assets.py；
# 这里打进 APK 供检查/后续 overlay 进程或热更新使用）
mkdir -p "$BUILD/assets/lua"
cp -f "$ROOT/assets/lua/"*.lua "$BUILD/assets/lua/"
cp -f "$ROOT/assets/lua/lua_catalog.json" "$BUILD/assets/lua/lua_catalog.json"
ok "assets/lua/（$(ls "$BUILD/assets/lua" | wc -l) 个文件，$(du -k "$ROOT/assets/lua" | cut -f1)KB）"
rm -f "$BUILD/base.apk"
"$BT/aapt2" link -o "$BUILD/base.apk" \
  -I "$ANDROID_JAR" \
  --manifest "$ROOT/app/AndroidManifest.xml" \
  -A "$BUILD/assets" \
  --min-sdk-version 26 --target-sdk-version 29 \
  --version-code "$VERSION_CODE" --version-name "$VERSION" \
  > "$BUILD/aapt2.log" 2>&1 || { tail -20 "$BUILD/aapt2.log" >&2; die "aapt2 link 失败"; }
ok "base.apk"

# ---------------------------------------------------------------- 5. 合并 + 对齐 + 签名
step "打包 dex + jniLibs，zipalign，apksigner"
rm -rf "$BUILD/stage"; mkdir -p "$BUILD/stage/lib/arm64-v8a"
cp -f "$BUILD/base.apk" "$BUILD/stage/work.apk"
cp -f "$BUILD/classes.dex" "$BUILD/stage/classes.dex"
cp -f "$SO" "$BUILD/stage/lib/arm64-v8a/libkibo.so"
( cd "$BUILD/stage" && zip -q -X work.apk classes.dex && zip -q -X -r work.apk lib ) \
  || die "zip 合并失败"

KS=$BUILD/keystore/kibo.jks
if [ ! -f "$KS" ]; then
  mkdir -p "$BUILD/keystore"
  keytool -genkeypair -keystore "$KS" -alias kibo -keyalg RSA -keysize 2048 \
    -validity 10000 -storepass android -keypass android \
    -dname "CN=Kibo M1, OU=Kibo, O=Kibo, C=CN" > "$BUILD/keytool.log" 2>&1 \
    || { cat "$BUILD/keytool.log" >&2; die "生成调试 keystore 失败"; }
  ok "生成调试 keystore（build/keystore/kibo.jks, pass=android）"
fi
"$BT/zipalign" -p -f 4 "$BUILD/stage/work.apk" "$BUILD/aligned.apk" >/dev/null \
  || die "zipalign 失败"
rm -f "$FINAL_APK" "$OUT_APK"
"$BT/apksigner" sign --ks "$KS" --ks-key-alias kibo \
  --ks-pass pass:android --key-pass pass:android \
  --min-sdk-version 26 --v1-signing-enabled true --v2-signing-enabled true \
  --out "$FINAL_APK" "$BUILD/aligned.apk" > "$BUILD/apksigner.log" 2>&1 \
  || { tail -20 "$BUILD/apksigner.log" >&2; die "apksigner 签名失败"; }
cp -f "$FINAL_APK" "$OUT_APK"
if [ -d /sdcard/Download/DSH-Go ]; then
  mkdir -p "$SHARE_DIR" 2>/dev/null || true
  cp -f "$FINAL_APK" "$SHARE_DIR/$APK_NAME" 2>/dev/null || true
fi
ok "已签名 build/$APK_NAME"

# ---------------------------------------------------------------- 6. 自检
step "自检"
FAIL=0
# 注意：脚本开了 pipefail，而 "readelf | grep -q" 会因 grep 提前退出给 readelf SIGPIPE(141)
# 导致假失败；这里在子 shell 里临时关掉 pipefail 再跑检查。
check() { if ( set +o pipefail; eval "$2" ); then ok "$1"; else printf '   FAIL %s\n' "$1"; FAIL=1; fi; }

check "libkibo.so 是 AArch64 ELF" "readelf -h '$SO' | grep -q 'Machine:.*AArch64'"
check "导出 JNI NativeBridge.nativeInit" "readelf -W --dyn-syms '$SO' | grep -q Java_com_kibo_overlay_NativeBridge_nativeInit"
check "导出 JNI NativeBridge.nativeRender" "readelf -W --dyn-syms '$SO' | grep -q Java_com_kibo_overlay_NativeBridge_nativeRender"
check "导出 JNI NativeBridge.nativeTouch" "readelf -W --dyn-syms '$SO' | grep -q Java_com_kibo_overlay_NativeBridge_nativeTouch"
check "导出 JNI NativeBridge.nativeFontInfo" "readelf -W --dyn-syms '$SO' | grep -q Java_com_kibo_overlay_NativeBridge_nativeFontInfo"
check "无 libc++_shared 依赖" "! readelf -d '$SO' | grep -q libc++_shared"
check "动态依赖只有系统库" "! readelf -d '$SO' | grep NEEDED | grep -vqE 'lib(c|m|dl|log|z|android|EGL|GLESv3)\.so'"
check "so 含中文悬浮窗文案" "grep -aq '悬浮窗骨架' '$SO'"
check "so 含内置字体候选" "grep -aq 'DroidSansFallback' '$SO'"
check "so 含 FONT FAIL 诊断串" "grep -aq 'FONT FAIL' '$SO'"
# 共享库允许未定义符号，dlopen 时才会失败（System.load 抛异常、JNI 全部不可用）。
# 必须保证没有我们自己命名空间的未定义符号（曾两次踩到：RawExport、world::ReasonFor）。
check "so 无未定义 kibo 符号" "! nm -D '$SO' | grep ' U ' | grep -q kibo"

check "APK 含 AndroidManifest.xml" "unzip -l '$FINAL_APK' | grep -q ' AndroidManifest.xml$'"
check "APK 含 classes.dex" "unzip -l '$FINAL_APK' | grep -q ' classes.dex$'"
check "APK 含 assets/xposed_init" "unzip -l '$FINAL_APK' | grep -q ' assets/xposed_init$'"
check "APK 含 assets/menu.json" "unzip -l '$FINAL_APK' | grep -q ' assets/menu.json$'"
check "APK 含内置中文字体" "unzip -l '$FINAL_APK' | grep -q ' assets/font/DroidSansFallback.ttf$'"
check "APK 含 assets/lua/lua_catalog.json" "unzip -l '$FINAL_APK' | grep -q ' assets/lua/lua_catalog.json$'"
check "APK 含 10 个 Kibo lua 模块" "[ \$(unzip -l '$FINAL_APK' | grep -c ' assets/lua/.*\\.lua$') -eq 10 ]"
check "APK 含 lib/arm64-v8a/libkibo.so" "unzip -l '$FINAL_APK' | grep -q ' lib/arm64-v8a/libkibo.so$'"
check "xposed_init = com.kibo.module.KiboEntry" "unzip -p '$FINAL_APK' assets/xposed_init | grep -q 'com.kibo.module.KiboEntry'"
check "menu.json 是 10 页 spec" "python3 -c \"import json,zipfile; print(len(json.loads(zipfile.ZipFile('$FINAL_APK').read('assets/menu.json'))['pages']))\" | grep -qx 10"
check "内置字体是含 glyf 的 sfnt" "python3 -c \"import zipfile,struct; d=zipfile.ZipFile('$FINAL_APK').read('assets/font/DroidSansFallback.ttf')[:12]; print(struct.unpack('>IH', d[0:6])[0])\" | grep -qx 65536"

for cls in com/kibo/module/KiboEntry com/kibo/overlay/MainActivity com/kibo/overlay/OverlayService com/kibo/overlay/NativeBridge com/kibo/overlay/KiboOverlayView com/kibo/overlay/BallView; do
  check "dex 含 L$cls;" "grep -aq \"L$cls;\" '$BUILD/classes.dex'"
done

check "字体字形范围覆盖全部 UI/菜单文案" "python3 '$ROOT/tools/check_font_ranges.py' > '$BUILD/font-ranges.log' 2>&1"
"$BT/aapt2" dump badging "$FINAL_APK" > "$BUILD/badging.txt" 2>/dev/null
check "包名 $PKG" "grep -q \"^package: name='$PKG'\" '$BUILD/badging.txt'"
check "versionName $VERSION" "grep -q \"versionName='$VERSION'\" '$BUILD/badging.txt'"
check "launcher = com.kibo.overlay.MainActivity" "grep -q \"launchable-activity: name='com.kibo.overlay.MainActivity'\" '$BUILD/badging.txt'"
check "minSdk 26" "grep -q \"sdkVersion:'26'\" '$BUILD/badging.txt'"
check "targetSdk 29" "grep -q \"targetSdkVersion:'29'\" '$BUILD/badging.txt'"
check "native-code arm64-v8a" "grep -q \"native-code: 'arm64-v8a'\" '$BUILD/badging.txt'"
check "声明 SYSTEM_ALERT_WINDOW" "grep -q SYSTEM_ALERT_WINDOW '$BUILD/badging.txt'"

"$BT/aapt2" dump xmltree "$FINAL_APK" --file AndroidManifest.xml > "$BUILD/xmltree.txt" 2>/dev/null
check "manifest 含 xposedmodule" "grep -q xposedmodule '$BUILD/xmltree.txt'"
check "manifest xposedscope 含 3 个包" "grep -q 'com.manjuu.promilia' '$BUILD/xmltree.txt' && grep -q 'com.jimi.azurpromilia' '$BUILD/xmltree.txt'"
check "manifest 含 OverlayService" "grep -q OverlayService '$BUILD/xmltree.txt'"

if "$BT/apksigner" verify --min-sdk-version 26 "$FINAL_APK" > "$BUILD/verify.log" 2>&1; then
  ok "apksigner verify 通过（v1+v2）"
else
  printf '   FAIL apksigner verify\n'; tail -5 "$BUILD/verify.log" >&2; FAIL=1
fi

[ "$FAIL" = 0 ] || die "自检有失败项"

step "完成"
printf '   APK:    %s\n' "$FINAL_APK"
printf '   副本:   %s\n' "$OUT_APK"
printf '   分享:   %s\n' "$SHARE_DIR/$APK_NAME"
printf '   大小:   %s\n' "$(du -h "$FINAL_APK" | cut -f1)"
printf '   SHA256: %s\n' "$(sha256sum "$FINAL_APK" | cut -d' ' -f1)"