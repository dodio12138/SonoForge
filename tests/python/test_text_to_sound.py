#!/usr/bin/env python3
"""Tests for python/semantic/text_to_sound.py (V0.5).

* Rule-based mapper: scenes, macros and validity for Chinese/English prompts.
* Claude path with a mocked client (no network, nothing billed): request shape,
  plan -> document conversion and the engine-feedback repair loop.

Usage: test_text_to_sound.py <sonoforge-binary> <repo_root>
"""
import json
import pathlib
import sys
import types


def main() -> int:
    exe, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    sys.path.insert(0, str(root / "python" / "semantic"))
    import text_to_sound as t2s  # noqa: PLC0415

    # ---- rules ---------------------------------------------------------------
    cases = [
        # Specific objects -> presets calibrated against real recordings.
        ("沉重的铁剑猛击盾牌", "sword_clash", {"impact_energy": 1.0}),
        ("轻轻放下一个玻璃杯", "glass_set_down", {"impact_energy": 0.45}),
        ("在空旷的走廊里敲铁门", "iron_door_knock", {"room_amount": 0.85}),
        ("敲木门", "wooden_door_knock", {}),
        ("围棋落子", "go_stone", {}),
        ("缝纫机", "sewing_machine", {}),
        ("slow ticking clock", "wall_clock", {}),
        # Generic descriptions -> parametric presets.
        ("a big stone boulder smash", "material_impact", {"material": 4.0, "object_size": 0.82}),
        ("木头敲两次，声音很闷", "material_impact", {"material": 3.0, "contact_hardness": 0.2}),
        ("暴风夜里的呼啸狂风", "wind_gusts", {"storm": 0.9, "whistle": 0.75}),
        ("熊熊燃烧的篝火", "campfire", {"fire_size": 0.85}),
        ("生锈的大型齿轮机器", "gear_machine", {"machine_size": 0.85, "wear": 0.85}),
        ("磨刀", "knife_sharpen", {}),
    ]
    for prompt, scene, macros in cases:
        r = t2s.generate(prompt, mode="rules", binary=exe)
        doc = r["document"]
        assert r["mode"] == "rules"
        assert doc["metadata"]["generator"]["base_preset"] == scene, (prompt, doc["metadata"])
        for k, v in macros.items():
            got = doc["macros"][k]["value"] if isinstance(doc["macros"][k], dict) else doc["macros"][k]
            assert got == v, (prompt, k, got, v)
        assert not [d for d in r["diagnostics"] if d["severity"] == "error"], (prompt, r["diagnostics"])
    two = t2s.generate("木头敲两次", mode="rules", binary=exe)["document"]
    assert len(two["events"]) == 4, two["events"]  # impact + contact_env, twice
    try:
        t2s.generate("   ", mode="rules", binary=exe)
        raise AssertionError("empty prompt accepted")
    except ValueError:
        pass

    # ---- Claude path with a mocked client --------------------------------------
    def plan(output_from="stereo"):
        return {
            "name": "glass_bell", "explanation": "玻璃铃：短促激励驱动高频 bar 模态。", "duration_s": 1.5, "channels": 2,
            "nodes": [
                {"id": "hit", "type": "sf.excitation.impact",
                 "parameters": [{"name": "contact_ms", "value": 0.6}, {"name": "energy", "value": 0.8}]},
                {"id": "bell", "type": "sf.resonator.modal",
                 "parameters": [{"name": "fundamental_hz", "value": 1800}, {"name": "mode_model", "value": "bar"},
                                {"name": "decay_s", "value": 1.2}]},
                {"id": "stereo", "type": "sf.utility.mono_to_stereo", "parameters": []},
                {"id": "out", "type": "sf.io.output", "parameters": [{"name": "gain_db", "value": 6}]},
            ],
            "connections": [
                {"from_node": "hit", "from_port": "audio_out", "to_node": "bell", "to_port": "excitation_in"},
                {"from_node": "bell", "from_port": "audio_out", "to_node": "stereo", "to_port": "audio_in"},
                {"from_node": output_from, "from_port": "audio_out", "to_node": "out", "to_port": "audio_in"},
            ],
            "triggers": [{"node": "hit", "port": "trigger", "time_ms": 0}, {"node": "hit", "port": "trigger", "time_ms": 400}],
            "automation": [],
            "macros": [{"id": "size", "label": "尺寸", "value": 0.4, "targets": [
                {"node": "bell", "parameter": "fundamental_hz", "at_0": 3000, "at_1": 600, "curve": "exponential"}]}],
        }

    class FakeMessages:
        def __init__(self, plans):
            self.plans, self.calls = list(plans), []

        def create(self, **kwargs):
            self.calls.append(json.loads(json.dumps(kwargs, default=lambda o: o.__dict__)))
            block = types.SimpleNamespace(type="text", text=json.dumps(self.plans.pop(0)))
            return types.SimpleNamespace(stop_reason="end_turn", content=[block])

    # First plan wires the mono resonator straight into the stereo output
    # (E_CHANNEL_MISMATCH); the repair round returns the fixed plan.
    fake = FakeMessages([plan(output_from="bell"), plan()])
    client = types.SimpleNamespace(beta=types.SimpleNamespace(messages=fake))
    r = t2s.generate("一个玻璃小铃铛，响两下", mode="auto", binary=exe, client=client)
    assert r["mode"] == "claude"
    assert [a["errors"] for a in r["attempts"]] == [1, 0], r["attempts"]
    first, second = fake.calls
    assert first["model"] == "claude-opus-5-5"
    assert first["output_config"]["format"]["type"] == "json_schema"
    assert first["fallbacks"] == "default" and "server-side-fallback-2026-07-01" in first["betas"]
    assert first["system"][0]["cache_control"] == {"type": "ephemeral"}
    assert "sf.resonator.modal" in first["system"][0]["text"]
    assert "E_CHANNEL_MISMATCH" in second["messages"][-1]["content"], second["messages"][-1]
    doc = r["document"]
    assert [e["frame"] for e in doc["events"]] == [0, 19200]
    assert doc["bindings"][0]["transform"] == {"kind": "exponential", "minimum": 3000.0, "maximum": 600.0}
    assert doc["metadata"]["generator"]["mode"] == "claude"

    # Refusals surface as errors instead of half-built documents.
    class Refuse(FakeMessages):
        def create(self, **kwargs):
            return types.SimpleNamespace(stop_reason="refusal", content=[])
    try:
        t2s.generate("x", mode="claude", binary=exe,
                     client=types.SimpleNamespace(beta=types.SimpleNamespace(messages=Refuse([]))))
        raise AssertionError("refusal not raised")
    except RuntimeError as exc:
        assert "declined" in str(exc)

    # Preset -> plan -> document round trip keeps the graph renderable.
    for name in ("material_impact", "gear_machine", "wind_gusts"):
        doc = t2s.plan_to_document(t2s.document_to_plan(t2s.load_preset(name)), name)
        errors = [d for d in t2s.validate(doc, exe) if d["severity"] == "error"]
        assert not errors, (name, errors)

    print("OK: text-to-sound tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
