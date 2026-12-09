import argparse
import asyncio
import fcntl
import io
import json
import logging
import os
import re
import select
import struct
import sys
import termios
import threading
import time
from fractions import Fraction

import aiohttp
from aiohttp import web
from PIL import Image

from peer import EspPeer, HDR, T_MIC, T_PING, T_PONG, T_STATUS, T_VIDEO, pack_frame
from orchestrator import (
    CAPTURES_DIR,
    CONVO_HISTORY,
    MicGate,
    SENT_RE,
    capture_moment_video,
    detect_person_in_frame,
    llm_tokens,
    plan_with_tara_slm,
    route_fast_command,
    run_vision,
    sentences,
    speak_local_pi,
    text_to_pcm_16k,
    transcribe_pcm_16k,
    transcribe_pcm_16k_async,
    tts_pcm16k_async,
)

logging.basicConfig(level=logging.INFO, format="%(asctime)s [%(levelname)s] %(message)s")
log = logging.getLogger("esp32-webrtc")


class MJPEGSource:
    """Continuously reads JPEG frames from an ESP32 MJPEG HTTP stream."""

    def __init__(self, url: str) -> None:
        self.url = url
        self.latest_jpeg: bytes | None = None
        self.frame_seq = 0
        self.cond = asyncio.Condition()
        self._task: asyncio.Task | None = None

    def start(self) -> None:
        if self._task is None or self._task.done():
            self._task = asyncio.create_task(self._run())

    async def stop(self) -> None:
        if self._task and not self._task.done():
            self._task.cancel()
            try:
                await self._task
            except asyncio.CancelledError:
                pass

    async def _run(self) -> None:
        timeout = aiohttp.ClientTimeout(total=None, sock_connect=5, sock_read=10)
        while True:
            try:
                log.info("Connecting to ESP32 stream: %s", self.url)
                async with aiohttp.ClientSession(timeout=timeout) as session:
                    async with session.get(self.url) as resp:
                        resp.raise_for_status()
                        log.info("Connected to ESP32 stream (status=%s)", resp.status)
                        buf = bytearray()
                        async for chunk in resp.content.iter_any():
                            buf.extend(chunk)
                            # Extract complete JPEG frames bounded by SOI (FFD8) and EOI (FFD9)
                            newest_jpeg: bytes | None = None
                            while True:
                                start = buf.find(b"\xff\xd8")
                                if start == -1:
                                    buf.clear()
                                    break
                                end = buf.find(b"\xff\xd9", start + 2)
                                if end == -1:
                                    if start > 0:
                                        del buf[:start]
                                    break
                                newest_jpeg = bytes(buf[start : end + 2])
                                del buf[: end + 2]
                            if newest_jpeg is not None:
                                async with self.cond:
                                    self.latest_jpeg = newest_jpeg
                                    self.frame_seq += 1
                                    self.cond.notify_all()
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                log.warning("ESP32 stream error (%s); retrying in 2s...", exc)
                await asyncio.sleep(2)


class WebSocketSource:
    """Receives JPEG frames & mic PCM from an ESP32-S3 over Tailscale Funnel WSS (/ws/esp)."""

    MIC_MAGIC = b"\xbb\x66\xbb\x66"

    def __init__(self, loop: asyncio.AbstractEventLoop | None = None) -> None:
        self.url = "wss://tailscale-funnel/ws/esp"
        self.latest_jpeg: bytes | None = None
        self.frame_seq = 0
        self.cond = asyncio.Condition()
        self.ws: web.WebSocketResponse | None = None
        self.peer: EspPeer | None = None
        self._loop = loop
        self._mic_event = asyncio.Event()
        self._mic_pcm: bytes = b""
        self._send_lock = asyncio.Lock()
        self.utt_queue: asyncio.Queue[bytes] = asyncio.Queue(maxsize=2)
        self.tts_task: asyncio.Task | None = None
        self.wake_enabled: bool = False
        self.mic_gate = MicGate(
            self._on_utt,
            on_barge_in=self._on_barge_in,
            barge_in_rms=float(os.environ.get("BARGE_IN_RMS", "450.0")),
        )
        self.esp_state: dict = {"tft": "FACE", "face": "IDLE", "echo": False, "cmd": ""}

    def _on_utt(self, pcm: bytes) -> None:
        if self.utt_queue.full():
            try:
                self.utt_queue.get_nowait()
            except asyncio.QueueEmpty:
                pass
        try:
            self.utt_queue.put_nowait(pcm)
        except asyncio.QueueFull:
            pass

    def _on_barge_in(self) -> None:
        if self.tts_task and not self.tts_task.done():
            log.info("Barge-in detected: flushing ESP audio and cancelling TTS")
            if self.peer and not self.peer.ws.closed:
                self.peer.flush_audio()
            self.tts_task.cancel()

    def start(self) -> None:
        self._loop = asyncio.get_running_loop()

    async def stop(self) -> None:
        if self.ws and not self.ws.closed:
            await self.ws.close()

    async def send_command_async(self, cmd: str) -> bool:
        for _ in range(15):
            peer = self.peer
            if peer and not peer.ws.closed:
                try:
                    peer.send_ctrl(cmd)
                    return True
                except Exception:
                    return False
            await asyncio.sleep(0.1)
        return False

    async def play_pcm_async(self, pcm: bytes) -> bool:
        peer = self.peer
        if not pcm or not peer or peer.ws.closed:
            return False
        try:
            for i in range(0, len(pcm), 640):
                chunk = pcm[i : i + 640]
                if len(chunk) & 1:
                    chunk = chunk[:-1]
                if chunk:
                    peer.send_tts(chunk)
            return True
        except Exception:
            return False

    async def record_mic_pcm_async(self, sec: int = 2) -> bytes:
        if not self.ws or self.ws.closed:
            return b""
        self._mic_pcm = b""
        self._mic_event.clear()
        await self.send_command_async(f"MIC_SAMPLE {sec}")
        try:
            await asyncio.wait_for(self._mic_event.wait(), timeout=sec + 4.0)
            return self._mic_pcm
        except asyncio.TimeoutError:
            return b""

    async def request_snapshot_async(self, timeout: float = 3.0) -> bytes | None:
        if not self.ws or self.ws.closed:
            return self.latest_jpeg
        old_seq = self.frame_seq
        if not await self.send_command_async("SNAP"):
            return self.latest_jpeg
        deadline = asyncio.get_running_loop().time() + timeout
        async with self.cond:
            while self.frame_seq == old_seq:
                rem = deadline - asyncio.get_running_loop().time()
                if rem <= 0:
                    break
                try:
                    await asyncio.wait_for(self.cond.wait(), timeout=rem)
                except asyncio.TimeoutError:
                    break
            return self.latest_jpeg

    async def handle_ws(self, request: web.Request) -> web.WebSocketResponse:
        expected = os.environ.get("ESP_WS_TOKEN", "jelly-lab-2026")
        if expected and request.query.get("token", "") != expected:
            return web.Response(status=401, text="Unauthorized")

        ws = web.WebSocketResponse(max_msg_size=2 ** 20, heartbeat=15)
        await ws.prepare(request)
        if self.ws and not self.ws.closed:
            await self.ws.close()
        self.ws = ws
        peer = EspPeer(ws)
        self.peer = peer
        wtask = asyncio.create_task(peer.writer())
        if self.wake_enabled:
            peer.send_ctrl("MIC_STREAM_ON")
        remote_ip = request.headers.get("X-Forwarded-For", request.remote)
        log.info("ESP32 connected over WS from %s", remote_ip)

        def _apply_status(payload: dict) -> None:
            if isinstance(payload, dict) and payload.get("type") == "esp_status":
                self.esp_state = {
                    "tft": payload.get("tft", "FACE"),
                    "face": payload.get("face", "IDLE"),
                    "echo": bool(payload.get("echo", False)),
                    "vflip": bool(payload.get("vflip", True)),
                    "hmirror": bool(payload.get("hmirror", False)),
                    "cam": bool(payload.get("cam", True)),
                    "link": payload.get("link", ""),
                    "reset_reason": payload.get("reset_reason", ""),
                    "uptime_s": payload.get("uptime_s", 0),
                    "rtt_ms": payload.get("rtt_ms", -1),
                    "underruns": payload.get("underruns", 0),
                    "drops": payload.get("drops", 0),
                    "ring_fill_ms": payload.get("ring_fill_ms", 0),
                    "fps": payload.get("fps", 0),
                    "jpeg_q": payload.get("jpeg_q", 0),
                    "ws_send_ms_p95": payload.get("ws_send_ms_p95", 0),
                    "free_heap": payload.get("free_heap", 0),
                    "free_psram": payload.get("free_psram", 0),
                    "ip": payload.get("ip", ""),
                    "cmd": payload.get("cmd", ""),
                }

        try:
            async for msg in ws:
                if msg.type == aiohttp.WSMsgType.BINARY:
                    data = msg.data
                    if data.startswith(self.MIC_MAGIC) and len(data) > 8:
                        self._mic_pcm = data[8:]
                        self._mic_event.set()
                    elif data.startswith(b"\xff\xd8"):
                        async with self.cond:
                            self.latest_jpeg = data
                            self.frame_seq += 1
                            self.cond.notify_all()
                    elif len(data) >= HDR.size:
                        t, _, seq, _ = HDR.unpack_from(data)
                        body = data[HDR.size:]
                        if t == T_VIDEO and body.startswith(b"\xff\xd8"):
                            async with self.cond:
                                self.latest_jpeg = body
                                self.frame_seq += 1
                                self.cond.notify_all()
                        elif t == T_MIC:
                            if len(body) <= 2560:
                                self.mic_gate.feed_chunk(body)
                            else:
                                self._mic_pcm = body
                                self._mic_event.set()
                        elif t == T_STATUS:
                            try:
                                _apply_status(json.loads(body.decode("utf-8")))
                            except Exception:
                                pass
                        elif t == T_PING:
                            await ws.send_bytes(pack_frame(T_PONG, body, seq))
                elif msg.type == aiohttp.WSMsgType.TEXT:
                    try:
                        _apply_status(json.loads(msg.data))
                    except Exception:
                        log.info("ESP32 WS msg: %s", msg.data)
                elif msg.type == aiohttp.WSMsgType.ERROR:
                    log.warning("ESP32 WS error: %s", ws.exception())
        finally:
            wtask.cancel()
            try:
                await wtask
            except asyncio.CancelledError:
                pass
            if self.ws is ws:
                self.ws = None
                self.peer = None
            log.info("ESP32 WS disconnected")
        return ws


