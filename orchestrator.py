import asyncio
import base64
import io
import json
import logging
import os
import re
import shutil
import subprocess
import tempfile
import time
from datetime import datetime

import aiohttp
import av
import cv2
import numpy as np
from PIL import Image

log = logging.getLogger("jelly-agent")

CAPTURES_DIR = os.path.join(os.path.dirname(__file__), "captures")
os.makedirs(CAPTURES_DIR, exist_ok=True)

CONVO_HISTORY: list[dict[str, str]] = []

JELLY_SYSTEM = (
    "You are Jelly, a lively, helpful AI assistant running on Dev's Raspberry Pi and ESP32-S3 robot. "
    "You are talking directly to Dev. Be natural, warm, and concise (1-2 short spoken sentences). "
    "Never use generic robotic boilerplate like 'ask me or chat with me'. "
    "You have tools. If the user asks you to do something that needs a tool, respond ONLY with a JSON object:\n"
    '- Capture 30s video: {"tool":"capture_moment","seconds":30}\n'
    '- Look at camera / see what is in hand: {"tool":"see_camera","question":"<question>"}\n'
    '- Play sound (chime|beep|siren|scale): {"tool":"play_sound","preset":"chime"}\n'
    '- Change TFT screen (face|cam|off): {"tool":"set_tft","mode":"face"}\n'
    '- Change face emotion (happy|blush|angry|sleepy|sleeping|idle|random): {"tool":"set_face","state":"blush"}\n'
    '- Check Raspberry Pi status (CPU temp, load, RAM): {"tool":"system_status"}\n'
    '- Normal conversation: {"tool":"reply","text":"<your spoken reply>"}\n'
    "Always output valid JSON."
)

_FACE_CASCADE = cv2.CascadeClassifier(
    cv2.data.haarcascades + "haarcascade_frontalface_default.xml"
)


def detect_person_in_frame(jpeg_bytes: bytes) -> bool:
    """Fast face/presence check (~10-15ms) using OpenCV Haar cascade."""
    if not jpeg_bytes:
        return False
    arr = np.frombuffer(jpeg_bytes, dtype=np.uint8)
    img = cv2.imdecode(arr, cv2.IMREAD_GRAYSCALE)
    if img is None:
        return False
    small = cv2.resize(img, (320, 240))
    faces = _FACE_CASCADE.detectMultiScale(
        small, scaleFactor=1.15, minNeighbors=5, minSize=(45, 45)
    )
    return len(faces) > 0


async def _ollama_tags(base_url: str = "http://127.0.0.1:11434") -> list[str]:
    try:
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=1.5)) as s:
            async with s.get(f"{base_url}/api/tags") as r:
                if r.status == 200:
                    data = await r.json()
                    return [m["name"] for m in data.get("models", [])]
    except Exception:
        pass
    return []


async def _call_openai_compat_llm(cleaned: str) -> tuple[dict, str] | None:
    api_key = os.environ.get("LLM_API_KEY", "").strip()
    if not api_key:
        return None
    base_url = os.environ.get("LLM_BASE_URL", "https://api.openai.com/v1").rstrip("/")
    model = os.environ.get("LLM_MODEL", "gpt-4o-mini")
    messages = [{"role": "system", "content": JELLY_SYSTEM}]
    messages.extend(CONVO_HISTORY[-6:])
    messages.append({"role": "user", "content": cleaned})
    try:
        headers = {"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"}
        payload = {"model": model, "messages": messages, "temperature": 0.4, "max_tokens": 180}
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=20)) as s:
            async with s.post(f"{base_url}/chat/completions", headers=headers, json=payload) as r:
                if r.status == 200:
                    data = await r.json()
                    raw = data["choices"][0]["message"]["content"].strip()
                    parsed = _extract_json(raw)
                    if parsed and "tool" in parsed:
                        return parsed, f"Jelly LLM ({model})"
                    if raw:
                        return {"tool": "reply", "text": raw}, f"Jelly LLM ({model})"
    except Exception as exc:
        log.warning("Cloud LLM error: %s", exc)
    return None


