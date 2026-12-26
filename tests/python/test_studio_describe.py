"""Studio: description -> versions -> verdicts, with a scripted `claude` (no network, no cost).

Usage: test_studio_describe.py <sonoforge-binary> <repo_root>
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_studio_server import free_port  # noqa: E402


def call(base, path, body=None, **headers):
    req = urllib.request.Request(base + path, data=None if body is None else json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json", **headers})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read())


def finish(base):
    for _ in range(600):
        job = call(base, "/api/describe")[1]
        if job["state"] != "running":
            return job
        time.sleep(0.05)
    raise AssertionError("run did not finish")


def check(base, folder, slow):
    status, job = call(base, "/api/describe", {"prompt": "敲两下木板"})
    assert status == 200 and job["state"] == "running" and job["stage"] in ("write", "build"), job
    assert call(base, "/api/describe", {"prompt": "再来一个"})[0] == 409      # one at a time
    job = finish(base)
    assert job["state"] == "done" and job["version"] == 1 and abs(job["cost"] - 0.2) < 1e-9, job
    sound = job["sound"]

    rating = {"id": sound, "version": 1, "verdict": "near", "tags": ["太闷"], "note": "像敲在枕头上"}
    assert call(base, "/api/described/rate", rating)[0] == 200
    assert call(base, "/api/described/rate", {**rating, "verdict": "great"})[0] == 400
    assert call(base, "/api/described/rate", {**rating, "id": "../x"})[0] == 400
    assert call(base, "/api/described/rate", {**rating, "version": 9})[0] == 404

    assert call(base, "/api/describe", {"id": sound, "version": 1, "feedback": " "})[0] == 400
    assert call(base, "/api/describe", {"id": sound, "version": 1, "feedback": "太闷；像敲在枕头上"})[0] == 200
    assert finish(base)["version"] == 2
    [s] = call(base, "/api/described")[1]
    assert [v["v"] for v in s["versions"]] == [1, 2] and s["prompt"] == "敲两下木板", s
    assert s["versions"][0]["rating"]["tags"] == ["太闷"] and s["versions"][1]["based_on"] == 1, s
    assert s["versions"][1]["changes"] == ["hit: contact_ms 1.0 → 0.2"], s["versions"][1]
    doc = call(base, f"/api/described/document?id={sound}&v=2")[1]
    assert call(base, "/api/render", {"id": "described:x", "document": doc})[1]["ok"]
    assert call(base, "/api/described/document?id=..&v=2")[0] == 400

    # failures are explained, cost nothing to the versions already there
    call(base, "/api/describe", {"prompt": "有人在唱歌"})
    assert "cannot make" in finish(base)["error"]
    call(base, "/api/describe", {"prompt": "没登录"})
    assert "not signed in" in finish(base)["error"]
    assert len(list(folder.iterdir())) == 1

    # another web page may not spend the user's money
    for headers in ({"Origin": "https://example.com"}, {"Host": "evil.test"}):
        assert call(base, "/api/describe", {"prompt": "x"}, **headers)[0] == 403, headers
    assert call(base, "/api/described", Host="evil.test")[0] == 403

    call(slow, "/api/describe", {"prompt": "敲一下"})
    time.sleep(0.3)
    call(slow, "/api/describe/cancel", {})
    started = time.time()
    assert finish(slow)["state"] == "cancelled" and time.time() - started < 5


def main() -> int:
    exe, root = sys.argv[1], pathlib.Path(sys.argv[2])
    if os.name == "nt":
        print("SKIP: the scripted claude is a POSIX executable")
        return 0
    try:
        import matplotlib, numpy, scipy  # noqa: E401, F401, PLC0415
    except ImportError as e:
        print(f"SKIP: {e.name} not installed")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        procs, bases = [], []
        for name, delay in (("fast", "0.2"), ("slow", "30")):
            port = free_port()
            env = dict(os.environ, SONOFORGE_DESCRIBED_DIR=str(pathlib.Path(tmp) / name), FAKE_CLAUDE_DELAY=delay,
                       PATH=str(root / "tests/python/fake_claude") + os.pathsep + os.environ["PATH"])
            procs.append(subprocess.Popen([sys.executable, str(root / "tools/studio/server.py"), "--port", str(port), "--sonoforge", exe],
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env))
            bases.append(f"http://127.0.0.1:{port}")
        try:
            for base in bases:
                for _ in range(200):
                    try:
                        call(base, "/api/info")
                        break
                    except OSError:
                        time.sleep(0.05)
            check(bases[0], pathlib.Path(tmp) / "fast", bases[1])
        finally:
            for p in procs:
                p.terminate()
                p.wait(timeout=10)
    print("OK: studio describe test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
