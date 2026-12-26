#!/usr/bin/env python3
"""V0.6 reference audio -> parameters (black-box fitting).

Given a reference recording and a base Sound Graph with macros (e.g.
presets/material_impact.sfgraph.json), search the macro space for the settings
whose render sounds most like the reference:

  1. features: multi-resolution log-magnitude STFT (512 / 2048), spectral
     convergence, and a 10 ms loudness envelope;
  2. coarse stage: seeded random sampling of the macro space (+ the project's
     current values);
  3. refine stage: Nelder–Mead (scipy) from the best few starting points;
  4. report: the best candidates (several settings can sound alike — the
     problem is not identifiable), each with its distance and a 0–100 score.

Seeds. A sound with random parts is a distribution, not one waveform. Every
distance that is optimised here is the mean over several project seeds
(TUNE_SEEDS consecutive seeds from TUNE_SEED_BASE: the same seeds for every
trial, i.e. common random numbers, so that differences between trials are not
drowned in seed noise). Every score that is *reported* comes from
heldout_score(), which renders other seeds (REPORT_SEED_BASE...) the optimiser
never saw, as mean and spread. The document's own `seed` is neither tuned nor
preferred.

The engine is used as-is through the `sonoforge` CLI (no differentiable DSP),
so any graph and any macro set can be fitted.

CLI: python3 python/optimization/fit_reference.py ref.wav [--base presets/material_impact.sfgraph.json] [-o fitted.json]
Requires numpy; scipy is used for Nelder–Mead when available (else a simple
coordinate search).
"""
from __future__ import annotations

import argparse
import base64
import functools
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
SAMPLE_RATE = 48000


# ============================================================================ audio I/O

