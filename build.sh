#!/bin/sh
# build.sh —— xiaozhi (天猫精灵 X1 -> 叮咚 mini2 移植) 构建入口
#
# 本机没有 make（MSYS/PortableGit），参数固化在这里。
#
# 与 x1va 的 scripts/build-aarch64.sh 相比，多做了两件事（都是为了速度）：
#   1) 精确头文件依赖：编译时用 -MMD 生成 .d，改一个 .h 只重编真正 include 它的文件。
#      x1va 的做法是"任一 .h 变就全量重编"，27 个文件要 3 分 19 秒。
#   2) 并行编译：4 核跑 -P4，单文件约 7 秒。
# 沿用 x1va 的既有约定：分文件 .o + mtime 跳过、生成头放时间戳、
# 必须设 ZIG_*_CACHE_DIR、C 用 cc 驱动、C++ 用 c++ 驱动、target 固定 2.23。
#
# 用法：
#   sh build.sh            # 增量构建（默认并行）
#   sh build.sh clean      # 清产物后全量
#   sh build.sh check      # 只做语法检查
#   sh build.sh objs       # 只编译不链接（开发迭代用：省掉 ~36 秒链接）
#   JOBS=1 sh build.sh     # 关闭并行（排查编译错误时看完整输出）
set -e
cd "$(dirname "$0")"

: "${ZIG_GLOBAL_CACHE_DIR:=$PWD/.zig_cache}"
: "${ZIG_LOCAL_CACHE_DIR:=$ZIG_GLOBAL_CACHE_DIR}"
export ZIG_GLOBAL_CACHE_DIR ZIG_LOCAL_CACHE_DIR

JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
case "$JOBS" in ''|*[!0-9]*) JOBS=2 ;; esac
[ "$JOBS" -lt 1 ] && JOBS=1

TARGET=aarch64-linux-gnu.2.23
# WSL 用 /mnt/d；Git Bash/MSYS 用 /d。两条路径都只读引用宿主机工具/上游头文件。
# 编译器：Zig 0.17.1。可通过 ZIG 指定可执行文件，否则依次查找 PATH 中的 zig / python -m ziglang。
if [ -z "${ZIG:-}" ]; then
  if command -v zig >/dev/null 2>&1; then ZIG=zig
  else ZIG="python -m ziglang"; fi
fi
export ZIG
VERSION=$(cat VERSION 2>/dev/null || echo 0.4.0)

OPUS_DIR=third_party/opus-1.4
# faad2（AAC-LC 解码，DLNA 投送网易云时要用）。vendored，见 third_party/dlna/PATCHES.md。
FAAD_DIR=third_party/dlna/faad2-master
# TFLM（DTLN-aec 推理用）。预编译静态库随仓库提供；官方发布包不含完整的外部头文件树。
# 重新编译本机语音核心时，请通过 TFLM_SRC / TFLM_VENDOR 指向兼容的 TensorFlow Lite Micro 源码与依赖：
#   TFLM_SRC    = tflite-micro 源码根（含 third_party/ruy）
#   TFLM_VENDOR = 含 flatbuffers-src/include 与 gemmlowp 的目录
: "${TFLM_SRC:?请设置 TFLM_SRC 指向兼容的 TensorFlow Lite Micro 源码根目录}"
: "${TFLM_VENDOR:?请设置 TFLM_VENDOR 指向含 flatbuffers-src 与 gemmlowp 的目录}"
TFLM_LIB=third_party/tflm/libtensorflow-microlite.a
TFLM_INC="-I$TFLM_SRC -I$TFLM_SRC/third_party/ruy -I$TFLM_VENDOR/flatbuffers-src/include -I$TFLM_VENDOR/gemmlowp"
OPUS_INC="-I$OPUS_DIR -I$OPUS_DIR/include -I$OPUS_DIR/silk -I$OPUS_DIR/celt -I$OPUS_DIR/silk/float"
FAAD_INC="-I$FAAD_DIR/include -I$FAAD_DIR/libfaad"
# dr_libs 单头解码库（dr_mp3/dr_flac/dr_wav）+ minimp4，都在 third_party/dlna 下
DRLIB_INC="-Ithird_party/dlna"

