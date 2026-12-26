#!/usr/bin/env python3
"""Class-level calibration against ESC-50 (tune on folds 1-3, report on 4-5).

Instead of matching one recording, a preset is tuned so that the *set* of
sounds it produces is distributed like the real recordings of a class: the
objective is the diagonal Frechet distance of esc50_bench.features between
N renders and the tuning folds.

What is scored is the file. The renders of one candidate differ only in the
project seed; everything a performer varies is written into the document:
  macros.<id>.variation   s.d. as a fraction of the macro's range (0-0.5),
                          normal, truncated, drawn by the engine from the
                          project seed and the macro id
  events[].jitter_ms      each trigger up to this much early or late (uniform)
An engine without these fields ignores them; then the corresponding dimensions
are left out of the search and the log says so.

The recording chain (microphone, noise, codec) is tuned along with the preset,
because the real clips have one, but it is not part of the preset: it is
wrapped around it for rendering (recording_chain.py) and saved separately in
<preset>.eval.json. The report gives the distance with and without it.

Search dimensions: the preset's float macros, `@variation`, optional node
parameters, slow intensity drift, and for event-based presets
  @hits=1:6        number of hits per clip (knock sequences, clock ticks ...)
  @interval_ms=..  spacing of those hits
  @jitter_ms       their timing jitter

Data hygiene
  folds 1-3, seeds 1000...     the search
  folds 1-3, seeds 500000...   choosing between the finalists of all --runs
                               (and against the current preset)
  folds 4-5, seeds 900000...   the report. Never use it to choose.

    python3 python/optimization/set_fit.py door_wood_knock [--evals 240] [--renders 12] [--runs 1]
"""
from __future__ import annotations

import argparse
import json
import math
import sys
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "evaluation"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import esc50_bench as EB  # noqa: E402
import fit_reference as fr  # noqa: E402
import recording_chain as RC  # noqa: E402

OUT = ROOT / "python" / "evaluation" / "candidates" / "esc50"

# Extra node parameters / gesture dimensions per class (beyond the macros).
EXTRA = {
    "door_wood_knock": ["@hits=1:6", "@interval_ms=100:450", "object.contact_ms=0.05:8", "object.click_db=-60:6",
                        "object.noise_db=-30:20", "object.decay_scale=0.3:3", "object.timing_jitter_ms=0:80", "object.contact_jitter=0:0.8", "object.mode_jitter_cents=0:60", "object.wobble_cents=0:40"],
    "clock_tick": ["object.rate_hz=0.5:8", "object.cluster=1:6", "object.cluster_ms=0.5:80", "object.contact_ms=0.02:5",
                   "object.click_db=-60:6", "object.decay_scale=0.3:3", "object.rate_jitter", "object.swing=0:0.4",
                   "object.accent_gain", "object.velocity_jitter", "object.position_jitter", "object.timing_jitter_ms=0:80", "object.contact_jitter=0:0.8", "object.mode_jitter_cents=0:60", "object.wobble_cents=0:40", "object.rate_wander=0:0.4"],
    "glass_breaking": ["blast_like@crack", "object.fragments=2:12", "object.grain_ms=150:2500", "object.contact_ms=0.01:1",
                       "object.click_db=-40:12", "object.noise_db=-20:20", "object.fragment_spread", "object.timing_jitter_ms=0:80", "object.contact_jitter=0:0.8", "object.mode_jitter_cents=0:60", "object.wobble_cents=0:40"],
    "water_drops": ["liquid.rate=0.3:8", "liquid.radius_min_mm=0.5:5", "liquid.radius_max_mm=1:10", "liquid.impact_db=-40:6",
                    "liquid.bubble_probability", "liquid.rise=0:0.4"],
    "pouring_water": ["liquid.rate=50:3000", "liquid.radius_min_mm=0.2:3", "liquid.radius_max_mm=1:15", "liquid.size_slope=0:4",
                      "liquid.hiss_db=-80:0", "liquid.vessel_q=1:20"],
    "thunderstorm": ["blast.channel_km=0.5:12", "blast.distance_m=300:8000", "blast.rumble_db=-40:12", "blast.rumble_s=1:15",
                     "blast.pulses=50:500"],
    "crackling_fire": ["crackle.density_hz=0.5:200", "crackle.size_ms=0.3:30", "crackle.brightness", "roar.spectrum",
                       "roar.slope_db_oct", "roar.corner_hz=60:6000", "roar.gustiness", "roar.gust_rate_hz=0.05:3"],
    "wind": ["wind.spectrum", "wind.slope_db_oct", "wind.corner_hz=60:6000", "wind.gustiness", "wind.gust_rate_hz=0.02:3",
             "wind.pitch_hz=80:6000", "wind.brightness"],
    "engine": ["engine.pipe_q=1:12", "engine.hunting_pct=0:6", "engine.rpm=500:4000", "engine.load", "engine.cylinders=1:8", "engine.irregularity", "engine.muffler_hz=200:6000",
               "engine.intake_db=-60:6", "engine.mech_db=-60:6"],
    "fireworks": ["@hits=1:6", "@interval_ms=150:1500", "blast.energy_kg=0.01:50", "blast.distance_m=20:2000",
                  "blast.rumble_db=-40:6", "blast.rumble_s=0.2:6"],
    "church_bells": ["@hits=1:6", "@interval_ms=400:2500", "object.pitch_scale=0.25:1.5", "object.decay_scale=0.5:4", "object.timing_jitter_ms=0:80", "object.contact_jitter=0:0.8", "object.mode_jitter_cents=0:60", "object.wobble_cents=0:40"],
}


