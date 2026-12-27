"""Every English text of the Studio has a Chinese one, and no Chinese is left in the sources.

Usage: test_i18n.py <sonoforge-binary> <repo_root>
"""
import json
import pathlib
import re
import subprocess
import sys

HAN = re.compile(r"[\u4e00-\u9fff]")


def main() -> int:
    exe, root = sys.argv[1], pathlib.Path(sys.argv[2])
    web = root / "tools/studio/web"
    zh = dict(json.loads("[" + ",".join(f"[{a},{b}]" for a, b in re.findall(
        r'^  ("(?:[^"\\]|\\.)*"): ("(?:[^"\\]|\\.)*"),$', (web / "zh.js").read_text(encoding="utf-8"), flags=re.M)) + "]"))
    patterns = [re.compile("^" + re.sub(r"\\\{\w+\\\}", ".+", re.escape(k)) + "$", re.S) for k in zh if "{" in k]
    assert len(zh) > 400
    for en, cn in zh.items():
        assert sorted(re.findall(r"\{\w+\}", en)) == sorted(re.findall(r"\{\w+\}", cn)), (en, cn)

    missing, chinese = set(), []

    def need(s):
        if s and not re.fullmatch(r"[\d.]+k? Hz( T60)?|Q", s) and s not in zh and not any(p.match(s) for p in patterns):
            missing.add(s)

    for path in [*web.glob("*.js"), *(root / "tools/web").glob("*.js"), *web.glob("*.html"), *(root / "dsp/native").glob("*.cpp"), root / "tools/studio/server.py", root / "tools/studio/described.py"]:
        if path.name in ("zh.js", "i18n.js"):
            continue
        text = path.read_text(encoding="utf-8")
        chinese += [f"{path.name}: {line.strip()[:80]}" for line in text.splitlines()
                    if HAN.search(line) and "声铸" not in line and not line.strip().startswith("//")]
        if path.suffix == ".js":
            for s in re.findall(r'\bt\("((?:[^"\\]|\\.)*)"', text):
                need(json.loads(f'"{s}"'))
    for path in [*(root / "presets").glob("*.json"), *(root / "examples").glob("*.json")]:
        doc = json.loads(path.read_text(encoding="utf-8"))
        need(doc.get("metadata", {}).get("description"))
        for m in doc.get("macros", {}).values():
            need(m.get("label"))
            for stop in m.get("stops", []):
                need(stop["label"])
    for node in json.loads(subprocess.run([exe, "nodes", "--json"], capture_output=True, text=True, encoding="utf-8").stdout):
        for p in node["parameters"]:
            if not node["type"].startswith("sf.faust."):
                need(p["label"])
    assert not chinese, "\n".join(chinese)
    assert not missing, "no Chinese for: " + json.dumps(sorted(missing), ensure_ascii=False)
    print("OK: i18n test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
