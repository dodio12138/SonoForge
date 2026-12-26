#!/usr/bin/env python3
"""How close is a preset to a recording, with the luck of the draw removed?

fit_reference.score() asks how much a render resembles *one* take. No
generator with natural variation can score high there: a perfect model of the
sound still differs from that take as much as another real take does, and
the best way to gain points is to stop varying. That is the wrong target.

This is the energy score (Gneiting & Raftery 2007; as a loss for audio:
Gritsenko et al. 2020, "A Spectral Energy Distance for Parallel Speech
Synthesis", arXiv 2008.01160, eq. 7), for a recording x and independent renders
y, y' (project seeds):

    misfit = E d(x, y) - 1/2 E d(y, y')  -  1/2 E d(x, x')
             distance    model's own       real takes' own
                         spread            spread

The first two terms are a proper scoring rule: on average they are smallest
for the generator the recording came from. Too little variation costs as much
as a wrong sound, and extra variation cannot buy points. (Dividing the plain
score by "what the model scores against itself" would reward extra variation.)
The last term does not depend on the preset; it only sets the zero.
It needs several takes of the same object. Where the recording holds repeated
hits they are used; otherwise the median of the recordings that have some
(`floor: typical`), a guess that shifts all presets of such recordings alike.

    fair score = 100 exp(-max(0, misfit) / 2.5)       (the scale of score())

Properness needs a distance of negative type. d is a weighted L1 distance
between fixed vectors: unlike fit_reference.distance(), noise floor, active
frames and usable decay come from the recording alone, not from the pair.

100 does not mean "sounds real": only that these features cannot tell the
preset from another take. One recording also leaves an error of its own; see
`uncertainty`.

    python3 python/evaluation/fair_score.py [presets ...] [--seeds 16] [--json out.json]
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "optimization"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_reference as fr  # noqa: E402

PARTS = {"spectrum": 1.0, "bands": 1.0, "decay": 0.7, "centroid": 0.5, "attack": 0.5, "stereo": 0.5}


class Space:
    """Maps features() to vectors whose L1 distance is the sound distance."""

    def __init__(self, ref: dict):
        self.ref, self.frames, self.floor = ref, len(ref["band_power"]), ref["noise"]
        self.active = fr._view(ref, self.floor, self.frames)["active"]
        remaining = (np.arange(len(ref["edc"]))[::-1] + 1) * (fr.SAMPLE_RATE // 100)
        ok = ref["edc"] > 4.0 * ref["noise_rate"] * remaining
        self.decay = max(10, int(np.argmin(ok)) if not ok.all() else len(ok))
        self.slices: dict[str, slice] = {}
        self.x = self(ref)

    def __call__(self, f: dict) -> np.ndarray:
        def fit(a, n):
            return a[:n] if len(a) >= n else np.concatenate([a, np.zeros((n - len(a), *a.shape[1:]))])
        v = fr._view({**f, "band_power": fit(f["band_power"], self.frames)}, self.floor, self.frames)
        edc = fr._db(fit(f["edc"], self.decay), 1.0)
        blocks = {"spectrum": [v["spectrum"] / 20], "bands": [v["bands"].ravel() / 20], "decay": [edc / 20],
                  "centroid": [v["centroid"][self.active]], "attack": [f["attack_env"] / 20, f["click"] / 20]}
        if "stereo" in self.ref and "stereo" in f:
            blocks["stereo"] = [f["stereo"] / 20]
        out, at = [], 0
        for name, parts in blocks.items():
            w = np.concatenate([PARTS[name] * p / max(1, len(p)) for p in parts])
            self.slices[name] = slice(at, at + len(w))
            at += len(w)
            out.append(w)
        return np.concatenate(out)

    def part_sums(self, diff: np.ndarray) -> np.ndarray:
        return np.array([diff[s].sum() for s in self.slices.values()])


def half_spread(V: list[np.ndarray], space: Space) -> np.ndarray:
    """1/2 E d(v, v') per part, over all distinct pairs (unbiased)."""
    pairs = [space.part_sums(np.abs(V[i] - V[j])) for i in range(len(V)) for j in range(i)]
    return 0.5 * np.mean(pairs, axis=0)


def real_takes(recording: np.ndarray) -> list[np.ndarray]:
    """Repeated blows on the same object inside one recording (stereo kept)."""
    import per_hit  # noqa: PLC0415
    mono = recording.mean(axis=1) if recording.ndim == 2 else recording
    if per_hit.recording_stats(recording) is None:
        return []
    on = fr.onsets(mono)
    ends = on[1:] + [len(mono)]
    n = min(e - o for o, e in zip(on, ends) if e - o >= int(0.08 * fr.SAMPLE_RATE))
    n = min(n, fr.SAMPLE_RATE // 2)
    return [recording[o:o + n] for o, e in zip(on, ends) if e - o >= n]


def real_floor(recording: np.ndarray) -> np.ndarray | None:
    """1/2 E d(x, x') per part from the recording's own repeats, or None."""
    takes = real_takes(recording)
    if len(takes) < 3:
        return None
    rows, noise = [], fr.measure_noise(recording)
    for k in range(len(takes)):        # every take once as the reference that fixes the masks
        F = [fr.features(t, noise=noise) for t in takes]
        s = Space(F[k])
        rows.append(half_spread([s(f) for f in F], s))
    return np.mean(rows, axis=0)


def evaluate(renders: list[np.ndarray], ref: np.ndarray, noise: np.ndarray, floor: np.ndarray | float = 0.0) -> dict:
    """The fair score of `renders` (>= 2 independent ones) against `ref`."""
    space = Space(fr.features(ref, noise=noise))
    V = [space(fr.features(y)) for y in renders if y is not None and np.any(y)]
    if len(V) < 2:
        raise ValueError("the fair score needs at least two sounding renders")
    to_ref = np.array([space.part_sums(np.abs(v - space.x)) for v in V])
    own = half_spread(V, space)
    names = list(space.slices)
    floor = np.broadcast_to(np.asarray(floor, dtype=float), (len(names),)) if np.ndim(floor) == 0 else np.asarray(floor)[: len(names)]
    parts = to_ref.mean(axis=0) - own - floor
    misfit = float(parts.sum())
    # What one take does to the number: treat each render as the recording.
    if len(V) > 3:
        D = np.array([[np.abs(a - b).sum() for b in V] for a in V])
        luck = float(np.std(D.sum(axis=1) / (len(V) - 1), ddof=1))
    else:
        luck = float("nan")
    return {"fair": round(to_fair(misfit), 1), "misfit": round(misfit, 4), "energy_score": round(float(to_ref.sum(axis=1).mean() - own.sum()), 4),
            "plain": round(100.0 * math.exp(-float(to_ref.sum(axis=1).mean()) / fr.SCORE_SCALE), 1),
            "model_spread": round(float(own.sum()), 4), "real_spread": round(float(np.sum(floor)), 4),
            "uncertainty": round(to_fair(misfit) * luck / fr.SCORE_SCALE, 1),
            "misfit_parts": {n: round(float(p), 3) for n, p in zip(names, parts)}, "renders": len(V)}


def to_fair(misfit: float) -> float:
    return 100.0 * math.exp(-max(0.0, misfit) / fr.SCORE_SCALE)


def calibrated() -> list[tuple[str, dict, dict]]:
    import realism  # noqa: PLC0415
    return [(p.name.removesuffix(".sfgraph.json"), d, c) for p, d, c in realism.calibrated_presets(ROOT / "presets")]


def floors(items: list | None = None) -> tuple[dict[str, np.ndarray], np.ndarray]:
    """({recording: floor}, typical floor = median over those recordings)."""
    import physics_fit as pf  # noqa: PLC0415
    own = {}
    for _, _, cal in items or calibrated():
        f = real_floor(pf.load_recording(cal))
        if f is not None:
            own[cal["reference"]] = f
    if not own:
        raise RuntimeError("no local recording with repeated hits: the real spread is unknown")
    k = min(len(f) for f in own.values())
    return own, np.median([f[:k] for f in own.values()], axis=0)


def score_preset(doc: dict, cal: dict, binary: Path, own: dict, typical: np.ndarray, seeds: int = 16,
                 seed_base: int = fr.REPORT_SEED_BASE) -> dict:
    import physics_fit as pf  # noqa: PLC0415
    o = fr.Objective(pf.load_recording(cal), binary, cal.get("segment", "all"), seeds, seed_base)
    f = own.get(cal["reference"])
    return {**evaluate(o.renders(doc), o.ref, o.noise, typical if f is None else f), "floor": "typical" if f is None else "own"}


def _job(a):
    name, doc, cal, binary, own, typical, seeds = a
    return name, score_preset(doc, cal, binary, own, typical, seeds)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("presets", nargs="*")
    ap.add_argument("--seeds", type=int, default=16)
    ap.add_argument("--jobs", type=int, default=min(6, os.cpu_count() or 1))
    ap.add_argument("--binary", default=None)
    ap.add_argument("--json", type=Path, default=None)
    ap.add_argument("--write", action="store_true", help="store the result in the presets (metadata.calibration.fair)")
    args = ap.parse_args()
    binary = fr.find_binary(args.binary).resolve()
    items = calibrated()
    own, typical = floors(items)
    jobs = [(n, d, c, binary, own, typical, args.seeds) for n, d, c in items if not args.presets or n in args.presets]
    with ProcessPoolExecutor(args.jobs) as ex:
        rows = dict(ex.map(_job, jobs))
    print(f"{'preset':24s} plain   fair  +-   spread: model / real      largest misfits")
    for n, r in sorted(rows.items(), key=lambda q: q[1]["fair"]):
        worst = sorted(r["misfit_parts"].items(), key=lambda q: -q[1])[:2]
        print(f"{n:24s} {r['plain']:5.1f}  {r['fair']:5.1f} {r['uncertainty']:4.1f}   {r['model_spread']:.2f} / {r['real_spread']:.2f} ({r['floor']:7s})   "
              + ", ".join(f"{k} {v:+.2f}" for k, v in worst))
    print(f"{'mean':24s} {np.mean([r['plain'] for r in rows.values()]):5.1f}  {np.mean([r['fair'] for r in rows.values()]):5.1f}")
    if args.write:
        for n, r in rows.items():
            p = ROOT / "presets" / f"{n}.sfgraph.json"
            d = json.loads(p.read_text(encoding="utf-8"))
            d["metadata"]["calibration"]["fair"] = r
            p.write_text(json.dumps(d, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.json:
        args.json.write_text(json.dumps(rows, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
