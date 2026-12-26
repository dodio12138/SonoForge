#!/usr/bin/env python3
"""MCP server: lets an AI hear with numbers and turn the knobs of the sound that
is open in SonoForge Studio, while the user watches, listens and can undo.

    claude mcp add sonoforge -- python3 /path/to/SonoForge/tools/mcp/server.py

(.mcp.json in the repository root does this for Claude Code.) Speaks JSON-RPC
over stdio and passes everything on to the Studio (tools/studio/live.py), which
has to be running. Standard library only; starts no model, costs nothing.
SONOFORGE_STUDIO: address of the Studio, default http://127.0.0.1:8765
"""
from __future__ import annotations

import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request

STUDIO = os.environ.get("SONOFORGE_STUDIO", "http://127.0.0.1:8765").rstrip("/")
VERSIONS = ("2025-06-18", "2025-03-26", "2024-11-05")

HOW = """SonoForge computes sounds from physical quantities; there are no samples. You and the user share the sound that is open in the Studio web page.
You cannot hear it. `look` gives you measurements, a spectrogram and what the listener said; only the listener decides whether it sounds right, so never claim that it does.
Work from the event: what touches what, how hard, how often, where it is heard. Find the source that causes the complaint, change that, compare the measurements, then ask the user to listen.
Use `change` for a few values. Use `guide` and `create` for a new sound, or when sources have to be added, removed or timed differently."""

WHY = {"type": "string", "description": "One short sentence for the user, in their language: what was wrong and what this does about it"}
TOOLS = [
    {"name": "look", "description": "The sound open in the Studio: nodes, parameters, trigger times, measurements, spectrogram, the listener's verdict and words.",
     "inputSchema": {"type": "object", "properties": {}}, "annotations": {"readOnlyHint": True}},
    {"name": "change", "description": "Change values in the open sound. Checked by the engine first: if it refuses, nothing changes. The page plays the result and the user can undo it. "
     "Returns the measurements before and after.",
     "inputSchema": {"type": "object", "required": ["changes", "why"], "properties": {"why": WHY, "changes": {
         "type": "object", "description": 'Keys: "node.parameter", "node.at_s" (list of trigger times in seconds), "node.enabled", "macro.name", "seed". '
                                          'Example: {"hit.contact_ms": 0.2, "hit.at_s": [0, 0.35]}'}}}},
    {"name": "sounds", "description": "Every sound that can be opened: the described ones with the listener's verdicts, and the presets.",
     "inputSchema": {"type": "object", "properties": {}}, "annotations": {"readOnlyHint": True}},
    {"name": "open", "description": "Open a sound in the Studio, also in the user's page. Values changed by hand and not saved are left behind, so say so first.",
     "inputSchema": {"type": "object", "required": ["id"], "properties": {"id": {"type": "string", "description": "An id from `sounds`"}}}},
    {"name": "guide", "description": "The design sheet format and the nodes with their parameters, units and ranges. Read it before `create`.",
     "inputSchema": {"type": "object", "properties": {"nodes": {"type": "array", "items": {"type": "string"}, "description": "Only these node types, in full"}}},
     "annotations": {"readOnlyHint": True}},
    {"name": "create", "description": "Make a sound from a design sheet: sources are rendered alone, balanced to their level_db and mixed. It becomes a new version in the Studio and opens in the user's page; nothing is overwritten.",
     "inputSchema": {"type": "object", "required": ["sheet", "why"], "properties": {"why": WHY, "sheet": {"type": "object"}, "revises": {
         "type": "string", "description": "Id of the described version this improves on, e.g. described:20261226-110002:2. Leave out for a new sound"}}}},
]


def studio(path: str, body: dict | None = None) -> dict:
    req = urllib.request.Request(STUDIO + path, data=None if body is None else json.dumps(body).encode(), headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=180) as r:
            return json.loads(r.read())
    except urllib.error.HTTPError as e:
        try:
            message = json.loads(e.read())["error"]
        except (ValueError, KeyError):
            message = f"HTTP {e.code}; the Studio may be an older version, restart it"
        raise RuntimeError(message) from None
    except OSError:
        raise RuntimeError(f"The Studio is not running at {STUDIO}. Start it with: python3 tools/studio/server.py  and open the page") from None


def call(name: str, a: dict) -> dict:
    if name == "guide":
        return studio("/api/live/guide?" + urllib.parse.urlencode([("node", n) for n in a.get("nodes") or []]))
    if name in ("look", "sounds"):
        return studio(f"/api/live/{name}")
    if name in ("change", "open", "create"):
        return studio(f"/api/live/{name}", a)
    raise RuntimeError(f"no tool '{name}'")


def result(name: str, a: dict) -> dict:
    try:
        out = call(name, a)
    except RuntimeError as e:
        return {"content": [{"type": "text", "text": str(e)}], "isError": True}
    picture = out.pop("picture_png", None)
    content = [{"type": "text", "text": out["text"] if name == "guide" else json.dumps(out, ensure_ascii=False, indent=1)}]
    if picture:
        content.append({"type": "image", "data": picture, "mimeType": "image/png"})
    return {"content": content}


def answer(m: dict) -> dict | None:
    if not isinstance(m, dict) or "method" not in m:
        return {"error": {"code": -32600, "message": "invalid request"}}
    method, p = m["method"], m.get("params") or {}
    if "id" not in m:
        return None        # a notification
    if method == "initialize":
        asked = p.get("protocolVersion")
        return {"result": {"protocolVersion": asked if asked in VERSIONS else VERSIONS[0], "capabilities": {"tools": {}},
                           "serverInfo": {"name": "sonoforge", "version": "0.1.0"}, "instructions": HOW}}
    if method == "ping":
        return {"result": {}}
    if method == "tools/list":
        return {"result": {"tools": TOOLS}}
    if method == "tools/call":
        return {"result": result(p.get("name", ""), p.get("arguments") or {})}
    return {"error": {"code": -32601, "message": f"no method {method}"}}


def main() -> int:
    for stream in (sys.stdin, sys.stdout):
        stream.reconfigure(encoding="utf-8")
    for line in sys.stdin:
        if not line.strip():
            continue
        try:
            m = json.loads(line)
        except ValueError:
            out, m = {"error": {"code": -32700, "message": "not JSON"}}, {}
        else:
            out = answer(m)
        if out is not None:
            print(json.dumps({"jsonrpc": "2.0", "id": m.get("id") if isinstance(m, dict) else None, **out}, ensure_ascii=False), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
