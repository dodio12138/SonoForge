#!/usr/bin/env python3
"""SonoForge Studio — local web UI server (simple mode).

Serves the web UI in tools/studio/web/ and a small JSON API that drives the
`sonoforge` CLI. Python standard library only; binds to 127.0.0.1.

    python3 tools/studio/server.py            # then open http://127.0.0.1:8765
    python3 tools/studio/server.py --port 9000 --sonoforge build/release/sonoforge

API
    GET  /api/info                  engine version, binary path
    GET  /api/presets               presets / examples / user projects with macros
    GET  /api/nodes                 node registry (ports, parameter metadata)
    GET  /api/project?id=...        nodes, bindings and automation targets of a project
    GET  /api/document?id=...       the full project document (JSON)
    POST /api/render                {id, document | (macros, seed, overrides), bit_depth} -> report + base64 WAV
    POST /api/save                  {id, document | (macros, seed, overrides), name} -> new project in projects/
    POST /api/generate              {prompt, mode: auto|rules|claude} -> {document, explanation, mode}
    GET  /api/described             sounds made from a description: versions, what changed, ratings
    GET  /api/described/document?id=...&v=N   the Sound Graph of one version
    GET  /api/describe              the current or last run {state, stage, sound, version, error, seconds, cost}
    POST /api/describe              {prompt} -> first version, or {id, version, feedback} -> next version.
                                    Runs in the background through the local Claude Code CLI.
    POST /api/describe/cancel       stop the current run
    POST /api/described/rate        {id, version, verdict: yes|near|no, tags, note}
    GET  /api/live?seen=N           the open sound {id, doc, ai: {rev, why, changes}}; waits for an AI change after N
    POST /api/live                  {id, doc, seen} from the page
    GET  /api/live/look | sounds | guide?node=...   for an AI (tools/mcp/server.py): the open sound measured and
    POST /api/live/change | open | create           drawn, and changes that the page follows.
    GET  /api/compare/list          calibrated presets and whether their reference recording is present locally
    POST /api/compare               {id, document?} -> score, per-component distances, both clips (base64 WAV)
                                    and plot data (envelopes, spectra, band spectrograms, stereo width)
    POST /api/listening/trial       {id} -> loudness-normalised (-23 LUFS) clips for a listening test: the
                                    reference recording, a 3.5 kHz low-passed anchor, the current preset, the
                                    frozen v0.7 baseline and any candidates in python/evaluation/candidates/
    POST /api/listening/result      {listener, mode: mushra|2afc, ...} -> appended to listening/results.jsonl
    GET  /api/listening/summary     mean ratings per condition, 2AFC accuracy, score/rating correlation

The reference recordings (reference/, gitignored) never leave this machine:
the server only listens on 127.0.0.1.

`document` is a complete, possibly edited Sound Graph (graph editor). The
engine validates it fully; `id` still selects the asset root.

`overrides` (advanced mode): {node_id: {"parameters": {param: value}, "enabled": bool}}.
The engine remains the authority on types and ranges; its diagnostics carry
field paths such as nodes[1].parameters.decay_s.
"""
from __future__ import annotations

import argparse
import base64
import json
import math
import mimetypes
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "semantic"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import described  # noqa: E402  (description -> versions of a sound)
import live  # noqa: E402  (the open sound, shared with an AI)
import text_to_sound  # noqa: E402  (V0.5 text -> sound graph)
WEB_DIR = Path(__file__).resolve().parent / "web"
REFERENCE_DIR = ROOT / "reference" / "taira-komori"
BASELINE_DIR = ROOT / "python" / "evaluation" / "baseline" / "v0.7"
CANDIDATE_DIR = ROOT / "python" / "evaluation" / "candidates"
# gitignored: local listening-test results (SONOFORGE_LISTENING_FILE overrides, e.g. in tests)
LISTENING_FILE = Path(os.environ.get("SONOFORGE_LISTENING_FILE") or ROOT / "listening" / "results.jsonl")
PROJECT_DIRS = [("presets", "Presets"), ("examples", "Examples"), ("projects", "My projects")]
MAX_BODY = 1 << 20
BIT_DEPTHS = {"16", "24", "32f"}


