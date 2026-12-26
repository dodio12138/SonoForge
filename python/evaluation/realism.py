#!/usr/bin/env python3
"""Realism evaluation for SonoForge (P0 of docs/research: "evaluation first").

The 0-100 similarity of fit_reference.py compares one rendering with one
recording. It is a diagnostic, not proof that something "sounds real". This
module adds the measurements the research report asks for:

  * level:      integrated loudness (ITU-R BS.1770 K-weighting, LUFS) and
                crest factor (peak-to-RMS) - "a stronger first impact"
  * shape:      Garcia & Reiss 2026 diagnostic descriptors (temporal centroid /
                duration, peak position / duration, log attack time, effective
                duration, zero-crossing rate, spectral flatness, high-frequency
                energy) plus a few related ones
  * per pair:   multi-resolution log-magnitude STFT distance (FFT 64..4096),
                envelope DTW, per-octave decay time (T30 from the Schroeder
                curve) differences
  * variation:  spread between repeated hits, recording vs preset
                (per_hit.py) - the "machine gun" effect
  * detector:   "recording vs SonoForge" classifiers (logistic regression and
                random forest, on the 15 descriptors and on the richer ESC-50
                features), leave-one-recording-out, confidence intervals from
                resampling whole recordings. An AUC whose interval excludes 0.5
                shows that the renders can be told apart. The reverse does not
                hold: with ~15 recordings an AUC near 0.5 means "this detector,
                with this little data, failed", not "sounds real". Only
                listening tests can show that.
                Diagnostic only - never optimise against it.

Every number about a preset is measured on held-out project seeds
(fit_reference.REPORT_SEED_BASE), as mean and s.d. over seeds.

Usage:
    python3 python/evaluation/realism.py report [--seeds 6] [--json out.json]
    python3 python/evaluation/realism.py report --presets-dir python/evaluation/baseline/v0.7

Only numpy/scipy/scikit-learn are needed. Reference recordings are read from
the local, git-ignored reference/ directory and never written anywhere.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "optimization"))
import fit_reference as fr  # noqa: E402

SR = fr.SAMPLE_RATE
REFERENCE_DIR = ROOT / "reference" / "taira-komori"

# ============================================================================ loudness


def _biquad(b, a, x):
    from scipy.signal import lfilter  # noqa: PLC0415
    return lfilter(b, a, x, axis=0)


def k_weight(x: np.ndarray) -> np.ndarray:
    """ITU-R BS.1770-4 K-weighting at 48 kHz."""
    y = _biquad([1.53512485958697, -2.69169618940638, 1.19839281085285], [1.0, -1.69065929318241, 0.73248077421585], x)
    return _biquad([1.0, -2.0, 1.0], [1.0, -1.99004745483398, 0.99007225036621], y)


def lufs(x: np.ndarray) -> float:
    """Integrated loudness with the BS.1770 gates (400 ms blocks, 75 % overlap,
    -70 LUFS absolute and -10 LU relative gate). Clips shorter than a block are
    measured as one block (short SFX)."""
    x = np.asarray(x, dtype=float)
    if x.ndim == 1:
        x = x[:, None]
    y = k_weight(x)
    block, hop = int(0.4 * SR), int(0.1 * SR)
    if len(y) <= block:
        ms = [float(np.mean(np.sum(y ** 2, axis=1)))]
    else:
        ms = [float(np.mean(np.sum(y[i:i + block] ** 2, axis=1))) for i in range(0, len(y) - block + 1, hop)]
    ms = np.asarray(ms)
    lk = -0.691 + 10 * np.log10(ms + 1e-20)
    ms = ms[lk > -70.0]
    if len(ms) == 0:
        return -70.0
    rel = -0.691 + 10 * np.log10(np.mean(ms)) - 10.0
    ms = ms[(-0.691 + 10 * np.log10(ms + 1e-20)) > rel]
    return float(-0.691 + 10 * np.log10(np.mean(ms) + 1e-20))


def normalise_lufs(x: np.ndarray, target: float = -23.0) -> np.ndarray:
    return x * 10 ** ((target - lufs(x)) / 20.0)


def crest_db(x: np.ndarray) -> float:
    m = x.mean(axis=1) if x.ndim == 2 else x
    rms = math.sqrt(float(np.mean(m ** 2))) + 1e-12
    return 20 * math.log10(float(np.max(np.abs(m))) / rms + 1e-12)


# ============================================================================ descriptors


def _mono(x: np.ndarray) -> np.ndarray:
    return fr.highpass(x.mean(axis=1) if x.ndim == 2 else np.asarray(x, dtype=float))


def envelope(m: np.ndarray, ms: float = 2.0) -> np.ndarray:
    h = max(1, int(SR * ms / 1000))
    n = max(1, len(m) // h)
    return np.sqrt(np.mean(m[: n * h].reshape(n, h) ** 2, axis=1)) if len(m) >= h else np.array([np.sqrt(np.mean(m ** 2))])


def descriptors(x: np.ndarray, filtered: bool = False) -> dict:
    """Level-independent descriptors of one sound event (Garcia & Reiss 2026
    set plus related ones). Times are in seconds, ratios in 0..1.
    filtered: x is mono and has been through fit_reference.highpass already."""
    m = np.asarray(x, dtype=float) if filtered else _mono(x)
    env = envelope(m, 2.0)
    t = (np.arange(len(env)) + 0.5) * 0.002
    dur = len(m) / SR
    e = env / (env.max() + 1e-12)
    out: dict = {}
    out["tc_to_total"] = float(np.sum(t * e) / (np.sum(e) + 1e-12) / dur)
    out["max_to_total"] = float(t[int(np.argmax(e))] / dur)
    i20 = int(np.argmax(e >= 0.2))
    i90 = int(np.argmax(e >= 0.9))
    out["log_attack_time"] = float(np.log10(max(0.0005, (i90 - i20) * 0.002 + 0.001)))
    out["effective_duration"] = float(np.count_nonzero(e > 0.4) * 0.002)
    # Decay: dB/s slope of the envelope from the peak down to -40 dB.
    db = 20 * np.log10(e + 1e-9)
    p = int(np.argmax(e))
    tail = np.nonzero(db[p:] < -40)[0]
    end = p + (tail[0] if len(tail) else len(db) - p)
    if len(tail) and end - p <= 3:
        out["decay_db_s"] = -400.0      # a click: gone within 6 ms
    elif end - p > 25:                  # 50 ms: enough of a tail for a slope
        out["decay_db_s"] = float(max(-400.0, np.polyfit(t[p:end], db[p:end], 1)[0]))
    elif len(tail):
        out["decay_db_s"] = float(max(-400.0, db[end] / ((end - p) * 0.002)))
    else:
        # The loudest moment of a steady sound happens to be its last one: no
        # decay was observed. (This case used to return the click's -400,
        # which moved a whole ESC-50 distance from 0.6 to 6.2.)
        out["decay_db_s"] = 0.0
    # Temporal sparsity: kurtosis of the 2 ms envelope (bursty vs steady).
    out["env_kurtosis"] = float(np.mean((e - e.mean()) ** 4) / (np.var(e) ** 2 + 1e-12))
    # Attack sharpness: rise in dB within the first 5 ms after the 20 % point.
    out["attack_rise_db"] = float(db[min(len(db) - 1, i20 + 2)] - db[i20]) if len(db) > 2 else 0.0
    # Spectral descriptors over frames within 30 dB of the loudest frame.
    n_fft, hop = 1024, 512
    frames = max(1, (len(m) - n_fft) // hop + 1)
    win = np.hanning(n_fft)
    if len(m) < n_fft:
        m = np.pad(m, (0, n_fft - len(m)))
    X = np.fft.rfft(np.lib.stride_tricks.sliding_window_view(m, n_fft)[::hop][:frames] * win, axis=1)
    spec = X.real ** 2 + X.imag ** 2
    fe = spec.sum(axis=1)
    keep = fe > fe.max() * 1e-3
    s = spec[keep]
    f = np.fft.rfftfreq(n_fft, 1 / SR)
    w = s.sum(axis=1)
    cen = (s @ f) / (w + 1e-20)
    out["centroid_hz"] = float(np.sum(cen * w) / (np.sum(w) + 1e-20))
    spread = np.sqrt(np.maximum(0.0, (s @ f ** 2) / (w + 1e-20) - cen ** 2))
    out["spread_hz"] = float(np.sum(spread * w) / (np.sum(w) + 1e-20))
    # Flatness over 100 Hz..16 kHz with a floor 60 dB under each frame's
    # strongest bin (empty bins above the content would force it to zero).
    band = (f >= 100) & (f <= 16000)
    sb = s[:, band]
    sb = np.maximum(sb, sb.max(axis=1, keepdims=True) * 1e-6 + 1e-30)
    flat = np.exp(np.mean(np.log(sb), axis=1)) / np.mean(sb, axis=1)
    out["flatness"] = float(np.sum(flat * w) / (np.sum(w) + 1e-20))
    tot = s.sum() + 1e-20
    out["hf_ratio"] = float(s[:, f >= 4000].sum() / tot)
    out["lf_ratio"] = float(s[:, f < 250].sum() / tot)
    out["centroid_slope"] = float(np.polyfit(np.arange(len(cen)) * hop / SR, np.log2(cen + 1), 1)[0]) if len(cen) > 3 else 0.0
    # Zero-crossing rate over the same loud frames (background hiss in the
    # quiet tail of a recording would otherwise dominate it).
    seg = np.concatenate([m[i * hop:i * hop + hop] for i in np.nonzero(keep)[0]]) if keep.any() else m
    sign = np.signbit(seg)
    out["zcr"] = float(np.mean(sign[1:] != sign[:-1])) if len(seg) > 1 else 0.0
    out["crest_db"] = crest_db(x)
    return out


SHAPE_KEYS = ["tc_to_total", "max_to_total", "log_attack_time", "effective_duration", "decay_db_s", "env_kurtosis",
              "attack_rise_db", "centroid_hz", "spread_hz", "flatness", "hf_ratio", "lf_ratio", "centroid_slope", "zcr",
              "crest_db"]

# ============================================================================ pair distances


def mr_stft(a: np.ndarray, b: np.ndarray, ffts=(64, 256, 1024, 4096)) -> float:
    """Multi-resolution STFT distance: mean over resolutions of
    spectral convergence + log-magnitude L1 (both level-normalised)."""
    a, b = _mono(a), _mono(b)
    n = min(len(a), len(b))
    a, b = a[:n] / (np.sqrt(np.mean(a[:n] ** 2)) + 1e-12), b[:n] / (np.sqrt(np.mean(b[:n] ** 2)) + 1e-12)
    total = 0.0
    for nf in ffts:
        hop = nf // 4
        if n < nf:
            continue
        win = np.hanning(nf)
        idx = np.arange(0, n - nf + 1, hop)
        A = np.abs(np.fft.rfft(np.stack([a[i:i + nf] * win for i in idx]), axis=1))
        B = np.abs(np.fft.rfft(np.stack([b[i:i + nf] * win for i in idx]), axis=1))
        sc = np.linalg.norm(A - B) / (np.linalg.norm(A) + 1e-12)
        lm = np.mean(np.abs(np.log(A + 1e-5) - np.log(B + 1e-5)))
        total += sc + lm
    return float(total / len(ffts))


def envelope_dtw(a: np.ndarray, b: np.ndarray, ms: float = 2.0, floor: float = -60.0, band: float = 0.1) -> float:
    """DTW distance between dB envelopes (each relative to its own peak), mean
    absolute dB along the warping path, Sakoe-Chiba band of 10 %."""
    ea = np.maximum(20 * np.log10(envelope(_mono(a), ms) + 1e-12), -300)
    eb = np.maximum(20 * np.log10(envelope(_mono(b), ms) + 1e-12), -300)
    ea, eb = np.maximum(ea - ea.max(), floor), np.maximum(eb - eb.max(), floor)
    n = min(len(ea), len(eb), 1500)
    ea, eb = ea[:n], eb[:n]
    w = max(2, int(band * n))
    inf = 1e18
    D = np.full((n + 1, n + 1), inf)
    D[0, 0] = 0.0
    for i in range(1, n + 1):
        lo, hi = max(1, i - w), min(n, i + w)
        c = np.abs(ea[i - 1] - eb[lo - 1:hi])
        row = D[i]
        prev = D[i - 1]
        for k, j in enumerate(range(lo, hi + 1)):
            row[j] = c[k] + min(prev[j], prev[j - 1], row[j - 1])
    return float(D[n, n] / (2 * n))


OCTAVES = [125, 250, 500, 1000, 2000, 4000, 8000]


def band_t30(x: np.ndarray) -> np.ndarray:
    """T30-style decay time per octave band (s): slope of the Schroeder curve
    between -5 and -35 dB (or -5..-25 when the band does not reach -35)."""
    from scipy.signal import butter, sosfiltfilt  # noqa: PLC0415
    m = _mono(x)
    out = []
    for fc in OCTAVES:
        sos = butter(4, [fc / math.sqrt(2), min(fc * math.sqrt(2), 0.45 * SR)], btype="band", fs=SR, output="sos")
        y = sosfiltfilt(sos, m)
        e = np.cumsum((y ** 2)[::-1])[::-1]
        edc = 10 * np.log10(e / (e[0] + 1e-30) + 1e-30)
        t = np.arange(len(edc)) / SR
        for lo, hi in ((-5, -35), (-5, -25), (-3, -15)):
            sel = (edc <= lo) & (edc >= hi)
            if np.count_nonzero(sel) > 20:
                slope = np.polyfit(t[sel], edc[sel], 1)[0]
                out.append(-60.0 / slope if slope < 0 else float("nan"))
                break
        else:
            out.append(float("nan"))
    return np.asarray(out)


def pair_metrics(real: np.ndarray, synth: np.ndarray) -> dict:
    n = min(len(real), len(synth))
    real, synth = real[:n], synth[:n]
    ta, tb = band_t30(real), band_t30(synth)
    ok = np.isfinite(ta) & np.isfinite(tb) & (ta > 0) & (tb > 0)
    dr, ds = descriptors(real), descriptors(synth)
    return {
        "mr_stft": round(mr_stft(real, synth), 3),
        "env_dtw_db": round(envelope_dtw(real, synth), 2),
        "t30_log2_err": round(float(np.mean(np.abs(np.log2(ta[ok] / tb[ok])))) if ok.any() else float("nan"), 3),
        "crest_db": [round(crest_db(real), 1), round(crest_db(synth), 1)],
        "descriptors": {k: [round(dr[k], 4), round(ds[k], 4)] for k in SHAPE_KEYS},
    }


# ============================================================================ data sets


def load_reference(stem: str) -> np.ndarray | None:
    p = REFERENCE_DIR / f"{stem}.wav"
    if not p.is_file():
        return None
    x, rate = fr.read_wav_bytes(p.read_bytes(), mono=False)
    x = fr.resample(x, rate)
    return np.stack([x, x], axis=1) if x.ndim == 1 else x


def split_events(x: np.ndarray, max_s: float = 1.5, min_s: float = 0.06) -> list[np.ndarray]:
    """Cuts a (multi-hit) recording into hit-long clips from onset to the next
    onset (at most max_s). Continuous sounds (one onset, long) are cut into
    max_s windows."""
    on = fr.onsets(x)
    clips = []
    for i, a in enumerate(on):
        b = on[i + 1] if i + 1 < len(on) else len(x)
        b = min(b, a + int(max_s * SR))
        if b - a >= int(min_s * SR):
            clips.append(x[a:b])
    if len(clips) <= 1 and len(x) > 2 * max_s * SR:
        step = int(max_s * SR)
        clips = [x[i:i + step] for i in range(on[0], len(x) - step + 1, step)]
    return clips


def calibrated_presets(presets_dir: Path) -> list[tuple[Path, dict, dict]]:
    out = []
    for p in sorted(presets_dir.glob("*.sfgraph.json")):
        doc = json.loads(p.read_text(encoding="utf-8"))
        cal = (doc.get("metadata") or {}).get("calibration")
        if isinstance(cal, dict) and "reference" in cal:
            stem = str(cal["reference"]).split("/")[-1].strip().rsplit(".", 1)[0]
            out.append((p, doc, {**cal, "stem": stem}))
    return out


def renders(renderer: fr.Renderer, doc: dict, frames: int, seeds: int) -> list[np.ndarray]:
    """Held-out project seeds: never the ones a fit used, nor the document's own."""
    ys = renderer.render_seeds(doc, frames, fr.REPORT_SEED_BASE, seeds, stereo=True)
    return [y for y in ys if y is not None and np.any(y)]


