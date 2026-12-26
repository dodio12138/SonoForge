#!/usr/bin/env python3
"""Class-level realism benchmark against ESC-50 (held-out real recordings).

Single-recording similarity (fit_reference) rewards copying one take and can
be over-fitted. This benchmark asks instead: does a preset produce sounds
that are distributed like *many* real recordings of that class?

For each mapped ESC-50 class (40 clips, 5 folds):
  * real clips are trimmed to their active part (ESC-50 pads with silence);
  * the preset file is rendered N times and *only the project seed changes*:
    what is scored is what a user of the file gets. Performance variation has
    to be in the file (macro `variation`, event `jitter_ms`, node jitter);
  * the renders pass through the recording chain stored with the preset
    (recording_chain.py, <preset>.eval.json), if there is one; the distance
    without it is reported next to it;
  * every clip is described by level-independent features: log-mel band
    statistics (mean / std of 40 mel bands -> 13 DCT coefficients each),
    the Garcia & Reiss descriptors of realism.py, and envelope modulation
    energy in four rate bands;
  * distance = mean over standardised features of
        (mu_a - mu_b)^2 + (sigma_a - sigma_b)^2      (diagonal Frechet)
    between the synthetic set and the held-out real clips (folds 4-5);
    the reference is the distance between real folds 1-3 and real folds
    4-5 (two sets of genuine recordings). ratio = synth / real-vs-real:
    ~1 = as close as another set of real recordings;
  * detector: logistic regression and random forest separating the renders
    from the *held-out* real clips, cross-validated with clips from the same
    source file (ESC-50 cuts several clips from one Freesound file) always on
    the same side, intervals from resampling source files. An interval that
    contains 0.5 is no proof of realism (16 real clips);
  * variation (reported separately, not part of the distance): how different
    are two renders of the file, compared with two clips cut from one real
    source and with two clips from different sources?

Folds: 1-3 tune, 4-5 report. Seeds: renders here use
fit_reference.REPORT_SEED_BASE..., which no fit has used. Do not pick between
candidates with this report - set_fit.py chooses on folds 1-3.

ESC-50 is CC BY-NC 3.0: keep it local (reference/esc-50/, git-ignored) and
use it for evaluation only.

    python3 python/evaluation/esc50_bench.py report [--renders 24] [--presets-dir DIR] [--json out.json]
"""
from __future__ import annotations

import argparse
import csv
import functools
import json
import math
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "optimization"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_reference as fr  # noqa: E402
import realism as R  # noqa: E402
import recording_chain as RC  # noqa: E402

ESC = ROOT / "reference" / "esc-50" / "ESC-50-master"
SR = fr.SAMPLE_RATE

# ESC-50 class -> preset (the sound the preset is meant to be)
MAPPING = {
    "door_wood_knock": "wooden_door_knock",
    "clock_tick": "wall_clock",
    "glass_breaking": "physical_glass_shatter",
    "water_drops": "physical_tap_drip",
    "pouring_water": "physical_water_pour",
    "thunderstorm": "physical_thunder",
    "crackling_fire": "campfire",
    "wind": "wind_gusts",
    "engine": "physical_car_rev",
    "fireworks": "physical_explosion",
    "church_bells": "small_temple_bell",
}

TUNE_FOLDS, HELDOUT_FOLDS = (1, 2, 3), (4, 5)

# ---------------------------------------------------------------- features

_MEL = None
FEATURE_NAMES = ([f"mfcc{i}" for i in range(13)] + [f"mfcc{i}_var" for i in range(13)] + list(R.SHAPE_KEYS)
                 + ["mod_0.5-2Hz", "mod_2-8Hz", "mod_8-32Hz", "mod_32-100Hz", "air_16k", "ioi_cv"])


def mel_bank(n_fft: int = 1024, n_mels: int = 40) -> np.ndarray:
    global _MEL
    if _MEL is None:
        f = np.fft.rfftfreq(n_fft, 1 / SR)
        mel = lambda h: 2595 * np.log10(1 + h / 700)  # noqa: E731
        imel = lambda m: 700 * (10 ** (m / 2595) - 1)  # noqa: E731
        pts = imel(np.linspace(mel(40), mel(16000), n_mels + 2))
        bank = np.zeros((n_mels, len(f)))
        for i in range(n_mels):
            lo, c, hi = pts[i], pts[i + 1], pts[i + 2]
            bank[i] = np.clip(np.minimum((f - lo) / (c - lo), (hi - f) / (hi - c)), 0, None)
        _MEL = bank
    return _MEL


