#!/usr/bin/env python3
"""V0.5 text -> sound: turn a description into an editable Sound Graph.

Two back-ends, both returning a validated `sonoforge.soundgraph` document:

* ``rules`` — a deterministic, versioned semantic mapper (Chinese / English
  keywords -> preset + macro values). Offline, instant, no credentials.
* ``claude`` — Claude (official ``anthropic`` SDK) designs a graph from the
  engine's node registry using structured JSON output; engine diagnostics are
  fed back for up to two repair rounds. Needs ``pip install anthropic`` and
  credentials (``ANTHROPIC_API_KEY`` or an ``ant auth login`` profile).

The LLM never executes code and never touches the audio thread: it only
proposes a document, which the engine validates like any other project.

CLI:  python3 python/semantic/text_to_sound.py "沉重的铁剑撞击盾牌" [--mode rules|claude|auto] [-o out.json]
"""
from __future__ import annotations

import argparse
import copy
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MAPPER_VERSION = "1.1"
CLAUDE_MODEL = "claude-opus-5-5"
SAMPLE_RATE = 48000


# ============================================================================ engine helpers

def find_binary(explicit: str | None = None) -> Path:
    for c in ([Path(explicit)] if explicit else []) + [ROOT / "build/release/sonoforge", ROOT / "build/sonoforge"]:
        if c.is_file():
            return c
    found = shutil.which("sonoforge")
    if found:
        return Path(found)
    raise FileNotFoundError("sonoforge binary not found (build it with: cmake --preset release && cmake --build --preset release)")


def validate(doc: dict, binary: Path) -> list[dict]:
    """Runs `sonoforge validate --json`; returns the diagnostics list."""
    with tempfile.TemporaryDirectory(prefix="sonoforge-gen-") as tmp:
        path = Path(tmp) / "generated.json"
        path.write_text(json.dumps(doc, ensure_ascii=False), encoding="utf-8")
        proc = subprocess.run([str(binary), "validate", str(path), "--json"], capture_output=True, text=True, encoding="utf-8", timeout=30)
    try:
        return json.loads(proc.stdout)
    except ValueError:
        return [{"code": "E_GENERATE", "severity": "error", "message": (proc.stderr or proc.stdout).strip()}]


def registry(binary: Path) -> list[dict]:
    return json.loads(subprocess.run([str(binary), "nodes", "--json"], capture_output=True, text=True, encoding="utf-8").stdout)


def load_preset(name: str) -> dict:
    return json.loads((ROOT / "presets" / f"{name}.sfgraph.json").read_text(encoding="utf-8"))


# ============================================================================ rule-based mapper

def _has(text: str, words) -> bool:
    return any(w in text for w in words)


# Calibrated presets (fitted to real recordings, docs/calibration.md): matched
# first because they sound closest to reality. (preset, all-of keyword groups)
CALIBRATED = [
    ("sewing_machine", [["缝纫机", "sewing"]]),
    ("wall_clock", [["挂钟", "时钟", "钟表", "闹钟", "clock", "滴答", "嘀嗒", "tick"]]),
    ("small_temple_bell", [["寺", "钟声", "铃", "bell", "chime"]]),
    ("chair_drag", [["椅", "chair"]]),
    ("wooden_wall_rub", [["摩擦", "擦", "rub"], ["木", "墙", "wood", "wall"]]),
    ("sword_clash", [["剑", "刀", "sword", "blade", "katana"]]),
    ("iron_door_knock", [["门", "door"], ["铁", "金属", "钢", "iron", "metal", "steel"]]),
    ("wooden_door_knock", [["门", "door"]]),
    ("frying_pan_set_down", [["锅", "pan", "pot"]]),
    ("metal_bottle_set_down", [["水壶", "保温", "kettle", "flask", "thermos"]]),
    ("glass_bottle_set_down", [["瓶", "bottle"]]),
    ("glass_set_down", [["玻璃杯", "玻璃", "glass", "tumbler"]]),
    ("ceramic_plate_set_down", [["盘", "碟", "plate", "dish"]]),
    ("ceramic_cup_set_down", [["杯", "碗", "陶", "瓷", "cup", "mug", "bowl", "ceramic"]]),
    ("go_stone", [["围棋", "棋子", "石子", "go stone", "pebble"]]),
]

