#!/usr/bin/env python3
"""Renders the sounds of the introduction page (web/home.html) into web/home/.

    python3 tools/studio/home/build.py        needs ffmpeg, numpy, scipy

Run it again after changing one of these presets or the engine's sound.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "python" / "semantic"))
import design  # noqa: E402

OUT = ROOT / "tools" / "studio" / "web" / "home"
LIST = ["stone_in_well", "rain_tin_roof", "creaky_wood_door", "distant_thunder", "coin_spin_settle", "boots_on_gravel",
        "sword_unsheathe", "arrow_into_wood", "chain_drop_stone", "wood_crate_smash"]
CONTACT_MS = [0.02, 0.04, 0.08, 0.15, 0.3, 0.6, 1.2, 2.5]


def struck(ms: float) -> dict:
    return {"name": "struck_bar", "description": "One bar, struck once", "duration_s": 1.1, "space": {"distance_m": 0.8, "room_size_m": 4, "reverb_db": -22},
            "sources": [{"id": "hit", "node": "sf.physics.impact", "level_db": -6, "at": [0],
                         "params": {"source": "bar", "fundamental_hz": 520, "base_t60": 0.5, "damping_slope": 1, "contact_ms": ms, "velocity_jitter": 0}}]}


def peaks(y: np.ndarray, n: int) -> list[float]:
    m = np.abs(y).max(axis=1)
    edges = np.linspace(0, len(m), n + 1).astype(int)
    p = np.array([m[a:b].max() for a, b in zip(edges, edges[1:])])
    return [round(float(v), 3) for v in p / p.max()]


def spectrum(y: np.ndarray) -> list[int]:
    """dB below the strongest band, 120 bands from 100 Hz to 16 kHz"""
    p = np.abs(np.fft.rfft(y.mean(axis=1)[: design.SR // 2], design.SR)) ** 2
    e = np.geomspace(100, 16000, 121).astype(int)
    d = 10 * np.log10(np.array([p[a:max(b, a + 1)].mean() for a, b in zip(e, e[1:])]) + 1e-12)
    return [int(round(v)) for v in np.maximum(d - d.max(), -72)]


def save(name: str, y: np.ndarray, n: int = 400) -> dict:
    from scipy.io import wavfile
    with tempfile.TemporaryDirectory() as tmp:
        wavfile.write(f"{tmp}/a.wav", design.SR, np.round(np.clip(y, -1, 1) * 32767).astype(np.int16))
        subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", f"{tmp}/a.wav", "-map_metadata", "-1", "-b:a", "112k", str(OUT / f"{name}.mp3")], check=True)
    return {"src": f"home/{name}.mp3", "seconds": round(len(y) / design.SR, 2), "peaks": peaks(y, n)}


def main() -> None:
    binary = design.find_binary()
    OUT.mkdir(exist_ok=True)
    data = {"list": [], "water": [], "contact": []}
    for name in LIST:
        doc = json.loads((ROOT / "presets" / f"{name}.sfgraph.json").read_text(encoding="utf-8"))
        data["list"].append({"text": doc["metadata"]["description"], **save(name, design.render(doc, binary))})
    for v in (1, 2):
        data["water"].append(save(f"water-{v}", design.render(json.loads((Path(__file__).parent / f"water-{v}.sfgraph.json").read_text(encoding="utf-8")), binary)))
    for ms in CONTACT_MS:
        _, y, _ = design.build(struck(ms), binary)
        data["contact"].append({"ms": ms, "spectrum": spectrum(y), **save(f"contact-{ms:g}", y, 200)})
    (OUT / "data.js").write_text('// Written by tools/studio/home/build.py\n"use strict";\nconst HOME = ' + json.dumps(data, ensure_ascii=False) + ";\n", encoding="utf-8")


if __name__ == "__main__":
    main()