class SerialSource:
    """Reads length-prefixed JPEG frames and mic PCM over USB Serial from the ESP32-S3."""

    MAGIC = b"\xaa\x55\xaa\x55"
    MIC_MAGIC = b"\xbb\x66\xbb\x66"

    def __init__(self, port: str) -> None:
        self.url = f"serial://{port}"
        self.port = port
        self.latest_jpeg: bytes | None = None
        self.frame_seq = 0
        self.cond = asyncio.Condition()
        self._stop_event = threading.Event()
        self._thread: threading.Thread | None = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._fd: int | None = None
        self._write_lock = threading.Lock()
        self._mic_event = threading.Event()
        self._mic_pcm: bytes = b""

    def start(self) -> None:
        self._loop = asyncio.get_running_loop()
        self._stop_event.clear()
        self._thread = threading.Thread(target=self._run_thread, daemon=True)
        self._thread.start()

    async def stop(self) -> None:
        self._stop_event.set()
        if self._thread and self._thread.is_alive():
            self._thread.join(timeout=2)

    def _publish(self, jpeg: bytes) -> None:
        async def _notify() -> None:
            async with self.cond:
                self.latest_jpeg = jpeg
                self.frame_seq += 1
                self.cond.notify_all()

        if self._loop and self._loop.is_running():
            asyncio.run_coroutine_threadsafe(_notify(), self._loop)

    def send_command(self, cmd: str) -> bool:
        with self._write_lock:
            if self._fd is None:
                return False
            try:
                os.write(self._fd, (cmd.strip() + "\n").encode("ascii"))
                return True
            except OSError:
                return False

    def play_pcm(self, pcm: bytes) -> bool:
        if not pcm:
            return False
        with self._write_lock:
            if self._fd is None:
                return False
            try:
                os.write(self._fd, b"STOP\n")
                time.sleep(0.05)
                os.write(self._fd, b"AUDIO_RAW\n")
                time.sleep(0.08)
                t0 = time.monotonic()
                sent = 0
                for i in range(0, len(pcm), 512):
                    chunk = pcm[i : i + 512]
                    if len(chunk) & 1:
                        chunk = chunk[:-1]
                    if not chunk:
                        continue
                    pkt = b"\x55\xaa" + struct.pack("<H", len(chunk)) + chunk
                    view = memoryview(pkt)
                    while view:
                        n = os.write(self._fd, view)
                        view = view[n:]
                    sent += len(chunk)
                    target = t0 + sent / 32000.0
                    now = time.monotonic()
                    if target > now:
                        time.sleep(target - now)
                time.sleep(1.6) # wait for ESP32 AUDIO_RAW idle exit
                os.write(self._fd, b"STREAM\n")
                return True
            except OSError:
                return False

    def record_mic_pcm(self, sec: int = 2) -> bytes:
        self._mic_pcm = b""
        self._mic_event.clear()
        if not self.send_command(f"MIC_SAMPLE {sec}"):
            return b""
        if self._mic_event.wait(timeout=sec + 3.0):
            return self._mic_pcm
        return b""

    def _run_thread(self) -> None:
        while not self._stop_event.is_set():
            fd = None
            try:
                log.info("Opening ESP32 USB serial stream: %s", self.port)
                fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                self._fd = fd
                attrs = termios.tcgetattr(fd)
                baud = getattr(termios, "B921600", termios.B230400)
                attrs[4] = baud
                attrs[5] = baud
                attrs[2] = (
                    (attrs[2] & ~termios.PARENB & ~termios.CSTOPB & ~termios.CSIZE)
                    | termios.CS8
                    | termios.CLOCAL
                    | termios.CREAD
                )
                attrs[3] = 0
                attrs[0] = 0
                attrs[1] = 0
                termios.tcsetattr(fd, termios.TCSANOW, attrs)
                if sys.platform == "darwin":
                    for spd in (2000000, 921600):
                        try:
                            fcntl.ioctl(fd, 0x80045402, struct.pack("I", spd))
                            break
                        except OSError:
                            pass
                os.write(fd, b"STREAM\n")

                buf = bytearray()
                last_frame_t = time.monotonic()
                while not self._stop_event.is_set():
                    r, _, _ = select.select([fd], [], [], 0.2)
                    if not r:
                        if time.monotonic() - last_frame_t > 2.0:
                            try:
                                os.write(fd, b"STREAM\n")
                            except OSError:
                                break
                            last_frame_t = time.monotonic()
                        continue
                    try:
                        chunk = os.read(fd, 65536)
                    except BlockingIOError:
                        continue
                    if not chunk:
                        break
                    buf.extend(chunk)
                    newest: bytes | None = None
                    while True:
                        idx_v = buf.find(self.MAGIC)
                        idx_m = buf.find(self.MIC_MAGIC)
                        if idx_v == -1 and idx_m == -1:
                            if len(buf) > 4:
                                del buf[:-4]
                            break
                        if idx_m != -1 and (idx_v == -1 or idx_m < idx_v):
                            if len(buf) < idx_m + 8:
                                break
                            length = struct.unpack_from("<I", buf, idx_m + 4)[0]
                            if length > 400000:
                                del buf[: idx_m + 4]
                                continue
                            if len(buf) < idx_m + 8 + length:
                                break
                            self._mic_pcm = bytes(buf[idx_m + 8 : idx_m + 8 + length])
                            self._mic_event.set()
                            del buf[: idx_m + 8 + length]
                            continue
                        idx = idx_v
                        if len(buf) < idx + 8:
                            break
                        length = struct.unpack_from("<I", buf, idx + 4)[0]
                        if length > 500000:
                            del buf[: idx + 4]
                            continue
                        if len(buf) < idx + 8 + length:
                            break
                        newest = bytes(buf[idx + 8 : idx + 8 + length])
                        del buf[: idx + 8 + length]
                    if newest is not None:
                        last_frame_t = time.monotonic()
                        self._publish(newest)
            except Exception as exc:
                log.warning("Serial stream error (%s); retrying in 1s...", exc)
                time.sleep(1)
            finally:
                self._fd = None
                if fd is not None:
                    try:
                        os.write(fd, b"STOP\n")
                    except OSError:
                        pass
                    try:
                        os.close(fd)
                    except OSError:
                        pass


