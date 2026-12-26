#!/usr/bin/env python3
"""CLI smoke test: validate, render, variants, format, nodes --json.

Usage: test_cli_smoke.py <sonoforge-binary> <repo_root> <work_dir>
Uses only the Python standard library.
"""
import json
import pathlib
import shutil
import subprocess
import sys
import wave


def run(cmd, expect=0):
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8")
    if proc.returncode != expect:
        print(f"FAIL: {' '.join(map(str, cmd))} -> {proc.returncode} (expected {expect})")
        print(proc.stdout)
        print(proc.stderr)
        sys.exit(1)
    return proc


def main() -> int:
    exe, root, work = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    preset = root / "presets" / "metal_sword_impact.sfgraph.json"

    # nodes --json lists the registry
    nodes = json.loads(run([exe, "nodes", "--json"]).stdout)
    types = {n["type"] for n in nodes}
    for t in ("sf.excitation.impact", "sf.resonator.modal", "sf.io.output"):
        assert t in types, f"missing node type {t}"

    # validate ok / invalid
    run([exe, "validate", preset])
    bad = json.loads(preset.read_text(encoding="utf-8"))
    bad["connections"].append({"from": {"node": "impact", "port": "audio_out"},
                               "to": {"node": "contact_env", "port": "trigger"}})
    bad_path = work / "bad.json"
    bad_path.write_text(json.dumps(bad), encoding="utf-8")
    diags = json.loads(run([exe, "validate", bad_path, "--json"], expect=1).stdout)
    assert any(d["code"] == "E_PORT_KIND_MISMATCH" for d in diags), diags

    # render 24-bit stereo WAV with a macro override
    out = work / "sword.wav"
    stats = json.loads(run([exe, "render", preset, "-o", out, "--macro", "impact_energy=0.5",
                            "--stats-json"]).stdout)
    with wave.open(str(out), "rb") as w:
        assert w.getnchannels() == 2
        assert w.getframerate() == 48000
        assert w.getsampwidth() == 3
        assert w.getnframes() == stats["frames"] > 0

    # render --json: one report object with diagnostics, stats and resolved parameters
    report = json.loads(run([exe, "render", preset, "-o", work / "r.wav", "--json",
                             "--macro", "object_size=0.2"]).stdout)
    assert report["ok"] and report["stats"]["frames"] > 0
    assert 850 < report["resolved_parameters"]["resonator"]["fundamental_hz"] < 950
    assert any(d["code"] == "W_MODES_ABOVE_NYQUIST" for d in report["diagnostics"])

    # determinism through the CLI: identical bytes
    out2 = work / "sword2.wav"
    run([exe, "render", preset, "-o", out2, "--macro", "impact_energy=0.5", "--block", "64"])
    assert out.read_bytes() == out2.read_bytes(), "render differs between runs/block sizes"

    # variants
    vdir = work / "variants"
    run([exe, "variants", preset, "--count", "5", "--out-dir", vdir, "--bit-depth", "16"])
    summary = json.loads((vdir / "variants.json").read_text(encoding="utf-8"))
    assert len(summary) == 5 and all(r["ok"] for r in summary)
    digests = {pathlib.Path(r["file"]).read_bytes() for r in summary}
    assert len(digests) == 5, "seed variants should differ"

    # format round trip is stable
    f1 = work / "f1.json"
    f2 = work / "f2.json"
    run([exe, "format", preset, "-o", f1])
    run([exe, "format", f1, "-o", f2])
    assert f1.read_text(encoding="utf-8") == f2.read_text(encoding="utf-8")

    print("OK: CLI smoke test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
