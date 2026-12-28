#!/bin/sh
# 叮咚融合终端 AirPlay2 统一 audio_bus 模式：
#   shairport-sync 只写 FIFO(S32_LE/44100/2ch)，叮咚宿主常驻读取并混音，绝不停宿主/不占 ALSA。
BUNDLE=/data/xiaozhi/airplay/airplay-bundle.tar.gz
ROOT=/tmp/xz-airplay-unified
A=$ROOT/run
FIFO=$ROOT/airplay.pcm
ACTIVE=/tmp/xz-airplay-active
OUT=/tmp/xiaozhi-stdout.log

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') [airplay-mode] $*" >> /tmp/xiaozhi-airplay-mode.log; }

stop_spike() {
  for d in /proc/[0-9]*; do
    pid=${d##*/}
    [ "$pid" = "$$" ] && continue
    cmd=$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null) || continue
    case "$cmd" in
      *"/tmp/xz-airplay-unified/run/"*) kill -9 "$pid" 2>/dev/null || true ;;
    esac
  done
}

start_core() {
  if ! pidof xiaozhi_aarch64 >/dev/null 2>&1; then
    start-stop-daemon -S -b -m -p /tmp/xiaozhi-core.pid -a /bin/sh -- -c \
      "exec /data/xiaozhi/xiaozhi_aarch64 --config /data/xiaozhi/xiaozhi.conf >>$OUT 2>&1"
  fi
}

pid_alive_file() {
  [ -f "$1" ] || return 1
  kill -0 "$(cat "$1")" 2>/dev/null
}

case "$1" in
start)
  rm -f "$ACTIVE"
  # 清掉上次异常残留的看门狗（它只认本模式 pidfile）。
  if pid_alive_file "$ROOT/watchdog.pid"; then kill -9 "$(cat "$ROOT/watchdog.pid")" 2>/dev/null; fi
  rm -f "$ROOT/watchdog.pid"
  [ -f "$BUNDLE" ] || { echo "missing $BUNDLE"; exit 1; }
  # 统一模式要求宿主活着（它持有 FIFO reader 与 audio_bus）；缺失时自动恢复宿主。
  start_core
  i=0
  while [ ! -p "$FIFO" ] && [ $i -lt 24 ]; do sleep 1; i=$((i+1)); done
  if [ ! -p "$FIFO" ]; then log "宿主 FIFO 未就绪，取消启动"; exit 1; fi
  stop_spike
  rm -rf "$A"; mkdir -p "$A"
  tar -xzf "$BUNDLE" -C "$A" || { log "解压失败"; exit 1; }
  chmod 755 "$A/dbus-daemon" "$A/avahi-daemon" "$A/nqptp" "$A/shairport-sync"
  export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$A/dbus_socket"
  start-stop-daemon -S -b -m -p "$A/dbus.pid" -x "$A/dbus-daemon" -- \
    --config-file="$A/dbus-system.conf" --nofork --nopidfile >>"$A/dbus.log" 2>&1
  sleep 2
  start-stop-daemon -S -b -m -p "$A/avahi.pid" -x "$A/avahi-daemon" -- \
    --debug --no-drop-root --no-rlimits -f "$A/avahi-daemon.conf" >>"$A/avahi.log" 2>&1
  sleep 2
  start-stop-daemon -S -b -m -p "$A/nqptp.pid" -x "$A/nqptp" -- -v >>"$A/nqptp.log" 2>&1
  sleep 2
  start-stop-daemon -S -b -m -p "$A/shairport.pid" -x "$A/shairport-sync" -- \
    -c "$A/shairport-sync.conf" -v >>"$A/shairport.log" 2>&1
  sleep 5
  if pidof xiaozhi_aarch64 >/dev/null 2>&1 && pidof shairport-sync >/dev/null 2>&1 && pidof nqptp >/dev/null 2>&1; then
    touch "$ACTIVE"
    start-stop-daemon -S -b -m -p "$ROOT/watchdog.pid" -x /bin/sh -- \
      /data/xiaozhi/airplay_mode.sh watchdog >>"$ROOT/watchdog.log" 2>&1
    log "AirPlay2 统一混音接收已就绪（宿主保持运行，pipe -> audio_bus::AirPlay）"
    exit 0
  fi
  log "AirPlay2 启动失败，清理接收子进程（宿主不受影响）"
  stop_spike
  rm -f "$ACTIVE"
  exit 1
  ;;