def _decode_jpeg(jpeg: bytes):
    from av import VideoFrame
    img = Image.open(io.BytesIO(jpeg))
    if img.mode != "RGB":
        img = img.convert("RGB")
    return VideoFrame.from_image(img)


def _make_camera_track(source):
    from aiortc import VideoStreamTrack
    from av import VideoFrame

    class ESP32CameraTrack(VideoStreamTrack):
        """WebRTC video track backed by the shared MJPEGSource."""

        kind = "video"

        def __init__(self, src) -> None:
            super().__init__()
            self.source = src
            self._last_seq = -1
            self._start_time: float | None = None

        async def recv(self) -> VideoFrame:
            async with self.source.cond:
                while self.source.latest_jpeg is None or self.source.frame_seq == self._last_seq:
                    await self.source.cond.wait()
                self._last_seq = self.source.frame_seq
                jpeg = self.source.latest_jpeg

            loop = asyncio.get_running_loop()
            frame = await loop.run_in_executor(None, _decode_jpeg, jpeg)

            now = time.monotonic()
            if self._start_time is None:
                self._start_time = now
            frame.pts = int((now - self._start_time) * 90000)
            frame.time_base = Fraction(1, 90000)
            return frame

    return ESP32CameraTrack(source)


async def index(request: web.Request) -> web.Response:
    html_path = os.path.join(os.path.dirname(__file__), "index.html")
    with open(html_path, "r", encoding="utf-8") as f:
        return web.Response(content_type="text/html", text=f.read())


async def health(request: web.Request) -> web.Response:
    source = request.app["source"]
    return web.json_response(
        {
            "stream_url": source.url,
            "has_frame": source.latest_jpeg is not None,
            "frame_seq": source.frame_seq,
        }
    )


MODES = {
    "IDLE":  dict(video=False, mic=True,  fps=0,  music=False),
    "WATCH": dict(video=True,  mic=True,  fps=20, music=False),
    "VOICE": dict(video=True,  mic=True,  fps=8,  music=False),
    "MUSIC": dict(video=False, mic=False, fps=0,  music=True),
}


async def _music_ctl(app: web.Application, enable: bool) -> None:
    source = app["source"]
    if enable:
        if not app.get("audio_stream_task") or app["audio_stream_task"].done():
            esp_ip = await asyncio.to_thread(_resolve_esp_ip, source)
            peer = source.peer if isinstance(source, WebSocketSource) else None
            link = source.esp_state.get("link", "LAN") if isinstance(source, WebSocketSource) else "LAN"
            app["audio_stream_task"] = asyncio.create_task(_music_udp_streamer(esp_ip, peer=peer, link=link, app=app))
    else:
        if app.get("audio_stream_task"):
            app["audio_stream_task"].cancel()
            app["audio_stream_task"] = None


async def set_mode(app: web.Application, m: str, *, manual: bool = False) -> bool:
    m = m.upper()
    if m not in MODES:
        return False
    st = app["state"]
    if manual:
        st["manual_mode"] = m
    elif st.get("manual_mode"):
        return True
    if st.get("mode") == m and not manual:
        return True
    c = MODES[m]
    st["mode"] = m
    source = app["source"]
    if isinstance(source, WebSocketSource) and source.peer and not source.peer.ws.closed:
        source.peer.send_ctrl(f"FPS:{c['fps']}")
        source.peer.send_ctrl("WS_VID_ON" if c["video"] else "WS_VID_OFF")
        source.peer.send_ctrl("MIC_ON" if c["mic"] else "MIC_OFF")
        source.peer.send_ctrl("CAM_ON" if c["video"] else "CAM_OFF")
    await _music_ctl(app, c["music"])
    log.info("Mode -> %s (manual=%s)", m, manual)
    return True


async def recompute_mode(app: web.Application) -> str:
    st = app["state"]
    if st.get("manual_mode"):
        target = st["manual_mode"]
    elif st.get("music", {}).get("playing"):
        target = "MUSIC"
    elif st.get("voice_active"):
        target = "VOICE"
    elif st.get("video_viewers", 0) > 0 or st.get("vision_needed", False):
        target = "WATCH"
    else:
        target = "IDLE"
    if target != st.get("mode"):
        await set_mode(app, target)
    return target


async def sync_video_state(app: web.Application) -> None:
    await recompute_mode(app)


async def mjpeg_stream(request: web.Request) -> web.StreamResponse:
    source = request.app["source"]
    st = request.app["state"]
    resp = web.StreamResponse(
        status=200,
        headers={
            "Content-Type": "multipart/x-mixed-replace; boundary=frame",
            "Cache-Control": "no-cache",
        },
    )
    await resp.prepare(request)
    st["video_viewers"] = st.get("video_viewers", 0) + 1
    await sync_video_state(request.app)
    last_seq = -1
    try:
        while True:
            async with source.cond:
                while source.latest_jpeg is None or source.frame_seq == last_seq:
                    await source.cond.wait()
                last_seq = source.frame_seq
                jpeg = source.latest_jpeg
            hdr = (
                f"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: {len(jpeg)}\r\n\r\n"
            ).encode("ascii")
            await resp.write(hdr + jpeg + b"\r\n")
    except (asyncio.CancelledError, ConnectionResetError):
        pass
    finally:
        st["video_viewers"] = max(0, st.get("video_viewers", 1) - 1)
        await sync_video_state(request.app)
    return resp


def _read_pi_stats() -> dict:
    stats: dict = {"temp_c": None, "load_1m": None, "mem_used_mb": None, "mem_total_mb": None}
    try:
        with open("/sys/class/thermal/thermal_zone0/temp", "r") as f:
            stats["temp_c"] = round(int(f.read().strip()) / 1000.0, 1)
    except OSError:
        pass
    try:
        stats["load_1m"] = round(os.getloadavg()[0], 2)
    except OSError:
        pass
    try:
        mem = {}
        with open("/proc/meminfo", "r") as f:
            for line in f:
                k, v = line.split(":", 1)
                mem[k] = int(v.strip().split()[0])
        total_kb = mem.get("MemTotal", 0)
        avail_kb = mem.get("MemAvailable", mem.get("MemFree", 0))
        if total_kb:
            stats["mem_total_mb"] = round(total_kb / 1024)
            stats["mem_used_mb"] = round((total_kb - avail_kb) / 1024)
    except OSError:
        pass
    return stats


async def api_stats(request: web.Request) -> web.Response:
    source = request.app["source"]
    st = request.app["state"]
    data = _read_pi_stats()
    data["frame_seq"] = source.frame_seq
    data["stream_url"] = source.url
    data["has_frame"] = source.latest_jpeg is not None
    data["esp_connected"] = (
        bool(source.ws and not source.ws.closed)
        if isinstance(source, WebSocketSource)
        else True
    )
    data["esp_state"] = getattr(source, "esp_state", None)
    data["last_event"] = st.get("last_event", "")
    data["last_model"] = st.get("last_model", "Jelly: Idle")
    data["wake_enabled"] = st.get("wake_enabled", False)
    data["mode"] = st.get("mode", "IDLE")
    data["video_viewers"] = st.get("video_viewers", 0)
    data["loop_lag_ms"] = st.get("loop_lag_ms", 0.0)
    data["voice_timings"] = st.get("voice_timings", {})
    data["music"] = st.get("music", {"playing": False, "title": "", "artist": "", "art_url": "", "source": ""})
    return web.json_response(data)


async def _send_esp_cmd(source, cmd: str) -> bool:
    if isinstance(source, WebSocketSource):
        return await source.send_command_async(cmd)
    if isinstance(source, SerialSource):
        return source.send_command(cmd)
    base = source.url.replace(":81/stream", "")
    if cmd in ("ECHO_ON", "ECHO_OFF"):
        path = "/echo?on=" + ("1" if cmd == "ECHO_ON" else "0")
    elif cmd in ("TFT_ON", "TFT_FACE"):
        path = "/tft?mode=face"
    elif cmd == "TFT_CAM":
        path = "/tft?mode=cam"
    elif cmd == "TFT_OFF":
        path = "/tft?mode=off"
    elif cmd.startswith("FACE:"):
        path = "/face?state=" + cmd.split(":", 1)[1].lower()
    else:
        path = f"/sound?type={cmd.lower()}"
    try:
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=3)) as session:
            async with session.get(base + path) as resp:
                return resp.status == 200
    except Exception:
        return False