def read_wav_bytes(data: bytes, mono: bool = True) -> tuple[np.ndarray, int]:
    """Float64 samples from a RIFF/WAVE file (PCM 8/16/24/32 or IEEE float 32/64):
    mono downmix (default) or an (n, channels) array with mono=False."""
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("not a RIFF/WAVE file")
    pos, fmt, raw = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            tag, channels, rate = struct.unpack("<HHI", body[:8])
            bits = struct.unpack("<H", body[14:16])[0]
            if tag == 0xFFFE and len(body) >= 26:  # WAVE_FORMAT_EXTENSIBLE: sub-format GUID
                tag = struct.unpack("<H", body[24:26])[0]
            fmt = (tag, channels, rate, bits)
        elif cid == b"data":
            raw = body
        pos += 8 + size + (size & 1)
    if fmt is None or raw is None:
        raise ValueError("WAV file has no fmt/data chunk")
    tag, channels, rate, bits = fmt
    if tag == 3 and bits == 32:
        x = np.frombuffer(raw[: len(raw) // 4 * 4], dtype="<f4").astype(np.float64)
    elif tag == 3 and bits == 64:
        x = np.frombuffer(raw[: len(raw) // 8 * 8], dtype="<f8")
    elif tag == 1 and bits == 16:
        x = np.frombuffer(raw[: len(raw) // 2 * 2], dtype="<i2") / 32768.0
    elif tag == 1 and bits == 24:
        b = np.frombuffer(raw[: len(raw) // 3 * 3], dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        v = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
        x = np.where(v & 0x800000, v - 0x1000000, v) / 8388608.0
    elif tag == 1 and bits == 32:
        x = np.frombuffer(raw[: len(raw) // 4 * 4], dtype="<i4") / 2147483648.0
    elif tag == 1 and bits == 8:
        x = (np.frombuffer(raw, dtype=np.uint8).astype(np.float64) - 128.0) / 128.0
    else:
        raise ValueError(f"unsupported WAV format (tag {tag}, {bits} bit)")
    x = x[: len(x) // channels * channels].reshape(-1, channels)
    return np.nan_to_num(x.mean(axis=1) if mono else x), rate


def resample(x: np.ndarray, rate: int, target: int = SAMPLE_RATE) -> np.ndarray:
    if rate == target:
        return x
    if x.ndim == 2:
        return np.stack([resample(x[:, c], rate, target) for c in range(x.shape[1])], axis=1)
    try:
        from scipy.signal import resample_poly  # noqa: PLC0415
        g = math.gcd(rate, target)
        return resample_poly(x, target // g, rate // g)
    except ImportError:
        t = np.arange(int(len(x) * target / rate)) * rate / target
        return np.interp(t, np.arange(len(x)), x)


HIGHPASS_HZ = 40.0


def highpass(x: np.ndarray, cutoff: float = HIGHPASS_HZ) -> np.ndarray:
    """Zero-phase high-pass (FFT domain, raised-cosine edge over one octave
    below `cutoff`). Recordings often carry inaudible infrasound (handling
    rumble, DC drift): up to a quarter of the energy of some references,
    which would otherwise dominate their decay curves and attack envelopes."""
    x = np.asarray(x, dtype=float)
    if len(x) < 4:
        return x
    n = len(x)
    m, g = _highpass_gain(n, cutoff)
    if x.ndim == 2:
        y = np.ascontiguousarray(x.T)
        return np.fft.irfft(np.fft.rfft(y, m) * g, m)[:, :n].T
    return np.fft.irfft(np.fft.rfft(x, m) * g, m)[:n]


@functools.lru_cache(maxsize=64)
def _highpass_gain(n: int, cutoff: float) -> tuple[int, np.ndarray]:
    """FFT length and the filter's gain at its bins. At least 0.1 s of zeros
    are appended: the filter is zero-phase, so in a circular FFT the pre-ringing
    of the attack would wrap around into the quiet tail and lift the end of the
    decay curve. The length is then rounded up to 2^a 3^b 5^c (lengths with a
    large prime factor are ~5x slower)."""
    m = n + SAMPLE_RATE // 10
    while True:
        k = m
        for q in (2, 3, 5):
            while k % q == 0:
                k //= q
        if k == 1:
            break
        m += 1
    f = np.fft.rfftfreq(m, 1.0 / SAMPLE_RATE)
    g = np.clip(np.log2(np.maximum(f, 1e-9) / (cutoff / 2.0)), 0.0, 1.0)
    return m, 0.5 - 0.5 * np.cos(np.pi * g)


def onsets(x: np.ndarray, rise_db: float = 9.0, floor_db: float = 35.0) -> list[int]:
    """Sample positions of hits: 5 ms energy frames of the differentiated
    (high-emphasised) signal rising >= rise_db within 10 ms while above
    (peak - floor_db). Differentiating makes rebounds visible under the ring of
    the previous hit. Minimum 50 ms between onsets."""
    if x.ndim == 2:
        x = x.mean(axis=1)
    hop = SAMPLE_RATE // 200
    d = np.diff(x, prepend=x[:1]) if len(x) else x
    n = len(d) // hop
    if n < 3:
        return [0]
    e = 20 * np.log10(np.sqrt(np.mean(d[: n * hop].reshape(n, hop) ** 2, axis=1)) + 1e-7)
    peak, found = e.max(), []
    if e[0] > peak - floor_db or e[1] > peak - floor_db:
        found.append(2)  # the signal starts inside a hit (no quiet frame before it)
    for i in range(2, n):
        if e[i] > peak - floor_db and e[i] - e[i - 2] > rise_db and (not found or i - found[-1] > 10):
            found.append(i)
    # Refine each onset to the first sample whose |d| exceeds 1/4 of the local
    # maximum in the detection window (sample-accurate rather than frame-accurate).
    refined = []
    for i in found:
        a, b = max(0, (i - 2) * hop), min(len(d), (i + 1) * hop)
        w = np.abs(d[a:b])
        refined.append(a + int(np.argmax(w > 0.25 * w.max())) if len(w) and w.max() > 0 else a)
    return refined or [0]


def first_hit(x: np.ndarray) -> np.ndarray:
    """The first hit only: from its onset up to the next onset (if any)."""
    on = onsets(x)
    end = on[1] if len(on) > 1 else len(x)
    return x[on[0]:end]


def trim_reference(x: np.ndarray, max_seconds: float = 4.0) -> np.ndarray:
    """Starts at the onset (first sample above -40 dB of the peak), ends at
    the decay into -70 dB or after max_seconds. Stereo input is trimmed on its mid."""
    m = highpass(x.mean(axis=1) if x.ndim == 2 else x)
    peak = np.max(np.abs(m)) if len(m) else 0.0
    if peak <= 0:
        raise ValueError("reference is silent")
    above = np.nonzero(np.abs(m) > peak * 0.01)[0]
    start = max(0, above[0] - int(0.002 * SAMPLE_RATE))
    # Background noise above -40 dB is not the start of the sound: skip a lead
    # of at least 10 ms that is steady and more than 20 dB down.
    hop = SAMPLE_RATE // 500
    q = m[start:start + SAMPLE_RATE // 2]
    if len(q) > 12 * hop:
        e = 10 * np.log10(np.mean(q[:len(q) // hop * hop].reshape(-1, hop) ** 2, axis=1) + 1e-16)
        k = int(np.argmax(e > e.max() - 20.0))
        if k >= 6 and np.ptp(e[1:k - 1]) < 9.0:
            start += (k - 1) * hop
    tail = np.nonzero(np.abs(m) > peak * 10 ** (-70 / 20))[0]
    end = min(len(x), tail[-1] + 1, start + int(max_seconds * SAMPLE_RATE))
    return x[start:end]


# ============================================================================ features & distance
#
# Perceptually oriented, level-independent descriptors (all in dB relative to
# the signal's own maximum, floored at -60 dB so background noise in real
# recordings does not dominate):
#   spectrum  — long-term third-octave band spectrum (timbre)
#   bands     — third-octave band energy over time, 20 ms frames (timbre evolution)
#   decay     — Schroeder energy decay curve, 10 ms steps (decay / ring)
#   centroid  — spectral centroid trajectory in octaves (brightness over time)
#   attack    — 1 ms envelope over the first 30 ms (dB, floor -40) and the
#               third-octave spectrum of the first 5 ms (the "click")

FLOOR_DB = -60.0
SCORE_SCALE = 2.5   # recalibrated whenever the distance components change (docs/calibration.md)
FRAME = SAMPLE_RATE // 50          # 20 ms
N_FFT = 2048
BAND_EDGES = 50.0 * 2.0 ** (np.arange(0, 28) / 3.0)   # 50 Hz .. ~16 kHz, third octaves
_FREQS = np.fft.rfftfreq(N_FFT, 1.0 / SAMPLE_RATE)
_BAND_OF_BIN = np.digitize(_FREQS, BAND_EDGES) - 1      # -1 / len-1 = outside


def _db(p: np.ndarray, ref: float) -> np.ndarray:
    return np.maximum(10.0 * np.log10(np.maximum(p, 1e-20) / ref), FLOOR_DB)


STEREO_BANDS = [(20.0, 500.0), (500.0, 2000.0), (2000.0, 8000.0), (8000.0, 24000.0)]


def stereo_features(x2: np.ndarray) -> np.ndarray:
    """Side/mid power ratio (dB, floor -30) in 4 frequency bands of an (n, 2)
    signal, over the frames within 30 dB of the loudest one (so microphone hiss
    between sparse events, which is uncorrelated and therefore wide, does not
    count as the width of the sound)."""
    return _stereo_ratios(_frame_power(0.5 * (x2[:, 0] + x2[:, 1])), _frame_power(0.5 * (x2[:, 0] - x2[:, 1])))


def _stereo_ratios(pm: np.ndarray, ps: np.ndarray) -> np.ndarray:
    e = pm.sum(axis=1) + ps.sum(axis=1)
    keep = e > e.max() * 1e-3
    pm, ps = pm[keep].sum(axis=0), ps[keep].sum(axis=0)
    out = []
    for lo, hi in STEREO_BANDS:
        sel = (_FREQS >= lo) & (_FREQS < hi)
        out.append(10 * np.log10((ps[sel].sum() + 1e-20) / (pm[sel].sum() + 1e-20)))
    return np.maximum(np.array(out), -30.0)


_HANN = np.hanning(N_FFT)
_BAND_START = np.searchsorted(_BAND_OF_BIN, np.arange(len(BAND_EDGES)))   # first bin of every band (contiguous)


def _frame_power(x: np.ndarray) -> np.ndarray:
    """Power spectra of 20 ms-spaced Hann frames (frames x bins)."""
    if len(x) < N_FFT:
        x = np.pad(x, (0, N_FFT - len(x)))
    X = np.fft.rfft(np.lib.stride_tricks.sliding_window_view(x, N_FFT)[::FRAME] * _HANN, axis=1)
    return X.real ** 2 + X.imag ** 2


def _to_bands(power: np.ndarray) -> np.ndarray:
    """Sums FFT bins into third-octave bands (last axis)."""
    out = np.add.reduceat(power, _BAND_START[:-1], axis=-1)    # the top band ends above Nyquist
    out[..., _BAND_START[:-1] == _BAND_START[1:]] = 0.0        # bands narrower than a bin
    return out


def _band_frames(x: np.ndarray) -> np.ndarray:
    """Third-octave band power of 20 ms Hann frames (frames x bands)."""
    return _to_bands(_frame_power(x))


def measure_noise(recording: np.ndarray) -> np.ndarray:
    """Background (microphone / room hiss) of a whole, untrimmed recording:
    per band, the quietest 100 ms stretch, minus 3 dB -- but only where that
    stretch is steady (the 100 ms before and after are within 3 dB of it).
    A decaying tail at the end of a tightly cut file is not background.
    Absolute band power per frame, on the same scale as features(); pass it to
    features(noise=...)."""
    x = recording.mean(axis=1) if recording.ndim == 2 else np.asarray(recording, dtype=float)
    bands = _band_frames(x)
    if len(bands) < 5:
        return np.zeros(bands.shape[1])
    kernel = np.ones(5) / 5.0
    smooth = np.stack([np.convolve(bands[:, k], kernel, mode="valid") for k in range(bands.shape[1])], axis=1)
    out = np.zeros(bands.shape[1])
    for k in range(bands.shape[1]):
        v = smooth[:, k]
        m = int(np.argmin(v))
        neighbours = [v[j] for j in (m - 5, m + 5) if 0 <= j < len(v)]
        if neighbours and all(n < 2.0 * v[m] + 1e-30 for n in neighbours):
            out[k] = 0.5 * v[m]
    return out


def features(x: np.ndarray, noise: np.ndarray | None = None) -> dict:
    """noise: the recording's background from measure_noise() (references
    only; a synthesis has none). Everything is measured above 40 Hz."""
    x = highpass(np.asarray(x, dtype=float))
    side = 0.5 * (x[:, 0] - x[:, 1]) if x.ndim == 2 and x.shape[1] == 2 else None
    if x.ndim == 2:
        x = x.mean(axis=1)
    if len(x) < N_FFT:
        x = np.pad(x, (0, N_FFT - len(x)))
    power = _frame_power(x)
    stereo = _stereo_ratios(power, _frame_power(side)) if side is not None else None
    bands = _to_bands(power)
    energy = x ** 2
    # Attack: from the first sample above -20 dB of the peak.
    peak = np.max(np.abs(x)) + 1e-12
    start = int(np.argmax(np.abs(x) > 0.1 * peak))
    ms = SAMPLE_RATE // 1000
    head = x[start:start + 30 * ms]
    head = np.pad(head, (0, 30 * ms - len(head)))
    attack_env = np.maximum(20 * np.log10(np.sqrt(np.mean(head.reshape(30, ms) ** 2, axis=1)) / peak + 1e-12), -40.0)
    # The click: Hann-windowed so the 5 ms window's edges do not leak into the low bands.
    click = x[start:start + 5 * ms]
    click = click * np.hanning(len(click) + 2)[1:-1] if len(click) > 2 else click
    click_power = np.abs(np.fft.rfft(np.pad(click, (0, N_FFT - len(click))) * 1.0)) ** 2
    click_bands = _to_bands(click_power)
    edc = np.cumsum(energy[::-1])[::-1]
    step = SAMPLE_RATE // 100
    scale = bands.max() + 1e-20
    floor = np.zeros(bands.shape[1]) if noise is None else np.minimum(noise, bands.max(axis=0))
    # Parseval for the half spectrum of a Hann-windowed frame: sum|X|^2 = N/2 * sigma^2 * sum(w^2).
    hiss_per_sample = floor.sum() / (N_FFT / 2 * _WIN_POWER)
    return {
        "band_power": bands / scale,                # relative linear power, max 1
        "noise": floor / scale,                     # stationary floor (relative), zeros if none
        "edc": edc[::step] / (edc[0] + 1e-20),
        "noise_rate": float(hiss_per_sample / (edc[0] + 1e-20)),   # hiss energy per sample / total energy
        "attack_env": attack_env,
        "click": np.maximum(10 * np.log10(click_bands / (click_bands.max() + 1e-20) + 1e-20), -50.0),
        **({"stereo": stereo} if stereo is not None else {}),
    }


_CENTERS = np.sqrt(BAND_EDGES[:-1] * BAND_EDGES[1:])
_WIN_POWER = float(np.sum(np.hanning(N_FFT) ** 2))


def _view(f: dict, floor: np.ndarray, frames: int) -> dict:
    """dB views of one signal with a common relative noise floor applied."""
    p = np.maximum(f["band_power"][:frames], floor[None, :])
    total = p.sum(axis=1)
    spec = p.sum(axis=0)
    return {
        "spectrum": _db(spec, spec.max() + 1e-20),
        "bands": _db(p, p.max() + 1e-20),
        "centroid": np.log2((p * _CENTERS).sum(axis=1) / np.maximum(total, 1e-20) + 1e-9),
        "active": _db(total, total.max() + 1e-20) > -40.0,
    }


def distance(a: dict, b: dict) -> dict:
    """Weighted mean absolute differences (dB / 20, octaves); 0 = identical.

    Both signals are compared above the same relative noise floor (the higher
    of the two stationary floors), so a clean synthesis is not penalised for
    the hiss of the recording, and the decay curves only up to where the
    reference's decay drowns in its own background."""
    f = min(len(a["band_power"]), len(b["band_power"]))
    d = min(len(a["edc"]), len(b["edc"]))
    floor = np.maximum(a["noise"], b["noise"])
    va, vb = _view(a, floor, f), _view(b, floor, f)
    # Decay: stop where the hiss contribution reaches 1/4 of the remaining energy.
    step = SAMPLE_RATE // 100
    remaining = (np.arange(len(a["edc"]))[::-1] + 1) * step
    usable = a["edc"] > 4.0 * a["noise_rate"] * remaining
    d_use = max(10, int(np.argmin(usable)) if not usable.all() else len(a["edc"]))
    d = min(d, d_use)
    da, db = _db(a["edc"][:d], 1.0), _db(b["edc"][:d], 1.0)
    act = va["active"] | vb["active"]
    parts = {
        "spectrum": float(np.mean(np.abs(va["spectrum"] - vb["spectrum"])) / 20.0),
        "bands": float(np.mean(np.abs(va["bands"] - vb["bands"])) / 20.0),
        "decay": float(np.mean(np.abs(da - db)) / 20.0),
        "centroid": float(np.mean(np.abs(va["centroid"][act] - vb["centroid"][act]))) if np.any(act) else 0.0,
        "attack": float(np.mean(np.abs(a["attack_env"] - b["attack_env"])) / 20.0
                        + np.mean(np.abs(a["click"] - b["click"])) / 20.0),
    }
    if "stereo" in a and "stereo" in b:   # side/mid width per band (only when both are stereo)
        parts["stereo"] = float(np.mean(np.abs(a["stereo"] - b["stereo"])) / 20.0)
    parts["total"] = (parts["spectrum"] + parts["bands"] + 0.7 * parts["decay"] + 0.5 * parts["centroid"]
                      + 0.5 * parts["attack"] + 0.5 * parts.get("stereo", 0.0))
    return parts


def score(total: float) -> float:
    """Maps a distance to a 0..100 similarity score (100 = identical)."""
    # Calibrated on real recordings: same kind of object (different take) ~35-50,
    # unrelated sounds ~25, identical 100.
    return round(100.0 * math.exp(-total / SCORE_SCALE), 1)


# ============================================================================ engine

def binary_info(binary: Path) -> dict:
    """Which engine this is: path, CMake build type (from the CMakeCache.txt
    of its build tree) and whether any engine source is newer than it."""
    binary = Path(binary).resolve()
    build_type = "unknown"
    for d in list(binary.parents)[:4]:
        cache = d / "CMakeCache.txt"
        if cache.is_file():
            for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith("CMAKE_BUILD_TYPE:"):
                    build_type = line.split("=", 1)[1].strip() or "(empty: unoptimised)"
            break
    newest = max((f.stat().st_mtime for sub in ("dsp", "engine", "tools/cli") for f in (ROOT / sub).rglob("*.[ch]pp")), default=0.0)
    return {"path": str(binary), "build_type": build_type,
            "optimised": build_type.lower() in ("release", "relwithdebinfo", "minsizerel"),
            "stale": binary.stat().st_mtime < newest}


_ANNOUNCED: set[str] = set()


def announce_binary(binary: Path) -> dict:
    """Prints (once per engine, to stderr) which executable renders. A debug
    build is ~10x slower and has been used by accident before."""
    info = binary_info(binary)
    if info["path"] not in _ANNOUNCED:
        _ANNOUNCED.add(info["path"])
        print(f"engine: {info['path']} [{info['build_type']}]", file=sys.stderr)
        if not info["optimised"]:
            print("  WARNING: not known to be an optimised build; fits will be ~10x slower with a Debug engine", file=sys.stderr)
        if info["stale"]:
            print("  WARNING: engine sources are newer than this executable (rebuild it)", file=sys.stderr)
    return info


def find_binary(explicit: str | None = None) -> Path:
    """The engine CLI: `explicit` or $SONOFORGE_BINARY (must exist), else build/release, else build/."""
    explicit = explicit or os.environ.get("SONOFORGE_BINARY")
    if explicit:
        if not Path(explicit).is_file():
            raise FileNotFoundError(f"sonoforge binary not found: {explicit}")
        candidates = [Path(explicit)]
    else:
        candidates = [ROOT / "build/release/sonoforge", ROOT / "build/sonoforge"]
        found = shutil.which("sonoforge")
        candidates += [Path(found)] if found else []
    for c in candidates:
        if c.is_file():
            announce_binary(c)
            return c
    raise FileNotFoundError("sonoforge binary not found")


class Renderer:
    def __init__(self, binary: Path):
        self.binary = binary
        self.tmp = tempfile.TemporaryDirectory(prefix="sonoforge-fit-")
        self.calls = 0        # processes started
        self.renders = 0      # sounds rendered

    def _read(self, path: Path, stereo: bool) -> np.ndarray:
        x, _ = read_wav_bytes(path.read_bytes(), mono=not stereo)
        if stereo and x.ndim == 2 and x.shape[1] == 1:
            x = np.repeat(x, 2, axis=1)
        return x

    def render(self, doc: dict, frames: int, stereo: bool = False) -> np.ndarray | None:
        self.calls += 1
        self.renders += 1
        src = Path(self.tmp.name) / "p.json"
        out = Path(self.tmp.name) / "p.wav"
        out.unlink(missing_ok=True)
        src.write_text(json.dumps(doc, ensure_ascii=False), encoding="utf-8")
        try:
            proc = subprocess.run([str(self.binary), "render", str(src), "-o", str(out), "--bit-depth", "32f",
                                   "--duration-frames", str(frames)], capture_output=True, text=True, encoding="utf-8", timeout=120)
        except subprocess.TimeoutExpired:      # a failed trial, not the end of a fit that has run for hours
            return None
        if proc.returncode != 0 or not out.is_file():
            return None
        return self._read(out, stereo)

    def render_seeds(self, doc: dict, frames: int, first_seed: int, count: int, stereo: bool = False) -> list[np.ndarray | None]:
        """Project seeds first_seed .. first_seed + count - 1 of one document,
        rendered by one process (`sonoforge variants`): sample-identical to
        separate renders, without paying the start-up (~10-15 ms) per seed."""
        if count == 1:
            return [self.render({**doc, "seed": first_seed}, frames, stereo)]
        self.calls += 1
        self.renders += count
        src = Path(self.tmp.name) / "v.json"
        outs = [Path(self.tmp.name) / f"v_seed{first_seed + k}.wav" for k in range(count)]
        src.write_text(json.dumps({**doc, "name": "v", "seed": first_seed}, ensure_ascii=False), encoding="utf-8")
        try:
            subprocess.run([str(self.binary), "variants", str(src), "--count", str(count), "--out-dir", self.tmp.name,
                            "--bit-depth", "32f", "--duration-frames", str(frames)], capture_output=True, text=True, encoding="utf-8",
                           timeout=120 + 60 * count)
        except subprocess.TimeoutExpired:      # the seed being written when it was stopped may be cut short
            for o in outs:
                o.unlink(missing_ok=True)
        result = []
        for o in outs:
            result.append(self._read(o, stereo) if o.is_file() else None)
            o.unlink(missing_ok=True)
        return result


# ---------------------------------------------------------------- seeds and the objective

TUNE_SEEDS = 4              # default number of seeds an optimised distance is averaged over
TUNE_SEED_BASE = 1000       # seeds the optimisers see: 1000 .. (+ up to 1000 per polish pass)
SELECT_SEED_BASE = 500000   # seeds used to choose between finished candidates
REPORT_SEED_BASE = 900000   # held-out seeds: only for reported scores, never for a decision
REPORT_SEEDS = 16


class Eval:
    """Distance of one document: per seed and the mean. `complete` is False
    when the trial was abandoned after the first seed (then `total` is the
    incumbent's mean plus the difference seen on that seed)."""

    def __init__(self, per_seed: list[float], total: float | None = None, complete: bool = True, parts: dict | None = None):
        self.per_seed = per_seed
        self.total = float(np.mean(per_seed)) if total is None else float(total)
        self.complete = complete
        self.parts = parts or {}


class Objective:
    """Mean distance to one recording over `seeds` consecutive project seeds."""

    FAILED = 99.0

    def __init__(self, reference: np.ndarray, binary: Path, segment: str = "all", seeds: int = TUNE_SEEDS,
                 seed_base: int = TUNE_SEED_BASE):
        self.ref = trim_reference(first_hit(reference) if segment == "first" else reference)
        self.noise = measure_noise(reference)
        self.ref_feat = features(self.ref, noise=self.noise)
        self.stereo = self.ref.ndim == 2
        self.seeds, self.seed_base = max(1, int(seeds)), seed_base
        self.renderer = Renderer(binary)
        self._resid2, self._n_resid = 0.02 ** 2, 1     # variance of paired per-seed differences (running)

    def renders(self, doc: dict, first: int = 0, count: int | None = None) -> list[np.ndarray | None]:
        return self.renderer.render_seeds(doc, len(self.ref), self.seed_base + first,
                                          self.seeds - first if count is None else count, self.stereo)

    def _rate(self, sounds: list) -> tuple[list[float], list[dict]]:
        totals, feats = [], []
        for y in sounds:
            if y is None or not np.any(y):
                totals.append(self.FAILED)
                continue
            f = features(y)
            feats.append({**f, "distance": distance(self.ref_feat, f)})
            totals.append(feats[-1]["distance"]["total"])
        return totals, feats

    def rate(self, doc: dict) -> tuple[Eval, list[dict]]:
        """All seeds: the evaluation and the features of every render."""
        totals, feats = self._rate(self.renders(doc))
        parts = {k: float(np.mean([f["distance"][k] for f in feats])) for k in feats[0]["distance"]} if feats else {}
        return Eval(totals, parts=parts), feats

    def evaluate(self, doc: dict, incumbent: Eval | None = None) -> Eval:
        """With an incumbent (complete, same seeds) the first seed is rendered
        alone; when it is worse than the incumbent's first seed by more than
        seed noise can explain (2 s.d. of paired differences) the others are
        skipped. Most trials of a search are such clear losses."""
        if incumbent is None or self.seeds == 1 or not incumbent.complete:
            return self.rate(doc)[0]
        head, _ = self._rate(self.renders(doc, 0, 1))
        delta = head[0] - incumbent.per_seed[0]
        if delta > 2.0 * math.sqrt(self._resid2):
            return Eval(head, incumbent.total + delta, complete=False)
        rest, _ = self._rate(self.renders(doc, 1))
        e = Eval(head + rest)
        d = np.array(e.per_seed) - np.array(incumbent.per_seed)
        if np.max(e.per_seed) < self.FAILED:
            self._n_resid = min(self._n_resid + 1, 50)
            self._resid2 += (float(np.var(d, ddof=1)) - self._resid2) / self._n_resid
        return e

    def at(self, seed_base: int, seeds: int | None = None) -> "Objective":
        """The same objective on other seeds (shares the reference analysis)."""
        o = object.__new__(Objective)
        o.__dict__.update(self.__dict__)
        o.seed_base, o.seeds = seed_base, max(1, int(seeds or self.seeds))
        return o


def spread(totals: list[float]) -> dict:
    """Score summary over seeds: mean of the per-seed scores, their s.d. and range."""
    v = np.array([score(t) for t in totals])
    return {"mean": round(float(v.mean()), 1), "sd": round(float(v.std(ddof=1)), 2) if len(v) > 1 else 0.0,
            "min": round(float(v.min()), 1), "max": round(float(v.max()), 1), "seeds": len(v),
            "mean_distance": round(float(np.mean(totals)), 4)}


def heldout_score(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", seeds: int = REPORT_SEEDS,
                  seed_base: int = REPORT_SEED_BASE) -> dict:
    """The score to report: seeds no optimiser has seen, mean and spread."""
    return spread(Objective(reference, binary, segment, seeds, seed_base).rate(doc)[0].per_seed)


# ---------------------------------------------------------------- engine features written by the fitters

def performance_support(binary: Path) -> dict:
    """Does this engine implement the two performance-variation fields of the
    document? {"variation": macro.variation, "jitter_ms": event.jitter_ms}.
    Decided by behaviour (does a new project seed change the render?), because
    older engines keep unknown fields silently."""
    def doc(macro_extra, event_extra):
        return {"format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0", "project_id": "probe",
                "name": "probe", "audio": {"sample_rate": SAMPLE_RATE, "output_channels": 1, "max_block_frames": 256}, "seed": 1,
                "nodes": [{"id": "hit", "type": "sf.excitation.impact", "node_version": 1, "enabled": True,
                           "parameters": {"noise_mix": 0.0, "bounces": 0}},
                          {"id": "out", "type": "sf.io.output", "node_version": 1, "enabled": True, "parameters": {"gain_db": 0.0}}],
                "connections": [{"from": {"node": "hit", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
                "macros": {"level": {"value": 0.5, "type": "float", "minimum": 0.0, "maximum": 1.0, **macro_extra}},
                "bindings": [{"source": "macros.level", "target": {"node": "out", "parameter": "gain_db"},
                              "transform": {"kind": "linear", "scale": 20.0, "offset": -10.0}}],
                "automation": [], "assets": [],
                "events": [{"frame": 4800, "target": {"node": "hit", "port": "trigger"}, "type": "trigger", "event_id": 1, **event_extra}],
                "render": {"mode": "fixed", "duration_frames": 9600}, "metadata": {}, "ui": {}}
    r = Renderer(binary)

    def varies(d):
        ys = r.render_seeds(d, 9600, 1, 3)
        return all(y is not None and np.any(y) for y in ys) and any(not np.array_equal(ys[0], y) for y in ys[1:])
    if varies(doc({}, {})):
        raise RuntimeError("probe graph is not deterministic across seeds; cannot detect engine support")
    return {"variation": varies(doc({"variation": 0.3}, {})), "jitter_ms": varies(doc({}, {"jitter_ms": 20.0}))}


# ============================================================================ search space

def macro_space(doc: dict, only: list[str] | None = None) -> list[dict]:
    space = []
    for mid, m in (doc.get("macros") or {}).items():
        m = m if isinstance(m, dict) else {"value": m}
        if m.get("type", "float") not in ("float", "int"):
            continue
        if only and mid not in only:
            continue
        lo, hi = float(m.get("minimum", 0.0)), float(m.get("maximum", 1.0))
        if hi <= lo:
            continue
        space.append({"id": mid, "label": m.get("label", mid), "lo": lo, "hi": hi,
                      "int": m.get("type") == "int", "start": float(m["value"])})
    return space


def registry(binary: Path) -> dict:
    nodes = json.loads(subprocess.run([str(binary), "nodes", "--json"], capture_output=True, text=True, encoding="utf-8").stdout)
    return {(n["type"], n["node_version"]): n for n in nodes}


def param_space(doc: dict, binary: Path, specs: list[str]) -> list[dict]:
    """Node parameters as search dimensions: "node.param" or "node.param=lo:hi".
    Ranges default to the registry's; log mapping when the registry says so;
    enums become categorical dimensions. Macro-bound parameters are rejected."""
    reg = registry(binary)
    bound = {(b["target"]["node"], b["target"]["parameter"]) for b in doc.get("bindings", [])}
    nodes = {n["id"]: n for n in doc["nodes"]}
    space = []
    for spec in specs:
        name, _, rng = spec.partition("=")
        node_id, _, pid = name.partition(".")
        node = nodes.get(node_id)
        if node is None:
            raise ValueError(f"unknown node in {spec!r}")
        desc = reg.get((node["type"], node.get("node_version", 1)))
        pd = next((p for p in (desc or {}).get("parameters", []) if p["id"] == pid), None)
        if pd is None:
            raise ValueError(f"unknown parameter in {spec!r}")
        if (node_id, pid) in bound:
            raise ValueError(f"{name} is driven by a macro; fit the macro instead")
        dim = {"id": name, "label": pd.get("label", pid), "node": node_id, "param": pid,
               "int": pd["type"] in ("int", "seed"), "log": pd.get("display_mapping") == "log"}
        if pd["type"] == "enum":
            dim.update(enum=pd["enum_values"], lo=0.0, hi=float(len(pd["enum_values"])), log=False)
            cur = node.get("parameters", {}).get(pid, pd["default"])
            dim["start"] = pd["enum_values"].index(cur) + 0.5
        else:
            lo, hi = float(pd["minimum"]), float(pd["maximum"])
            if rng:
                lo, hi = (float(v) for v in rng.split(":"))
            dim.update(lo=lo, hi=hi)
            dim["start"] = float(node.get("parameters", {}).get(pid, pd["default"]))
        space.append(dim)
    return space


def _value(dim: dict, u: float):
    u = min(max(float(u), 0.0), 1.0)
    if "enum" in dim:
        return dim["enum"][min(int(u * len(dim["enum"])), len(dim["enum"]) - 1)]
    if dim.get("log") and dim["lo"] > 0:
        v = dim["lo"] * (dim["hi"] / dim["lo"]) ** u
    else:
        v = dim["lo"] + u * (dim["hi"] - dim["lo"])
    return int(round(v)) if dim["int"] else round(v, 5)


def _unit(dim: dict, value: float) -> float:
    if "enum" in dim:
        return value / dim["hi"]
    if dim.get("log") and dim["lo"] > 0:
        return math.log(max(value, dim["lo"]) / dim["lo"]) / math.log(dim["hi"] / dim["lo"])
    return (value - dim["lo"]) / (dim["hi"] - dim["lo"])


def apply(doc: dict, space: list[dict], u: np.ndarray) -> dict:
    d = json.loads(json.dumps(doc))
    nodes = {n["id"]: n for n in d["nodes"]}
    for dim, ui in zip(space, np.clip(u, 0.0, 1.0)):
        v = _value(dim, ui)
        if "node" in dim:
            nodes[dim["node"]].setdefault("parameters", {})[dim["param"]] = v
            continue
        m = d["macros"][dim["id"]]
        if isinstance(m, dict):
            m["value"] = v
        else:
            d["macros"][dim["id"]] = v
    return d


# ============================================================================ fitting

def _evolve(evaluate, starts, budget: int, rng) -> None:
    """(1+8) evolution strategy with step-size adaptation from each start
    (Nelder-Mead stalls around 20 dimensions). `evaluate(u, incumbent)` gets
    the point it has to beat, so clear losers can be abandoned early."""
    for u0 in starts:
        best_u, best_f, sigma = u0.copy(), evaluate(u0), 0.15
        for _ in range(max(1, budget // 8)):
            trials = np.clip(best_u + sigma * rng.standard_normal((8, len(best_u))), 0.0, 1.0)
            scores = [evaluate(t, best_u) for t in trials]
            k = int(np.argmin(scores))
            if scores[k] < best_f:
                best_u, best_f, sigma = trials[k], scores[k], min(0.3, sigma * 1.15)
            else:
                sigma *= 0.8
            if sigma < 0.01:
                break


def _coordinate_search(evaluate, u0, budget: int) -> None:
    best, step = u0.copy(), 0.1
    for _ in range(max(1, budget // (2 * len(best)))):
        for i in range(len(best)):
            for sgn in (1, -1):
                trial = best.copy()
                trial[i] = np.clip(trial[i] + sgn * step, 0, 1)
                if evaluate(trial) < evaluate(best):
                    best = trial
        step *= 0.6


def fit(reference: np.ndarray, base: dict, binary: Path, *, macros: list[str] | None = None,
        params: list[str] | None = None, coarse: int = 48, refine_starts: int = 3, refine_evals: int = 60,
        seed: int = 7, top_k: int = 3, progress=None, segment: str = "all", seeds: int = TUNE_SEEDS,
        report_seeds: int = REPORT_SEEDS) -> dict:
    """Fits macros (all numeric ones unless `macros` lists ids; none when
    macros == []) and node parameters (`params`: "node.param[=lo:hi]").
    segment: "all" (whole trimmed recording) or "first" (first hit only).
    seed: of the search itself. seeds: how many project seeds the optimised
    distance is averaged over (coarse samples are screened on one).
    A candidate's `score` is measured on the tuning seeds and is optimistic;
    `heldout` (mean / sd over `report_seeds` unseen seeds) is the one to quote."""
    space = (macro_space(base, macros) if macros != [] else []) + param_space(base, binary, params or [])
    if not space:
        raise ValueError("nothing to fit: the project has no numeric macros and no parameters were given")
    objective = Objective(reference, binary, segment, seeds)
    screen = objective.at(objective.seed_base, 1)
    frames = len(objective.ref)
    cache: dict[tuple, dict] = {}
    started = time.time()

    def key_of(u: np.ndarray) -> tuple:
        return tuple(np.round(np.clip(np.asarray(u, dtype=float), 0.0, 1.0), 4))

    def evaluate(u: np.ndarray, incumbent: np.ndarray | None = None) -> float:
        key = key_of(u)
        known = cache.get(key)
        if known is None or (incumbent is None and not known["eval"].complete):
            best = cache.get(key_of(incumbent)) if incumbent is not None else None
            e = objective.evaluate(apply(base, space, np.array(key)), best["eval"] if best else None)
            cache[key] = {"u": np.array(key), "eval": e}
            if progress:
                progress(len(cache))
        return cache[key]["eval"].total

    rng = np.random.default_rng(seed)
    start = np.array([d["start"] / d["hi"] if "enum" in d else _unit(d, d["start"]) for d in space])
    start = np.clip(start, 0.0, 1.0)
    evaluate(start)
    # Stratified random sampling (Latin-hypercube style) of the macro space:
    # one seed for every sample, all seeds only for the most promising ones.
    strata = np.stack([rng.permutation(coarse) for _ in space], axis=1)
    rows = (strata + rng.random((coarse, len(space)))) / coarse
    if objective.seeds > 1:
        rough = [screen.evaluate(apply(base, space, r)).total for r in rows]
        rows = rows[np.argsort(rough)[: max(2 * refine_starts, coarse // 8)]]
    for row in rows:
        evaluate(row)

    def ranked() -> list[dict]:
        return sorted((e for e in cache.values() if e["eval"].complete), key=lambda e: e["eval"].total)

    starts = [e["u"] for e in ranked()[:refine_starts]]
    if len(space) > 6:
        _evolve(evaluate, starts, refine_evals, rng)
    else:
        try:
            from scipy.optimize import minimize  # noqa: PLC0415
        except ImportError:
            _coordinate_search(evaluate, starts[0], refine_evals)
        else:
            for u0 in starts:
                minimize(evaluate, u0, method="Nelder-Mead", options={"maxfev": refine_evals, "xatol": 1e-3, "fatol": 1e-4})

    # Distinct best candidates (skip near-duplicates in macro space).
    candidates, chosen = [], []
    report = objective.at(REPORT_SEED_BASE, report_seeds) if report_seeds > 0 else None
    for entry in ranked():
        if any(np.max(np.abs(entry["u"] - c)) < 0.08 for c in chosen):
            continue
        chosen.append(entry["u"])
        doc = apply(base, space, entry["u"])
        values = {d["id"]: _value(d, u) for d, u in zip(space, entry["u"])}
        e = entry["eval"]
        candidates.append({"values": values, "distance": {**{k: round(v, 4) for k, v in e.parts.items()}, "total": round(e.total, 4)},
                           "score": score(e.total), "document": doc,
                           **({"heldout": spread(report.rate(doc)[0].per_seed)} if report else {})})
        if len(candidates) >= top_k:
            break
    return {
        "candidates": candidates,
        "fitted": [{"id": d["id"], "label": d["label"]} for d in space],
        "reference": {"seconds": round(frames / SAMPLE_RATE, 3)},
        "baseline_score": score(cache[key_of(start)]["eval"].total),
        "seeds": {"tuned_on": objective.seeds, "reported_on": report_seeds},
        "evaluations": len(cache),
        "renders": objective.renderer.renders,
        "seconds": round(time.time() - started, 1),
    }


# ============================================================================ colour / stereo matching
#
# After a fit (or an analysis), two things are matched directly instead of
# searched for: the long-term spectrum (microphone, distance and room
# colouration) with an octave graphic EQ, and the stereo image with
# sf.utility.stereo_width. Both are measured on the reference and corrected
# iteratively from renders, so they work for any graph.

EQ_HZ = [31.5, 63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
EQ_NAMES = ["31", "63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]
THIRD_HZ = 50.0 * 2.0 ** ((np.arange(27) + 0.5) / 3.0)

# The colour EQ stands for the microphone, the distance and the room. Those
# cannot plausibly bend a spectrum by more than this; a larger correction
# means the physical model has the wrong spectrum, and should show up as a
# lower score instead of being painted over. The limit applies to the
# *combined* response of all EQ nodes, not to each slider (an octave band and
# the third-octave bands on top of it add up).
EQ_LIMIT_DB = 12.0
_EQ_NODES = {"sf.filter.graphic_eq": ([f"eq{n}_db" for n in EQ_NAMES], np.array(EQ_HZ, dtype=float), math.sqrt(2.0)),
             "sf.filter.third_octave_eq": ([f"band{k}_db" for k in range(1, 28)], THIRD_HZ, 4.318)}
# Band centres and three points between neighbours: opposite sliders can peak between the centres.
_EQ_PROBE = 31.5 * 2.0 ** (np.arange(0, int(12 * np.log2(0.45 * SAMPLE_RATE / 31.5)) + 1) / 12.0)


def _peaking_db(hz: np.ndarray, gains: np.ndarray, q: float, f: np.ndarray) -> np.ndarray:
    """Magnitude (dB) of a cascade of RBJ peaking biquads (as in graphic_eq.cpp)."""
    z = np.exp(-1j * 2 * np.pi * f / SAMPLE_RATE)
    total = np.zeros(len(f))
    for fc, g in zip(hz, gains):
        if abs(g) <= 1e-3 or fc >= 0.45 * SAMPLE_RATE:
            continue
        A, w = 10 ** (g / 40.0), 2 * np.pi * fc / SAMPLE_RATE
        al, c = math.sin(w) / (2 * q), math.cos(w)
        num = (1 + al * A) - 2 * c * z + (1 - al * A) * z ** 2
        den = (1 + al / A) - 2 * c * z + (1 - al / A) * z ** 2
        total += 20 * np.log10(np.abs(num / den))
    return total


def eq_response(doc: dict, f: np.ndarray = _EQ_PROBE) -> np.ndarray:
    """Combined gain (dB) of every EQ node of the document at frequencies f
    (the nodes' broadband output gains are not counted: they are level)."""
    total = np.zeros(len(f))
    for n in doc["nodes"]:
        if n["type"] in _EQ_NODES and n.get("enabled", True):
            names, hz, q = _EQ_NODES[n["type"]]
            total += _peaking_db(hz, np.array([float(n["parameters"].get(k, 0.0)) for k in names]), q, f)
    return total


def eq_usage(doc: dict, limit_db: float = EQ_LIMIT_DB) -> dict:
    """How hard the colour EQ works, i.e. how much of the spectrum the
    physical model does not explain. Reported with every fit."""
    r = eq_response(doc)
    return {"max_db": round(float(np.max(np.abs(r))), 1), "rms_db": round(float(np.sqrt(np.mean(r ** 2))), 1),
            "range_db": round(float(r.max() - r.min()), 1), "bands_near_limit": int(np.sum(np.abs(r) > limit_db - 0.5)),
            "limit_db": limit_db}


def limit_eq(doc: dict, limit_db: float = EQ_LIMIT_DB) -> dict:
    """The document with its combined EQ response held within +-limit_db:
    first the bands that exceed it are pulled back, then (skirts of
    neighbouring bands) the whole curve is scaled if needed."""
    if np.max(np.abs(eq_response(doc))) <= limit_db + 1e-6:
        return doc
    doc = json.loads(json.dumps(doc))
    eqs = [n for n in doc["nodes"] if n["type"] in _EQ_NODES and n.get("enabled", True)]
    eqs.sort(key=lambda n: n["type"] != "sf.filter.third_octave_eq")     # the finest node corrects first
    for _ in range(30):
        r = eq_response(doc)
        excess = r - np.clip(r, -limit_db, limit_db)
        if np.max(np.abs(excess)) <= 0.02:
            break
        names, hz, _q = _EQ_NODES[eqs[0]["type"]]
        pr = eqs[0]["parameters"]
        e = np.interp(np.log(hz), np.log(_EQ_PROBE), excess)
        for k, d in zip(names, e):
            if abs(d) > 1e-3:
                pr[k] = float(np.clip(pr.get(k, 0.0) - 0.7 * d, -limit_db, limit_db))
    peak = float(np.max(np.abs(eq_response(doc))))
    for _ in range(20):
        if peak <= limit_db + 1e-6:
            break
        for n in eqs:
            for k in _EQ_NODES[n["type"]][0]:
                n["parameters"][k] = float(n["parameters"].get(k, 0.0)) * min(0.999, limit_db / peak)
        peak = float(np.max(np.abs(eq_response(doc))))
    for n in eqs:
        for k in _EQ_NODES[n["type"]][0]:
            if k in n["parameters"]:
                n["parameters"][k] = math.trunc(n["parameters"][k] * 1000.0) / 1000.0
    return doc


def _mean_over(sounds: list, measure) -> np.ndarray | None:
    """Average of a dB-valued measurement over the renders of several seeds."""
    v = [measure(y) for y in sounds if y is not None and np.any(y)]
    return _mean_known(v) if v else None


def _mean_known(rows: list) -> np.ndarray:
    """Mean over rows, ignoring NaN entries (NaN where every row is NaN)."""
    a = np.array(rows, dtype=float)
    ok = ~np.isnan(a)
    n = ok.sum(axis=0)
    return np.where(n > 0, np.where(ok, a, 0.0).sum(axis=0) / np.maximum(n, 1), np.nan)


def octave_levels(x: np.ndarray, noise: np.ndarray | None = None) -> np.ndarray:
    """Long-term level (dB re total) of the 10 EQ octaves; bands where the
    recording is at its background are NaN (nothing to match there)."""
    m = x.mean(axis=1) if x.ndim == 2 else x
    bands = _band_frames(m)
    total = bands.sum(axis=0)
    out = np.full(len(EQ_HZ), np.nan)
    centers = _CENTERS
    for i, fc in enumerate(EQ_HZ):
        sel = (centers >= fc / math.sqrt(2)) & (centers < fc * math.sqrt(2))
        if not np.any(sel):
            continue
        e = total[sel].sum()
        if noise is not None and e < 4.0 * noise[sel].sum() * len(bands):
            continue
        out[i] = 10 * math.log10(e + 1e-30)
    ref = np.nanmax(out) if np.any(~np.isnan(out)) else 0.0
    out = out - ref
    out[out < FLOOR_DB] = np.nan
    return out


def _insert_eq(doc: dict) -> dict:
    """Adds an sf.filter.graphic_eq node "colour" in front of the stereo stage
    (or the output) unless the graph already has one."""
    doc = json.loads(json.dumps(doc))
    if any(n["id"] == "colour" for n in doc["nodes"]):
        return doc
    target = "stereo" if any(n["id"] == "stereo" for n in doc["nodes"]) else "out"
    feeding = [c for c in doc["connections"] if c["to"]["node"] == target]
    if not feeding:
        return doc
    params = {f"eq{n}_db": 0.0 for n in EQ_NAMES}
    params["gain_db"] = 0.0
    doc["nodes"].insert(len(doc["nodes"]) - 1, {"id": "colour", "type": "sf.filter.graphic_eq", "node_version": 1,
                                                "enabled": True, "parameters": params})
    for c in feeding:
        c["to"] = {"node": "colour", "port": "audio_in"}
    doc["connections"].append({"from": {"node": "colour", "port": "audio_out"}, "to": {"node": target, "port": "audio_in"}})
    return doc


def _node(doc: dict, node_id: str) -> dict | None:
    return next((n for n in doc["nodes"] if n["id"] == node_id), None)


def match_colour(doc: dict, objective: Objective, iterations: int = 4, limit_db: float = EQ_LIMIT_DB) -> dict:
    """Octave EQ that brings the renders' mean long-term spectrum onto the reference's."""
    doc = _insert_eq(doc)
    if _node(doc, "colour") is None:
        return doc
    target = octave_levels(objective.ref, objective.noise)
    for _ in range(iterations):
        cur = _mean_over(objective.renders(doc), octave_levels)
        if cur is None:
            break
        diff = target - cur
        ok = ~np.isnan(diff)
        if not np.any(ok):
            break
        diff = np.where(ok, diff - np.average(diff[ok], weights=10 ** (target[ok] / 10)), 0.0)
        eq = _node(doc, "colour")["parameters"]
        for name, d in zip(EQ_NAMES, diff):
            key = f"eq{name}_db"
            eq[key] = round(float(np.clip(eq[key] + 0.8 * d, -limit_db, limit_db)), 2)
        doc = limit_eq(doc, limit_db)
    return doc


def match_stereo(doc: dict, objective: Objective, iterations: int = 3) -> dict:
    """Width, high-frequency width and balance of the "stereo" node from the
    reference's side/mid ratios (as the metric measures them) and L/R levels."""
    st = _node(doc, "stereo")
    ref = objective.ref
    if st is None or ref.ndim != 2 or ref.shape[1] != 2:
        return doc
    doc = json.loads(json.dumps(doc))
    st = _node(doc, "stereo")["parameters"]
    st.setdefault("width", 0.3)
    st.setdefault("high_boost", 0.3)
    target = stereo_features(ref)

    def left_right_db(y):
        return np.array([10 * math.log10(max(np.mean(y[:, 0] ** 2), 1e-20) / max(np.mean(y[:, 1] ** 2), 1e-20))])
    rl = left_right_db(ref)[0]
    for _ in range(iterations):
        sounds = objective.renders(doc)
        cur = _mean_over(sounds, stereo_features)
        if cur is None:
            break
        w, b = max(st["width"], 0.02), st["high_boost"]
        lo = (1 - b / 2) * w * 10 ** ((np.mean(target[:2]) - np.mean(cur[:2])) / 20)
        hi = (1 + b) * w * 10 ** ((np.mean(target[2:]) - np.mean(cur[2:])) / 20)
        k = hi / max(lo, 1e-6)
        b = float(np.clip((k - 1) / (1 + k / 2), 0.0, 1.0))
        st["high_boost"] = round(b, 3)
        st["width"] = round(float(np.clip(lo / (1 - b / 2), 0.0, 2.0)), 3)
        yl = _mean_over(sounds, left_right_db)[0]
        bal = st.get("balance", 0.0)
        q = 10 ** ((rl - yl) / 20)             # >1: the reference is more to the left
        bal = float(np.clip(bal - 0.5 * math.log(q), -0.9, 0.9))
        st["balance"] = round(bal, 3)
    return doc


def finish(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", eq_limit_db: float = EQ_LIMIT_DB,
           seeds: int = TUNE_SEEDS) -> dict:
    """Colour + stereo matching of a fitted / analysed document. Returns the
    better of before / after with its (tuning-seed) score and EQ usage."""
    objective = Objective(reference, binary, segment, seeds)
    doc = limit_eq(doc, eq_limit_db)
    before = objective.evaluate(doc).total
    out = match_stereo(match_colour(doc, objective, limit_db=eq_limit_db), objective)
    after = objective.evaluate(out).total
    best, total = (out, after) if after <= before else (doc, before)
    return {"document": best, "score": score(total), "eq": eq_usage(best, eq_limit_db)}


# ============================================================================ residual band matching (P5)
#
# Physics nodes carry a noise continuum with per-octave level (noiseX_db),
# decay (noiseX_ms) and early transient (noiseX_early_db). After a fit, these
# are matched directly to the recording, octave by octave: early energy
# (first 25 ms), later energy (25-300 ms) and the band's decay time, all
# relative to each signal's own total. Each iteration is kept only if the
# overall distance improves.

RESID_HZ = [63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
RESID_NAMES = ["63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]


def band_profile(x: np.ndarray) -> dict:
    from scipy.signal import butter, sosfiltfilt  # noqa: PLC0415
    m = highpass(x.mean(axis=1) if x.ndim == 2 else x)
    hop = SAMPLE_RATE // 400                      # 2.5 ms
    e25, e300 = int(0.025 * SAMPLE_RATE), int(0.3 * SAMPLE_RATE)
    total = float(np.sum(m ** 2)) + 1e-30
    early, late, t60 = [], [], []
    for fc in RESID_HZ:
        hi = min(fc * math.sqrt(2), 0.47 * SAMPLE_RATE)
        if fc / math.sqrt(2) >= hi:
            early.append(np.nan), late.append(np.nan), t60.append(np.nan)
            continue
        sos = butter(3, [fc / math.sqrt(2), hi], btype="band", fs=SAMPLE_RATE, output="sos")
        b = sosfiltfilt(sos, m) ** 2
        early.append(10 * math.log10(b[:e25].sum() / total + 1e-30))
        late.append(10 * math.log10(b[e25:e300].sum() / total + 1e-30))
        n = len(b) // hop
        env = 10 * np.log10(b[: n * hop].reshape(n, hop).mean(axis=1) + 1e-30)
        k0 = int(np.argmax(env))
        rel = env[k0:] - env[k0]
        below = np.nonzero(rel < -30)[0]
        end = below[0] if len(below) else len(rel)
        if end >= 4:
            slope = np.polyfit(np.arange(end) * hop / SAMPLE_RATE, rel[:end], 1)[0]
            t60.append(-60.0 / slope if slope < -1e-3 else np.nan)
        else:
            t60.append(np.nan)
    return {"early": np.array(early), "late": np.array(late), "t60": np.array(t60)}


def match_bands(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", node_id: str = "object",
                iterations: int = 5, rate: float = 0.7, seeds: int = TUNE_SEEDS) -> dict:
    """Iterative per-octave matching of a physics node's noise continuum.
    Returns {"document", "score"} (the best seen, possibly unchanged)."""
    objective = Objective(reference, binary, segment, seeds)
    target = band_profile(objective.ref)

    def rate_doc(d):
        sounds = objective.renders(d)
        ok = [y for y in sounds if y is not None and np.any(y)]
        if len(ok) < len(sounds):
            return Objective.FAILED, None
        prof = [band_profile(y) for y in ok]
        return (float(np.mean(objective._rate(sounds)[0])),
                {"early": _mean_known([q["early"] for q in prof]), "late": _mean_known([q["late"] for q in prof]),
                 "t60": np.exp(_mean_known([np.log(q["t60"]) for q in prof]))})

    best_doc = json.loads(json.dumps(doc))
    best_total, y = rate_doc(best_doc)
    y_best = y
    cur = json.loads(json.dumps(best_doc))
    for _ in range(iterations):
        if y is None:
            break
        prof = y
        node = _node(cur, node_id)
        if node is None:
            break
        p = node["parameters"]
        if p.get("noise_early_db", -80.0) <= -79.0:
            p["noise_early_db"] = -20.0
        for i, nm in enumerate(RESID_NAMES):
            if np.isnan(target["late"][i]) or np.isnan(prof["late"][i]):
                continue
            de = target["early"][i] - prof["early"][i]
            dl = target["late"][i] - prof["late"][i]
            p[f"noise{nm}_db"] = round(float(np.clip(p.get(f"noise{nm}_db", -80.0) + rate * dl, -80, 20)), 2)
            p[f"noise{nm}_early_db"] = round(float(np.clip(p.get(f"noise{nm}_early_db", 0.0) + rate * (de - dl), -40, 40)), 2)
            tr, ts = target["t60"][i], prof["t60"][i]
            if np.isfinite(tr) and np.isfinite(ts) and tr > 0 and ts > 0:
                ms = p.get(f"noise{nm}_ms", 0.0) or ts * 1000.0
                p[f"noise{nm}_ms"] = round(float(np.clip(ms * (tr / ts) ** rate, 1.0, 5000.0)), 2)
        t_new, y_new = rate_doc(cur)
        if t_new < best_total:
            best_doc, best_total, y, y_best = json.loads(json.dumps(cur)), t_new, y_new, y_new
        else:
            cur = json.loads(json.dumps(best_doc))
            rate *= 0.5
            y = y_best
    return {"document": best_doc, "score": score(best_total)}


def third_profile(f: dict, floor: np.ndarray) -> dict:
    """Long-term level (dB re strongest band) and decay time (s) of every
    third-octave band, from the metric's own band frames."""
    p = np.maximum(f["band_power"], floor[None, :])
    spec = p.sum(axis=0)
    level = 10 * np.log10(spec / (spec.max() + 1e-30) + 1e-30)
    t60 = np.full(p.shape[1], np.nan)
    hop = FRAME / SAMPLE_RATE
    for b in range(p.shape[1]):
        env = 10 * np.log10(p[:, b] + 1e-30)
        k0 = int(np.argmax(env))
        rel = env[k0:] - env[k0]
        floor_db = 10 * np.log10(floor[b] + 1e-30) - env[k0]
        stop = min(-30.0, floor_db + 6.0)
        below = np.nonzero(rel < max(stop, -40.0))[0]
        end = below[0] if len(below) else len(rel)
        if end >= 3:
            slope = np.polyfit(np.arange(end) * hop, rel[:end], 1)[0]
            if slope < -1e-3:
                t60[b] = -60.0 / slope
    return {"level": level, "t60": t60}


def match_modes(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", node_id: str = "object",
                iterations: int = 6, rate: float = 0.7, seeds: int = TUNE_SEEDS) -> dict:
    """Per-mode level / T60 refinement of a table-based physics node: in every
    third-octave band, the long-term level and decay of the render are
    compared with the recording and the modes in that band corrected.
    Iterations are kept only when the overall distance improves."""
    objective = Objective(reference, binary, segment, seeds)
    ref_feat = objective.ref_feat

    def rate_doc(d):
        e, feats = objective.rate(d)
        return e.total, feats if len(feats) == objective.seeds else None

    best_doc = json.loads(json.dumps(doc))
    best_total, fb = rate_doc(best_doc)
    fb_best = fb
    cur = json.loads(json.dumps(best_doc))
    for _ in range(iterations):
        node = _node(cur, node_id)
        if fb is None or node is None or node["parameters"].get("source", "table") != "table":
            break
        floor = ref_feat["noise"]                  # a synthesis has no background of its own
        tr = third_profile(ref_feat, floor)
        profs = [third_profile(f, floor) for f in fb]
        ts = {"level": _mean_known([q["level"] for q in profs]), "t60": np.exp(_mean_known([np.log(q["t60"]) for q in profs]))}
        p = node["parameters"]
        pitch = p.get("pitch_scale", 1.0)
        for k in range(1, int(p.get("mode_count", 0)) + 1):
            f = p.get(f"mode{k}_hz", 0.0) * pitch
            b = int(np.digitize(f, BAND_EDGES)) - 1
            if b < 0 or b >= len(tr["level"]):
                continue
            dl = tr["level"][b] - ts["level"][b]
            p[f"mode{k}_db"] = round(float(np.clip(p.get(f"mode{k}_db", -20.0) + rate * dl, -80, 20)), 2)
            if np.isfinite(tr["t60"][b]) and np.isfinite(ts["t60"][b]):
                ratio = float(np.clip(tr["t60"][b] / ts["t60"][b], 0.25, 4.0))
                p[f"mode{k}_t60"] = round(float(np.clip(p.get(f"mode{k}_t60", 0.5) * ratio ** rate, 0.002, 30.0)), 4)
        t_new, fb_new = rate_doc(cur)
        if t_new < best_total:
            best_doc, best_total, fb, fb_best = json.loads(json.dumps(cur)), t_new, fb_new, fb_new
        else:
            cur = json.loads(json.dumps(best_doc))
            rate *= 0.5
            if rate < 0.1:
                break
            fb = fb_best
    return {"document": best_doc, "score": score(best_total)}


def match_third_octave(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", limit_db: float = EQ_LIMIT_DB,
                       iterations: int = 5, seeds: int = TUNE_SEEDS) -> dict:
    """Fine colour matching at the metric's own third-octave resolution with
    an sf.filter.third_octave_eq node ("colour3", after "colour"). Kept only
    when the overall distance improves; the combined EQ stays within limit_db."""
    objective = Objective(reference, binary, segment, seeds)
    ref_feat = objective.ref_feat
    doc = limit_eq(doc, limit_db)
    d = json.loads(json.dumps(doc))
    if _node(d, "colour3") is None:
        target = "stereo" if _node(d, "stereo") is not None else "out"
        feeding = [c for c in d["connections"] if c["to"]["node"] == target]
        if not feeding:
            return {"document": doc, "score": None, "eq": eq_usage(doc, limit_db)}
        params = {f"band{k}_db": 0.0 for k in range(1, 28)}
        params["gain_db"] = 0.0
        d["nodes"].insert(len(d["nodes"]) - 1, {"id": "colour3", "type": "sf.filter.third_octave_eq", "node_version": 1,
                                                "enabled": True, "parameters": params})
        for c in feeding:
            c["to"] = {"node": "colour3", "port": "audio_in"}
        d["connections"].append({"from": {"node": "colour3", "port": "audio_out"}, "to": {"node": target, "port": "audio_in"}})

    def rate_doc(x):
        e, feats = objective.rate(x)
        return e.total, feats if len(feats) == objective.seeds else None

    base_total, _ = rate_doc(doc)
    best = (base_total, doc)
    cur_total, fb = rate_doc(d)
    if cur_total < best[0]:
        best = (cur_total, d)
    for _ in range(iterations):
        if fb is None:
            break
        n = min(len(ref_feat["band_power"]), *(len(f["band_power"]) for f in fb))
        va = _view(ref_feat, ref_feat["noise"], n)
        diff = va["spectrum"] - np.mean([_view(f, ref_feat["noise"], n)["spectrum"] for f in fb], axis=0)
        ok = va["spectrum"] > -50.0
        if not np.any(ok):
            break
        diff = np.where(ok, diff - np.average(diff[ok], weights=10 ** (va["spectrum"][ok] / 10)), 0.0)
        d = json.loads(json.dumps(d))
        eq = _node(d, "colour3")["parameters"]
        for k in range(min(27, len(diff))):
            key = f"band{k + 1}_db"
            eq[key] = round(float(np.clip(eq[key] + 0.8 * diff[k], -limit_db, limit_db)), 2)
        d = limit_eq(d, limit_db)
        cur_total, fb = rate_doc(d)
        if cur_total < best[0]:
            best = (cur_total, d)
    return {"document": best[1], "score": score(best[0]), "eq": eq_usage(best[1], limit_db)}


# ============================================================================ polish
#
# Coordinate search directly on the metric over every fine parameter of a
# physics model: each mode's level and T60, each noise band's level / T60 /
# early offset, the third-octave colour bands and the global contact and
# damping parameters. Steps adapt (grow on success, halve on failure).
#
# This moves 60-350 parameters, so it is the stage that memorises a take most
# easily. Three guards: the distance is a mean over several seeds; every pass
# uses a fresh block of seeds (nothing can be gained by fitting particular
# noise); a change is kept only when the paired improvement is larger than its
# own standard error. The combined EQ stays within its limit throughout.

PERFORMANCE_PARAMS = ("velocity_jitter", "position_jitter", "contact_jitter", "mode_jitter_cents", "noise_jitter_db", "timing_jitter_ms",
                      "wobble_cents", "wobble_hz", "rate_wander")


def _polish_dims(doc: dict, reg: dict, tune_hz: bool = False) -> list[dict]:
    dims = []
    for node in doc["nodes"]:
        nid, p = node["id"], node.get("parameters", {})
        desc = reg.get((node["type"], node.get("node_version", 1))) or {}
        ranges = {q["id"]: (q.get("minimum"), q.get("maximum")) for q in desc.get("parameters", [])}

        def add(pid, kind, step):
            if pid in p and pid in ranges and isinstance(p[pid], (int, float)) and not isinstance(p[pid], bool):
                lo, hi = ranges[pid]
                dims.append({"node": nid, "param": pid, "kind": kind, "step": step, "lo": lo, "hi": hi})
        if node["type"].startswith("sf.physics."):
            if p.get("source", "table") == "table":
                for k in range(1, int(p.get("mode_count", 0)) + 1):
                    add(f"mode{k}_db", "add", 3.0)
                    add(f"mode{k}_t60", "mul", 1.3)
                    if tune_hz:
                        add(f"mode{k}_hz", "mul", 1.01)
            for nm in RESID_NAMES:
                if p.get(f"noise{nm}_db", -80.0) > -79.0:
                    add(f"noise{nm}_db", "add", 3.0)
                    add(f"noise{nm}_early_db", "add", 3.0)
                    if p.get(f"noise{nm}_ms", 0.0) > 0:
                        add(f"noise{nm}_ms", "mul", 1.3)
            for pid, kind, step in [("contact_ms", "mul", 1.3), ("click_db", "add", 3.0), ("noise_db", "add", 2.0),
                                    ("noise_decay_scale", "mul", 1.2), ("noise_early_db", "add", 3.0),
                                    ("noise_early_ms", "mul", 1.3), ("decay_scale", "mul", 1.1), ("tilt_db_oct", "add", 0.5),
                                    ("object_mass", "mul", 1.5), ("dissipation", "add", 0.2), ("contact_alpha", "add", 0.2),
                                    ("support_db", "add", 3.0), ("support_hz", "mul", 1.15), ("support_t60", "mul", 1.3),
                                    ("cluster_ms", "mul", 1.3), ("cluster_shape", "add", 0.2), ("glide_cents", "add", 15.0),
                                    ("speed_scale", "mul", 1.2), ("pressure_scale", "mul", 1.2), ("texture_depth", "mul", 1.5),
                                    ("grain_mm", "mul", 1.3), ("roughness", "add", 0.1), ("gain_db", "add", 2.0),
                                    ("restitution", "add", 0.05), ("gap_scale", "mul", 1.1)]:
                if pid != "gain_db" or nid != "object":   # the object's gain is redundant with the output level
                    add(pid, kind, step)
        elif node["type"] == "sf.resonator.modes":
            for k in range(1, int(p.get("mode_count", 0)) + 1):
                add(f"mode{k}_db", "add", 3.0)
                add(f"mode{k}_t60", "mul", 1.3)
            for pid, kind, step in [("tilt_db_oct", "add", 0.5), ("decay_scale", "mul", 1.1), ("glide_cents", "add", 15.0)]:
                add(pid, kind, step)
        elif node["type"] == "sf.filter.noise_bank":
            for nm in RESID_NAMES:
                if p.get(f"band{nm}_db", -80.0) > -79.0:
                    add(f"band{nm}_db", "add", 3.0)
                    add(f"band{nm}_ms", "mul", 1.3)
            add("level_db", "add", 2.0)
        elif node["type"] in ("sf.excitation.impact", "sf.excitation.periodic", "sf.excitation.friction"):
            for pid, kind, step in [("contact_ms", "mul", 1.3), ("brightness", "add", 0.1), ("noise_mix", "add", 0.1),
                                    ("restitution", "add", 0.05), ("bounce_gap_ms", "mul", 1.1), ("cluster_ms", "mul", 1.3),
                                    ("cluster_shape", "add", 0.2), ("jitter", "add", 0.1), ("accent_gain", "add", 0.05),
                                    ("speed", "add", 0.05), ("roughness", "add", 0.1), ("grain", "add", 0.1)]:
                add(pid, kind, step)
        elif node["type"] in ("sf.resonator.modal",):
            for pid, kind, step in [("fundamental_hz", "mul", 1.03), ("decay_s", "mul", 1.2), ("high_damping", "add", 0.1),
                                    ("mode_rolloff", "add", 0.2), ("inharmonicity", "add", 0.05)]:
                add(pid, kind, step)
        elif node["type"] == "sf.utility.mix" and node["id"] != "mix":
            add("gain_db", "add", 2.0)
        elif node["type"] == "sf.filter.svf":
            add("cutoff_hz", "mul", 1.15)
            add("resonance", "add", 0.2)
        elif node["type"] == "sf.filter.third_octave_eq":
            for k in range(1, 28):
                add(f"band{k}_db", "add", 2.0)
        elif node["type"] == "sf.effect.room":
            for pid, kind, step in [("decay_s", "mul", 1.2), ("mix", "add", 0.05), ("damping", "add", 0.1),
                                    ("size", "add", 0.1), ("early", "add", 0.1)]:
                add(pid, kind, step)
        elif node["type"] == "sf.utility.stereo_width":
            for pid in ("side_low_db", "side_lowmid_db", "side_highmid_db", "side_high_db"):
                p.setdefault(pid, 0.0)
            for pid, kind, step in [("width", "add", 0.05), ("high_boost", "add", 0.1), ("balance", "add", 0.05),
                                    ("side_low_db", "add", 2.0), ("side_lowmid_db", "add", 2.0),
                                    ("side_highmid_db", "add", 2.0), ("side_high_db", "add", 2.0)]:
                add(pid, kind, step)
    # Gesture: every automation point of a float parameter (speed / pressure
    # of a rub, velocity of each knock, a machine's load).
    for ti, track in enumerate(doc.get("automation", []) or []):
        node = next((n for n in doc["nodes"] if n["id"] == track["target"]["node"]), None)
        if node is None:
            continue
        desc = reg.get((node["type"], node.get("node_version", 1))) or {}
        pd = next((q for q in desc.get("parameters", []) if q["id"] == track["target"]["parameter"]), None)
        if pd is None or pd["type"] != "float":
            continue
        for pi, pt in enumerate(track.get("points", [])):
            dims.append({"auto": (ti, pi), "kind": "mul" if pt["value"] > 0 else "add",
                         "step": 1.25 if pt["value"] > 0 else 0.05 * (pd["maximum"] - pd["minimum"]),
                         "lo": pd["minimum"], "hi": pd["maximum"], "node": track["target"]["node"], "param": "@auto"})
    return dims


def polish(doc: dict, reference: np.ndarray, binary: Path, segment: str = "all", passes: int = 3,
           max_renders: int = 6000, log=None, tune_hz: bool = False, seeds: int = TUNE_SEEDS,
           eq_limit_db: float = EQ_LIMIT_DB, skip: tuple = PERFORMANCE_PARAMS) -> dict:
    """max_renders counts sounds (a full evaluation costs `seeds` of them).
    skip: parameters left alone; the hit-to-hit variation is calibrated
    separately (per_hit.py), a similarity to one take would shrink it to 0."""
    objective = Objective(reference, binary, segment, seeds)
    reg = registry(binary)
    best = limit_eq(json.loads(json.dumps(doc)), eq_limit_db)
    bound = {(b["target"]["node"], b["target"]["parameter"]) for b in best.get("bindings", [])}
    dims = [d for d in _polish_dims(best, reg, tune_hz) if (d["node"], d["param"]) not in bound and d["param"] not in skip]
    eq_nodes = {n["id"] for n in best["nodes"] if n["type"] in _EQ_NODES}
    nodes = lambda d: {n["id"]: n for n in d["nodes"]}  # noqa: E731
    renderer = objective.renderer
    done = 0
    for index in range(passes):
        stage = objective.at(TUNE_SEED_BASE + (index + 1) * 1000)     # fresh seeds for every pass
        cur = stage.evaluate(best)
        improved = 0
        for dim in dims:
            if renderer.renders >= max_renders:
                break
            for sign in (1, -1):
                trial = json.loads(json.dumps(best))
                if "auto" in dim:
                    ti, pi = dim["auto"]
                    p, key = trial["automation"][ti]["points"][pi], "value"
                else:
                    p, key = nodes(trial)[dim["node"]]["parameters"], dim["param"]
                v = p[key]
                nv = v + sign * dim["step"] if dim["kind"] == "add" else v * dim["step"] ** sign
                lo, hi = dim["lo"], dim["hi"]
                nv = float(np.clip(nv, lo if lo is not None else -1e9, hi if hi is not None else 1e9))
                if isinstance(v, int) and not isinstance(v, bool):
                    continue
                if abs(nv - v) < 1e-9:
                    continue
                p[key] = round(nv, 6)
                if dim["node"] in eq_nodes and np.max(np.abs(eq_response(trial))) > eq_limit_db + 1e-6:
                    continue
                e = stage.evaluate(trial, cur)
                gain = np.array(cur.per_seed) - np.array(e.per_seed) if e.complete else np.array([-1.0])
                noise = float(gain.std(ddof=1)) / math.sqrt(len(gain)) if len(gain) > 1 else 0.0
                if gain.mean() > max(1e-5, noise):
                    best, cur = trial, e
                    dim["step"] = dim["step"] * 1.5 if dim["kind"] == "add" else dim["step"] ** 1.5
                    improved += 1
                    break
            else:
                dim["step"] = dim["step"] * 0.5 if dim["kind"] == "add" else dim["step"] ** 0.5
        done += 1
        if log:
            log(f"  polish pass {done}: score {score(cur.total)} on its own seeds ({improved} improvements, "
                f"{renderer.renders} renders, EQ max {eq_usage(best)['max_db']} dB)")
        if improved == 0 or renderer.renders >= max_renders:
            break
    total = objective.evaluate(best).total
    return {"document": best, "score": score(total), "eq": eq_usage(best, eq_limit_db), "renders": renderer.renders,
            "parameters": len(dims)}


def fit_wav_bytes(data: bytes, base: dict, binary: Path, stereo: bool = True, **kw) -> dict:
    x, rate = read_wav_bytes(data, mono=not stereo)
    return fit(resample(x, rate), base, binary, **kw)


def fit_base64(b64: str, base: dict, binary: Path, **kw) -> dict:
    """Helper for the studio server (base64 upload)."""
    return fit_wav_bytes(base64.b64decode(b64), base, binary, **kw)


def main() -> int:
    ap = argparse.ArgumentParser(description="Fit a SonoForge project's macros to a reference recording")
    ap.add_argument("reference", help="reference WAV file")
    ap.add_argument("--base", default=str(ROOT / "presets/material_impact.sfgraph.json"))
    ap.add_argument("--macros", nargs="*", help="only fit these macro ids (none: pass --macros with no ids)")
    ap.add_argument("--params", nargs="*", default=[], help='node parameters to fit, e.g. obj.decay_s obj.fundamental_hz=100:4000')
    ap.add_argument("--evals", type=int, default=48, help="coarse samples (refinement scales with it)")
    ap.add_argument("--segment", choices=["all", "first"], default="all", help="fit the whole file or the first hit")
    ap.add_argument("--seeds", type=int, default=TUNE_SEEDS, help="project seeds the optimised distance is averaged over")
    ap.add_argument("--binary", default=None, help="engine executable (default: build/release, then build/)")
    ap.add_argument("-o", "--output", help="write the best candidate project here")
    ap.add_argument("--json", action="store_true", help="print the full report as JSON")
    args = ap.parse_args()
    base = json.loads(Path(args.base).read_text(encoding="utf-8"))
    result = fit_wav_bytes(Path(args.reference).read_bytes(), base, find_binary(args.binary), macros=args.macros,
                           params=args.params, coarse=args.evals, refine_evals=max(60, args.evals),
                           segment=args.segment, seeds=args.seeds, progress=lambda n: print(f"\r{n} evaluations", end="", file=sys.stderr))
    print(file=sys.stderr)
    if args.output:
        best = result["candidates"][0]["document"]
        best["metadata"] = {**best.get("metadata", {}), "fitted_from": Path(args.reference).name,
                            "fit_score": result["candidates"][0]["heldout"]["mean"]}
        Path(args.output).write_text(json.dumps(best, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps({k: v for k, v in result.items()}, ensure_ascii=False, default=str, indent=2))
    else:
        print(f"baseline score {result['baseline_score']}, {result['evaluations']} evaluations in {result['seconds']} s")
        for i, c in enumerate(result["candidates"], 1):
            h = c["heldout"]
            print(f"#{i} held-out score {h['mean']:5.1f} +- {h['sd']:.1f} ({h['seeds']} seeds; tuning seeds {c['score']:.1f})  " + "  ".join(f"{k}={v}" for k, v in c["values"].items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