ROOM_BIG = ["空旷", "回声", "走廊", "大厅", "楼道", "教堂", "hall", "echo", "corridor", "church", "reverb"]
ROOM_DRY = ["近距离", "干", "贴近", "close", "dry", "anechoic"]

# Each scene: (preset, keywords). First match wins; impact is the fallback.
SCENES = [
    ("knife_sharpen", ["磨刀", "磨剑", "磨石", "sharpen", "whetstone", "grind blade"]),
    ("wood_drag", ["拖", "刮", "摩擦", "drag", "scrape", "slide", "friction"]),
    ("campfire", ["火", "燃烧", "篝火", "噼啪", "fire", "campfire", "burn", "crackle", "ember"]),
    ("wind_gusts", ["风", "呼啸", "wind", "gust", "storm", "breeze", "howl"]),
    ("clock_tick", ["钟", "滴答", "嘀嗒", "表", "clock", "tick", "tock", "watch"]),
    ("gear_machine", ["齿轮", "机器", "机械", "引擎", "马达", "gear", "machine", "engine", "motor", "mechanism"]),
]

MATERIALS = [  # (material macro value, keywords)
    (1.0, ["玻璃", "水晶", "glass", "crystal", "bottle"]),
    (2.0, ["陶瓷", "瓷", "陶", "ceramic", "porcelain", "pottery", "tile"]),
    (3.0, ["木", "竹", "wood", "wooden", "bamboo", "plank"]),
    (4.0, ["石", "岩", "砖", "混凝土", "stone", "rock", "brick", "concrete", "boulder"]),
    (0.0, ["金属", "铁", "钢", "铜", "剑", "刀", "盾", "锅", "铃", "metal", "iron", "steel", "copper", "brass",
           "sword", "blade", "shield", "pan", "bell", "anvil"]),
]

BIG = ["巨大", "大型", "大", "沉重", "重", "厚", "huge", "large", "big", "heavy", "massive", "thick"]
SMALL = ["小", "细", "轻巧", "微型", "tiny", "small", "little", "thin", "light"]
HARD_HIT = ["猛", "用力", "重击", "砸", "狠", "强烈", "hard", "smash", "slam", "strong", "violent"]
SOFT_HIT = ["轻敲", "轻轻", "轻", "碰", "tap", "gentle", "soft", "touch", "light"]
BRIGHT = ["清脆", "明亮", "尖锐", "叮", "bright", "crisp", "sharp", "ring", "ping", "brittle"]
DULL = ["闷", "沉闷", "钝", "低沉", "dull", "muffled", "thud", "dead", "deep"]
COUNTS = [(3, ["三次", "三下", "three times", "triple", "thrice"]), (2, ["两次", "两下", "二次", "twice", "double", "two hits"])]


def _set_macro(doc: dict, macro: str, value, reasons: list[str], why: str) -> None:
    m = doc["macros"].get(macro)
    if m is None:
        return
    if isinstance(m, dict):
        m["value"] = value
    else:
        doc["macros"][macro] = value
    reasons.append(f"{why} → {macro} = {value}")


