#!/usr/bin/env python3
"""Tests for python/evaluation/realism.py (P0 evaluation) and the physics
analysis -> document path of python/optimization/physics_fit.py.

Usage: test_realism.py <sonoforge-binary> <repo_root>
Requires numpy + scipy (+ scikit-learn for the detector; skipped otherwise).
"""
import json
import pathlib
import subprocess
import sys
import tempfile


def main() -> int:
    exe, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    try:
        import numpy as np  # noqa: PLC0415
        import scipy  # noqa: F401, PLC0415
    except ImportError:
        print("SKIP: numpy / scipy not installed")
        return 0
    sys.path.insert(0, str(root / "python" / "evaluation"))
    sys.path.insert(0, str(root / "python" / "optimization"))
    import physics_fit as pf  # noqa: PLC0415
    import realism as R  # noqa: PLC0415

    sr = 48000
    t = np.arange(sr * 2) / sr
    # BS.1770: a full-scale 997 Hz sine in one channel reads -3.01 LUFS.
    sine = np.sin(2 * np.pi * 997 * t)
    assert abs(R.lufs(sine) - (-3.01)) < 0.1, R.lufs(sine)
    assert abs(R.lufs(R.normalise_lufs(0.1 * sine)) - (-23.0)) < 0.05
    # Crest factor of a sine: 3.01 dB.
    assert abs(R.crest_db(sine) - 3.01) < 0.05

    rng = np.random.default_rng(1)
    noise = rng.standard_normal(len(t))
    decaying = noise * np.exp(-6.9078 * t / 0.8)            # T60 = 0.8 s
    t30 = R.band_t30(decaying)
    ok = np.isfinite(t30)
    assert ok.sum() >= 5 and np.all(np.abs(t30[ok] / 0.8 - 1) < 0.15), t30

    # Pair distances are zero for identical signals and grow with differences.
    assert R.mr_stft(decaying, decaying) < 1e-9
    assert R.envelope_dtw(decaying, decaying) < 1e-9
    other = noise * np.exp(-6.9078 * t / 0.2)
    assert R.mr_stft(decaying, other) > 0.1 and R.envelope_dtw(decaying, other) > 1.0

    # Descriptors: an impulsive decay has its peak early and a short attack;
    # a slow swell has a late peak.
    d_hit = R.descriptors(decaying[: sr // 2])
    swell = noise[: sr // 2] * np.linspace(0, 1, sr // 2) ** 2
    d_swell = R.descriptors(swell)
    assert d_hit["max_to_total"] < 0.05 < d_swell["max_to_total"]
    assert d_hit["log_attack_time"] < d_swell["log_attack_time"]
    assert set(R.SHAPE_KEYS) <= set(d_hit)

    # Detector on two clearly different classes is near-perfect; on the same
    # class it is near chance.
    try:
        import sklearn  # noqa: F401, PLC0415
    except ImportError:
        print("SKIP detector: scikit-learn not installed")
    else:
        rows = []
        for g in range(8):
            for k in range(4):
                n = rng.standard_normal(sr // 4)
                tt = np.arange(sr // 4) / sr
                rows.append({"group": f"g{g}", "synth": 0, "d": R.descriptors(n * np.exp(-tt / 0.05))})
                rows.append({"group": f"g{g}", "synth": 1, "d": R.descriptors(np.sin(2 * np.pi * (300 + 50 * k) * tt) * np.exp(-tt / 0.15))})
        det = R.detector(rows)
        assert det["auc"] > 0.9, det
        assert set(det["all"]) == {"descriptors/logistic", "descriptors/forest"} and "能分辨" in det["verdict"], det
        # Two halves of one distribution: whatever the AUC, the text must not
        # claim that they cannot be told apart.
        same = [{"group": f"g{g}", "synth": k % 2, "d": R.descriptors(rng.standard_normal(sr // 8) * np.exp(-np.arange(sr // 8) / sr / 0.05))}
                for g in range(10) for k in range(6)]
        det = R.detector(same)
        assert "没有结论" in det["verdict"] and "难以分辨" not in det["verdict"], det["verdict"]
        # Clips of one recording are not independent: resampling recordings
        # must give a wider interval than resampling clips.
        yy = np.tile([0, 1], 40)
        gg = np.repeat(np.arange(8), 10)
        pp = 0.5 + 0.2 * (yy - 0.5) + np.repeat(rng.standard_normal(8) * 0.3, 10) * np.where(yy == 1, 1, -1) + 0.05 * rng.standard_normal(80)
        width = lambda q: q["ci95"][1] - q["ci95"][0]  # noqa: E731
        assert width(R.grouped_auc(yy, pp, gg)) > 1.3 * width(R.grouped_auc(yy, pp, np.arange(80), stratify=True))
    # A steady sound whose loudest moment is its last: no decay was seen. This
    # used to return the sentinel of a click (-400 dB/s) and ruined whole sets.
    steady = 0.5 * noise[:sr].copy()
    steady[-90:] *= 3.0
    assert R.descriptors(steady)["decay_db_s"] == 0.0, R.descriptors(steady)["decay_db_s"]
    click = np.zeros(sr // 4)
    click[2400:2430] = 1.0
    assert R.descriptors(click)["decay_db_s"] < -300.0

    # Physics analysis -> document: a synthetic two-mode "recording" with one
    # rebound becomes a valid sf.physics.impact graph that renders.
    tt = np.arange(int(1.0 * sr)) / sr
    hit = (np.sin(2 * np.pi * 900 * tt) + 0.5 * np.sin(2 * np.pi * 2350 * tt)) * np.exp(-tt / 0.12)
    x = hit.copy()
    k = int(0.25 * sr)
    x[k:] += 0.5 * hit[: len(x) - k]
    doc, specs = pf.analyze_impact(np.stack([x, 0.9 * x], axis=1), "test_obj", "", "all")
    obj = doc["nodes"][0]
    assert obj["type"] == "sf.physics.impact" and obj["parameters"]["mode_count"] >= 2
    freqs = sorted(obj["parameters"][f"mode{i}_hz"] for i in range(1, obj["parameters"]["mode_count"] + 1))
    assert any(abs(f - 900) < 5 for f in freqs) and any(abs(f - 2350) < 10 for f in freqs), freqs
    # A weaker, later copy is a rebound: one trigger, the node bounces itself.
    assert obj["parameters"]["pattern"] == "bounce" and obj["parameters"]["bounces"] == 1, obj["parameters"]
    assert len(doc["events"]) == 1 and doc["automation"] == [] and "object.restitution=0.05:0.95" in specs
    # A light touch, the main blow, a light one: not a free rebound. One
    # trigger per hit with its measured strength, and no bounce model.
    y3 = np.zeros(int(1.5 * sr))
    for at, amp in ((0.0, 0.35), (0.4, 1.0), (0.85, 0.4)):
        k = int(at * sr)
        y3[k:k + len(hit)] += amp * hit[: len(y3) - k]
    seq, seq_specs = pf.analyze_impact(np.stack([y3, 0.9 * y3], axis=1), "knocks", "", "all")
    sp = seq["nodes"][0]["parameters"]
    assert len(seq["events"]) == 3 and sp.get("bounces", 0) == 0 and "pattern" not in sp, seq["events"]
    times = np.array([e["frame"] for e in seq["events"]]) / sr
    assert np.max(np.abs(times - [0.0, 0.4, 0.85])) < 0.01, times
    track = seq["automation"][0]
    assert track["target"] == {"node": "object", "parameter": "velocity"} and track["interpolation"] == "step"
    strength = np.array([q["value"] for q in track["points"]])
    assert np.max(np.abs(strength / strength[1] - [0.35, 1.0, 0.4])) < 0.12, strength
    assert not any(s.startswith(("object.restitution", "object.cluster")) for s in seq_specs)

    # Nothing resolvable: no resonator, and above all no default 440 Hz mode.
    import fit_reference as fr  # noqa: PLC0415
    reg = fr.registry(exe)
    empty = pf.object_params([], [{"db": -80.0, "ms": 40.0}] * 9)
    assert empty["mode_count"] == 0 and empty["mode1_db"] == -80.0
    silent = pf.for_engine(pf.document("empty", "", {**empty, "click_db": -20.0}, {}), reg)
    fr._node(silent, "room")["parameters"]["mix"] = 0.0
    lowest = next(q["minimum"] for q in reg[("sf.physics.impact", 1)]["parameters"] if q["id"] == "mode_count")
    assert silent["nodes"][0]["parameters"]["mode_count"] == lowest
    if lowest > 0:
        print("SKIP mode_count 0: this engine needs at least one mode (silenced instead)")
    z = fr.Renderer(exe).render(silent, sr // 2)
    assert z is not None and np.any(z), "the click must still sound"
    late = np.abs(np.fft.rfft(z[2400:] * np.hanning(len(z) - 2400)))
    assert late.max() < 1e-3 * np.abs(np.fft.rfft(z)).max(), "something rings"

    # A panel start: dense modes instead of the table; renders on this engine.
    pan = pf.for_engine(pf.as_panel(doc, np.stack([x, x], axis=1), "all", "door", "wood"), reg)
    pp = pan["nodes"][0]["parameters"]
    assert pp["mode_count"] >= 10 and pan["metadata"]["analysis"]["object"] == "panel"
    assert sum(k.endswith("_hz") and k.startswith("mode") for k in pp) == pp["mode_count"]
    assert np.any(fr.Renderer(exe).render(pan, sr // 2))
    with tempfile.TemporaryDirectory() as tmp:
        src = pathlib.Path(tmp) / "p.json"
        src.write_text(json.dumps(pf.add_macros(doc, "impact")), encoding="utf-8")
        out = pathlib.Path(tmp) / "p.wav"
        r = subprocess.run([str(exe), "render", str(src), "-o", str(out)], capture_output=True, text=True, encoding="utf-8")
        assert r.returncode == 0 and out.is_file(), r.stderr
    # Normalised score: 100 at (or below) the ceiling distance, raw-like above it.
    table = {"rec": {"total": 0.5}}
    assert R.normalised_score(0.4, "rec", table) == 100.0
    assert abs(R.normalised_score(0.5 + 0.263, "rec", table) - 90.0) < 0.2
    assert R.normalised_score(0.4, "missing", table) is None

    # ---- fair score: right amount of variation wins, more or less loses.
    import fair_score as S  # noqa: PLC0415
    def bank(seed, spread, tilt=0.0):
        r = np.random.default_rng(seed)
        tt = np.arange(sr // 4) / sr
        y = sum(10 ** ((-6 * k + tilt * k + spread * r.standard_normal()) / 20) * np.sin(2 * np.pi * f0 * tt + 6 * r.random())
                * np.exp(-tt / (0.05 * np.exp(0.1 * spread * r.standard_normal()))) for k, f0 in enumerate((300, 900, 2100, 4700, 9000)))
        return y + 1e-4 * r.standard_normal(len(tt))
    takes = [bank(k, 3.0) for k in range(16)]
    quiet = np.zeros(27)
    es = {a: np.mean([S.evaluate([bank(1000 + k, a) for k in range(10)], t, quiet)["energy_score"] for t in takes]) for a in (0.0, 3.0, 9.0)}
    plain = {a: np.mean([S.evaluate([bank(1000 + k, a) for k in range(10)], t, quiet)["plain"] for t in takes]) for a in (0.0, 9.0)}
    assert es[3.0] < es[0.0] - 0.01 and es[3.0] < es[9.0] - 0.01, es
    assert plain[0.0] > plain[9.0]                      # the plain score rewards standing still
    wrong = np.mean([S.evaluate([bank(1000 + k, 3.0, tilt=8.0) for k in range(10)], t, quiet)["energy_score"] for t in takes])
    assert wrong > es[3.0] + 0.1, (wrong, es)
    sp = S.Space(fr.features(takes[0]))
    v = [sp(fr.features(t)) for t in takes[:3]]          # a true metric, so the score is proper
    dist = lambda p, q: np.abs(p - q).sum()  # noqa: E731
    assert dist(v[0], v[1]) == dist(v[1], v[0]) and dist(v[0], v[2]) <= dist(v[0], v[1]) + dist(v[1], v[2]) + 1e-12

    # Polish recovers a perturbed physics model: the "recording" is the model
    # with one mode 9 dB louder and a softer contact; polishing the original
    # towards it must raise the score.
    model = pf.add_macros(doc, "impact")
    model["macros"], model["bindings"] = {}, []
    target = json.loads(json.dumps(model))
    tp = target["nodes"][0]["parameters"]
    tp["mode1_db"] = tp["mode1_db"] + 9.0
    tp["contact_ms"] = tp["contact_ms"] * 3.0
    rend = fr.Renderer(exe)
    rec = rend.render(target, int(0.8 * sr), stereo=True)
    # Judged on held-out seeds, like every reported score.
    before = fr.heldout_score(model, rec, exe, seeds=8)["mean"]
    polished = fr.polish(model, rec, exe, passes=2, max_renders=700)["document"]
    after = fr.heldout_score(polished, rec, exe, seeds=8)["mean"]
    assert after > before + 3.0, (before, after)
    for k in fr.PERFORMANCE_PARAMS:       # variation is calibrated elsewhere, not polished away
        assert polished["nodes"][0]["parameters"].get(k) == model["nodes"][0]["parameters"].get(k), k
    # ESC-50 benchmark features and set distance (no ESC-50 data needed).
    import esc50_bench as EB  # noqa: PLC0415
    clips_a = [noise[i * 9600:(i + 1) * 9600] * np.exp(-np.arange(9600) / 2000) for i in range(8)]
    clips_b = [np.sin(2 * np.pi * 700 * np.arange(9600) / sr) * np.exp(-np.arange(9600) / 3000) for _ in range(8)]
    FA = np.array([EB.features(c) for c in clips_a])
    FB = np.array([EB.features(c) for c in clips_b])
    assert FA.shape[1] == 26 + len(R.SHAPE_KEYS) + 6 and np.all(np.isfinite(FA))
    mu, sd = FA.mean(0), FA.std(0) + 1e-6
    assert EB.set_distance(FA, FA, mu, sd) < 1e-9
    assert EB.set_distance(FB, FA, mu, sd) > 1.0
    # One clip far outside must not decide the distance of the set.
    wild = np.vstack([FA, FA[:1]])
    wild[-1, 5] += 1e4 * sd[5]
    assert EB.set_distance(wild, FA, mu, sd) < 1.0

    # Clips from one source file stay together in the ESC-50 detector.
    src = np.array(["a", "a", "b", "b", "c", "c", "d", "d"])
    try:
        import sklearn  # noqa: F401, PLC0415
    except ImportError:
        print("SKIP ESC-50 detector: scikit-learn not installed")
    else:
        det = EB.detect(FA, FB, src)
        assert det["logistic"]["auc"] > 0.95 and det["sources"] == 4, det
    v = EB.variation(FB, FA, src, mu, sd)
    assert v["pair_renders"] < v["pair_other_source"], v        # identical-by-construction tones

    # ---- recording chain: for rendering only.
    import recording_chain as RC  # noqa: PLC0415
    plain = json.loads((root / "presets" / "physical_explosion.sfgraph.json").read_text(encoding="utf-8"))
    chain = {"lowcut_hz": 100.0, "highcut_hz": 6000.0, "noise_db": -50.0}
    worn = RC.wrap(plain, chain)
    assert RC.strip(worn) == plain and RC.wrap(plain, None) == plain
    a, b = (rend.render(q, sr) for q in (plain, worn))
    assert np.any(a) and not np.array_equal(a, b)
    with tempfile.TemporaryDirectory() as tmp:
        dest = pathlib.Path(tmp) / "p.sfgraph.json"
        RC.save_preset(dest, plain, {"recording_chain": chain})
        assert json.loads(dest.read_text(encoding="utf-8")) == plain and RC.load(dest) == chain
        try:
            RC.save_preset(dest, worn, {})
            raise AssertionError("a recording chain was exported")
        except ValueError:
            pass

    # ---- class-level fit: the exported file carries the variation itself.
    import set_fit as SF  # noqa: PLC0415
    dims = SF.space(plain, exe, "fireworks")       # assuming an engine with both fields
    ids = [d["id"] for d in dims]
    assert "@variation" in ids and "@jitter_ms" in ids and "@chain.highcut_hz" in ids
    u = np.full(len(dims), 0.5)
    preset, ch = SF.build(plain, dims, u)
    assert SF.build(plain, dims, u) == (preset, ch)                 # no script-side randomness
    assert all(0 < q["variation"] <= 0.5 for q in preset["macros"].values() if q.get("type", "float") == "float")
    assert len(preset["events"]) > 1 and all(e["jitter_ms"] > 0 for e in preset["events"])
    assert min(e["frame"] for e in preset["events"]) > max(e["jitter_ms"] for e in preset["events"]) * sr / 1000
    assert not any(n["type"] == RC.NODE_TYPE for n in preset["nodes"]) and set(ch) <= set(RC.PARAMS)
    support = fr.performance_support(exe)
    reduced = [d["id"] for d in SF.space(plain, exe, "fireworks", support)]
    assert ("@variation" in reduced) == support["variation"] and ("@jitter_ms" in reduced) == support["jitter_ms"]
    if all(support.values()):
        clean = {k: q for k, q in preset.items()}
        ys = EB.synth_clips(clean, 3, exe)
        assert len(ys) == 3 and not np.array_equal(ys[0], ys[1])
    else:
        print(f"SKIP rendered performance variation: engine support is {support}")

    # ---- hit-to-hit statistics.
    import per_hit as PH  # noqa: PLC0415
    one = noise[: sr // 4] * np.exp(-np.arange(sr // 4) / 2000)
    s = PH.hit_stats([one, one, one])
    assert s["level_sd_db"] == 0.0 and s["shape_sd_db"] == 0.0 and s["xcorr"] == 1.0, s
    s = PH.hit_stats([one, 10 ** (2 / 20) * one, 10 ** (4 / 20) * np.roll(one, 30)])
    assert abs(s["level_sd_db"] - 2.0) < 0.05 and s["shape_sd_db"] < 0.05 and s["xcorr"] > 0.99, s      # s.d. of 0, 2, 4 dB
    other = [rng.standard_normal(sr // 4) * np.exp(-np.arange(sr // 4) / 2000) for _ in range(6)]
    assert PH.hit_stats(other)["xcorr"] < 0.2 and PH.hit_stats(other)["shape_sd_db"] > 0.5
    rebounds = [one * 0.4 ** k for k in range(4)]
    assert not PH.repeated_gesture(rebounds) and PH.repeated_gesture([one, 0.8 * one, 1.1 * one, 0.9 * one])
    # Calibration moves towards the target from both sides, never past it.
    goal = {"level_sd_db": 1.5, "shape_sd_db": 1.5, "xcorr": 0.85, "typical": True}
    for start in (0.0, 1.0):
        d = json.loads(json.dumps(model))
        q = d["nodes"][0]["parameters"]
        q.update({"velocity_jitter": start, "position_jitter": start, "contact_jitter": 0.8 * start, "mode_jitter_cents": 40.0 * start})
        cal = PH.calibrate(d, exe, goal, passes=3)
        assert cal["mismatch"] <= PH.mismatch(cal["before"], goal) and abs(cal["after"]["level_sd_db"] - 1.5) < 0.6, cal["after"]

    print("OK: realism / physics_fit test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
