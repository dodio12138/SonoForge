#!/usr/bin/env python3
"""Calibrate a physics-island model (sf.physics.impact / sf.physics.friction)
against the reference recording of a calibrated preset.

Pipeline (docs/research report P2-P5):
  1. analysis   modes of the first hit (frequency, T60, impulse level), the
                residual noise per octave band (mode bins masked out: level +
                T60), hits (bounces / event sequence), stereo
  2. document   one physics node holds striker, object, support, noise
                continuum and the process (bounce / periodic / friction), then
                room -> stereo -> out; no separately enveloped noise layer
  3. fit        physical parameters (contact time, contact exponent and
                dissipation, object compliance, click, noise levels and decay,
                damping law, support body, room) with fit_reference.fit, once
                per starting model: the measured mode table, a statistical
                panel when the analysis finds unresolvable dense modes, and
                (--warm) the current preset. The best goes on.
  4. finish     modes, residual bands, octave colour EQ + stereo matching
                (fit_reference.finish), hit-to-hit variation matched to the
                spread between real blows (evaluation/per_hit.py), and an
                optional polish
  5. macros     added afterwards around the fitted values (velocity, size,
                damping, hardness, room) so the result stays playable

Everything is optimised on the mean over several project seeds; choices
between candidates use a second block of seeds, the reported score a third.

Usage:
    python3 python/optimization/physics_fit.py presets/ceramic_cup_set_down.sfgraph.json [-o out.json]
        [--budget 360] [--seed 3] [--seeds 4] [--polish 6000]

The result goes to python/evaluation/candidates/<preset>.sfgraph.json by
default, where the Studio listening test (/listen.html) picks it up as an
extra condition next to the current preset.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "evaluation"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import analyze_modes as am  # noqa: E402
import fit_reference as fr  # noqa: E402
import per_hit  # noqa: E402

SR = fr.SAMPLE_RATE
REFERENCE_DIR = ROOT / "reference" / "taira-komori"
CANDIDATES = ROOT / "python" / "evaluation" / "candidates"
G = 9.81
V0 = 1.0   # m/s: impact velocity of the analysed hit (contact_ms is fitted around it)


def N(id, type, params):
    return {"id": id, "type": type, "node_version": 1, "enabled": True, "parameters": params}


def C(a, ap, b, bp):
    return {"from": {"node": a, "port": ap}, "to": {"node": b, "port": bp}}


STRIKER_ONLY = ("velocity", "velocity_jitter", "click_db", "position_jitter", "hammer_mass", "contact_jitter", "mode_jitter_cents",
                "noise_jitter_db", "timing_jitter_ms", "press_n", "hold_ms")


def object_params(modes: list[dict], bands: list[dict]) -> dict:
    # Moderate hit-to-hit variation from the start, so that the fit already
    # averages over it; per_hit.calibrate sets the final amounts.
    p = {"source": "table", "mode_count": len(modes), "velocity": V0, "velocity_jitter": 0.3,
         "contact_ms": 0.3, "contact_alpha": 1.5, "dissipation": 0.5, "hammer_mass": 0.05, "object_mass": 0.3,
         "click_db": -40.0, "noise_db": 0.0, "position_jitter": 0.3, "contact_jitter": 0.2, "mode_jitter_cents": 6.0}
    if not modes:
        # No resolvable mode: no resonator at all. An engine without
        # mode_count 0 gets one silent mode instead (see for_engine); leaving
        # the slot untouched would ring at the node's default 440 Hz.
        p.update({"mode1_hz": 440.0, "mode1_t60": 0.002, "mode1_db": -80.0})
    for i, m in enumerate(modes, 1):
        p.update({f"mode{i}_hz": m["hz"], f"mode{i}_t60": m["t60"], f"mode{i}_db": float(np.clip(m["db"], -80, 20))})
    for nm, b in zip(am.BAND_NAMES, bands):
        p[f"noise{nm}_db"] = round(float(np.clip(b["db"], -80, 20)), 2)
        p[f"noise{nm}_ms"] = round(float(np.clip(b["ms"], 1, 5000)), 2)
    return p


def for_engine(doc: dict, reg: dict) -> dict:
    """Fits the document to what this engine's nodes accept: parameters it
    does not know are dropped, mode_count is raised to its minimum (engines
    before mode_count 0 need one mode; object_params has silenced it)."""
    doc = json.loads(json.dumps(doc))
    for n in doc["nodes"]:
        desc = reg.get((n["type"], n.get("node_version", 1)))
        if desc is None or not n["type"].startswith("sf.physics."):
            continue
        known = {q["id"]: q for q in desc["parameters"]}
        n["parameters"] = {k: v for k, v in n["parameters"].items() if k in known}
        if "mode_count" in n["parameters"]:
            n["parameters"]["mode_count"] = max(int(known["mode_count"]["minimum"]), n["parameters"]["mode_count"])
    return doc


def known_specs(doc: dict, reg: dict, specs: list[str]) -> list[str]:
    """The search dimensions this engine's nodes have."""
    have = {(n["id"], q["id"]) for n in doc["nodes"] for q in reg.get((n["type"], n.get("node_version", 1)), {}).get("parameters", [])}
    return [s for s in specs if tuple(s.split("=")[0].split(".")) in have]


SPACE_DEFAULTS = {"distance_m": 0.4, "source_height_m": 0.05, "mic_height_m": 0.3, "floor_reflect": 0.6,
                  "floor_lp_hz": 8000.0, "room_size_m": 4.0, "wall_reflect": 0.5, "t60_low": 0.5, "t60_mid": 0.4,
                  "t60_high": 0.25, "reverb_db": -20.0, "early_db": -6.0}
SPACE_SPECS = ["room.distance_m=0.1:3", "room.source_height_m=0:0.6", "room.mic_height_m=0.05:1.2", "room.floor_reflect",
               "room.floor_lp_hz=1000:20000", "room.room_size_m=2:15", "room.wall_reflect", "room.t60_low=0.05:3",
               "room.t60_mid=0.05:3", "room.t60_high=0.05:2", "room.reverb_db=-60:0", "room.early_db=-40:6"]
ROOM_SPECS = ["room.decay_s=0.1:3", "room.size", "room.damping", "room.early", "room.mix=0:0.6"]
EQ_LIMIT_DB = fr.EQ_LIMIT_DB


