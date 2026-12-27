#!/usr/bin/env python3
"""Builds the public web site into build/site: the introduction page and a
Studio whose engine runs in the visitor's browser. Any static host can serve it.

    python3 tools/web/build.py              needs Emscripten and a native build
    python3 -m http.server -d build/site    to look at it

Emscripten is taken from $EMSDK, else from ~/.local/opt/emsdk.
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WEB = ROOT / "tools" / "studio" / "web"
HERE = Path(__file__).resolve().parent
SITE = ROOT / "build" / "site"
sys.path.insert(0, str(ROOT / "tools" / "studio"))
sys.path.insert(0, str(ROOT / "python" / "semantic"))
import design  # noqa: E402  (needs numpy)
import server  # noqa: E402


def compile_engine() -> Path:
    env = {"EMSDK": str(Path.home() / ".local/opt/emsdk"), **os.environ}
    if not Path(env["EMSDK"], "upstream/emscripten/emcc").exists():
        sys.exit(f"error: no Emscripten at {env['EMSDK']}; see docs/dependencies.md")
    for args in (["cmake", "--preset", "web"], ["cmake", "--build", "--preset", "web"]):
        subprocess.run(args, cwd=ROOT, env=env, check=True, stdout=subprocess.DEVNULL)
    return ROOT / "build" / "web"


def page(name: str, **swaps: str) -> str:
    html = (WEB / name).read_text(encoding="utf-8")
    html = html.replace('"/home.html"', '"index.html"') if name == "index.html" else html.replace('"index.html"', '"studio.html"')
    return re.sub(r'(href|src)="/', r'\1="', html)


def main() -> None:
    engine = compile_engine()
    native = server.find_binary(None)
    shutil.rmtree(SITE, ignore_errors=True)
    (SITE / "presets").mkdir(parents=True)

    studio = page("index.html").replace("<body>", '<body class="web">', 1)
    studio = studio.replace('<script src="describe.js">', '<script src="design.js"></script>\n  <script src="browser.js"></script>\n  <script src="ai.js"></script>\n  <script src="describe.js">', 1)
    assert "browser.js" in studio and 'class="web"' in studio
    (SITE / "studio.html").write_text(studio, encoding="utf-8")
    (SITE / "index.html").write_text(page("home.html"), encoding="utf-8")
    for name in ("style.css", "home.css", "home.js", "zh.js", "i18n.js", "app.js", "graphmenu.js", "describe.js", "live.js", "connect.js"):
        shutil.copy(WEB / name, SITE)
    shutil.copytree(WEB / "home", SITE / "home")
    shutil.copy(ROOT / "tools" / "mcp" / "server.py", SITE / "mcp.py")
    for f in (HERE / "design.js", HERE / "browser.js", HERE / "ai.js", HERE / "engine_worker.js", engine / "sonoforge.js", engine / "sonoforge.wasm"):
        shutil.copy(f, SITE)

    presets = [p for p in server.discover_projects().values() if p["id"].startswith("presets/")]
    for p in presets:
        shutil.copy(ROOT / p["id"], SITE / "presets")

    def write(name: str, data) -> None:
        (SITE / name).write_text(json.dumps(data, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    write("presets.json", presets)
    write("nodes.json", json.loads(subprocess.run([str(native), "nodes", "--json"], capture_output=True, text=True, encoding="utf-8", check=True).stdout))
    nodes = design.registry(native)
    write("guide.json", {"all": f"# Design sheet\n{design.FORMAT}\n\n# Nodes and parameters\n{design.node_guide(nodes, [])}",
                         "nodes": {n["type"]: design.node_guide([n], [n["type"]]) for n in nodes}})
    write("version.json", {"version": subprocess.run([str(native), "version"], capture_output=True, text=True, check=True).stdout.strip()})
    (SITE / ".nojekyll").touch()
    size = sum(f.stat().st_size for f in SITE.rglob("*") if f.is_file())
    print(f"{SITE.relative_to(ROOT)}: {len(presets)} presets, {size / 1e6:.1f} MB")


if __name__ == "__main__":
    main()
