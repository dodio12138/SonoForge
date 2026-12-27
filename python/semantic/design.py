#!/usr/bin/env python3
"""A design sheet (short JSON: what sounds, how loud, when, in what room) ->
a balanced, checked Sound Graph.

    design.py format                      the design sheet format
    design.py nodes [name ...]            nodes and parameters worth designing with
    design.py build sheet.json -o out.sfgraph.json [--wav out.wav] [--png out.png]

Whoever writes the sheet (a language model, a person) decides what happens.
Levels are given as "how loud this source is on its own"; the gains that make
it so are measured here, because they differ by tens of dB between nodes.
"""
from __future__ import annotations

import argparse
import json
import math
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from text_to_sound import find_binary, registry, validate  # noqa: E402

SR = 48000
PEAK_DB = -6.0
SEEDS = (None, 5, 6)
MAX_SOURCES = 12
ID = re.compile(r"^[a-z][a-z0-9]{0,23}$")
FORMAT = """Design sheet (JSON):
{
  "name": "snake_case_name",
  "description": "one sentence: the sound that was asked for",
  "duration_s": 3.0,                      // 0.2 .. 20, including the last echo
  "sources": [                            // 1 .. 12
    {
      "id": "hit",                        // lower case letters and digits
      "node": "sf.physics.impact",        // a source node, see the list of nodes
      "why": "what this source is in the event",
      "level_db": -6,                     // peak of this source ON ITS OWN, dBFS. -6 = the loudest thing,
                                          // -20 = clearly behind, -35 = barely there. Never set gain_db.
      "params": {"pattern": "bounce", "velocity": 2.0},
      "at": [0.0, 0.5, [0.8, 1.2]],       // trigger times in s; [t, v] also sets the hit's velocity.
                                          // Leave out for nodes that sound continuously.
      "curves": {"speed": [[0, 0], [0.2, 1.1], [0.5, 0]]},   // parameter over time, straight lines
      "fade": [[0, -90], [0.1, 0], [2, -40]],                 // extra gain in dB over time
      "filters": [{"node": "sf.filter.svf", "params": {"mode": "lowpass", "cutoff_hz": 3000}}]
    }
  ],
  "space": {"distance_m": 1.5, "room_size_m": 4},   // parameters of sf.effect.space
  "width": 0.4                                     // stereo width 0 .. 1
}
The first sound starts at 0 (silence in front would be latency in a game)."""
EXAMPLE = {
    "name": "book_on_desk", "description": "A heavy book dropped on a wooden desk; a pen beside it rattles", "duration_s": 1.0,
    "sources": [
        {"id": "thud", "node": "sf.physics.impact", "why": "the flat book lands: long, soft contact, the desk answers low", "level_db": -6, "at": [0],
         "params": {"velocity": 2, "contact_ms": 4, "hammer_mass": 1, "object_mass": 6, "source": "membrane", "fundamental_hz": 150, "base_t60": 0.08,
                    "support_db": 0, "support_hz": 95, "support_t60": 0.12}},
        {"id": "slap", "node": "sf.source.texture", "why": "air pressed out from under the cover", "level_db": -22,
         "params": {"band1k_db": -8, "band2k_db": -4, "band4k_db": -8}, "fade": [[0, 0], [0.05, -20], [0.12, -60]]},
        {"id": "pen", "node": "sf.physics.impact", "why": "the pen hops, faster and faster", "level_db": -16, "at": [[0.06, 1.2]],
         "params": {"pattern": "bounce", "bounces": 5, "restitution": 0.75, "contact_ms": 0.15, "hammer_mass": 0.01, "object_mass": 3, "source": "bar",
                    "fundamental_hz": 1900, "base_t60": 0.05}}],
    "space": {"distance_m": 1, "room_size_m": 4, "reverb_db": -20}, "width": 0.3}


class SheetError(ValueError):
    pass


def _fail(cond, where: str, message: str) -> None:
    if cond:
        raise SheetError(f"{where}: {message}")