# ============================================================================ detector


def classifiers() -> dict:
    from sklearn.ensemble import RandomForestClassifier  # noqa: PLC0415
    from sklearn.linear_model import LogisticRegression  # noqa: PLC0415
    from sklearn.pipeline import make_pipeline  # noqa: PLC0415
    from sklearn.preprocessing import StandardScaler  # noqa: PLC0415
    return {"logistic": lambda: make_pipeline(StandardScaler(), LogisticRegression(C=0.3, max_iter=3000, class_weight="balanced")),
            "forest": lambda: RandomForestClassifier(300, min_samples_leaf=2, class_weight="balanced", random_state=0, n_jobs=1)}


def cross_validated(X: np.ndarray, y: np.ndarray, splits: list[tuple[np.ndarray, np.ndarray]], make) -> np.ndarray:
    prob = np.full(len(y), np.nan)
    for tr, te in splits:
        if len(set(y[tr])) == 2:
            prob[te] = make().fit(X[tr], y[tr]).predict_proba(X[te])[:, 1]
    return prob


def grouped_auc(y: np.ndarray, prob: np.ndarray, groups: np.ndarray, stratify: bool = False, draws: int = 1000) -> dict:
    """AUC and a 95 % interval from resampling whole groups (all clips of one
    recording come and go together: they are not independent evidence).
    stratify: groups belong to one class each; resample within the classes."""
    from sklearn.metrics import roc_auc_score  # noqa: PLC0415
    ok = np.isfinite(prob)
    y, prob, groups = y[ok], prob[ok], groups[ok]
    if len(set(y)) < 2:
        return {"auc": float("nan"), "ci95": [float("nan")] * 2, "lower99": float("nan")}
    members = {g: np.nonzero(groups == g)[0] for g in sorted(set(groups))}
    pools = [[g for g in members if y[members[g][0]] == c] for c in (0, 1)] if stratify else [list(members)]
    rng = np.random.default_rng(0)
    boot = []
    for _ in range(draws):
        i = np.concatenate([members[pool[k]] for pool in pools for k in rng.integers(0, len(pool), len(pool))])
        if len(set(y[i])) == 2:
            boot.append(roc_auc_score(y[i], prob[i]))
    lo, hi, strict = np.percentile(boot, [2.5, 97.5, 0.5])
    return {"auc": round(float(roc_auc_score(y, prob)), 3), "ci95": [round(float(lo), 3), round(float(hi), 3)],
            "lower99": round(float(strict), 3)}