async def plan_with_tara_slm(user_text: str) -> tuple[dict, str]:
    """Route instant hardware commands and use LLM (Cloud or local Ollama) for natural conversation & planning."""
    # Strip optional wake word 'jelly' / 'hey jelly'
    cleaned = re.sub(r"^(hey\s+|ok\s+|hi\s+)?\b(jelly|jelli|gelly|jolly)\b[,:\s]*", "", user_text.strip(), flags=re.IGNORECASE).strip()
    if not cleaned:
        return {"tool": "wake"}, "Jelly Wake"

    low = cleaned.lower()
    words = set(re.findall(r"[a-z0-9]+", low))

    # Instant fast-path for short direct hardware commands (<5 words)
    if len(words) <= 5:
        if "capture" in low or "record" in low:
            return {"tool": "capture_moment", "seconds": 30}, "Jelly Action (Capture)"
        if any(s in words for s in ("blush", "angry", "happy", "sleepy", "sleeping", "random", "idle")):
            for s in ("blush", "angry", "happy", "sleepy", "sleeping", "random", "idle"):
                if s in words:
                    return {"tool": "set_face", "state": s}, "Jelly Action (Face)"
        if "sleep" in words:
            return {"tool": "set_face", "state": "sleeping"}, "Jelly Action (Face)"
        if "tft off" in low or "screen off" in low or "display off" in low:
            return {"tool": "set_tft", "mode": "off"}, "Jelly Action (TFT)"
        if "tft cam" in low or "camera on screen" in low or "show camera" in low:
            return {"tool": "set_tft", "mode": "cam"}, "Jelly Action (TFT)"
        if "tft face" in low or "show face" in low:
            return {"tool": "set_tft", "mode": "face"}, "Jelly Action (TFT)"
        for snd in ("chime", "beep", "siren", "scale"):
            if snd in words:
                return {"tool": "play_sound", "preset": snd}, "Jelly Action (Sound)"
        if any(w in words for w in ("status", "temp", "temperature", "ram", "cpu", "health")):
            return {"tool": "system_status"}, "Jelly Action (Pi Status)"
        if words & {"hand", "hold", "holding", "see", "look", "camera", "object", "front", "this"}:
            return {"tool": "see_camera", "question": cleaned}, "Jelly Action (Vision)"

    # 1. Try Cloud OpenAI-compatible LLM if LLM_API_KEY is configured
    cloud_res = await _call_openai_compat_llm(cleaned)
    if cloud_res:
        return cloud_res

    # 2. Try local Ollama LLM (auto-enabled unless USE_OLLAMA=0)
    if os.environ.get("USE_OLLAMA", "1") != "0":
        base_url = os.environ.get("OLLAMA_URL", "http://127.0.0.1:11434")
        models = await _ollama_tags(base_url)
        preferred = os.environ.get("SLM_MODEL", "")
        model = preferred if preferred in models else ""
        if not model:
            for m in models:
                if not any(v in m.lower() for v in ("moondream", "vl", "llava", "vision")):
                    model = m
                    break
        if not model and models:
            model = models[0]
        if model:
            messages = [{"role": "system", "content": JELLY_SYSTEM}]
            messages.extend(CONVO_HISTORY[-6:])
            messages.append({"role": "user", "content": cleaned})
            try:
                payload = {"model": model, "messages": messages, "stream": False}
                async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=25)) as s:
                    async with s.post(f"{base_url}/api/chat", json=payload) as r:
                        if r.status == 200:
                            data = await r.json()
                            raw = data.get("message", {}).get("content", "").strip()
                            parsed = _extract_json(raw)
                            if parsed and "tool" in parsed:
                                return parsed, f"Jelly LLM ({model})"
                            if raw:
                                return {"tool": "reply", "text": raw}, f"Jelly LLM ({model})"
            except Exception as exc:
                log.warning("Ollama SLM error: %s", exc)

    if words & {"hi", "hello", "hey"}:
        return {"tool": "reply", "text": "Hi Dev! I am Jelly. Tell me a command or start Ollama for full AI chat."}, "Jelly Command"
    return {"tool": "reply", "text": f"Got it Dev: {cleaned}. (Start Ollama or set LLM_API_KEY for full AI replies.)"}, "Jelly Command"


def _extract_json(raw: str) -> dict | None:
    try:
        return json.loads(raw)
    except Exception:
        m = re.search(r"\{.*\}", raw, re.DOTALL)
        if m:
            try:
                return json.loads(m.group(0))
            except Exception:
                return None
    return None


async def run_vision(jpeg_bytes: bytes, prompt: str) -> tuple[str, str]:
    """Run Vision model (Ollama VLM or OpenCV/PIL scene check)."""
    base_url = os.environ.get("OLLAMA_URL", "http://127.0.0.1:11434")
    models = await _ollama_tags(base_url)
    vlm = os.environ.get("VLM_MODEL", "")
    if vlm not in models:
        vlm = next((m for m in models if any(v in m.lower() for v in ("moondream", "vl", "llava", "vision"))), "")

    if vlm:
        try:
            b64 = base64.b64encode(jpeg_bytes).decode("ascii")
            payload = {
                "model": vlm,
                "prompt": f"You are Jelly talking to Dev. Answer in 1-2 short spoken sentences: {prompt}",
                "images": [b64],
                "stream": False,
            }
            async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=30)) as s:
                async with s.post(f"{base_url}/api/generate", json=payload) as r:
                    if r.status == 200:
                        data = await r.json()
                        txt = data.get("response", "").strip()
                        if txt:
                            return txt, f"Jelly Vision ({vlm})"
        except Exception as exc:
            log.warning("Ollama VLM error: %s", exc)

    person = detect_person_in_frame(jpeg_bytes)
    img = Image.open(io.BytesIO(jpeg_bytes)).convert("RGB")
    w, h = img.size
    if person:
        return (
            f"I can see you right in front of me, Dev! For detailed object detection, pull moondream in Ollama.",
            "Jelly Vision (OpenCV)",
        )
    return (
        f"I checked the {w} by {h} camera view, Dev, and I don't see a face clearly. Pull moondream in Ollama for object recognition.",
        "Jelly Vision (OpenCV)",
    )