async def speak_reply(
    app: web.Application,
    peer: EspPeer,
    prompt_or_text: str,
    *,
    is_direct_tts: bool = False,
    t_vad_end: float | None = None,
    t_stt_done: float | None = None,
) -> str:
    """Stream LLM->sentences->TTS (or direct TTS) in 20 ms chunks with barge-in support."""
    source = app["source"]
    if isinstance(source, WebSocketSource) and source.tts_task and not source.tts_task.done():
        source.tts_task.cancel()
        try:
            await source.tts_task
        except asyncio.CancelledError:
            pass

    async def _run() -> str:
        peer.flush_audio()
        peer.send_ctrl("TTS_BEGIN")
        q: asyncio.Queue[tuple[bytes, str] | None] = asyncio.Queue(maxsize=3)
        full_reply: list[str] = []
        t_first_tok = [None]
        t_first_aud = [None]

        async def _producer() -> None:
            try:
                if is_direct_tts:
                    parts = [s.strip() for s in SENT_RE.split(prompt_or_text) if s.strip()] or [prompt_or_text]
                    for s in parts:
                        full_reply.append(s)
                        pcm = await tts_pcm16k_async(s)
                        if pcm:
                            await q.put((pcm, s))
                else:
                    async with aiohttp.ClientSession() as session:
                        async def _tok_gen():
                            async for tok in llm_tokens(session, prompt_or_text):
                                if t_first_tok[0] is None:
                                    t_first_tok[0] = time.monotonic()
                                yield tok
                        async for s in sentences(_tok_gen()):
                            full_reply.append(s)
                            pcm = await tts_pcm16k_async(s)
                            if pcm:
                                await q.put((pcm, s))
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                log.warning("speak_reply producer error: %s", exc)
            finally:
                await q.put(None)

        prod = asyncio.create_task(_producer())
        t0: float | None = None
        sent_ms = 0
        try:
            while True:
                item = await q.get()
                if item is None:
                    break
                pcm, _ = item
                for i in range(0, len(pcm), 640):
                    chunk = pcm[i : i + 640]
                    if len(chunk) & 1:
                        chunk = chunk[:-1]
                    if not chunk:
                        continue
                    peer.send_tts(chunk)
                    if t_first_aud[0] is None:
                        t_first_aud[0] = time.monotonic()
                        if t_vad_end is not None:
                            app["state"]["voice_timings"] = {
                                "vad_to_stt_ms": round(((t_stt_done or t_first_aud[0]) - t_vad_end) * 1000, 1),
                                "stt_to_first_token_ms": round(((t_first_tok[0] or t_first_aud[0]) - (t_stt_done or t_vad_end)) * 1000, 1),
                                "first_token_to_audio_ms": round((t_first_aud[0] - (t_first_tok[0] or t_stt_done or t_vad_end)) * 1000, 1),
                                "total_ms": round((t_first_aud[0] - t_vad_end) * 1000, 1),
                            }
                            log.info("Voice timings: %s", app["state"]["voice_timings"])
                    sent_ms += 20
                    t0 = t0 or time.monotonic()
                    ahead = sent_ms / 1000.0 - (time.monotonic() - t0)
                    if ahead > 0.6:
                        await asyncio.sleep(ahead - 0.5)
        finally:
            prod.cancel()
            try:
                await prod
            except asyncio.CancelledError:
                pass
            peer.send_ctrl("TTS_END")
        return " ".join(full_reply).strip()

    task = asyncio.create_task(_run())
    if isinstance(source, WebSocketSource):
        source.tts_task = task
    try:
        return await task
    except asyncio.CancelledError:
        return ""
    finally:
        if isinstance(source, WebSocketSource) and source.tts_task is task:
            source.tts_task = None


async def _speak_on_esp(app: web.Application, text: str) -> None:
    source = app["source"]
    loop = asyncio.get_running_loop()
    if os.environ.get("AUDIO_OUT", "esp").lower() != "esp":
        await _send_esp_cmd(source, "FACE:SPEAKING")
        log.info("Speaking locally on Pi/Bluetooth: %s", text[:80])
        await loop.run_in_executor(None, speak_local_pi, text)
        await _send_esp_cmd(source, "FACE:HAPPY")
        await asyncio.sleep(0.8)
        await _send_esp_cmd(source, "FACE:IDLE")
        return

    if isinstance(source, WebSocketSource) and source.peer and not source.peer.ws.closed:
        await speak_reply(app, source.peer, text, is_direct_tts=True)
        return

    await _send_esp_cmd(source, "FACE:SPEAKING")
    pcm = await tts_pcm16k_async(text) or await loop.run_in_executor(None, text_to_pcm_16k, text)
    if pcm:
        log.info("Speaking %d bytes PCM on ESP32: %s", len(pcm), text[:80])
        if isinstance(source, SerialSource):
            await loop.run_in_executor(None, source.play_pcm, pcm)
        else:
            base = source.url.replace(":81/stream", "")
            try:
                async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=20)) as session:
                    await session.post(base + "/play_pcm", data=pcm)
            except Exception as exc:
                log.warning("HTTP play_pcm failed: %s", exc)
    else:
        log.warning("TTS returned empty PCM (install espeak-ng on Pi) for: %s", text[:80])


async def api_cmd(request: web.Request) -> web.Response:
    body = await request.json()
    cmd = str(body.get("cmd", "")).strip().upper()
    allowed = {
        "CHIME", "BEEP", "SIREN", "SCALE", "ECHO_ON", "ECHO_OFF",
        "TFT_ON", "TFT_OFF", "TFT_FACE", "TFT_CAM",
        "RECAL", "CAM_FLIP", "CAM_MIRROR", "CAM_ON", "CAM_OFF", "SNAP", "WS_VID_ON", "WS_VID_OFF", "WIFI_RESET",
        "FACE:IDLE", "FACE:LISTENING", "FACE:THINKING", "FACE:SCANNING",
        "FACE:SPEAKING", "FACE:HAPPY", "FACE:SLEEPY", "FACE:SLEEPING",
        "FACE:RECORDING", "FACE:BLUSH", "FACE:ANGRY", "FACE:BLINK", "FACE:MUSIC", "FACE:RANDOM",
    }
    if cmd == "MODE:AUTO":
        request.app["state"].pop("manual_mode", None)
        mode = await recompute_mode(request.app)
        return web.json_response({"ok": True, "cmd": cmd, "mode": mode})
    if cmd.startswith("MODE:"):
        target = cmd.split(":", 1)[1].strip().upper()
        if target not in MODES:
            return web.json_response({"ok": False, "error": "invalid mode"}, status=400)
        await set_mode(request.app, target, manual=True)
        return web.json_response({"ok": True, "cmd": cmd, "mode": target})
    if cmd not in allowed and not (cmd.startswith("FPS:") or cmd.startswith("Q:")):
        return web.json_response({"ok": False, "error": "invalid cmd"}, status=400)
    ok = await _send_esp_cmd(request.app["source"], cmd)
    if not ok:
        return web.json_response({"ok": False, "cmd": cmd, "error": "ESP32 offline / reconnecting"}, status=503)
    return web.json_response({"ok": True, "cmd": cmd})


async def _record_esp_mic(source, sec: int = 2) -> bytes:
    loop = asyncio.get_running_loop()
    if isinstance(source, WebSocketSource):
        return await source.record_mic_pcm_async(sec)
    if isinstance(source, SerialSource):
        return await loop.run_in_executor(None, source.record_mic_pcm, sec)
    base = source.url.replace(":81/stream", "")
    try:
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=sec + 4)) as session:
            async with session.get(f"{base}/mic?sec={sec}") as resp:
                if resp.status == 200:
                    wav = await resp.read()
                    return wav[44:] if len(wav) > 44 else b""
    except Exception:
        pass
    return b""