MIN_GROUPS = 8      # resampling fewer recordings gives intervals that are too narrow


def verdict(results: dict, recordings: int) -> str:
    """What the AUCs allow to be said. "Indistinguishable" is never among it.
    "Can be told apart" needs the 99 % bound above 0.5 (several classifiers are
    tried) and at least MIN_GROUPS recordings."""
    told = [k for k, r in results.items() if r["lower99"] > 0.5] if recordings >= MIN_GROUPS else []
    best = max(results, key=lambda k: results[k]["auc"])
    if told:
        return (f"能分辨：{len(told)}/{len(results)} 个分类器的 AUC 下限（99%，按录音抽样）高于 0.5（最高 {best} AUC {results[best]['auc']}）。")
    return (f"没有结论：只有 {recordings} 段录音，最高 AUC {results[best]['auc']}（{best}，95% 区间 "
            f"{results[best]['ci95'][0]}–{results[best]['ci95'][1]}）。没分辨出来不等于听起来真实，要靠听测。")


def detector(rows: list[dict]) -> dict:
    """Leave-one-recording-out "recording vs SonoForge" classification.
    rows: {"group": recording, "synth": 0/1, "d": descriptors(...), optional
    "f": esc50_bench.features(...)}. Every feature set x classifier is
    reported; `auc` is the forest on the richest features, fixed in advance
    (not the best of the lot)."""
    from sklearn.metrics import roc_auc_score  # noqa: PLC0415
    D = np.array([[r["d"][k] for k in SHAPE_KEYS] for r in rows])
    for k in ("centroid_hz", "spread_hz"):
        D[:, SHAPE_KEYS.index(k)] = np.log2(D[:, SHAPE_KEYS.index(k)] + 1)
    sets, names = {"descriptors": D}, {"descriptors": list(SHAPE_KEYS)}
    if all("f" in r for r in rows):
        import esc50_bench as EB  # noqa: PLC0415
        sets["esc"], names["esc"] = np.array([r["f"] for r in rows]), list(EB.FEATURE_NAMES)
    y = np.array([r["synth"] for r in rows])
    g = np.array([r["group"] for r in rows])
    splits = [(np.nonzero(g != k)[0], np.nonzero(g == k)[0]) for k in sorted(set(g))]
    results, probs = {}, {}
    for sn, X in sets.items():
        for cn, make in classifiers().items():
            key = f"{sn}/{cn}"
            probs[key] = cross_validated(X, y, splits, make)
            results[key] = grouped_auc(y, probs[key], g)
            within = [roc_auc_score(y[te], probs[key][te]) for _, te in splits if len(set(y[te])) == 2 and np.isfinite(probs[key][te]).all()]
            results[key]["within_recording_auc"] = round(float(np.mean(within)), 3) if within else None
    rich = "esc" if "esc" in sets else "descriptors"
    main_key = f"{rich}/forest"
    prob = probs[main_key]
    # Which single features separate the two inside a recording? (AUC of the
    # raw feature, averaged over recordings: nothing is trained.)
    X = sets[rich]
    single = []
    for j in range(X.shape[1]):
        a = [roc_auc_score(y[te], X[te, j]) for _, te in splits if len(set(y[te])) == 2]
        single.append(2.0 * abs(float(np.mean(a)) - 0.5) if a else 0.0)
    order = np.argsort(-np.array(single))[:8]
    per_group = {}
    for _, te in splits:
        r, s = te[y[te] == 0], te[y[te] == 1]
        per_group[str(g[te[0]])] = {"p_synth_real": round(float(prob[r].mean()), 3) if len(r) else None,
                                    "p_synth_synth": round(float(prob[s].mean()), 3) if len(s) else None}
    return {
        "auc": results[main_key]["auc"], "auc_ci95": results[main_key]["ci95"], "classifier": main_key,
        "all": results, "verdict": verdict(results, len(splits)),
        "accuracy": round(float(np.nanmean((prob > 0.5) == y)), 3),
        "n_real": int((y == 0).sum()), "n_synth": int((y == 1).sum()), "n_recordings": len(splits),
        "giveaways": [{"feature": names[rich][i], "importance": round(float(single[i]), 3),
                       "real_median": round(float(np.median(X[y == 0, i])), 3),
                       "synth_median": round(float(np.median(X[y == 1, i])), 3)} for i in order],
        "per_recording": per_group,
    }


