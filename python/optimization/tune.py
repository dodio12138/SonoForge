#!/usr/bin/env python3
"""Tuning by diagnosis: look at what differs, try a change, fit only what is new.

    tune.py look  <preset> [--png out.png]          where recording and preset differ (~10 s)
    tune.py hear  <file> [node.param=value ...]     measure a sound that has no recording (~2 s)
    tune.py try   <preset> node.param=value ...     fair score before / after (~5 s)
    tune.py fit   <preset> node.param[=lo:hi] ...   search only these (minutes)
    tune.py wav   <preset> out.wav [--old file]     old / new takes for listening

<preset> is a name in presets/ or a path. try and fit write only with
-o FILE. refit_all.py searches everything (an hour for a long sound): needed
after a change of the physics, not for adding a click.
"""
from __future__ import annotations

import argparse
import fnmatch
import json
import math
import sys
import time
import wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "evaluation"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import analyze_modes as am  # noqa: E402
import fair_score as fs  # noqa: E402
import fit_reference as fr  # noqa: E402
import physics_fit as pf  # noqa: E402

SR = fr.SAMPLE_RATE
OCTAVES = [63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]


def load(name: str) -> dict:
    p = Path(name)
    return json.loads((p if p.is_file() else ROOT / "presets" / f"{name}.sfgraph.json").read_text(encoding="utf-8"))


class Bench:
    """One recording, ready to score documents quickly."""

    def __init__(self, doc: dict, seeds: int, seed_base: int):
        self.cal = doc["metadata"]["calibration"]
        self.binary = fr.find_binary(None).resolve()
        self.recording = pf.load_recording(self.cal)
        self.obj = fr.Objective(self.recording, self.binary, self.cal.get("segment", "all"), seeds, seed_base)
        own, typical = fs.floors()
        self.floor = own.get(self.cal["reference"], typical)

    def score(self, doc: dict) -> dict:
        ys = [y for y in self.obj.renders(doc) if y is not None and np.any(y)]
        if len(ys) < 2:
            return {"fair": 0.0, "energy_score": 99.0, "misfit_parts": {}}
        return fs.evaluate(ys, self.obj.ref, self.obj.noise, self.floor)


def octaves(m: np.ndarray) -> np.ndarray:
    p = np.abs(np.fft.rfft(m)) ** 2
    f = np.fft.rfftfreq(len(m), 1 / SR)
    v = np.array([p[(f >= c / math.sqrt(2)) & (f < c * math.sqrt(2))].sum() for c in OCTAVES])
    return 10 * np.log10(v / v.sum() + 1e-12)


def events(m: np.ndarray) -> str:
    t = am.analyze_touches(m)
    return ", ".join(f"{o / SR * 1000:.0f} ms ({20 * math.log10(max(s, 1e-3)):+.0f} dB)" for o, s in list(zip(t["onsets"], t["strengths"]))[:12])


