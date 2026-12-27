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
    def __init__(self, root, base, env=None):
        self.p = subprocess.Popen([sys.executable, str(root / "tools/mcp/server.py")], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, encoding="utf-8", env=dict(os.environ, SONOFORGE_STUDIO=base, **(env or {"SONOFORGE_BRIDGE": str(free_port())})))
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
    # a parameter driven by a macro: shown as it is heard, with what the macro does to it
    energy = seen["macros"]["impact_energy"]
    assert seen["driven"]["impact.energy"] == "macro.impact_energy" and len(energy["at"]) == len(energy["sets"]["impact.energy"]) == 3, energy
    refused = c.tool("change", changes={"impact.energy": 0.5}, why="x")
    assert "macro.impact_energy" in refused and json.dumps(energy["sets"]["impact.energy"]) in refused, refused
    assert "must be a number from" in c.tool("change", changes={"macro.impact_energy": 1e6}, why="x")
    assert "did you mean impact_energy" in c.tool("change", changes={"macro.impact_enrgy": 0.4}, why="x")
    done = c.tool("change", changes={"macro.impact_energy": 0.4}, why="轻一点")
    assert done["changed"] == ["macro.impact_energy 1.0 → 0.4"] and done["macros_moved"]["impact.energy"][0] == seen["nodes"]["impact"]["parameters"]["energy"], done
    assert c.tool("look")["nodes"]["impact"]["parameters"]["energy"] == done["macros_moved"]["impact.energy"][1]
    for bad in ({"ghost.x": 1}, {"impact.x": 1}, {"impact.contact_ms": 1e9}, {"impact.contact_ms": None}, {}, {"seed": -1}):
        assert str(c.tool("change", changes=bad, why="x")).startswith("ERROR"), bad
    assert "no such sound" in c.tool("open", id="../../etc/passwd")
    # errors say what to write instead
    assert "did you mean contact_ms" in c.tool("change", changes={"impact.contct_ms": 1}, why="x")
    assert "impact.contact_ms" in c.tool("change", changes={"impact.contact_ms": 1e9}, why="x")
    assert "did you mean sf.physics.impact" in c.tool("guide", nodes=["physics.impact"])

    # looking at another sound leaves the open one; curves can be read and replaced; unsaved changes survive opening another
    well = "presets/stone_in_well.sfgraph.json"
    other = c.tool("look", id=well)
    assert other["id"] == well and not other["open"] and not other["unsaved_changes"] and c.tool("look")["id"] == pan
    assert other["curves"]["spray_env.gain_db"]["points"][0] == [0.0, -90.0], other["curves"]
    assert c.tool("look")["unsaved_changes"]
    c.tool("open", id=well)
    assert "whole curve" in c.tool("change", changes={"spray_env.gain_db": 3}, why="x")
    c.tool("change", changes={"spray_env.gain_db": [[0, -90], [0.8, 0], [1.2, -90]]}, why="shorter spray")
    assert c.tool("look")["curves"]["spray_env.gain_db"]["points"] == [[0.0, -90], [0.8, 0], [1.2, -90]]
    assert c.tool("open", id=pan)["macros"]["impact_energy"]["value"] == 0.4

    # a new sound, rated, then improved: the listener's words arrive, nothing is overwritten
    assert "level_db" in c.tool("guide") and "sf.physics.liquid" in c.tool("guide") and len(c.tool("guide")) < 8000 and "contact_ms" in c.tool("guide", nodes=["sf.physics.impact"])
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


def page_call(port, path, body=None, origin="https://dodio12138.github.io"):
    return call(f"http://127.0.0.1:{port}", path, body, **({"Origin": origin} if origin else {}))


def check_bridge(root):
    """The web page's side of the MCP server, played by this test."""
    port = free_port()
    env = {"SONOFORGE_BRIDGE": str(port)}
    first = Client(root, "http://127.0.0.1:1", env)
    assert "Connect an AI" in first.tool("look")
    assert page_call(port, "/next?page=a&hello=1") == (200, {})
    for origin in ("https://example.com", "https://dodio12138.github.io.evil.test", None):
        assert page_call(port, "/next?page=a", origin=origin)[0] == 403, origin
    assert page_call(port, "/call", {"tool": "look", "args": {}})[0] == 403          # only programs may ask, no page

    def serve(page, reply):
        job = page_call(port, f"/next?page={page}")[1]
        page_call(port, "/result", {"job": job["job"], **reply})
        done.append(job)
    done = []
    second = Client(root, "http://127.0.0.1:1", env)                                 # another conversation, through the first
    for client in (first, second):
        t = threading.Thread(target=serve, args=("a", {"ok": True, "out": {"id": "x", "picture_png": "AAAA"}}))
        t.start()
        assert client.tool("change", changes={"seed": 1}, why="w") == {"id": "x", "_pictures": 1}
        t.join(10)
        assert done.pop()["args"] == {"changes": {"seed": 1}, "why": "w"}
    t = threading.Thread(target=serve, args=("a", {"ok": False, "error": "no node 'ghost'"}))
    t.start()
    assert second.tool("look") == "ERROR no node 'ghost'"
    t.join(10)
    assert page_call(port, "/next?page=b&hello=1") == (200, {}) and page_call(port, "/next?page=a") == (200, {"replaced": True})
    for client in (first, second):
        client.p.stdin.close()
        client.p.wait(timeout=10)


def main() -> int:
    exe, root = sys.argv[1], pathlib.Path(sys.argv[2])
    check_bridge(root)
    try:
        import matplotlib, numpy, scipy  # noqa: E401, F401, PLC0415
    except ImportError as e:
        print(f"SKIP: {e.name} not installed")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        port = free_port()
        base = f"http://127.0.0.1:{port}"
        c = Client(root, base)
        assert "No SonoForge page is connected" in c.tool("look")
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