async def process_jelly_query(
    app: web.Application,
    text: str,
    *,
    t_vad_end: float | None = None,
    t_stt_done: float | None = None,
) -> dict:
    source = app["source"]
    st = app["state"]
    st["busy"] = True
    st["voice_active"] = True
    await recompute_mode(app)
    try:
        await _send_esp_cmd(source, "FACE:THINKING")
        routed = route_fast_command(text)
        if routed is None and os.environ.get("USE_OLLAMA", "1") != "0" and os.environ.get("AUDIO_OUT", "esp").lower() == "esp" and isinstance(source, WebSocketSource) and source.peer and not source.peer.ws.closed:
            cleaned = re.sub(
                r"^(hey\s+|ok\s+|hi\s+)?\b(jelly|jelli|gelly|jolly)\b[,:\s]*",
                "",
                text.strip(),
                flags=re.IGNORECASE,
            ).strip() or text
            reply = await speak_reply(
                app,
                source.peer,
                cleaned,
                is_direct_tts=False,
                t_vad_end=t_vad_end,
                t_stt_done=t_stt_done,
            )
            if reply:
                CONVO_HISTORY.append({"role": "user", "content": text})
                CONVO_HISTORY.append({"role": "assistant", "content": reply})
                if len(CONVO_HISTORY) > 12:
                    del CONVO_HISTORY[: len(CONVO_HISTORY) - 12]
                model = f"Local LLM ({os.environ.get('SLM_MODEL', 'qwen2.5:0.5b')})"
                st["last_model"] = model
                st["last_event"] = reply
                return {"ok": True, "tool": "reply", "model": model, "reply": reply}

        action, model = routed if routed is not None else await plan_with_tara_slm(text)
        tool = action.get("tool", "reply")

        if tool == "wake":
            await _send_esp_cmd(source, "BEEP")
            await _send_esp_cmd(source, "FACE:LISTENING")
            reply = "Yes Dev? I am awake and listening."
        elif tool in ("capture_photo", "capture_moment"):
            jpeg = (
                await source.request_snapshot_async()
                if isinstance(source, WebSocketSource)
                else source.latest_jpeg
            )
            if jpeg:
                await _send_esp_cmd(source, "BEEP")
                await _send_esp_cmd(source, "FACE:HAPPY")
                from datetime import datetime
                fname = f"photo_{datetime.now().strftime('%Y%m%d_%H%M%S')}.jpg"
                with open(os.path.join(CAPTURES_DIR, fname), "wb") as f:
                    f.write(jpeg)
                reply = f"Photo captured and saved as {fname}, Dev!"
            else:
                reply = "No camera frame available right now, Dev."
        elif tool == "see_camera":
            await _send_esp_cmd(source, "FACE:SCANNING")
            q = str(action.get("question", text))
            jpeg = (
                await source.request_snapshot_async()
                if isinstance(source, WebSocketSource)
                else source.latest_jpeg
            )
            if jpeg:
                reply, model = await run_vision(jpeg, q)
            else:
                reply, model = "I cannot see a camera frame yet, Dev.", "Jelly Vision"
        elif tool == "play_sound":
            preset = str(action.get("preset", "chime")).upper()
            if preset not in ("CHIME", "BEEP", "SIREN", "SCALE"):
                preset = "CHIME"
            await _send_esp_cmd(source, preset)
            reply = f"Played the {preset.lower()} sound for you, Dev."
        elif tool == "set_tft":
            mode = str(action.get("mode", "face")).lower()
            cmd = "TFT_CAM" if mode == "cam" else ("TFT_OFF" if mode == "off" else "TFT_FACE")
            await _send_esp_cmd(source, cmd)
            reply = f"Switched the display to {mode} mode, Dev."
        elif tool == "hw_cmd":
            hw = str(action.get("cmd", "RECAL")).upper()
            await _send_esp_cmd(source, hw)
            reply = f"Done Dev, executed {hw.lower().replace('_', ' ')} on the ESP32."
        elif tool == "set_face":
            st_name = str(action.get("state", "happy")).upper()
            if st_name not in ("IDLE", "HAPPY", "BLUSH", "ANGRY", "BLINK", "SLEEPY", "SLEEPING", "RANDOM"):
                st_name = "HAPPY"
            await _send_esp_cmd(source, f"FACE:{st_name}")
            reply = f"Okay Dev, switching my expression to {st_name.lower()}!"
        elif tool == "system_status":
            pi = _read_pi_stats()
            parts = []
            if pi["temp_c"] is not None:
                parts.append(f"CPU temperature is {pi['temp_c']} degrees Celsius")
            if pi["load_1m"] is not None:
                parts.append(f"load is {pi['load_1m']}")
            if pi["mem_total_mb"]:
                parts.append(f"memory used is {pi['mem_used_mb']} of {pi['mem_total_mb']} megabytes")
            reply = ("System status: " + ", ".join(parts) + ".") if parts else "Everything is running smoothly, Dev!"
        else:
            reply = str(action.get("text", "")).strip() or "I am here, Dev."

        CONVO_HISTORY.append({"role": "user", "content": text})
        CONVO_HISTORY.append({"role": "assistant", "content": reply})
        if len(CONVO_HISTORY) > 12:
            del CONVO_HISTORY[: len(CONVO_HISTORY) - 12]

        st["last_model"] = model
        st["last_event"] = reply
        if tool == "set_face":
            await _send_esp_cmd(source, f"FACE:{st_name}")
        await _speak_on_esp(app, reply)
        if tool == "set_face":
            await _send_esp_cmd(source, f"FACE:{st_name}")
        return {"ok": True, "tool": tool, "model": model, "reply": reply}
    finally:
        st["busy"] = False
        st["voice_active"] = False
        await recompute_mode(app)


async def api_ask(request: web.Request) -> web.Response:
    body = await request.json()
    text = str(body.get("text", "")).strip()
    if not text:
        return web.json_response({"ok": False, "error": "empty text"}, status=400)
    res = await process_jelly_query(request.app, text)
    return web.json_response(res)


async def api_photo(request: web.Request) -> web.Response:
    source = request.app["source"]
    jpeg = None
    if isinstance(source, MJPEGSource):
        base = source.url.replace(":81/stream", "")
        try:
            async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=4)) as session:
                async with session.get(base + "/capture") as resp:
                    if resp.status == 200:
                        jpeg = await resp.read()
        except Exception:
            pass
    if not jpeg and isinstance(source, WebSocketSource):
        jpeg = await source.request_snapshot_async()
    if not jpeg:
        jpeg = source.latest_jpeg
    if not jpeg:
        return web.json_response({"ok": False, "error": "No camera frame available"}, status=503)

    await _send_esp_cmd(source, "BEEP")
    await _send_esp_cmd(source, "FACE:HAPPY")
    from datetime import datetime
    fname = f"photo_{datetime.now().strftime('%Y%m%d_%H%M%S')}.jpg"
    fpath = os.path.join(CAPTURES_DIR, fname)
    with open(fpath, "wb") as f:
        f.write(jpeg)
    request.app["state"]["last_event"] = f"Captured photo: {fname}"
    return web.json_response({"ok": True, "filename": fname, "url": f"/captures/{fname}", "bytes": len(jpeg)})


async def api_captures(request: web.Request) -> web.Response:
    files = []
    if os.path.isdir(CAPTURES_DIR):
        for name in sorted(os.listdir(CAPTURES_DIR), reverse=True):
            if name.endswith((".jpg", ".mp4")):
                p = os.path.join(CAPTURES_DIR, name)
                files.append({"name": name, "url": f"/captures/{name}", "size": os.path.getsize(p)})
    return web.json_response({"files": files[:30]})


async def api_delete_capture(request: web.Request) -> web.Response:
    name = os.path.basename(request.match_info.get("name", ""))
    if not name or not name.endswith((".jpg", ".mp4")):
        return web.json_response({"ok": False, "error": "Invalid filename"}, status=400)
    fpath = os.path.join(CAPTURES_DIR, name)
    if not os.path.isfile(fpath):
        return web.json_response({"ok": False, "error": "Not found"}, status=404)
    os.remove(fpath)
    request.app["state"]["last_event"] = f"Deleted capture: {name}"
    return web.json_response({"ok": True, "deleted": name})


async def api_speak(request: web.Request) -> web.Response:
    body = await request.json()
    text = str(body.get("text", "")).strip()
    if not text:
        return web.json_response({"ok": False, "error": "empty text"}, status=400)
    await _speak_on_esp(request.app, text)
    request.app["state"]["last_event"] = f"Spoke on ESP32: {text}"
    return web.json_response({"ok": True, "text": text})