def rules_generate(prompt: str) -> dict:
    """Deterministic keyword mapper. Returns {document, explanation}."""
    text = prompt.lower().strip()
    reasons: list[str] = []
    big, small = _has(text, BIG), _has(text, SMALL)
    hard, soft = _has(text, HARD_HIT), _has(text, SOFT_HIT)
    bright, dull = _has(text, BRIGHT), _has(text, DULL)

    # Actions with their own mechanism (e.g. 磨刀 = friction) win over object nouns (刀).
    sharpening = _has(text, SCENES[0][1])
    calibrated = None if sharpening else next(
        (name for name, groups in CALIBRATED if all(_has(text, g) for g in groups)), None)
    if calibrated:
        doc = load_preset(calibrated)
        reasons.append(f"场景：{calibrated}（已对照真实录音校准）")
        if hard != soft and "impact_energy" in doc.get("macros", {}):
            _set_macro(doc, "impact_energy", 1.0 if hard else 0.45, reasons, "力度词")
        if _has(text, ROOM_BIG) and "room_amount" in doc.get("macros", {}):
            _set_macro(doc, "room_amount", 0.85, reasons, "空间词")
        elif _has(text, ROOM_DRY) and "room_amount" in doc.get("macros", {}):
            _set_macro(doc, "room_amount", 0.05, reasons, "近距离词")
        hits = next((n for n, words in COUNTS if _has(text, words)), 1)
        if hits > 1 and doc.get("events"):
            base_events = [e for e in doc["events"] if e["frame"] == 0]
            for k in range(1, hits):
                for e in base_events:
                    extra = copy.deepcopy(e)
                    extra["frame"] = int(SAMPLE_RATE * 0.45 * k)
                    extra.pop("event_id", None)
                    doc["events"].append(extra)
            reasons.append(f"次数词 → {hits} 次（间隔 450 ms）")
        return _finish(doc, prompt, calibrated, reasons)

    scene = next((name for name, words in SCENES if _has(text, words)), "material_impact")
    doc = load_preset(scene)
    reasons.append(f"场景：{scene}")

    if scene == "material_impact":
        material = next((v for v, words in MATERIALS if _has(text, words)), 0.0)
        _set_macro(doc, "material", material, reasons, "材质关键词")
        if big != small:
            _set_macro(doc, "object_size", 0.82 if big else 0.18, reasons, "尺寸词")
        if hard != soft:
            _set_macro(doc, "impact_energy", 0.95 if hard else 0.35, reasons, "力度词")
        if bright != dull:
            _set_macro(doc, "contact_hardness", 0.95 if bright else 0.2, reasons, "音色词")
        hits = next((n for n, words in COUNTS if _has(text, words)), 1)
        if hits > 1:
            base = [e for e in doc["events"] if e["frame"] == 0]
            for k in range(1, hits):
                for e in base:
                    extra = copy.deepcopy(e)
                    extra["frame"] = int(SAMPLE_RATE * 0.35 * k)
                    extra.pop("event_id", None)
                    doc["events"].append(extra)
            reasons.append(f"次数词 → {hits} 次敲击（间隔 350 ms）")
    elif scene == "wind_gusts":
        if _has(text, ["狂风", "风暴", "暴风", "大风", "storm", "gale", "strong"]):
            _set_macro(doc, "storm", 0.9, reasons, "强风词")
        elif _has(text, ["微风", "轻风", "breeze", "gentle", "soft"]):
            _set_macro(doc, "storm", 0.15, reasons, "微风词")
        if _has(text, ["呼啸", "尖啸", "whistle", "howl"]):
            _set_macro(doc, "whistle", 0.75, reasons, "呼啸词")
    elif scene == "campfire":
        if big != small or _has(text, ["熊熊", "大火", "blaze", "roaring"]):
            _set_macro(doc, "fire_size", 0.25 if (small and not big) else 0.85, reasons, "火势词")
        if _has(text, ["潮湿", "湿", "damp", "wet"]):
            _set_macro(doc, "dryness", 0.2, reasons, "潮湿词")
    elif scene == "clock_tick":
        if _has(text, ["快", "急促", "fast", "rapid"]):
            _set_macro(doc, "tempo", 5.0, reasons, "速度词")
        elif _has(text, ["慢", "缓慢", "slow"]):
            _set_macro(doc, "tempo", 1.0, reasons, "速度词")
        if big != small:
            _set_macro(doc, "clock_size", 0.85 if big else 0.1, reasons, "尺寸词")
    elif scene == "gear_machine":
        if big != small:
            _set_macro(doc, "machine_size", 0.85 if big else 0.15, reasons, "尺寸词")
        if _has(text, ["生锈", "旧", "破", "磨损", "rusty", "old", "worn", "broken"]):
            _set_macro(doc, "wear", 0.85, reasons, "磨损词")
    elif scene == "knife_sharpen":
        if hard != soft:
            _set_macro(doc, "pressure", 0.95 if hard else 0.35, reasons, "力度词")
        if big != small:
            _set_macro(doc, "blade_size", 0.85 if big else 0.1, reasons, "尺寸词")
    elif scene == "wood_drag":
        if big != small:
            _set_macro(doc, "weight", 0.95 if big else 0.4, reasons, "重量词")
        if _has(text, ["粗糙", "rough", "gravel", "沙"]):
            _set_macro(doc, "roughness", 0.95, reasons, "粗糙词")
        elif _has(text, ["光滑", "smooth"]):
            _set_macro(doc, "roughness", 0.3, reasons, "光滑词")

    return _finish(doc, prompt, scene, reasons)


