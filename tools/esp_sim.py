#!/usr/bin/env python3
"""Headless ESP32-S3 WebSocket simulator for soak testing webrtc_server.py."""
import argparse
import asyncio
import json
import sys
import os
import time

import aiohttp

sys.path.insert(0, os.path.dirname(os.path.dirname(__file__)))
from peer import HDR, T_CMD, T_FLUSH, T_MUSIC, T_PING, T_PONG, T_STATUS, T_TTS, T_VIDEO, pack_frame

# Minimal valid 1x1 JPEG
FAKE_JPEG = (
    b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00"
    b"\xff\xdb\x00C\x00\x08\x06\x06\x07\x06\x05\x08\x07\x07\x07\t\t\x08\n\x0c"
    b"\x14\r\x0c\x0b\x0b\x0c\x19\x12\x13\x0f\x14\x1d\x1a\x1f\x1e\x1d\x1a\x1c"
    b"\x1c $.' \",#\x1c\x1c(7),01444\x1f'9=82<.342\xff\xc0\x00\x0b\x08\x00"
    b"\x01\x00\x01\x01\x01\x11\x00\xff\xc4\x00\x1f\x00\x00\x01\x05\x01\x01"
    b"\x01\x01\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x01\x02\x03\x04\x05"
    b"\x06\x07\x08\t\n\x0b\xff\xda\x00\x08\x01\x01\x00\x00?\x00\xfb\xd4P\xff\xd9"
)


async def run_sim(url: str, duration: float) -> None:
    vid_on = True
    seq = 0
    rx_counts = {"cmd": 0, "tts": 0, "music": 0, "flush": 0, "pong": 0}
    async with aiohttp.ClientSession() as session:
        async with session.ws_connect(url) as ws:
            print(f"[esp_sim] connected to {url}")
            t_end = time.monotonic() + duration

            async def reader():
                nonlocal vid_on
                async for msg in ws:
                    if msg.type == aiohttp.WSMsgType.BINARY and len(msg.data) >= HDR.size:
                        t, _, _, _ = HDR.unpack_from(msg.data)
                        body = msg.data[HDR.size :]
                        if t == T_CMD:
                            rx_counts["cmd"] += 1
                            cmd = body.decode("utf-8", errors="ignore")
                            if cmd == "WS_VID_ON":
                                vid_on = True
                            elif cmd == "WS_VID_OFF":
                                vid_on = False
                        elif t == T_TTS:
                            rx_counts["tts"] += 1
                        elif t == T_MUSIC:
                            rx_counts["music"] += 1
                        elif t == T_FLUSH:
                            rx_counts["flush"] += 1
                        elif t == T_PONG:
                            rx_counts["pong"] += 1

            rtask = asyncio.create_task(reader())
            last_status = 0.0
            try:
                while time.monotonic() < t_end:
                    now = time.monotonic()
                    if vid_on:
                        await ws.send_bytes(pack_frame(T_VIDEO, FAKE_JPEG, seq=seq))
                        seq += 1
                    if now - last_status >= 1.0:
                        last_status = now
                        st = json.dumps({
                            "type": "esp_status", "tft": "FACE", "face": "IDLE",
                            "link": "LAN", "rtt_ms": 4, "fps": 20, "jpeg_q": 14,
                            "free_heap": 180000, "free_psram": 7500000,
                        }).encode()
                        await ws.send_bytes(pack_frame(T_STATUS, st))
                        await ws.send_bytes(pack_frame(T_PING, b"\x00\x00\x00\x00", seq=seq))
                    await asyncio.sleep(0.05)
            finally:
                rtask.cancel()
                print(f"[esp_sim] done: tx_video={seq}, rx={rx_counts}")


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--url", default="ws://127.0.0.1:8080/ws/esp?token=jelly-lab-2026")
    p.add_argument("--duration", type=float, default=5.0)
    args = p.parse_args()
    asyncio.run(run_sim(args.url, args.duration))
