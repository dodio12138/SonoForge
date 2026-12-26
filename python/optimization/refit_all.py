#!/usr/bin/env python3
"""Refits every calibrated preset against its recording and tabulates before / after.

    python3 python/optimization/refit_all.py --estimate               # how long would it take?
    python3 python/optimization/refit_all.py --jobs 4                 # all of them
    python3 python/optimization/refit_all.py iron_door_knock --budget 60 --polish 800
    python3 python/optimization/refit_all.py --table                  # only the table of what is done

Nothing in presets/ is touched. Everything goes to --out (default
python/evaluation/candidates/refit/):
    <preset>.sfgraph.json   the candidate
    <preset>.result.json    scores, EQ usage, hit-to-hit spread, settings
    logs/<preset>.log       the fit's log
    table.json              the final table
Interrupted? Run the same command again: presets whose result was made with the
same settings, engine and source preset are skipped (--force refits them).

Scores in the table: held-out project seeds (fit_reference.REPORT_SEED_BASE),
mean and s.d. "take" says whether the candidate beat the current preset on the
*selection* seeds, both held to the same EQ limit; the held-out numbers are
for reading, not for choosing.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "evaluation"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_reference as fr  # noqa: E402
import fair_score  # noqa: E402
import per_hit  # noqa: E402
import physics_fit as pf  # noqa: E402
import realism as R  # noqa: E402

DEFAULT_OUT = ROOT / "python" / "evaluation" / "candidates" / "refit"
SETTINGS = ("budget", "restarts", "polish", "seeds", "report_seeds", "warm", "space", "third_eq", "eq_limit", "seed")


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()[:16]


def fingerprint(args, binary: Path, preset: Path) -> dict:
    return {"settings": {k: getattr(args, k) for k in SETTINGS}, "engine": sha(binary), "preset": sha(preset)}


def write_json(path: Path, data, indent: int = 1) -> None:
    """Complete or absent: an interrupted run leaves no half-written result."""
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=indent) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def names_of(args) -> list[str]:
    found = [p.name.removesuffix(".sfgraph.json") for p, _, cal in R.calibrated_presets(args.presets_dir)
             if (R.REFERENCE_DIR / f"{cal['stem']}.wav").is_file()]
    unknown = set(args.presets) - set(found)
    if unknown:
        raise SystemExit(f"not a calibrated preset with a local recording: {', '.join(sorted(unknown))}\navailable: {', '.join(found)}")
    return [n for n in found if not args.presets or n in args.presets]


# ---------------------------------------------------------------- one preset (runs in its own process)

def measure(doc: dict, x: np.ndarray, cal: dict, stem: str, binary: Path, args) -> dict:
    segment = cal.get("segment", "all")
    held = fr.Objective(x, binary, segment, args.report_seeds, fr.REPORT_SEED_BASE).rate(doc)[0].per_seed
    own, typical = fair_score.floors()
    fair = fair_score.score_preset(doc, cal, binary, own, typical, args.report_seeds)
    renderer = fr.Renderer(binary)
    node = fr._node(doc, "object")
    strikes = per_hit._struck(doc) is not None or bool(node and node["parameters"].get("pattern") == "periodic")
    limited = fr.limit_eq(doc, args.eq_limit)
    return {**fr.spread(held), "fair": fair, "eq": fr.eq_usage(doc),
            # Compared under the same EQ limit: older presets used up to 34 dB.
            # Energy score, not plain distance: that one prefers presets that never vary.
            "selection": fair_score.score_preset(limited, cal, binary, own, typical, args.report_seeds, fr.SELECT_SEED_BASE)["energy_score"],
            "eq_limited": fr.spread(fr.Objective(x, binary, segment, args.report_seeds, fr.REPORT_SEED_BASE).rate(limited)[0].per_seed),
            "per_hit": per_hit.preset_stats(doc, renderer, seeds=2, seed_base=fr.REPORT_SEED_BASE) if strikes else None}


def one(name: str, args, binary: Path) -> None:
    path = args.presets_dir / f"{name}.sfgraph.json"
    doc = json.loads(path.read_text(encoding="utf-8"))
    cal = doc["metadata"]["calibration"]
    stem = str(cal["reference"]).split("/")[-1].strip().rsplit(".", 1)[0]
    x = pf.load_recording(cal)
    log = lambda m: print(m, flush=True)  # noqa: E731
    started = time.time()
    before = measure(doc, x, cal, stem, args.before_binary or binary, args)
    log(f"{name}: current preset, held-out seeds {before['mean']} +- {before['sd']} (stored score {cal.get('score')}), EQ {before['eq']['max_db']} dB")
    out = pf.calibrate(path, binary, args.budget, args.seed, args.restarts, log=log, seeds=args.seeds, warm=args.warm, space=args.space,
                       third_eq=args.third_eq, eq_limit_db=args.eq_limit, polish_renders=args.polish, report_seeds=args.report_seeds)
    after = measure(out, x, cal, stem, binary, args)
    log(f"{name}: refitted, held-out seeds {after['mean']} +- {after['sd']}, EQ {after['eq']['max_db']} dB")
    c = out["metadata"]["calibration"]
    write_json(args.out / f"{name}.sfgraph.json", out, indent=2)
    write_json(args.out / f"{name}.result.json", {
        "preset": name, "reference": stem, "stored_score": cal.get("score"), "before": before, "after": after,
        "recording_per_hit": per_hit.recording_stats(x), "started_from": c["started_from"],
        "models_tried": c["models_tried"], "take": bool(after["selection"] < before["selection"]),
        "seconds": round(time.time() - started), "fingerprint": fingerprint(args, binary, path)})


# ---------------------------------------------------------------- estimate

def estimate(names: list[str], args, binary: Path) -> None:
    """Measures the CPU time of one sound (render + features) per preset and
    multiplies it with the number of sounds the settings lead to. CPU time, not
    elapsed time: other work on the machine must not inflate the estimate."""
    def cpu() -> float:
        t = os.times()
        return t.user + t.system + t.children_user + t.children_system
    total, rows = 0.0, []
    for n in names:
        doc = json.loads((args.presets_dir / f"{n}.sfgraph.json").read_text(encoding="utf-8"))
        cal = doc["metadata"]["calibration"]
        x = pf.load_recording(cal)
        kind = pf.preset_kind(doc)
        models = len(pf.starting_models(doc, x, kind, cal.get("segment", "all"), args.warm, args.space))
        o = fr.Objective(x, binary, cal.get("segment", "all"), args.seeds)
        t = cpu()
        for _ in range(3):
            o.rate(doc)
        per_sound = (cpu() - t) / (3 * args.seeds)
        s, coarse = args.seeds, max(60, args.budget // 3)
        runs = models * max(1, args.restarts if models == 1 else args.restarts - 1)
        # Refinement: about half the trials are abandoned after the first seed
        # (first seeds alone also cost a process start, hence 0.7 + 0.5 s).
        fit = runs * (coarse + max(4, coarse // 8) * s + 2 * args.budget * (0.7 + 0.5 * s))
        match = models * 2 * 22 * s + 8 * s
        sounds = fit + match + args.polish + 60 + 4 * args.report_seeds
        sec = sounds * per_sound
        if kind in ("impact", "periodic"):
            sec += 90 * per_sound * 8          # hit-to-hit calibration: 16 hits per evaluation, in longer renders
        rows.append((n, kind, models, len(o.ref) / fr.SAMPLE_RATE, per_sound, sounds, sec))
        total += sec
    print(f"{'preset':26s} {'kind':9s} models  length  per sound   sounds    time")
    for n, kind, models, length, ps, sounds, sec in sorted(rows, key=lambda r: -r[-1]):
        print(f"{n:26s} {kind:9s} {models:6d} {length:6.2f}s {ps * 1000:8.0f}ms {sounds:8.0f} {sec / 60:6.0f}min")
    wall = max(total / args.jobs, max(r[-1] for r in rows))
    print(f"total {total / 3600:.1f} h of CPU work, about {wall / 3600:.1f} h with --jobs {args.jobs} if that many cores are free "
          f"(load now {os.getloadavg()[0]:.0f} on {os.cpu_count()} cores; budget {args.budget}, restarts {args.restarts}, polish {args.polish}, seeds {args.seeds})")


# ---------------------------------------------------------------- table

def table(names: list[str], args) -> list[dict]:
    rows = []
    for n in names:
        p = args.out / f"{n}.result.json"
        if p.is_file():
            rows.append(json.loads(p.read_text(encoding="utf-8")))
    if not rows:
        print("no results yet")
        return rows

    def hit(s):
        return f"{s['level_sd_db']:4.1f}/{s['shape_sd_db']:3.1f}/{s['xcorr']:.2f}" if s else "-"
    print(f"\n{'':24s} stored   held-out seeds (mean +- s.d.)      fair score     EQ max dB    hit to hit: level sd/shape sd/xcorr")
    print(f"{'preset':24s} score    before        after      diff  bef.  after  bef. after   before         after          recording      start   take")
    for r in rows:
        b, a = r["before"], r["after"]
        print(f"{r['preset']:24s} {r['stored_score'] or 0:5.1f}  {b['mean']:5.1f} +-{b['sd']:4.1f}  {a['mean']:5.1f} +-{a['sd']:4.1f}  "
              f"{a['mean'] - b['mean']:+5.1f}  {b['fair']['fair']:5.1f} {a['fair']['fair']:5.1f}  {b['eq']['max_db']:4.1f} {a['eq']['max_db']:4.1f}  "
              f"{hit(b['per_hit']):14s} {hit(a['per_hit']):14s} {hit(r['recording_per_hit']):14s} {r.get('started_from') or '-':6s}  {'yes' if r['take'] else 'no'}")
    m = lambda side, k: float(np.mean([r[side][k] for r in rows]))  # noqa: E731
    print(f"{'mean of ' + str(len(rows)):24s}        {m('before', 'mean'):5.1f}         {m('after', 'mean'):5.1f}         "
          f"{m('after', 'mean') - m('before', 'mean'):+5.1f}")
    fps = {json.dumps(r["fingerprint"]["settings"], sort_keys=True) + r["fingerprint"]["engine"] for r in rows}
    if len(fps) > 1:
        print("NOTE: these results come from different settings or engines")
    write_json(args.out / "table.json", rows)
    return rows


# ---------------------------------------------------------------- driver

def run_all(names: list[str], args, binary: Path) -> int:
    logs = args.out / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    todo = []
    for n in names:
        p = args.out / f"{n}.result.json"
        if not args.force and p.is_file() and (args.out / f"{n}.sfgraph.json").is_file():
            if json.loads(p.read_text(encoding="utf-8")).get("fingerprint") == fingerprint(args, binary, args.presets_dir / f"{n}.sfgraph.json"):
                print(f"{n}: done already", flush=True)
                continue
        todo.append(n)
    # Longest sounds first, so that the last worker does not end up alone with one.
    length = {n: (args.presets_dir / f"{n}.sfgraph.json").stat().st_size for n in todo}
    for n in todo:
        d = json.loads((args.presets_dir / f"{n}.sfgraph.json").read_text(encoding="utf-8"))
        length[n] = d.get("render", {}).get("duration_frames", 0)
    todo.sort(key=lambda n: -length[n])
    env = {**os.environ, "OMP_NUM_THREADS": "1", "OPENBLAS_NUM_THREADS": "1", "MKL_NUM_THREADS": "1", "VECLIB_MAXIMUM_THREADS": "1"}
    base = [sys.executable, str(Path(__file__).resolve()), "--worker", "--out", str(args.out), "--presets-dir", str(args.presets_dir),
            "--binary", str(binary)]
    for k in SETTINGS:
        v = getattr(args, k)
        if isinstance(v, bool):
            base += [f"--{'' if v else 'no-'}{k.replace('_', '-')}"]
        else:
            base += [f"--{k.replace('_', '-')}", str(v)]
    if args.before_binary:
        base += ["--before-binary", str(args.before_binary)]
    running: dict[str, tuple] = {}
    failed = []
    try:
        while todo or running:
            while todo and len(running) < args.jobs:
                n = todo.pop(0)
                f = (logs / f"{n}.log").open("w", encoding="utf-8")
                running[n] = (subprocess.Popen([*base, n], stdout=f, stderr=subprocess.STDOUT, env=env), f, time.time())
                print(f"{n}: started ({logs / (n + '.log')})", flush=True)
            time.sleep(1.0)
            for n, (proc, f, t) in list(running.items()):
                if proc.poll() is None:
                    continue
                f.close()
                del running[n]
                ok = proc.returncode == 0
                failed += [] if ok else [n]
                print(f"{n}: {'finished' if ok else f'FAILED (exit code {proc.returncode}), see its log'} after {(time.time() - t) / 60:.1f} min, "
                      f"{len(todo) + len(running)} to go", flush=True)
    finally:
        for proc, f, _ in running.values():      # interrupted: finished presets keep their results
            proc.terminate()
            f.close()
    if failed:
        print(f"failed: {', '.join(failed)}")
    return 1 if failed else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("presets", nargs="*", help="preset names (default: every calibrated preset)")
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--budget", type=int, default=360, help="refinement evaluations per start (as in physics_fit)")
    ap.add_argument("--restarts", type=int, default=2)
    ap.add_argument("--polish", type=int, default=6000, help="polish renders (0 = none)")
    ap.add_argument("--seeds", type=int, default=fr.TUNE_SEEDS)
    ap.add_argument("--report-seeds", type=int, default=fr.REPORT_SEEDS)
    ap.add_argument("--seed", type=int, default=3, help="seed of the search itself")
    ap.add_argument("--eq-limit", type=float, default=fr.EQ_LIMIT_DB)
    ap.add_argument("--warm", action=argparse.BooleanOptionalAction, default=True, help="also start from the current preset")
    ap.add_argument("--space", action=argparse.BooleanOptionalAction, default=False, help="sf.effect.space instead of sf.effect.room")
    ap.add_argument("--third-eq", action=argparse.BooleanOptionalAction, default=True)
    ap.add_argument("--presets-dir", type=Path, default=ROOT / "presets")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--binary", default=None)
    ap.add_argument("--before-binary", type=Path, default=None, help="older engine for the `before` column (default: the same engine)")
    ap.add_argument("--allow-debug", action="store_true", help="run even if the engine is not an optimised build")
    ap.add_argument("--force", action="store_true", help="refit presets that are done")
    ap.add_argument("--estimate", action="store_true")
    ap.add_argument("--table", action="store_true")
    ap.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    args.out, args.presets_dir = args.out.resolve(), args.presets_dir.resolve()
    if args.out == args.presets_dir:
        raise SystemExit("--out must not be the presets directory: candidates never overwrite presets")
    binary = fr.find_binary(args.binary).resolve()
    if args.table:
        table(names_of(args), args)
        return 0
    info = fr.binary_info(binary)
    if not info["optimised"] and not args.allow_debug:
        raise SystemExit(f"{binary} is a {info['build_type']} build: a refit would take ~10x as long. Use a Release build, or --allow-debug.")
    if args.worker:
        args.out.mkdir(parents=True, exist_ok=True)
        one(args.presets[0], args, binary)
        return 0
    names = names_of(args)
    if args.estimate:
        estimate(names, args, binary)
        return 0
    status = run_all(names, args, binary)
    table(names, args)
    return status


if __name__ == "__main__":
    sys.exit(main())