def _finish(doc: dict, prompt: str, scene: str, reasons: list[str]) -> dict:
    calibration = doc.get("metadata", {}).get("calibration")
    doc["name"] = _slug(prompt) or scene
    doc["project_id"] = f"generated-{doc['name']}"
    doc["metadata"] = {"description": prompt, "tags": ["generated", "rules"],
                       "generator": {"mode": "rules", "mapper_version": MAPPER_VERSION, "base_preset": scene}}
    if calibration:
        doc["metadata"]["calibration"] = calibration
    return {"document": doc, "explanation": reasons}


def _slug(text: str) -> str:
    s = re.sub(r"[^\w]+", "_", text.strip(), flags=re.UNICODE).strip("_")
    return s[:40]


# ============================================================================ Claude designer

PLAN_SCHEMA = {
    "type": "object",
    "properties": {
        "name": {"type": "string"},
        "explanation": {"type": "string"},
        "duration_s": {"type": "number"},
        "channels": {"type": "integer", "enum": [1, 2]},
        "nodes": {"type": "array", "items": {
            "type": "object",
            "properties": {
                "id": {"type": "string"},
                "type": {"type": "string"},
                "parameters": {"type": "array", "items": {
                    "type": "object",
                    "properties": {"name": {"type": "string"},
                                   "value": {"anyOf": [{"type": "number"}, {"type": "string"}, {"type": "boolean"}]}},
                    "required": ["name", "value"], "additionalProperties": False}},
            },
            "required": ["id", "type", "parameters"], "additionalProperties": False}},
        "connections": {"type": "array", "items": {
            "type": "object",
            "properties": {"from_node": {"type": "string"}, "from_port": {"type": "string"},
                           "to_node": {"type": "string"}, "to_port": {"type": "string"}},
            "required": ["from_node", "from_port", "to_node", "to_port"], "additionalProperties": False}},
        "triggers": {"type": "array", "items": {
            "type": "object",
            "properties": {"node": {"type": "string"}, "port": {"type": "string"}, "time_ms": {"type": "number"}},
            "required": ["node", "port", "time_ms"], "additionalProperties": False}},
        "automation": {"type": "array", "items": {
            "type": "object",
            "properties": {"node": {"type": "string"}, "parameter": {"type": "string"},
                           "points": {"type": "array", "items": {
                               "type": "object",
                               "properties": {"time_s": {"type": "number"}, "value": {"type": "number"}},
                               "required": ["time_s", "value"], "additionalProperties": False}}},
            "required": ["node", "parameter", "points"], "additionalProperties": False}},
        "macros": {"type": "array", "items": {
            "type": "object",
            "properties": {
                "id": {"type": "string"}, "label": {"type": "string"}, "value": {"type": "number"},
                "targets": {"type": "array", "items": {
                    "type": "object",
                    "properties": {"node": {"type": "string"}, "parameter": {"type": "string"},
                                   "at_0": {"type": "number"}, "at_1": {"type": "number"},
                                   "curve": {"type": "string", "enum": ["linear", "exponential"]}},
                    "required": ["node", "parameter", "at_0", "at_1", "curve"], "additionalProperties": False}}},
            "required": ["id", "label", "value", "targets"], "additionalProperties": False}},
    },
    "required": ["name", "explanation", "duration_s", "channels", "nodes", "connections", "triggers", "automation", "macros"],
    "additionalProperties": False,
}


