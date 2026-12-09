import asyncio
import os
import sys

from aiohttp import web

sys.path.insert(0, os.path.dirname(os.path.dirname(__file__)))

from webrtc_server import recompute_mode, set_mode


class _DummySource:
    url = "dummy"
    ws = None
    peer = None


def test_mode_transitions():
    app = web.Application()
    app["source"] = _DummySource()
    app["state"] = {"mode": "IDLE", "music": {"playing": False}, "video_viewers": 0, "voice_active": False}

    async def run():
        assert await recompute_mode(app) == "IDLE"
        app["state"]["video_viewers"] = 1
        assert await recompute_mode(app) == "WATCH"
        app["state"]["voice_active"] = True
        assert await recompute_mode(app) == "VOICE"
        app["state"]["music"] = {"playing": True}
        assert await recompute_mode(app) == "MUSIC"
        app["state"]["music"] = {"playing": False}
        assert await recompute_mode(app) == "VOICE"
        app["state"]["voice_active"] = False
        assert await recompute_mode(app) == "WATCH"
        await set_mode(app, "IDLE", manual=True)
        assert await recompute_mode(app) == "IDLE"

    asyncio.run(run())