def _number(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def _points(points, where: str) -> list[tuple[float, float]]:
    _fail(not isinstance(points, list) or not points, where, "expects a list of [seconds, value]")
    out = []
    for p in points:
        _fail(not (isinstance(p, (list, tuple)) and len(p) == 2 and all(_number(q) for q in p) and p[0] >= 0), where,
              f"{p!r} is not [seconds, value]")
        out.append((float(p[0]), float(p[1])))
    _fail(any(b[0] < a[0] for a, b in zip(out, out[1:])), where, "times must not go backwards")
    return out


def check_sheet(sheet: dict, nodes: dict[str, dict]) -> None:
    _fail(not isinstance(sheet, dict), "sheet", "must be a JSON object")
    _fail(not isinstance(sheet.get("name"), str) or not re.match(r"^[a-z][a-z0-9_]{0,63}$", sheet.get("name", "")), "name", "use snake_case")
    _fail(not _number(sheet.get("duration_s")) or not 0.2 <= sheet["duration_s"] <= 20, "duration_s", "must be 0.2 .. 20")
    sources = sheet.get("sources")
    _fail(not isinstance(sources, list) or not 1 <= len(sources) <= MAX_SOURCES, "sources", f"expects 1 .. {MAX_SOURCES} sources")
    seen = set()
    for i, s in enumerate(sources):
        w = f"sources[{i}]"
        _fail(not isinstance(s, dict), w, "must be an object")
        _fail(not isinstance(s.get("id"), str) or not ID.match(s["id"]), w, "id: lower case letters and digits")
        w = f"source '{s['id']}'"
        _fail(s["id"] in seen or s["id"] in ("mix", "space", "stereo", "out"), w, "id is taken")
        seen.add(s["id"])
        reg = nodes.get(s.get("node"))
        _fail(reg is None, w, f"unknown node {s.get('node')!r}")
        _fail(any(p["direction"] == "input" and p["kind"] == "audio" for p in reg["ports"]), w, f"{s['node']} is not a source")
        _fail(not _number(s.get("level_db")) or not -80 <= s["level_db"] <= 0, w, "level_db must be -80 .. 0")
        params = s.get("params", {})
        _fail(not isinstance(params, dict), w, "params must be an object")
        _fail("gain_db" in params, w, "gain_db is measured from level_db; leave it out")
        known = {p["id"]: p for p in reg["parameters"]}
        for k in [*params, *s.get("curves", {})]:
            _fail(k not in known, w, f"{s['node']} has no parameter {k!r}")
        shaped = [k for k in ("fundamental_hz", "base_t60", "inharmonicity") if k in params]
        # The engine would ignore these without a word and ring at the table's default notes.
        _fail("source" in known and shaped and params.get("source", known["source"]["default"]) == "table" and "mode1_hz" not in params, w,
              f"{', '.join(shaped)} have no effect with source 'table' (the default): set source to bar, membrane, bell or harmonic")
        trig = any(p["kind"] == "event" for p in reg["ports"])
        _fail(bool(s.get("at")) and not trig, w, f"{s['node']} has no trigger; shape it with curves or fade")
        for t in s.get("at", []):
            pair = isinstance(t, (list, tuple)) and len(t) == 2 and all(_number(q) for q in t)
            _fail(not (_number(t) or pair) or (t[0] if pair else t) < 0, w, f"at: {t!r} is not a time or [time, velocity]")
            _fail(pair and "velocity" not in known, w, f"{s['node']} has no velocity; use plain times")
        for k, pts in s.get("curves", {}).items():
            _points(pts, f"{w} curve {k}")
        if s.get("fade") is not None:
            _points(s["fade"], f"{w} fade")
        for f in s.get("filters", []):
            r = nodes.get(f.get("node") if isinstance(f, dict) else None)
            _fail(r is None or not any(p["direction"] == "input" and p["kind"] == "audio" for p in r["ports"]), w, f"filter {f!r} is not a node with an audio input")
    for k in sheet.get("space", {}):
        _fail(k not in {p["id"] for p in nodes["sf.effect.space"]["parameters"]}, "space", f"no parameter {k!r}")


def _frames(points: list[tuple[float, float]]) -> list[dict]:
    """Strictly increasing frames (a jump becomes one sample long)."""
    out: list[dict] = []
    for t, v in points:
        f = int(round(t * SR))
        if out and f <= out[-1]["frame"]:
            f = out[-1]["frame"] + 1
        out.append({"frame": f, "value": round(v, 6)})
    return out


def _audio_in(reg: dict) -> str:
    return next(p["id"] for p in reg["ports"] if p["direction"] == "input" and p["kind"] == "audio")


def to_document(sheet: dict, nodes: dict[str, dict], gains: dict[str, float], out_db: float = 0.0, solo: str | None = None) -> dict:
    N: list[dict] = []
    C: list[dict] = []
    A: list[dict] = []
    E: list[dict] = []

    def node(i, t, p):
        N.append({"id": i, "type": t, "node_version": nodes[t].get("node_version", 1), "enabled": True, "parameters": p})

    def wire(a, b):
        t = {n["id"]: n["type"] for n in N}
        C.append({"from": {"node": a, "port": "audio_out"}, "to": {"node": b, "port": _audio_in(nodes[t[b]])}})

    def track(i, p, points, how="linear"):
        A.append({"target": {"node": i, "parameter": p}, "interpolation": how, "points": _frames(points)})

    if solo is None:
        node("mix", "sf.utility.mix", {"gain_db": 0.0})
        node("space", "sf.effect.space", dict(sheet.get("space", {})))
        node("stereo", "sf.utility.stereo_width", {"width": sheet.get("width", 0.4), "high_boost": 0.3, "balance": 0.0})
    else:
        node("mix", "sf.utility.mono_to_stereo", {"pan": 0.0})
    node("out", "sf.io.output", {"gain_db": round(out_db, 2)})
    first = min((t[0] if isinstance(t, (list, tuple)) else t for s in sheet["sources"] for t in s.get("at", [])), default=0.0)
    if any(not s.get("at") for s in sheet["sources"]):
        first = 0.0   # something continuous starts at 0

    def shift(points):
        q = [(max(0.0, t - first), v) for t, v in points]
        head = [x for x in q if x[0] == 0.0]
        return head[-1:] + [x for x in q if x[0] > 0.0]

    for s in sheet["sources"]:
        if solo is not None and s["id"] != solo:
            continue
        i, reg = s["id"], nodes[s["node"]]
        params = dict(s.get("params", {}))
        own = any(p["id"] == "gain_db" for p in reg["parameters"])
        g = round(gains.get(i, 0.0), 2)
        if own:
            params["gain_db"] = g
        node(i, s["node"], params)
        last = i
        for k, f in enumerate(s.get("filters", [])):
            node(f"{i}_f{k + 1}", f["node"], dict(f.get("params", {})))
            wire(last, f"{i}_f{k + 1}")
            last = f"{i}_f{k + 1}"
        if not own:
            node(f"{i}_level", "sf.utility.mix", {"gain_db": g})
            wire(last, f"{i}_level")
            last = f"{i}_level"
        if s.get("fade"):
            node(f"{i}_fade", "sf.utility.mix", {"gain_db": 0.0})
            wire(last, f"{i}_fade")
            last = f"{i}_fade"
            track(last, "gain_db", shift(_points(s["fade"], "fade")))
        wire(last, "mix")
        for k, pts in s.get("curves", {}).items():
            track(i, k, shift(_points(pts, k)))
        hits = sorted((float(t[0]), float(t[1])) if isinstance(t, (list, tuple)) else (float(t), None) for t in s.get("at", []))
        if any(v is not None for _, v in hits) and "velocity" not in s.get("curves", {}):
            base = params.get("velocity", next((p["default"] for p in reg["parameters"] if p["id"] == "velocity"), 1.0))
            track(i, "velocity", [(max(0.0, t - first), base if v is None else v) for t, v in hits], "step")
        E += [(max(0.0, t - first), i) for t, _ in hits]
    if solo is None:
        wire("mix", "space")
        wire("space", "stereo")
        wire("stereo", "out")
    else:
        wire("mix", "out")
    E.sort(key=lambda e: e[0])
    return {
        "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
        "project_id": "described-" + sheet["name"].replace("_", "-"), "name": sheet["name"],
        "audio": {"sample_rate": SR, "output_channels": 2, "max_block_frames": 256}, "seed": int(sheet.get("seed", 11)),
        "nodes": N, "connections": C, "macros": {}, "bindings": [], "automation": A, "assets": [],
        "events": [{"frame": int(round(t * SR)), "target": {"node": i, "port": "trigger"}, "type": "trigger", "event_id": k + 1} for k, (t, i) in enumerate(E)],
        "render": {"mode": "fixed", "duration_frames": int(round((sheet["duration_s"] - first) * SR))},
        "metadata": {"description": sheet.get("description", ""), "tags": ["described"]}, "ui": {},
    }


def render(doc: dict, binary: Path, seed: int | None = None) -> np.ndarray:
    with tempfile.TemporaryDirectory(prefix="sonoforge-design-") as tmp:
        src, dst = Path(tmp) / "d.json", Path(tmp) / "d.wav"
        src.write_text(json.dumps(doc, ensure_ascii=False), encoding="utf-8")
        cmd = [str(binary), "render", str(src), "-o", str(dst), "--bit-depth", "32f"] + (["--seed", str(seed)] if seed is not None else [])
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", timeout=120)
        if r.returncode:
            raise SheetError((r.stderr or r.stdout).strip()[:1500])
        from scipy.io import wavfile  # noqa: PLC0415
        y = wavfile.read(dst)[1].astype(np.float64)
    return y if y.ndim == 2 else y[:, None]


def peak_db(y: np.ndarray) -> float:
    return 20 * math.log10(float(np.abs(y).max()) + 1e-9)


def build(sheet: dict, binary: Path) -> tuple[dict, np.ndarray, list[str]]:
    """Returns the document, its rendering and the notes for the designer."""
    nodes = {n["type"]: n for n in registry(binary)}
    check_sheet(sheet, nodes)
    probe = to_document(sheet, nodes, {})
    bad = [d for d in validate(probe, binary) if d.get("severity") == "error"]
    if bad:
        raise SheetError("; ".join(f"{d['code']} {d.get('path', '')}: {d['message']}" for d in bad[:6]))
    notes: list[str] = []
    ids = [s["id"] for s in sheet["sources"]]
    with ThreadPoolExecutor(4) as ex:
        alone = dict(zip(ids, ex.map(lambda i: render(to_document(sheet, nodes, {}, solo=i), binary), ids)))
        gains = {}
        for s in sheet["sources"]:
            p = peak_db(alone[s["id"]])
            if p < -150:
                notes.append(f"PROBLEM source '{s['id']}' is silent: check its trigger times, curves and fade")
                gains[s["id"]] = 0.0
                continue
            own = next((q for q in nodes[s["node"]]["parameters"] if q["id"] == "gain_db"), None)
            lo, hi = (own["minimum"], own["maximum"]) if own else (-96.0, 24.0)
            g = s["level_db"] - p
            if not lo <= g <= hi:
                notes.append(f"PROBLEM source '{s['id']}' is {abs(g - min(hi, max(lo, g))):.0f} dB away from its level: "
                             + ("too weak, raise velocity / speed / pressure or mass" if g > hi else "too strong, lower velocity / speed / mass"))
            gains[s["id"]] = min(hi, max(lo, g))
        takes = list(ex.map(lambda k: render(to_document(sheet, nodes, gains), binary, k), SEEDS))
    doc = to_document(sheet, nodes, gains, max(-90.0, min(24.0, PEAK_DB - max(peak_db(y) for y in takes))))
    y = render(doc, binary)
    return doc, y, notes + report(sheet, y, alone)


def report(sheet: dict, y: np.ndarray, alone: dict[str, np.ndarray]) -> list[str]:
    import scipy.signal as sg  # noqa: PLC0415
    m = y.mean(axis=1)
    h = SR // 100
    env = 20 * np.log10(np.sqrt(np.mean(m[: len(m) // h * h].reshape(-1, h) ** 2, axis=1)) + 1e-9)
    top = env.max()
    out = []
    loud = np.nonzero(env > top - 45)[0]
    if loud[0] > 3:
        out.append(f"PROBLEM nothing is heard for the first {loud[0] * 10} ms: a trigger must answer at once")
    if env[-3:].max() > top - 45:
        out.append(f"PROBLEM the end is cut off ({env[-3:].max() - top:.0f} dB below the loudest moment): lengthen duration_s or fade out")
    if len(env) - loud[-1] > 100:
        out.append(f"NOTE the last {(len(env) - loud[-1]) / 100:.1f} s are practically silent: shorten duration_s")
    # Rises of 9 dB or more within 30 ms: what the ear counts as separate touches.
    rise = np.array([env[k] - env[max(0, k - 3):k].min() if k else 99.0 for k in range(len(env))])
    hits, k = [], 0
    while k < len(env):
        if rise[k] >= 9 and env[k] > top - 35:
            p = k + int(np.argmax(env[k:k + 4]))
            hits.append((k / 100, env[p] - top))
            k = p + 3
        else:
            k += 1
    out.append(f"onsets: {len(hits)}: " + ", ".join(f"{t:.2f} s ({d:+.0f} dB)" for t, d in hits[:16]) + (" ..." if len(hits) > 16 else ""))
    step = max(1, len(env) // 24)
    out.append(f"loudness every {step * 10} ms, dB below the loudest: " + " ".join(f"{env[a:a + step].max() - top:.0f}" for a in range(0, len(env), step)))
    f, p = sg.welch(m, SR, nperseg=8192)
    aw = (12194 ** 2 * f ** 4) / ((f ** 2 + 20.6 ** 2) * np.sqrt((f ** 2 + 107.7 ** 2) * (f ** 2 + 737.9 ** 2)) * (f ** 2 + 12194 ** 2) + 1e-9) / 0.7943
    q = p * aw ** 2

    def share(a, b):
        return 10 * math.log10(q[(f >= a) & (f < b)].sum() / q.sum() + 1e-9)
    out.append("what the ear gets (A-weighted, dB of the whole): " + ", ".join(
        f"{n} {share(a, b):+.0f}" for n, a, b in (("<250 Hz", 0, 250), ("250-1k", 250, 1000), ("1-2.5k", 1000, 2500), ("2.5-6k", 2500, 6000), (">6k", 6000, 24000))))
    low = [p[(f >= a) & (f < b)].sum() for a, b in ((0, 60), (60, 120), (120, 250), (250, 24000))]
    out.append("weight, unweighted energy (dB of the whole): " + ", ".join(
        f"{n} {10 * math.log10(v / p.sum() + 1e-9):+.0f}" for n, v in zip(("<60 Hz", "60-120", "120-250", ">250"), low)))
    fl = noisiness(m)
    out.append(f"treble noisiness {fl:.2f}" + (" (below 0.10: the treble is a few steady lines; 22 rated versions: 'too shrill' ones had a median of 0.05, "
               "liked ones 0.16. Fine for things that really whistle, creak or ring)" if fl < 0.10 else ""))
    if len(alone) > 1:
        out.append("time of the loudest moment per source: " + ", ".join(f"{i} {np.abs(a).max(axis=1).argmax() / SR:.2f} s" for i, a in alone.items()))
    return out


def noisiness(m: np.ndarray) -> float:
    """Spectral flatness of 1.5-14 kHz per frame, weighted by the energy there:
    0 = a few steady lines, about 0.56 = white noise."""
    import scipy.signal as sg  # noqa: PLC0415
    f, _, z = sg.stft(m, SR, nperseg=2048, noverlap=1536)
    p = np.abs(z[(f > 1500) & (f < 14000)]) ** 2
    w = p.sum(axis=0)
    if w.sum() <= 1e-15:
        return 0.0
    flat = np.exp(np.log(p + 1e-14).mean(axis=0)) / (p.mean(axis=0) + 1e-14)
    return float((flat * w).sum() / w.sum())


def picture(y: np.ndarray, path: str) -> None:
    import matplotlib  # noqa: PLC0415
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt  # noqa: PLC0415
    m = y.mean(axis=1)
    m = m / (np.abs(m).max() + 1e-9) + 1e-9 * np.random.default_rng(0).standard_normal(len(m))
    fig, ax = plt.subplots(2, 1, figsize=(11, 6), sharex=True)
    ax[0].specgram(m, NFFT=1024, noverlap=768, Fs=SR, vmin=-140, vmax=-40)
    ax[0].set_yscale("symlog", linthresh=500)
    ax[0].set_ylim(40, 20000)
    h = 240
    e = np.sqrt(np.mean(m[: len(m) // h * h].reshape(-1, h) ** 2, axis=1))
    ax[1].plot(np.arange(len(e)) * h / SR, 20 * np.log10(e + 1e-5), lw=0.8)
    ax[1].set_ylim(-80, 0)
    ax[1].grid()
    fig.tight_layout()
    fig.savefig(path, dpi=60)
    plt.close(fig)


HIDE = re.compile(r"^(mode\d+_|band\d+_db$|noise\w+_early_db$|gain_db$|timing_jitter|speed_scale|pressure_scale|mains_)")


KEEP = ("sf.physics.", "sf.source.", "sf.effect.space", "sf.filter.svf", "sf.resonator.modal", "sf.utility.drift")


def _kind(n: dict) -> str:
    kinds = [p["kind"] for p in n["ports"] if p["direction"] == "input"]
    return "triggered" if "event" in kinds else "filter" if "audio" in kinds else "continuous"


def guide(nodes: list[dict]) -> str:
    """For an agent that can ask for more: the sheet, an example, and one line per node."""
    lines = [f"{n['type']}  [{_kind(n)}]  {n.get('description', '')}" for n in nodes if n["type"].startswith(KEEP)]
    return (f"# Design sheet\n{FORMAT}\n\n# Example\n{json.dumps(EXAMPLE, ensure_ascii=False)}\n\n# Nodes\n"
            "Ask for the parameters of the ones you need: guide with nodes, e.g. [\"sf.physics.impact\", \"sf.effect.space\"].\n\n" + "\n".join(lines))


def node_guide(nodes: list[dict], names: list[str]) -> str:
    """The registry, reduced to what a design needs."""
    out = []
    for n in nodes:
        if not (n["type"] in names if names else n["type"].startswith(KEEP)):
            continue
        out.append(f"\n{n['type']}  [{_kind(n)}]  {n.get('description', '')}")
        for p in n["parameters"]:
            if HIDE.match(p["id"]) and not (n["type"] == "sf.source.texture" and p["id"].startswith("band")):
                continue
            span = "|".join(p["enum_values"]) if p.get("enum_values") else f"{p['minimum']:g}..{p['maximum']:g}"
            out.append(f"  {p['id']} [{p.get('unit') or '-'}] {span} (default {p['default']})" + (f"  {p['description']}" if p.get("description") else ""))
    return "\n".join(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("format")
    sub.add_parser("nodes").add_argument("names", nargs="*")
    b = sub.add_parser("build")
    b.add_argument("sheet")
    b.add_argument("-o", "--output")
    b.add_argument("--wav")
    b.add_argument("--png")
    args = ap.parse_args()
    if args.cmd == "format":
        print(FORMAT)
        return 0
    binary = find_binary()
    if args.cmd == "nodes":
        print(node_guide(registry(binary), args.names))
        return 0
    try:
        doc, y, notes = build(json.loads(Path(args.sheet).read_text(encoding="utf-8")), binary)
    except (SheetError, json.JSONDecodeError) as e:
        print(f"ERROR {e}")
        return 1
    print("\n".join(notes))
    if args.output:
        Path(args.output).write_text(json.dumps(doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.wav:
        from scipy.io import wavfile  # noqa: PLC0415
        wavfile.write(args.wav, SR, np.round(np.clip(y, -1, 1) * 32767).astype(np.int16))
    if args.png:
        picture(y, args.png)
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")  # Windows consoles default to a legacy code page
    sys.exit(main())
