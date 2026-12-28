#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成激活码语音播报素材。

产物（12 个 wav）：
    act_code.wav   "激活码"
    d0.wav ... d9.wav   "零" ... "九"
    act_done.wav   "绑定成功"

格式：44100 Hz / 16bit / mono PCM。
    与 prompt::decode_wav_to_pcm 对齐 —— 该函数把输入线性插值到 44.1k，
    rate 已经是 44100 时 ratio=1.0，不产生二次插值损失。

处理链：
    edge-tts（zh-CN-XiaoxiaoNeural）→ mp3
      → miniaudio 解码到 44.1k/mono/s16
      → 去首尾静音（保 40ms 头 / 80ms 尾）
      → 峰值归一化到 -3 dBFS（保证 12 个文件响度一致、不削波）
      → 写 RIFF/WAVE

edge-tts 不可用（未安装 / 网络不通）时自动回退 pyttsx3 + 系统中文语音。
两条路径都没有则报错退出（不生成残缺文件）。

用法：
    python tools/gen_activation_voice.py
    python tools/gen_activation_voice.py --out D:/x1va/xiaozhi/deploy/prompts/activation
    python tools/gen_activation_voice.py --engine pyttsx3    # 强制回退路径
"""

import argparse
import array
import asyncio
import os
import shutil
import struct
import sys
import tempfile
import wave
from pathlib import Path

RATE = 44100
CHANNELS = 1
SAMPWIDTH = 2

# (文件名, 文本)。顺序固定，便于人工核对。
TEXTS = [
    ("act_code", "激活码"),
    ("d0", "零"),
    ("d1", "一"),
    ("d2", "二"),
    ("d3", "三"),
    ("d4", "四"),
    ("d5", "五"),
    ("d6", "六"),
    ("d7", "七"),
    ("d8", "八"),
    ("d9", "九"),
    ("act_done", "绑定成功"),
]

VOICE = "zh-CN-XiaoxiaoNeural"


# ---------------------------------------------------------------- 音频处理


def trim_silence(samples: array.array, head_ms=40, tail_ms=80):
    """去掉首尾静音，再补回固定长度的头尾余量。

    阈值取峰值的 1%（约 -40 dBFS）：低于此视为静音。
    单个汉字经 TTS 合成后首尾常有 100~400ms 静音，不裁会让 6 位数字的
    播放间隔不可控（看起来设了 300ms，实际听感 800ms）。
    """
    if not samples:
        return samples
    peak = max(abs(s) for s in samples)
    if peak == 0:
        return samples
    thresh = max(int(peak * 0.01), 120)

    start = 0
    for i, s in enumerate(samples):
        if abs(s) > thresh:
            start = i
            break
    end = len(samples) - 1
    for i in range(len(samples) - 1, -1, -1):
        if abs(samples[i]) > thresh:
            end = i
            break

    head = int(RATE * head_ms / 1000)
    tail = int(RATE * tail_ms / 1000)
    body = samples[start : end + 1]
    return array.array("h", [0] * head) + body + array.array("h", [0] * tail)


def normalize(samples: array.array, target_dbfs=-3.0):
    """峰值归一化。语音素材统一响度，避免"八"比"一"响一截。"""
    if not samples:
        return samples
    peak = max(abs(s) for s in samples)
    if peak == 0:
        return samples
    target = int(32767 * (10 ** (target_dbfs / 20.0)))
    gain = target / peak
    out = array.array("h", bytes(len(samples) * 2))
    for i, s in enumerate(samples):
        v = int(s * gain)
        out[i] = 32767 if v > 32767 else (-32768 if v < -32768 else v)
    return out


def write_wav(path: Path, samples: array.array):
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(CHANNELS)
        w.setsampwidth(SAMPWIDTH)
        w.setframerate(RATE)
        w.writeframes(samples.tobytes())


def load_wav_mono(path: Path) -> array.array:
    """读任意 PCM wav，混成单声道；采样率由调用方保证已是 44.1k。"""
    with wave.open(str(path), "rb") as w:
        nch = w.getnchannels()
        width = w.getsampwidth()
        rate = w.getframerate()
        raw = w.readframes(w.getnframes())
    if width != 2:
        raise RuntimeError(f"{path.name}: 只支持 16bit wav（实际 {width*8}bit）")
    if rate != RATE:
        raise RuntimeError(f"{path.name}: 采样率 {rate} != {RATE}，需先重采样")
    data = array.array("h")
    data.frombytes(raw)
    if nch == 1:
        return data
    # 多声道取平均
    out = array.array("h", bytes((len(data) // nch) * 2))
    for i in range(len(out)):
        acc = 0
        for c in range(nch):
            acc += data[i * nch + c]
        out[i] = int(acc / nch)
    return out


# ---------------------------------------------------------------- 引擎


def synth_edge(text: str, mp3_path: Path):
    import edge_tts  # noqa: F401  (延迟导入，便于回退)

    async def run():
        c = edge_tts.Communicate(text, VOICE)
        await c.save(str(mp3_path))

    asyncio.run(run())
    if not mp3_path.exists() or mp3_path.stat().st_size == 0:
        raise RuntimeError("edge-tts 未产出文件")


def _samples_to_array(samples):
    """miniaudio 不同版本返回 bytes 或 array('h')，统一成 array('h')。"""
    if isinstance(samples, array.array):
        if samples.typecode == "h":
            return samples
        return array.array("h", samples)
    data = array.array("h")
    data.frombytes(bytes(samples))
    return data


def decode_mp3_to_wav(mp3_path: Path, wav_path: Path):
    import miniaudio

    dec = miniaudio.decode_file(
        str(mp3_path),
        output_format=miniaudio.SampleFormat.SIGNED16,
        nchannels=CHANNELS,
        sample_rate=RATE,
    )
    write_wav(wav_path, _samples_to_array(dec.samples))


def synth_pyttsx3(text: str, wav_path: Path):
    """回退路径：Windows SAPI。输出采样率由系统决定，这里再转到 44.1k。"""
    import pyttsx3

    eng = pyttsx3.init()
    # 优先中文语音
    zh = None
    for v in eng.getProperty("voices"):
        langs = " ".join(str(x) for x in (v.languages or []))
        if "zh" in (v.id + v.name + langs).lower() or "chinese" in v.name.lower():
            zh = v.id
            break
    if zh:
        eng.setProperty("voice", zh)
    eng.setProperty("rate", 150)
    eng.setProperty("volume", 1.0)
    tmp = wav_path.with_suffix(".raw.wav")
    eng.save_to_file(text, str(tmp))
    eng.runAndWait()
    if not tmp.exists():
        raise RuntimeError("pyttsx3 未产出文件")
    # 用 miniaudio 统一重采样到 44.1k/mono/s16
    import miniaudio

    dec = miniaudio.decode_file(
        str(tmp),
        output_format=miniaudio.SampleFormat.SIGNED16,
        nchannels=CHANNELS,
        sample_rate=RATE,
    )
    write_wav(wav_path, _samples_to_array(dec.samples))
    tmp.unlink(missing_ok=True)


# ---------------------------------------------------------------- 主流程


def build(engine: str, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix="xz_voice_"))
    results = []
    try:
        for name, text in TEXTS:
            final = out_dir / f"{name}.wav"
            if engine == "edge":
                mp3 = tmp_dir / f"{name}.mp3"
                synth_edge(text, mp3)
                decode_mp3_to_wav(mp3, final)
            else:
                synth_pyttsx3(text, final)

            samples = load_wav_mono(final)
            samples = trim_silence(samples)
            samples = normalize(samples)
            write_wav(final, samples)

            ms = len(samples) * 1000 / RATE
            peak = max(abs(s) for s in samples) if samples else 0
            results.append((name, text, ms, peak, final.stat().st_size))
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--out",
        default=str(Path(__file__).resolve().parent.parent / "deploy" / "prompts" / "activation"),
    )
    ap.add_argument("--engine", choices=["auto", "edge", "pyttsx3"], default="auto")
    args = ap.parse_args()

    out_dir = Path(args.out)
    engine = args.engine
    if engine == "auto":
        try:
            import edge_tts  # noqa: F401

            engine = "edge"
        except ImportError:
            engine = "pyttsx3"

    print(f"[gen] engine={engine} out={out_dir}")
    try:
        results = build(engine, out_dir)
    except Exception as e:  # noqa: BLE001
        if engine == "edge" and args.engine == "auto":
            print(f"[gen] edge-tts 失败（{e}），回退 pyttsx3")
            results = build("pyttsx3", out_dir)
            engine = "pyttsx3"
        else:
            print(f"[gen] 失败：{e}", file=sys.stderr)
            return 1

    print(f"\n[gen] 完成 {len(results)} 个文件（engine={engine}）")
    print(f"{'file':<14}{'text':<10}{'ms':>8}{'peak':>8}{'bytes':>9}")
    for name, text, ms, peak, size in results:
        print(f"{name:<14}{text:<10}{ms:>8.0f}{peak:>8}{size:>9}")

    # 校验：数字时长应 >= 180ms，否则逐位播报会糊在一起
    bad = [r for r in results if r[0].startswith("d") and r[2] < 180]
    if bad:
        print(f"\n[gen] 警告：{len(bad)} 个数字时长 < 180ms，可能导致听不清", file=sys.stderr)
        for n, t, ms, _, _ in bad:
            print(f"  {n} ({t}) {ms:.0f}ms", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