def plan_to_document(plan: dict, prompt: str) -> dict:
    """Converts the model's compact plan into a sonoforge.soundgraph document."""
    nodes = []
    for n in plan["nodes"]:
        params = {p["name"]: p["value"] for p in n["parameters"]}
        nodes.append({"id": n["id"], "type": n["type"], "node_version": 1, "enabled": True, "parameters": params})
    connections = [{"from": {"node": c["from_node"], "port": c["from_port"]},
                    "to": {"node": c["to_node"], "port": c["to_port"]}} for c in plan["connections"]]
    events = [{"frame": int(round(max(0.0, t["time_ms"]) / 1000.0 * SAMPLE_RATE)),
               "target": {"node": t["node"], "port": t["port"]}, "type": "trigger"} for t in plan["triggers"]]
    automation = []
    for a in plan["automation"]:
        pts, last = [], -1
        for p in sorted(a["points"], key=lambda p: p["time_s"]):
            frame = int(round(max(0.0, p["time_s"]) * SAMPLE_RATE))
            if frame > last:
                pts.append({"frame": frame, "value": p["value"]})
                last = frame
        if pts:
            automation.append({"target": {"node": a["node"], "parameter": a["parameter"]},
                               "interpolation": "linear", "points": pts})
    macros, bindings = {}, []
    for m in plan["macros"]:
        macros[m["id"]] = {"value": min(1.0, max(0.0, float(m["value"]))), "label": m["label"], "type": "float",
                           "minimum": 0.0, "maximum": 1.0}
        for t in m["targets"]:
            a0, a1 = float(t["at_0"]), float(t["at_1"])
            if t["curve"] == "exponential" and a0 > 0 and a1 > 0:
                transform = {"kind": "exponential", "minimum": a0, "maximum": a1}
            else:
                transform = {"kind": "clamped_linear", "scale": a1 - a0, "offset": a0,
                             "minimum": min(a0, a1), "maximum": max(a0, a1)}
            bindings.append({"source": f"macros.{m['id']}", "target": {"node": t["node"], "parameter": t["parameter"]},
                             "transform": transform})
    name = _slug(plan.get("name") or prompt) or "generated"
    return {
        "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
        "project_id": f"generated-{name}", "name": name,
        "audio": {"sample_rate": SAMPLE_RATE, "output_channels": int(plan["channels"]), "max_block_frames": 256},
        "seed": 1, "nodes": nodes, "connections": connections, "macros": macros, "bindings": bindings,
        "automation": automation, "events": events, "assets": [],
        "render": {"mode": "fixed", "duration_frames": int(min(30.0, max(0.1, plan["duration_s"])) * SAMPLE_RATE)},
        "metadata": {"description": prompt, "tags": ["generated", "claude"],
                     "generator": {"mode": "claude", "model": CLAUDE_MODEL, "explanation": plan.get("explanation", "")}},
        "ui": {},
    }


def document_to_plan(doc: dict) -> dict:
    """Inverse of plan_to_document for few-shot examples (macro bindings are summarised)."""
    sr = doc["audio"]["sample_rate"]
    plan = {
        "name": doc["name"], "explanation": doc.get("metadata", {}).get("description", ""),
        "duration_s": round(doc.get("render", {}).get("duration_frames", 2 * sr) / sr, 2),
        "channels": doc["audio"]["output_channels"],
        "nodes": [{"id": n["id"], "type": n["type"],
                   "parameters": [{"name": k, "value": v} for k, v in n.get("parameters", {}).items()]}
                  for n in doc["nodes"]],
        "connections": [{"from_node": c["from"]["node"], "from_port": c["from"]["port"],
                         "to_node": c["to"]["node"], "to_port": c["to"]["port"]} for c in doc["connections"]],
        "triggers": [{"node": e["target"]["node"], "port": e["target"]["port"], "time_ms": round(e["frame"] / sr * 1000)}
                     for e in doc.get("events", [])],
        "automation": [{"node": a["target"]["node"], "parameter": a["target"]["parameter"],
                        "points": [{"time_s": round(p["frame"] / sr, 3), "value": p["value"]} for p in a["points"]]}
                       for a in doc.get("automation", [])],
        "macros": [],
    }
    for mid, m in doc.get("macros", {}).items():
        targets = []
        for b in doc.get("bindings", []):
            if b["source"] != f"macros.{mid}":
                continue
            t = b["transform"]
            if t["kind"] == "exponential":
                targets.append({"node": b["target"]["node"], "parameter": b["target"]["parameter"],
                                "at_0": t["minimum"], "at_1": t["maximum"], "curve": "exponential"})
            elif t["kind"] in ("linear", "clamped_linear"):
                targets.append({"node": b["target"]["node"], "parameter": b["target"]["parameter"],
                                "at_0": t.get("offset", 0.0), "at_1": t.get("offset", 0.0) + t.get("scale", 1.0),
                                "curve": "linear"})
        if targets and isinstance(m, dict) and m.get("maximum", 1.0) == 1.0:
            plan["macros"].append({"id": mid, "label": m.get("label", mid), "value": m["value"], "targets": targets})
    return plan