stop)
  if pid_alive_file "$ROOT/watchdog.pid"; then kill -9 "$(cat "$ROOT/watchdog.pid")" 2>/dev/null; fi
  rm -f "$ROOT/watchdog.pid"
  stop_spike
  rm -rf "$A" "$ACTIVE"
  log "AirPlay2 接收已停止，宿主/其他媒体未被中断"
  exit 0
  ;;
status)
  if [ -f "$ACTIVE" ] && pidof shairport-sync >/dev/null 2>&1 && pidof xiaozhi_aarch64 >/dev/null 2>&1 && pidof nqptp >/dev/null 2>&1 && pid_alive_file "$A/dbus.pid"; then
    echo active
  else
    echo inactive
  fi
  exit 0
  ;;
watchdog)
  # 仅在本模式 active 时运行；每5秒检查宿主/独立dbus/nqptp/avahi/shairport。
  # 不碰系统 dbus PID、不碰 WebUI；失败后按耦合组重启 shairport。
  log "看门狗启动 pid=$$"
  while [ -f "$ACTIVE" ]; do
    sleep 5
    [ -f "$ACTIVE" ] || break
    core_restarted=0
    restart_sp=0
    if ! pidof xiaozhi_aarch64 >/dev/null 2>&1; then
      log "看门狗: 宿主不在，自动恢复"
      start_core
      sleep 6
      core_restarted=1
    fi
    if ! pid_alive_file "$A/dbus.pid"; then
      log "看门狗: 独立 dbus 退出，重启"
      rm -f "$A/dbus_socket"
      export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$A/dbus_socket"
      start-stop-daemon -S -b -m -p "$A/dbus.pid" -x "$A/dbus-daemon" -- \
        --config-file="$A/dbus-system.conf" --nofork --nopidfile >>"$A/dbus.log" 2>&1
      sleep 2
      restart_sp=1
    fi
    if ! pidof avahi-daemon >/dev/null 2>&1; then
      log "看门狗: avahi 退出，重启"
      export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$A/dbus_socket"
      start-stop-daemon -S -b -m -p "$A/avahi.pid" -x "$A/avahi-daemon" -- \
        --debug --no-drop-root --no-rlimits -f "$A/avahi-daemon.conf" >>"$A/avahi.log" 2>&1
      sleep 2
      restart_sp=1
    fi
    if ! pidof nqptp >/dev/null 2>&1; then
      log "看门狗: nqptp 退出，重启时钟组"
      start-stop-daemon -S -b -m -p "$A/nqptp.pid" -x "$A/nqptp" -- -v >>"$A/nqptp.log" 2>&1
      sleep 1
      restart_sp=1
    fi
    if [ "$restart_sp" = "1" ] || [ "$core_restarted" = "1" ] || ! pidof shairport-sync >/dev/null 2>&1; then
      log "看门狗: 重启 shairport-sync"
      export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$A/dbus_socket"
      # 时钟组重启时旧 shairport 可能还活着；先停旧实例再拉起，避免 start-stop-daemon 因已运行而跳过。
      if { [ "$restart_sp" = "1" ] || [ "$core_restarted" = "1" ]; } && pidof shairport-sync >/dev/null 2>&1; then
        kill -9 $(pidof shairport-sync) 2>/dev/null || true
        sleep 1
      fi
      start-stop-daemon -S -b -m -p "$A/shairport.pid" -x "$A/shairport-sync" -- \
        -c "$A/shairport-sync.conf" -v >>"$A/shairport.log" 2>&1
    fi
    # 简单日志轮转：单文件超过256KB清空，避免长期运行写满 /data（实际日志在 /tmp）。
    for f in "$A"/*.log; do
      [ -f "$f" ] || continue
      sz=$(wc -c < "$f")
      if [ "$sz" -gt 262144 ]; then : > "$f"; fi
    done
  done
  log "看门狗退出"
  exit 0
  ;;
*)
  echo "usage: $0 start|stop|status"; exit 2 ;;
esac
