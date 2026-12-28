#!/bin/sh
# boot_init.sh —— 叮咚 mini2 小智开机初始化（已安装到 /data/xiaozhi/boot_init.sh）
#
# 基线来自旧叮咚最终验证的 V13：停原厂语音进程 → PPC 复位 + 7 条路由 → 等网络
# → 拉起助手。只读 rootfs；所有路径均在 /data/xiaozhi 或 /tmp。
#
# ⚠ ppccli 会重置音频子系统，可能短暂打断 USB ADB（设备不重启），由 xz-uart 自愈。
# ⚠ ppccli 偶发不返回：统一后台 + 自带超时强杀，绝不裸放进 $(...) 卡死整个钩子。
set -u

LOG=/data/healer.log
DIR=/data/xiaozhi
ASSIST="$DIR/xiaozhi_aarch64"
CONF="$DIR/xiaozhi.conf"
READY="$DIR/.boot_ready"
ACC=/sys/class/accdet/accdet/switch_attrs/switch_control
AUX="$DIR/aux_auto.sh"
AUXPID=/tmp/aux_auto.pid
IF=wlan0

log() { echo "[$(date '+%m-%d %H:%M:%S')] [xz-boot] $*" >> "$LOG"; }
net_up() { ifconfig "$IF" 2>/dev/null | grep -q "inet addr"; }

log "==== 开始（叮咚小智开机初始化）===="
rm -f "$READY"

# 1. 停 appmainprog 释放 pcm0p；它是 Restart=always，kill + systemctl stop 都要做。
killall -9 appmainprog 2>/dev/null
sleep 1
systemctl stop appmainprog >/dev/null 2>&1
i=0
while [ $i -lt 15 ] && pidof appmainprog >/dev/null 2>&1; do
    killall -9 appmainprog 2>/dev/null
    i=$((i + 1))
    sleep 1
done
if pidof appmainprog >/dev/null 2>&1; then
    log "!! appmainprog 仍在运行 pid=$(pidof appmainprog)"
else
    log "appmainprog 已停，pcm0p 已释放"
fi

# 2. 原厂 PPC 音频初始化（仅做 7 条 amixer 不够：旧机回采差约 40dB）
if [ -w "$ACC" ]; then
    echo 0 > "$ACC" 2>/dev/null && log "accdet switch_control <- 0"
else
    log "!! $ACC 不可写，跳过 accdet"
fi

ppc_run() {
    _t=$1; shift
    ppccli "$@" > /tmp/ppc_out.txt 2>&1 &
    _p=$!
    _w=0
    while [ $_w -lt "$_t" ] && kill -0 $_p 2>/dev/null; do
        _w=$((_w + 1))
        sleep 1
    done
    if kill -0 $_p 2>/dev/null; then
        kill -9 $_p 2>/dev/null
        log "ppccli $* -> 超时 ${_t}s 已强杀 ($(tr '\n' ' ' < /tmp/ppc_out.txt 2>/dev/null))"
    else
        log "ppccli $* -> $(tr '\n' ' ' < /tmp/ppc_out.txt 2>/dev/null)"
    fi
    sleep 1
}

ppc_run 10 mw.aud.audreset
amixer cset name='Audio Amp Playback Volume' 4 >/dev/null 2>&1
log "Audio Amp Playback Volume <- 4"
ppc_run 10 mw.aud.se.ppc.infoset device speaker

if [ -w "$ACC" ]; then
    echo 1 > "$ACC" 2>/dev/null && log "accdet switch_control <- 1"
fi
amixer cset name='Audio Amp Playback Volume' 2 >/dev/null 2>&1
log "Audio Amp Playback Volume <- 2"

# 3. 原厂 7 条路由
amixer -c 0 cset name='O03 I05 Switch' 1          >/dev/null 2>&1
amixer -c 0 cset name='O04 I06 Switch' 1          >/dev/null 2>&1
amixer -c 0 cset name='INT ADDA O03_O04 Switch' 1 >/dev/null 2>&1
amixer -c 0 cset name='HPOUT Mux' AUDIO_AMP       >/dev/null 2>&1
amixer -c 0 cset name='HP Ext Amp Switch' 1       >/dev/null 2>&1
amixer -c 0 cset name='O05 I05 Switch' 1          >/dev/null 2>&1
amixer -c 0 cset name='O06 I06 Switch' 1          >/dev/null 2>&1

# 4. 读回自证（不写任何测试音）
ok_list=""; bad_list=""
check() {
    if amixer -c 0 cget numid=$1 2>/dev/null | grep -q "$2"; then
        ok_list="$ok_list $3"
    else
        bad_list="$bad_list $3"
    fi
}
check 52 'values=on' O03_I05
check 54 'values=on' O04_I06
check 74 'values=on' INT_ADDA_O03_O04
check 80 'values=1'  HPOUT_Mux_AUDIO_AMP
check 45 'values=on' HP_Ext_Amp
check 57 'values=on' O05_I05
check 60 'values=on' O06_I06
if [ -z "$bad_list" ]; then
    log "路由校验通过 7/7:$ok_list"
else
    log "!! 路由校验未过:$bad_list（通过:$ok_list）"
fi