# ============================================================================ ceiling
#
# How close can any synthesis get to a recording *without copying its
# waveform*? The oracle keeps the recording's time-frequency energy exactly
# (band-pass envelopes of 1/3- or 1/6-octave bands at 1-5 ms, mid and side
# separately) and replaces the waveform with fresh noise. Its distance is the
# practical ceiling of the fit_reference metric for that recording (measured:
# raw scores of only ~65-81; a second hit of the same object in the same
# recording scores ~35-68). The normalised score puts 100 at that ceiling:
#     normalised = 100 * exp(-max(0, total - ceiling_total) / SCORE_SCALE)
# so "90" means as far from the best non-copying resynthesis as a raw 90 is
# from an identical copy. The strongest oracle over several variants and
# seeds is used, which makes the target harder, not easier.

CEILING_FILE = Path(__file__).resolve().parent / "ceiling.json"


def _bandnoise(x: np.ndarray, seed: int, per_oct: int, env_ms: float) -> np.ndarray:
    from scipy.signal import butter, sosfiltfilt  # noqa: PLC0415
    rng = np.random.default_rng(seed)
    edges = 40.0 * 2.0 ** (np.arange(0, 12 * per_oct) / per_oct)
    edges = edges[edges < 0.47 * SR]
    h = max(1, int(env_ms * SR / 1000))
    out = np.zeros(len(x))
    for lo, hi in zip(edges[:-1], edges[1:]):
        sos = butter(2, [lo, hi], btype="band", fs=SR, output="sos")
        nb = sosfiltfilt(sos, rng.standard_normal(len(x)))
        nb /= np.sqrt(np.mean(nb ** 2)) + 1e-12
        b = sosfiltfilt(sos, x)
        out += nb * np.sqrt(np.convolve(b ** 2, np.ones(h) / h, "same"))
    return out


