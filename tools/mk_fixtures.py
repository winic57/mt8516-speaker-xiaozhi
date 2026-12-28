#!/usr/bin/env python3
"""mk_fixtures.py —— 生成播放链路的两个"病态但真实"的测试夹具

为什么需要它们（2026-12-13 实测踩出来的）：
  · 真实 WAV 在 fmt 与 data 之间常有 LIST/junk 等未知 chunk，dr_wav 要 seek 跳过；
  · 真实 MP3 几乎都带 ID3v2（含封面时几百 KB），dr_mp3 要 seek 跳过。
  这两条都会触发"前向跳读超出 256KB 回退缓冲"，是 P3a 首次真机失败的同源路径。
  用 300KB 的夹具把这条路径在 PC 上钉死，别等手机上才发现。

用法：
  python tools/mk_fixtures.py            # 在 tools/ 下生成 _test_junkchunk.wav 与 _test_bigid3.mp3
  python tools/mk_fixtures.py --check    # 只检查夹具是否齐全

夹具（都在 tools/_* 下，被 .gitignore 忽略，随用随生成）：
  _test_16k_mono.wav      16kHz/1ch/16bit/0.875s（需自备，或被别的脚本生成）
  _test_44100_stereo.wav  44.1kHz/2ch/20s（需自备）
  _test_junkchunk.wav     上面的 16k 文件 + 300KB junk chunk
  _test_bigid3.mp3        300KB ID3v2.3 + 200 个静音 MPEG1 LayerIII 帧
  _test_short.wav         容器声明 20s、实际只有 15s（模拟"试听片段"，
                          验证它不会被误报成"音源中断"）
"""

import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BASE_WAV = os.path.join(HERE, "_test_16k_mono.wav")
JUNK_WAV = os.path.join(HERE, "_test_junkchunk.wav")
SHORT_WAV = os.path.join(HERE, "_test_short.wav")
BASE_STEREO = os.path.join(HERE, "_test_44100_stereo.wav")
BIG_ID3_MP3 = os.path.join(HERE, "_test_bigid3.mp3")


def make_junk_wav():
    """在 fmt 之后插一个 300KB 的未知 chunk，data 整体后移。"""
    data = open(BASE_WAV, "rb").read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise SystemExit("基准文件不是 RIFF/WAVE：%s" % BASE_WAV)
    # fmt chunk 固定在 12，长度在 16..20
    fmt_size = struct.unpack("<I", data[16:20])[0]
    cut = 20 + fmt_size
    junk = b"junk" + struct.pack("<I", 300000) + b"\x00" * 300000
    out = data[:cut] + junk + data[cut:]
    out = out[:4] + struct.pack("<I", len(out) - 8) + out[8:]
    open(JUNK_WAV, "wb").write(out)
    return len(out)


def make_big_id3_mp3():
    """300KB ID3v2.3（同步安全长度）+ 200 帧静音 MPEG1 LayerIII（128k/44.1k/stereo）。

    帧数据全 0 解出来是静音，这里只关心"能不能 init + 能不能连续读帧"，不关心音质。
    """
    payload = b"\x00" * 300000

    def syncsafe(n):
        return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F])

    id3 = b"ID3" + b"\x03\x00" + b"\x00" + syncsafe(len(payload)) + payload
    header = bytes([0xFF, 0xFB, 0x90, 0x00])
    frame = header + b"\x00" * (417 - 4)
    out = id3 + frame * 200
    open(BIG_ID3_MP3, "wb").write(out)
    return len(out)


def make_short_wav(keep_seconds=15):
    """data chunk 仍声明整段长度（20s），但文件只留前 15s 数据。

    这是"试听片段"的典型形态：解码器报总长 20s，实际只有 15s。
    播放层应打"源数据已读完，但容器声明总长更长"，**不能**报"音源中断"。
    """
    data = open(BASE_STEREO, "rb").read()
    i = 12
    while i + 8 <= len(data):
        cid = data[i:i + 4]
        size = struct.unpack("<I", data[i + 4:i + 8])[0]
        if cid == b"data":
            keep = keep_seconds * 44100 * 2 * 2
            out = data[:i + 8 + keep]
            out = out[:4] + struct.pack("<I", len(out) - 8) + out[8:]
            open(SHORT_WAV, "wb").write(out)
            return len(out)
        i += 8 + size + (size & 1)
    raise SystemExit("基准文件里没有 data chunk")


def main():
    check = "--check" in sys.argv
    missing = [p for p in (BASE_WAV, BASE_STEREO)
               if not os.path.exists(p)]
    if missing:
        print("缺基准素材：%s" % ", ".join(os.path.basename(m) for m in missing))
        print("这两个文件是手工/脚本生成的（16k 0.875s、44.1k 20s），请先放好再跑。")
        return 2
    if check:
        for p in (JUNK_WAV, BIG_ID3_MP3, SHORT_WAV):
            print("%-24s %s" % (os.path.basename(p),
                                "存在" if os.path.exists(p) else "缺失"))
        return 0
    print("_test_junkchunk.wav  %d 字节" % make_junk_wav())
    print("_test_short.wav      %d 字节" % make_short_wav())
    print("_test_bigid3.mp3     %d 字节" % make_big_id3_mp3())
    return 0


if __name__ == "__main__":
    sys.exit(main())
