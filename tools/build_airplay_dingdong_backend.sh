#!/usr/bin/env bash
# Rebuild aarch64 shairport-sync with the dingdong feedback backend.
# Inputs: X1_AIRPLAY_DIR, X1_AIRPLAY_BUILD_CACHE, compatible cross compiler cache and STRIP.
# The external x1-airplay source/dependency cache is not bundled in this release.
set -euo pipefail
ROOT=${X1_AIRPLAY_BUILD_CACHE:-$HOME/.cache/x1-airplay-build}
REPO=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
X1=${X1_AIRPLAY_DIR:?请设置 X1_AIRPLAY_DIR 指向 x1-airplay 工作树}
B=$HOME/dingdong-airplay-sync-build
SRC=$B/shairport-sync
mkdir -p "$B"
if [[ -z "$B" || -z "$SRC" || "$B" == "/" || "$SRC" != "$B/shairport-sync" || "$SRC" != "$B/"* ]]; then
  printf 'refusing unsafe cleanup path: B=%q SRC=%q\n' "$B" "$SRC" >&2
  exit 1
fi
rm -rf -- "$SRC"
cp -a "$ROOT/shairport-sync" "$SRC"
cp "$REPO/deploy/airplay/shim/audio_dingdong.c" "$SRC/audio_dingdong.c"
cp "$REPO/src/airplay_sync.h" "$SRC/airplay_sync.h"
cd "$SRC"
python3 - <<'PY'
p='config.h'
s=open(p).read()
if '#define CONFIG_DINGDONG 1' not in s:
    s=s.replace('#define CONFIG_PIPE 1','#define CONFIG_PIPE 1\n#define CONFIG_DINGDONG 1',1)
    open(p,'w').write(s)
p='audio.c'
s=open(p).read()
a='#ifdef CONFIG_PIPE\nextern audio_output audio_pipe;\n#endif'
assert a in s
if 'extern audio_output audio_dingdong;' not in s:
    s=s.replace(a,a+'\n#ifdef CONFIG_DINGDONG\nextern audio_output audio_dingdong;\n#endif',1)
b='#ifdef CONFIG_DUMMY\n    &audio_dummy,\n#endif'
assert b in s
if '&audio_dingdong,' not in s:
    s=s.replace(b,b+'\n#ifdef CONFIG_DINGDONG\n    &audio_dingdong,\n#endif',1)
    open(p,'w').write(s)
print('registered dingdong backend')
PY
INCBASE="$ROOT/prebuilt"
OSSLOUT="$ROOT/openssl"
INC="-I. -Ipair_ap -I$INCBASE/include -I$INCBASE/include/alsa -I$INCBASE/ffmpeg -I$OSSLOUT/include"
LIBDIR="$INCBASE/lib"
LIBS="$LIBDIR/libconfig.a $LIBDIR/libpopt.a \
  $OSSLOUT/lib/libssl.a $OSSLOUT/lib/libcrypto.a \
  $LIBDIR/libsodium.a $LIBDIR/libplist-2.0.a $LIBDIR/libgcrypt.a \
  $LIBDIR/libgpg-error.a $LIBDIR/libuuid.a $LIBDIR/libmbed.a \
  $LIBDIR/libasound.so.2.0.0 \
  $LIBDIR/libavformat.a $LIBDIR/libavcodec.a $LIBDIR/libswresample.a $LIBDIR/libavutil.a \
  $LIBDIR/libavahi-client.a $LIBDIR/libavahi-common.a \
  $LIBDIR/libdbus-1.a $LIBDIR/libexpat.a"
BASE="shairport.c bonjour_strings.c mdns.c mdns_avahi.c common.c rtp.c player.c audio.c loudness.c activity_monitor.c rtsp.c alac.c audio_pipe.c audio_alsa.c audio_dummy.c audio_dingdong.c utilities/debug.c utilities/network_utilities.c utilities/rtsp_message_utilities.c utilities/string_utilities.c utilities/general_utilities.c utilities/exit.c"
AP2="ap2_buffered_audio_processor.c ap2_event_receiver.c ptp-utilities.c utilities/buffered_read.c utilities/structured_buffer.c utilities/mod23.c utilities/generate_random_uuid.c utilities/generate_device_uuid.c plists/get_info_response.c"
REMOTE="remote/remote.c"
PAIR_OBJS="$ROOT/obj/pair_ap_pair.o $ROOT/obj/pair_ap_pair-tlv.o $ROOT/obj/pair_ap_pair_fruit.o $ROOT/obj/pair_ap_pair_homekit.o"
ZCC="$X1/build/_work/bin/zcc"
echo "compiling..."
$ZCC -O2 -fno-common -Wno-multichar $INC -include config.h -include utilities/debug.h \
  -DSYSCONFDIR='"/data/x1-airplay/etc"' \
  $BASE $AP2 $REMOTE "$X1/src/x1_keys.c" $PAIR_OBJS $LIBS -lpthread -lm -lrt -ldl \
  -Wl,--no-gc-sections -o "$B/shairport-sync.new" 2> "$B/compile.log" || { tail -n 60 "$B/compile.log"; exit 1; }
mv "$B/shairport-sync.new" "$B/shairport-sync.elf"
STRIP=${STRIP:-aarch64-linux-musl-strip}
$STRIP --strip-all "$B/shairport-sync.elf" -o "$B/shairport-sync.dingdong"
chmod 755 "$B/shairport-sync.dingdong"
ls -lh "$B/shairport-sync.elf" "$B/shairport-sync.dingdong"
file "$B/shairport-sync.dingdong"