def _registry_text(nodes: list[dict]) -> str:
    lines = []
    for d in nodes:
        if d.get("backend") != "native":
            continue
        ports = ", ".join(f"{p['id']}({p['kind']} {p['direction']}"
                          + (f" {p['channels']}ch" if p["kind"] == "audio" else "")
                          + (" multi" if p.get("multi_input") else "") + ")" for p in d["ports"])
        params = []
        for p in d["parameters"]:
            if p["type"] == "enum":
                params.append(f"{p['id']} enum{{{'|'.join(p['enum_values'])}}}={p['default']}")
            elif p["type"] == "bool":
                params.append(f"{p['id']} bool={p['default']}")
            else:
                params.append(f"{p['id']} {p['type']} [{p['minimum']}..{p['maximum']}]={p['default']}"
                              + (f" {p['unit']}" if p.get("unit") and p["unit"] != "normalized" else "")
                              + (" (static, not automatable)" if p.get("rebuild_required") or not p.get("automatable") else ""))
        lines.append(f"- {d['type']} — {d.get('description', '')}\n  ports: {ports}\n  params: {'; '.join(params)}")
    return "\n".join(lines)


SYSTEM_PROMPT = """You design procedural sound effects for the SonoForge engine. Given a description, \
return a plan for a node graph that the engine will render and the user will keep editing.

Rules the engine enforces (a plan that breaks them is rejected and sent back to you):
- Use only the node types and port ids listed below; node ids are short snake_case and unique.
- Exactly one sf.io.output node. Its input has the project channel count: with channels=2 feed it from \
sf.utility.mono_to_stereo; with channels=1 connect mono audio directly.
- Audio ports connect only audio->audio with equal channel counts. No cycles. A single-input port takes one \
connection; use sf.utility.mix (multi input) to sum signals.
- Event inputs (e.g. impact "trigger", envelope "trigger") are driven only by `triggers`, never by connections.
- Parameter values must be inside the listed ranges; enum values are the listed strings.
- Automation only on automatable float parameters; macros are 0..1 sliders mapped to node parameters \
(at_0 / at_1 are the parameter values at macro 0 and 1; use "exponential" for frequencies and times). \
A parameter may be driven by at most one macro.

Sound design guidance:
- Impacts: sf.excitation.impact -> sf.resonator.modal (bar = metal/glass/wood bars, membrane = plates/drums, \
harmonic = strings/pipes). Larger objects have lower fundamental_hz; harder materials have longer decay_s and \
lower high_damping; wood/stone decay quickly (0.05-0.3 s). Short contact_ms = hard contact.
- Friction: sf.excitation.friction with `speed` automated for strokes, into a resonator and/or filter.
- Air and fire: sf.source.wind, sf.source.crackle. Machines and clocks: sf.excitation.periodic -> resonator.
- Keep the output peak below full scale: sf.io.output gain_db around 0..+10 dB for resonant sounds.
- Provide 2-4 meaningful macros (e.g. size, force, material brightness, intensity) so the user can refine it.
- duration_s should cover the decay (fixed-length render). Write the explanation in the user's language.

Node registry:
{registry}

Example plans (from the preset library):
{examples}"""


