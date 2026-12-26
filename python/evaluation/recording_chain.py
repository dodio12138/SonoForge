#!/usr/bin/env python3
"""The recording chain of an evaluation: added for scoring, never exported.

ESC-50 clips went through somebody's microphone, preamp noise and a lossy
codec. A clean synthesis is told apart by that alone, so for a fair distance
the renders pass through a similar chain (sf.effect.recorder). But games need
the clean sound: the chain belongs to the measurement, not to the preset.

    wrap(doc, chain)   the document with the chain in front of its stereo
                       stage, as node "eval_recorder" - for rendering only
    strip(doc)         the document without any recording chain - what is saved
    save / load        the fitted chain, in  <preset>.eval.json  next to
                       <preset>.sfgraph.json, with whatever else the
                       evaluation wants to remember

strip(wrap(doc, c)) == doc. Presets contain no "eval_*" node; save_preset
refuses to write one.
"""
from __future__ import annotations

import json
from pathlib import Path

NODE_ID = "eval_recorder"
NODE_TYPE = "sf.effect.recorder"
PARAMS = ("lowcut_hz", "highcut_hz", "drive_db", "noise_db", "noise_color", "bandlimit_hz")
NEUTRAL = {"lowcut_hz": 20.0, "highcut_hz": 20000.0, "drive_db": 0.0, "noise_db": -120.0, "noise_color": "pink",
           "bandlimit_hz": 24000.0}

# Search ranges. They stop where a chain is no longer a plausible recorder and
# would start to hide the model's own errors (a 3 kHz low-pass makes any
# synthesis "match" a dull recording).
RANGES = {"lowcut_hz": (15.0, 200.0, True, 40.0), "highcut_hz": (6000.0, 22000.0, True, 15000.0),
          "drive_db": (0.0, 18.0, False, 0.0), "noise_db": (-100.0, -35.0, False, -75.0),
          "bandlimit_hz": (8000.0, 24000.0, True, 19000.0)}
NOISE_COLORS = ("white", "pink", "brown")

_STAGES = ("sf.utility.stereo_width", "sf.utility.mono_to_stereo", "sf.effect.motion")


def wrap(doc: dict, chain: dict | None) -> dict:
    """The document with the chain at its last mono point."""
    if not chain:
        return doc
    if any(n["type"] == NODE_TYPE for n in doc["nodes"]):
        raise ValueError(f"{doc.get('name')}: the document already contains a recording chain (strip() it first)")
    unknown = set(chain) - set(PARAMS)
    if unknown:
        raise ValueError(f"unknown recording-chain parameters {sorted(unknown)}")
    doc = json.loads(json.dumps(doc))
    target = next((n["id"] for n in doc["nodes"] if n["type"] in _STAGES), None)
    feeding = [c for c in doc["connections"] if c["to"] == {"node": target, "port": "audio_in"}]
    if not feeding:
        raise ValueError(f"{doc.get('name')}: no mono point in front of a stereo stage to insert the recording chain")
    doc["nodes"].append({"id": NODE_ID, "type": NODE_TYPE, "node_version": 1, "enabled": True, "parameters": {**NEUTRAL, **chain}})
    for c in feeding:
        c["to"] = {"node": NODE_ID, "port": "audio_in"}
    doc["connections"].append({"from": {"node": NODE_ID, "port": "audio_out"}, "to": {"node": target, "port": "audio_in"}})
    return doc


def strip(doc: dict) -> dict:
    """The document without recording chains: ours, and the "recorder" nodes
    that earlier versions of set_fit wrote into their candidates."""
    doc = json.loads(json.dumps(doc))
    for node in [n for n in doc["nodes"] if n["type"] == NODE_TYPE]:
        nid = node["id"]
        onward = [c["to"] for c in doc["connections"] if c["from"]["node"] == nid]
        rest = []
        for c in doc["connections"]:            # in place: strip(wrap(doc)) is the same document
            if c["to"]["node"] == nid:
                rest += [{"from": c["from"], "to": to} for to in onward]
            elif c["from"]["node"] != nid:
                rest.append(c)
        doc["connections"] = rest
        doc["nodes"] = [n for n in doc["nodes"] if n["id"] != nid]
    return doc


def sidecar(preset: Path) -> Path:
    return preset.with_name(preset.name.removesuffix(".sfgraph.json") + ".eval.json")


def save_preset(preset: Path, doc: dict, evaluation: dict) -> None:
    """Writes the clean preset and, separately, its evaluation metadata
    ({"recording_chain": {...}, ...})."""
    if any(n["type"] == NODE_TYPE or n["id"].startswith("eval_") for n in doc["nodes"]):
        raise ValueError("refusing to export a preset with an evaluation recording chain")
    preset.write_text(json.dumps(doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    sidecar(preset).write_text(json.dumps(evaluation, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")


def load(preset: Path) -> dict | None:
    """The preset's recording chain, if an evaluation stored one."""
    p = sidecar(preset)
    return json.loads(p.read_text(encoding="utf-8")).get("recording_chain") if p.is_file() else None