async def api_wake(request: web.Request) -> web.Response:
    body = await request.json()
    st = request.app["state"]
    source = request.app["source"]
    if "enabled" in body:
        st["wake_enabled"] = bool(body["enabled"])
    else:
        st["wake_enabled"] = not st.get("wake_enabled", False)
    if isinstance(source, WebSocketSource):
        source.wake_enabled = st["wake_enabled"]
        await _send_esp_cmd(source, "MIC_STREAM_ON" if st["wake_enabled"] else "MIC_STREAM_OFF")
    return web.json_response({"ok": True, "wake_enabled": st["wake_enabled"]})


async def api_listen(request: web.Request) -> web.Response:
    """Record 4s from ESP32 INMP441 mic, transcribe locally, and respond via Jelly AI."""
    source = request.app["source"]
    st = request.app["state"]
    if st.get("busy"):
        return web.json_response({"ok": False, "error": "Jelly is busy"}, status=409)
    st["busy"] = True
    try:
        await _send_esp_cmd(source, "BEEP")
        await _send_esp_cmd(source, "FACE:LISTENING")
        pcm = await _record_esp_mic(source, sec=4)
        if not pcm:
            await _send_esp_cmd(source, "FACE:IDLE")
            return web.json_response({"ok": False, "error": "No audio from ESP32 mic"}, status=503)
        loop = asyncio.get_running_loop()
        txt = await loop.run_in_executor(None, transcribe_pcm_16k, pcm, 60.0)
        if not txt:
            await _speak_on_esp(request.app, "I didn't catch that, Dev.")
            await _send_esp_cmd(source, "FACE:IDLE")
            return web.json_response({"ok": False, "error": "Could not hear speech clearly"}, status=200)
    finally:
        st["busy"] = False
        st["voice_active"] = False
        await recompute_mode(app)
    res = await process_jelly_query(request.app, txt)
    res["heard"] = txt
    return web.json_response(res)


async def esp_wake_loop(app: web.Application) -> None:
    """Continuously listen to the ESP32 INMP441 mic for the wake word 'Jelly'."""
    source = app["source"]
    st = app["state"]
    loop = asyncio.get_running_loop()
    wake_re = re.compile(r"\b(jelly|jelli|gelly|jolly)\b", re.IGNORECASE)
    if isinstance(source, WebSocketSource):
        source.wake_enabled = bool(st.get("wake_enabled"))
    while True:
        try:
            if not st.get("wake_enabled") or st.get("busy"):
                await asyncio.sleep(0.3)
                continue
            if isinstance(source, WebSocketSource):
                try:
                    pcm = await asyncio.wait_for(source.utt_queue.get(), timeout=0.5)
                except asyncio.TimeoutError:
                    continue
                t_vad_end = time.monotonic()
                transcript = await transcribe_pcm_16k_async(pcm)
                t_stt_done = time.monotonic()
            else:
                pcm = await _record_esp_mic(source, sec=2)
                if not pcm or not st.get("wake_enabled"):
                    await asyncio.sleep(0.2)
                    continue
                t_vad_end = time.monotonic()
                transcript = await loop.run_in_executor(None, transcribe_pcm_16k, pcm)
                t_stt_done = time.monotonic()
            if not transcript:
                continue
            log.info("ESP32 Mic heard: %s", transcript)
            if wake_re.search(transcript):
                st["last_event"] = f"Heard: {transcript}"
                res = await process_jelly_query(app, transcript, t_vad_end=t_vad_end, t_stt_done=t_stt_done)
                if res.get("tool") == "wake":
                    await _send_esp_cmd(source, "FACE:LISTENING")
                    if isinstance(source, WebSocketSource):
                        try:
                            cmd_pcm = await asyncio.wait_for(source.utt_queue.get(), timeout=5.0)
                        except asyncio.TimeoutError:
                            cmd_pcm = b""
                        t2_vad = time.monotonic()
                        cmd_txt = await transcribe_pcm_16k_async(cmd_pcm, 60.0) if cmd_pcm else ""
                        t2_stt = time.monotonic()
                    else:
                        cmd_pcm = await _record_esp_mic(source, sec=4)
                        t2_vad = time.monotonic()
                        cmd_txt = await loop.run_in_executor(None, transcribe_pcm_16k, cmd_pcm, 60.0)
                        t2_stt = time.monotonic()
                    if cmd_txt:
                        await process_jelly_query(app, cmd_txt, t_vad_end=t2_vad, t_stt_done=t2_stt)
                    else:
                        await _send_esp_cmd(source, "FACE:IDLE")
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            log.warning("Wake loop error: %s", exc)
            await asyncio.sleep(1.0)


async def presence_loop(app: web.Application) -> None:
    """Detect when Dev appears in front of the camera and greet as Tara."""
    source = app["source"]
    st = app["state"]
    loop = asyncio.get_running_loop()
    was_present = False
    last_greet = 0.0
    while True:
        try:
            await asyncio.sleep(1.5)
            if st.get("busy") or not source.latest_jpeg:
                continue
            present = await loop.run_in_executor(None, detect_person_in_frame, source.latest_jpeg)
            now = time.monotonic()
            if present and not was_present and (now - last_greet) > 60.0:
                last_greet = now
                st["busy"] = True
                try:
                    greeting = "Hi Dev, how can I help you? I am Jelly."
                    st["last_model"] = "Jelly Presence (OpenCV)"
                    st["last_event"] = greeting
                    await _send_esp_cmd(source, "FACE:HAPPY")
                    await _speak_on_esp(app, greeting)
                    await _send_esp_cmd(source, "FACE:IDLE")
                finally:
                    st["busy"] = False
            was_present = present
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            log.debug("Presence loop error: %s", exc)


async def _osa(script: str, timeout: float = 1.0) -> str:
    """Run osascript via async subprocess with timeout (never blocks event loop)."""
    try:
        p = await asyncio.create_subprocess_exec(
            "osascript", "-e", script,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.DEVNULL,
        )
    except Exception:
        return ""
    try:
        out, _ = await asyncio.wait_for(p.communicate(), timeout)
        return out.decode("utf-8", errors="ignore").strip()
    except asyncio.TimeoutError:
        try:
            p.kill()
        except Exception:
            pass
        return ""


def _parse_spotify_web_title(raw_title: str) -> dict:
    clean = re.sub(r"\s*[-–|]\s*Spotify.*$", "", raw_title).strip()
    if " • " in clean:
        title, artist = clean.split(" • ", 1)
    elif " - " in clean:
        title, artist = clean.split(" - ", 1)
    else:
        title, artist = clean or "Spotify Web", "Spotify"
    return {"playing": True, "source": "Spotify Web", "title": title.strip(), "artist": artist.strip(), "art_url": ""}


class SilenceTracker:
    """Tracks prolonged audio silence to detect paused browser media."""

    def __init__(self, threshold_rms: float = 15.0, hold_sec: float = 4.0) -> None:
        self.threshold_rms = threshold_rms
        self.hold_sec = hold_sec
        self._silent_since: float | None = None
        self.is_silent = False

    def feed(self, pcm: bytes) -> bool:
        import numpy as np
        arr = np.frombuffer(pcm, dtype=np.int16).astype(np.float32)
        rms = float(np.sqrt(np.mean(arr * arr))) if len(arr) else 0.0
        now = time.monotonic()
        if rms < self.threshold_rms:
            if self._silent_since is None:
                self._silent_since = now
            elif now - self._silent_since >= self.hold_sec:
                self.is_silent = True
        else:
            self._silent_since = None
            self.is_silent = False
        return self.is_silent


def _parse_yt_title(raw_title: str, url: str) -> dict:
    raw_title = re.sub(r"\s*-\s*(YouTube Music|YouTube)$", "", raw_title).strip()
    raw_title = re.sub(r"^\(\d+\)\s*", "", raw_title).strip()
    m_vid = re.search(r"[?&]v=([A-Za-z0-9_-]{11})", url)
    art = f"https://i.ytimg.com/vi/{m_vid.group(1)}/hqdefault.jpg" if m_vid else ""
    if " - " in raw_title:
        artist, title = raw_title.split(" - ", 1)
    else:
        title, artist = raw_title, "YouTube"
    return {"playing": True, "source": "YouTube", "title": title.strip(), "artist": artist.strip(), "art_url": art}