# 4b. AUX自动路由守护：插线切外放独占，拔线恢复内置；只写accdet switch_control。
#     必须在boot_init自己的accdet 0→1初始化之后启动，避免被开机初始化覆盖。
if [ -x "$AUX" ]; then
    aux_pid=$(cat "$AUXPID" 2>/dev/null)
    if [ -n "$aux_pid" ] && kill -0 "$aux_pid" 2>/dev/null; then
        log "AUX自动路由已在运行 pid=$aux_pid"
    else
        rm -f "$AUXPID"
        start-stop-daemon -S -b -x "$AUX"
        sleep 1
        aux_pid=$(cat "$AUXPID" 2>/dev/null)
        if [ -n "$aux_pid" ] && kill -0 "$aux_pid" 2>/dev/null; then
            log "AUX自动路由已启动 pid=$aux_pid（日志=$DIR/aux_auto.log）"
        else
            log "!! AUX自动路由启动失败，见 $DIR/aux_auto.log（不影响语音）"
        fi
    fi
else
    log "AUX自动路由脚本未安装（跳过；可选组件）"
fi

# 5. 等 WiFi 拿到 IP（boot_init 与 WiFi 重连并行，最多等 90 秒）
# 出厂交付不预置任何用户 Wi-Fi 凭据；没有 network={} 时不必空等 90 秒，
# 直接拉起本地 WebUI/核心。用户日后配网写入了配置，下面的等待仍生效。
if [ ! -f /data/etc/wpa_supplicant.conf ] || ! grep -q 'network=' /data/etc/wpa_supplicant.conf 2>/dev/null; then
    log "未配置 WiFi，跳过 90s 网络等待，直接启动本地助手"
else
    WAITED=0
    while [ $WAITED -lt 90 ]; do
        net_up && break
        WAITED=$((WAITED + 5))
        sleep 5
    done
    if net_up; then
        log "网络就绪（等了 ${WAITED}s）"
    else
        log "!! 等网络 90s 仍无 IP，仍拉起助手（由它自行重试后端）"
    fi
fi

# 6a. 先拉起配套 WebUI（0.2.3 纯小智控制台，独立于小智进程；8080/tcp）。
#     它只读取内存状态并接收小智的 /api/report，失败不影响核心语音。
WEBUI_DIR="$DIR/webui"
WEBUI="$WEBUI_DIR/dingdong_webui"
if [ -x "$WEBUI" ]; then
    if pidof dingdong_webui >/dev/null 2>&1; then
        log "WebUI 已在运行 pid=$(pidof dingdong_webui)"
    else
        cd "$WEBUI_DIR" || exit 1
        rm -f /tmp/webui-stdout.log
        nohup "$WEBUI" --conf "$WEBUI_DIR/webui.conf" > /tmp/webui-stdout.log 2>&1 &
        _wpid=$!
        sleep 1
        if pidof dingdong_webui >/dev/null 2>&1; then
            log "WebUI 已启动 pid=$(pidof dingdong_webui)（8080/tcp，stdout=/tmp/webui-stdout.log）"
        else
            log "!! WebUI 启动后立即退出，见 /tmp/webui-stdout.log（不影响小智）"
        fi
    fi
else
    log "WebUI 未安装（跳过；可选组件）"
fi

# 6b. 拉起小智（幂等；旧 esphome_sat 已不参与）
if pidof xiaozhi_aarch64 >/dev/null 2>&1; then
    log "发现残留 xiaozhi_aarch64 pid=$(pidof xiaozhi_aarch64)，先清理"
    killall -9 xiaozhi_aarch64 2>/dev/null
    sleep 1
fi
if [ ! -x "$ASSIST" ]; then
    log "!! 找不到可执行文件 $ASSIST"
    exit 1
fi
cd "$DIR" || exit 1
# stdout/stderr（含唤醒引擎原生日志）进内存盘，不磨损 13MB /data。
rm -f /tmp/xiaozhi-stdout.log
nohup "$ASSIST" --config "$CONF" > /tmp/xiaozhi-stdout.log 2>&1 &
_apid=$!
log "小智已启动 pid=$_apid（stdout=/tmp/xiaozhi-stdout.log，业务日志=$DIR/xiaozhi.log）"
sleep 3
if pidof xiaozhi_aarch64 >/dev/null 2>&1; then
    log "小智存活确认: pid=$(pidof xiaozhi_aarch64)"
    echo 1 > "$READY"
    sync
    log "==== 完成 ===="
    # 可选：用户显式启用 AirPlay 统一接收自启（默认关闭）。它只启动接收子进程，
    # 不重启/不停止刚拉起的小智宿主；失败由宿主/看门狗自行保持可用。
    if [ -f "$DIR/airplay/autostart" ] && [ -x "$DIR/airplay_mode.sh" ]; then
        log "AirPlay 统一接收自启已启用，后台启动"
        # 与上面的 WebUI/宿主相同，用 nohup+& 让自启脚本在 boot_init 退出后继续运行；
        # 脚本内部再用 start-stop-daemon 托管四个守护进程并写 /tmp 日志。
        nohup "$DIR/airplay_mode.sh" start > /tmp/xiaozhi-airplay-boot.log 2>&1 &
    fi
else
    log "!! 小智启动后立即退出，尾部 stdout: $(tail -n 5 /tmp/xiaozhi-stdout.log 2>/dev/null | tr '\n' '|')"
    exit 1
fi
