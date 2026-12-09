import asyncio
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(__file__)))

from orchestrator import MicGate, _wav_to_pcm16k, route_fast_command, tts_pcm16k_async


def test_fast_router():
    assert route_fast_command("hey jelly take a photo")[0]["tool"] == "capture_photo"
    assert route_fast_command("jelly blush")[0] == {"tool": "set_face", "state": "blush"}
    assert route_fast_command("hey jelly")[0]["tool"] == "wake"
    assert route_fast_command("camera off")[0] == {"tool": "hw_cmd", "cmd": "CAM_OFF"}
    assert route_fast_command("what is the capital of France") is None


def test_wav_resample():
    sr = 22050
    n = 2205
    pcm22 = (np.sin(2 * np.pi * 440 * np.arange(n) / sr) * 8000).astype(np.int16).tobytes()
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF", 36 + len(pcm22), b"WAVE", b"fmt ", 16, 1, 1, sr, sr * 2, 2, 16, b"data", len(pcm22),
    )
    pcm16 = _wav_to_pcm16k(hdr + pcm22)
    assert abs(len(pcm16) - 1600 * 2) <= 4


def test_mic_gate_and_barge_in():
    speech_pcm = asyncio.run(tts_pcm16k_async("Hello Jelly, please take a photo right now"))
    assert len(speech_pcm) > 6400

    utts, barges = [], []
    gate = MicGate(utts.append, on_barge_in=lambda: barges.append(1), min_rms=50.0, barge_in_rms=300.0)
    silence = b"\x00" * 640
    for _ in range(30):
        gate.feed_chunk(silence)
    assert len(utts) == 0

    gate.feed_chunk(speech_pcm)
    for _ in range(30):
        gate.feed_chunk(silence)
    assert len(utts) >= 1
    assert len(barges) > 0
