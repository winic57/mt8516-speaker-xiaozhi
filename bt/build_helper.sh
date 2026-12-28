#!/bin/bash
# Cross-build bt_audio_helper for the DingDong glibc device root.
# Requirements: aarch64-linux-gnu-gcc, aarch64-linux-gnu-strip/readelf,
# and DINGDONG_SYSROOT pointing at a compatible device library root (lib64/libc.so.6 etc.).
set -eu
HERE=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
DEV=${DINGDONG_SYSROOT:?请设置 DINGDONG_SYSROOT 指向兼容的设备动态库根目录}
SYS="$HERE/syslib"
mkdir -p "$SYS"
ln -sf "$DEV/lib64/libc.so.6"       "$SYS/libc.so"
ln -sf "$DEV/lib64/libdl.so.2"      "$SYS/libdl.so"
ln -sf "$DEV/lib64/libpthread.so.0" "$SYS/libpthread.so"
ln -sf "$DEV/lib64/libm.so.6"       "$SYS/libm.so"
CC=${CC:-aarch64-linux-gnu-gcc}
STRIP=${STRIP:-aarch64-linux-gnu-strip}
READELF=${READELF:-aarch64-linux-gnu-readelf}
"$CC" -std=gnu11 -Wall -Wextra -D_DEFAULT_SOURCE -D_XOPEN_SOURCE=700 \
  -fno-stack-protector -O2 -U_FORTIFY_SOURCE -L"$SYS" \
  -Wl,--dynamic-linker=/lib64/ld-linux-aarch64.so.1 \
  -Wl,-rpath-link,"$DEV/lib64" -static-libgcc \
  -o "$HERE/bt_audio_helper" "$HERE/bt_audio_helper.c" -lpthread -ldl -lm -lc
"$STRIP" "$HERE/bt_audio_helper"
file "$HERE/bt_audio_helper"
"$READELF" -d "$HERE/bt_audio_helper" | grep NEEDED
