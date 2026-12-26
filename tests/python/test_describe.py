"""The description loop, with a scripted model (no network, no cost)."""
import json
import sys
import tempfile
import unittest
from pathlib import Path

try:
    import matplotlib  # noqa: F401
    import numpy  # noqa: F401
    import scipy  # noqa: F401
except ImportError as e:
    print(f"SKIP: {e.name} not installed")
    sys.exit(0)

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "semantic"))
import describe  # noqa: E402
import design  # noqa: E402

BINARY = Path(sys.argv[1]) if len(sys.argv) > 2 else design.find_binary()


def answer(**params):
    sheet = {"name": "knock", "description": "敲一下", "duration_s": 0.8, "space": {},
             "sources": [{"id": "hit", "node": "sf.physics.impact", "level_db": -6, "at": [0],
                          "params": {"source": "bar", "fundamental_hz": 400, "base_t60": 0.1, **params}}]}
    return "敲一下木板。\n```json\n" + json.dumps(sheet, ensure_ascii=False) + "\n```"


class Script:
    model, session, cost, tokens = "script", "s", 0.0, {"in": 0, "out": 0}

    def __init__(self, *answers):
        self.answers, self.heard = list(answers), []

    def ask(self, text):
        self.heard.append(text)
        return self.answers.pop(0)


class Describe(unittest.TestCase):
    def test_error_goes_back_and_is_repaired(self):
        llm = Script(answer(wobble=1), answer(), "DONE")
        r = describe.converse(llm, "描述：敲一下", BINARY)
        self.assertIn("no parameter 'wobble'", llm.heard[1])
        self.assertIn("onsets: 1", llm.heard[2])
        self.assertEqual(r["words"], "敲一下木板。")

    def test_a_broken_last_answer_keeps_the_good_version(self):
        r = describe.converse(Script(answer(), "```json\n{oops\n```", answer(wobble=1)), "x", BINARY)
        self.assertEqual(r["sheet"]["name"], "knock")

    def test_stops_after_the_checks(self):
        llm = Script(answer(), answer(velocity=2), answer(velocity=3))
        self.assertEqual(describe.converse(llm, "x", BINARY)["sheet"]["sources"][0]["params"]["velocity"], 3)
        self.assertEqual(llm.answers, [])

    def test_cannot_and_nothing_valid(self):
        with self.assertRaisesRegex(RuntimeError, "CANNOT"):
            describe.converse(Script("CANNOT 引擎没有人声"), "x", BINARY)
        with self.assertRaisesRegex(RuntimeError, "no valid design sheet"):
            describe.converse(Script("?", "?", "?", "?"), "x", BINARY)

    def test_versions_are_kept(self):
        with tempfile.TemporaryDirectory() as tmp:
            llm = Script(answer(), "DONE")
            r = describe.converse(llm, "x", BINARY)
            for want in ("v1", "v2"):
                self.assertEqual(describe.write(r, llm, Path(tmp), "敲一下", 1.0).name, want)
            self.assertTrue((Path(tmp) / "v2.wav").is_file())

    def test_a_failed_check_keeps_the_paid_sound(self):
        class Broke(Script):
            def ask(self, text):
                if self.heard:
                    raise RuntimeError("budget of $1.00 reached")
                return super().ask(text)
        self.assertEqual(describe.converse(Broke(answer()), "x", BINARY)["sheet"]["name"], "knock")

    def test_revising_carries_earlier_remarks(self):
        with tempfile.TemporaryDirectory() as tmp:
            llm = Script(answer(), "DONE")
            r = describe.converse(llm, "x", BINARY)
            describe.write(r, llm, Path(tmp), "敲一下", 1.0)
            describe.write(r, llm, Path(tmp), "敲一下", 1.0, based_on=1, feedback="太闷")
            self.assertNotIn("更早的意见", describe.revise_request(Path(tmp), 1, "太短"))
            text = describe.revise_request(Path(tmp), 2, "太短")
            self.assertIn("- 太闷", text)
            self.assertIn("听者听完说：太短", text)

    def test_changes(self):
        def sheet(sources, **k):
            return {"name": "a", "sources": sources, "space": {}, "duration_s": 1, **k}
        hit = {"id": "hit", "node": "n", "level_db": -6, "params": {"x": 1}}
        self.assertEqual(describe.changes(sheet([hit, {"id": "old", "node": "n"}]),
                                          sheet([{**hit, "params": {"x": 2}}, {"id": "new", "node": "n", "why": "补一声"}], space={"t60": 1})),
                         ["hit: x 1 → 2", "new: added, 补一声", "old: removed", "space: t60 default → 1"])

    def test_prompt_describes_the_tool(self):
        text = describe.system_prompt(BINARY)
        for want in ("sf.physics.friction", "level_db", "DONE"):
            self.assertIn(want, text)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