def document(name: str, description: str, obj: dict, stereo: dict, node_type: str = "sf.physics.impact") -> dict:
    room = (N("room", "sf.effect.room", {"size": 0.3, "decay_s": 0.4, "damping": 0.5, "early": 0.6, "predelay_ms": 2.0,
                                         "mix": 0.15}))
    return {
        "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
        "project_id": "preset-" + name.replace("_", "-"), "name": name,
        "audio": {"sample_rate": SR, "output_channels": 2, "max_block_frames": 256}, "seed": 21,
        "nodes": [
            N("object", node_type, obj),
            room,
            N("stereo", "sf.utility.stereo_width", stereo or {"width": 0.0, "high_boost": 0.0, "balance": 0.0}),
            N("out", "sf.io.output", {"gain_db": 0.0}),
        ],
        "connections": [C("object", "audio_out", "room", "audio_in"), C("room", "audio_out", "stereo", "audio_in"),
                        C("stereo", "audio_out", "out", "audio_in")],
        "macros": {}, "bindings": [], "automation": [], "assets": [],
        "events": [{"frame": 0, "target": {"node": "object", "port": "trigger"}, "type": "trigger", "event_id": 1}],
        "render": {"mode": "tail", "tail_threshold_db": -80.0, "tail_hold_frames": 4800},
        "metadata": {"description": description, "tags": ["physics"]},
        "ui": {},
    }


# ---------------------------------------------------------------- analysis -> document

def with_space(doc: dict) -> dict:
    """sf.effect.space (image source, early reflections, 3-band T60) instead of sf.effect.room."""
    doc = json.loads(json.dumps(doc))
    for n in doc["nodes"]:
        if n["id"] == "room":
            n["type"], n["parameters"] = "sf.effect.space", dict(SPACE_DEFAULTS)
    return doc


