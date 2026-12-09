import asyncio
import itertools
import struct
import time

HDR = struct.Struct("<BBHI")
T_VIDEO, T_MIC, T_TTS, T_STATUS, T_CMD, T_PING, T_PONG, T_FLUSH, T_MUSIC = range(1, 10)
P_CTRL, P_AUDIO, P_MUSIC = 0, 1, 2


def pack_frame(msg_type: int, payload: bytes = b"", seq: int = 0, flags: int = 0) -> bytes:
    """Pack an 8-byte framed binary WebSocket message."""
    ts_ms = int(time.monotonic() * 1000) & 0xFFFFFFFF
    return HDR.pack(msg_type, flags, seq & 0xFFFF, ts_ms) + payload


class EspPeer:
    """Priority-ordered WebSocket writer for control, TTS audio, and music frames."""

    MUSIC_MAX_PENDING = 15

    def __init__(self, ws) -> None:
        self.ws = ws
        self.q: asyncio.PriorityQueue = asyncio.PriorityQueue(maxsize=256)
        self._n = itertools.count()
        self.audio_gen = 0
        self._seq = 0
        self.music_pending = 0

    def send_ctrl(self, text: str) -> None:
        self._put(P_CTRL, self.audio_gen, pack_frame(T_CMD, text.strip().encode("utf-8")))

    def send_tts(self, pcm20ms: bytes) -> None:
        self._seq = (self._seq + 1) & 0xFFFF
        self._put(P_AUDIO, self.audio_gen, pack_frame(T_TTS, pcm20ms, self._seq))

    def send_music(self, pcm20ms: bytes, seq: int) -> None:
        if self.music_pending >= self.MUSIC_MAX_PENDING:
            return
        if self._put(P_MUSIC, 0, pack_frame(T_MUSIC, pcm20ms, seq)):
            self.music_pending += 1

    def flush_audio(self) -> None:
        self.audio_gen += 1
        self._put(P_CTRL, self.audio_gen, pack_frame(T_FLUSH))

    def _put(self, prio: int, gen: int, frame: bytes) -> bool:
        try:
            self.q.put_nowait((prio, next(self._n), gen, frame))
            return True
        except asyncio.QueueFull:
            if prio == P_CTRL:
                raise
            return False

    async def writer(self) -> None:
        while True:
            prio, _, gen, frame = await self.q.get()
            if prio == P_MUSIC and self.music_pending > 0:
                self.music_pending -= 1
            if prio == P_AUDIO and gen != self.audio_gen:
                continue
            if self.ws.closed:
                break
            await self.ws.send_bytes(frame)
