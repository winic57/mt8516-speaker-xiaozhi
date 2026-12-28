#!/bin/sh
# build.sh —— 叮咚 mini2 小智控制台构建入口（基线：x1-webui 0.2.3 / df65b5d）
#
# 与 x1-xiaozhi/build.sh 同一套约定：固定 zig 0.17.1、固定 target 2.23、
# 不用 -static（zig 对该 target 拒绝）、不写 BUILD_TIME（会破坏增量）。
# 本仓库只有 5 个 .cpp，依赖判断用"源文件/头文件比 .o 新"，不引入 .d 解析。
#
# ★ 版本号走 build/gen/version.h（内容变了才重写），不用 -DXW_VERSION。
#   原因（2026-12-13 踩到）：define 在命令行上，只改 VERSION 不会让任何 .cpp 变旧，
#   于是"版本升了、二进制里还是旧号"——部署后日志照样打 version=0.1.0。
#   放进头文件后，它的 mtime 参与下面的依赖判断，改版本就全量重编（5 个文件，几秒）。
#
# 用法：
#   sh build.sh          # 增量
#   sh build.sh clean    # 清产物后全量
#   sh build.sh check    # 只做语法检查
set -e
cd "$(dirname "$0")"

: "${ZIG_GLOBAL_CACHE_DIR:=$PWD/.zig_cache}"
: "${ZIG_LOCAL_CACHE_DIR:=$ZIG_GLOBAL_CACHE_DIR}"
export ZIG_GLOBAL_CACHE_DIR ZIG_LOCAL_CACHE_DIR

if [ -z "${ZIG:-}" ]; then
  if command -v zig >/dev/null 2>&1; then ZIG=zig
  else ZIG="python -m ziglang"; fi
fi

VERSION=$(cat VERSION 2>/dev/null || echo 0.0.0)
TARGET=aarch64-linux-gnu.2.23
OUT=build/dingdong_webui
OBJ=build/obj
GEN=build/gen
VH="$GEN/version.h"
mkdir -p "$GEN"
NEW_VH="#define XW_VERSION \"$VERSION\""
if [ ! -f "$VH" ] || [ "$(cat "$VH")" != "$NEW_VH" ]; then
    printf '%s\n' "$NEW_VH" > "$VH"
fi
DEFS="-include $VH"
FLAGS="-target $TARGET -std=c++17 -O2 -I src $DEFS -Wall -Wextra -Wno-unused-parameter"

if [ "$1" = "clean" ]; then
    rm -rf "$OBJ" "$OUT"
    echo "[build] 已清理"
fi

mkdir -p "$OBJ"

if [ "$1" = "check" ]; then
    $ZIG c++ -target $TARGET -std=c++17 -fsyntax-only -I src $DEFS -Wall -Wextra -Wno-unused-parameter src/*.cpp
    echo "[build] 语法检查通过"
    exit 0
fi

newest_hdr=$(ls -t src/*.h "$VH" 2>/dev/null | sed -n 1p)

objs=""
pending=""
for c in src/*.cpp; do
    n=${c##*/}
    o="$OBJ/${n%.cpp}.o"
    objs="$objs $o"
    need=0
    if [ ! -f "$o" ]; then need=1; fi
    if [ "$c" -nt "$o" ]; then need=1; fi
    if [ -n "$newest_hdr" ] && [ "$newest_hdr" -nt "$o" ]; then need=1; fi
    if [ "$need" = "1" ]; then pending="$pending $c|$o"; fi
done

n=0
for p in $pending; do
    c=${p%%|*}
    o=${p##*|}
    echo "[build] cc ${c##*/}"
    $ZIG c++ $FLAGS -c "$c" -o "$o"
    n=$((n + 1))
done

echo "[build] version=$VERSION 重编 $n 个"
$ZIG c++ -target $TARGET -std=c++17 -O2 -o "$OUT" $objs -pthread
ls -l "$OUT"
echo "[build] 完成：$OUT"