async def _query_now_playing_async() -> dict:
    """Detect active track from Spotify/Apple Music/Browser (macOS) or playerctl (Linux) without blocking."""
    import shutil

    empty = {"playing": False, "title": "", "artist": "", "art_url": "", "source": ""}
    if sys.platform == "darwin":
        script = '''
if application "Spotify" is running then
  tell application "Spotify"
    if player state is playing then
      return "Spotify||" & name of current track & "||" & artist of current track & "||" & artwork url of current track
    end if
  end tell
end if
if application "Music" is running then
  tell application "Music"
    if player state is playing then
      return "Music||" & name of current track & "||" & artist of current track & "||"
    end if
  end tell
end if
if application "Google Chrome" is running then
  tell application "Google Chrome"
    repeat with w in windows
      repeat with t in tabs of w
        set u to URL of t
        if u contains "youtube.com/watch" or u contains "music.youtube.com/watch" then
          return "YouTube||" & title of t & "||" & u & "||"
        else if u contains "open.spotify.com" then
          return "SpotifyWeb||" & title of t & "||" & u & "||"
        end if
      end repeat
    end repeat
  end tell
end if
if application "Safari" is running then
  tell application "Safari"
    repeat with w in windows
      repeat with t in tabs of w
        set u to URL of t
        if u contains "youtube.com/watch" or u contains "music.youtube.com/watch" then
          return "YouTube||" & name of t & "||" & u & "||"
        else if u contains "open.spotify.com" then
          return "SpotifyWeb||" & name of t & "||" & u & "||"
        end if
      end repeat
    end repeat
  end tell
end if
return ""
'''
        out = await _osa(script, timeout=1.0)
        if out and "||" in out:
            parts = out.split("||", 3)
            src = parts[0]
            if src == "YouTube":
                return _parse_yt_title(parts[1], parts[2] if len(parts) > 2 else "")
            if src == "SpotifyWeb":
                return _parse_spotify_web_title(parts[1])
            return {
                "playing": True,
                "source": src,
                "title": parts[1] if len(parts) > 1 else "",
                "artist": parts[2] if len(parts) > 2 else "",
                "art_url": parts[3] if len(parts) > 3 else "",
            }
        return empty

    if shutil.which("playerctl"):
        try:
            p = await asyncio.create_subprocess_exec(
                "playerctl", "status",
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.DEVNULL,
            )
            out, _ = await asyncio.wait_for(p.communicate(), 1.0)
            if p.returncode == 0 and out.decode().strip().lower() == "playing":
                p2 = await asyncio.create_subprocess_exec(
                    "playerctl", "metadata", "--format",
                    "{{playerName}}||{{title}}||{{artist}}||{{mpris:artUrl}}",
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.DEVNULL,
                )
                meta, _ = await asyncio.wait_for(p2.communicate(), 1.0)
                parts = meta.decode("utf-8", errors="ignore").strip().split("||", 3)
                return {
                    "playing": True,
                    "source": parts[0] if parts else "Player",
                    "title": parts[1] if len(parts) > 1 else "",
                    "artist": parts[2] if len(parts) > 2 else "",
                    "art_url": parts[3] if len(parts) > 3 else "",
                }
        except Exception:
            pass
    return empty


async def _control_player_async(action: str) -> None:
    import shutil

    if sys.platform == "darwin":
        cmd_map = {"playpause": "playpause", "next": "next track", "prev": "previous track"}
        as_cmd = cmd_map.get(action)
        if as_cmd:
            await _osa(f'if application "Spotify" is running then tell application "Spotify" to {as_cmd}', timeout=1.0)
    elif shutil.which("playerctl"):
        cmd_map = {"playpause": "play-pause", "next": "next", "prev": "previous"}
        pc_cmd = cmd_map.get(action)
        if pc_cmd:
            try:
                p = await asyncio.create_subprocess_exec(
                    "playerctl", pc_cmd,
                    stdout=asyncio.subprocess.DEVNULL,
                    stderr=asyncio.subprocess.DEVNULL,
                )
                await asyncio.wait_for(p.wait(), 1.0)
            except Exception:
                pass


async def api_music(request: web.Request) -> web.Response:
    body = await request.json()
    st = request.app["state"]
    source = request.app["source"]
    action = str(body.get("action", "")).lower()
    if action in ("playpause", "next", "prev"):
        await _control_player_async(action)
        return web.json_response({"ok": True, "action": action})

    playing = bool(body.get("playing", False))
    st["music_manual"] = playing
    if playing:
        st["music"] = {
            "playing": True,
            "title": str(body.get("title", "Retro Vinyl Session")),
            "artist": str(body.get("artist", "Jelly DJ")),
            "art_url": str(body.get("art_url", "")),
            "source": str(body.get("source", "Manual")),
        }
        await _send_esp_cmd(source, f"TRACK:{st['music']['title']}|{st['music']['artist']}")
        await _send_esp_cmd(source, "FACE:MUSIC")
        await recompute_mode(request.app)
    else:
        st["music"] = {"playing": False, "title": "", "artist": "", "art_url": "", "source": ""}
        await _send_esp_cmd(source, "FACE:IDLE")
        await recompute_mode(request.app)
    return web.json_response({"ok": True, "music": st["music"]})


def _resolve_esp_ip(source) -> str:
    import subprocess
    if os.environ.get("ESP_IP"):
        return os.environ["ESP_IP"]
    es = getattr(source, "esp_state", None)
    if isinstance(es, dict) and es.get("ip") and es["ip"] != "0.0.0.0":
        return es["ip"]
    try:
        out = subprocess.check_output(["arp", "-a"], text=True, timeout=1.5)
        m = re.search(r"\((\d+\.\d+\.\d+\.\d+)\)\s+at\s+dc:0?a:69:c6:68:cc", out, re.IGNORECASE)
        if m:
            return m.group(1)
    except Exception:
        pass
    return "10.42.0.74"


async def _music_udp_streamer(esp_ip: str, peer=None, link: str = "LAN", app: web.Application | None = None) -> None:
    import shutil
    import socket
    cmd = None
    if sys.platform == "darwin" and shutil.which("ffmpeg"):
        cmd = [
            "ffmpeg", "-nostdin", "-loglevel", "quiet",
            "-f", "avfoundation", "-i", ":BlackHole 2ch",
            "-ac", "1", "-ar", "16000", "-f", "s16le", "pipe:1",
        ]
    if sys.platform.startswith("linux"):
        if shutil.which("parec"):
            cmd = ["parec", "--raw", "--format=s16le", "--rate=16000", "--channels=1", "--latency-msec=20", "-d", "@DEFAULT_MONITOR@"]
        elif shutil.which("ffmpeg"):
            cmd = [
                "ffmpeg", "-nostdin", "-loglevel", "quiet",
                "-f", "pulse", "-i", "default.monitor",
                "-ac", "1", "-ar", "16000", "-f", "s16le", "pipe:1",
            ]
    if not cmd:
        return
    use_wss = (link == "FUNNEL" or not esp_ip or os.environ.get("MUSIC_TRANSPORT", "") == "wss") and peer is not None and not peer.ws.closed
    sock = None if use_wss else socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    loop = asyncio.get_running_loop()
    seq = 0
    backoff = 0.5
    silence = SilenceTracker()
    try:
        while True:
            proc = await asyncio.create_subprocess_exec(*cmd, stdout=asyncio.subprocess.PIPE)
            log.info("Streaming paced 20ms music (%s) via %s", cmd[0], "WSS" if use_wss else f"UDP {esp_ip}:8888")
            nxt = loop.time()
            try:
                while proc.stdout:
                    pcm = await asyncio.wait_for(proc.stdout.readexactly(640), timeout=2.0)
                    was_silent = silence.is_silent
                    now_silent = silence.feed(pcm)
                    if app is not None and now_silent != was_silent:
                        app["state"]["music_audio_silent"] = now_silent
                    if use_wss and peer is not None and not peer.ws.closed:
                        peer.send_music(pcm, seq)
                    elif sock is not None:
                        sock.sendto(struct.pack("<H", seq & 0xFFFF) + pcm, (esp_ip, 8888))
                    seq = (seq + 1) & 0xFFFF
                    backoff = 0.5
                    nxt += 0.020
                    d = nxt - loop.time()
                    if d > 0:
                        await asyncio.sleep(d)
                    elif d < -0.2:
                        nxt = loop.time()
            except (asyncio.IncompleteReadError, asyncio.TimeoutError) as exc:
                log.warning("Music capture restarted (%s); retrying in %.1fs", type(exc).__name__, backoff)
            finally:
                if proc.returncode is None:
                    proc.terminate()
                    try:
                        await asyncio.wait_for(proc.wait(), timeout=1.5)
                    except asyncio.TimeoutError:
                        proc.kill()
            await asyncio.sleep(backoff)
            backoff = min(5.0, backoff * 2.0)
    except asyncio.CancelledError:
        pass
    finally:
        if sock is not None:
            sock.close()
        log.info("Stopped system music -> ESP32 audio stream")


