"""The MCP server against a running Studio: look, change, open, create, and the page's side.

Usage: test_mcp.py <sonoforge-binary> <repo_root>
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_studio_describe import call  # noqa: E402
from test_studio_server import free_port  # noqa: E402


class Client:
    def __init__(self, root, base):
        self.p = subprocess.Popen([sys.executable, str(root / "tools/mcp/server.py")], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, encoding="utf-8", env=dict(os.environ, SONOFORGE_STUDIO=base))
        self.n = 0

    def ask(self, method, **params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        m = json.loads(self.p.stdout.readline())
        assert m["id"] == self.n, m
        return m.get("result") or m["error"]

    def tool(self, name, **a):
        r = self.ask("tools/call", name=name, arguments=a)
        text = r["content"][0]["text"]
        if r.get("isError"):
            return "ERROR " + text
        return text if name == "guide" else {**json.loads(text), "_pictures": len(r["content"]) - 1}


SHEET = {"name": "knock", "description": "敲一下木板", "duration_s": 0.8, "space": {}, "sources": [
    {"id": "hit", "node": "sf.physics.impact", "level_db": -6, "at": [0], "params": {"source": "bar", "fundamental_hz": 400, "base_t60": 0.1, "contact_ms": 1.0}}]}


def check(c, base):
    hello = c.ask("initialize", protocolVersion="2025-06-18", capabilities={}, clientInfo={"name": "t", "version": "0"})
    assert hello["protocolVersion"] == "2025-06-18" and "listener" in hello["instructions"]
    c.p.stdin.write('{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
    assert {t["name"] for t in c.ask("tools/list")["tools"]} == {"look", "change", "sounds", "open", "guide", "create"}
    assert c.ask("nope")["code"] == -32601
    assert "open one first" in c.tool("look")

    pan = "presets/frying_pan_set_down.sfgraph.json"
    assert pan in [p["id"] for p in c.tool("sounds")["projects"]]
    seen = c.tool("open", id=pan)
    assert seen["_pictures"] == 1 and seen["nodes"]["impact"]["type"] == "sf.excitation.impact" and seen["measured"], seen
    assert "macro.impact_energy" in c.tool("change", changes={"impact.energy": 0.5}, why="x")       # driven by a macro
    assert c.tool("change", changes={"macro.impact_energy": 0.4}, why="轻一点")["changed"] == ["macro.impact_energy 1.0 → 0.4"]
    for bad in ({"ghost.x": 1}, {"impact.x": 1}, {"impact.contact_ms": 1e9}, {"impact.contact_ms": None}, {}, {"seed": -1}):
        assert str(c.tool("change", changes=bad, why="x")).startswith("ERROR"), bad
    assert "no such sound" in c.tool("open", id="../../etc/passwd")

    # a new sound, rated, then improved: the listener's words arrive, nothing is overwritten
    assert "level_db" in c.tool("guide") and "contact_ms" in c.tool("guide", nodes=["sf.physics.impact"])
    assert "no parameter 'wobble'" in c.tool("create", sheet={**SHEET, "sources": [{**SHEET["sources"][0], "params": {"wobble": 1}}]}, why="x")
    made = c.tool("create", sheet=SHEET, why="敲一下")
    _, folder, v = made["id"].split(":")
    call(base, "/api/described/rate", {"id": folder, "version": int(v), "verdict": "near", "tags": ["太闷"], "note": ""})
    assert c.tool("look")["listener"] == {"verdict": "near", "said": "太闷"}
    again = c.tool("create", sheet=SHEET, why="换硬一点的接触", revises=made["id"])
    assert again["id"] == f"described:{folder}:2"
    [s] = call(base, "/api/described")[1]
    assert s["versions"][1]["feedback"] == "太闷" and s["versions"][1]["based_on"] == 1, s

    # the page: waits for the AI, is not overtaken by it, and does not overwrite it unseen
    snap = call(base, "/api/live")[1]
    got = []
    t = threading.Thread(target=lambda: got.append(call(base, f"/api/live?seen={snap['ai']['rev']}")[1]))
    t.start()
    time.sleep(0.2)
    out = c.tool("change", changes={"hit.at_s": [0, 0.3], "hit.contact_ms": 0.2}, why="加一下")
    t.join(10)
    assert got and got[0]["ai"]["why"] == "加一下" and len(got[0]["doc"]["events"]) == 2, got
    assert out["changed"][0] == "hit.at_s [0.0] → [0, 0.3]" and "onsets: 2" in "".join(out["after"]), out
    stale = {"id": snap["id"], "doc": snap["doc"]}
    assert call(base, "/api/live", {**stale, "seen": snap["ai"]["rev"]})[1].get("stale")
    assert call(base, "/api/live", {**stale, "seen": got[0]["ai"]["rev"]})[1]["ok"]                 # e.g. the user's undo
    assert "at_s" in c.tool("look")["nodes"]["hit"] and c.tool("look")["nodes"]["hit"]["at_s"] == [0]
    assert call(base, "/api/live/change", {"changes": {"seed": 1}}, Origin="https://example.com")[0] == 403


def main() -> int:
    exe, root = sys.argv[1], pathlib.Path(sys.argv[2])
    try:
        import matplotlib, numpy, scipy  # noqa: E401, F401, PLC0415
    except ImportError as e:
        print(f"SKIP: {e.name} not installed")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        port = free_port()
        base = f"http://127.0.0.1:{port}"
        c = Client(root, base)
        assert "not running" in c.tool("look")
        studio = subprocess.Popen([sys.executable, str(root / "tools/studio/server.py"), "--port", str(port), "--sonoforge", exe],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=dict(os.environ, SONOFORGE_DESCRIBED_DIR=tmp))
        try:
            for _ in range(200):
                try:
                    call(base, "/api/info")
                    break
                except OSError:
                    time.sleep(0.05)
            check(c, base)
        finally:
            c.p.stdin.close()
            c.p.wait(timeout=10)
            studio.terminate()
            studio.wait(timeout=10)
    print("OK: MCP test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
