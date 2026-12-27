"""The sound open in the Studio, shared by the page and an AI (tools/mcp/server.py).

One document, two editors. The page sends its document whenever it renders;
the AI's changes are checked and measured here first, then the page picks them
up, plays them and keeps them undoable. Nothing here starts a model.
"""
from __future__ import annotations

import base64
import difflib
import json
import math
import re
import tempfile
import threading
import time
from decimal import ROUND_HALF_UP, Context
from pathlib import Path
from types import SimpleNamespace

import described
from described import Refused, read
from text_to_sound import validate

ROOT = Path(__file__).resolve().parents[2]


def _tools():
    missing = described.libraries()
    if missing:
        raise Refused(503, missing)
    import describe  # noqa: PLC0415
    import design  # noqa: PLC0415
    return describe, design


def suggest(wrong: str, known, what: str) -> str:
    """An error that says what to write instead."""
    near = difflib.get_close_matches(wrong, known, 4, 0.5) or [k for k in known if len(wrong) > 2 and wrong in k][:4]
    return f"{what}; did you mean {', '.join(near)}" if near else what


def name_nodes(message: str, doc: dict) -> str:
    """The engine counts nodes; people know them by id."""
    ids = [n["id"] for n in doc["nodes"]]
    return re.sub(r"nodes\[(\d+)\]\.parameters\.", lambda m: ids[int(m[1])] + "." if int(m[1]) < len(ids) else m[0], message)


def _is_number(v: object) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


FOUR = Context(prec=4, rounding=ROUND_HALF_UP)      # as toPrecision(4) in the page


def _short(v: object) -> object:
    """Four digits are enough to read."""
    if not _is_number(v):
        return v
    r = float(FOUR.create_decimal(v))
    return int(r) if r.is_integer() else r


def _bound(transform: dict | None, v: object) -> object:
    """What a binding sets when its macro is at v: the same sums as the engine's validator.cpp."""
    t = transform or {}
    kind, x = t.get("kind", "linear"), float(v) if isinstance(v, (bool, int, float)) else 0.0
    low, high = t.get("minimum"), t.get("maximum")
    if kind == "lookup":
        table = t.get("table")
        if isinstance(table, list):
            return table[v] if type(v) is int and 0 <= v < len(table) else None
        return (table or {}).get(str(v).lower() if isinstance(v, bool) else str(v))
    if kind == "exponential":
        return low * (high / low) ** min(1.0, max(0.0, x)) if low and high and low > 0 and high > 0 else None
    if kind == "piecewise":
        points = t.get("points") or []
        if not points or x <= points[0][0]:
            return points[0][1] if points else None
        for (ax, ay), (bx, by) in zip(points, points[1:]):
            if x < bx:
                u = (x - ax) / (bx - ax)
                return ay * (by / ay) ** u if t.get("interpolation") == "log" else ay + (by - ay) * u
        return points[-1][1]
    y = t.get("scale", 1.0) * x + t.get("offset", 0.0)
    if kind == "clamped_linear":
        y = y if low is None else max(low, y)
        y = y if high is None else min(high, y)
    return y


def _fit(spec: dict | None, v: object) -> object:
    """The engine rounds what a binding gives and keeps it inside the parameter's own range."""
    if not spec or not _is_number(v):
        return v
    kind, names = spec.get("type"), spec.get("enum_values") or []
    if kind == "bool":
        return v >= 0.5
    if kind in ("int", "enum", "seed"):
        v = math.copysign(math.floor(abs(v) + 0.5), v)
    if kind == "enum":
        return names[int(min(len(names) - 1, max(0, v)))]
    low, high = spec.get("minimum"), spec.get("maximum")
    v = v if low is None else max(low, v)
    return _short(v if high is None else min(high, v))