def analyze_impact(x: np.ndarray, name: str, description: str, segment: str) -> tuple[dict, list[str]]:
    x = fr.trim_reference(fr.first_hit(x) if segment == "first" else x)
    stereo = am.analyze_stereo(x)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    hits = am.analyze_hits(mono)
    end = hits["onsets"][1] if len(hits["onsets"]) > 1 else min(len(mono), int(1.5 * SR))
    hit = mono[hits["onsets"][0]:end] / (np.max(np.abs(mono)) + 1e-12)
    # Every hit comes from the same object: detect modes over the whole
    # recording (a single short hit cannot resolve damped modes).
    modes = am.analyze_modes(mono / (np.max(np.abs(mono)) + 1e-12), max_modes=40, prominence_db=5.0, floor_db=60.0)
    bands = am.analyze_noise(hit, modes)
    obj = object_params(modes, bands)
    specs = []
    doc = document(name, description, obj, stereo)
    several = len(hits["onsets"]) > 1
    if several and am.bounce_like(hits):
        # Free rebounds of one drop: one trigger, the node bounces by itself.
        e = hits["restitution"]
        obj.update({"pattern": "bounce", "bounces": hits["bounces"], "restitution": round(e, 3),
                    "gap_scale": round(float(np.clip(hits["gap_ms"] / 1000 * G / (2 * e * V0), 0.05, 10)), 4),
                    "irregularity": 0.1})
        specs += ["object.restitution=0.05:0.95", "object.gap_scale=0.05:10", "object.irregularity=0:0.6"]
    elif several:
        # Not free rebounds (a touch before the set-down, a knock pattern):
        # one trigger per measured hit, velocity per hit by step automation.
        # Finer than onsets(): touches 20 ms apart, no false hit at the start.
        touches = am.analyze_touches(mono)
        on, st = touches["onsets"][:12], touches["strengths"][:12]
        frames = [int(o - on[0]) for o in on]
        doc["events"] = [{"frame": f, "target": {"node": "object", "port": "trigger"}, "type": "trigger",
                          "event_id": i + 1} for i, f in enumerate(frames)]
        pts, last = [], -1
        for f, s in zip(frames, st):
            at = max(last + 1, (f // 32) * 32 - 32 if f >= 32 else 0)
            pts.append({"frame": at, "value": round(float(np.clip(s, 0.02, 1.0)) * V0, 4)})
            last = at
        doc["automation"] = [{"target": {"node": "object", "parameter": "velocity"}, "interpolation": "step",
                              "points": pts}]
        doc["metadata"]["analysis"] = {"events": len(frames)}
    if not doc["automation"]:       # one touch-down: it may be made of several micro-contacts
        specs += ["object.cluster=1:6", "object.cluster_ms=0.2:30", "object.cluster_shape=-1:1"]
    doc["metadata"].setdefault("analysis", {}).update(modes=len(modes), **{"object": "table"},
                                                      evidence=am.panel_evidence(mono, modes))
    return doc, specs


PANEL_SPECS = ["object.pitch_scale=0.6:1.6"]


def panel_geometry(name: str, tags: list[str]) -> tuple[str, str]:
    """(panel kind, material) from the preset's name and tags."""
    words = set(name.lower().replace("-", "_").split("_")) | {str(t).lower() for t in tags}
    material = "steel" if words & {"iron", "steel", "metal"} else "glass" if "glass" in words else "wood"
    kind = next((k for k in ("door", "table", "crate", "wall") if k in words), "table")
    return (kind, material) if (kind, material) in am.PANELS else (kind, "wood") if material == "wood" else ("door", material)


def as_panel(doc: dict, x: np.ndarray, segment: str, kind: str, material: str, seed: int = 1) -> dict:
    """The same document with the detected peaks replaced by the dense modes
    of a panel (analyze_modes.panel_modes) that carry the hit's band energies.
    The noise continuum steps back by 10 dB where the modes take over."""
    doc = json.loads(json.dumps(doc))
    x = fr.trim_reference(fr.first_hit(x) if segment == "first" else x)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    on = fr.onsets(mono)
    end = on[1] if len(on) > 1 else min(len(mono), int(1.5 * SR))
    bands = am.analyze_noise(mono[on[0]:end] / (np.max(np.abs(mono)) + 1e-12), [])
    length, width, thickness = am.PANELS[(kind, material)]
    modes = am.panel_modes(bands, length, width, thickness, material, seed)
    if not modes:
        return doc
    top = max(m["hz"] for m in modes)
    obj = next(n for n in doc["nodes"] if n["id"] == "object")["parameters"]
    for k in [k for k in obj if k.startswith("mode") and k[4:5].isdigit()]:
        del obj[k]
    fresh = object_params(modes, [{**b, "db": b["db"] - (10.0 if fc < top else 0.0)} for fc, b in zip(am.BAND_HZ, bands)])
    obj.update({k: v for k, v in fresh.items() if k == "mode_count" or k.startswith(("mode", "noise"))})
    # The whole panel moves: heavier than the small objects the default stands for.
    obj["object_mass"] = 2.0
    doc["metadata"].setdefault("analysis", {}).update(
        object="panel", modes=len(modes), panel={"kind": kind, "material": material, "length_m": length, "width_m": width,
                                                "thickness_m": thickness, "seed": seed})
    return doc


def analyze_periodic(x: np.ndarray, name: str, description: str, seconds: float = 4.0) -> tuple[dict, list[str]]:
    base = am.analyze_periodic(x, name, description, seconds)
    imp = base["nodes"][0]["parameters"]
    x = fr.trim_reference(x, max_seconds=seconds)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    period = 1.0 / imp["rate_hz"]
    on = fr.onsets(mono)
    hit = mono[on[0]:on[0] + int(min(period, 1.0) * SR)]
    hit = hit / (np.max(np.abs(hit)) + 1e-12)
    modes = am.analyze_modes(mono / (np.max(np.abs(mono)) + 1e-12), max_modes=40, prominence_db=5.0, floor_db=60.0)
    bands = am.analyze_noise(hit, modes)
    obj = object_params(modes, bands)
    obj.update({"pattern": "periodic", "rate_hz": imp["rate_hz"], "rate_jitter": imp["jitter"],
                "accent_every": imp["accent_every"], "accent_gain": imp["accent_gain"], "swing": 0.0,
                "velocity_jitter": 0.3})
    doc = document(name, description, obj, am.analyze_stereo(x))
    doc["events"] = []
    doc["render"] = {"mode": "fixed", "duration_frames": int(seconds * SR)}
    doc["metadata"]["analysis"] = {"modes": len(modes), "period_s": round(period, 4)}
    specs = ["object.rate_jitter", "object.accent_gain", "object.swing=0:0.3", "object.cluster=1:8",
             "object.cluster_ms=2:120", "object.cluster_shape=-1:1"]
    return doc, specs


def analyze_friction(x: np.ndarray, name: str, description: str, seconds: float = 4.0) -> tuple[dict, list[str]]:
    """Rubbing / dragging: body modes and residual bands of the whole gesture;
    the recording's loudness envelope becomes a speed + pressure gesture
    (louder = faster and harder), whose overall scale is fitted."""
    x = fr.trim_reference(x, max_seconds=seconds)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    seg = mono / (np.max(np.abs(mono)) + 1e-12)
    modes = am.analyze_modes(seg, max_modes=16)
    bands = am.analyze_noise(seg, modes)
    for b in bands:
        b["ms"] = float(np.clip(b["ms"], 3.0, 60.0))
    obj = object_params(modes, bands)
    obj.update({"motion": "slide", "speed": 0.3, "pressure": 5.0, "oversample": 4, "contact_ms": 0.5,
                "texture_depth": 2e-5, "grain_mm": 0.5, "tip_mm": 0.5, "probe_mass": 0.05})
    for k in STRIKER_ONLY:
        obj.pop(k, None)
    doc = document(name, description, obj, am.analyze_stereo(x), node_type="sf.physics.friction")
    doc["events"] = []
    doc["render"] = {"mode": "fixed", "duration_frames": len(x)}
    hop = SR // 20
    n = len(mono) // hop
    env = np.sqrt(np.mean(mono[: n * hop].reshape(n, hop) ** 2, axis=1))
    env = np.convolve(env, np.ones(3) / 3, mode="same")
    env = env / (env.max() + 1e-12)
    shape = np.clip(env, 0.0, 1.0) ** 0.5
    # The hand arrives: pressure and speed rise from zero over the first
    # 60 ms instead of the probe slamming down at full force.
    at = am.opening_touch(mono)
    if at is None:
        ramp = np.clip(np.arange(n) * hop / (0.06 * SR), 0.0, 1.0)
    else:                    # it sticks, lets go with a knock, and slides at once
        ramp = (np.arange(n) * hop >= at - hop).astype(float)
        k = at // hop
        shape[k:k + 3] = np.maximum(shape[k:k + 3], shape[k + 2:k + 5].mean())
    shape = shape * ramp
    sp = [{"frame": int(i * hop), "value": round(float(0.3 * v), 5)} for i, v in enumerate(shape)]
    pr = [{"frame": int(i * hop), "value": round(float(5.0 * min(1.0, v * 1.2)), 4)} for i, v in enumerate(shape)]
    doc["automation"] = [{"target": {"node": "object", "parameter": "speed"}, "interpolation": "linear", "points": sp},
                         {"target": {"node": "object", "parameter": "pressure"}, "interpolation": "linear", "points": pr}]
    doc["metadata"]["analysis"] = {"modes": len(modes), "gesture_points": len(sp)}
    specs = ["object.speed_scale=0.05:10", "object.pressure_scale=0.05:10", "object.texture_depth=1e-7:3e-4",
             "object.grain_mm=0.02:10", "object.roughness", "object.tip_mm=0.02:20", "object.mu_static=0:1.2",
             "object.mu_dynamic=0:1", "object.stribeck_speed=0.001:0.5", "object.friction_noise=0:3",
             "object.friction_coupling=0:1.5", "object.probe_mass=0.002:2"]
    if at is not None:
        doc, specs = add_opening_touch(doc, mono, at), specs + TOUCH_SPECS
    return doc, specs


TOUCH_SPECS = ["touch.contact_ms=0.01:5", "touch.gain_db=-40:40", "touch.noise_db=-30:20", "touch.decay_scale=0.3:3",
               "touch.click_db=-60:6"]


def add_opening_touch(doc: dict, mono: np.ndarray, at: int) -> dict:
    """A separate knock at the start of a continuous sound (switch, chair leg
    letting go) as its own impact node, mixed before the room. Its table holds
    what rings in the 60 ms after it."""
    doc = json.loads(json.dumps(doc))
    seg = mono[at:at + 60 * SR // 1000] * np.concatenate([np.ones(40 * SR // 1000), np.linspace(1, 0, 20 * SR // 1000)])
    seg = seg / (np.max(np.abs(seg)) + 1e-12)
    modes = am.analyze_modes(seg, max_modes=10, prominence_db=4.0)
    p = object_params(modes, am.analyze_noise(seg, modes))
    p["contact_ms"] = 0.1
    if not any(n["id"] == "touch" for n in doc["nodes"]):
        mix = next((n["id"] for n in doc["nodes"] if n["type"] == "sf.utility.mix"), None)
        if mix is None:
            mix = "mix"
            doc["nodes"].insert(1, N("mix", "sf.utility.mix", {"gain_db": 0.0}))
            for c in doc["connections"]:
                if c["from"]["node"] == "object" and c["from"]["port"] == "audio_out":
                    c["from"] = {"node": "mix", "port": "audio_out"}
            doc["connections"].append(C("object", "audio_out", "mix", "audio_in"))
        doc["nodes"].insert(1, N("touch", "sf.physics.impact", p))
        doc["connections"].append(C("touch", "audio_out", mix, "audio_in"))
    doc["events"] = [{"frame": int(at), "target": {"node": "touch", "port": "trigger"}, "type": "trigger", "event_id": 1}]
    return doc


def balance_touch(doc: dict, objective: "fr.Objective") -> dict:
    """Level of the opening knock against the rest, by a scan: a search in
    many dimensions rarely finds it by itself."""
    doc = json.loads(json.dumps(doc))
    p = fr._node(doc, "touch")["parameters"]

    def cost(g):
        p["gain_db"] = float(g)
        return objective.evaluate(doc).total
    best = min(range(-40, 41, 8), key=cost)
    p["gain_db"] = float(min((best + k for k in (-4, -2, 0, 2, 4)), key=lambda g: cost(np.clip(g, -60, 60))))
    return doc


def machine_gesture(doc: dict, mono: np.ndarray) -> dict:
    """What the machine does over time, for the three nodes of
    analyze_machine: the switch, the motor running up, its load rising and
    falling with every stroke (one average cycle, repeated), and strokes on the
    measured beat that begin when the needle does."""
    doc = json.loads(json.dumps(doc))
    at = am.opening_touch(mono)
    beat = am.stroke_timing(mono)
    hop = SR // 40
    n = len(mono) // hop
    env = np.sqrt(np.mean(mono[: n * hop].reshape(n, hop) ** 2, axis=1))
    if at is not None:                                   # the switch is not the motor
        k = (at + 50 * SR // 1000) // hop + 1
        env[:k] = np.minimum(env[:k], env[k:k + 2].min())
    smooth = np.convolve(np.pad(env, 1, mode="edge"), np.ones(3) / 3, mode="valid")
    level = smooth
    if beat is not None:
        t = (np.arange(n) + 0.5) * hop / SR
        w = max(3, int(round(beat["period"] * 40)))
        slow = np.convolve(np.pad(env, w, mode="edge"), np.ones(w) / w, mode="same")[w:-w]
        ph = ((t - beat["phase"]) / beat["period"]) % 1.0
        ok = t > beat["first"]
        bins = np.arange(12) / 12
        cycle = np.array([np.exp(np.mean(np.log((env / slow)[ok & (np.abs((ph - b + 0.5) % 1.0 - 0.5) < 1 / 12)] + 1e-9))) for b in bins])
        level = np.where(ok, slow * np.interp(ph, np.r_[bins, 1.0], np.r_[cycle, cycle[0]]), np.minimum(smooth, slow * 1.2))
        stroke = next(q for q in doc["nodes"] if q["id"] == "stroke")["parameters"]
        stroke["rate_hz"] = round(1.0 / beat["period"], 4)
        stroke["cluster_shape"] = min(stroke.get("cluster_shape", 0.0), 0.0)
        # The bands were measured over the whole recording, so their decay is the
        # motor's (seconds). A stroke must be over well before the next one.
        for k in [k for k in stroke if k.startswith("noise") and k.endswith("_ms") and "early" not in k]:
            stroke[k] = min(stroke[k], 80.0 * beat["period"])
    level = np.clip(level / np.percentile(level, 95), 0.01, 1.3)

    def track(node, pid, values, interpolation="linear", frames=None):
        frames = [int(i * hop) for i in range(n)] if frames is None else frames
        return {"target": {"node": node, "parameter": pid}, "interpolation": interpolation,
                "points": [{"frame": f, "value": round(float(v), 4)} for f, v in zip(frames, values)]}
    auto = [track("object", "velocity", np.maximum(V0 * level, 0.011)), track("grind", "speed", 0.3 * np.sqrt(level)),
            track("grind", "pressure", 2.0 * np.sqrt(level))]
    if beat is not None:
        # The clock starts at frame 0; a shorter first period puts it on the beat.
        lead = beat["phase"] if beat["phase"] > 0.02 else beat["phase"] + beat["period"]
        auto += [track("stroke", "rate_hz", [min(200.0, 1.0 / lead), 1.0 / beat["period"]], "step", [0, 960]),
                 track("stroke", "velocity", [0.011, V0], "step", [0, max(32, int((beat["first"] - 0.02) * SR))])]
    doc["automation"] = auto
    doc.setdefault("metadata", {}).setdefault("analysis", {})["beat"] = beat
    return add_opening_touch(doc, mono, at) if at is not None else doc


def analyze_machine(x: np.ndarray, name: str, description: str, seconds: float = 4.0) -> tuple[dict, list[str]]:
    """Composite machines (sewing machine): fast motor / feed hits, slow
    needle strokes and the continuous friction of the mechanism, as three
    physics nodes sharing the measured mode table, mixed before the room."""
    x = fr.trim_reference(x, max_seconds=seconds)
    mono = x.mean(axis=1) if x.ndim == 2 else x
    norm = mono / (np.max(np.abs(mono)) + 1e-12)
    modes = am.analyze_modes(norm, max_modes=40, prominence_db=5.0, floor_db=60.0)
    bands = am.analyze_noise(norm, modes)
    slow = am._period(mono, 0.3, 5.0)
    teeth = object_params(modes, bands)
    teeth.update({"pattern": "periodic", "rate_hz": 60.0, "rate_jitter": 0.2, "accent_every": 1, "accent_gain": 0.0,
                  "velocity_jitter": 0.3, "contact_ms": 1.0})
    stroke = object_params(modes, bands)
    stroke.update({"pattern": "periodic", "rate_hz": round(1.0 / slow, 4), "rate_jitter": 0.05, "accent_every": 1,
                   "accent_gain": 0.0, "cluster": 4, "cluster_ms": 60.0, "cluster_shape": 0.5, "contact_ms": 0.5,
                   "velocity_jitter": 0.15, "gain_db": -6.0})
    grind = {k: v for k, v in object_params(modes[:16], bands).items()
             if k not in STRIKER_ONLY}
    grind.update({"motion": "slide", "speed": 0.3, "pressure": 2.0, "oversample": 2, "contact_ms": 0.5,
                  "texture_depth": 2e-5, "grain_mm": 0.5, "tip_mm": 0.5, "probe_mass": 0.05, "gain_db": -10.0,
                  "mode_count": min(16, len(modes))})
    doc = document(name, description, teeth, am.analyze_stereo(x))
    doc["nodes"][1:1] = [N("stroke", "sf.physics.impact", stroke), N("grind", "sf.physics.friction", grind),
                         N("mix", "sf.utility.mix", {"gain_db": 0.0})]
    doc["connections"] = [C("object", "audio_out", "mix", "audio_in"), C("stroke", "audio_out", "mix", "audio_in"),
                          C("grind", "audio_out", "mix", "audio_in"), C("mix", "audio_out", "room", "audio_in"),
                          C("room", "audio_out", "stereo", "audio_in"), C("stereo", "audio_out", "out", "audio_in")]
    doc["events"] = []
    doc["render"] = {"mode": "fixed", "duration_frames": len(x)}
    doc["metadata"]["analysis"] = {"modes": len(modes), "slow_period_s": round(slow, 4)}
    specs = ["object.rate_hz=20:250", "object.rate_jitter", "object.accent_gain", "object.velocity_jitter",
             "object.cluster=1:6", "object.cluster_ms=0.2:10", "object.cluster_shape=-1:1",
             "stroke.contact_ms=0.01:20", "stroke.gain_db=-40:20", "stroke.cluster=1:8", "stroke.cluster_ms=5:200",
             "stroke.cluster_shape=-1:1", "stroke.decay_scale=0.3:3", "stroke.click_db=-60:6", "stroke.noise_db=-30:20",
             "grind.speed_scale=0.05:10", "grind.pressure_scale=0.05:10", "grind.texture_depth=1e-7:3e-4",
             "grind.grain_mm=0.02:10", "grind.roughness", "grind.mu_static=0:1.2", "grind.mu_dynamic=0:1",
             "grind.gain_db=-60:20", "grind.noise_db=-30:20"]
    doc = machine_gesture(doc, mono)
    if doc["events"]:
        specs = specs + TOUCH_SPECS
    return doc, specs


FRICTION_SPECS = [
    "object.contact_ms=0.01:5", "object.object_mass=0.003:5",
    "object.noise_db=-30:20", "object.noise_decay_scale=0.3:3", "object.tilt_db_oct=-6:6",
    "object.decay_scale=0.5:2", "object.damping_slope=0:10",
    "object.support_db=-80:6", "object.support_hz=40:600", "object.support_t60=0.01:0.6",
    "object.gain_db=-40:30",
]

PHYSICS_SPECS = [
    "object.contact_ms=0.01:30", "object.contact_alpha=1.2:3", "object.dissipation=0:3",
    "object.object_mass=0.003:5", "object.click_db=-60:6",
    "object.noise_db=-30:20", "object.noise_decay_scale=0.3:3", "object.noise_early_db=-60:20",
    "object.noise_early_ms=1:30", "object.tilt_db_oct=-6:6", "object.decay_scale=0.5:2",
    "object.damping_slope=0:10", "object.glide_cents=-300:300",
    "object.support_db=-80:6", "object.support_hz=40:600", "object.support_t60=0.01:0.6",
    "object.gain_db=-30:30",
    "object.press_n=0:20",      # hand force after the landing (newer engines)
]


def add_macros(doc: dict, kind: str) -> dict:
    """Playable macros centred on the fitted values (macro 0.5 = as fitted)."""
    doc = json.loads(json.dumps(doc))
    obj = next(n for n in doc["nodes"] if n["id"] == "object")["parameters"]
    room = next(n for n in doc["nodes"] if n["id"] == "room")["parameters"]

    def expo(source, node, param, centre, ratio):
        return {"source": f"macros.{source}", "target": {"node": node, "parameter": param},
                "transform": {"kind": "exponential", "minimum": round(centre / ratio, 6), "maximum": round(centre * ratio, 6)}}

    macros = {
        "object_size": {"value": 0.5, "label": "Size", "type": "float", "minimum": 0.0, "maximum": 1.0},
        "damping": {"value": 0.5, "label": "Damping", "type": "float", "minimum": 0.0, "maximum": 1.0},
        "hardness": {"value": 0.5, "label": "Hardness", "type": "float", "minimum": 0.0, "maximum": 1.0},
    }
    room_node = next(n for n in doc["nodes"] if n["id"] == "room")
    if room_node["type"] == "sf.effect.room":
        macros["room_amount"] = {"value": round(min(1.0, room.get("mix", 0.15) / 0.6), 4), "label": "Room",
                                 "type": "float", "minimum": 0.0, "maximum": 1.0}
    bindings = [
        expo("object_size", "object", "pitch_scale", obj.get("pitch_scale", 1.0), 1 / 1.6),
        expo("damping", "object", "decay_scale", obj.get("decay_scale", 1.0), 1 / 2.5),
        expo("hardness", "object", "contact_ms", obj.get("contact_ms", 0.3), 1 / 4.0),
    ]
    if room_node["type"] == "sf.effect.room":
        bindings.append({"source": "macros.room_amount", "target": {"node": "room", "parameter": "mix"},
                         "transform": {"kind": "clamped_linear", "scale": 0.6, "offset": 0.0, "minimum": 0.0, "maximum": 0.6}})
    else:
        macros["distance"] = {"value": 0.5, "label": "Distance", "type": "float", "minimum": 0.0, "maximum": 1.0}
        bindings.append(expo("distance", "room", "distance_m", room.get("distance_m", 0.4), 4.0))
    if kind == "friction":
        macros.pop("hardness")
        bindings = [b for b in bindings if b["source"] != "macros.hardness"]
        macros["speed"] = {"value": 0.5, "label": "Speed", "type": "float", "minimum": 0.0, "maximum": 1.0}
        macros["pressure"] = {"value": 0.5, "label": "Pressure", "type": "float", "minimum": 0.0, "maximum": 1.0}
        bindings.append(expo("speed", "object", "speed_scale", obj.get("speed_scale", 1.0), 3.0))
        bindings.append(expo("pressure", "object", "pressure_scale", obj.get("pressure_scale", 1.0), 3.0))
    elif not any(a["target"] == {"node": "object", "parameter": "velocity"} for a in doc.get("automation", [])):
        macros["impact_energy"] = {"value": 0.5, "label": "Force", "type": "float", "minimum": 0.0, "maximum": 1.0}
        bindings.insert(0, expo("impact_energy", "object", "velocity", obj.get("velocity", V0), 4.0))
    if kind in ("periodic", "machine"):
        macros["rate"] = {"value": obj["rate_hz"], "label": "Rate (per second)", "type": "float", "minimum": 0.25,
                          "maximum": max(60.0, round(2 * obj["rate_hz"], 2))}
        bindings.append({"source": "macros.rate", "target": {"node": "object", "parameter": "rate_hz"},
                         "transform": {"kind": "linear"}})
    doc["macros"], doc["bindings"] = macros, bindings
    return doc


def load_recording(cal: dict) -> np.ndarray:
    stem = str(cal["reference"]).split("/")[-1].strip().rsplit(".", 1)[0]
    x, rate = fr.read_wav_bytes((REFERENCE_DIR / f"{stem}.wav").read_bytes(), mono=False)
    return fr.resample(x, rate)


def preset_kind(src: dict) -> str:
    types = {n["type"] for n in src["nodes"]}
    if ("sf.excitation.periodic" in types and "sf.excitation.friction" in types) or \
            any(n["id"] == "stroke" for n in src["nodes"]):
        return "machine"
    if "sf.excitation.periodic" in types or any(n["parameters"].get("pattern") == "periodic" for n in src["nodes"]):
        return "periodic"
    if "sf.excitation.friction" in types or "sf.physics.friction" in types:
        return "friction"
    return "impact"


def bake_macros(doc: dict) -> dict:
    """The document without macros: every numeric binding's value is written
    into the parameter it drives. Dropping the macros alone would leave the
    values stored in the nodes, which the macros had been overriding."""
    doc = json.loads(json.dumps(doc))
    for b in doc.get("bindings") or []:
        m, t = doc["macros"][b["source"].split(".", 1)[1]], b["transform"]
        v = m["value"] if isinstance(m, dict) else m
        lo, hi = t.get("minimum"), t.get("maximum")
        if t["kind"] == "exponential":
            y = lo * (hi / lo) ** min(max(float(v), 0.0), 1.0)
        elif t["kind"] in ("linear", "clamped_linear"):
            y = t.get("scale", 1.0) * float(v) + t.get("offset", 0.0)
            if t["kind"] == "clamped_linear":
                y = max(y, lo) if lo is not None else y
                y = min(y, hi) if hi is not None else y
        elif t["kind"] == "piecewise":
            px, py = (np.array(c, dtype=float) for c in zip(*t["points"]))
            y = float(np.exp(np.interp(v, px, np.log(py)))) if t.get("interpolation") == "log" else float(np.interp(v, px, py))
        else:
            raise ValueError(f"cannot bake a {t['kind']!r} binding")
        fr._node(doc, b["target"]["node"])["parameters"][b["target"]["parameter"]] = y
    doc["macros"], doc["bindings"] = {}, []
    return doc


TARGET_PEAK_DB, MAX_PEAK_DB = -5.0, -1.0


def set_level(doc: dict, objective: "fr.Objective", reg: dict, target_db: float = TARGET_PEAK_DB,
              max_db: float = MAX_PEAK_DB) -> dict:
    """Output level: median peak over the objective's seeds = target_db, or
    less when the loudest of them would pass max_db. The distance is blind to level, so a fit leaves it anywhere (-50 dBFS, or far
    above full scale). Everything after the sources is linear: only level moves."""
    doc = json.loads(json.dumps(doc))
    peaks = [float(np.max(np.abs(y))) for y in objective.renders(doc) if y is not None and np.any(y)]
    out = next((n for n in doc["nodes"] if n["type"] == "sf.io.output"), None)
    if not peaks or out is None:
        return doc

    def limits(n):
        q = next(q for q in reg[(n["type"], n.get("node_version", 1))]["parameters"] if q["id"] == "gain_db")
        return q["minimum"], q["maximum"]
    lo, hi = limits(out)
    shift = min(target_db - 20 * float(np.log10(np.median(peaks))), max_db - 20 * float(np.log10(max(peaks))))
    want = out["parameters"].get("gain_db", 0.0) + shift
    out["parameters"]["gain_db"] = round(float(np.clip(want, lo, hi)), 2)
    rest = want - out["parameters"]["gain_db"]
    sources = [n for n in doc["nodes"] if n["type"].startswith("sf.physics.")]
    if abs(rest) > 0.01 and sources:        # beyond the output's range: all sources alike
        room = [limits(n) for n in sources]
        now = [n["parameters"].get("gain_db", 0.0) for n in sources]
        rest = float(np.clip(rest, max(a - g for (a, _), g in zip(room, now)), min(b - g for (_, b), g in zip(room, now))))
        for n, g in zip(sources, now):
            n["parameters"]["gain_db"] = round(g + rest, 5)
    return doc


def starting_models(src: dict, x: np.ndarray, kind: str, segment: str, warm: bool, space: bool) -> list[dict]:
    """The models the search starts from: [{"label", "document", "specs"}]."""
    name, desc = src["name"], src.get("metadata", {}).get("description", "")
    seconds = src.get("render", {}).get("duration_frames", 4 * SR) / SR
    if kind == "machine":
        doc, specs = analyze_machine(x, name, desc, seconds=seconds)
    elif kind == "periodic":
        doc, specs = analyze_periodic(x, name, desc)
    elif kind == "friction":
        doc, specs = analyze_friction(x, name, desc, seconds=seconds)
    else:
        doc, specs = analyze_impact(x, name, desc, segment)
    room_specs = ROOM_SPECS
    if space:
        doc, room_specs = with_space(doc), SPACE_SPECS
    out = [{"label": "table", "document": doc, "specs": specs + room_specs}]
    evidence = doc["metadata"].get("analysis", {}).get("evidence")
    if kind == "impact" and evidence and evidence["dense"]:
        geometry = panel_geometry(name, src.get("metadata", {}).get("tags") or [])
        out.append({"label": "panel", "document": as_panel(doc, x, segment, *geometry), "specs": specs + PANEL_SPECS + room_specs})
    if warm and any(n["id"] == "object" and n["type"].startswith("sf.physics.") for n in src["nodes"]):
        # Refine the existing physics preset (its analysis and parameters).
        w = fr.limit_eq(bake_macros(src))
        objp = next(n for n in w["nodes"] if n["id"] == "object")["parameters"]
        for k, v in (("velocity_jitter", 0.3), ("position_jitter", 0.3), ("contact_jitter", 0.2), ("mode_jitter_cents", 6.0)):
            if kind != "friction":
                objp[k] = max(v, objp.get(k, 0.0))
        warm_specs = specs
        if kind == "impact":
            warm_specs = []
            if objp.get("pattern", "bounce") == "bounce" and objp.get("bounces", 0) > 0:
                warm_specs += ["object.restitution=0.05:0.95", "object.gap_scale=0.05:10", "object.irregularity=0:0.6"]
            if not w.get("automation"):
                warm_specs += ["object.cluster=1:6", "object.cluster_ms=0.2:30", "object.cluster_shape=-1:1"]
        room = next((n for n in w["nodes"] if n["id"] == "room"), None)
        if room is not None:
            warm_specs = warm_specs + (SPACE_SPECS if room["type"] == "sf.effect.space" else ROOM_SPECS)
        out.append({"label": "warm", "document": w, "specs": warm_specs})
        measured = out[0]["document"]
        if kind == "impact" and len(measured["events"]) > 1 and len(measured["events"]) != len(w["events"]):
            # The same object, struck when the analysis now hears it struck.
            g = json.loads(json.dumps(w))
            g["events"], g["automation"] = json.loads(json.dumps([measured["events"], measured["automation"]]))
            out.append({"label": "warm, new gesture", "document": g, "specs": warm_specs})
        if kind in ("machine", "friction") and any(q["id"] == "touch" for q in measured["nodes"]) \
                and not any(q["id"] == "touch" for q in w["nodes"]):
            mono = fr.trim_reference(x, max_seconds=seconds)
            mono = mono.mean(axis=1) if mono.ndim == 2 else mono
            if kind == "machine":
                g = machine_gesture(w, mono)
            else:
                g = add_opening_touch(w, mono, am.opening_touch(mono))
                g["automation"] = []
                for q in [q["id"] for q in g["nodes"] if q["type"] == "sf.physics.friction"]:
                    late = 0 if q == "object" else 480      # further legs follow 10 ms behind
                    for a in json.loads(json.dumps(measured["automation"])):
                        a["target"]["node"] = q
                        for pt in a["points"]:
                            pt["frame"] += late if pt["frame"] else 0
                        g["automation"].append(a)
            out.append({"label": "warm, new gesture", "document": g, "specs": warm_specs + TOUCH_SPECS})
    return out


def calibrate(preset: Path, binary: Path, budget: int = 360, seed: int = 3, restarts: int = 2, log=print, *,
              seeds: int = fr.TUNE_SEEDS, warm: bool = False, space: bool = False, third_eq: bool = False,
              eq_limit_db: float = EQ_LIMIT_DB, polish_renders: int = 0, polish_passes: int = 3,
              report_seeds: int = fr.REPORT_SEEDS) -> dict:
    src = json.loads(preset.read_text(encoding="utf-8"))
    cal = src["metadata"]["calibration"]
    x = load_recording(cal)
    segment = cal.get("segment", "all")
    kind = preset_kind(src)
    name = src["name"]
    reg = fr.registry(binary)
    models = starting_models(src, x, kind, segment, warm, space)
    base_specs = FRICTION_SPECS if kind == "friction" else PHYSICS_SPECS
    if any(t in (src.get("metadata", {}).get("tags") or []) for t in ("bell",)) or "bell" in name:
        base_specs = base_specs + ["object.beat_hz=0:6", "object.beat_depth"]
    chooser = fr.Objective(x, binary, segment, 2 * seeds, fr.SELECT_SEED_BASE)
    tried, best = [], None
    for m in models:
        doc = for_engine(m["document"], reg)
        if any(q["id"] == "touch" for q in doc["nodes"]):
            doc = balance_touch(doc, chooser.at(fr.TUNE_SEED_BASE, seeds))
        # The hand force also shortens the flight between rebounds (2 v / (g + F / m):
        # 5 N on 50 g = 11 x), more than gap_scale can make up for.
        bouncing = any(s.startswith("object.gap_scale") for s in m["specs"])
        model_specs = [s for s in base_specs + m["specs"] if not (bouncing and s.startswith("object.press_n"))]
        fitted = None
        for restart in range(max(1, restarts if len(models) == 1 else restarts - 1)):      # independent searches
            r = fr.fit(x, doc, binary, macros=[], params=known_specs(doc, reg, model_specs), segment=segment,
                       coarse=max(60, budget // 3), refine_starts=2, refine_evals=budget, seed=seed + 101 * restart,
                       seeds=seeds, report_seeds=0, top_k=2)
            for c in r["candidates"]:
                total = chooser.evaluate(c["document"]).total
                if fitted is None or total < fitted["total"]:
                    fitted = {"total": total, "document": c["document"]}
            log(f"  {m['label']} model: {len(r['fitted'])} parameters, {r['evaluations']} evaluations, {r['renders']} renders, "
                f"{r['seconds']} s: {r['candidates'][0]['score']}")
        # Direct matching (modes, residual bands, colour + stereo) before the
        # models are compared: a fresh analysis has never had it, the current
        # preset has.
        doc_m = fitted["document"]
        for _ in range(2):
            mm = fr.match_modes(doc_m, x, binary, segment, seeds=seeds)
            mb = fr.match_bands(mm["document"], x, binary, segment, seeds=seeds)
            fin = fr.finish(mb["document"], x, binary, segment, eq_limit_db=eq_limit_db, seeds=seeds)
            doc_m = fin["document"]
        total = chooser.evaluate(doc_m).total
        log(f"    matched: modes {mm['score']}, bands {mb['score']}, colour + stereo {fin['score']}; "
            f"on selection seeds {fr.score(fitted['total'])} -> {fr.score(total)}")
        tried.append({"model": m["label"], "parameters": len(r["fitted"]), "fitted": fr.score(fitted["total"]),
                      "matched": fr.score(total)})
        if total > fitted["total"]:         # matching only learned the tuning seeds
            total, doc_m = fitted["total"], fitted["document"]
        if best is None or total < best["total"]:
            best = {"total": total, "document": doc_m, "label": m["label"], "analysis": m["document"]["metadata"].get("analysis", {})}
    log(f"  going on with the {best['label']} model")
    stages = {"physics_fit": fr.score(best["total"])}
    doc_m = best["document"]
    if third_eq:
        t3 = fr.match_third_octave(doc_m, x, binary, segment, limit_db=eq_limit_db, seeds=seeds)
        log(f"  third-octave colour: {t3['score']} (EQ max {t3['eq']['max_db']} dB)")
        doc_m = t3["document"]
    variation = None
    if kind in ("impact", "periodic"):
        # Hit-to-hit spread: the recording's own when it holds repeated blows.
        real = per_hit.recording_stats(x)
        variation = per_hit.calibrate(doc_m, binary, real)
        doc_m = variation.pop("document")
        log(f"  hit-to-hit variation: target {variation['target']}, {variation['before']} -> {variation['after']}")
    if polish_renders > 0:
        po = fr.polish(doc_m, x, binary, segment, passes=polish_passes, max_renders=polish_renders, log=log, seeds=seeds,
                       eq_limit_db=eq_limit_db)
        # A polish that only learned its own seeds is thrown away.
        if chooser.evaluate(po["document"]).total < chooser.evaluate(doc_m).total:
            doc_m = po["document"]
            if variation:       # the polish moved the contact, and with it the effect of the jitters
                again = per_hit.calibrate(doc_m, binary, real, seeds=4, passes=2, max_evals=40, step=0.12)
                doc_m = again.pop("document")
                variation = again
                log(f"  hit-to-hit variation after the polish: {variation['before']} -> {variation['after']}")
    stages["physics_finished"] = fr.score(chooser.evaluate(doc_m).total)
    doc_m = set_level(doc_m, chooser, reg)
    out = add_macros(doc_m, kind)
    out["metadata"] = dict(src.get("metadata", {}))
    out["metadata"]["tags"] = sorted(set(out["metadata"].get("tags", [])) | {"physics", "calibrated"})
    held = fr.heldout_score(out, x, binary, segment, report_seeds)
    out["metadata"]["calibration"] = {
        "reference": cal["reference"], "source": cal.get("source"), "segment": segment, "score": held["mean"],
        "score_sd": held["sd"], "score_seeds": held["seeds"], "seeds": {"tuned_on": seeds, "reported_on": "held-out"},
        "model": "physics", "started_from": best["label"], "metric": cal.get("metric"), "eq": fr.eq_usage(out, eq_limit_db),
        "scores": {"previous_preset": cal.get("score"), **stages},
        "models_tried": tried,
        **({"per_hit": {k: variation[k] for k in ("target", "after", "values")}} if variation else {}),
    }
    out["metadata"]["analysis"] = best["analysis"]
    out["project_id"], out["name"], out["seed"] = src["project_id"], src["name"], src.get("seed", out["seed"])
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("presets", nargs="+")
    ap.add_argument("-o", "--output", default=None, help="output file (single preset) or directory")
    ap.add_argument("--budget", type=int, default=360)
    ap.add_argument("--seed", type=int, default=3)
    ap.add_argument("--restarts", type=int, default=2)
    ap.add_argument("--seeds", type=int, default=fr.TUNE_SEEDS, help="project seeds every distance is averaged over")
    ap.add_argument("--polish", type=int, default=0, metavar="RENDERS", help="coordinate polish with at most this many renders")
    ap.add_argument("--eq-limit", type=float, default=EQ_LIMIT_DB, help="limit of the combined colour EQ response (dB)")
    ap.add_argument("--third-eq", action="store_true", help="finish with a 1/3-octave colour EQ (sf.filter.third_octave_eq)")
    ap.add_argument("--warm", action="store_true", help="also start from the existing physics preset")
    ap.add_argument("--space", action="store_true", help="use sf.effect.space (image source, early reflections, 3-band T60) instead of sf.effect.room")
    ap.add_argument("--binary", default=None)
    args = ap.parse_args()
    binary = fr.find_binary(args.binary)
    for p in args.presets:
        p = Path(p)
        print(f"{p.name}:")
        doc = calibrate(p, binary, args.budget, args.seed, args.restarts, log=lambda m: print(m, flush=True), seeds=args.seeds, warm=args.warm, space=args.space,
                        third_eq=args.third_eq, eq_limit_db=args.eq_limit, polish_renders=args.polish)
        if args.output and len(args.presets) == 1 and args.output.endswith(".json"):
            dest = Path(args.output)
        else:
            dest = Path(args.output) if args.output else CANDIDATES
            dest.mkdir(parents=True, exist_ok=True)
            dest = dest / p.name
        dest.write_text(json.dumps(doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        c = doc["metadata"]["calibration"]
        print(f"  -> {dest}  held-out score {c['score']} +- {c['score_sd']} ({c['score_seeds']} seeds), EQ {c['eq']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
