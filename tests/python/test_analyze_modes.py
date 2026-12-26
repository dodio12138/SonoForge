#!/usr/bin/env python3
"""Tests for python/optimization/analyze_modes.py: analysis of a synthetic object
with known modes, bounces and noise must recover them, and the resynthesis must
score highly against the original.

Usage: test_analyze_modes.py <sonoforge-binary> <repo_root>
"""
import json
import pathlib
import subprocess
import sys
import tempfile


def main() -> int:
    exe, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    try:
        import numpy as np  # noqa: PLC0415, F401
    except ImportError:
        print("SKIP: numpy not installed")
        return 0
    sys.path.insert(0, str(root / "python" / "optimization"))
    import analyze_modes as am  # noqa: PLC0415
    import fit_reference as fr  # noqa: PLC0415

    # Ground truth: two modes (660 Hz / T60 0.8 s / 0 dB, 1870 Hz / 0.3 s / -10 dB),
    # one bounce after 120 ms with restitution 0.5, and a short contact click
    # (2-8 kHz noise) on every contact, as in real recordings.
    truth = am.build_document(
        "truth", "", {"bounces": 1, "gap_ms": 120.0, "restitution": 0.5},
        [{"hz": 660.0, "t60": 0.8, "db": 0.0}, {"hz": 1870.0, "t60": 0.3, "db": -10.0}],
        [{"db": -80.0, "ms": 40.0}] * 5 + [{"db": -12.0, "ms": 15.0}] * 3 + [{"db": -80.0, "ms": 40.0}])
    truth["macros"]["room_amount"]["value"] = 0.0
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="sf-am-test-"))
    (tmp / "t.json").write_text(json.dumps(truth), encoding="utf-8")
    subprocess.run([str(exe), "render", str(tmp / "t.json"), "-o", str(tmp / "t.wav"), "--bit-depth", "32f",
                    "--duration-frames", "72000"], check=True, capture_output=True)
    x, _ = fr.read_wav_bytes((tmp / "t.wav").read_bytes())

    doc = am.analyze(x, "measured")
    impact = doc["nodes"][0]["parameters"]
    assert impact["bounces"] == 1, impact
    assert abs(impact["bounce_gap_ms"] - 120.0) < 8.0, impact
    assert abs(impact["restitution"] - 0.5) < 0.15, impact

    p = doc["nodes"][1]["parameters"]
    found = sorted((p[f"mode{i}_hz"], p[f"mode{i}_t60"], p[f"mode{i}_db"]) for i in range(1, p["mode_count"] + 1))
    main_modes = sorted(found, key=lambda m: m[2], reverse=True)[:2]
    main_modes.sort()
    (f1, t1, d1), (f2, t2, d2) = main_modes
    assert abs(f1 / 660.0 - 1) < 0.01 and abs(f2 / 1870.0 - 1) < 0.01, found
    assert abs(t1 / 0.8 - 1) < 0.3 and abs(t2 / 0.3 - 1) < 0.3, found
    assert abs((d1 - d2) - 10.0) < 3.0, found          # relative level preserved

    # Resynthesis should be very close to the original.
    syn = fr.Renderer(exe).render(doc, 72000)
    ref = fr.trim_reference(x)
    score = fr.score(fr.distance(fr.features(ref), fr.features(syn[: len(ref)]))["total"])
    assert score > 70, score

    # ---- panels: Weyl's law with the edge term against the exact modes of a
    # simply supported plate, f = (pi / 2) kappa ((m / L)^2 + (n / W)^2).
    L, W, h = 2.0, 0.8, 0.035
    kappa = am.plate_kappa(h, "wood")
    m, n = np.meshgrid(np.arange(1, 300), np.arange(1, 300))
    exact = np.pi / 2 * kappa * ((m / L) ** 2 + (n / W) ** 2)
    for fmax in (1000.0, 4000.0, 8000.0):
        count = int((exact <= fmax).sum())
        weyl = float(am.plate_mode_count(fmax, L, W, kappa))
        random = np.mean([len(am.plate_frequencies(L, W, kappa, fmax, np.random.default_rng(s))) for s in range(20)])
        assert abs(weyl - count) < 1.5 + 0.03 * count and abs(random - count) < 2.0 + 0.04 * count, (fmax, count, weyl, random)
    # Asymptotic modal density sqrt(3) A / (c_L h): thicker = sparser.
    c_l = kappa * np.sqrt(12.0) / h
    slope = float(am.plate_mode_count(1e6 + 1000, L, W, kappa) - am.plate_mode_count(1e6, L, W, kappa)) / 1000
    assert abs(slope / (np.sqrt(3.0) * L * W / (c_l * h)) - 1) < 0.1, slope
    # The generated table carries the measured band energies and decay law.
    law = [{"db": -6.0 - 4.0 * k, "ms": 1000 * 0.2 * (fc / 1000.0) ** -0.5} for k, fc in enumerate(am.BAND_HZ)]
    assert abs(am.damping_law(law)[0] - 0.2) < 1e-6 and abs(am.damping_law(law)[1] + 0.5) < 1e-6
    for material, thickness in (("wood", 0.035), ("steel", 0.0015)):
        modes = am.panel_modes(law, 2.0, 0.8, thickness, material, seed=5)
        assert 10 <= len(modes) <= am.MAX_PANEL_MODES, len(modes)
        hz = np.array([q["hz"] for q in modes])
        assert np.all(np.diff(hz) > 0)
        band = np.array([int(np.argmin(np.abs(np.log2(np.array(am.BAND_HZ) / v)))) for v in hz])
        amp = 10 ** (np.array([q["db"] for q in modes]) / 20) * am._pulse_gain(hz)
        for b in set(band):
            assert abs(10 * np.log10(np.sum(amp[band == b] ** 2) / 2) - law[b]["db"]) < 0.3, (material, b)
        t = np.array([q["t60"] for q in modes])
        assert abs(np.polyfit(np.log(hz / 1000), np.log(t), 1)[0] + 0.5) < 0.15
    # Dense and low -> panel; a few clear peaks, or a bright click -> not.
    rng = np.random.default_rng(3)
    tt = np.arange(24000) / 48000
    ring = sum(np.sin(2 * np.pi * f0 * tt) for f0 in (500, 1310, 2230)) * np.exp(-tt / 0.1)
    X = np.fft.rfft(rng.standard_normal(24000))
    fr_hz = np.fft.rfftfreq(24000, 1 / 48000)
    low = np.fft.irfft(X * (fr_hz > 60) * (fr_hz < 700), 24000) * np.exp(-tt / 0.03)
    high = np.fft.irfft(X * (fr_hz > 3000), 24000) * np.exp(-tt / 0.03)
    dense = {k: am.panel_evidence(v, am.analyze_modes(v / np.abs(v).max(), 40, 8.0)) for k, v in (("ring", ring), ("low", low), ("high", high))}
    assert not dense["ring"]["dense"] and not dense["high"]["dense"] and dense["low"]["dense"], dense

    # A set-down gesture: every touch is found 25-40 ms apart, on top of the
    # ring of the one before; a noisy lead is neither a touch nor kept.
    times, power = (24, 156, 197, 223, 338), (0.9, 1.0, 0.6, 0.55, 0.12)
    for seed in range(5):
        rng = np.random.default_rng(seed)
        y = 0.002 * rng.standard_normal(28800)
        for ms, a in zip(times, power):
            n = 28800 - ms * 48
            y[ms * 48:] += a * rng.standard_normal(n) * np.exp(-np.arange(n) / (0.010 * 48000))
        got = am.analyze_touches(y)
        ms = np.array(got["onsets"]) / 48
        assert len(ms) == len(times) and np.max(np.abs(ms - times)) < 3.0, (seed, ms)
        assert np.max(np.abs(np.array(got["strengths"]) - np.array(power))) < 0.4, (seed, got["strengths"])
        kept = am.analyze_touches(fr.trim_reference(y))["onsets"][0] / 48
        assert kept < 6.0, (seed, kept)
    assert len(am.analyze_touches(0.01 * rng.standard_normal(200) * np.exp(-np.arange(200) / 40))["onsets"]) == 1

    # A machine: switch click, then strokes every 0.4 s from 0.7 s on, under a
    # motor hum whose load swells on every *second* stroke.
    for seed in range(4):
        rng = np.random.default_rng(seed)
        tt = np.arange(4 * 48000) / 48000
        y = 0.3 * np.sin(2 * np.pi * 120 * tt) * (1 + 0.6 * np.cos(2 * np.pi * tt / 0.8)) * np.clip(tt / 0.2, 0, 1)
        y += 0.004 * rng.standard_normal(len(tt))
        for t0, a in [(0.01, 1.0)] + [(0.7 + 0.4 * k, 0.3) for k in range(8)]:
            i = int(t0 * 48000)
            y[i:] += a * rng.standard_normal(len(y) - i) * np.exp(-np.arange(len(y) - i) / 300)
        beat = am.stroke_timing(y)
        assert beat and abs(beat["period"] - 0.4) < 0.004 and abs((beat["phase"] - 0.3 + 0.2) % 0.4 - 0.2) < 0.02, (seed, beat)
        assert abs(beat["first"] - 0.7) < 0.02, (seed, beat)
        assert abs(am.opening_touch(y) / 48 - 10) < 2, (seed, am.opening_touch(y))
        assert am.opening_touch(y[int(0.1 * 48000):]) is None

    print(f"OK: analysis tests passed (modes {f1:.0f}/{f2:.0f} Hz, T60 {t1:.2f}/{t2:.2f} s, resynthesis score {score})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