# noise-c（Sendspin 的 Noise KKpsk2 密码原语：ChaChaPoly / SHA256 / Curve25519）。
# 只 vendored 用到的 19 个 .c 与 include/noise 头（约 0.6MB）；未用算法由
# src/noise_stubs.cpp 补空实现（链接期 noise-c 查表要求符号存在）。
NC_DIR=third_party/noise-c
NC_SRC="$NC_DIR/src/protocol/cipherstate.c $NC_DIR/src/protocol/dhstate.c \
        $NC_DIR/src/protocol/errors.c $NC_DIR/src/protocol/handshakestate.c \
        $NC_DIR/src/protocol/hashstate.c $NC_DIR/src/protocol/internal.c \
        $NC_DIR/src/protocol/names.c $NC_DIR/src/protocol/patterns.c \
        $NC_DIR/src/protocol/rand_os.c $NC_DIR/src/protocol/randstate.c \
        $NC_DIR/src/protocol/signstate.c $NC_DIR/src/protocol/symmetricstate.c \
        $NC_DIR/src/protocol/util.c \
        $NC_DIR/src/backend/ref/dh-curve25519.c \
        $NC_DIR/src/backend/ref/cipher-chachapoly.c \
        $NC_DIR/src/backend/ref/hash-sha256.c \
        $NC_DIR/src/crypto/chacha/chacha.c \
        $NC_DIR/src/crypto/donna/poly1305-donna.c \
        $NC_DIR/src/crypto/sha2/sha256.c"
NC_INC="-I$NC_DIR/include -I$NC_DIR/src -I$NC_DIR/src/protocol -I$NC_DIR/src/backend/ref -I$NC_DIR/src/crypto/donna -I$NC_DIR/src/crypto/chacha -I$NC_DIR/src/crypto/sha2"

OBJ_DIR=build/obj_a64
OPUS_OBJ_DIR=build/opus_a64
FAAD_OBJ_DIR=build/faad_a64
NC_OBJ_DIR=build/nc_a64
GEN_DIR=build/gen
OUT=build/xiaozhi_aarch64

if [ "$1" = "clean" ]; then
    rm -rf "$OBJ_DIR" "$OPUS_OBJ_DIR" "$FAAD_OBJ_DIR" "$NC_OBJ_DIR" "$GEN_DIR" "$OUT"
    echo "[build] 已清理"
fi

mkdir -p "$OBJ_DIR" "$OPUS_OBJ_DIR" "$FAAD_OBJ_DIR" "$NC_OBJ_DIR" "$GEN_DIR"

# 版本头的硬约束：内容必须稳定，并且**不能全局 -include**。
#   · 原来用 `-include build_defs.h` 强加给每个 .cpp → 改 VERSION 就让 42 个
#     .o 的 .d 全部过期 → 每次升版本全量重编（2.5 分钟）。
#     实际只有 3 个文件引用 XZ_VERSION（main_xz / xz_mcp / xz_ota），现在它们
#     自己 `#include "build_defs.h"`（CXXFLAGS 里加 -I$GEN_DIR）→ 改 VERSION
#     只重编这 3 个 + 链接（秒级）。
#   · 文件内容只在 VERSION 变化时才改；原来还写过 BUILD_TIME，没人用且会破坏增量，已去掉。
DEFS_LINE="#define XZ_VERSION \"$VERSION\""
if [ ! -f "$GEN_DIR/build_defs.h" ] ||
   [ "$(cat "$GEN_DIR/build_defs.h" 2>/dev/null)" != "$DEFS_LINE" ]; then
    printf '%s\n' "$DEFS_LINE" > "$GEN_DIR/build_defs.h"
fi

# ★ FAAD_INC 必须进 C++ 编译：dlna_decode.cpp 现在直接 #include <neaacdec.h>
#   （AAC 解码）。之前只给 C 编译（CFLAGS_FAAD），漏在 C++ 侧，
#   后果是"手工加 -I 语法检查通过、真构建报 neaacdec.h not found"（2026-12-14 踩）。
CXXFLAGS="-target $TARGET -std=c++17 -O2 -I src -I $GEN_DIR $OPUS_INC $DRLIB_INC $TFLM_INC $FAAD_INC $NC_INC -Wno-unused-parameter -Wno-unused-function"
CFLAGS_C="-target $TARGET -Os -DOPUS_BUILD -DHAVE_CONFIG_H $OPUS_INC"
# faad2 是纯 C，用最小的 config.h（vendored 在 faad2-master/config.h，由 common.h 里
# 的 ../config.h 相对引用；-I 两个 include 目录是它自己的 Makefile.am 的写法）。
CFLAGS_FAAD="-target $TARGET -Os -DHAVE_CONFIG_H $FAAD_INC"
CFLAGS_NC="-target $TARGET -O2 $NC_INC"

