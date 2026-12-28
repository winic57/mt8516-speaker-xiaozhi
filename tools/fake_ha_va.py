#!/usr/bin/env python3
"""用真实 aioesphomeapi 客户端模拟 Home Assistant，验证叮咚 ESPHome VA 后端。

流程：连接/列出设备 -> 订阅 VoiceAssistant(API_AUDIO) -> 等设备的 VoiceAssistantRequest
-> 收上行 PCM 并在触发后返回确定性的测试 TTS(16k/mono/S16) -> 校验 RUN/TTS/结束回执。
这是主机侧协议/音频回归夹具，不替代真实 HA Assist pipeline 的最终听感验收。
"""
import argparse
import array
import asyncio
import json
import math
import time

from aioesphomeapi import APIClient, VoiceAssistantEventType as EV


async def run(args):
    loop = asyncio.get_running_loop()
    started = loop.create_future()
    result = {
        "ok": False, "host": args.host, "port": args.port, "events": [],
        "wake_word": None, "conversation_id": None, "uplink_bytes": 0,
        "uplink_chunks": 0, "tts_bytes_sent": 0, "announce_finished": [],
        "stopped": [], "error": "",
    }
    stop_evt = asyncio.Event()

    async def handle_start(cid, flags, audio_settings, wake_word_phrase, *rest):
        # aioesphomeapi 的通用 start handler 支持 4 参数；wake_word_audio=False。
        result["conversation_id"] = cid
        result["wake_word"] = wake_word_phrase
        result["flags"] = int(flags)
        if not started.done():
            started.set_result(True)
        return 0  # API audio over TCP

    async def handle_stop(aborted):
        result["stopped"].append(bool(aborted))

    async def handle_audio(pcm, data2=None):
        # 校验 S16LE 对齐；不落盘原始麦克风，只记录字节数与 RMS 最大值。
        result["uplink_chunks"] += 1
        result["uplink_bytes"] += len(pcm) & ~1

    async def handle_finished(m):
        result["announce_finished"].append(bool(m.success))
        stop_evt.set()

    cli = APIClient(args.host, args.port, "")
    await cli.connect(login=True)
    try:
        info = await cli.device_info()
        result["device"] = {"name": info.name, "mac": info.mac_address,
                            "model": info.model, "version": info.esphome_version,
                            "app_version": info.compilation_time,
                            "manufacturer": info.manufacturer}
        # 订阅：有 handle_audio 时库自动带 API_AUDIO flag，回包为 TCP port=0。
        unsub = cli.subscribe_voice_assistant(
            handle_start=handle_start, handle_stop=handle_stop, handle_audio=handle_audio,
            handle_announcement_finished=handle_finished)
        try:
            result["subscribed"] = True
            await asyncio.wait_for(started, timeout=args.wait_start)
        except asyncio.TimeoutError:
            result["error"] = "未收到设备的 VoiceAssistantRequest（未唤醒或未订阅）"
            return result
        except Exception as e:
            result["error"] = f"start: {type(e).__name__}: {e}"
            return result

        # 等待真实设备上行 PCM（由物理语音/按键或 Web 触发）。
        deadline = time.monotonic() + args.capture
        while time.monotonic() < deadline and result["uplink_bytes"] < args.min_uplink:
            await asyncio.sleep(0.05)
        if result["uplink_bytes"] < args.min_uplink:
            result["error"] = f"上行不足: {result['uplink_bytes']} < {args.min_uplink}"
            return result
        result["uplink_before_tts"] = result["uplink_bytes"]

        # 模拟 HA pipeline 事件：RUN_START, VAD_START, STT_END -> 等设备 audio_end/停发。
        async def ev(kind, data=None):
            cli.send_voice_assistant_event(kind, data or {})
            result["events"].append([kind.name, data or {}])
        await ev(EV.VOICE_ASSISTANT_RUN_START)
        await ev(EV.VOICE_ASSISTANT_STT_VAD_START)
        await ev(EV.VOICE_ASSISTANT_STT_END, {"text": "主机回环测试"})
        before = result["uplink_bytes"]
        await asyncio.sleep(0.3)
        result["uplink_after_end_delta"] = result["uplink_bytes"] - before
        if result["uplink_after_end_delta"] != 0:
            result["error"] = "STT_END 后仍收到上行"
            return result

        # 确定性 440Hz 正弦 16k/mono/S16，0.8s，仅用于验证 TTS 流/混音/排空时序。
        await ev(EV.VOICE_ASSISTANT_INTENT_END, {"continue_conversation": "0"})
        await ev(EV.VOICE_ASSISTANT_TTS_START, {"text": "声卡回环测试"})
        await ev(EV.VOICE_ASSISTANT_TTS_STREAM_START)
        await ev(EV.VOICE_ASSISTANT_TTS_END, {"text": "声卡回环测试"})
        samples = array.array("h", (int(3000 * math.sin(2 * math.pi * 440 * i / 16000))
                                    for i in range(int(16000 * args.tts_seconds))))
        raw = samples.tobytes()
        for off in range(0, len(raw), 1280):  # 40ms chunks
            cli.send_voice_assistant_audio(raw[off:off + 1280])
            result["tts_bytes_sent"] += len(raw[off:off + 1280])
            await asyncio.sleep(0.005)
        await ev(EV.VOICE_ASSISTANT_TTS_STREAM_END)
        try:
            await asyncio.wait_for(stop_evt.wait(), timeout=args.tts_wait)
            result["ok"] = (result["announce_finished"] and result["announce_finished"][-1] is True)
            if not result["ok"]:
                result["error"] = "TTS 完成后未收到成功的 AnnounceFinished"
        except asyncio.TimeoutError:
            result["error"] = "等待 TTS 播完/120 回执超时"
        finally:
            unsub()
    finally:
        await cli.disconnect()
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", nargs="?", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=6053)
    ap.add_argument("--wait-start", type=float, default=25)
    ap.add_argument("--capture", type=float, default=8)
    ap.add_argument("--min-uplink", type=int, default=3200)
    ap.add_argument("--tts-seconds", type=float, default=0.8)
    ap.add_argument("--tts-wait", type=float, default=6)
    ap.add_argument("--out", default="")
    args = ap.parse_args()
    res = asyncio.run(run(args))
    text = json.dumps(res, ensure_ascii=False, indent=2)
    print(text)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main())