def trigger_target(doc: dict) -> tuple[str, str] | None:
    for e in doc.get("events", []):
        return e["target"]["node"], e["target"]["port"]
    for n in doc["nodes"]:
        if n["type"] in ("sf.physics.impact", "sf.physics.blast", "sf.physics.liquid", "sf.physics.aero",
                         "sf.excitation.impact"):
            return n["id"], "trigger"
    return None


LEAD_FRAMES = 4800                  # first hit at 0.1 s: room for early triggers
MAX_JITTER_MS = 90.0                # < LEAD_FRAMES, so no trigger falls before the start


def space(doc: dict, binary: Path, category: str, support: dict | None = None) -> list[dict]:
    """support: fit_reference.performance_support(binary); dimensions the
    engine would ignore are not searched (None: assume it has both)."""
    support = support or {"variation": True, "jitter_ms": True}
    known = {(n["type"], p["id"]) for n in fr.registry(binary).values() for p in n["parameters"]}
    types = {n["id"]: n["type"] for n in doc["nodes"]}
    dims = fr.macro_space(doc)
    for d in dims:
        d["kind"] = "macro"
    specs = [s for s in EXTRA.get(category, []) if not s.startswith("@") and "@" not in s.split("=")[0][1:]]
    specs = [s for s in specs if (types.get(s.split(".")[0]), s.split("=")[0].split(".")[1]) in known]
    bound = {(b["target"]["node"], b["target"]["parameter"]) for b in doc.get("bindings", [])}
    specs = [s for s in specs if tuple(s.split("=")[0].split(".")) not in bound]
    room = next((n for n in doc["nodes"] if n["id"] == "room"), None)
    if room is not None and room["type"] == "sf.effect.room":
        specs += ["room.decay_s=0.05:3", "room.mix=0:0.8", "room.early", "room.damping", "room.size"]
    elif room is not None and room["type"] == "sf.effect.space":
        specs += ["room.distance_m=0.1:20", "room.reverb_db=-60:0", "room.t60_mid=0.1:4", "room.early_db=-40:6",
                  "room.floor_reflect"]
    specs = [s for s in specs if tuple(s.split("=")[0].split(".")) not in bound]
    for d in fr.param_space(doc, binary, specs):
        d["kind"] = "param"
        dims.append(d)
    for s in EXTRA.get(category, []):
        if s.startswith("@"):
            name, _, rng = s[1:].partition("=")
            lo, hi = (float(v) for v in rng.split(":"))
            dims.append({"id": "@" + name, "kind": "gesture", "lo": lo, "hi": hi, "int": name == "hits",
                         "log": name != "hits", "start": lo if name == "hits" else math.sqrt(lo * hi)})
    if support["jitter_ms"] and any(d["id"] == "@hits" for d in dims):
        dims.append({"id": "@jitter_ms", "kind": "gesture", "lo": 0.0, "hi": MAX_JITTER_MS, "int": False, "log": False, "start": 20.0})
    if support["variation"] and any(d["kind"] == "macro" for d in dims):
        dims.append({"id": "@variation", "kind": "gesture", "lo": 0.0, "hi": 0.3, "int": False, "log": False, "start": 0.08})
    # Natural intensity drift of the source itself (sf.utility.drift): part of the preset.
    for gid, lo, hi, lg, st in (("@drift_rate", 0.05, 5.0, True, 0.6), ("@drift_depth", 0.0, 12.0, False, 2.0),
                                ("@flutter_hz", 3.0, 40.0, True, 12.0), ("@flutter_db", 0.0, 10.0, False, 0.5)):
        dims.append({"id": gid, "kind": "gesture", "lo": lo, "hi": hi, "int": False, "log": lg, "start": st})
    # Recording chain: evaluation only.
    for pid, (lo, hi, lg, st) in RC.RANGES.items():
        dims.append({"id": "@chain." + pid, "kind": "chain", "lo": lo, "hi": hi, "int": False, "log": lg, "start": st})
    dims.append({"id": "@chain.noise_color", "kind": "chain", "enum": list(RC.NOISE_COLORS), "lo": 0.0, "hi": 3.0,
                 "int": False, "log": False, "start": 1.5})
    return dims