# ---------------- 语法检查 ----------------
# ★ 必须用**和真编译同一套 include/defines**：原来这里只有 -I src $OPUS_INC，
#   dr_mp3/dr_flac/dr_wav/faad 全找不到 —— 等于"check 永远编不过含 DLNA 的文件"，
#   或者说它根本没检查到真正会挂的地方（2026-12-14 踩到）。
if [ "$1" = "check" ]; then
    $ZIG c++ $CXXFLAGS -fsyntax-only src/*.cpp
    echo "[build] 语法检查通过（参数与真编译一致）"
    exit 0
fi

# ---------------- 编译助手（并行时每个文件一个进程）----------------
cat > build/_cc_c.sh <<EOF
#!/bin/sh
src=\${1%%|*}
obj=\${1##*|}
rm -f "\$obj"
exec $ZIG cc $CFLAGS_C -MMD -MF "\$obj.d" -c "\$src" -o "\$obj"
EOF
cat > build/_cc_cxx.sh <<EOF
#!/bin/sh
src=\${1%%|*}
obj=\${1##*|}
rm -f "\$obj"
exec $ZIG c++ $CXXFLAGS -MMD -MF "\$obj.d" -c "\$src" -o "\$obj"
EOF
cat > build/_cc_faad.sh <<EOF
#!/bin/sh
src=\${1%%|*}
obj=\${1##*|}
rm -f "\$obj"
exec $ZIG cc $CFLAGS_FAAD -MMD -MF "\$obj.d" -c "\$src" -o "\$obj"
EOF
cat > build/_cc_nc.sh <<EOF
#!/bin/sh
src=\${1%%|*}
obj=\${1##*|}
rm -f "\$obj"
exec $ZIG cc $CFLAGS_NC -MMD -MF "\$obj.d" -c "\$src" -o "\$obj"
EOF
chmod +x build/_cc_c.sh build/_cc_cxx.sh build/_cc_faad.sh build/_cc_nc.sh

# 判断是否需要重编：产物缺失、源文件更新、或 .d 里任一依赖比产物新。
#
# ★ 这段必须只用 shell 内建：MSYS 下每 spawn 一个 sed/tr/grep 约 100ms，
#   163 个 opus 文件 × 4 个进程 = 2 分钟，比编译本身还慢（实测）。
#   所以 .d 的解析用 read + ${var#*:} 完成，不调外部命令。
newest_hdr=$(ls -t src/*.h "$GEN_DIR/build_defs.h" 2>/dev/null | sed -n 1p)
# opus 源码被视为整体：任一处改动就整体重编（vendored，极少变更）。
# 同样只 spawn 一次 ls。
newest_opus=$(ls -t "$OPUS_DIR"/config.h "$OPUS_DIR"/src/*.c "$OPUS_DIR"/celt/*.c \
                     "$OPUS_DIR"/silk/*.c "$OPUS_DIR"/silk/float/*.c 2>/dev/null | sed -n 1p)
# faad2 同样视为整体（vendored，极少变更）：38 个 .c，逐个 stat 太贵。
newest_faad=$(ls -t "$FAAD_DIR"/config.h "$FAAD_DIR"/include/*.h \
                     "$FAAD_DIR"/libfaad/*.c "$FAAD_DIR"/libfaad/*.h 2>/dev/null | sed -n 1p)

# zig 在 Windows 上输出的 .d 是 CRLF 行尾。不剥掉行尾 \r 的话，排在依赖行末尾的
# 头文件（实测 build/gen/build_defs.h）文件名会带 \r → [ -f ] 判不到 → 漏判过期。
# 2026-12-15 踩到：改 VERSION 后 3 个显式 include 版本头的文件没重编，二进制还是旧版本号。
CR=$(printf '\r')

needs_build_d() {  # $1=src $2=obj  —— 用 .d 精确判断（仅主程序）
    [ -f "$2" ] || return 0
    [ "$1" -nt "$2" ] && return 0
    # ★ 快速短路（2026-12-13）：依赖只有头文件，所以"最新头文件都不比产物新"
    #   就必然不用重编。原先无条件遍历 .d：29 个 .cpp × 上千条依赖 = 上万次
    #   `-nt` 判断，MSYS 下空跑一遍要 19 秒（实测）；短路后无改动约 1 秒。
    #   代价：vendored 外部头（TFLM / opus）变了这里看不出来 —— 那种情况请 `clean`。
    [ -n "$newest_hdr" ] && [ ! "$newest_hdr" -nt "$2" ] && return 1
    if [ -f "$2.d" ]; then
        while IFS= read -r line; do
            line=${line%"$CR"}      # 剥行尾 \r（见 CR 定义处）
            line=${line#*:}
            for d in $line; do
                if [ -f "$d" ] && [ "$d" -nt "$2" ]; then
                    return 0
                fi
            done
        done < "$2.d"
        return 1
    fi
    [ -n "$newest_hdr" ] && [ "$newest_hdr" -nt "$2" ] && return 0
    return 1
}

needs_build_opus() {  # $1=src $2=obj
    [ -f "$2" ] || return 0
    [ "$1" -nt "$2" ] && return 0
    [ -n "$newest_opus" ] && [ "$newest_opus" -nt "$2" ] && return 0
    return 1
}

needs_build_faad() {  # $1=src $2=obj
    [ -f "$2" ] || return 0
    [ "$1" -nt "$2" ] && return 0
    [ -n "$newest_faad" ] && [ "$newest_faad" -nt "$2" ] && return 0
    return 1
}

# noise-c：vendored 小树（19 个 .c），同样当整体看最新 mtime 即可。
newest_nc=$(ls -t "$NC_DIR"/include/noise/*.h "$NC_DIR"/include/noise/protocol/*.h \
                   "$NC_DIR"/src/protocol/*.h "$NC_DIR"/src/crypto/*/*.h 2>/dev/null | sed -n 1p)

