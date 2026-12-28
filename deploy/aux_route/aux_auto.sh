#!/bin/sh
# aux_auto.sh —— 3.5mm AUX插入自动外放 / 拔出恢复内置喇叭（仓库正式版）
# 依据 docs/AUX-AUTO.md 与《DINGDONG_AUX插入自动外放分析报告.md》真机验证：
#   h2w = 0   (未插)      -> switch_control = 1 (内置喇叭)
#   h2w = 1/2 (插入耳机线) -> switch_control = 0 (AUX外放，内置喇叭静音)
# 仅操作 accdet 路由节点，不改 mixer/功放/驱动。200ms轮询，仅目标变化时写一次。
# 由 boot_init.sh 开机拉起；也可手动 start-stop-daemon -S -b -x /data/xiaozhi/aux_auto.sh
H2W=/sys/class/switch/h2w/state
SW=/sys/class/accdet/accdet/switch_attrs/switch_control
LOG=/data/xiaozhi/aux_auto.log
PIDF=/tmp/aux_auto.pid

log() { echo "[$(date '+%m-%d %H:%M:%S')] $*" >> "$LOG"; }

# 防重复：同机只允许一个实例。
if [ -f "$PIDF" ]; then
    old=$(cat "$PIDF" 2>/dev/null)
    if [ -n "$old" ] && kill -0 "$old" 2>/dev/null; then
        log "already running pid=$old, skip new instance $$"
        exit 0
    fi
fi
echo $$ > "$PIDF"
log "==== start pid=$$ ===="

last=""
while :; do
    v=""
    if read v < "$H2W" 2>/dev/null; then
        :
    else
        v=$(cat "$H2W" 2>/dev/null)
    fi
    case "$v" in
        0)   want=1 ;;
        1|2) want=0 ;;
        *)   want="" ;;
    esac
    if [ -n "$want" ] && [ "$want" != "$last" ]; then
        if echo "$want" > "$SW" 2>/dev/null; then
            log "h2w=$v -> switch_control=$want ok"
            last="$want"
        else
            log "h2w=$v -> switch_control=$want FAIL"
        fi
    fi
    sleep 0.2
done