def dct2(x: np.ndarray, n: int = 13) -> np.ndarray:
    k = np.arange(len(x))
    return np.array([np.sum(x * np.cos(np.pi * i * (k + 0.5) / len(x))) for i in range(n)])


def active(x: np.ndarray, floor_db: float = 45.0) -> np.ndarray:
    """Part of a clip above (peak - floor_db) in 10 ms frames, with 50 ms margins."""
    m = x.mean(axis=1) if x.ndim == 2 else x
    h = SR // 100
    n = len(m) // h
    if n < 3:
        return m
    e = 10 * np.log10(np.mean(m[: n * h].reshape(n, h) ** 2, axis=1) + 1e-20)
    on = np.nonzero(e > e.max() - floor_db)[0]
    a, b = max(0, on[0] - 5) * h, min(n, on[-1] + 6) * h
    return m[a:b]


def features(x: np.ndarray) -> np.ndarray:
    m = fr.highpass(active(x))
    m = m / (np.sqrt(np.mean(m ** 2)) + 1e-12)
    n_fft, hop = 1024, 512
    if len(m) < n_fft:
        m = np.pad(m, (0, n_fft - len(m)))
    frames = 1 + (len(m) - n_fft) // hop
    X = np.fft.rfft(np.lib.stride_tricks.sliding_window_view(m, n_fft)[::hop][:frames] * np.hanning(n_fft), axis=1)
    spec = X.real ** 2 + X.imag ** 2
    lm = np.log(spec @ mel_bank().T + 1e-10)
    loud = spec.sum(axis=1) > spec.sum(axis=1).max() * 1e-4
    lm = lm[loud] if loud.any() else lm
    mfcc_mean = dct2(lm.mean(axis=0))
    mfcc_std = dct2(lm.std(axis=0))
    d = R.descriptors(m, filtered=True)
    desc = [d[k] for k in R.SHAPE_KEYS]
    desc[R.SHAPE_KEYS.index("centroid_hz")] = math.log2(desc[R.SHAPE_KEYS.index("centroid_hz")] + 1)
    desc[R.SHAPE_KEYS.index("spread_hz")] = math.log2(desc[R.SHAPE_KEYS.index("spread_hz")] + 1)
    # Envelope modulation energy in 0.5-2, 2-8, 8-32, 32-100 Hz (texture / rhythm).
    env = R.envelope(m, 5.0)
    env = env - env.mean()
    E = np.abs(np.fft.rfft(env * np.hanning(len(env)))) ** 2 if len(env) > 8 else np.zeros(5)
    fe = np.fft.rfftfreq(max(len(env), 2), 0.005)
    mod = [math.log10(E[(fe >= a) & (fe < b)].sum() / (E.sum() + 1e-20) + 1e-6) for a, b in ((0.5, 2), (2, 8), (8, 32), (32, 100))]
    # Air band (>16 kHz share): recordings are band-limited by codecs and
    # capsules; the mel bank stops at 16 kHz and cannot see it.
    f = np.fft.rfftfreq(n_fft, 1 / SR)
    tot = spec.sum(axis=0)
    air = math.log10(tot[f >= 16000].sum() / (tot.sum() + 1e-20) + 1e-7)
    # Rhythm regularity: coefficient of variation of inter-onset intervals
    # (a clock, drips, knocks are never perfectly periodic).
    on = fr.onsets(m)
    iois = np.diff(on) if len(on) > 2 else np.array([])
    cv = float(np.std(iois) / np.mean(iois)) if len(iois) > 1 else 0.0
    return np.concatenate([mfcc_mean, mfcc_std, desc, mod, [air, math.log1p(3.0 * cv)]])


# ---------------------------------------------------------------- data

def _rows(category: str) -> list[dict]:
    with (ESC / "meta" / "esc50.csv").open(encoding="utf-8") as f:
        return [r for r in csv.DictReader(f) if r["category"] == category]


def real_clips(category: str) -> list[tuple[int, np.ndarray]]:
    out = []
    for row in _rows(category):
        x, rate = fr.read_wav_bytes((ESC / "audio" / row["filename"]).read_bytes())
        out.append((int(row["fold"]), fr.resample(x, rate)))
    return out


