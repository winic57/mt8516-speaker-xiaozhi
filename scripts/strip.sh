#!/bin/sh
# 生成可部署的 strip 版；未 strip 的原文件留作调试符号库。
# 必须在 WSL 中运行（使用叮咚既有 musl 交叉工具链里的 aarch64 strip）。
set -e
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
STRIP=${STRIP:-aarch64-linux-musl-strip}
IN="$ROOT/build/xiaozhi_aarch64"
OUT="$ROOT/build/xiaozhi_aarch64.stripped"
[ -f "$IN" ] || { echo "missing $IN"; exit 1; }
[ -x "$STRIP" ] || { echo "missing strip: $STRIP"; exit 1; }
cp -f "$IN" "$OUT.tmp"
"$STRIP" --strip-all "$OUT.tmp"
mv -f "$OUT.tmp" "$OUT"
chmod 755 "$OUT"
ls -l "$IN" "$OUT"

# 配套 WebUI（0.2.3-dingdong.1）：存在构建产物就一并 strip。
WIN="$ROOT/webui/build/dingdong_webui"
WOUT="$ROOT/webui/build/dingdong_webui.stripped"
if [ -f "$WIN" ]; then
    cp -f "$WIN" "$WOUT.tmp"
    "$STRIP" --strip-all "$WOUT.tmp"
    mv -f "$WOUT.tmp" "$WOUT"
    chmod 755 "$WOUT"
    ls -l "$WIN" "$WOUT"
fi
