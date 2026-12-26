#!/usr/bin/env python3
"""Analysis / resynthesis: measure an object's modes and contact noise from a
recording and build an editable Sound Graph that reproduces it.

  hits      onset detection -> bounces, first gap, restitution
  modes     prominent spectral peaks of the first hit; per peak: frequency
            (parabolic interpolation on a zero-padded FFT), T60 (slope of its
            STFT track), initial level (extrapolated back to the onset, corrected
            for the contact pulse spectrum)
  noise     octave-band energy with the mode bins masked out: initial level + T60
  graph     impact (short pulse) -> sf.resonator.modes + sf.filter.noise_bank
            -> mix -> sf.effect.room -> stereo -> out, with size / damping /
            energy / room macros so the result stays editable

`refine()` then fine-tunes the few global parameters (levels, tilt, room) with
fit_reference against the same recording.

CLI: python3 python/optimization/analyze_modes.py ref.wav -o object.json [--name my_object] [--refine]
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_reference as fr  # noqa: E402

SR = fr.SAMPLE_RATE
MAX_MODES = 24
BAND_HZ = [63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
BAND_NAMES = ["63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]
CONTACT_MS = 0.1


def _stft(x: np.ndarray, n: int, hop: int) -> np.ndarray:
    if len(x) < n:
        x = np.pad(x, (0, n - len(x)))
    frames = 1 + (len(x) - n) // hop
    idx = np.arange(n)[None, :] + hop * np.arange(frames)[:, None]
    return np.abs(np.fft.rfft(x[idx] * np.hanning(n), axis=1))


def _pulse_gain(f: np.ndarray, contact_ms: float = CONTACT_MS) -> np.ndarray:
    """|spectrum| of the unit-area half-sine contact pulse (1 at DC)."""
    t = contact_ms / 1000.0
    u = 2.0 * f * t
    with np.errstate(divide="ignore", invalid="ignore"):
        g = np.abs(np.cos(np.pi * f * t) / (1.0 - u * u))
    g[np.abs(1.0 - u * u) < 1e-6] = np.pi / 4.0
    return np.maximum(g, 1e-3)


def _band_energy(spec: np.ndarray, freqs: np.ndarray, keep: np.ndarray, length: int) -> tuple[np.ndarray, float]:
    """Time signal of the selected FFT bins of the whole hit, and its energy (x^2 * dt)."""
    y = np.fft.irfft(np.where(keep, spec, 0.0), length)
    return y, float(np.sum(y * y) / SR)


def _initial_amplitude(energy: float, t60: float, duration: float, sinusoid: bool) -> float:
    """Initial amplitude of A*exp(-a t) (a = ln(1000)/T60) from its energy over
    [0, duration]: E = A^2 (1 - e^{-2aT}) / (2a) for an envelope (noise rms), and
    half that for a sinusoid (mean of sin^2 = 1/2)."""
    a = 6.907755278982137 / max(t60, 1e-4)
    frac = 1.0 - math.exp(-2.0 * a * duration)
    e = energy * (2.0 if sinusoid else 1.0)
    return math.sqrt(max(e, 0.0) * 2.0 * a / max(frac, 1e-9))


def _decay_t60(track_db: np.ndarray, hop_s: float, span_db: float = 40.0) -> float:
    """T60 from the slope of a dB track after its maximum (until span_db down)."""
    i0 = int(np.argmax(track_db))
    seg = track_db[i0:] - track_db[i0]
    stop = np.nonzero(seg < -span_db)[0]
    seg = seg[: stop[0]] if len(stop) else seg
    if len(seg) < 3:
        return max(0.003, 3 * hop_s)  # gone within a couple of frames
    t = np.arange(len(seg)) * hop_s
    slope = np.polyfit(t, seg, 1)[0]
    return float(np.clip(-60.0 / slope, 0.003, 30.0)) if slope < 0 else 30.0


def analyze_hits(x: np.ndarray) -> dict:
    on = fr.onsets(x)
    # Contact strength from the differentiated signal (the previous hit's ring
    # inflates raw-waveform peaks); 1 ms window right at each onset.
    d = np.abs(np.diff(x, prepend=x[:1]))
    win = SR // 1000
    peaks = [float(np.max(d[o:o + win])) for o in on]
    strengths = [p / max(max(peaks), 1e-12) for p in peaks]
    bounces = min(4, len(on) - 1)
    if bounces <= 0:
        return {"onsets": on, "strengths": strengths, "bounces": 0, "gap_ms": 60.0, "restitution": 0.45}
    gap = (on[1] - on[0]) / SR * 1000.0
    ratio = float(np.clip(peaks[1] / max(peaks[0], 1e-9), 0.05, 0.95))
    return {"onsets": on, "strengths": strengths, "bounces": bounces, "gap_ms": float(np.clip(gap, 5, 400)),
            "restitution": ratio}


def analyze_touches(x: np.ndarray, rise_db: float = 6.0, floor_db: float = 26.0, gap_ms: float = 20.0) -> dict:
    """Every separate touch of a set-down gesture (an edge lands, the object
    tips, slides, settles): {"onsets", "strengths"}. onsets() looks for clear
    single hits; it needs 9 dB of rise and 50 ms of distance, takes a file
    that starts in noise for a hit and then misses a real one just after it.

    High-emphasised energy in 4 ms windows; a touch is a rise of rise_db over
    the quietest window of the 12 ms before it. The strength is the
    amplitude of the energy that arrives within 12 ms on top of the ring that
    was already there."""
    d = np.diff(x, prepend=x[:1]) if len(x) else x
    hop, w = SR // 1000, 4                                   # 1 ms steps
    n = len(d) // hop
    if n < 20:
        return {"onsets": [0], "strengths": [1.0]}
    p = np.mean(d[: n * hop].reshape(n, hop) ** 2, axis=1) + 1e-16
    e = np.convolve(p, np.ones(w) / w)[w - 1:][: n]          # window [i, i + w)
    db = 10 * np.log10(e)
    top, found = db.max(), []
    for i in range(n):
        before = db[max(0, i - 12):max(1, i - w + 1)]
        ref = before.min() if i > w else -160.0
        peak = db[i:i + 12].max()
        if peak > top - floor_db and db[i] - ref > rise_db and (not found or i - found[-1][0] >= gap_ms):
            fresh = max(e[i:i + 12].max() - 10 ** (np.median(before) / 10) if i > w else e[i:i + 12].max(), 0.0)
            seg = np.abs(d[max(0, i * hop):(i + w + 2) * hop])
            found.append((i, i * hop + int(np.argmax(seg > 0.25 * seg.max())), math.sqrt(fresh)))
    if not found:
        return {"onsets": [int(np.argmax(np.abs(d)))], "strengths": [1.0]}
    m = max(f[2] for f in found)
    found = [f for f in found if f[2] > m * 10 ** (-floor_db / 20)]
    return {"onsets": [f[1] for f in found], "strengths": [f[2] / m for f in found]}


def _high_env(x: np.ndarray, hz: float, ms: int = 5) -> np.ndarray:
    """rms above hz in windows of ms milliseconds."""
    X = np.fft.rfft(x)
    f = np.fft.rfftfreq(len(x), 1 / SR)
    y = np.fft.irfft(X / (1 + (hz / np.maximum(f, 1e-3)) ** 8), len(x))
    h = ms * SR // 1000
    n = len(y) // h
    return np.sqrt(np.mean(y[: n * h].reshape(n, h) ** 2, axis=1))


def opening_touch(mono: np.ndarray, hz: float = 4000.0, within_s: float = 0.12) -> int | None:
    """Many continuous sounds open with a separate knock: a switch clicks, a
    chair leg lets go. The sample where it starts, or None: a peak above hz
    within the first within_s that stands 12 dB over the typical level there."""
    e = _high_env(mono, hz)
    k = int(within_s / 0.005)
    if len(e) < 3 * k:
        return None
    j = int(np.argmax(e[:k]))
    rest = np.percentile(e[k:], 75)
    if e[j] < 4.0 * rest:
        return None
    a = max(0, (j - 1) * SR // 200)
    d = np.abs(np.diff(mono[a:a + 2 * SR // 100], prepend=mono[a]))
    return a + int(np.argmax(d > 0.25 * d.max()))


def stroke_timing(mono: np.ndarray, lo_s: float = 0.1, hi_s: float = 1.6, hz: float = 4000.0) -> dict | None:
    """Strokes of a mechanism from its ticks above hz: {"period", "phase"
    (time of the first stroke modulo the period), "first" (when ticking starts)} in
    seconds, or None without a clear beat. The broadband envelope (_period)
    also follows the motor load and easily lands on twice the period; here the
    shortest peak with 80 % of the best one's correlation wins."""
    skip = 80                                                 # 0.4 s: the start has its own touch
    raw = _high_env(mono, hz)
    e = np.minimum(raw[skip:], np.percentile(raw[skip:], 97)) if len(raw) > 2 * skip else raw[:0]
    if len(e) < 200:
        return None
    e = np.convolve(e, np.ones(7) / 7, mode="same")
    e = e - e.mean()
    n = len(e)
    ac = np.correlate(e, e, "full")[n - 1:]
    ac = ac / (ac[0] + 1e-30) * n / np.arange(n, 0, -1)
    top = min(int(hi_s / 0.005), n // 2)
    peaks = [k for k in range(int(lo_s / 0.005), top) if ac[k] == ac[max(0, k - 10):k + 11].max()]
    if not peaks or max(ac[k] for k in peaks) < 0.3:
        return None
    k = min(k for k in peaks if ac[k] >= 0.8 * max(ac[q] for q in peaks))
    # Refine on the last multiple that still correlates.
    period, m = float(k), 2
    while round(m * period) + 3 < n // 2:
        c = round(m * period)
        q = c - 3 + int(np.argmax(ac[c - 3:c + 4]))
        if ac[q] < 0.6 * ac[k]:
            break
        period, m = q / m, m + 1
    t = np.arange(n)
    fold = [float(np.mean(e[np.abs((t - ph + period / 2) % period - period / 2) < 2.0])) for ph in range(int(period))]
    phase = (int(np.argmax(fold)) + skip) % period * 0.005
    loud = np.percentile(raw[skip:], 97)
    first = next((i for i in range(20, len(raw)) if raw[i] > 0.3 * loud and raw[i] > 2.0 * np.median(raw[max(0, i - 12):i])), skip)
    return {"period": round(period * 0.005, 4), "phase": round(phase, 4), "first": round(first * 0.005, 3)}


def bounce_like(hits: dict) -> bool:
    """True when the hits look like free rebounds: each weaker than the one
    before and gaps shrinking. Otherwise (a light touch before the real
    set-down, a hand adjusting the object) the hits are kept as an explicit
    event sequence."""
    on, st = hits["onsets"], hits["strengths"]
    if len(on) < 2:
        return True
    gaps = np.diff(on)
    return all(st[k + 1] <= st[k] * 1.1 for k in range(len(st) - 1)) and all(
        gaps[k + 1] <= gaps[k] * 1.2 for k in range(len(gaps) - 1))


def as_event_sequence(doc: dict, hits: dict, max_events: int = 8) -> dict:
    """Replaces the bounce model with one trigger per measured hit; each hit's
    strength becomes a step automation of impact.energy (read at trigger time)."""
    doc = json.loads(json.dumps(doc))
    impact = next(n for n in doc["nodes"] if n["id"] == "impact")
    impact["parameters"]["bounces"] = 0
    on, st = hits["onsets"][:max_events], hits["strengths"][:max_events]
    t0 = on[0]
    frames = [int(o - t0) for o in on]
    doc["events"] = [{"frame": f, "target": {"node": "impact", "port": "trigger"}, "type": "trigger", "event_id": i + 1}
                     for i, f in enumerate(frames)]
    points, last = [], -1
    for f, s in zip(frames, st):
        at = max(last + 1, (f // 32) * 32 - 32 if f >= 32 else 0)  # applied on the 32-frame grid before the hit
        points.append({"frame": at, "value": round(float(np.clip(s, 0.02, 1.0)), 4)})
        last = at
    doc["automation"] = [{"target": {"node": "impact", "parameter": "energy"}, "interpolation": "step", "points": points}]
    doc["bindings"] = [b for b in doc["bindings"] if b["target"] != {"node": "impact", "parameter": "energy"}]
    doc["macros"].pop("impact_energy", None)
    doc["metadata"].setdefault("analysis", {})["events"] = len(frames)
    return doc


def _window_for(length: int, longest: int = 4096) -> tuple[int, int]:
    """Analysis window that still gives >= ~8 frames on short hits."""
    n = longest
    while n > 512 and length < 3 * n:
        n //= 2
    return n, n // 16


def analyze_modes(hit: np.ndarray, max_modes: int = MAX_MODES, prominence_db: float = 8.0, floor_db: float = 50.0) -> list[dict]:
    n, hop = _window_for(len(hit))
    M = _stft(hit, n, hop)
    freqs = np.fft.rfftfreq(n, 1 / SR)
    hold = 20 * np.log10(M.max(axis=0) + 1e-12)
    floor = hold.max() - floor_db
    # Local maxima with >= 8 dB prominence against the local median.
    cand = []
    for k in range(3, len(hold) - 3):
        f = freqs[k]
        if f < 40 or f > 20000 or hold[k] < floor:
            continue
        if hold[k] < hold[k - 1] or hold[k] < hold[k + 1] or hold[k] < hold[k - 2] or hold[k] < hold[k + 2]:
            continue
        w = max(6, k // 40)
        if hold[k] - np.median(hold[max(0, k - w):k + w + 1]) < prominence_db:
            continue
        cand.append(k)
    cand = sorted(cand, key=lambda k: hold[k], reverse=True)[:max_modes]

    # Precise frequency from a long zero-padded FFT of the first 0.25 s.
    m = min(len(hit), SR // 4)
    big = 1 << 17
    fine = np.abs(np.fft.rfft(hit[:m] * np.hanning(m), big))
    fine_f = np.fft.rfftfreq(big, 1 / SR)
    modes = []
    whole = np.fft.rfft(hit)
    whole_f = np.fft.rfftfreq(len(hit), 1 / SR)
    duration = len(hit) / SR
    for k in cand:
        j = int(np.argmin(np.abs(fine_f - freqs[k])))
        lo, hi = max(1, j - big // n * 2), min(len(fine) - 2, j + big // n * 2)
        j = lo + int(np.argmax(fine[lo:hi]))
        a, b, c = (20 * np.log10(fine[j + d] + 1e-12) for d in (-1, 0, 1))
        p = 0.5 * (a - c) / (a - 2 * b + c) if (a - 2 * b + c) != 0 else 0.0
        f = float(fine_f[j] + p * (fine_f[1] - fine_f[0]))
        track = 20 * np.log10(M[:, max(0, k - 1):k + 2].max(axis=1) + 1e-12)
        t60 = _decay_t60(track, hop / SR)
        # Energy in a narrow band around the peak -> initial amplitude.
        half_bw = max(3.0, f / 150.0, 2.0 * SR / len(hit))
        _, energy = _band_energy(whole, whole_f, np.abs(whole_f - f) <= half_bw, len(hit))
        amp0 = _initial_amplitude(energy, t60, duration, sinusoid=True)
        amp0 /= float(_pulse_gain(np.array([f]))[0])  # the contact pulse filters the modes
        modes.append({"hz": round(f, 2), "t60": round(t60, 4), "db": round(20 * math.log10(max(amp0, 1e-6)), 2)})
    return sorted(modes, key=lambda m: m["hz"])


def analyze_noise(hit: np.ndarray, modes: list[dict]) -> list[dict]:
    """Per octave band, with the mode peaks masked out of each STFT frame (the
    Hann main lobe is +-2 bins): T60 from the band envelope slope, initial rms
    from the band's total energy (sum of frame mean-squares x hop). The noise
    bank is driven by the pulse *area*, so no pulse-spectrum compensation."""
    n, hop = _window_for(len(hit), 1024)
    M = _stft(hit, n, hop)
    freqs = np.fft.rfftfreq(n, 1 / SR)
    mask = np.ones(len(freqs), bool)
    for m in modes:
        k = int(round(m["hz"] / (SR / n)))
        mask[max(0, k - 2):k + 3] = False
    wsq = (np.hanning(n) ** 2).sum()
    duration = len(hit) / SR
    bands = []
    for fc in BAND_HZ:
        sel = (freqs >= fc / math.sqrt(2)) & (freqs < fc * math.sqrt(2)) & (freqs < 0.45 * SR)
        keep = sel & mask
        if not np.any(keep):
            bands.append({"db": -80.0, "ms": 40.0})
            continue
        power = (M[:, keep] ** 2).sum(axis=1) * (sel.sum() / keep.sum())
        mean_square = 2.0 * power / (n * wsq)               # band signal x^2 averaged over each frame
        track = 10 * np.log10(mean_square + 1e-24)
        t60 = _decay_t60(track, hop / SR, span_db=30.0)
        energy = float(mean_square.sum() * hop / SR)
        a0 = _initial_amplitude(energy, t60, duration, sinusoid=False)
        bands.append({"db": float(np.clip(20 * math.log10(max(a0, 1e-6)), -80, 20)), "ms": float(np.clip(t60 * 1000, 1, 5000))})
    return bands


# ---------------------------------------------------------------- panels: statistical dense modes
#
# A door, a table top or a crate has far more modes than a knock lets anyone
# resolve one by one: a table of "detected peaks" ends up with none, or with
# one or two, and the object has no body. Its modes are known statistically
# instead. For a thin plate (area A, perimeter P, thickness h) bending waves
# obey  w = kappa k^2  with
#     kappa = sqrt(D / (rho h)) = c_L h / sqrt(12),   c_L = sqrt(E / (rho (1 - nu^2)))
# and a simply supported edge gives the same wavenumbers as a fixed membrane,
# so Weyl's law for the number of modes below f is
#     N(f) = A k^2 / (4 pi) - P k / (4 pi) + 1/4,   k = sqrt(2 pi f / kappa)
# i.e. a constant modal density  n = A / (2 kappa) = sqrt(3) A / (c_L h)  minus
# the edge term (Leissa, Vibration of Plates; Cremer & Heckl, Structure-Borne
# Sound). Neighbouring modes of a real plate repel each other: spacings follow
# the Wigner surmise  p(s) = (pi/2) s exp(-pi s^2 / 4)  with mean 1.

MATERIALS = {   # E (Pa), density (kg/m3), Poisson ratio; wood: geometric mean of the two grain directions
    "wood": (4.0e9, 600.0, 0.3), "steel": (2.0e11, 7850.0, 0.3), "aluminium": (7.0e10, 2700.0, 0.33),
    "glass": (7.0e10, 2500.0, 0.22), "stone": (5.0e10, 2600.0, 0.25), "plastic": (2.5e9, 1200.0, 0.38),
}
PANELS = {      # typical (length m, width m, thickness m) of the vibrating panel
    ("door", "wood"): (2.0, 0.8, 0.035), ("door", "steel"): (2.0, 0.9, 0.0015),
    ("table", "wood"): (1.2, 0.7, 0.025), ("crate", "wood"): (0.5, 0.4, 0.012), ("wall", "wood"): (2.4, 0.6, 0.015),
    ("door", "glass"): (2.0, 0.8, 0.008),
}
MAX_PANEL_MODES = 64    # size of the engine's mode table


def plate_kappa(thickness: float, material: str) -> float:
    e, rho, nu = MATERIALS[material]
    return math.sqrt(e / (rho * (1.0 - nu * nu))) * thickness / math.sqrt(12.0)


def plate_mode_count(f, length: float, width: float, kappa: float):
    """Weyl estimate of the number of modes below f (Hz)."""
    k = np.sqrt(2.0 * np.pi * np.asarray(f, dtype=float) / kappa)
    return length * width * k ** 2 / (4 * np.pi) - 2 * (length + width) * k / (4 * np.pi) + 0.25


def plate_frequencies(length: float, width: float, kappa: float, f_max: float, rng) -> np.ndarray:
    """A random plate with the Weyl mode count and Wigner-distributed spacings."""
    area, per = length * width, 2 * (length + width)
    total = int(max(1.0, float(plate_mode_count(f_max, length, width, kappa)))) + 8
    spacing = np.sqrt(-4.0 / np.pi * np.log(1.0 - rng.random(total)))      # inverse c.d.f. of the Wigner surmise
    n = np.cumsum(spacing) - 0.5 * spacing[0] + 0.25                       # N at every mode (staircase centred on Weyl)
    k = (per + np.sqrt(per ** 2 + 16.0 * np.pi * area * np.maximum(n - 0.25, 0.0))) / (2.0 * area)
    f = kappa * k ** 2 / (2.0 * np.pi)
    return f[f <= f_max]


def damping_law(bands: list[dict]) -> tuple[float, float]:
    """T60(f) = t0 (f / 1 kHz)^p through the octave-band decay times, weighted
    by band energy (the form the engine's own damping law uses)."""
    pts = [(math.log(fc / 1000.0), math.log(max(b["ms"], 3.0) / 1000.0), 10 ** (b["db"] / 20.0))
           for fc, b in zip(BAND_HZ, bands) if b["db"] > -79.0 and fc <= 8000]
    if not pts:
        return 0.2, -0.5
    x, y, w = (np.array(v) for v in zip(*pts))
    w = w / w.sum()
    mx, my = (w * x).sum(), (w * y).sum()
    var = (w * (x - mx) ** 2).sum()
    p = float(np.clip((w * (x - mx) * (y - my)).sum() / var, -1.5, 0.3)) if var > 1e-6 else -0.5
    return float(np.exp(my - p * mx)), p


def panel_evidence(mono: np.ndarray, modes: list[dict]) -> dict:
    """Is this hit on a panel whose modes cannot be resolved individually?
    Yes when most of the energy lies outside the detected peaks (`tonal` is the
    share inside them), and it lies low, where a body and not the contact noise
    radiates (stone, ceramics and blades put theirs above 2 kHz)."""
    n, hop = 2048, 512
    power = (_stft(mono, n, hop) ** 2).sum(axis=0)
    freqs = np.fft.rfftfreq(n, 1 / SR)
    power[freqs < 40] = 0.0
    mask = np.zeros(len(freqs), bool)
    for m in modes:
        k = int(round(m["hz"] / (SR / n)))
        mask[max(0, k - 2):k + 3] = True
    total = power.sum() + 1e-30
    cum = np.cumsum(power) / total
    f50, f90 = float(freqs[np.searchsorted(cum, 0.5)]), float(freqs[min(len(freqs) - 1, np.searchsorted(cum, 0.9))])
    tonal = float(power[mask].sum() / total)
    return {"tonal": round(tonal, 3), "f50_hz": round(f50), "f90_hz": round(f90), "resolved_modes": len(modes),
            "dense": bool(tonal < 0.6 and f50 < 800.0 and f90 < 2000.0)}


def panel_modes(bands: list[dict], length: float, width: float, thickness: float, material: str, seed: int = 1,
                max_modes: int = MAX_PANEL_MODES, f_max: float | None = None) -> list[dict]:
    """Mode table of a random panel that carries the measured octave-band
    energies (`bands`: analyze_noise with no mode masked out) and decays with
    the fitted damping law.

    Every octave's initial mean square a0^2 is shared by its modes
    (sum A_k^2 / 2 = a0^2). The amplitudes scatter like the product of mode
    shape at the strike point and at the listener (random signs are the
    engine's polarity). When the panel has more modes than the table holds,
    each third octave keeps an equal share: the ear resolves relative, not
    absolute, spacing, and band energies are preserved."""
    rng = np.random.default_rng(seed)
    kappa = plate_kappa(thickness, material)
    if f_max is None:
        level = np.array([b["db"] for b in bands])
        loud = [fc for fc, d in zip(BAND_HZ, level) if d > level.max() - 45.0]
        f_max = min(6000.0, max(loud) * math.sqrt(2)) if loud else 2000.0
    f = plate_frequencies(length, width, kappa, f_max, rng)
    f = f[f >= 25.0]
    if len(f) > max_modes:
        third = np.floor(3.0 * np.log2(f / 25.0)).astype(int)
        groups = [list(rng.permutation(np.nonzero(third == g)[0])) for g in np.unique(third)]
        keep: list[int] = []
        while len(keep) < max_modes:
            for g in groups:
                if g and len(keep) < max_modes:
                    keep.append(g.pop())
        f = f[np.sort(np.array(keep))]
    t0, p = damping_law(bands)
    scatter = np.maximum(np.abs(rng.standard_normal(len(f)) * rng.standard_normal(len(f))), 0.1)
    octave = np.array([int(np.argmin(np.abs(np.log2(np.array(BAND_HZ) / v)))) for v in f], dtype=int)
    pulse = _pulse_gain(f) if len(f) else np.array([])
    out = []
    for b in range(len(BAND_HZ)):
        idx = np.nonzero(octave == b)[0]
        if len(idx) == 0 or bands[b]["db"] <= -79.0:
            continue
        a0 = 10 ** (bands[b]["db"] / 20.0)
        amp = scatter[idx] * a0 * math.sqrt(2.0 / float(np.sum(scatter[idx] ** 2)))
        for i, a in zip(idx, amp):
            t60 = t0 * (f[i] / 1000.0) ** p * math.exp(0.15 * float(rng.standard_normal()))
            out.append({"hz": round(float(f[i]), 2), "t60": round(float(np.clip(t60, 0.005, 10.0)), 4),
                        "db": round(20 * math.log10(max(a / float(pulse[i]), 1e-4)), 2)})
    return sorted(out, key=lambda m: m["hz"])


def analyze_stereo(x2: np.ndarray) -> dict:
    """Maps a stereo recording onto sf.utility.stereo_width: width (side/mid
    below 2 kHz), high_boost (extra width above 2 kHz) and L/R balance."""
    if x2.ndim != 2 or x2.shape[1] != 2:
        return {"width": 0.0, "high_boost": 0.0, "balance": 0.0}
    mid, side = 0.5 * (x2[:, 0] + x2[:, 1]), 0.5 * (x2[:, 0] - x2[:, 1])
    pm, ps = np.abs(np.fft.rfft(mid)) ** 2, np.abs(np.fft.rfft(side)) ** 2
    f = np.fft.rfftfreq(len(mid), 1 / SR)
    lo, hi = f < 2000, f >= 2000
    w_lo = math.sqrt(ps[lo].sum() / max(pm[lo].sum(), 1e-20))
    w_hi = math.sqrt(ps[hi].sum() / max(pm[hi].sum(), 1e-20))
    k = w_hi / max(w_lo, 1e-6)
    boost = float(np.clip((k - 1.0) / (1.0 + k / 2.0), 0.0, 1.0))      # node: highs x(1+b), lows x(1-b/2)
    width = float(np.clip(w_lo / (1.0 - boost / 2.0), 0.0, 2.0))
    q = float(np.sqrt(np.mean(x2[:, 0] ** 2) / max(np.mean(x2[:, 1] ** 2), 1e-20)))
    balance = float(np.clip(1.0 - q if q < 1.0 else 1.0 / q - 1.0, -1.0, 1.0))
    return {"width": round(width, 3), "high_boost": round(boost, 3), "balance": round(balance, 3)}


def build_document(name: str, description: str, hits: dict, modes: list[dict], bands: list[dict],
                   stereo: dict | None = None) -> dict:
    def N(id, type, params):
        return {"id": id, "type": type, "node_version": 1, "enabled": True, "parameters": params}

    def C(a, ap, b, bp):
        return {"from": {"node": a, "port": ap}, "to": {"node": b, "port": bp}}

    mode_params = {"mode_count": max(1, len(modes)), "pitch_scale": 1.0, "decay_scale": 1.0, "tilt_db_oct": 0.0,
                   "gain_db": 0.0}
    if not modes:       # nothing resolved: silence the slot instead of leaving the node's default 440 Hz mode
        mode_params.update({"mode1_hz": 440.0, "mode1_t60": 0.002, "mode1_db": -80.0})
    for i, m in enumerate(modes, 1):
        mode_params.update({f"mode{i}_hz": m["hz"], f"mode{i}_t60": m["t60"], f"mode{i}_db": float(np.clip(m["db"], -80, 20))})
    noise_params = {"level_db": 0.0, "decay_scale": 1.0}
    for nm, b in zip(BAND_NAMES, bands):
        noise_params.update({f"band{nm}_db": round(b["db"], 2), f"band{nm}_ms": round(b["ms"], 2)})
    # Macros: object_size -> pitch_scale (x=0.5 -> 1.0), damping -> decay_scale (x=0.5 -> 1.0).
    return {
        "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
        "project_id": "preset-" + name.replace("_", "-"), "name": name,
        "audio": {"sample_rate": SR, "output_channels": 2, "max_block_frames": 256}, "seed": 21,
        "nodes": [
            N("impact", "sf.excitation.impact", {"contact_ms": CONTACT_MS, "energy": 1.0, "brightness": 1.0, "noise_mix": 0.0,
                                                  "bounces": hits["bounces"], "bounce_gap_ms": round(hits["gap_ms"], 2),
                                                  "restitution": round(hits["restitution"], 3)}),
            N("object", "sf.resonator.modes", mode_params),
            N("contact", "sf.filter.noise_bank", noise_params),
            N("mix", "sf.utility.mix", {"gain_db": 0.0}),
            N("room", "sf.effect.room", {"size": 0.35, "decay_s": 0.5, "damping": 0.5, "early": 0.6, "predelay_ms": 2.0}),
            N("stereo", "sf.utility.stereo_width", stereo or {"width": 0.0, "high_boost": 0.0, "balance": 0.0}),
            N("out", "sf.io.output", {"gain_db": 0.0}),
        ],
        "connections": [C("impact", "audio_out", "object", "excitation_in"), C("impact", "audio_out", "contact", "audio_in"),
                        C("object", "audio_out", "mix", "audio_in"), C("contact", "audio_out", "mix", "audio_in"),
                        C("mix", "audio_out", "room", "audio_in"), C("room", "audio_out", "stereo", "audio_in"),
                        C("stereo", "audio_out", "out", "audio_in")],
        "macros": {
            "impact_energy": {"value": 1.0, "label": "Impact strength", "type": "float", "minimum": 0.0, "maximum": 1.0},
            "object_size": {"value": 0.5, "label": "Size", "type": "float", "minimum": 0.0, "maximum": 1.0},
            "damping": {"value": 0.5, "label": "Damping", "type": "float", "minimum": 0.0, "maximum": 1.0},
            "room_amount": {"value": 0.2, "label": "Room", "type": "float", "minimum": 0.0, "maximum": 1.0},
        },
        "bindings": [
            {"source": "macros.impact_energy", "target": {"node": "impact", "parameter": "energy"}, "transform": {"kind": "linear"}},
            {"source": "macros.object_size", "target": {"node": "object", "parameter": "pitch_scale"},
             "transform": {"kind": "exponential", "minimum": 1.6, "maximum": 0.625}},
            {"source": "macros.damping", "target": {"node": "object", "parameter": "decay_scale"},
             "transform": {"kind": "exponential", "minimum": 2.5, "maximum": 0.4}},
            {"source": "macros.damping", "target": {"node": "contact", "parameter": "decay_scale"},
             "transform": {"kind": "exponential", "minimum": 1.6, "maximum": 0.625}},
            {"source": "macros.room_amount", "target": {"node": "room", "parameter": "mix"},
             "transform": {"kind": "clamped_linear", "scale": 0.6, "offset": 0.0, "minimum": 0.0, "maximum": 0.6}},
        ],
        "automation": [], "assets": [],
        "events": [{"frame": 0, "target": {"node": "impact", "port": "trigger"}, "type": "trigger", "event_id": 1}],
        "render": {"mode": "tail", "tail_threshold_db": -80.0, "tail_hold_frames": 4800},
        "metadata": {"description": description, "tags": ["impact", "resynthesis"],
                     "analysis": {"modes": len(modes), "bounces": hits["bounces"]}},
        "ui": {},
    }


REFINE_PARAMS = ["object.gain_db=-30:30", "object.tilt_db_oct=-6:6", "contact.level_db=-30:30",
                 "impact.restitution", "impact.bounce_gap_ms=5:400", "impact.bounce_softening",
                 "object.glide_cents=-300:300", "stereo.width=0:2", "stereo.high_boost",
                 "room.decay_s=0.1:3", "room.size", "room.damping", "room.early"]


def analyze(x: np.ndarray, name: str = "resynth", description: str = "", segment: str = "all") -> dict:
    """x: mono or (n, 2) stereo recording."""
    x = fr.trim_reference(fr.first_hit(x) if segment == "first" else x)
    stereo = analyze_stereo(x)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    hits = analyze_hits(mono)
    end = hits["onsets"][1] if len(hits["onsets"]) > 1 else min(len(mono), int(1.5 * SR))
    hit = mono[hits["onsets"][0]:end] / (np.max(np.abs(mono)) + 1e-12)
    modes = analyze_modes(hit)
    bands = analyze_noise(hit, modes)
    doc = build_document(name, description, hits, modes, bands, stereo)
    return doc if bounce_like(hits) else as_event_sequence(doc, hits)


def _period(mono: np.ndarray, lo_hz: float = 0.3, hi_hz: float = 60.0) -> float:
    """Dominant repetition period (s) from the autocorrelation of the 2 ms envelope."""
    hop = SR // 1000
    n = len(mono) // hop
    env = np.sqrt(np.mean(mono[: n * hop].reshape(n, hop) ** 2, axis=1))
    env = np.convolve(env, np.ones(5) / 5, mode="same") - env.mean()
    ac = np.correlate(env, env, "full")[n - 1:]
    ac = ac / (ac[0] + 1e-20)
    lags = np.arange(len(ac)) * hop / SR
    # Skip the zero-lag lobe: start after the autocorrelation first drops below 0.
    below = np.nonzero(ac < 0.0)[0]
    first = below[0] if len(below) else 1
    sel = (np.arange(len(ac)) >= first) & (lags >= 1 / hi_hz) & (lags <= 1 / lo_hz)
    if not np.any(sel):
        return 1.0 / hi_hz
    return float(lags[sel][np.argmax(ac[sel])])


def analyze_periodic(x: np.ndarray, name: str, description: str = "", seconds: float = 4.0) -> dict:
    """Clocks / machines: one cycle's modes and noise, driven by sf.excitation.periodic
    at the measured rate (accent pattern from the hit amplitudes)."""
    x = fr.trim_reference(x, max_seconds=seconds)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    period = _period(mono)
    on = fr.onsets(mono)
    start = on[0]
    hit = mono[start:start + int(min(period, 1.0) * SR)]
    hit = hit / (np.max(np.abs(hit)) + 1e-12)
    modes = analyze_modes(hit)
    bands = analyze_noise(hit, modes)
    # Accent: compare even and odd cycle peaks.
    peaks = [np.max(np.abs(mono[int(start + k * period * SR):int(start + (k + 0.2) * period * SR)]))
             for k in range(int((len(mono) - start) / (period * SR)))]
    accent_every, accent_gain = 1, 0.0
    if len(peaks) >= 4:
        even, odd = np.mean(peaks[0::2]), np.mean(peaks[1::2])
        if abs(20 * math.log10(even / odd)) > 1.5:
            accent_every, accent_gain = 2, float(np.clip(1 - min(even, odd) / max(even, odd), 0, 0.95))
    intervals = np.diff(on) / SR if len(on) > 2 else np.array([period])
    jitter = float(np.clip(np.std(intervals) / max(np.mean(intervals), 1e-6) / 0.3, 0, 1)) if len(on) > 2 else 0.05
    doc = build_document(name, description, {"bounces": 0, "gap_ms": 60.0, "restitution": 0.45}, modes, bands,
                         analyze_stereo(x))
    doc["nodes"][0] = {"id": "impact", "type": "sf.excitation.periodic", "node_version": 1, "enabled": True,
                       "parameters": {"rate_hz": round(1.0 / period, 4), "jitter": round(jitter, 3),
                                      "accent_every": accent_every, "accent_gain": round(accent_gain, 3), "swing": 0.0,
                                      "energy": 1.0, "contact_ms": CONTACT_MS, "noise_mix": 0.0}}
    doc["events"] = []
    doc["render"] = {"mode": "fixed", "duration_frames": int(seconds * SR)}
    doc["macros"]["rate"] = {"value": round(1.0 / period, 4), "label": "Rate (per second)", "type": "float",
                             "minimum": 0.25, "maximum": 60.0}
    doc["bindings"] = [b for b in doc["bindings"] if b["target"]["node"] != "impact"]
    doc["bindings"].append({"source": "macros.rate", "target": {"node": "impact", "parameter": "rate_hz"},
                            "transform": {"kind": "linear"}})
    doc["macros"].pop("impact_energy")
    doc["metadata"]["analysis"]["period_s"] = round(period, 4)
    return doc


def analyze_friction(x: np.ndarray, name: str, description: str = "", seconds: float = 4.0) -> dict:
    """Rubbing / dragging: the long-term band spectrum and body modes, driven by
    sf.excitation.friction (its slip pulses feed both the modes and the noise bank)."""
    x = fr.trim_reference(x, max_seconds=seconds)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    seg = mono / (np.max(np.abs(mono)) + 1e-12)
    modes = analyze_modes(seg, max_modes=12)
    bands = analyze_noise(seg, modes)
    for b in bands:                       # sustained excitation: band envelopes follow the slip pulses closely
        b["ms"] = float(np.clip(b["ms"], 3.0, 60.0))
    doc = build_document(name, description, {"bounces": 0, "gap_ms": 60.0, "restitution": 0.45}, modes, bands,
                         analyze_stereo(x))
    doc["nodes"][0] = {"id": "impact", "type": "sf.excitation.friction", "node_version": 1, "enabled": True,
                       "parameters": {"speed": 0.5, "pressure": 1.0, "roughness": 0.6, "grain": 0.9, "brightness": 1.0}}
    doc["events"] = []
    doc["render"] = {"mode": "fixed", "duration_frames": int(seconds * SR)}
    doc["bindings"] = [b for b in doc["bindings"] if b["target"]["node"] != "impact"]
    doc["macros"].pop("impact_energy")
    doc["macros"]["pressure"] = {"value": 1.0, "label": "Pressure", "type": "float", "minimum": 0.0, "maximum": 1.0}
    doc["bindings"].append({"source": "macros.pressure", "target": {"node": "impact", "parameter": "pressure"},
                            "transform": {"kind": "linear"}})
    return doc


COMMON_REFINE = ["object.gain_db=-30:30", "object.tilt_db_oct=-6:6", "contact.level_db=-30:30",
                 "stereo.width=0:2", "stereo.high_boost", "room.decay_s=0.1:3", "room.size", "room.damping", "room.early"]
REFINE_BY_KIND = {
    "impact": (["damping", "room_amount"], REFINE_PARAMS),
    "periodic": (["damping", "room_amount", "rate"], COMMON_REFINE + ["impact.jitter", "impact.accent_gain", "impact.swing"]),
    "friction": (["damping", "room_amount"], COMMON_REFINE + ["impact.speed", "impact.roughness", "impact.grain",
                                                            "impact.brightness"]),
}


def refine(x: np.ndarray, doc: dict, binary: Path, segment: str = "all", kind: str = "impact", **kw) -> dict:
    """Fine-tunes levels / tilt / damping / stereo / room (and the exciter's own
    timing parameters) against the same recording."""
    macros, params = REFINE_BY_KIND[kind]
    r = fr.fit(x, doc, binary, macros=macros, params=params, segment=segment,
               coarse=kw.get("coarse", 80), refine_starts=2, refine_evals=kw.get("refine_evals", 120), seed=kw.get("seed", 9))
    best = r["candidates"][0]
    return {"document": best["document"], "score": best["score"], "values": best["values"]}


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyse a recording into a mode-table Sound Graph")
    ap.add_argument("reference")
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--name", default=None)
    ap.add_argument("--segment", choices=["all", "first"], default="all")
    ap.add_argument("--refine", action="store_true", help="fine-tune levels and room with the fitter")
    args = ap.parse_args()
    x, rate = fr.read_wav_bytes(Path(args.reference).read_bytes())
    x = fr.resample(x, rate)
    name = args.name or Path(args.reference).stem
    doc = analyze(x, name, f"Resynthesised from {Path(args.reference).name}", args.segment)
    binary = fr.find_binary()
    ref = fr.trim_reference(fr.first_hit(x) if args.segment == "first" else x)
    raw = fr.score(fr.distance(fr.features(ref), fr.features(fr.Renderer(binary).render(doc, len(ref))))["total"])
    print(f"analysis: {doc['metadata']['analysis']}  score {raw}")
    if args.refine:
        r = refine(x, doc, binary, args.segment)
        doc = r["document"]
        print(f"refined score {r['score']}")
    Path(args.output).write_text(json.dumps(doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