@functools.lru_cache(maxsize=16)
def real_set(category: str) -> dict:
    """Features, fold and Freesound source file of every real clip."""
    return {"features": np.array([features(x) for _, x in real_clips(category)]),
            "folds": np.array([int(r["fold"]) for r in _rows(category)]), "sources": np.array([r["src_file"] for r in _rows(category)])}


def clip_frames(doc: dict) -> int:
    return min(5 * SR, int(doc.get("render", {}).get("duration_frames", 5 * SR)))


def synth_clips(doc: dict, renders: int, binary: "Path | fr.Renderer", seed_base: int = fr.REPORT_SEED_BASE,
                chain: dict | None = None) -> list[np.ndarray]:
    """Renders of one document that differ in nothing but the project seed."""
    rend = binary if isinstance(binary, fr.Renderer) else fr.Renderer(binary)
    ys = rend.render_seeds(RC.wrap(doc, chain), clip_frames(doc), seed_base, renders)
    return [y for y in ys if y is not None and np.any(y)]


# ---------------------------------------------------------------- metrics

Z_LIMIT = 6.0


def set_distance(A: np.ndarray, B: np.ndarray, mu: np.ndarray, sd: np.ndarray) -> float:
    """Diagonal Frechet distance of standardised features. Values are clipped
    at +-6 s.d. of the real clips: "far outside" is all that can be said there,
    and one clip must not decide the distance of the whole set."""
    a, b = (np.clip((v - mu) / sd, -Z_LIMIT, Z_LIMIT) for v in (A, B))
    return float(np.mean((a.mean(0) - b.mean(0)) ** 2 + (a.std(0) - b.std(0)) ** 2))


def detect(real: np.ndarray, synth: np.ndarray, sources: np.ndarray) -> dict:
    """Real (held-out clips only) vs synthetic; clips of one source file stay
    on one side of every split and are resampled together."""
    from sklearn.model_selection import StratifiedGroupKFold  # noqa: PLC0415
    X = np.vstack([real, synth])
    y = np.r_[np.zeros(len(real), int), np.ones(len(synth), int)]
    g = np.array([f"real:{s}" for s in sources] + [f"synth:{i}" for i in range(len(synth))])
    folds = min(5, len(set(sources)))
    splits = list(StratifiedGroupKFold(folds, shuffle=True, random_state=0).split(X, y, g))
    out = {k: R.grouped_auc(y, R.cross_validated(X, y, splits, make), g, stratify=True) for k, make in R.classifiers().items()}
    return {**out, "verdict": R.verdict(out, len(set(sources))), "real_clips": len(real), "sources": len(set(sources))}


def variation(synth: np.ndarray, real: np.ndarray, sources: np.ndarray, mu: np.ndarray, sd: np.ndarray) -> dict:
    """Differences between renders of one file vs differences between real
    clips. `pair` = median distance of two clips (rms over standardised
    features): of two renders, of two clips cut from the same source file
    (same object, same place, another moment - what a preset with a fixed
    object should resemble), and of clips from different sources (other
    objects, rooms and microphones - more than one preset has to cover).
    `sd_ratio` = median over features of s.d. renders / s.d. real clips."""
    def pairs(F, keep):
        Z = np.clip((F - mu) / sd, -Z_LIMIT, Z_LIMIT)
        d = [float(np.sqrt(np.mean((Z[i] - Z[j]) ** 2))) for i in range(len(Z)) for j in range(i) if keep(i, j)]
        return round(float(np.median(d)), 3) if d else None
    return {"pair_renders": pairs(synth, lambda i, j: True),
            "pair_same_source": pairs(real, lambda i, j: sources[i] == sources[j]),
            "pair_other_source": pairs(real, lambda i, j: sources[i] != sources[j]),
            "sd_ratio": round(float(np.median(synth.std(0) / sd)), 3)}