def find_binary(explicit: str | None) -> Path:
    candidates = [Path(explicit)] if explicit else []
    candidates += [ROOT / "build" / "release" / "sonoforge", ROOT / "build" / "sonoforge",
                   ROOT / "build" / "faust" / "sonoforge"]
    for c in candidates:
        c = c if c.is_absolute() else (ROOT / c)
        if c.is_file():
            return c.resolve()
    found = shutil.which("sonoforge")
    if found:
        return Path(found)
    sys.exit("error: sonoforge binary not found; build it first:  cmake --preset release && "
             "cmake --build --preset release")


def load_json(path: Path) -> dict | None:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def macro_list(doc: dict) -> list[dict]:
    """Normalises the project's macros and attaches their binding targets."""
    targets: dict[str, list[dict]] = {}
    for b in doc.get("bindings", []) or []:
        src = str(b.get("source", ""))
        if src.startswith("macros."):
            targets.setdefault(src[len("macros."):], []).append(b.get("target", {}))
    out = []
    for mid, m in (doc.get("macros") or {}).items():
        if not isinstance(m, dict):
            m = {"value": m}
        mtype = m.get("type", "float")
        out.append({
            "id": mid,
            "label": m.get("label") or mid,
            "type": mtype,
            "value": m.get("value"),
            "minimum": m.get("minimum", 0.0 if mtype in ("float", "int") else None),
            "maximum": m.get("maximum", 1.0 if mtype in ("float", "int") else None),
            "options": m.get("options", []),
            "stops": m.get("stops", []),
            "targets": targets.get(mid, []),
        })
    return out


def discover_projects() -> dict[str, dict]:
    projects: dict[str, dict] = {}
    for folder, group in PROJECT_DIRS:
        d = ROOT / folder
        if not d.is_dir():
            continue
        for path in sorted(d.glob("*.json")):
            doc = load_json(path)
            if not doc or doc.get("format") != "sonoforge.soundgraph":
                continue
            rel = path.relative_to(ROOT).as_posix()
            meta = doc.get("metadata") or {}
            audio = doc.get("audio") or {}
            projects[rel] = {
                "id": rel,
                "group": group,
                "name": doc.get("name", path.stem),
                "description": meta.get("description", ""),
                "tags": meta.get("tags", []),
                "seed": doc.get("seed", 0),
                "sample_rate": audio.get("sample_rate"),
                "channels": audio.get("output_channels"),
                "node_count": len(doc.get("nodes", [])),
                "macros": macro_list(doc),
            }
    return projects


class ApiError(Exception):
    def __init__(self, status: int, message: str):
        super().__init__(message)
        self.status = status


def check_macros(project: dict, macros: object) -> list[str]:
    """Returns --macro arguments for known macros with sane values."""
    if macros is None:
        return []
    if not isinstance(macros, dict):
        raise ApiError(400, "macros must be an object")
    known = {m["id"]: m for m in project["macros"]}
    args = []
    for key, value in macros.items():
        m = known.get(key)
        if m is None:
            raise ApiError(400, f"unknown macro {key!r}")
        if m["type"] == "enum":
            if value not in m["options"]:
                raise ApiError(400, f"invalid option for {key!r}")
            text = str(value)
        elif m["type"] == "bool":
            text = "true" if bool(value) else "false"
        else:
            if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
                raise ApiError(400, f"macro {key!r} must be a finite number")
            text = repr(float(value)) if m["type"] == "float" else str(int(round(value)))
        args += ["--macro", f"{key}={text}"]
    return args


def apply_macros(doc: dict, project: dict, macros: object) -> None:
    check_macros(project, macros)  # raises on unknown / invalid values
    known = {m["id"]: m for m in project["macros"]}
    target = doc.setdefault("macros", {})
    for key, value in (macros or {}).items():
        m = known[key]
        if m["type"] == "int":
            value = int(round(value))
        elif m["type"] == "float":
            value = float(value)
        elif m["type"] == "bool":
            value = bool(value)
        if isinstance(target.get(key), dict):
            target[key]["value"] = value
        else:
            target[key] = value


def apply_overrides(doc: dict, overrides: object) -> None:
    if overrides is None:
        return
    if not isinstance(overrides, dict):
        raise ApiError(400, "overrides must be an object")
    nodes = {n.get("id"): n for n in doc.get("nodes", [])}
    for node_id, ov in overrides.items():
        node = nodes.get(node_id)
        if node is None or not isinstance(ov, dict):
            raise ApiError(400, f"unknown node {node_id!r} in overrides")
        if "enabled" in ov:
            if not isinstance(ov["enabled"], bool):
                raise ApiError(400, "enabled must be a boolean")
            node["enabled"] = ov["enabled"]
        params = ov.get("parameters") or {}
        if not isinstance(params, dict):
            raise ApiError(400, "overrides.parameters must be an object")
        for key, value in params.items():
            ok_number = isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)
            if not isinstance(key, str) or not (ok_number or isinstance(value, (bool, str))):
                raise ApiError(400, f"invalid override value for {node_id}.{key}")
            node.setdefault("parameters", {})[key] = value


