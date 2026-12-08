import argparse
import asyncio
import io
import json
import logging
import os
import select
import struct
import termios
import threading
import time
from fractions import Fraction

import aiohttp
from aiohttp import web
from aiortc import RTCPeerConnection, RTCSessionDescription, VideoStreamTrack
from av import VideoFrame
from PIL import Image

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


class SerialSource:
    """Reads length-prefixed JPEG frames over USB Serial from the ESP32-S3."""

    MAGIC = b"\xaa\x55\xaa\x55"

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

    def _run_thread(self) -> None:
        while not self._stop_event.is_set():
            fd = None
            try:
                log.info("Opening ESP32 USB serial stream: %s", self.port)
                fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                self._fd = fd
                attrs = termios.tcgetattr(fd)
                attrs[4] = termios.B115200
                attrs[5] = termios.B115200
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
                os.write(fd, b"STREAM\n")

                buf = bytearray()
                while not self._stop_event.is_set():
                    r, _, _ = select.select([fd], [], [], 0.2)
                    if not r:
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
                        idx = buf.find(self.MAGIC)
                        if idx == -1:
                            if len(buf) > 4:
                                del buf[:-4]
                            break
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


def _decode_jpeg(jpeg: bytes) -> VideoFrame:
    img = Image.open(io.BytesIO(jpeg))
    if img.mode != "RGB":
        img = img.convert("RGB")
    return VideoFrame.from_image(img)


class ESP32CameraTrack(VideoStreamTrack):
    """WebRTC video track backed by the shared MJPEGSource."""

    kind = "video"

    def __init__(self, source: MJPEGSource) -> None:
        super().__init__()
        self.source = source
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
    data = _read_pi_stats()
    data["frame_seq"] = source.frame_seq
    data["stream_url"] = source.url
    data["has_frame"] = source.latest_jpeg is not None
    return web.json_response(data)


async def api_cmd(request: web.Request) -> web.Response:
    body = await request.json()
    cmd = str(body.get("cmd", "")).strip().upper()
    allowed = {"CHIME", "BEEP", "SIREN", "SCALE", "ECHO_ON", "ECHO_OFF", "TFT_ON", "TFT_OFF"}
    if cmd not in allowed:
        return web.json_response({"ok": False, "error": "invalid cmd"}, status=400)
    source = request.app["source"]
    if isinstance(source, SerialSource):
        ok = source.send_command(cmd)
        return web.json_response({"ok": ok, "cmd": cmd})
    # Fallback to ESP32 HTTP API when running over Wi-Fi URL
    base = source.url.replace(":81/stream", "")
    if cmd in ("ECHO_ON", "ECHO_OFF"):
        path = "/echo?on=" + ("1" if cmd == "ECHO_ON" else "0")
    elif cmd in ("TFT_ON", "TFT_OFF"):
        path = "/tft?on=" + ("1" if cmd == "TFT_ON" else "0")
    else:
        path = f"/sound?type={cmd.lower()}"
    try:
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=3)) as session:
            async with session.get(base + path) as resp:
                return web.json_response({"ok": resp.status == 200, "cmd": cmd})
    except Exception as exc:
        return web.json_response({"ok": False, "error": str(exc)}, status=502)


async def offer(request: web.Request) -> web.Response:
    params = await request.json()
    sdp = RTCSessionDescription(sdp=params["sdp"], type=params["type"])

    pc = RTCPeerConnection()
    pcs: set[RTCPeerConnection] = request.app["pcs"]
    pcs.add(pc)

    @pc.on("connectionstatechange")
    async def on_connectionstatechange() -> None:
        log.info("WebRTC connection state: %s", pc.connectionState)
        if pc.connectionState in ("failed", "closed", "disconnected"):
            await pc.close()
            pcs.discard(pc)

    pc.addTrack(ESP32CameraTrack(request.app["source"]))
    await pc.setRemoteDescription(sdp)
    answer = await pc.createAnswer()
    await pc.setLocalDescription(answer)

    return web.json_response(
        {"sdp": pc.localDescription.sdp, "type": pc.localDescription.type}
    )


async def on_startup(app: web.Application) -> None:
    app["source"].start()


async def on_shutdown(app: web.Application) -> None:
    await app["source"].stop()
    await asyncio.gather(*(pc.close() for pc in list(app["pcs"])))
    app["pcs"].clear()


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
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()

    app = web.Application()
    app["pcs"] = set()
    app["source"] = SerialSource(args.serial) if args.serial else MJPEGSource(args.url)
    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)

    app.router.add_get("/", index)
    app.router.add_get("/health", health)
    app.router.add_get("/api/stats", api_stats)
    app.router.add_post("/api/cmd", api_cmd)
    app.router.add_post("/offer", offer)

    log.info("Starting WebRTC server at http://%s:%d (source=%s)", args.host, args.port, args.url)
    web.run_app(app, host=args.host, port=args.port)


if __name__ == "__main__":
    main()
