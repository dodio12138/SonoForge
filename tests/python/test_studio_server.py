#!/usr/bin/env python3
"""Studio server test: starts tools/studio/server.py on a free port and
exercises the JSON API (presets, render, validation of inputs, static files).

Usage: test_studio_server.py <sonoforge-binary> <repo_root>
Standard library only.
"""
import base64
import json
import pathlib
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def request(base, path, body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(base + path, data=data, headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def main() -> int:
    exe, root = sys.argv[1], pathlib.Path(sys.argv[2])
    port = free_port()
    tmp = tempfile.TemporaryDirectory()
    listening = pathlib.Path(tmp.name) / "results.jsonl"
    env = dict(os.environ, SONOFORGE_LISTENING_FILE=str(listening))
    proc = subprocess.Popen([sys.executable, "-I", str(root / "tools/studio/server.py"), "--port", str(port),
                             "--sonoforge", exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    base = f"http://127.0.0.1:{port}"
    try:
        for _ in range(100):
            try:
                if request(base, "/api/info")[0] == 200:
                    break
            except OSError:
                time.sleep(0.05)
        else:
            print("FAIL: server did not start")
            return 1

        status, body = request(base, "/")
        assert status == 200 and b"SonoForge Studio" in body, "index.html not served"

        presets = json.loads(request(base, "/api/presets")[1])
        sword = next(p for p in presets if p["id"] == "presets/metal_sword_impact.sfgraph.json")
        size = next(m for m in sword["macros"] if m["id"] == "object_size")
        assert size["targets"] == [{"node": "resonator", "parameter": "fundamental_hz"}], size

        status, body = request(base, "/api/render", {"id": sword["id"], "macros": {"object_size": 0.9},
                                                     "seed": 5, "bit_depth": "24"})
        report = json.loads(body)
        assert status == 200 and report["ok"], report
        wav = base64.b64decode(report["wav_base64"])
        assert wav[:4] == b"RIFF" and wav[34] == 24, "expected a 24-bit WAV"
        f0 = report["resolved_parameters"]["resonator"]["fundamental_hz"]
        assert 190 < f0 < 210, f0

        # registry + project detail
        nodes = json.loads(request(base, "/api/nodes")[1])
        assert any(n["type"] == "sf.resonator.modal" for n in nodes)
        detail = json.loads(request(base, "/api/project?id=" + sword["id"])[1])
        assert [n["id"] for n in detail["nodes"]][:2] == ["impact", "resonator"]
        assert {"macro": "object_size", "node": "resonator", "parameter": "fundamental_hz"} in detail["bindings"]

        # advanced-mode overrides reach the engine (unbound parameter)
        status, body = request(base, "/api/render", {"id": sword["id"], "overrides": {
            "resonator": {"parameters": {"mode_model": "membrane", "mode_count": 20}}}})
        report = json.loads(body)
        assert report["ok"], report
        assert report["resolved_parameters"]["resonator"]["mode_model"] == "membrane"
        assert report["resolved_parameters"]["resonator"]["mode_count"] == 20
        # out-of-range override: engine reports it with a field path
        report = json.loads(request(base, "/api/render", {"id": sword["id"], "overrides": {
            "resonator": {"parameters": {"decay_s": 99.0}}}})[1])
        assert not report["ok"]
        assert any(d.get("field_path") == "nodes[1].parameters.decay_s" for d in report["diagnostics"]), report
        # bypassing a node is allowed
        report = json.loads(request(base, "/api/render", {"id": sword["id"], "overrides": {
            "contact_noise": {"enabled": False}}})[1])
        assert report["ok"]

        # graph editor: render a full edited document (extra lowpass node)
        doc = json.loads(request(base, "/api/document?id=" + sword["id"])[1])
        doc["nodes"].append({"id": "lp", "type": "sf.filter.svf", "node_version": 1,
                             "parameters": {"mode": "lowpass", "cutoff_hz": 300.0}})
        doc["connections"] = [c for c in doc["connections"]
                              if not (c["from"]["node"] == "resonator" and c["to"]["node"] == "mix")]
        doc["connections"] += [{"from": {"node": "resonator", "port": "audio_out"}, "to": {"node": "lp", "port": "audio_in"}},
                               {"from": {"node": "lp", "port": "audio_out"}, "to": {"node": "mix", "port": "audio_in"}}]
        report = json.loads(request(base, "/api/render", {"id": sword["id"], "document": doc})[1])
        assert report["ok"] and report["resolved_parameters"]["lp"]["cutoff_hz"] == 300.0, report
        # a broken document is reported by the engine (second input on a single-input port)
        broken = json.loads(json.dumps(doc))
        broken["connections"].append({"from": {"node": "mix", "port": "audio_out"},
                                      "to": {"node": "resonator", "port": "excitation_in"}})
        report = json.loads(request(base, "/api/render", {"id": sword["id"], "document": broken})[1])
        assert not report["ok"] and any(d["code"] == "E_MULTIPLE_INPUTS" for d in report["diagnostics"]), report
        assert request(base, "/api/render", {"id": sword["id"], "document": {"format": "x"}})[0] == 400

        for bad in ({"id": sword["id"], "overrides": {"ghost": {"parameters": {}}}},
                    {"id": sword["id"], "overrides": {"resonator": {"parameters": {"decay_s": [1]}}}},
                    {"id": sword["id"], "overrides": {"resonator": {"enabled": "no"}}},
                    {"id": sword["id"], "macros": {"nope": 1}},
                    {"id": sword["id"], "macros": {"object_size": "x"}},
                    {"id": sword["id"], "seed": -1},
                    {"id": "../../etc/passwd"}):
            status, _ = request(base, "/api/render", bad)
            assert status in (400, 404), (bad, status)
        assert request(base, "/../README.md")[0] == 404

        # Comparison page: the calibrated presets are listed; a comparison either
        # works (reference recording present locally) or says it is missing.
        entries = json.loads(request(base, "/api/compare/list")[1])
        assert len(entries) >= 10 and all("reference" in e and "has_reference" in e for e in entries), entries[:2]
        status, body = request(base, "/api/compare", {"id": sword["id"]})
        assert status == 400, status                      # not a calibrated preset
        entry = entries[0]
        status, body = request(base, "/api/compare", {"id": entry["id"]})
        if entry["has_reference"]:
            result = json.loads(body)
            if status == 200:
                assert 0 <= result["score"] <= 100 and result["parts"] and result["real_wav"] and result["synth_wav"]
                assert len(result["plots"]["spectrum"]["real"]) == len(result["plots"]["band_hz"])
            else:
                assert "numpy" in result.get("error", ""), result
        else:
            assert status == 404, status
        assert request(base, "/compare.html")[0] == 200

        # Listening tests: trial clips (when the recording is present), results stored locally.
        assert request(base, "/listen.html")[0] == 200
        status, body = request(base, "/api/listening/trial", {"id": entry["id"]})
        if entry["has_reference"] and status == 200:
            trial = json.loads(body)
            ids = [c["id"] for c in trial["conditions"]]
            assert ids[:3] == ["reference", "anchor", "current"], ids
            assert all(c["wav"] for c in trial["conditions"])
        else:
            assert status in (404, 500), status
        assert request(base, "/api/listening/result", {"mode": "mushra", "preset": entry["id"],
                                                       "ratings": {"reference": 95, "current": 40}})[0] == 200
        assert request(base, "/api/listening/result", {"mode": "2afc", "trials": [
            {"preset": entry["id"], "condition": "current", "correct": True},
            {"preset": entry["id"], "condition": "current", "correct": False}]})[0] == 200
        assert request(base, "/api/listening/result", {"mode": "mushra", "ratings": {"x": 101}})[0] == 400
        assert request(base, "/api/listening/result", {"mode": "nope"})[0] == 400
        summary = json.loads(request(base, "/api/listening/summary")[1])
        assert summary["sessions"] == 2 and summary["mushra"]["current"]["mean"] == 40.0, summary
        assert summary["afc"]["current"] == {"correct": 1, "n": 2, "rate": 0.5, "p_above_chance": 0.75}, summary
        assert listening.is_file() and len(listening.read_text(encoding="utf-8").splitlines()) == 2

        print("OK: studio server test passed")
        return 0
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        tmp.cleanup()


if __name__ == "__main__":
    sys.exit(main())
