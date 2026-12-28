#!/bin/sh
# 手动停止小智（不撤销开机钩子）。用法：sh /data/xiaozhi/xiaozhi-stop.sh
P=$(pidof xiaozhi_aarch64 2>/dev/null)
if [ -z "$P" ]; then
    echo "xiaozhi not running"
    exit 0
fi
killall xiaozhi_aarch64 2>/dev/null
i=0
# 核心优雅退出会回收蓝牙助手（可能等其最多7秒），给足时间再强杀，避免遗留助手。
while [ $i -lt 12 ] && pidof xiaozhi_aarch64 >/dev/null 2>&1; do
    i=$((i + 1)); sleep 1
done
if pidof xiaozhi_aarch64 >/dev/null 2>&1; then
    killall -9 xiaozhi_aarch64 2>/dev/null
    sleep 1
fi
if pidof xiaozhi_aarch64 >/dev/null 2>&1; then
    echo "stop failed pid=$(pidof xiaozhi_aarch64)"
    exit 1
fi
echo "xiaozhi stopped"