def oracle_totals(ref: np.ndarray, noise: np.ndarray) -> list[dict]:
    """Distances of statistical resyntheses of `ref` (stereo) to `ref`."""
    m, s = 0.5 * (ref[:, 0] + ref[:, 1]), 0.5 * (ref[:, 0] - ref[:, 1])
    fa = fr.features(ref, noise=noise)
    out = []
    for per_oct in (3, 6):
        for env_ms in (1.0, 2.0, 5.0):
            for seed in (1, 2):
                M = _bandnoise(m, seed, per_oct, env_ms)
                S = _bandnoise(s, seed + 101, per_oct, env_ms)
                d = fr.distance(fa, fr.features(np.stack([M + S, M - S], axis=1)))
                out.append({"per_octave": per_oct, "env_ms": env_ms, "seed": seed, "total": round(d["total"], 4)})
    return out


def ceiling(presets_dir: Path) -> dict:
    table = {}
    for path, doc, cal in calibrated_presets(presets_dir):
        x = load_reference(cal["stem"])
        if x is None or cal["stem"] in table:
            continue
        ref = fr.trim_reference(fr.first_hit(x) if cal.get("segment") == "first" else x)
        runs = oracle_totals(ref, fr.measure_noise(x))
        best = min(runs, key=lambda r: r["total"])
        table[cal["stem"]] = {"segment": cal.get("segment", "all"), "total": best["total"], "raw_score": fr.score(best["total"]),
                              "best": {k: best[k] for k in ("per_octave", "env_ms", "seed")}}
        print(f"  {cal['stem']:28s} ceiling raw score {fr.score(best['total'])}", file=sys.stderr)
    return table