def check_seed(seed: object) -> list[str]:
    if seed is None:
        return []
    if isinstance(seed, bool) or not isinstance(seed, int) or seed < 0 or seed > 2**53:
        raise ApiError(400, "seed must be a non-negative integer")
    return ["--seed", str(seed)]


def calibration_of(doc: dict) -> dict | None:
    cal = (doc.get("metadata") or {}).get("calibration")
    if not isinstance(cal, dict) or "reference" not in cal:
        return None
    stem = str(cal["reference"]).split("/")[-1].strip().rsplit(".", 1)[0]
    return {**cal, "stem": stem, "wav": REFERENCE_DIR / f"{stem}.wav"}


def compare_list() -> list[dict]:
    out = []
    for pid, project in discover_projects().items():
        doc = load_json(ROOT / pid) or {}
        cal = calibration_of(doc)
        if cal is None:
            continue
        out.append({"id": pid, "name": project.get("name"), "description": (doc.get("metadata") or {}).get("description", ""),
                    "reference": cal["stem"], "has_reference": cal["wav"].is_file(), "score": cal.get("score"),
                    "normalised": (cal.get("fair") or {}).get("fair"),
                    "model": cal.get("model"), "segment": cal.get("segment", "all")})
    return sorted(out, key=lambda e: e["name"] or "")


def _wav16(x) -> bytes:
    import io  # noqa: PLC0415
    import wave  # noqa: PLC0415
    import numpy as np  # noqa: PLC0415
    y = (np.clip(x, -1.0, 1.0) * 32767.0).astype("<i2")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(y.shape[1] if y.ndim == 2 else 1)
        w.setsampwidth(2)
        w.setframerate(48000)
        w.writeframes(y.reshape(-1).tobytes())
    return buf.getvalue()


WEIGHTS = {"spectrum": 1.0, "bands": 1.0, "decay": 0.7, "centroid": 0.5, "attack": 0.5, "stereo": 0.5}
LABELS = {"spectrum": "Tone (average spectrum)", "bands": "Tone over time", "decay": "Decay", "centroid": "Brightness over time",
          "attack": "Attack", "stereo": "Stereo"}


_REAL_FLOORS = None      # fair_score.floors(), measured once per server


