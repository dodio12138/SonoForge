#!/usr/bin/env python3
"""How different is one hit from the next? Real recordings vs presets.

Three numbers per set of hits on the same object:
  level sd   standard deviation of the hit level, dB
  shape sd   standard deviation of the 1/3-octave spectrum (each hit relative
             to its own loudest band), dB, averaged over the bands within 40 dB
             of the loudest one
  xcorr      largest normalised cross-correlation of two hits over all lags,
             averaged over all pairs (1 = the same waveform again)
Standard deviations use n - 1: recordings offer 3-8 hits, and the biased
estimate would call them 10-20 % steadier than they are.

Hits come from
  recording  repeated blows inside one file (rebounds of one gesture are not
             repeats: they get weaker by themselves, such files give no value)
  triggers   several triggers inside one render of a preset
  seeds      the same trigger rendered with different project seeds
A preset whose "triggers" are identical but whose "seeds" differ repeats itself
inside a game; both columns must be near the recording.

calibrate() sets a physics node's velocity / position / contact / mode jitter
so that the preset's three numbers match the target. It matches: too much
variation costs as much as too little.

    python3 python/evaluation/per_hit.py [--presets-dir presets] [--json out.json]
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "optimization"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_reference as fr  # noqa: E402

SR = fr.SAMPLE_RATE
HIT_S = 0.5                   # longest part of a hit that is compared
MIN_HIT_S = 0.08
THIRD_EDGES = 60.0 * 2.0 ** (np.arange(0, 25) / 3.0)

# Used for objects whose recording holds a single hit: the middle of what the
# repeated blows in the reference recordings show (wooden door, iron door, clock).
TYPICAL = {"level_sd_db": 1.8, "shape_sd_db": 2.5, "xcorr": 0.76, "typical": True}
# What counts as a noticeable miss of each number.
TOLERANCE = {"level_sd_db": 0.4, "shape_sd_db": 0.5, "xcorr": 0.06}
KNOBS = {"velocity_jitter": (0.0, 1.0), "position_jitter": (0.0, 1.0), "contact_jitter": (0.0, 0.8),
         "mode_jitter_cents": (0.0, 40.0), "noise_jitter_db": (0.0, 6.0)}      # those the engine's node has


def third_octaves(hit: np.ndarray) -> np.ndarray:
    fade = np.hanning(2 * len(hit))[len(hit):]          # starts at 1: the attack stays, the cut end does not click
    p = np.abs(np.fft.rfft(hit * fade)) ** 2
    f = np.fft.rfftfreq(len(hit), 1 / SR)
    return np.array([10 * np.log10(p[(f >= a) & (f < b)].sum() + 1e-20) for a, b in zip(THIRD_EDGES[:-1], THIRD_EDGES[1:])])


def hit_stats(hits: list[np.ndarray]) -> dict | None:
    hits = [np.asarray(h, dtype=float) for h in hits if np.any(h)]
    if len(hits) < 2:
        return None
    n = min(len(h) for h in hits)
    H = np.stack([h[:n] for h in hits])
    level = 10 * np.log10(np.mean(H ** 2, axis=1))
    T = np.stack([third_octaves(h) for h in H])
    T = T - T.max(axis=1, keepdims=True)
    active = T.mean(axis=0) > -40.0
    m = 1
    while m < 2 * n:
        m *= 2
    F = np.fft.rfft(H, m, axis=1)
    e = np.sqrt(np.sum(H ** 2, axis=1))
    xc = [np.fft.irfft(F[i] * np.conj(F[j]), m).max() / (e[i] * e[j]) for i in range(len(H)) for j in range(i)]
    return {"level_sd_db": round(float(level.std(ddof=1)), 2), "shape_sd_db": round(float(T[:, active].std(axis=0, ddof=1).mean()), 2),
            "xcorr": round(float(np.mean(xc)), 3), "level_range_db": round(float(np.ptp(level)), 1),
            "hits": len(H), "seconds": round(n / SR, 3)}


def cut_hits(x: np.ndarray, limit: int = 8) -> list[np.ndarray]:
    """Hits of a recording or a periodic render: onset to next onset."""
    m = fr.highpass(x.mean(axis=1) if x.ndim == 2 else x)
    on = fr.onsets(m)
    out = []
    for a, b in zip(on, on[1:] + [len(m)]):
        n = min(int(HIT_S * SR), b - a)
        if n >= int(MIN_HIT_S * SR):
            out.append(m[a:a + n])
    return out[:limit]


def repeated_gesture(hits: list[np.ndarray]) -> bool:
    """Separate blows rather than the rebounds of one: at least three, of
    comparable strength, not steadily decreasing."""
    if len(hits) < 3:
        return False
    n = min(len(h) for h in hits)
    lv = np.array([10 * np.log10(np.mean(h[:n] ** 2) + 1e-20) for h in hits])
    return bool(np.ptp(lv) < 12.0 and not np.all(np.diff(lv) < -1.0))


def recording_stats(x: np.ndarray) -> dict | None:
    """Spread of the repeated blows in a recording; None when there are none.
    Sounds that hardly correlate (< 0.5) are different events (a touch, then
    the set-down), not the same blow again."""
    hits = cut_hits(x)
    s = hit_stats(hits) if repeated_gesture(hits) else None
    return s if s is not None and s["xcorr"] >= 0.5 else None


# ---------------------------------------------------------------- presets

def _struck(doc: dict) -> dict | None:
    """The event port a hit goes to, or None (continuous / clockwork presets)."""
    return doc["events"][0]["target"] if doc.get("events") else None


def _single(doc: dict, frames: list[int], total: int) -> dict:
    """The preset struck at `frames` with its nominal parameters (gesture
    automation removed, so that only the engine's own variation is left)."""
    d = json.loads(json.dumps(doc))
    first = d["events"][0]
    keep = {k: v for k, v in first.items() if k not in ("frame", "event_id")}
    d["events"] = [{**keep, "frame": int(f), "event_id": k + 1} for k, f in enumerate(frames)]
    d["automation"] = []
    d["render"] = {"mode": "fixed", "duration_frames": int(total)}
    return d


def _ring(doc: dict, renderer: "fr.Renderer") -> float:
    """Seconds until one hit has decayed by 50 dB (at most 5)."""
    y = renderer.render(_single(doc, [0], 5 * SR), 5 * SR)
    if y is None or not np.any(y):
        return 1.0
    hop = SR // 50
    e = np.sqrt(np.mean(y[: len(y) // hop * hop].reshape(-1, hop) ** 2, axis=1))
    return float((np.nonzero(e > e.max() * 10 ** (-50 / 20))[0][-1] + 1) * hop / SR)


def preset_hits(doc: dict, renderer: "fr.Renderer", mode: str = "triggers", hits: int = 8, seconds: float = HIT_S,
                seeds: int = 1, seed_base: int = fr.TUNE_SEED_BASE, gap_s: float | None = None) -> list[list[np.ndarray]]:
    """Sets of hits (one set per project seed; one set in all for "seeds")."""
    n = int(min(seconds, HIT_S) * SR)
    lead = 240                                               # 5 ms before the trigger
    if _struck(doc) is None:                                 # clockwork / continuous: cut at the onsets
        # A slow clock needs a long render: 8 ticks leave +-25 % on every s.d.
        rate = max([float(q["parameters"].get("rate_hz", 0.0)) for q in doc["nodes"] if q["parameters"].get("pattern") == "periodic"] or [0.0])
        total = int(np.clip(17.0 / rate if rate > 0 else 6.0, 6.0, 12.0) * SR)
        ys = renderer.render_seeds({**doc, "events": []}, total, seed_base, seeds)
        return [cut_hits(y, max(hits, 16)) for y in ys if y is not None and np.any(y)]
    if mode == "seeds":
        ys = renderer.render_seeds(_single(doc, [lead], n + lead), n + lead, seed_base, hits)
        return [[fr.highpass(y) for y in ys if y is not None and np.any(y)]]
    gap = int((gap_s or max(HIT_S, 1.2 * _ring(doc, renderer))) * SR) + lead
    d = _single(doc, [lead + k * gap for k in range(hits)], hits * gap)
    out = []
    for y in renderer.render_seeds(d, hits * gap, seed_base, seeds):
        if y is not None and np.any(y):
            y = fr.highpass(y)
            out.append([y[k * gap:k * gap + n + lead] for k in range(hits)])
    return out


def preset_stats(doc: dict, renderer: "fr.Renderer", mode: str = "triggers", **kw) -> dict | None:
    """hit_stats averaged over the sets of preset_hits."""
    rows = [r for r in (hit_stats(h) for h in preset_hits(doc, renderer, mode, **kw)) if r]
    if not rows:
        return None
    return {"level_sd_db": round(float(np.mean([r["level_sd_db"] for r in rows])), 2),
            "shape_sd_db": round(float(np.mean([r["shape_sd_db"] for r in rows])), 2),
            "xcorr": round(float(np.mean([r["xcorr"] for r in rows])), 3),
            # Far above ~4 s.d.: single hits explode (an unstable contact), which is not variation.
            "level_range_db": max(r["level_range_db"] for r in rows), "hits": int(sum(r["hits"] for r in rows))}


# ---------------------------------------------------------------- calibration

def mismatch(stats: dict | None, target: dict) -> float:
    """Misses in units of the tolerances, squared and beyond 2 linear (one
    number that cannot be reached must not drown the others); 0 = the
    recording's spread. With only a typical target, a low correlation is no
    miss: noisy contacts (a stone, a blade) are legitimately less alike."""
    if stats is None:
        return 1e6
    cost = 0.0
    for k, tol in TOLERANCE.items():
        z = (stats[k] - target[k]) / tol
        if k == "xcorr" and target.get("typical") and z < 0:
            continue
        cost += z * z if abs(z) <= 2.0 else 4.0 * abs(z) - 4.0
    return float(cost)


def calibrate(doc: dict, binary: Path, target: dict | None = None, node_id: str = "object", seeds: int = 2, hits: int = 8,
              passes: int = 4, max_evals: int = 90, step: float = 0.25) -> dict:
    """Pattern search over the hit-to-hit parameters of a physics node. Ties
    go to the smaller setting (weak penalty on every knob). step: first step,
    as a fraction of every knob's range."""
    target = dict(target or TYPICAL)
    target = {**{k: float(target[k]) for k in TOLERANCE}, "typical": bool(target.get("typical", False))}
    doc = json.loads(json.dumps(doc))
    node = fr._node(doc, node_id)
    renderer = fr.Renderer(binary)
    desc = fr.registry(binary).get((node["type"], node.get("node_version", 1)), {}) if node else {}
    ranges = {p["id"]: (p["minimum"], p["maximum"]) for p in desc.get("parameters", []) if "minimum" in p}
    defaults = {p["id"]: p["default"] for p in desc.get("parameters", [])}
    bound = {(b["target"]["node"], b["target"]["parameter"]) for b in doc.get("bindings", [])}
    knobs = {k: (max(lo, ranges[k][0]), min(hi, ranges[k][1])) for k, (lo, hi) in KNOBS.items()
             if k in ranges and (node_id, k) not in bound}
    # Only strikes have hit-to-hit knobs (friction has a speed gesture instead).
    if not knobs or "velocity_jitter" not in ranges:
        return {"document": doc, "target": target, "before": None, "after": None, "evaluations": 0, "values": {}}
    gap = max(HIT_S, 1.2 * _ring(doc, renderer)) if _struck(doc) else None
    p = node["parameters"]
    x = {k: float(np.clip(p.get(k, defaults[k]), lo, hi)) for k, (lo, hi) in knobs.items()}
    evals = 0

    def measure(values: dict) -> tuple[float, dict | None]:
        nonlocal evals
        evals += 1
        p.update({k: round(v, 5) for k, v in values.items()})
        s = preset_stats(doc, renderer, hits=hits, seeds=seeds, gap_s=gap)
        effort = sum(((v - knobs[k][0]) / (knobs[k][1] - knobs[k][0])) ** 2 for k, v in values.items())
        return mismatch(s, target) + 0.1 * effort, s

    cost, before = measure(x)
    stats = before
    # A start from moderate values too: from all-zero single steps look alike.
    mid = {k: lo + 0.3 * (hi - lo) for k, (lo, hi) in knobs.items()}
    c, s = measure(mid)
    if c < cost:
        x, cost, stats = mid, c, s
    for _ in range(passes):
        for k, (lo, hi) in knobs.items():
            for sign in (1, -1):
                trial = {**x, k: float(np.clip(x[k] + sign * step * (hi - lo), lo, hi))}
                if trial[k] == x[k] or evals >= max_evals:
                    continue
                c, s = measure(trial)
                if c < cost:
                    x, cost, stats = trial, c, s
                    break
        step *= 0.5
    p.update({k: round(v, 5) for k, v in x.items()})
    return {"document": doc, "target": target, "before": before, "after": stats, "mismatch": round(mismatch(stats, target), 2),
            "evaluations": evals, "values": {k: p[k] for k in knobs}}


# ---------------------------------------------------------------- table

def table(presets_dir: Path, binary: Path, names: list[str] | None = None) -> list[dict]:
    import realism as R  # noqa: PLC0415
    renderer = fr.Renderer(binary)
    rows = []
    for path, doc, cal in R.calibrated_presets(presets_dir):
        name = path.name.removesuffix(".sfgraph.json")
        if names and name not in names:
            continue
        x = R.load_reference(cal["stem"])
        real = recording_stats(x) if x is not None else None
        seconds = real["seconds"] if real else HIT_S
        # Held-out seeds: calibrate() uses the tuning seeds.
        kw = {"seconds": seconds, "seed_base": fr.REPORT_SEED_BASE}
        node = fr._node(doc, "object")
        continuous = _struck(doc) is None and not (node and node["parameters"].get("pattern") == "periodic")
        trig = None if continuous else preset_stats(doc, renderer, "triggers", seeds=2, **kw)
        seed = None if continuous or _struck(doc) is None else preset_stats(doc, renderer, "seeds", **kw)
        rows.append({"preset": name, "reference": cal["stem"], "recording": real, "triggers": trig, "seeds": seed})
    return rows


def print_table(rows: list[dict]) -> None:
    def cell(s):
        return f"{s['level_sd_db']:5.2f} {s['shape_sd_db']:5.2f} {s['xcorr']:6.3f}" if s else f"{'-':>5} {'-':>5} {'-':>6}"
    print(f"{'':26s} {'recording':>18s}   {'same render':>18s}   {'other seeds':>18s}")
    print(f"{'preset':26s} " + "   ".join(["level shape  xcorr"] * 3))
    for r in rows:
        print(f"{r['preset']:26s} {cell(r['recording'])}   {cell(r['triggers'])}   {cell(r['seeds'])}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("presets", nargs="*", help="preset names (default: every calibrated preset)")
    ap.add_argument("--presets-dir", default=str(ROOT / "presets"))
    ap.add_argument("--binary", default=None)
    ap.add_argument("--json", default=None)
    args = ap.parse_args()
    rows = table(Path(args.presets_dir).resolve(), fr.find_binary(args.binary), args.presets or None)
    print_table(rows)
    if args.json:
        Path(args.json).write_text(json.dumps(rows, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