def _macro_places(macro: object) -> list:
    """Where to show what a macro does: its choices, or both ends and the middle."""
    if not isinstance(macro, dict):
        return []
    kind, low, high = macro.get("type", "float"), macro.get("minimum"), macro.get("maximum")
    if kind == "enum":
        return list(macro.get("options") or [])
    if kind == "bool":
        return [False, True]
    if macro.get("stops"):
        return [s["value"] for s in macro["stops"]]
    if low is None or high is None:
        return []
    return [low, int((low + high) // 2) if kind == "int" else _short((low + high) / 2), high]


def _split(sound: object) -> tuple[str, int]:
    """described:<folder>:<version>"""
    parts = sound.split(":") if isinstance(sound, str) else []
    if len(parts) != 3 or parts[0] != "described" or not parts[2].isdecimal():
        raise Refused(404, f"no such sound: {sound}")
    return parts[1], int(parts[2])


def _sound_of(doc: dict) -> dict:
    """The document without where its nodes are drawn."""
    return {**{k: v for k, v in doc.items() if k != "ui"}, "nodes": [{k: v for k, v in n.items() if k != "ui"} for n in doc.get("nodes", [])]}


class Live:
    def __init__(self, binary: Path, registry: list[dict], projects, load):
        self.binary, self.projects, self.load = binary, projects, load
        self.registry = {n["type"]: n for n in registry}
        self.cond = threading.Condition()
        self.work = threading.Lock()       # one AI request at a time; the page never waits for it
        self.now: dict | None = None       # {id, doc}
        self.drafts: dict[str, dict] = {}  # what the page last had of each sound, unsaved changes included
        self.rev = 0                       # counts every change
        self.ai: dict = {"rev": 0}         # the AI's last change
        self.measured: tuple[str, list[str], bytes] | None = None

    # ---- the page ------------------------------------------------------------
    def snapshot(self) -> dict:
        return {"rev": self.rev, **(self.now or {"id": None, "doc": None}), "ai": self.ai}

    def push(self, data: dict) -> dict:
        doc = data.get("doc")
        if not isinstance(data.get("id"), str) or not isinstance(doc, dict) or doc.get("format") != "sonoforge.soundgraph":
            raise Refused(400, "id and doc are required")
        with self.cond:
            if data.get("seen", 0) < self.ai["rev"]:
                return {"ok": False, "stale": True}       # the AI's change is on its way to this page
            self.rev += 1
            self.now = {"id": data["id"], "doc": doc}
            self.drafts[data["id"]] = doc
            return {"ok": True}

    def wait(self, seen: int, seconds: float = 20) -> dict:
        with self.cond:
            self.cond.wait_for(lambda: self.ai["rev"] > seen, seconds)
            return self.snapshot()

    def _publish(self, sound: str, doc: dict, why: str, changes: list[str], expected: int | None = None) -> None:
        with self.cond:
            if expected is not None and self.rev != expected:
                raise Refused(409, "the user changed the sound meanwhile; look again, then repeat the change")
            self.rev += 1
            self.now = {"id": sound, "doc": doc}
            self.drafts[sound] = doc
            self.ai = {"rev": self.rev, "why": why, "changes": changes}
            self.cond.notify_all()

    # ---- the AI --------------------------------------------------------------
    def _measure(self, doc: dict) -> tuple[list[str], bytes]:
        key = json.dumps({k: v for k, v in doc.items() if k not in ("ui", "metadata", "name")}, sort_keys=True)
        if self.measured and self.measured[0] == key:
            return self.measured[1:]
        _, design = _tools()
        bad = [d for d in validate(doc, self.binary) if d.get("severity") == "error"]
        if bad:
            raise Refused(422, name_nodes("the engine refuses this: " + "; ".join(f"{d.get('field_path') or d.get('node_id') or ''} {d['message']}" for d in bad[:6]), doc))
        try:
            y = design.render(doc, self.binary)
        except design.SheetError as e:
            raise Refused(422, str(e)) from None
        if design.peak_db(y) < -150:
            raise Refused(422, "the sound is silent like this")
        notes = [f"length {len(y) / design.SR:.2f} s, peak {design.peak_db(y):.1f} dBFS"] + design.report({}, y, {})
        with tempfile.TemporaryDirectory(prefix="sonoforge-live-") as tmp:
            path = Path(tmp) / "p.png"
            design.picture(y, str(path))
            self.measured = (key, notes, path.read_bytes())
        return self.measured[1:]

    def _current(self) -> tuple[int, str, dict]:
        with self.cond:
            if not self.now:
                raise Refused(409, "no sound is open; open one first")
            return self.rev, self.now["id"], json.loads(json.dumps(self.now["doc"]))

    def sounds(self) -> dict:
        return {"described": [{"id": f"described:{s['id']}:{v['v']}", "description": s["prompt"],
                               "verdict": (v["rating"] or {}).get("verdict"), "said": described.said(v["rating"])}
                              for s in described.sounds() for v in s["versions"]],
                "projects": [{"id": p["id"], "description": p["description"]} for p in self.projects().values()]}

    def _original(self, sound: object) -> dict:
        known = self.projects()
        if isinstance(sound, str) and sound in known:
            return self.load(ROOT / known[sound]["id"]) or {}
        try:
            return described.document(*_split(sound))
        except Refused as e:
            raise Refused(e.status, suggest(str(sound), known, f"no such sound: {sound}") + ". `sounds` lists them all") from None

    def look(self, other: str | None = None) -> dict:
        """The open sound, or another one without opening it."""
        with self.work:
            if other:
                sound, doc = other, json.loads(json.dumps(self.drafts.get(other) or self._original(other)))
            else:
                _, sound, doc = self._current()
            notes, png = self._measure(doc)
        try:
            unsaved = _sound_of(doc) != _sound_of(self._original(sound))
        except Refused:
            unsaved = True
        nodes = {}
        for n in doc["nodes"]:
            nodes[n["id"]] = {"type": n["type"], "parameters": dict(n.get("parameters", {}))}
            if not n.get("enabled", True):
                nodes[n["id"]]["enabled"] = False
            if at := self._times(doc, n["id"]):
                nodes[n["id"]]["at_s"] = at
        for key, value in self._set_by_macros(doc).items():      # what is heard, not the unused number in the file
            node, _, param = key.partition(".")
            nodes[node]["parameters"][param] = value
        out = {"id": sound, "open": not other, "unsaved_changes": unsaved, "name": doc.get("name"), "description": (doc.get("metadata") or {}).get("description", ""), "nodes": nodes,
               "connections": [f"{c['from']['node']}.{c['from']['port']} -> {c['to']['node']}.{c['to']['port']}" for c in doc.get("connections", [])],
               "macros": self._macros(doc),
               "driven": self._driven(doc), "curves": self._curves(doc), "seed": doc.get("seed"), "measured": notes}
        if sound.startswith("described:"):
            base = described.version(*_split(sound))
            rating = read(Path(f"{base}.rating.json"))
            out["listener"] = {"verdict": rating["verdict"], "said": described.said(rating)} if rating else "not rated yet"
            out["design_sheet"] = read(Path(f"{base}.sheet.json"))
        return {**out, "picture_png": base64.b64encode(png).decode("ascii")}

    @staticmethod
    def _times(doc: dict, node: str) -> list[float]:
        sr = doc["audio"]["sample_rate"]
        return [round(e["frame"] / sr, 4) for e in doc.get("events") or [] if e["target"]["node"] == node]

    @staticmethod
    def _driven(doc: dict) -> dict[str, str]:
        """Parameters whose own value has no effect, and what sets them instead."""
        def name(t: dict) -> str:
            return f"{t['target']['node']}.{t['target']['parameter']}"
        out = {name(b): "macro." + str(b.get("source", "")).removeprefix("macros.") for b in doc.get("bindings") or []}
        return {**out, **{name(a): "a curve over time" for a in doc.get("automation") or []}}

    def _bindings(self, doc: dict) -> list:
        """(parameter, macro, what the parameter becomes for a macro value) wherever a macro has the last word."""
        driven, types, out = self._driven(doc), {n["id"]: n["type"] for n in doc["nodes"]}, []
        for b in doc.get("bindings") or []:
            key, macro = f"{b['target']['node']}.{b['target']['parameter']}", str(b.get("source", "")).removeprefix("macros.")
            if driven[key] == "macro." + macro and macro in (doc.get("macros") or {}):
                specs = self.registry.get(types.get(b["target"]["node"]), {}).get("parameters", [])
                spec = next((p for p in specs if p["id"] == b["target"]["parameter"]), None)
                out.append((key, macro, lambda v, t=b.get("transform"), spec=spec: _fit(spec, _bound(t, v))))
        return out

    def _set_by_macros(self, doc: dict) -> dict[str, object]:
        def now(m: object) -> object:
            return m.get("value") if isinstance(m, dict) else m
        return {key: gives(now(doc["macros"][macro])) for key, macro, gives in self._bindings(doc)}

    def _macros(self, doc: dict) -> dict[str, dict]:
        """Each macro's value, and what it sets its parameters to at a few places."""
        out = {}
        for name, m in (doc.get("macros") or {}).items():
            out[name] = {"value": m.get("value"), **{k: m[k] for k in ("label", "variation") if m.get(k)}} if isinstance(m, dict) else {"value": m}
            if places := _macro_places(m):
                out[name]["at"] = places
                if m.get("stops"):
                    out[name]["at_means"] = [s.get("label") for s in m["stops"]]
                out[name]["sets"] = {key: [gives(v) for v in places] for key, macro, gives in self._bindings(doc) if macro == name}
        return out

    def _set_macro(self, doc: dict, name: str, value: object) -> object:
        macros = doc.get("macros") or {}
        if name not in macros:
            raise Refused(400, suggest(name, macros, f"no macro '{name}'") + (f". There are: {', '.join(macros)}" if macros else ". This sound has none"))
        m = macros[name]
        if not isinstance(m, dict):
            if not _is_number(value):
                raise Refused(400, f"macro.{name} must be a number")
            macros[name] = value
            return m
        kind, low, high = m.get("type", "float"), m.get("minimum"), m.get("maximum")
        if kind == "enum":
            ok, want = value in (m.get("options") or []), "one of " + ", ".join(map(str, m.get("options") or []))
        elif kind == "bool":
            ok, want = isinstance(value, bool), "true or false"
        else:
            ok = _is_number(value) and (kind != "int" or type(value) is int) and (low is None or value >= low) and (high is None or value <= high)
            want = ("a whole number" if kind == "int" else "a number") + (f" from {_short(low)} to {_short(high)}" if low is not None and high is not None else "")
        if not ok:
            raise Refused(400, f"macro.{name} must be {want}")
        old, m["value"] = m.get("value"), value
        return old

    @staticmethod
    def _curves(doc: dict) -> dict[str, dict]:
        sr = doc["audio"]["sample_rate"]
        return {f"{a['target']['node']}.{a['target']['parameter']}": {"between_points": a.get("interpolation", "linear"),
                                                                     "points": [[round(p["frame"] / sr, 4), p["value"]] for p in a["points"]]}
                for a in doc.get("automation") or []}

    def _apply(self, doc: dict, changes: dict) -> list[str]:
        nodes, driven, lines = {n["id"]: n for n in doc["nodes"]}, self._driven(doc), []
        for key, value in changes.items():
            owner, _, param = key.partition(".")
            if key == "seed":
                if type(value) is not int or value < 0:
                    raise Refused(400, "seed must be a whole number, 0 or more")
                old, doc["seed"] = doc.get("seed"), value
            elif owner == "macro":
                old = self._set_macro(doc, param, value)
            elif owner not in nodes:
                raise Refused(400, f"no node '{owner}'; there are: {', '.join(nodes)}, and macro.<name>, seed")
            elif param == "enabled":
                if not isinstance(value, bool):
                    raise Refused(400, f"{key} must be true or false")
                old, nodes[owner]["enabled"] = nodes[owner].get("enabled", True), value
            elif param == "at_s":
                old = self._times(doc, owner)
                if not old or not isinstance(value, list) or not value or not all(_is_number(t) and 0 <= t < 600 for t in value):
                    raise Refused(400, f"{key} must be a list of times in seconds, for a node that is triggered")
                first = next(e for e in doc["events"] if e["target"]["node"] == owner)
                rest = [e for e in doc["events"] if e["target"]["node"] != owner]
                new = [{**first, "frame": round(t * doc["audio"]["sample_rate"])} for t in value]
                doc["events"] = [{**e, "event_id": k + 1} for k, e in enumerate(sorted(rest + new, key=lambda e: e["frame"]))]
            else:
                known = {p["id"]: p for p in self.registry.get(nodes[owner]["type"], {}).get("parameters", [])}
                if param not in known:
                    raise Refused(400, suggest(param, known, f"{owner} ({nodes[owner]['type']}) has no parameter '{param}'") + ". `guide` with this node type lists them all")
                if key in driven and driven[key].startswith("macro."):
                    m = self._macros(doc).get(driven[key].removeprefix("macro."), {})
                    does = f": at {json.dumps(m['at'])} it makes this {json.dumps(m['sets'][key])}" if key in m.get("sets", {}) else ""
                    raise Refused(400, f"{key} is set by {driven[key]}, change that instead{does}")
                if key in driven:
                    if not isinstance(value, list) or not value or not all(isinstance(p, list) and len(p) == 2 and all(map(_is_number, p)) and p[0] >= 0 for p in value):
                        raise Refused(400, f"{key} follows a curve (a trigger time with a velocity makes one too). Give the whole curve: [[seconds, value], ...]; `look` shows it under curves")
                    track = next(a for a in doc["automation"] if f"{a['target']['node']}.{a['target']['parameter']}" == key)
                    old, frames = self._curves(doc)[key]["points"], []
                    for t, v in sorted(value):
                        frame = round(t * doc["audio"]["sample_rate"])
                        frames.append({"frame": max(frame, frames[-1]["frame"] + 1) if frames else frame, "value": v})
                    track["points"] = frames
                    if old != value:
                        lines.append(f"{key} {json.dumps(old)} → {json.dumps(value)}")
                    continue
                if not (_is_number(value) or isinstance(value, (str, bool))):
                    raise Refused(400, f"{key}: bad value")
                params = nodes[owner].setdefault("parameters", {})
                old, params[param] = params.get(param, known[param].get("default")), value
            if old != value:
                lines.append(f"{key} {json.dumps(old, ensure_ascii=False)} → {json.dumps(value, ensure_ascii=False)}")
        return lines

    def change(self, data: dict) -> dict:
        changes, why = data.get("changes"), described.text(data.get("why", ""), "why", False)
        if not isinstance(changes, dict) or not changes:
            raise Refused(400, 'changes must look like {"hit.contact_ms": 0.2}')
        with self.work:
            rev, sound, doc = self._current()
            before, _ = self._measure(doc)
            was = self._set_by_macros(doc)
            lines = self._apply(doc, changes)
            if not lines:
                raise Refused(400, "those are already the values")
            after, png = self._measure(doc)
            self._publish(sound, doc, why, lines, expected=rev)
        moved = {k: [was.get(k), v] for k, v in self._set_by_macros(doc).items() if was.get(k) != v}
        return {"changed": lines, **({"macros_moved": moved} if moved else {}), "before": before, "after": after, "picture_png": base64.b64encode(png).decode("ascii")}

    def open(self, data: dict) -> dict:
        sound = data.get("id")
        doc = self.drafts.get(sound) or self._original(sound)
        self._publish(sound, doc, "", [])
        return self.look()

    def create(self, data: dict) -> dict:
        describe, design = _tools()
        sheet, base, why = data.get("sheet"), data.get("revises"), described.text(data.get("why", ""), "why", False)
        if not isinstance(sheet, dict):
            raise Refused(400, "sheet must be a design sheet object; see the guide")
        with self.work:
            started, more = time.time(), {}
            if base:
                folder, v = _split(base)
                old = described.version(folder, v)
                prompt = read(Path(f"{old}.meta.json")).get("prompt", "")
                more = {"based_on": v, "feedback": described.said(read(Path(f"{old}.rating.json"))) or why}
            else:
                folder, prompt = described.new_folder(), str(sheet.get("description") or sheet.get("name") or "")
            try:
                doc, y, notes = design.build(sheet, self.binary)
            except design.SheetError as e:
                raise Refused(422, f"the sheet has a mistake, nothing was made: {e}") from None
            who = SimpleNamespace(session=None, model="mcp", cost=0.0, tokens={})
            path = describe.write({"sheet": sheet, "doc": doc, "y": y, "notes": notes, "words": why}, who,
                                  described.FOLDER / folder, prompt, time.time() - started, **more)
            sound = f"described:{folder}:{path.name[1:]}"
            self._publish(sound, doc, why, [])
        return {"id": sound, "measured": notes, "picture_png": base64.b64encode(Path(f"{path}.png").read_bytes()).decode("ascii")}

    def guide(self, names: list[str]) -> dict:
        _, design = _tools()
        unknown = [n for n in names if n not in self.registry]
        if unknown:
            raise Refused(400, "; ".join(suggest(n, self.registry, f"no such node: {n}") for n in unknown))
        nodes = list(self.registry.values())
        return {"text": design.node_guide(nodes, names) if names else design.guide(nodes)}
