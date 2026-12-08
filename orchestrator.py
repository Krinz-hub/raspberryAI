import asyncio
import base64
import io
import json
import logging
import os
import re
import shutil
import struct
import subprocess
import tempfile
import time
import urllib.request

import aiohttp
import av
from PIL import Image

log = logging.getLogger("esp32-orchestrator")

VISION_KEYWORDS = {
    "hand", "hold", "holding", "see", "look", "camera", "object",
    "detect", "identify", "color", "read", "count", "front", "this",
    "show", "wearing", "desk", "table",
}


def route_intent(text: str) -> str:
    """Route user text to 'device', 'vision', or 'slm'."""
    low = text.lower()
    words = set(re.findall(r"[a-z0-9]+", low))
    if any(k in low for k in ("play chime", "play beep", "play siren", "turn off screen", "tft off", "tft cam")):
        return "device"
    if words & VISION_KEYWORDS or "what is in" in low or "what's in" in low:
        return "vision"
    return "slm"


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


async def run_slm(prompt: str) -> tuple[str, str]:
    """Run local SLM via Ollama; returns (reply_text, model_label)."""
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
        try:
            payload = {
                "model": model,
                "prompt": f"You are a friendly, concise AI lab robot. Reply in 1-2 short spoken sentences.\nUser: {prompt}\nAssistant:",
                "stream": False,
            }
            async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=25)) as s:
                async with s.post(f"{base_url}/api/generate", json=payload) as r:
                    if r.status == 200:
                        data = await r.json()
                        txt = data.get("response", "").strip()
                        if txt:
                            return txt, f"SLM ({model})"
        except Exception as exc:
            log.warning("Ollama SLM error: %s", exc)

    # Lightweight built-in fallback when Ollama isn't running yet
    low = prompt.lower()
    if "hello" in low or "hi" in low or "hey" in low:
        return "Hello! I am your AI lab companion. Ask me what is in your hand or chat with me!", "SLM (fallback)"
    if "name" in low:
        return "I am the Raspberry Pi and ESP32 S3 AI Lab Assistant.", "SLM (fallback)"
    return f"I heard you say: {prompt}. Start Ollama with a small model like Qwen 2.5 1.5B for full offline chat.", "SLM (fallback)"


async def run_vision(jpeg_bytes: bytes, prompt: str) -> tuple[str, str]:
    """Run Vision model (Ollama VLM or lightweight color/scene fallback)."""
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
                "prompt": f"Answer concisely in 1-2 sentences based on the camera image: {prompt}",
                "images": [b64],
                "stream": False,
            }
            async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=30)) as s:
                async with s.post(f"{base_url}/api/generate", json=payload) as r:
                    if r.status == 200:
                        data = await r.json()
                        txt = data.get("response", "").strip()
                        if txt:
                            return txt, f"Vision ({vlm})"
        except Exception as exc:
            log.warning("Ollama VLM error: %s", exc)

    # Lightweight PIL fallback (zero extra deps)
    img = Image.open(io.BytesIO(jpeg_bytes)).convert("RGB")
    w, h = img.size
    small = img.resize((32, 32))
    pixels = list(small.getdata())
    r_avg = sum(p[0] for p in pixels) // len(pixels)
    g_avg = sum(p[1] for p in pixels) // len(pixels)
    b_avg = sum(p[2] for p in pixels) // len(pixels)
    brightness = (r_avg + g_avg + b_avg) // 3
    tone = "bright" if brightness > 150 else ("dark" if brightness < 70 else "well-lit")
    dom = "warm" if r_avg > b_avg + 20 else ("cool" if b_avg > r_avg + 20 else "neutral")
    return (
        f"I captured a {w} by {h} {tone}, {dom}-toned frame from your ESP32 camera. "
        "Pull moondream in Ollama for object recognition!",
        "Vision (preview)",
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
        with tempfile.NamedTemporaryFile(suffix=".aiff", delete=False) as tmp:
            aiff_path = tmp.name
        try:
            subprocess.run([say_bin, "-o", aiff_path, text], check=True, timeout=15)
            return _file_to_pcm_16k(aiff_path)
        finally:
            if os.path.exists(aiff_path):
                os.unlink(aiff_path)

    return b""


def _file_to_pcm_16k(path: str) -> bytes:
    container = av.open(path)
    resampler = av.AudioResampler(format="s16", layout="mono", rate=16000)
    out = bytearray()
    for frame in container.decode(audio=0):
        for rframe in resampler.resample(frame):
            out.extend(bytes(rframe.planes[0]))
    return bytes(out)