def claude_available() -> tuple[bool, str]:
    try:
        import anthropic  # noqa: F401
    except ImportError:
        return False, "未安装 anthropic SDK（pip install anthropic）"
    if os.environ.get("ANTHROPIC_API_KEY") or os.environ.get("ANTHROPIC_AUTH_TOKEN"):
        return True, "使用 ANTHROPIC_API_KEY / ANTHROPIC_AUTH_TOKEN"
    if (Path.home() / ".config" / "anthropic").exists():
        return True, "使用 ant auth login 的凭据"
    return False, "未配置凭据（设置 ANTHROPIC_API_KEY，或运行 ant auth login）"


def claude_generate(prompt: str, binary: Path, client=None, max_repairs: int = 2) -> dict:
    """Asks Claude for a plan, validates it with the engine and repairs it if needed."""
    if client is None:
        import anthropic
        client = anthropic.Anthropic()
    examples = "\n".join(json.dumps(document_to_plan(load_preset(n)), ensure_ascii=False)
                         for n in ("material_impact", "knife_sharpen", "gear_machine"))
    system = SYSTEM_PROMPT.format(registry=_registry_text(registry(binary)), examples=examples)
    messages = [{"role": "user", "content": f"Sound to design: {prompt}"}]
    attempts = []
    for attempt in range(max_repairs + 1):
        response = client.beta.messages.create(
            model=CLAUDE_MODEL,
            max_tokens=16000,
            betas=["server-side-fallback-2026-07-01"],
            fallbacks="default",  # on a policy decline the API retries on a fallback model
            system=[{"type": "text", "text": system, "cache_control": {"type": "ephemeral"}}],
            output_config={"effort": "medium", "format": {"type": "json_schema", "schema": PLAN_SCHEMA}},
            messages=messages,
        )
        if response.stop_reason == "refusal":
            raise RuntimeError("Claude declined this request")
        if response.stop_reason == "max_tokens":
            raise RuntimeError("Claude's answer was cut off (max_tokens)")
        text = next(b.text for b in response.content if b.type == "text")
        plan = json.loads(text)
        doc = plan_to_document(plan, prompt)
        diags = validate(doc, binary)
        errors = [d for d in diags if d.get("severity") == "error"]
        attempts.append({"attempt": attempt + 1, "errors": len(errors)})
        if not errors:
            return {"document": doc, "explanation": [plan.get("explanation", "")], "diagnostics": diags,
                    "attempts": attempts}
        messages.append({"role": "assistant", "content": response.content})
        messages.append({"role": "user", "content":
                         "The engine rejected this plan. Fix every error and return the complete corrected plan:\n"
                         + "\n".join(f"- {d['code']} at {d.get('field_path', '')}: {d['message']}" for d in errors)})
    raise RuntimeError(f"Claude's plan still had errors after {max_repairs} repairs: "
                       + "; ".join(f"{d['code']}: {d['message']}" for d in errors[:5]))


# ============================================================================ entry point

def generate(prompt: str, mode: str = "auto", binary: Path | None = None, client=None) -> dict:
    """mode: auto (Claude when available, else rules) | rules | claude."""
    prompt = (prompt or "").strip()
    if not prompt:
        raise ValueError("empty description")
    binary = binary or find_binary()
    use_claude = mode == "claude" or (mode == "auto" and (client is not None or claude_available()[0]))
    if use_claude:
        result = claude_generate(prompt, binary, client=client)
        result["mode"] = "claude"
        return result
    result = rules_generate(prompt)
    result["diagnostics"] = validate(result["document"], binary)
    result["mode"] = "rules"
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description="SonoForge text -> sound graph")
    ap.add_argument("prompt")
    ap.add_argument("--mode", choices=["auto", "rules", "claude"], default="auto")
    ap.add_argument("-o", "--output")
    args = ap.parse_args()
    result = generate(args.prompt, args.mode)
    text = json.dumps(result["document"], indent=2, ensure_ascii=False) + "\n"
    if args.output:
        Path(args.output).write_text(text, encoding="utf-8")
    else:
        print(text)
    print(f"[{result['mode']}] " + " | ".join(result["explanation"]), file=sys.stderr)
    return 1 if any(d.get("severity") == "error" for d in result.get("diagnostics", [])) else 0


if __name__ == "__main__":
    sys.exit(main())