async def _apply_music_info(app: web.Application, info: dict, state_ctx: dict) -> None:
    source = app["source"]
    st = app["state"]
    st["music"] = info
    track_key = f"{info.get('title','')}|{info.get('artist','')}"
    if info["playing"] and (not state_ctx["was_playing"] or track_key != state_ctx["last_track"]):
        state_ctx["last_track"] = track_key
        await _send_esp_cmd(source, f"TRACK:{track_key}")
        await _send_esp_cmd(source, "FACE:MUSIC")
        st["last_event"] = f"Now Playing: {info['title']} - {info['artist']}"
        await recompute_mode(app)
    elif not info["playing"] and state_ctx["was_playing"]:
        state_ctx["last_track"] = ""
        await _send_esp_cmd(source, "FACE:IDLE")
        await recompute_mode(app)
    state_ctx["was_playing"] = info["playing"]


async def music_watch_loop(app: web.Application) -> None:
    """Detect Spotify/MPRIS playback without blocking the event loop."""
    import shutil

    st = app["state"]
    state_ctx = {"was_playing": False, "last_track": ""}
    try:
        while True:
            try:
                if not sys.platform.startswith("darwin") and shutil.which("playerctl"):
                    proc = await asyncio.create_subprocess_exec(
                        "playerctl", "--follow", "metadata", "--format",
                        "{{status}}|{{artist}}|{{title}}|{{playerName}}|{{mpris:artUrl}}",
                        stdout=asyncio.subprocess.PIPE,
                        stderr=asyncio.subprocess.DEVNULL,
                    )
                    try:
                        assert proc.stdout is not None
                        while True:
                            line = await proc.stdout.readline()
                            if not line:
                                break
                            if st.get("music_manual"):
                                state_ctx["was_playing"] = True
                                continue
                            parts = line.decode("utf-8", errors="ignore").strip().split("|", 4)
                            if len(parts) >= 3:
                                playing = parts[0].strip().lower() == "playing"
                                info = {
                                    "playing": playing,
                                    "artist": parts[1].strip(),
                                    "title": parts[2].strip(),
                                    "source": parts[3].strip() if len(parts) > 3 else "Player",
                                    "art_url": parts[4].strip() if len(parts) > 4 else "",
                                }
                                await _apply_music_info(app, info, state_ctx)
                    finally:
                        if proc.returncode is None:
                            proc.kill()
                            await proc.wait()
                    await asyncio.sleep(2.0)
                else:
                    await asyncio.sleep(2.0)
                    if st.get("music_manual"):
                        state_ctx["was_playing"] = True
                        continue
                    info = await _query_now_playing_async()
                    await _apply_music_info(app, info, state_ctx)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                log.debug("Music watch error: %s", exc)
                await asyncio.sleep(2.0)
    finally:
        if app.get("audio_stream_task"):
            app["audio_stream_task"].cancel()


async def loop_lag_monitor(app: web.Application) -> None:
    """Measure event-loop lag every 500 ms and expose in /api/stats."""
    st = app["state"]
    while True:
        t = time.monotonic()
        await asyncio.sleep(0.5)
        st["loop_lag_ms"] = round(max(0.0, (time.monotonic() - t - 0.5) * 1000.0), 2)


async def offer(request: web.Request) -> web.Response:
    default_webrtc = "0" if sys.platform.startswith("linux") else "1"
    if os.environ.get("ENABLE_WEBRTC", default_webrtc) != "1":
        return web.json_response({"ok": False, "error": "WebRTC disabled; use /stream.mjpg"}, status=503)
    from aiortc import RTCPeerConnection, RTCSessionDescription

    params = await request.json()
    sdp = RTCSessionDescription(sdp=params["sdp"], type=params["type"])

    pc = RTCPeerConnection()
    pcs: set = request.app["pcs"]
    pcs.add(pc)

    @pc.on("connectionstatechange")
    async def on_connectionstatechange() -> None:
        log.info("WebRTC connection state: %s", pc.connectionState)
        if pc.connectionState in ("failed", "closed", "disconnected"):
            await pc.close()
            pcs.discard(pc)

    pc.addTrack(_make_camera_track(request.app["source"]))
    await pc.setRemoteDescription(sdp)
    answer = await pc.createAnswer()
    await pc.setLocalDescription(answer)

    return web.json_response(
        {"sdp": pc.localDescription.sdp, "type": pc.localDescription.type}
    )


async def on_startup(app: web.Application) -> None:
    app["source"].start()
    app["lag_task"] = asyncio.create_task(loop_lag_monitor(app))
    app["wake_task"] = asyncio.create_task(esp_wake_loop(app))
    app["music_task"] = asyncio.create_task(music_watch_loop(app))
    if os.environ.get("ENABLE_PRESENCE_GREET") == "1":
        app["presence_task"] = asyncio.create_task(presence_loop(app))


async def on_shutdown(app: web.Application) -> None:
    for key in ("lag_task", "presence_task", "wake_task", "music_task"):
        if app.get(key):
            app[key].cancel()
            try:
                await app[key]
            except asyncio.CancelledError:
                pass
    await app["source"].stop()
    await asyncio.gather(*(pc.close() for pc in list(app["pcs"])))
    app["pcs"].clear()


def create_app(*, ws_mode: bool = True, serial_port: str = "", url: str = "") -> web.Application:
    app = web.Application()
    app["pcs"] = set()
    app["state"] = {
        "busy": False,
        "last_event": "",
        "last_model": "Jelly: Idle",
        "wake_enabled": os.environ.get("WAKE_WORD", "0") == "1",
    }
    ws_source = WebSocketSource()
    if serial_port:
        app["source"] = SerialSource(serial_port)
    elif ws_mode:
        app["source"] = ws_source
    else:
        app["source"] = MJPEGSource(url or os.environ.get("ESP32_STREAM_URL", "http://10.42.0.74:81/stream"))
    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)

    app.router.add_get("/", index)
    app.router.add_get("/health", health)
    app.router.add_get("/stream.mjpg", mjpeg_stream)
    app.router.add_get("/ws/esp", ws_source.handle_ws)
    app.router.add_get("/api/stats", api_stats)
    app.router.add_post("/api/cmd", api_cmd)
    app.router.add_post("/api/ask", api_ask)
    app.router.add_post("/api/photo", api_photo)
    app.router.add_get("/api/captures", api_captures)
    app.router.add_delete("/api/captures/{name}", api_delete_capture)
    app.router.add_static("/captures", CAPTURES_DIR, show_index=False)
    app.router.add_post("/api/speak", api_speak)
    app.router.add_post("/api/wake", api_wake)
    app.router.add_post("/api/listen", api_listen)
    app.router.add_post("/api/music", api_music)
    app.router.add_post("/offer", offer)
    return app


def main() -> None:
    parser = argparse.ArgumentParser(description="ESP32-CAM WebRTC Bridge")
    parser.add_argument(
        "--url",
        default=os.environ.get("ESP32_STREAM_URL", "http://10.42.0.74:81/stream"),
        help="ESP32 MJPEG stream URL",
    )
    parser.add_argument(
        "--serial",
        default=os.environ.get("ESP32_SERIAL_PORT", ""),
        help="ESP32 USB serial port (e.g. /dev/cu.usbmodem101) for low-latency streaming",
    )
    parser.add_argument(
        "--ws",
        action="store_true",
        default=os.environ.get("ESP32_WS_MODE", "0") == "1",
        help="Accept ESP32-S3 connection over Tailscale Funnel WSS (/ws/esp)",
    )
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()

    app = create_app(ws_mode=args.ws, serial_port=args.serial, url=args.url)
    log.info("Starting WebRTC server at http://%s:%d (source=%s)", args.host, args.port, args.url)
    web.run_app(app, host=args.host, port=args.port)


if __name__ == "__main__":
    main()