needs_build_nc() {  # $1=src $2=obj
    [ -f "$2" ] || return 0
    [ "$1" -nt "$2" ] && return 0
    [ -n "$newest_nc" ] && [ "$newest_nc" -nt "$2" ] && return 0
    return 1
}

# ---------------- opus 静态库对象 ----------------
opus_c=""
for c in $OPUS_DIR/src/*.c $OPUS_DIR/celt/*.c $OPUS_DIR/silk/*.c $OPUS_DIR/silk/float/*.c; do
    case "$(basename "$c")" in
        opus_demo.c|opus_compare.c|repacketizer_demo.c|opus_custom_demo.c) continue ;;
    esac
    opus_c="$opus_c $c"
done

pending_c=""
# 预建目录，避免逐个文件 spawn mkdir（163 次）
mkdir -p "$OPUS_OBJ_DIR/src" "$OPUS_OBJ_DIR/celt" "$OPUS_OBJ_DIR/silk" "$OPUS_OBJ_DIR/silk/float"
for c in $opus_c; do
    rel=${c#$OPUS_DIR/}
    o="$OPUS_OBJ_DIR/${rel%.c}.o"
    if needs_build_opus "$c" "$o"; then pending_c="$pending_c $c|$o"; fi
done

# 并行执行：不用 xargs —— Windows/MSYS 下环境变量过长会报
# "xargs: environment is too large for exec"，且报错后构建静默失败。
# 改为内建分批后台进程（每批 $1 个，跑完一批再起下一批）。
run_parallel() {  # $1=并发数 $2=脚本；stdin 每行一个参数
  _jobs=$1; _script=$2; _i=0
  # WSL 下 zig.exe 是 Windows PE：以后台子进程启动时部分调用会静默失败。
  # JOBS=1 走纯前台串行路径；并行路径保留给原生 POSIX 编译器环境。
  if [ "$_jobs" -le 1 ]; then
    while IFS= read -r _line; do
      [ -z "$_line" ] && continue
      sh "$_script" "$_line" || exit 1
    done
    return 0
  fi
  while IFS= read -r _line; do
    [ -z "$_line" ] && continue
    sh "$_script" "$_line" &
    _i=$((_i + 1))
    if [ "$_i" -ge "$_jobs" ]; then wait; _i=0; fi
  done
  wait
}

n_c=0
if [ -n "$pending_c" ]; then
    n_c=$(printf '%s\n' $pending_c | wc -l | tr -d ' ')
    echo "[build] opus: 编译 $n_c 个 .c（并行 $JOBS）"
    printf '%s\n' $pending_c | run_parallel "$JOBS" build/_cc_c.sh
    for c in $opus_c; do
        rel=${c#$OPUS_DIR/}; o="$OPUS_OBJ_DIR/${rel%.c}.o"
        [ -f "$o" ] || { echo "[build] 编译失败：$c"; exit 1; }
    done
fi

# ---------------- faad2 目标文件（AAC 解码）----------------
pending_f=""
for c in "$FAAD_DIR"/libfaad/*.c; do
    o="$FAAD_OBJ_DIR/$(basename "${c%.c}").o"
    if needs_build_faad "$c" "$o"; then pending_f="$pending_f $c|$o"; fi
done

n_f=0
if [ -n "$pending_f" ]; then
    n_f=$(printf '%s\n' $pending_f | wc -l | tr -d ' ')
    echo "[build] faad2: 编译 $n_f 个 .c（并行 $JOBS）"
    printf '%s\n' $pending_f | run_parallel "$JOBS" build/_cc_faad.sh
    for c in "$FAAD_DIR"/libfaad/*.c; do
        o="$FAAD_OBJ_DIR/$(basename "${c%.c}").o"
        [ -f "$o" ] || { echo "[build] 编译失败：$c"; exit 1; }
    done
fi

# ---------------- noise-c 目标文件（Sendspin Noise 握手）----------------
pending_n=""
for c in $NC_SRC; do
    o="$NC_OBJ_DIR/$(basename "${c%.c}").o"
    if needs_build_nc "$c" "$o"; then pending_n="$pending_n $c|$o"; fi
done

n_ns=0
if [ -n "$pending_n" ]; then
    n_ns=$(printf '%s\n' $pending_n | wc -l | tr -d ' ')
    echo "[build] noise-c: 编译 $n_ns 个 .c（并行 $JOBS）"
    printf '%s\n' $pending_n | run_parallel "$JOBS" build/_cc_nc.sh
    for c in $NC_SRC; do
        o="$NC_OBJ_DIR/$(basename "${c%.c}").o"
        [ -f "$o" ] || { echo "[build] 编译失败：$c"; exit 1; }
    done
fi

# ---------------- 主程序 ----------------
pending_x=""
objs=""
for c in src/*.cpp; do
    n=${c##*/}
    o="$OBJ_DIR/${n%.cpp}.o"
    objs="$objs $o"
    if needs_build_d "$c" "$o"; then pending_x="$pending_x $c|$o"; fi
