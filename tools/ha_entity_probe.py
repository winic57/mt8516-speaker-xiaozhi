#!/usr/bin/env python3
"""用真实 aioesphomeapi 验证叮咚 ESPHome 只读实体与共享音量写命令（主机侧回归）。"""
import argparse
import asyncio
import json
from aioesphomeapi import APIClient, MediaPlayerCommand


async def run(host, port):
    cli = APIClient(host, port, "")
    await cli.connect(login=True)
    states = []
    media = {"state": None, "volume": None, "muted": None}
    out = {"ok": False, "entities": [], "media": media, "error": ""}

    def on_state(e):
        name = type(e).__name__
        states.append(name)
        if name == "MediaPlayerEntityState":
            media["state"] = str(getattr(e, "state", None))
            media["volume"] = getattr(e, "volume", None)
            media["muted"] = getattr(e, "muted", None)

    try:
        info, entities, _ = await cli.device_info_and_list_entities()
        out["device"] = {"name": info.name, "model": info.model, "app": info.compilation_time}
        out["entities"] = [{"type": type(e).__name__, "key": getattr(e, "key", None),
                            "name": getattr(e, "name", None),
                            "features": getattr(e, "feature_flags", None)} for e in entities]
        cli.subscribe_states(on_state)
        await asyncio.sleep(0.8)
        # 75% 命中曲线档位；52% 是初始档位。MUTE/UNMUTE 操作共享静音，不冒充音量0。
        cli.media_player_command(1, volume=0.75)
        await asyncio.sleep(0.8)
        out["after_volume_75"] = dict(media)
        cli.media_player_command(1, command=MediaPlayerCommand.MUTE)
        await asyncio.sleep(0.8)
        out["after_mute"] = dict(media)
        cli.media_player_command(1, command=MediaPlayerCommand.UNMUTE)
        await asyncio.sleep(0.8)
        out["after_unmute"] = dict(media)
        cli.media_player_command(1, volume=0.52)
        await asyncio.sleep(0.8)
        out["after_restore_52"] = dict(media)
        out["state_callbacks"] = len(states)
        out["ok"] = (
            out["after_volume_75"]["volume"] is not None
            and abs(out["after_volume_75"]["volume"] - 0.75) < 0.011
            and out["after_volume_75"]["muted"] is False
            and out["after_mute"]["muted"] is True
            and abs(out["after_mute"]["volume"] - 0.75) < 0.011
            and out["after_unmute"]["muted"] is False
            and abs(out["after_restore_52"]["volume"] - 0.52) < 0.011
        )
        if not out["ok"]:
            out["error"] = "实体状态未按共享音量/静音预期收敛"
    finally:
        await cli.disconnect()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", nargs="?", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=6053)
    ap.add_argument("--out", default="")
    a = ap.parse_args()
    res = asyncio.run(run(a.host, a.port))
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    print(txt)
    if a.out:
        open(a.out, "w", encoding="utf-8").write(txt + "\n")
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
