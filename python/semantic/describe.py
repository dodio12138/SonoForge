#!/usr/bin/env python3
"""Description -> sound: a language model writes the design sheet, the engine
balances and measures it, the model corrects itself, a listener has the last word.

    describe.py "一句描述" -o out_dir                 first version
    describe.py --revise out_dir "太闷，没有破碎感"      next version from a listener's words

Runs through the local Claude Code command line (`claude -p`), without tools
and without the project's files: the model can only answer with a sheet.
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import design  # noqa: E402

MODEL = "claude-opus-5-6"
SELF_CHECKS = 2

ROLE = """你为一个程序化音效引擎设计声音。用户给一句描述，你写一份设计稿（JSON），程序把它变成声音。
你听不到声音，也没有任何工具：每次你交稿后，程序会把测量结果发给你，你据此决定是否修改。
每次回答：先用一两句话说明事件里有哪些动作、描述没说而由你补的内容；然后给出一个 ```json 代码块，里面是完整的设计稿。
如果测量结果已经符合描述，不需要再改，就只回答 DONE。
描述若需要引擎没有的机制（人声、动物叫、乐器演奏），只回答 CANNOT 加一句原因。
代码块外的说明、why 和 CANNOT 的原因，都用描述所用的语言写。"""


def system_prompt(binary: Path) -> str:
    # Only the tool, described exactly. Tuning advice on top (recipes with
    # examples, then a short guide) lost two blind tests: 3 of 7 accepted
    # with it, 5 of 7 without. See docs/describe-to-sound-plan.md.
    return "\n\n".join([ROLE, "# 设计稿格式\n" + design.FORMAT, "# 节点和参数\n" + design.node_guide(design.registry(binary), [])])


class Cancelled(RuntimeError):
    pass


class Claude:
    """One conversation with the local Claude Code CLI."""

    def __init__(self, system: str, model: str = MODEL, session: str | None = None, budget: float = 1.0):
        self.system, self.model, self.session, self.budget = system, model, session, budget
        self.cost = 0.0
        self.tokens = {"in": 0, "out": 0}
        self.proc: subprocess.Popen | None = None
        self.cancelled = False

    def cancel(self) -> None:
        self.cancelled = True
        if self.proc and self.proc.poll() is None:
            self.proc.kill()

    def ask(self, text: str) -> str:
        if self.cancelled:
            raise Cancelled("cancelled")
        if self.cost >= self.budget:
            raise RuntimeError(f"budget of ${self.budget:.2f} reached")
        with tempfile.NamedTemporaryFile("w", suffix=".md", encoding="utf-8") as f:
            f.write(self.system)
            f.flush()
            cmd = [shutil.which("claude") or "claude", "-p", "--model", self.model, "--tools", "", "--safe-mode", "--strict-mcp-config", "--output-format", "json",
                   "--system-prompt-file", f.name, "--max-budget-usd", f"{self.budget - self.cost:.2f}"]
            if self.session:
                cmd += ["--resume", self.session]
            self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                         text=True, encoding="utf-8", cwd=tempfile.gettempdir())
            if self.cancelled:   # asked for while the process was starting
                self.proc.kill()
            try:
                out, err = self.proc.communicate(text, timeout=600)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.communicate()
                raise RuntimeError("claude gave no answer within 10 minutes") from None
        if self.cancelled:
            raise Cancelled("cancelled")
        try:
            d = json.loads(out)
        except ValueError:
            raise RuntimeError((err or out).strip()[:500] or "claude gave no answer") from None
        self.cost += d.get("total_cost_usd") or 0.0
        if d.get("is_error"):
            raise RuntimeError(str(d.get("result") or d.get("subtype"))[:500])
        self.session = d["session_id"]
        for u in (d.get("modelUsage") or {}).values():
            self.tokens["in"] += u["inputTokens"] + u["cacheReadInputTokens"] + u["cacheCreationInputTokens"]
            self.tokens["out"] += u["outputTokens"]
        return d["result"]


def sheet_in(answer: str) -> dict | None:
    blocks = re.findall(r"```(?:json)?\s*\n(.*?)```", answer, flags=re.S)
    return json.loads(blocks[-1]) if blocks else None


def converse(llm, request: str, binary: Path, checks: int = SELF_CHECKS, log=lambda s: None, stage=lambda s: None) -> dict:
    """Ask, build, measure, let the model correct itself. Returns the last sheet that built.
    `stage` hears "write", "build" or "check" as each part begins."""
    best = None
    stage("write")
    answer = llm.ask(request)
    for k in range(checks + 1):
        if answer.strip().startswith("CANNOT"):
            raise RuntimeError(answer.strip())
        try:
            sheet = sheet_in(answer)
        except ValueError as e:
            sheet, message = None, f"JSON 读不出来：{e}"
        else:
            if sheet is None:
                if best is not None:   # DONE
                    break
                message = "没有找到 ```json 设计稿。"
        if sheet is not None:
            stage("build")
            try:
                doc, y, notes = design.build(sheet, binary)
                best = {"sheet": sheet, "doc": doc, "y": y, "notes": notes, "words": answer.split("```")[0].strip()}
                message = "测量结果：\n" + "\n".join(notes)
            except design.SheetError as e:
                message = f"设计稿有错，没有生成声音：{e}"
        log(f"round {k + 1}: " + message.replace("\n", "\n    "))
        if k == checks and best is not None:
            break
        if k >= checks + 1:
            break
        stage("check")
        try:
            answer = llm.ask(message + "\n\n拿它和描述里的事件逐条对照。有不符或 PROBLEM 就交一份改好的完整设计稿；都符合就只回答 DONE。")
        except Cancelled:
            raise
        except RuntimeError as e:   # budget reached or connection lost: a sound that is already made is kept
            if best is None:
                raise
            log(f"stopped checking: {e}")
            break
    if best is None:
        raise RuntimeError("no valid design sheet: " + message)
    return best