def value(d: dict, u: float):
    u = min(max(float(u), 0.0), 1.0)
    if "enum" in d:
        return d["enum"][min(int(u * len(d["enum"])), len(d["enum"]) - 1)]
    v = d["lo"] * (d["hi"] / d["lo"]) ** u if d.get("log") and d["lo"] > 0 else d["lo"] + u * (d["hi"] - d["lo"])
    return int(round(v)) if d.get("int") else v


def unit(d: dict, v: float) -> float:
    if d.get("log") and d["lo"] > 0:
        return math.log(max(v, d["lo"]) / d["lo"]) / math.log(d["hi"] / d["lo"])
    return (v - d["lo"]) / (d["hi"] - d["lo"])


def add_drift(d: dict, vals: dict) -> None:
    """Slow random intensity variation in front of the stereo / motion stage
    (the last mono point of the graph)."""
    ids = {n["id"]: n for n in d["nodes"]}
    params = {"rate_hz": round(vals["@drift_rate"], 4), "depth_db": round(vals["@drift_depth"], 3),
              "flutter_hz": round(vals["@flutter_hz"], 3), "flutter_db": round(vals["@flutter_db"], 3)}
    if "drift" in ids:
        ids["drift"]["parameters"].update(params)
        return
    target = next((nid for nid, n in ids.items() if n["type"] in RC._STAGES), None)
    feeding = [c for c in d["connections"] if c["to"] == {"node": target, "port": "audio_in"}]
    if not feeding:
        return
    d["nodes"].insert(0, {"id": "drift", "type": "sf.utility.drift", "node_version": 1, "enabled": True, "parameters": params})
    for c in feeding:
        c["to"] = {"node": "drift", "port": "audio_in"}
    d["connections"].append({"from": {"node": "drift", "port": "audio_out"}, "to": {"node": target, "port": "audio_in"}})


def build(doc: dict, dims: list[dict], u: np.ndarray) -> tuple[dict, dict]:
    """(preset, recording chain) of a point in the search space. The preset is
    exactly what gets exported; its renders differ only by project seed."""
    d = json.loads(json.dumps(doc))
    vals = {dim["id"]: value(dim, ui) for dim, ui in zip(dims, u)}
    nodes = {n["id"]: n for n in d["nodes"]}
    for dim in dims:
        v = vals[dim["id"]]
        if dim["kind"] == "macro":
            m = d["macros"][dim["id"]]
            if not isinstance(m, dict):
                m = d["macros"][dim["id"]] = {"value": m, "type": "float", "minimum": dim["lo"], "maximum": dim["hi"]}
            m["value"] = v
            if "@variation" in vals and not dim.get("int"):
                m["variation"] = round(vals["@variation"], 4)
        elif dim["kind"] == "param":
            nodes[dim["node"]]["parameters"][dim["param"]] = v
    if "@drift_depth" in vals:
        add_drift(d, vals)
    if "@hits" in vals:
        tgt = trigger_target(d)
        if tgt is not None:
            step = vals.get("@interval_ms", 250.0) / 1000 * fr.SAMPLE_RATE
            d["events"] = [{"frame": int(LEAD_FRAMES + k * step), "target": {"node": tgt[0], "port": tgt[1]}, "type": "trigger",
                            "event_id": k + 1, **({"jitter_ms": round(vals["@jitter_ms"], 2)} if vals.get("@jitter_ms") else {})}
                           for k in range(int(vals["@hits"]))]
    chain = {k.removeprefix("@chain."): (round(v, 3) if isinstance(v, float) else v) for k, v in vals.items() if k.startswith("@chain.")}
    return d, chain