def evaluate_class(category: str, doc: dict, renders: int, binary: Path, chain: dict | None = None,
                   seed_base: int = fr.REPORT_SEED_BASE, name: str | None = None) -> dict:
    real = real_set(category)
    Fr, folds, sources = real["features"], real["folds"], real["sources"]
    tune, late = np.isin(folds, TUNE_FOLDS), np.isin(folds, HELDOUT_FOLDS)
    held = Fr[late]
    mu, sd = Fr.mean(0), Fr.std(0) + 1e-6
    rend = fr.Renderer(binary)
    Fs = np.array([features(x) for x in synth_clips(doc, renders, rend, seed_base, chain)])
    d_real = max(set_distance(Fr[tune], held, mu, sd), 1e-6)
    d_syn = set_distance(Fs, held, mu, sd)
    # Sampling error of the ratio: the same number from halves of the renders.
    halves = [set_distance(Fs[i::2], held, mu, sd) / d_real for i in (0, 1)] if len(Fs) >= 8 else []
    z = np.abs((Fs.mean(0) - held.mean(0)) / sd)
    out = {"class": category, "preset": name or doc.get("name"), "real_clips": len(Fr), "heldout_clips": int(late.sum()),
           "synth_clips": len(Fs), "seeds": {"first": seed_base, "count": renders}, "recording_chain": chain,
           "distance_real_vs_real": round(d_real, 3), "distance_synth_vs_real": round(d_syn, 3), "ratio": round(d_syn / d_real, 2),
           "ratio_halves": [round(h, 2) for h in halves],
           "detector": detect(held, Fs, sources[late]), "variation": variation(Fs, Fr, sources, mu, sd),
           "furthest_features": [{"feature": FEATURE_NAMES[i], "z": round(float(z[i]), 2)} for i in np.argsort(-z)[:5]]}
    if chain:
        clean = np.array([features(x) for x in synth_clips(doc, renders, rend, seed_base)])
        out["ratio_without_chain"] = round(set_distance(clean, held, mu, sd) / d_real, 2)
    return out


def warn_unsupported(doc: dict, binary: Path) -> dict:
    """Says so when the file carries performance variation this engine ignores."""
    support = fr.performance_support(binary)
    used = {"variation": any(isinstance(m, dict) and m.get("variation", 0) for m in (doc.get("macros") or {}).values()),
            "jitter_ms": any(e.get("jitter_ms", 0) for e in doc.get("events", []))}
    for k, u in used.items():
        if u and not support[k]:
            print(f"  WARNING: {doc.get('name')} uses `{k}`, which this engine ignores; its renders vary less than intended", file=sys.stderr)
    return support


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("report")
    r.add_argument("--renders", type=int, default=24)
    r.add_argument("--classes", nargs="*", default=None)
    r.add_argument("--presets-dir", default=str(ROOT / "presets"), help="also: python/evaluation/candidates/esc50")
    r.add_argument("--no-chain", action="store_true", help="ignore the recording chains stored in <preset>.eval.json")
    r.add_argument("--binary", default=None)
    r.add_argument("--json", default=None)
    args = ap.parse_args()
    if not (ESC / "meta" / "esc50.csv").is_file():
        print(f"ESC-50 not found at {ESC} (download it locally first)", file=sys.stderr)
        return 1
    binary = fr.find_binary(args.binary)
    rows = []
    for cat, preset in MAPPING.items():
        if args.classes and cat not in args.classes:
            continue
        path = Path(args.presets_dir) / f"{preset}.sfgraph.json"
        if not path.is_file():
            print(f"{cat:16s} -> no {path.name} in {args.presets_dir}", file=sys.stderr)
            continue
        doc = json.loads(path.read_text(encoding="utf-8"))
        warn_unsupported(doc, binary)
        res = evaluate_class(cat, doc, args.renders, binary, None if args.no_chain else RC.load(path), name=preset)
        rows.append(res)
        d, v = res["detector"], res["variation"]
        print(f"{cat:16s} -> {preset:24s} ratio {res['ratio']:6.2f} (halves {'/'.join(map(str, res['ratio_halves']))}"
              + (f", without chain {res['ratio_without_chain']}" if "ratio_without_chain" in res else "") + ")  AUC "
              + ", ".join(f"{k} {d[k]['auc']:.2f} [{d[k]['ci95'][0]:.2f}-{d[k]['ci95'][1]:.2f}]" for k in ("logistic", "forest"))
              + f"  worst {', '.join(w['feature'] + ' ' + str(w['z']) for w in res['furthest_features'][:3])}\n"
              f"{'':16s}    variation: renders {v['pair_renders']} | real same source {v['pair_same_source']} | "
              f"real other sources {v['pair_other_source']} | s.d. ratio {v['sd_ratio']}", flush=True)
    if args.json:
        Path(args.json).write_text(json.dumps(rows, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