def compare(binary: Path, doc: dict, cal: dict) -> dict:
    if not cal["wav"].is_file():
        raise ApiError(404, f"There is no recording {cal['stem']} on this computer")
    try:
        import numpy as np  # noqa: PLC0415
    except ImportError as exc:
        raise ApiError(500, "This needs numpy and scipy") from exc
    sys.path.insert(0, str(ROOT / "python" / "optimization"))
    import fit_reference as fr  # noqa: PLC0415
    x, rate = fr.read_wav_bytes(cal["wav"].read_bytes(), mono=False)
    x = fr.resample(x, rate)
    if x.ndim == 1:
        x = np.stack([x, x], axis=1)
    ref = fr.trim_reference(fr.first_hit(x) if cal.get("segment") == "first" else x)
    syn = fr.Renderer(binary).render(doc, len(ref), stereo=True)
    if syn is None:
        raise ApiError(422, "The engine could not render it; see Diagnostics")
    syn = syn[: len(ref)]
    fa, fb = fr.features(ref, noise=fr.measure_noise(x)), fr.features(syn)
    d = fr.distance(fa, fb)
    frames = min(len(fa["band_power"]), len(fb["band_power"]))
    floor = np.maximum(fa["noise"], fb["noise"])
    va, vb = fr._view(fa, floor, frames), fr._view(fb, floor, frames)

    def env(z, ms=5):
        m = z.mean(axis=1)
        h = 48 * ms
        n = max(1, len(m) // h)
        e = 20 * np.log10(np.sqrt(np.mean(m[: n * h].reshape(n, h) ** 2, axis=1)) + 1e-9)
        return np.maximum(e - e.max(), -80.0)

    def r(a, nd=1):
        return [None if not np.isfinite(v) else round(float(v), nd) for v in np.asarray(a).ravel()]

    def norm(z):
        rms = float(np.sqrt(np.mean(z ** 2))) + 1e-12
        return z, rms

    ref_n, ref_rms = norm(ref)
    syn_n, syn_rms = norm(syn)
    peak = max(float(np.abs(ref).max()), float(np.abs(syn * ref_rms / syn_rms).max()), 1e-9)
    gain = 0.89 / peak  # both clips loudness-matched (same rms) and sharing one peak normalisation
    parts = [{"id": k, "label": LABELS[k], "distance": round(d[k], 3), "weight": WEIGHTS[k],
              "loss": round(WEIGHTS[k] * d[k], 3)} for k in WEIGHTS if k in d]
    sys.path.insert(0, str(ROOT / "python" / "evaluation"))
    try:
        import fair_score  # noqa: PLC0415
        global _REAL_FLOORS
        if _REAL_FLOORS is None:
            _REAL_FLOORS = fair_score.floors()
        normalised = fair_score.score_preset(doc, cal, binary, *_REAL_FLOORS, seeds=8)["fair"]
    except (ImportError, OSError, ValueError, RuntimeError):      # needs the recordings with repeated hits
        normalised = None
    return {
        "ok": True, "score": fr.score(d["total"]), "normalised": normalised, "total": round(d["total"], 3), "parts": parts,
        "seconds": round(len(ref) / 48000, 3),
        "real_wav": base64.b64encode(_wav16(ref * gain)).decode("ascii"),
        "synth_wav": base64.b64encode(_wav16(syn * ref_rms / syn_rms * gain)).decode("ascii"),
        "plots": {
            # Plots use the metric's view (above 40 Hz); playback stays unfiltered.
            "envelope_ms": 5, "envelope": {"real": r(env(fr.highpass(ref))), "synth": r(env(fr.highpass(syn)))},
            "band_hz": r(np.sqrt(fr.BAND_EDGES[:-1] * fr.BAND_EDGES[1:]), 0),
            "spectrum": {"real": r(va["spectrum"]), "synth": r(vb["spectrum"])},
            "frame_ms": 20, "bands": {"real": [r(row, 0) for row in va["bands"]], "synth": [r(row, 0) for row in vb["bands"]]},
            "centroid_hz": {"real": r(2 ** va["centroid"], 0), "synth": r(2 ** vb["centroid"], 0)},
            "attack_env": {"real": r(fa["attack_env"]), "synth": r(fb["attack_env"])},
            "stereo_bands": ["<500 Hz", "0.5–2 kHz", "2–8 kHz", ">8 kHz"],
            "stereo": {"real": r(fa.get("stereo", [])), "synth": r(fb.get("stereo", []))},
        },
        "calibration": {k: v for k, v in cal.items() if k not in ("wav",)},
    }


def _reference_clip(cal: dict):
    import numpy as np  # noqa: PLC0415
    sys.path.insert(0, str(ROOT / "python" / "optimization"))
    import fit_reference as fr  # noqa: PLC0415
    if not cal["wav"].is_file():
        raise ApiError(404, f"There is no recording {cal['stem']} on this computer")
    x, rate = fr.read_wav_bytes(cal["wav"].read_bytes(), mono=False)
    x = fr.resample(x, rate)
    if x.ndim == 1:
        x = np.stack([x, x], axis=1)
    return fr, fr.trim_reference(fr.first_hit(x) if cal.get("segment") == "first" else x)


def listening_trial(binary: Path, project_id: str, doc: dict, cal: dict) -> dict:
    """Conditions of one MUSHRA / 2AFC trial, all loudness normalised to
    -23 LUFS (BS.1770) and sharing one peak guard, so level never decides."""
    try:
        import numpy as np  # noqa: PLC0415
    except ImportError as exc:
        raise ApiError(500, "This needs numpy and scipy") from exc
    fr, ref = _reference_clip(cal)
    sys.path.insert(0, str(ROOT / "python" / "evaluation"))
    import realism  # noqa: PLC0415
    renderer = fr.Renderer(binary)

    def render(d):
        y = renderer.render(d, len(ref), stereo=True)
        return None if y is None or not np.any(y) else y[: len(ref)]

    # MUSHRA low anchor: the reference low-passed at 3.5 kHz (ITU-R BS.1534).
    spec = np.fft.rfft(ref, axis=0)
    spec[np.fft.rfftfreq(len(ref), 1 / 48000) > 3500] = 0
    conds = [("reference", "recording (hidden)", ref), ("anchor", "low-passed anchor", np.fft.irfft(spec, len(ref), axis=0))]
    cur = render(doc)
    if cur is None:
        raise ApiError(422, "The engine could not render it; see Diagnostics")
    conds.append(("current", "current preset", cur))
    base = load_json(BASELINE_DIR / Path(project_id).name)
    if base is not None and json.dumps(base, sort_keys=True) != json.dumps(doc, sort_keys=True):
        y = render(base)
        if y is not None:
            conds.append(("baseline_v0.7", "v0.7 baseline", y))
    if CANDIDATE_DIR.is_dir():
        for p in sorted(CANDIDATE_DIR.glob("*.sfgraph.json")):
            d = load_json(p) or {}
            c = calibration_of(d)
            if c is not None and c["stem"] == cal["stem"]:
                y = render(d)
                if y is not None:
                    conds.append((f"candidate:{p.name.removesuffix('.sfgraph.json')}", f"candidate {p.name}", y))
    clips = [(cid, label, realism.normalise_lufs(np.asarray(y, dtype=float))) for cid, label, y in conds]
    peak = max(float(np.abs(y).max()) for _, _, y in clips)
    guard = min(1.0, 0.89 / max(peak, 1e-9))
    return {"ok": True, "id": project_id, "reference": cal["stem"], "seconds": round(len(ref) / 48000, 3),
            "score": cal.get("score"),
            "conditions": [{"id": cid, "label": label, "wav": base64.b64encode(_wav16(y * guard)).decode("ascii")}
                           for cid, label, y in clips]}


def save_listening(data: dict) -> dict:
    mode = data.get("mode")
    listener = str(data.get("listener") or "").strip()[:40] or "anonymous"
    if mode == "mushra":
        ratings = data.get("ratings")
        if not isinstance(ratings, dict) or not ratings or not all(
                isinstance(v, (int, float)) and 0 <= v <= 100 for v in ratings.values()):
            raise ApiError(400, "ratings must map condition ids to 0..100")
        rec = {"mode": mode, "preset": str(data.get("preset", "")), "ratings": {str(k): float(v) for k, v in ratings.items()}}
    elif mode == "2afc":
        trials = data.get("trials")
        if not isinstance(trials, list) or not trials:
            raise ApiError(400, "trials must be a non-empty list")
        rec = {"mode": mode, "trials": [{"preset": str(t.get("preset", "")), "condition": str(t.get("condition", "")),
                                         "correct": bool(t.get("correct"))} for t in trials if isinstance(t, dict)]}
    else:
        raise ApiError(400, "mode must be mushra or 2afc")
    rec.update({"listener": listener, "time": time.strftime("%Y-%m-%dT%H:%M:%S")})
    LISTENING_FILE.parent.mkdir(parents=True, exist_ok=True)
    with LISTENING_FILE.open("a", encoding="utf-8") as f:
        f.write(json.dumps(rec, ensure_ascii=False) + "\n")
    return {"ok": True}


def listening_summary() -> dict:
    rows = []
    if LISTENING_FILE.is_file():
        for line in LISTENING_FILE.read_text(encoding="utf-8").splitlines():
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    per: dict = {}
    for r in rows:
        if r.get("mode") != "mushra":
            continue
        for cid, v in r.get("ratings", {}).items():
            per.setdefault(r["preset"], {}).setdefault(cid, []).append(v)
    overall: dict = {}
    for conds in per.values():
        for cid, vs in conds.items():
            overall.setdefault(cid, []).extend(vs)
    afc: dict = {}
    for r in rows:
        if r.get("mode") != "2afc":
            continue
        for t in r.get("trials", []):
            a = afc.setdefault(t["condition"], [0, 0])
            a[0] += int(t["correct"])
            a[1] += 1

    def p_binom(k, n):  # one-sided P(X >= k) at chance 0.5
        return sum(math.comb(n, i) for i in range(k, n + 1)) / 2 ** n if n else 1.0

    # Spearman correlation between the objective score and the mean rating of the current preset.
    scores = {e["id"]: e["score"] for e in compare_list() if e.get("score") is not None}
    pairs = [(scores[p], sum(c["current"]) / len(c["current"])) for p, c in per.items() if p in scores and c.get("current")]
    rho = None
    if len(pairs) >= 3:
        def ranks(v):
            order = sorted(range(len(v)), key=lambda i: v[i])
            rk = [0.0] * len(v)
            for r_, i in enumerate(order):
                rk[i] = float(r_)
            return rk
        a, b = ranks([p[0] for p in pairs]), ranks([p[1] for p in pairs])
        n = len(pairs)
        rho = 1 - 6 * sum((x - y) ** 2 for x, y in zip(a, b)) / (n * (n * n - 1))
    return {"ok": True, "sessions": len(rows),
            "mushra": {cid: {"mean": round(sum(v) / len(v), 1), "n": len(v)} for cid, v in overall.items()},
            "mushra_per_preset": {p: {cid: round(sum(v) / len(v), 1) for cid, v in c.items()} for p, c in per.items()},
            "afc": {cid: {"correct": k, "n": n, "rate": round(k / n, 3), "p_above_chance": round(p_binom(k, n), 4)}
                    for cid, (k, n) in afc.items()},
            "score_rating_spearman": None if rho is None else round(rho, 3), "score_rating_pairs": len(pairs)}


class Handler(BaseHTTPRequestHandler):
    server_version = "SonoForgeStudio/0.1"
    binary: Path
    engine_version: str
    registry: list

    # ---- helpers -------------------------------------------------------------
    def log_message(self, fmt: str, *args) -> None:  # quieter log
        sys.stderr.write("[studio] " + (fmt % args) + "\n")

    def send_json(self, payload: object, status: int = 200) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def check_origin(self, posting: bool) -> None:
        """Only our own pages may use the API: it runs programs, and any web page the
        user has open could otherwise send requests to 127.0.0.1."""
        host = self.headers.get("Host", "")
        origin = self.headers.get("Origin")
        if host.rsplit(":", 1)[0] not in ("127.0.0.1", "localhost") or (posting and origin and origin != f"http://{host}"):
            raise ApiError(403, "request from another site refused")

    def read_body(self) -> dict:
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > MAX_BODY:
            raise ApiError(400, "missing or oversized request body")
        try:
            data = json.loads(self.rfile.read(length).decode("utf-8"))
        except ValueError as exc:
            raise ApiError(400, f"invalid JSON: {exc}") from exc
        if not isinstance(data, dict):
            raise ApiError(400, "request body must be a JSON object")
        return data

    def project_or_virtual(self, data: dict) -> dict:
        """Known project, or (for unsaved generated documents) a virtual one."""
        if "document" in data and data.get("id") not in discover_projects():
            return {"id": None, "macros": []}
        return self.project_for(data)

    def project_for(self, data: dict) -> dict:
        projects = discover_projects()
        pid = data.get("id")
        if not isinstance(pid, str) or pid not in projects:
            raise ApiError(404, "unknown project id")
        return projects[pid]

    def build_document(self, project: dict, data: dict) -> dict:
        """Either the client's full `document`, or source project + macro
        values + seed + advanced-mode overrides."""
        if "document" in data:
            doc = data["document"]
            if not isinstance(doc, dict) or doc.get("format") != "sonoforge.soundgraph":
                raise ApiError(400, "document must be a sonoforge.soundgraph object")
            if len(json.dumps(doc)) > MAX_BODY:
                raise ApiError(400, "document too large")
            return json.loads(json.dumps(doc))  # private copy
        doc = load_json(ROOT / project["id"])
        if doc is None:
            raise ApiError(500, "cannot read source project")
        apply_macros(doc, project, data.get("macros"))
        check_seed(data.get("seed"))
        if data.get("seed") is not None:
            doc["seed"] = data["seed"]
        apply_overrides(doc, data.get("overrides"))
        return doc

    def project_detail(self, query: str) -> dict:
        pid = urllib.parse.parse_qs(query).get("id", [None])[0]
        project = self.project_for({"id": pid})
        doc = load_json(ROOT / project["id"]) or {}
        return {
            "id": project["id"],
            "nodes": [{"id": n.get("id"), "type": n.get("type"), "node_version": n.get("node_version", 1),
                       "enabled": n.get("enabled", True), "parameters": n.get("parameters", {})}
                      for n in doc.get("nodes", [])],
            "bindings": [{"macro": str(b.get("source", "")).removeprefix("macros."), **b.get("target", {})}
                         for b in doc.get("bindings", []) or []],
            "automation": [t.get("target", {}) for t in doc.get("automation", []) or []],
        }

    # ---- routing -------------------------------------------------------------
    def do_GET(self) -> None:  # noqa: N802
        path, _, query = self.path.partition("?")
        try:
            self.check_origin(posting=False)
            if path == "/api/info":
                available, detail = text_to_sound.claude_available()
                self.send_json({"engine_version": self.engine_version, "binary": str(self.binary),
                                "generator": {"claude": available, "detail": detail,
                                              "model": text_to_sound.CLAUDE_MODEL,
                                              "rules_version": text_to_sound.MAPPER_VERSION},
                                "describe": described.available(), "mcp": str(ROOT / "tools" / "mcp" / "server.py")})
            elif path == "/api/describe":
                self.send_json(self.jobs.status())
            elif path == "/api/live":
                seen = urllib.parse.parse_qs(query).get("seen", [""])[0]
                self.send_json(self.live.wait(int(seen)) if seen.isdecimal() else self.live.snapshot())
            elif path == "/api/live/look":
                self.send_json(self.live.look(urllib.parse.parse_qs(query).get("id", [None])[0]))
            elif path == "/api/live/sounds":
                self.send_json(self.live.sounds())
            elif path == "/api/live/guide":
                self.send_json(self.live.guide(urllib.parse.parse_qs(query).get("node", [])))
            elif path == "/api/described":
                self.send_json(described.sounds())
            elif path == "/api/described/document":
                q = urllib.parse.parse_qs(query)
                v = q.get("v", [""])[0]
                self.send_json(described.document(q.get("id", [None])[0], int(v) if v.isdecimal() else None))
            elif path == "/api/presets":
                self.send_json(list(discover_projects().values()))
            elif path == "/api/nodes":
                self.send_json(self.registry)
            elif path == "/api/project":
                self.send_json(self.project_detail(query))
            elif path == "/api/compare/list":
                self.send_json(compare_list())
            elif path == "/api/listening/summary":
                self.send_json(listening_summary())
            elif path == "/api/document":
                pid = urllib.parse.parse_qs(query).get("id", [None])[0]
                project = self.project_for({"id": pid})
                self.send_json(load_json(ROOT / project["id"]) or {})
            else:
                self.serve_static(path)
        except (ApiError, described.Refused) as exc:
            self.send_json({"ok": False, "error": str(exc)}, exc.status)

    def do_POST(self) -> None:  # noqa: N802
        path = self.path.split("?", 1)[0]
        try:
            self.check_origin(posting=True)
            data = self.read_body()
            if path == "/api/describe":
                self.send_json({"ok": True, **self.jobs.start(data)})
            elif path == "/api/describe/cancel":
                self.send_json({"ok": True, **self.jobs.cancel()})
            elif path == "/api/live":
                self.send_json(self.live.push(data))
            elif path == "/api/live/change":
                self.send_json(self.live.change(data))
            elif path == "/api/live/open":
                self.send_json(self.live.open(data))
            elif path == "/api/live/create":
                self.send_json(self.live.create(data))
            elif path == "/api/described/rate":
                self.send_json({"ok": True, "rating": described.rate(data)})
            elif path == "/api/render":
                self.send_json(self.render(data))
            elif path == "/api/save":
                self.send_json(self.save(data))
            elif path == "/api/generate":
                self.send_json(self.generate(data))
            elif path == "/api/compare":
                project = self.project_for(data)
                cal = calibration_of(load_json(ROOT / project["id"]) or {})
                if cal is None:
                    raise ApiError(400, "This project has no recording to compare with")
                self.send_json(compare(self.binary, self.build_document(project, data), cal))
            elif path == "/api/listening/trial":
                project = self.project_for(data)
                doc = load_json(ROOT / project["id"]) or {}
                cal = calibration_of(doc)
                if cal is None:
                    raise ApiError(400, "This project has no recording to compare with")
                self.send_json(listening_trial(self.binary, project["id"], doc, cal))
            elif path == "/api/listening/result":
                self.send_json(save_listening(data))
            else:
                raise ApiError(404, "not found")
        except (ApiError, described.Refused) as exc:
            self.send_json({"ok": False, "error": str(exc)}, exc.status)

    def serve_static(self, path: str) -> None:
        rel = "index.html" if path in ("", "/") else path.lstrip("/")
        target = (WEB_DIR / rel).resolve()
        if WEB_DIR.resolve() not in target.parents or not target.is_file():
            self.send_error(HTTPStatus.NOT_FOUND)
            return
        body = target.read_bytes()
        ctype = mimetypes.guess_type(target.name)[0] or "application/octet-stream"
        if ctype.startswith("text/") or ctype in ("application/javascript",):
            ctype += "; charset=utf-8"
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    # ---- API -----------------------------------------------------------------
    def generate(self, data: dict) -> dict:
        prompt = data.get("prompt")
        mode = data.get("mode", "auto")
        if not isinstance(prompt, str) or not prompt.strip() or len(prompt) > 500:
            raise ApiError(400, "prompt must be a non-empty string (max 500 characters)")
        if mode not in ("auto", "rules", "claude"):
            raise ApiError(400, "mode must be auto, rules or claude")
        try:
            result = text_to_sound.generate(prompt, mode=mode, binary=self.binary)
        except Exception as exc:  # surfaced to the UI; the rule mapper remains available
            return {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
        return {"ok": True, **result}

    def render(self, data: dict) -> dict:
        project = self.project_or_virtual(data)
        bit_depth = str(data.get("bit_depth", "16"))
        if bit_depth not in BIT_DEPTHS:
            raise ApiError(400, "bit_depth must be 16, 24 or 32f")
        doc = self.build_document(project, data)
        with tempfile.TemporaryDirectory(prefix="sonoforge-studio-") as tmp:
            out = Path(tmp) / "render.wav"
            src = Path(tmp) / "project.json"
            src.write_text(json.dumps(doc, ensure_ascii=False), encoding="utf-8")
            asset_root = (ROOT / project["id"]).parent if project["id"] else ROOT / "projects"
            cmd = [str(self.binary), "render", str(src), "-o", str(out), "--bit-depth", bit_depth, "--json",
                   "--asset-root", str(asset_root)]
            started = time.perf_counter()
            proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", timeout=60)
            elapsed_ms = (time.perf_counter() - started) * 1000.0
            try:
                report = json.loads(proc.stdout)
            except ValueError:
                report = {"ok": False, "diagnostics": [{"code": "E_STUDIO", "severity": "error",
                                                        "message": (proc.stderr or proc.stdout).strip()}]}
            report["render_ms"] = round(elapsed_ms, 1)
            report.pop("output", None)
            if report.get("ok") and out.is_file():
                report["wav_base64"] = base64.b64encode(out.read_bytes()).decode("ascii")
            return report

    def save(self, data: dict) -> dict:
        project = self.project_or_virtual(data)
        raw_name = str(data.get("name") or "").strip()
        name = re.sub(r"[^\w\-]+", "_", raw_name, flags=re.UNICODE).strip("_")[:64]
        if not name:
            raise ApiError(400, "name must contain letters or digits")
        doc = self.build_document(project, data)
        doc["name"] = name
        doc["project_id"] = f"user-{name}"
        meta = doc.setdefault("metadata", {})
        meta["derived_from"] = project["id"] or "text-to-sound"
        out_dir = ROOT / "projects"
        out_dir.mkdir(exist_ok=True)
        dest = out_dir / f"{name}.sfgraph.json"
        if dest.exists() and not data.get("overwrite"):
            raise ApiError(409, f"projects/{dest.name} already exists")
        dest.write_text(json.dumps(doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        check = subprocess.run([str(self.binary), "validate", str(dest), "--json"], capture_output=True,
                               text=True, encoding="utf-8", timeout=30)
        diagnostics = json.loads(check.stdout) if check.stdout.strip().startswith("[") else []
        return {"ok": check.returncode == 0, "id": dest.relative_to(ROOT).as_posix(), "diagnostics": diagnostics}


def main() -> int:
    ap = argparse.ArgumentParser(description="SonoForge Studio local web UI")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--sonoforge", help="path to the sonoforge binary")
    args = ap.parse_args()

    binary = find_binary(args.sonoforge)
    version = subprocess.run([str(binary), "version"], capture_output=True, text=True, encoding="utf-8").stdout.strip()
    Handler.binary = binary
    Handler.jobs = described.Jobs(binary)
    Handler.engine_version = version or "?"
    Handler.registry = json.loads(subprocess.run([str(binary), "nodes", "--json"], capture_output=True,
                                                 text=True, encoding="utf-8").stdout or "[]")
    Handler.live = live.Live(binary, Handler.registry, discover_projects, load_json)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print(f"SonoForge Studio {version} — http://127.0.0.1:{args.port}  (engine: {binary})", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