async def capture_moment_video(source, seconds: int = 30) -> tuple[str, int, str]:
    """Record live ESP32 frames into an MP4 file for `seconds` seconds."""
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    filename = f"moment_{ts}.mp4"
    out_path = os.path.join(CAPTURES_DIR, filename)

    first_jpeg = source.latest_jpeg
    if not first_jpeg:
        return "", 0, "No camera frames available to record."

    first_img = Image.open(io.BytesIO(first_jpeg)).convert("RGB")
    w, h = first_img.size

    container = av.open(out_path, mode="w")
    stream = container.add_stream("mpeg4", rate=15)
    stream.width = w
    stream.height = h
    stream.pix_fmt = "yuv420p"

    frames_written = 0
    t_end = time.monotonic() + seconds
    last_seq = -1

    try:
        while time.monotonic() < t_end:
            jpeg = source.latest_jpeg
            seq = source.frame_seq
            if jpeg and seq != last_seq:
                last_seq = seq
                img = Image.open(io.BytesIO(jpeg)).convert("RGB")
                if img.size != (w, h):
                    img = img.resize((w, h))
                vf = av.VideoFrame.from_image(img)
                for pkt in stream.encode(vf):
                    container.mux(pkt)
                frames_written += 1
            await asyncio.sleep(0.05)

        for pkt in stream.encode():
            container.mux(pkt)
    finally:
        container.close()

    return filename, frames_written, (
        f"Captured a {seconds}-second moment with {frames_written} frames, Dev! Saved as {filename}."
    )


def text_to_pcm_16k(text: str) -> bytes:
    """Synthesize speech to 16kHz 16-bit mono PCM using piper (Pi) or say (macOS)."""
    piper_bin = shutil.which("piper")
    piper_model = os.environ.get("PIPER_MODEL", "")
    if piper_bin and piper_model and os.path.exists(piper_model):
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tmp:
            wav_path = tmp.name
        try:
            subprocess.run(
                [piper_bin, "--model", piper_model, "--output_file", wav_path],
                input=text.encode("utf-8"),
                check=True,
                timeout=15,
            )
            return _file_to_pcm_16k(wav_path)
        finally:
            if os.path.exists(wav_path):
                os.unlink(wav_path)

    say_bin = shutil.which("say")
    if say_bin:
        wav_path = os.path.join(tempfile.gettempdir(), f"tara_{os.getpid()}_{int(time.time()*1000)}.wav")
        try:
            subprocess.run(
                [say_bin, "-o", wav_path, "--file-format=WAVE", "--data-format=LEI16@16000", text],
                check=True,
                timeout=15,
            )
            return _file_to_pcm_16k(wav_path)
        except Exception as exc:
            log.warning("say TTS failed: %s", exc)
        finally:
            if os.path.exists(wav_path):
                os.unlink(wav_path)

    return b""


_WHISPER_MODEL = None


def transcribe_pcm_16k(pcm_bytes: bytes, min_rms: float = 220.0) -> str:
    """Transcribe 16kHz 16-bit mono PCM with faster-whisper; skips quiet clips."""
    global _WHISPER_MODEL
    if not pcm_bytes or len(pcm_bytes) < 3200:
        return ""
    arr = np.frombuffer(pcm_bytes, dtype=np.int16).astype(np.float32)
    rms = float(np.sqrt(np.mean(arr * arr)))
    if rms < min_rms:
        return ""
    try:
        from faster_whisper import WhisperModel
        if _WHISPER_MODEL is None:
            model_name = os.environ.get("WHISPER_MODEL", "tiny.en")
            _WHISPER_MODEL = WhisperModel(model_name, device="cpu", compute_type="int8")
        audio_f32 = arr / 32768.0
        segments, _ = _WHISPER_MODEL.transcribe(audio_f32, beam_size=1, vad_filter=True)
        return " ".join(seg.text.strip() for seg in segments).strip()
    except Exception as exc:
        log.warning("Whisper STT error: %s", exc)
        return ""


def _file_to_pcm_16k(path: str) -> bytes:
    container = av.open(path)
    resampler = av.AudioResampler(format="s16", layout="mono", rate=16000)
    out = bytearray()
    for frame in container.decode(audio=0):
        for rframe in resampler.resample(frame):
            out.extend(bytes(rframe.planes[0]))
    return bytes(out)
