import asyncio
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.dirname(__file__)))

from peer import (
    EspPeer,
    HDR,
    P_AUDIO,
    P_CTRL,
    P_MUSIC,
    T_CMD,
    T_FLUSH,
    T_MUSIC,
    T_TTS,
    T_VIDEO,
    pack_frame,
)


class _DummyWS:
    def __init__(self):
        self.closed = False
        self.sent = []

    async def send_bytes(self, b: bytes) -> None:
        self.sent.append(b)


def test_pack_frame_header():
    pkt = pack_frame(T_VIDEO, b"\xff\xd8\xff", seq=42, flags=1)
    t, ver, seq, ts = HDR.unpack_from(pkt)
    assert t == T_VIDEO
    assert ver == 1
    assert seq == 42
    assert ts >= 0
    assert pkt[HDR.size :] == b"\xff\xd8\xff"


def test_priority_and_flush():
    async def run():
        ws = _DummyWS()
        peer = EspPeer(ws)
        peer.send_music(b"\x01" * 640, seq=1)
        peer.send_tts(b"\x02" * 640)
        peer.send_ctrl("FACE:HAPPY")
        # PriorityQueue pops smallest prio first: CTRL(0) -> AUDIO(1) -> MUSIC(2)
        p0 = peer.q.get_nowait()
        p1 = peer.q.get_nowait()
        p2 = peer.q.get_nowait()
        assert p0[0] == P_CTRL and HDR.unpack_from(p0[3])[0] == T_CMD
        assert p1[0] == P_AUDIO and HDR.unpack_from(p1[3])[0] == T_TTS
        assert p2[0] == P_MUSIC and HDR.unpack_from(p2[3])[0] == T_MUSIC

        # Flush bumps audio_gen so writer skips stale TTS and sends T_FLUSH first
        peer.send_tts(b"\x03" * 640)
        peer.flush_audio()
        w = asyncio.create_task(peer.writer())
        await asyncio.sleep(0.05)
        w.cancel()
        assert len(ws.sent) == 1
        assert HDR.unpack_from(ws.sent[0])[0] == T_FLUSH

    asyncio.run(run())