def fit_class(category: str, evals: int, renders: int, binary: Path, seed: int = 0, log=print, runs: int = 1,
              report_renders: int = 24) -> tuple[dict, dict]:
    """Returns (preset, evaluation metadata)."""
    preset = EB.MAPPING[category]
    doc = RC.strip(json.loads((ROOT / "presets" / f"{preset}.sfgraph.json").read_text(encoding="utf-8")))
    support = fr.performance_support(binary)
    missing = [k for k, ok in support.items() if not ok]
    if missing:
        log(f"  NOTE: this engine ignores {', '.join(missing)}: not searched, and the exported preset will vary less than a performer")
    real = EB.real_set(category)
    tune = real["features"][np.isin(real["folds"], EB.TUNE_FOLDS)]
    mu, sd = tune.mean(0), tune.std(0) + 1e-6
    dims = space(doc, binary, category, support)
    rend = fr.Renderer(binary)

    def distance_of(d: dict, chain: dict | None, seed_base: int, count: int) -> float:
        F = np.array([EB.features(y) for y in EB.synth_clips(d, count, rend, seed_base, chain)])
        return EB.set_distance(F, tune, mu, sd) if len(F) >= max(3, 0.8 * count) else 1e9

    t0 = time.time()
    start = np.array([unit(d, d["start"]) if "enum" not in d else d["start"] / d["hi"] for d in dims])
    finalists, total = [], 0
    for run in range(runs):
        cache: dict = {}

        def objective(u, _incumbent=None):
            u = np.clip(np.asarray(u, float), 0, 1)
            key = tuple(np.round(u, 4))
            if key not in cache:
                cache[key] = distance_of(*build(doc, dims, np.array(key)), fr.TUNE_SEED_BASE, renders)
            return cache[key]

        rng = np.random.default_rng(seed + 101 * run)
        base = objective(start)
        coarse = max(16, evals // 4)
        strata = np.stack([rng.permutation(coarse) for _ in dims], axis=1)
        for row in (strata + rng.random((coarse, len(dims)))) / coarse:
            objective(row)
        ranked = sorted(cache.items(), key=lambda kv: kv[1])
        fr._evolve(objective, [np.array(k) for k, _ in ranked[:2]], evals - coarse, rng)
        ranked = sorted(cache.items(), key=lambda kv: kv[1])
        total += len(cache)
        log(f"  {category} run {run + 1}: {len(dims)} dims, distance on tuning seeds {base:.3f} -> {ranked[0][1]:.3f}")
        finalists += [(np.array(k), v) for k, v in ranked[:3]]
    # The minimum of many noisy evaluations is optimistic: choose on fresh seeds.
    scored = [(distance_of(*build(doc, dims, u), fr.SELECT_SEED_BASE, 2 * renders), v, u) for u, v in finalists]
    chosen, tuned, u = min(scored, key=lambda t: t[0])
    out, chain = build(doc, dims, u)
    current = distance_of(doc, chain, fr.SELECT_SEED_BASE, 2 * renders)
    vals = {d["id"]: value(d, ui) for d, ui in zip(dims, u)}
    held = EB.evaluate_class(category, out, report_renders, binary, chain, name=preset)
    evaluation = {"class": category, "recording_chain": chain, "tune_folds": list(EB.TUNE_FOLDS), "heldout_folds": list(EB.HELDOUT_FOLDS),
                  "renders": renders, "engine_support": support,
                  "values": {k: (round(v, 5) if isinstance(v, float) else v) for k, v in vals.items()},
                  "seeds": {"tuned_on": fr.TUNE_SEED_BASE, "selected_on": fr.SELECT_SEED_BASE, "reported_on": fr.REPORT_SEED_BASE},
                  "distance_tuning_seeds": round(tuned, 3), "distance_selection_seeds": round(chosen, 3),
                  "current_preset_selection_seeds": round(current, 3), "better_than_current": bool(chosen < current), "heldout": held}
    # In the preset itself only what describes the file; the rest is in the sidecar.
    out.setdefault("metadata", {}).pop("esc50", None)
    out["metadata"]["esc50"] = {"class": category, "tune_folds": list(EB.TUNE_FOLDS), "heldout_ratio": held["ratio"],
                                "heldout_ratio_without_chain": held.get("ratio_without_chain")}
    log(f"  {category}: selection seeds {chosen:.3f} (current preset with the same chain {current:.3f}); held-out folds and seeds: ratio "
        f"{held['ratio']} (without recording chain {held.get('ratio_without_chain')}), AUC forest {held['detector']['forest']['auc']} "
        f"({total} evaluations, {time.time() - t0:.0f}s)")
    return out, evaluation


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("classes", nargs="+")
    ap.add_argument("--evals", type=int, default=240)
    ap.add_argument("--renders", type=int, default=12)
    ap.add_argument("--runs", type=int, default=1, help="independent searches; the finalists are compared on fresh seeds, folds 1-3")
    ap.add_argument("--out", default=str(OUT))
    ap.add_argument("--binary", default=None)
    args = ap.parse_args()
    binary = fr.find_binary(args.binary)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for c in args.classes:
        doc, evaluation = fit_class(c, args.evals, args.renders, binary, log=lambda m: print(m, flush=True), runs=args.runs)
        RC.save_preset(out / f"{EB.MAPPING[c]}.sfgraph.json", doc, evaluation)
    return 0


if __name__ == "__main__":
    sys.exit(main())