def look(args) -> int:
    doc = load(args.preset)
    b = Bench(doc, 8, fr.TUNE_SEED_BASE)
    r = b.score(doc)
    ref = b.obj.ref.mean(axis=1) if b.obj.ref.ndim == 2 else b.obj.ref
    ys = [y.mean(axis=1) if y.ndim == 2 else y for y in b.obj.renders(doc, 0, 4)]
    print(f"\n{doc['name']}: fair {r['fair']} (+-{r.get('uncertainty')}), plain {r['plain']}")
    print("misfit    " + "  ".join(f"{k} {v:+.2f}" for k, v in sorted(r["misfit_parts"].items(), key=lambda q: -q[1])))
    print(f"spread    model {r['model_spread']:.2f}, real {r['real_spread']:.2f}  (much smaller: too mechanical; much larger: too random)")
    diff = np.mean([octaves(y) for y in ys], axis=0) - octaves(ref)
    print("spectrum  preset - recording, dB per octave: " + "  ".join(f"{c}:{d:+.0f}" for c, d in zip(OCTAVES, diff)))
    for n, s in (("recording", ref), ("preset", ys[0])):
        print(f"touches   {n:9s} {events(s)}")
    for n, s in (("recording", ref), ("preset", ys[0])):
        o, beat = am.opening_touch(s), am.stroke_timing(s)
        print(f"gesture   {n:9s} opening knock {'-' if o is None else f'{o / SR * 1000:.0f} ms'}, beat {beat or '-'}")

    def crest(s):
        return 20 * math.log10(np.max(np.abs(s)) / np.sqrt(np.mean(s ** 2)))
    print(f"crest     recording {crest(ref):.1f} dB, preset {np.mean([crest(y) for y in ys]):.1f} dB")
    if args.png:
        import matplotlib  # noqa: PLC0415
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt  # noqa: PLC0415
        fig, ax = plt.subplots(3, 1, figsize=(13, 11))
        for a, s, t in ((ax[0], ref, "recording"), (ax[1], ys[0], "preset")):
            a.specgram(s / np.sqrt(np.mean(s ** 2)), NFFT=1024, noverlap=768, Fs=SR, vmin=-120, vmax=-30)
            a.set_ylim(0, 16000)
            a.set_title(f"{doc['name']}: {t}")
        for s, t in ((ref, "recording"), (ys[0], "preset")):
            h = SR // 500
            e = np.sqrt(np.mean(s[: len(s) // h * h].reshape(-1, h) ** 2, axis=1))
            ax[2].plot(np.arange(len(e)) / 500, 20 * np.log10(e / np.sqrt(np.mean(s ** 2)) + 1e-4), lw=0.7, label=t)
        ax[2].set_xlim(0, min(len(ref) / SR, 1.0))
        ax[2].legend()
        ax[2].set_title("level, dB (first second)")
        fig.tight_layout()
        fig.savefig(args.png, dpi=70)
        print(f"picture   {args.png}")
    return 0


def changed(doc: dict, changes: list[str]) -> dict:
    doc = json.loads(json.dumps(doc))
    for a in changes:
        name, v = a.split("=", 1)
        nid, pid = name.split(".", 1)
        try:
            v = json.loads(v)
        except json.JSONDecodeError:
            pass
        fr._node(doc, nid)["parameters"][pid] = v
    return doc


def hear(args) -> int:
    """No recording needed: what the document really sounds like, in numbers
    that can be held against a description."""
    doc = changed(load(args.preset), args.changes)
    r = fr.Renderer(fr.find_binary(None))
    n = int((doc.get("render") or {}).get("duration_frames", args.seconds * SR))
    ys = [y for y in r.render_seeds(doc, n, 501, 6) if y is not None and np.any(y)]
    if not ys:
        raise SystemExit("silent, or the document is not valid: run `build/release/sonoforge validate` on it")
    m = fr.highpass(ys[0])
    t = am.analyze_touches(m)
    a = t["onsets"][int(np.argmax(t["strengths"]))]
    hit = m[a:]
    p = np.abs(np.fft.rfft(hit * np.exp(-np.arange(len(hit)) / (0.5 * SR)), 1 << 17)) ** 2
    f = np.fft.rfftfreq(1 << 17, 1 / SR)
    top, q = [], p.copy()
    for _ in range(5):
        k = int(np.argmax(q))
        top.append((f[k], 10 * math.log10(p[k] / p.max())))
        q[(f > f[k] * 0.94) & (f < f[k] * 1.06)] = 0
    last = m[t["onsets"][-1]:]
    e = np.cumsum(last[::-1] ** 2)[::-1]
    e = 10 * np.log10(e / e[0] + 1e-15)
    i, j = int(np.argmax(e < -5)), int(np.argmax(e < -25))
    lv = [20 * math.log10(np.sqrt(np.mean(y ** 2))) for y in ys]
    print(f"touches   {events(m)}")
    print("tones     " + ", ".join(f"{h:.0f} Hz ({d:+.0f} dB)" for h, d in top))
    print(f"ring      T60 {3 * (j - i) / SR if j > i else float('nan'):.2f} s after the last touch")
    print(f"colour    centroid {float((p * f).sum() / p.sum()):.0f} Hz at the loudest touch; dB per octave " + "  ".join(f"{c}:{d:+.0f}" for c, d in zip(OCTAVES, octaves(m))))
    print(f"level     peak {20 * math.log10(max(np.abs(y).max() for y in ys)):.1f} dBFS (loudest of 6 takes), take to take +-{np.std(lv):.1f} dB")
    save(doc, args.output)
    return 0


def parameters_of(doc: dict, reg: dict, patterns: list[str]) -> list[dict]:
    """node.param[=lo:hi]; * matches (touch.*). Structural and jitter settings
    are left out of wildcards."""
    skip = {"mode_count", "velocity", "source", "pattern", "motion", "oversample", "velocity_jitter", "position_jitter", "contact_jitter",
            "mode_jitter_cents", "noise_jitter_db", "timing_jitter_ms", "bounces", "hammer_mass"}
    driven = {(a["target"]["node"], a["target"]["parameter"]) for a in doc.get("automation", [])} | \
             {(b["target"]["node"], b["target"]["parameter"]) for b in doc.get("bindings", [])}
    out = {}
    for pat in patterns:
        name, _, rng = pat.partition("=")
        nid, _, pid = name.partition(".")
        found = False
        for n in doc["nodes"]:
            if not fnmatch.fnmatch(n["id"], nid):
                continue
            desc = {q["id"]: q for q in reg[(n["type"], n.get("node_version", 1))]["parameters"]}
            for k, q in desc.items():
                wild = "*" in pid
                if not fnmatch.fnmatch(k, pid) or "minimum" not in q or (n["id"], k) in driven:
                    continue
                if wild and (k in skip or k not in n["parameters"]):
                    continue
                lo, hi = (float(v) for v in rng.split(":")) if rng else (q["minimum"], q["maximum"])
                v = float(n["parameters"].get(k, q["default"]))
                log = lo > 0 and hi / lo > 20
                out[(n["id"], k)] = {"node": n["id"], "param": k, "lo": lo, "hi": hi, "log": log, "int": q["type"] == "int",
                                     "step": math.log(1.6) if log else 4.0 if k.endswith("_db") else (hi - lo) / 8, "value": v}
                found = True
        if not found:
            raise SystemExit(f"{pat}: no such parameter (or it is driven by automation or a macro)")
    return list(out.values())


def with_values(doc: dict, dims: list[dict], values: list[float]) -> dict:
    d = json.loads(json.dumps(doc))
    for q, v in zip(dims, values):
        fr._node(d, q["node"])["parameters"][q["param"]] = int(round(v)) if q["int"] else round(float(v), 6)
    return d


def save(doc: dict, path: str | None) -> None:
    if path:
        Path(path).write_text(json.dumps(doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"written   {path}")


def report(before: dict, after: dict) -> None:
    print(f"fair      {before['fair']} -> {after['fair']}")
    print("misfit    " + "  ".join(f"{k} {before['misfit_parts'][k]:+.2f}->{after['misfit_parts'].get(k, 9):+.2f}" for k in before["misfit_parts"]))


def try_values(args) -> int:
    doc = load(args.preset)
    b = Bench(doc, 12, fr.SELECT_SEED_BASE)
    new = changed(doc, args.changes)
    report(b.score(doc), b.score(new))
    save(new, args.output)
    return 0


def fit(args) -> int:
    """Pattern search over the chosen parameters, a batch of moves at a time."""
    start = time.time()
    doc = load(args.preset)
    b = Bench(doc, args.seeds, fr.TUNE_SEED_BASE)
    dims = parameters_of(doc, fr.registry(b.binary), args.changes)
    x = [q["value"] for q in dims]
    benches = [b] + [Bench(doc, args.seeds, fr.TUNE_SEED_BASE) for _ in range(args.jobs - 1)]

    def cost(job):
        i, v = job
        return benches[i].score(with_values(doc, dims, v))["energy_score"]
    best, renders, step = b.score(doc)["energy_score"], args.seeds, [q["step"] for q in dims]

    def moved(v, k, s):
        q, w = dims[k], list(v)
        w[k] = float(np.clip(w[k] * math.exp(s) if q["log"] else w[k] + s, q["lo"], q["hi"]))
        return w
    print(f"{doc['name']}: {len(dims)} parameters, start {best:.4f}")
    with ThreadPoolExecutor(args.jobs) as ex:
        for sweep in range(args.passes):
            moves = [(k, s) for k in range(len(dims)) for s in (step[k], -step[k])]
            gains = {}
            for a in range(0, len(moves), args.jobs):
                part = moves[a:a + args.jobs]
                cs = list(ex.map(cost, [(i, moved(x, k, s)) for i, (k, s) in enumerate(part)]))
                renders += len(part) * args.seeds
                for (k, s), c in zip(part, cs):
                    if c < best - 0.001 and c < gains.get(k, (best, 0))[0]:
                        gains[k] = (c, s)
            # All helpful moves together, the best half, or only the best one.
            order = sorted(gains, key=lambda k: gains[k][0])
            sets = [order[:n] for n in sorted({len(order), (len(order) + 1) // 2, min(3, len(order)), min(1, len(order))}) if n]
            tries = []
            for ks in sets:
                v = x
                for k in ks:
                    v = moved(v, k, gains[k][1])
                tries.append(v)
            for a in range(0, len(tries), args.jobs):
                cs = list(ex.map(cost, list(enumerate(tries[a:a + args.jobs]))))
                renders += len(cs) * args.seeds
                for v, c in zip(tries[a:a + args.jobs], cs):
                    if c < best:
                        best, x = c, v
            step = [s if k in gains else s / 2 for k, s in enumerate(step)]
            print(f"  pass {sweep + 1}: {best:.4f} ({len(gains)} useful moves, {renders} renders, {time.time() - start:.0f} s)", flush=True)
            if not gains and sweep >= 2:
                break
            if time.time() - start > args.minutes * 60:
                break
    new = with_values(doc, dims, x)
    check = Bench(doc, 16, fr.SELECT_SEED_BASE)           # seeds the search has not seen
    before, after = check.score(doc), check.score(new)
    report(before, after)
    print("changed   " + ", ".join(f"{q['node']}.{q['param']} {q['value']:.4g}->{v:.4g}" for q, v in zip(dims, x) if abs(v - q["value"]) > 1e-9))
    if after["energy_score"] >= before["energy_score"]:
        print("not better on fresh seeds: keeping the original")
        return 1
    save(new, args.output)
    return 0


def wav(args) -> int:
    import realism  # noqa: PLC0415
    docs = [load(args.old)] if args.old else []
    docs.append(load(args.preset))
    r, parts = fr.Renderer(fr.find_binary(None)), []
    for d in docs:
        n = min(5 * SR, int(d.get("render", {}).get("duration_frames", 5 * SR)))
        takes = [np.asarray(r.render({**d, "seed": 501 + k}, n, stereo=True)) for k in range(3)]
        y = np.concatenate([np.vstack([t, np.zeros((int(0.45 * SR), 2))]) for t in takes])
        parts += [y * 10 ** ((-20 - realism.lufs(y.mean(axis=1))) / 20), np.zeros((SR, 2))]
    y = np.concatenate(parts[:-1])
    y *= min(1.0, 0.89 / np.max(np.abs(y)))
    with wave.open(args.output, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes((y * 32767).astype("<i2").tobytes())
    print(f"{args.output}: 3 takes each" + (f", new from {len(parts[0]) / SR + 1:.1f} s" if args.old else ""))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name, func in (("look", look), ("hear", hear), ("try", try_values), ("fit", fit), ("wav", wav)):
        p = sub.add_parser(name)
        p.set_defaults(func=func)
        p.add_argument("preset")
        if name == "look":
            p.add_argument("--png")
        elif name == "wav":
            p.add_argument("output")
            p.add_argument("--old")
        else:
            p.add_argument("changes", nargs="*" if name == "hear" else "+")
            p.add_argument("-o", "--output")
        if name == "hear":
            p.add_argument("--seconds", type=float, default=4.0)
        if name == "fit":
            p.add_argument("--seeds", type=int, default=4)
            p.add_argument("--jobs", type=int, default=6)
            p.add_argument("--passes", type=int, default=8)
            p.add_argument("--minutes", type=float, default=6)
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")  # Windows consoles default to a legacy code page
    sys.exit(main())
