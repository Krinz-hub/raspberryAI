import asyncio
import os
import sys

from aiohttp.test_utils import TestClient, TestServer

sys.path.insert(0, os.path.dirname(os.path.dirname(__file__)))

from peer import HDR, T_CMD, T_PING, T_PONG, T_STATUS, pack_frame
from webrtc_server import SilenceTracker, _parse_spotify_web_title, create_app


def test_spotify_web_and_silence_tracker():
    sp = _parse_spotify_web_title("Blinding Lights • The Weeknd - Spotify")
    assert sp["title"] == "Blinding Lights"
    assert sp["artist"] == "The Weeknd"
    assert sp["source"] == "Spotify Web"

    st = SilenceTracker(threshold_rms=20.0, hold_sec=0.05)
    assert st.feed(b"\x00" * 640) is False
    import time
    time.sleep(0.06)
    assert st.feed(b"\x00" * 640) is True
    assert st.feed((b"\x00\x20") * 320) is False


def test_api_and_ws_roundtrip():
    async def run():
        app = create_app(ws_mode=True)
        async with TestClient(TestServer(app)) as client:
            # Unauthorized WS rejected
            resp = await client.get("/ws/esp?token=wrong")
            assert resp.status == 401

            # Authorized WS connects + exchanges PING/PONG + STATUS
            async with client.ws_connect("/ws/esp?token=jelly-lab-2026") as ws:
                await ws.send_bytes(pack_frame(T_STATUS, b'{"type":"esp_status","tft":"FACE","face":"IDLE","link":"LAN","rtt_ms":7}'))
                await ws.send_bytes(pack_frame(T_PING, b"\x01\x02\x03\x04", seq=9))
                pong = await ws.receive_bytes()
                t, _, seq, _ = HDR.unpack_from(pong)
                assert t == T_PONG and seq == 9 and pong[HDR.size :] == b"\x01\x02\x03\x04"

                r = await client.get("/api/stats")
                assert r.status == 200
                st = await r.json()
                assert st["esp_connected"] is True
                assert st["esp_state"]["link"] == "LAN"

                # Mode override via /api/cmd
                r2 = await client.post("/api/cmd", json={"cmd": "MODE:WATCH"})
                assert r2.status == 200
                d2 = await r2.json()
                assert d2["mode"] == "WATCH"

                # Invalid cmd rejected
                r3 = await client.post("/api/cmd", json={"cmd": "DROP_TABLES"})
                assert r3.status == 400

    asyncio.run(run())
