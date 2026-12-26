"""tune.py without recordings: edits land where they are told and `hear` measures what was set."""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile


def main() -> int:
    root = pathlib.Path(sys.argv[2])
    try:
        import numpy  # noqa: F401, PLC0415
    except ImportError:
        print("SKIP: numpy not installed")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        out = pathlib.Path(tmp) / "o.json"

        def hear(*changes):
            return subprocess.run([sys.executable, str(root / "python/optimization/tune.py"), "hear", "spoon_drop_tile", *changes, "-o", str(out)],
                                  capture_output=True, text=True, encoding="utf-8", check=True,
                                  env={**os.environ, "SONOFORGE_BINARY": sys.argv[1]}).stdout
        base = hear()
        hz = float(re.search(r"tones\s+(\d+) Hz", base).group(1))
        assert abs(hz - 900) < 30, base
        times = [int(v) for v in re.findall(r"(\d+) ms", re.search(r"touches.*", base).group(0))]
        assert len(times) >= 3 and times[2] - times[1] < times[1] - times[0], times      # faster and faster
        colour = lambda s: float(re.search(r"centroid (\d+)", s).group(1))  # noqa: E731
        soft = hear("object.contact_ms=0.6")
        assert colour(soft) < 0.6 * colour(base), (base, soft)
        doc = json.loads(out.read_text(encoding="utf-8"))
        assert next(n for n in doc["nodes"] if n["id"] == "object")["parameters"]["contact_ms"] == 0.6
    print("OK: tune test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