def load_ceiling() -> dict:
    try:
        return json.loads(CEILING_FILE.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def normalised_score(total: float, stem: str, table: dict | None = None) -> float | None:
    """0-100 with 100 = the statistical-resynthesis ceiling of that recording."""
    entry = (table if table is not None else load_ceiling()).get(stem)
    if entry is None:
        return None
    return round(100.0 * math.exp(-max(0.0, total - entry["total"]) / fr.SCORE_SCALE), 1)


# ============================================================================ report


PAIR_SEEDS = 3      # the slow pair metrics (DTW) are averaged over this many seeds


def _pair_mean(rows: list[dict]) -> dict:
    out = {k: round(float(np.nanmean([r[k] for r in rows])), 3) for k in ("mr_stft", "env_dtw_db", "t30_log2_err")}
    out["crest_db"] = [rows[0]["crest_db"][0], round(float(np.mean([r["crest_db"][1] for r in rows])), 1)]
    out["descriptors"] = {k: [rows[0]["descriptors"][k][0], round(float(np.mean([r["descriptors"][k][1] for r in rows])), 4)]
                          for k in SHAPE_KEYS}
    return out


def report(presets_dir: Path, binary: Path, seeds: int) -> dict:
    import esc50_bench as EB  # noqa: PLC0415
    import per_hit  # noqa: PLC0415
    renderer = fr.Renderer(binary)
    rows, presets = [], []
    variation = {r["preset"]: r for r in per_hit.table(presets_dir, binary)}
    for path, doc, cal in calibrated_presets(presets_dir):
        x = load_reference(cal["stem"])
        if x is None:
            print(f"  skip {path.name}: no local reference {cal['stem']}.wav", file=sys.stderr)
            continue
        ref = fr.trim_reference(fr.first_hit(x) if cal.get("segment") == "first" else x)
        real_clips = split_events(x)
        syn = renders(renderer, doc, len(ref), seeds)
        if not syn:
            print(f"  skip {path.name}: render failed", file=sys.stderr)
            continue
        # At most 12 clips per class and recording, so multi-hit sounds
        # (clocks, sewing machine) do not dominate the detector.
        for c in real_clips[:12]:
            rows.append({"group": cal["stem"], "synth": 0, "d": descriptors(c), "f": EB.features(c)})
        for c in [c for y in syn for c in split_events(y)][:12]:
            rows.append({"group": cal["stem"], "synth": 1, "d": descriptors(c), "f": EB.features(c)})
        pm = _pair_mean([pair_metrics(ref, y[: len(ref)]) for y in syn[:PAIR_SEEDS]])
        fa = fr.features(ref, noise=fr.measure_noise(x))
        totals = [fr.distance(fa, fr.features(y[: len(ref)]))["total"] for y in syn]
        held = fr.spread(totals)
        pm["score"], pm["score_sd"] = held["mean"], held["sd"]
        norm = [normalised_score(t, cal["stem"]) for t in totals]
        pm["normalised"] = round(float(np.mean(norm)), 1) if norm[0] is not None else None
        v = variation.get(path.name.removesuffix(".sfgraph.json"), {})
        presets.append({
            "preset": path.name, "reference": cal["stem"], "stored_score": cal.get("score"),
            "lufs": [round(lufs(ref), 1), round(float(np.mean([lufs(y[: len(ref)]) for y in syn])), 1)],
            "per_hit": {k: v.get(k) for k in ("recording", "triggers", "seeds")}, "eq": fr.eq_usage(doc),
            **pm,
        })
        print(f"  {path.name:42s} score {pm['score']:5.1f} +- {pm['score_sd']:.1f} / norm {pm['normalised']!s:>5}  "
              f"MR-STFT {pm['mr_stft']:.2f}  envDTW {pm['env_dtw_db']:5.1f} dB  T30 err {pm['t30_log2_err']:.2f} oct  "
              f"crest {pm['crest_db'][0]:.0f}/{pm['crest_db'][1]:.0f} dB  EQ {presets[-1]['eq']['max_db']:.0f} dB", file=sys.stderr)
    det = detector(rows) if rows else {}
    return {"presets_dir": str(presets_dir.relative_to(ROOT) if presets_dir.is_relative_to(ROOT) else presets_dir),
            "engine": {k: v for k, v in fr.binary_info(binary).items() if k != "path"}, "seeds": {"count": seeds, "first": fr.REPORT_SEED_BASE}, "presets": presets, "detector": det,
            "summary": {
                "mean_score": round(float(np.mean([p["score"] for p in presets if p["score"] is not None])), 1) if presets else None,
                "mean_normalised": round(float(np.mean([p["normalised"] for p in presets if p.get("normalised") is not None])), 1)
                if any(p.get("normalised") is not None for p in presets) else None,
                "below_90": [p["preset"] for p in presets if (p.get("normalised") or 0) < 90],
                "eq_over_limit": [p["preset"] for p in presets if p["eq"]["max_db"] > fr.EQ_LIMIT_DB + 0.1],
                "mean_mr_stft": round(float(np.mean([p["mr_stft"] for p in presets])), 3) if presets else None,
                "mean_env_dtw_db": round(float(np.mean([p["env_dtw_db"] for p in presets])), 2) if presets else None,
                "mean_t30_err": round(float(np.nanmean([p["t30_log2_err"] for p in presets])), 3) if presets else None,
            }}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("report", help="evaluate calibrated presets against their local reference recordings")
    r.add_argument("--presets-dir", default=str(ROOT / "presets"))
    r.add_argument("--binary", default=None)
    r.add_argument("--seeds", type=int, default=8, help="held-out project seeds per preset")
    r.add_argument("--json", default=None, help="write the full report to this file")
    c = sub.add_parser("ceiling", help="measure each reference recording's statistical-resynthesis ceiling -> ceiling.json")
    c.add_argument("--presets-dir", default=str(ROOT / "presets"))
    args = ap.parse_args()
    if args.cmd == "ceiling":
        table = ceiling(Path(args.presets_dir).resolve())
        CEILING_FILE.write_text(json.dumps(table, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        print(f"wrote {CEILING_FILE}")
        return 0
    binary = fr.find_binary(args.binary)
    rep = report(Path(args.presets_dir).resolve(), binary, args.seeds)
    det = rep.get("detector") or {}
    print(json.dumps(rep["summary"], ensure_ascii=False))
    if det:
        print(f"detector: {det['n_real']} recorded / {det['n_synth']} rendered clips of {det['n_recordings']} recordings")
        for k, r in det["all"].items():
            print(f"  {k:22s} AUC {r['auc']:.3f} (95% CI over recordings {r['ci95'][0]}-{r['ci95'][1]}), within recordings {r['within_recording_auc']}")
        print("  " + det["verdict"])
        for g in det["giveaways"]:
            print(f"  giveaway {g['feature']:20s} strength {g['importance']:.3f}  recording {g['real_median']}  SonoForge {g['synth_median']}")
    if args.json:
        Path(args.json).write_text(json.dumps(rep, ensure_ascii=False, indent=1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