def versions(folder: Path) -> list[int]:
    """Finished versions; the meta file is written last."""
    return sorted(int(p.name[1:].split(".")[0]) for p in folder.glob("v*.meta.json"))


def first_request(prompt: str) -> str:
    return "描述：" + prompt


def revise_request(folder: Path, v: int, said: str) -> str:
    old = json.loads((folder / f"v{v}.meta.json").read_text(encoding="utf-8"))
    sheet = (folder / f"v{v}.sheet.json").read_text(encoding="utf-8")
    earlier, m = [], old
    while m.get("based_on"):   # what was already said on the way to this version
        earlier.insert(0, m["feedback"])
        m = json.loads((folder / f"v{m['based_on']}.meta.json").read_text(encoding="utf-8"))
    before = "\n\n更早的意见（这一版已经照着改过，不要改回去）：\n" + "\n".join("- " + e for e in earlier) if earlier else ""
    return (f"描述：{old['prompt']}\n\n这是上一版的设计稿：\n```json\n{sheet}```\n上一版的测量结果：\n" + "\n".join(old["notes"]) + before
            + f"\n\n听者听完说：{said}\n\n先说清是哪个声源造成的，再只改相关的声源，交完整的设计稿。")


def changes(old: dict, new: dict) -> list[str]:
    """What differs between two design sheets, one line per source (and for the rest)."""
    def flat(d: dict) -> dict:
        return {k: v for k, v in {**d, **d.get("params", {})}.items() if k not in ("params", "id", "why")}

    def show(v) -> str:
        text = "default" if v is None else v if isinstance(v, str) else json.dumps(v, ensure_ascii=False)
        return text if len(text) <= 40 else "(a curve or list)"

    def diff(a: dict, b: dict) -> str:
        return ", ".join(f"{k} {show(a.get(k))} → {show(b.get(k))}" if show(a.get(k)) != show(b.get(k)) else f"{k} changed"
                        for k in {**a, **b} if a.get(k) != b.get(k))
    a, b = ({s["id"]: s for s in sheet["sources"]} for sheet in (old, new))
    lines = [f"{k}: {diff(flat(a[k]), flat(b[k]))}" for k in b if k in a and flat(a[k]) != flat(b[k])]
    lines += [f"{k}: added, {b[k].get('why', b[k]['node'])}" for k in b if k not in a]
    lines += [f"{k}: removed" for k in a if k not in b]
    space = diff(old.get("space") or {}, new.get("space") or {})
    rest = diff(*({k: v for k, v in d.items() if k not in ("sources", "space", "name", "description")} for d in (old, new)))
    return lines + [f"space: {space}"] * bool(space) + [f"overall: {rest}"] * bool(rest)


def write(result: dict, llm, folder: Path, prompt: str, seconds: float, **more) -> Path:
    from scipy.io import wavfile  # noqa: PLC0415
    import numpy as np  # noqa: PLC0415
    folder.mkdir(parents=True, exist_ok=True)
    v = 1 + max(versions(folder), default=0)
    base = folder / f"v{v}"
    Path(f"{base}.sheet.json").write_text(json.dumps(result["sheet"], ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    Path(f"{base}.sfgraph.json").write_text(json.dumps(result["doc"], ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    wavfile.write(f"{base}.wav", design.SR, np.round(np.clip(result["y"], -1, 1) * 32767).astype(np.int16))
    design.picture(result["y"], f"{base}.png")
    meta = {"prompt": prompt, "words": result["words"], "notes": result["notes"], "session": llm.session, "model": llm.model,
            "cost_usd_estimate": round(llm.cost, 4), "tokens": llm.tokens, "seconds": round(seconds, 1), **more}
    Path(f"{base}.meta.json").write_text(json.dumps(meta, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return base


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("text", help="the description, or with --revise what the listener said")
    ap.add_argument("-o", "--output", type=Path)
    ap.add_argument("--revise", type=Path)
    ap.add_argument("--model", default=MODEL)
    ap.add_argument("--budget", type=float, default=1.0, help="stop at this many (list price) dollars")
    args = ap.parse_args()
    if bool(args.output) == bool(args.revise):
        ap.error("give either -o DIR or --revise DIR")
    binary = design.find_binary()
    llm = Claude(system_prompt(binary), args.model, budget=args.budget)
    folder = args.output or args.revise
    t = time.time()
    if args.revise:
        last = versions(folder)[-1]
        prompt = json.loads((folder / f"v{last}.meta.json").read_text(encoding="utf-8"))["prompt"]
        request, more = revise_request(folder, last, args.text), {"based_on": last, "feedback": args.text}
    else:
        prompt, more = args.text, {}
        request = first_request(prompt)
    result = converse(llm, request, binary, log=print)
    base = write(result, llm, folder, prompt, time.time() - t, **more)
    print(f"\n{result['words']}\n\n{base}.wav  {time.time() - t:.0f} s, tokens {llm.tokens}, about ${llm.cost:.2f} at list price")
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")  # Windows consoles default to a legacy code page
    sys.exit(main())
