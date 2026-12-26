#!/usr/bin/env python3
"""Quick objective analysis of rendered WAV files.

Reports duration, peak/RMS level, dominant spectral peaks, spectral centroid
and an estimated T60 from the RMS envelope. Intended as a first building block
for the evaluation / parameter-fitting work (roadmap V0.6).

Usage: python3 python/evaluation/analyze_wav.py file.wav [more.wav ...] [--json]
Requires numpy.
"""
from __future__ import annotations

import argparse
import json
import sys
import wave

import numpy as np


def read_wav(path: str) -> tuple[np.ndarray, int]:
    with wave.open(path, "rb") as w:
        sr = w.getframerate()
        ch = w.getnchannels()
        width = w.getsampwidth()
        raw = w.readframes(w.getnframes())
    if width == 2:
        x = np.frombuffer(raw, dtype="<i2").astype(np.float64) / 32767.0
    elif width == 3:
        b = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        v = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
        v = np.where(v & 0x800000, v - 0x1000000, v)
        x = v.astype(np.float64) / 8388607.0
    elif width == 4:
        # The stdlib wave module cannot open float WAVs (format 3); 32-bit here is PCM.
        x = np.frombuffer(raw, dtype="<i4").astype(np.float64) / 2147483647.0
    else:
        raise ValueError(f"unsupported sample width {width}")
    return x.reshape(-1, ch), sr


def analyze(path: str, n_peaks: int = 5) -> dict:
    x, sr = read_wav(path)
    mono = x.mean(axis=1)
    peak = float(np.max(np.abs(x))) if x.size else 0.0
    rms = float(np.sqrt(np.mean(x**2))) if x.size else 0.0

    # Spectrum of the first 0.5 s (after the attack) with a Hann window.
    seg = mono[: min(len(mono), sr // 2)]
    spec = np.abs(np.fft.rfft(seg * np.hanning(len(seg)))) if len(seg) > 16 else np.zeros(1)
    freqs = np.fft.rfftfreq(len(seg), 1.0 / sr) if len(seg) > 16 else np.zeros(1)
    centroid = float(np.sum(freqs * spec) / np.sum(spec)) if np.sum(spec) > 0 else 0.0
    # Local maxima, strongest first.
    peaks = []
    if len(spec) > 3:
        idx = np.where((spec[1:-1] > spec[:-2]) & (spec[1:-1] >= spec[2:]))[0] + 1
        idx = idx[np.argsort(spec[idx])[::-1]]
        ref = spec[idx[0]] if len(idx) else 1.0
        for i in idx[:n_peaks]:
            peaks.append({"hz": round(float(freqs[i]), 1), "db": round(float(20 * np.log10(spec[i] / ref)), 1)})

    # T60 estimate: fit a line to the RMS envelope (10 ms frames) between -5 and -35 dB.
    hop = max(1, sr // 100)
    frames = len(mono) // hop
    t60 = None
    if frames > 4:
        env = np.sqrt(np.mean(mono[: frames * hop].reshape(frames, hop) ** 2, axis=1)) + 1e-12
        env_db = 20 * np.log10(env / env.max())
        start = int(np.argmax(env_db))
        tail = env_db[start:]
        sel = np.where((tail <= -5) & (tail >= -35))[0]
        if len(sel) >= 3:
            slope = np.polyfit(sel * hop / sr, tail[sel], 1)[0]
            if slope < 0:
                t60 = round(float(-60.0 / slope), 3)

    return {
        "file": path,
        "sample_rate": sr,
        "channels": x.shape[1],
        "duration_s": round(len(mono) / sr, 3),
        "peak_dbfs": round(20 * np.log10(peak), 2) if peak > 0 else None,
        "rms_dbfs": round(20 * np.log10(rms), 2) if rms > 0 else None,
        "spectral_centroid_hz": round(centroid, 1),
        "spectral_peaks": peaks,
        "t60_estimate_s": t60,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--json", action="store_true", help="print JSON")
    args = ap.parse_args()
    results = [analyze(f) for f in args.files]
    if args.json:
        print(json.dumps(results, indent=2, ensure_ascii=False))
        return 0
    for r in results:
        print(f"{r['file']}: {r['duration_s']} s, {r['channels']} ch @ {r['sample_rate']} Hz")
        print(f"  peak {r['peak_dbfs']} dBFS, rms {r['rms_dbfs']} dBFS, centroid {r['spectral_centroid_hz']} Hz, "
              f"T60 ~ {r['t60_estimate_s']} s")
        print("  peaks: " + ", ".join(f"{p['hz']} Hz ({p['db']} dB)" for p in r["spectral_peaks"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