done

n_x=0
if [ -n "$pending_x" ]; then
    n_x=$(printf '%s\n' $pending_x | wc -l | tr -d ' ')
    echo "[build] 主程序: 编译 $n_x 个 .cpp（并行 $JOBS）"
    printf '%s\n' $pending_x | run_parallel "$JOBS" build/_cc_cxx.sh
    for o in $objs; do
        [ -f "$o" ] || { echo "[build] 编译失败：缺少 $o"; exit 1; }
    done
fi

# 清掉不在当前列表里的旧 .o/.d（文件改名后残留会报重复符号）
for o in $(find "$OBJ_DIR" -name '*.o'); do
    case " $objs " in
        *" $o "*) ;;
        *) rm -f "$o" "$o.d" ;;
    esac
done

# 只编译不链接：链接要 ~36 秒（TFLM 静态库 19MB），开发迭代时没有意义。
# 这一步只验证"能不能编过 + 产物齐不齐"，二进制仍是上一次的，不要拿去部署。
if [ "$1" = "objs" ]; then
    echo "[build] 仅编译（objs）：未链接，二进制未更新"
    exit 0
fi

OPUS_OBJ=$(find "$OPUS_OBJ_DIR" -name '*.o' | tr '\n' ' ')
FAAD_OBJ=$(find "$FAAD_OBJ_DIR" -name '*.o' | tr '\n' ' ')
NC_OBJ=$(find "$NC_OBJ_DIR" -name '*.o' | tr '\n' ' ')

echo "[build] version=$VERSION 重编: opus $n_c 个 / faad2 $n_f 个 / noise-c $n_ns 个 / 主程序 $n_x 个"
$ZIG c++ -target $TARGET -std=c++17 -O2 \
    -o "$OUT" $objs $OPUS_OBJ $FAAD_OBJ $NC_OBJ "$TFLM_LIB" -lm -ldl -pthread

ls -l "$OUT"
echo "[build] 完成：$OUT"
