#!/bin/sh
# 手动启动小智（幂等；不重复做音频初始化，正常开机由 boot_init.sh 拉起）。
# 用法：sh /data/xiaozhi/xiaozhi-start.sh
DIR=/data/xiaozhi
BIN="$DIR/xiaozhi_aarch64"
CONF="$DIR/xiaozhi.conf"
OUT=/tmp/xiaozhi-stdout.log

[ -x "$BIN" ] || { echo "missing executable: $BIN"; exit 1; }
OLD=$(pidof xiaozhi_aarch64 2>/dev/null)
if [ -n "$OLD" ]; then
    echo "already running pid=$OLD"
    exit 0
fi
cd "$DIR" || exit 1
nohup "$BIN" --config "$CONF" >> "$OUT" 2>&1 &
NEW=$!
sleep 1
if kill -0 "$NEW" 2>/dev/null; then
    echo "started pid=$NEW"
    exit 0
fi
echo "exited within 1s; see $OUT"
exit 3
