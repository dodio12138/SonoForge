#!/usr/bin/env python3
"""Tests for python/optimization/fit_reference.py (V0.6).

Usage: test_fit_reference.py <sonoforge-binary> <repo_root>
Requires numpy (skips otherwise).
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
    except ImportError:
        print("SKIP: numpy not installed")
        return 0
    sys.path.insert(0, str(root / "python" / "optimization"))
    import fit_reference as fr  # noqa: PLC0415

    base = json.loads((root / "presets/realistic_impact.sfgraph.json").read_text(encoding="utf-8"))
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="sf-fit-test-"))

    def render(doc, depth="24", frames=None):
        src, out = tmp / "t.json", tmp / f"t{depth}.wav"
        src.write_text(json.dumps(doc), encoding="utf-8")
        cmd = [str(exe), "render", str(src), "-o", str(out), "--bit-depth", depth]
        if frames:
            cmd += ["--duration-frames", str(frames)]
        subprocess.run(cmd, check=True, capture_output=True)
        return out.read_bytes()

    # WAV decoding: 16 / 24 / 32f decode to the same signal.
    decoded = {d: fr.read_wav_bytes(render(base, d, 24000))[0] for d in ("16", "24", "32f")}
    assert np.max(np.abs(decoded["24"] - decoded["32f"])) < 1e-5
    assert np.max(np.abs(decoded["16"] - decoded["32f"])) < 1e-3

    # Identity -> distance 0, score 100; level does not matter.
    x = decoded["32f"]
    fx = fr.features(x)
    assert fr.distance(fx, fx)["total"] == 0.0 and fr.score(0.0) == 100.0
    assert fr.distance(fx, fr.features(0.25 * x))["total"] < 1e-6

    # Onset segmentation: two hits 300 ms apart -> first_hit stops at the second.
    two = json.loads(json.dumps(base))
    two["events"].append({"frame": 14400, "target": {"node": "impact", "port": "trigger"}, "type": "trigger"})
    y, _ = fr.read_wav_bytes(render(two, "32f", 48000))
    on = fr.onsets(y)
    assert len(on) == 2 and abs(on[1] - 14400) < 600, on
    assert abs(len(fr.first_hit(y)) - (on[1] - on[0])) <= 1

    # Parameter recovery on a synthetic target (2 node parameters, small budget).
    target = json.loads(json.dumps(base))
    obj = next(n for n in target["nodes"] if n["id"] == "object")
    obj["parameters"].update({"fundamental_hz": 1500.0, "decay_s": 0.3})
    data = render(target, "32f")
    result = fr.fit_wav_bytes(data, base, exe, macros=[], params=["object.fundamental_hz=200:4000", "object.decay_s=0.05:3"],
                              coarse=24, refine_evals=50, seed=1)
    best = result["candidates"][0]
    f0, decay = best["values"]["object.fundamental_hz"], best["values"]["object.decay_s"]
    assert abs(f0 / 1500.0 - 1) < 0.08, best
    assert abs(decay / 0.3 - 1) < 0.35, best
    # The recording is one take (one seed) of the target. Over other seeds even
    # the true parameters do not score 100; the fit must come close to them.
    truth = fr.heldout_score(target, fr.read_wav_bytes(data, mono=False)[0], exe)
    assert best["heldout"]["mean"] > truth["mean"] - 6.0, (best["heldout"], truth)
    assert result["baseline_score"] < best["score"]

    # Bound parameters must be fitted through their macro.
    try:
        fr.param_space(base, exe, ["impact.energy"])
        raise AssertionError("macro-bound parameter accepted")
    except ValueError:
        pass
    # Enum dimension maps onto the option list.
    dim = fr.param_space(base, exe, ["object.mode_model"])[0]
    assert [fr._value(dim, u) for u in (0.0, 0.3, 0.6, 0.99)] == ["harmonic", "bar", "membrane", "bell"]

    # ---- seeds. One process renders a block of seeds, sample-identical to single renders.
    noisy = json.loads(json.dumps(base))
    r = fr.Renderer(exe)
    block = r.render_seeds(noisy, 12000, 41, 3, stereo=True)
    for k, y in enumerate(block):
        assert np.array_equal(y, r.render({**noisy, "seed": 41 + k}, 12000, stereo=True)), k
    # The reported candidates carry a held-out score on seeds the fit never rendered.
    held = best["heldout"]
    assert held["seeds"] == fr.REPORT_SEEDS and held["min"] <= held["mean"] <= held["max"], held
    assert result["seeds"]["tuned_on"] == fr.TUNE_SEEDS
    assert fr.TUNE_SEED_BASE + 100000 < fr.SELECT_SEED_BASE < fr.REPORT_SEED_BASE
    # An abandoned trial never looks better than what it was compared with.
    o = fr.Objective(x, exe)
    good = o.evaluate(target)
    assert good.complete and len(good.per_seed) == fr.TUNE_SEEDS and abs(good.total - np.mean(good.per_seed)) < 1e-12
    far = json.loads(json.dumps(target))
    next(n for n in far["nodes"] if n["id"] == "object")["parameters"].update({"fundamental_hz": 200.0, "decay_s": 3.0})
    ref_eval = o.evaluate(base)
    bad = o.evaluate(far, ref_eval)
    assert not bad.complete and len(bad.per_seed) == 1 and bad.total > ref_eval.total

    # ---- colour EQ. eq_response() is the response the engine's EQ really has.

    def with_eq(gains, thirds):
        d = fr._insert_eq(json.loads(json.dumps(base)))
        fr._node(d, "colour")["parameters"].update(gains)
        if thirds:
            c = next(c for c in d["connections"] if c["from"]["node"] == "colour")
            d["nodes"].insert(0, {"id": "colour3", "type": "sf.filter.third_octave_eq", "node_version": 1, "enabled": True,
                                  "parameters": dict(thirds)})
            to, c["to"] = c["to"], {"node": "colour3", "port": "audio_in"}
            d["connections"].append({"from": {"node": "colour3", "port": "audio_out"}, "to": to})
        return d
    eqd = with_eq({"eq1k_db": 9.0, "eq2k_db": -7.0}, {"band14_db": 6.0, "band18_db": 5.0})
    flat = with_eq({}, {"band1_db": 0.0})
    Y, Y0 = (np.fft.rfft(r.render(d, 48000), 48000) for d in (eqd, flat))
    f = np.array([300, 700, 1000, 1400, 2000, 3000, 5000])
    measured = 20 * np.log10(np.abs(Y[f] / Y0[f]))
    assert np.max(np.abs(measured - fr.eq_response(eqd, f.astype(float)))) < 0.1, (measured, fr.eq_response(eqd, f.astype(float)))
    # The limit is on the combined response: octave and third-octave gains add up.
    hot = with_eq({f"eq{n}_db": 12.0 if i % 2 else -12.0 for i, n in enumerate(fr.EQ_NAMES)}, {f"band{k}_db": (-1) ** (k // 3) * 24.0 for k in range(1, 28)})
    assert fr.eq_usage(hot)["max_db"] > 20.0
    cool = fr.limit_eq(hot)
    assert fr.eq_usage(cool)["max_db"] <= fr.EQ_LIMIT_DB and fr.eq_usage(cool)["max_db"] > 6.0, fr.eq_usage(cool)
    assert fr.limit_eq(cool) == cool
    # ... and polishing keeps it, even when the recording asks for more.
    boosted = with_eq({"eq4k_db": 24.0}, None)
    po = fr.polish(with_eq({}, {f"band{k}_db": 0.0 for k in range(1, 28)}), r.render(boosted, 24000), exe, passes=1, max_renders=250)
    assert po["eq"]["max_db"] <= fr.EQ_LIMIT_DB and np.max(np.abs(fr.eq_response(po["document"]))) <= fr.EQ_LIMIT_DB + 0.01, po["eq"]

    # ---- which engine is this?
    for kind, optimised in (("Debug", False), ("Release", True)):
        d = tmp / kind
        d.mkdir()
        (d / "CMakeCache.txt").write_text(f"CMAKE_BUILD_TYPE:STRING={kind}\n", encoding="utf-8")
        (d / "sonoforge").write_bytes(b"")
        info = fr.binary_info(d / "sonoforge")
        assert info["build_type"] == kind and info["optimised"] is optimised, info
    try:
        fr.find_binary(str(tmp / "missing"))
        raise AssertionError("a missing explicit binary fell back to another one")
    except FileNotFoundError:
        pass

    # ---- performance variation written into the document (engine support is optional here)
    support = fr.performance_support(exe)
    for field, ok in support.items():
        print(f"{'engine supports' if ok else 'SKIP: engine does not support'} `{field}`")

    print(f"OK: fit tests passed (recovered f0 {f0:.0f} Hz, decay {decay:.2f} s, score {best['score']})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
