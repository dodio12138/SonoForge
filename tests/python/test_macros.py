"""What `look` says a macro sets must be what the engine uses: every preset, each macro at every place shown.

python3 test_macros.py <sonoforge> <repo>
"""
import json
import math
import subprocess
import sys
import tempfile
from pathlib import Path

binary, root = sys.argv[1], Path(sys.argv[2])
sys.path[:0] = [str(root / "tools/studio"), str(root / "python/semantic")]
from live import Live, Refused, _short  # noqa: E402

live = Live(Path(binary), json.loads(subprocess.check_output([binary, "nodes", "--json"], encoding="utf-8")), None, None)


def resolved(doc: dict, folder: str) -> dict:
    path = Path(folder) / "p.json"
    path.write_text(json.dumps(doc), encoding="utf-8")
    run = subprocess.run([binary, "render", str(path), "-o", str(Path(folder) / "o.wav"), "--duration-frames", "256", "--json", "--asset-root", str(root / "presets")],
                         capture_output=True, encoding="utf-8")
    assert run.returncode == 0, (doc["name"], run.stdout[-500:], run.stderr[-500:])
    return json.loads(run.stdout)["resolved_parameters"]


def same(ours: object, engine: object) -> bool:
    if isinstance(ours, (int, float)) and isinstance(engine, (int, float)) and not isinstance(engine, bool):
        return math.isclose(ours, _short(engine), rel_tol=2e-3, abs_tol=1e-6)
    return ours == engine


compared = 0
with tempfile.TemporaryDirectory() as folder:
    for path in sorted((root / "presets").glob("*.sfgraph.json")):
        doc = json.loads(path.read_text(encoding="utf-8"))
        for m in doc["macros"].values():
            if isinstance(m, dict):
                m.pop("variation", None)      # drawn anew for each render
        shown = live._macros(doc)
        for k in range(max((len(m.get("at", [])) for m in shown.values()), default=0)):
            for name, m in shown.items():
                if "at" in m:
                    live._set_macro(doc, name, m["at"][min(k, len(m["at"]) - 1)])
            now, engine = live._set_by_macros(doc), resolved(doc, folder)
            for name, m in shown.items():
                for key, values in m.get("sets", {}).items():
                    node, _, param = key.partition(".")
                    value = values[min(k, len(values) - 1)]
                    assert value == now[key] and same(value, engine[node][param]), (path.name, name, key, value, now[key], engine[node][param])
                    compared += 1

# the kinds no preset uses
T = {"kind": "lookup", "table": {"soft": 3, "hard": 0.1, "true": 5}}
from live import _bound  # noqa: E402
assert (_bound(T, "soft"), _bound(T, True), _bound(T, "none"), _bound({"kind": "lookup", "table": [7, 8]}, 1), _bound(None, 0.3)) == (3, 5, None, 8, 0.3)
doc = {"macros": {"mode": {"type": "enum", "value": "soft", "options": ["soft", "hard"]}, "on": {"type": "bool", "value": False},
                  "count": {"type": "int", "value": 3, "minimum": 0, "maximum": 12}, "force": {"value": 0.5, "minimum": 0, "maximum": 1}, "plain": 2}}
for name, good, bad, says in (("mode", "hard", "loud", "one of soft, hard"), ("on", True, 1, "true or false"), ("count", 5, 2.5, "a whole number from 0 to 12"),
                              ("force", 1, 1.5, "a number from 0 to 1"), ("plain", 9, "x", "a number"), ("forse", None, 1, "did you mean force")):
    if good is not None:
        live._set_macro(doc, name, good)
    try:
        live._set_macro(doc, name, bad)
        raise SystemExit(f"{name} accepted {bad}")
    except Refused as e:
        assert says in str(e), e
print(f"macros: {compared} values the same as in the engine")
