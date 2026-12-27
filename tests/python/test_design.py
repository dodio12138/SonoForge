"""Design sheet -> balanced sound graph."""
import json
import sys
import unittest
from pathlib import Path

try:
    import matplotlib  # noqa: F401
    import numpy as np
    import scipy  # noqa: F401
except ImportError as e:
    print(f"SKIP: {e.name} not installed")
    sys.exit(0)

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "semantic"))
import design  # noqa: E402

BINARY = Path(sys.argv[1]) if len(sys.argv) > 2 else design.find_binary()
NODES = {n["type"]: n for n in design.registry(BINARY)}


def sheet(**k):
    s = {"name": "two_hits", "description": "test", "duration_s": 1.2, "sources": [
        {"id": "hit", "node": "sf.physics.impact", "level_db": -6, "at": [0.3, [0.7, 0.4]],
         "params": {"velocity": 2.0, "velocity_jitter": 0, "source": "bar", "fundamental_hz": 500, "base_t60": 0.1, "position_jitter": 0}},
        {"id": "hum", "node": "sf.source.tone", "level_db": -26, "params": {"waveform": "sine", "frequency_hz": 200},
         "curves": {"frequency_hz": [[0.3, 200], [0.3, 300], [1.0, 250]]}, "fade": [[0.3, 0], [1.0, -90]]}],
        "space": {"distance_m": 1.0}}
    s.update(k)
    return s


class Design(unittest.TestCase):
    def test_levels_and_document(self):
        s = sheet()
        doc, y, notes = design.build(s, BINARY)
        self.assertFalse([d for d in design.validate(doc, BINARY) if d["severity"] == "error"])
        self.assertLessEqual(design.peak_db(y), design.PEAK_DB + 0.1)
        gains = {n["id"]: n["parameters"].get("gain_db", 0) for n in doc["nodes"]}
        g = {"hit": gains["hit"], "hum": gains["hum_level"]}
        for i, want in (("hit", -6), ("hum", -26)):
            self.assertAlmostEqual(design.peak_db(design.render(design.to_document(s, NODES, g, solo=i), BINARY)), want, delta=1.5)
        self.assertFalse([n for n in notes if n.startswith("PROBLEM")], notes)

    def test_velocity_per_hit_and_jump(self):
        s = sheet()
        s["sources"].pop()          # only triggers: the first one moves to 0
        s["duration_s"] = 1.2
        doc = design.to_document(s, NODES, {})
        self.assertEqual([e["frame"] for e in doc["events"]], [0, 19200])
        v = next(a for a in doc["automation"] if a["target"]["parameter"] == "velocity")
        self.assertEqual([p["value"] for p in v["points"]], [2.0, 0.4])
        self.assertEqual(v["interpolation"], "step")
        jump = design._frames([(0, 1), (0, 2), (1, 3)])
        self.assertEqual([p["frame"] for p in jump], [0, 1, 48000])

    def test_sheet_errors_name_the_place(self):
        def bad(change, text):
            s = sheet()
            change(s)
            with self.assertRaises(design.SheetError) as e:
                design.build(s, BINARY)
            self.assertIn(text, str(e.exception))
        bad(lambda s: s["sources"][0]["params"].update(wobble=1), "no parameter 'wobble'")
        bad(lambda s: s["sources"][0]["params"].update(gain_db=1), "gain_db is measured")
        bad(lambda s: s["sources"][0]["params"].pop("source"), "no effect with source 'table'")
        bad(lambda s: s["sources"][1].update(at=[0.1]), "has no trigger")
        bad(lambda s: s["sources"][0].update(node="sf.filter.svf"), "not a source")
        bad(lambda s: s["sources"][0]["params"].update(velocity=99), "velocity")
        bad(lambda s: s["sources"][0].update(at=["now"]), "not a time")
        bad(lambda s: s.update(duration_s=float("nan")), "duration_s")

    def test_report_finds_silence_and_cut(self):
        s = sheet(duration_s=0.75)
        s["sources"][1]["fade"] = [[0, 0]]
        self.assertTrue(any("cut off" in n for n in design.build(s, BINARY)[2]))
        s = sheet()
        s["sources"][1]["fade"] = [[0, -90]]
        self.assertTrue(any("'hum' is silent" in n or "'hum' is" in n for n in design.build(s, BINARY)[2]))

    def test_noisiness(self):
        rng = np.random.default_rng(1)
        t = np.arange(48000) / 48000
        self.assertGreater(design.noisiness(rng.standard_normal(48000)), 0.5)
        self.assertLess(design.noisiness(np.sin(2 * np.pi * 4000 * t)), 0.01)

    def test_guide_lists_sources(self):
        g = design.node_guide(list(NODES.values()), [])
        self.assertIn("sf.physics.impact", g)
        self.assertNotIn("mode1_hz", g)
        json.dumps(g)

    def test_the_example_in_the_guide_is_a_good_one(self):
        _, _, notes = design.build(design.EXAMPLE, BINARY)
        self.assertFalse([n for n in notes if n.startswith(("PROBLEM", "NOTE"))], notes)
        self.assertIn(json.dumps(design.EXAMPLE), design.guide(list(NODES.values())))

    def test_skill_examples_build(self):
        files = sorted((ROOT / ".claude/skills/sound-tuning/examples").glob("*.json"))
        self.assertTrue(files)
        for f in files:
            with self.subTest(f.stem):
                _, _, notes = design.build(json.loads(f.read_text(encoding="utf-8")), BINARY)
                self.assertFalse([n for n in notes if n.startswith("PROBLEM")], notes)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
