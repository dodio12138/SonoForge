"""Sounds made from a description, for the Studio: one job at a time, versions
and the listener's verdicts on disk.

    described/<sound>/v1.meta.json, v1.sheet.json, v1.sfgraph.json, v1.wav, v1.png, v1.rating.json

The work itself is python/semantic/describe.py; it is imported on first use
because it needs numpy, scipy and matplotlib, which the rest of the Studio
does not. Every run costs money, so it only starts from an explicit request.
"""
from __future__ import annotations

import importlib.util
import json
import os
import re
import shutil
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FOLDER = Path(os.environ.get("SONOFORGE_DESCRIBED_DIR") or ROOT / "described")
BUDGET = 1.0      # dollars at list price, per run
VERDICTS = ("yes", "near", "no")
MAX_TEXT = 500


class Refused(Exception):
    def __init__(self, status: int, message: str):
        super().__init__(message)
        self.status = status


def read(path: Path) -> dict:
    try:
        d = json.loads(path.read_text(encoding="utf-8"))
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def libraries() -> str:
    """What is missing to build and measure sounds, or nothing."""
    missing = [m for m in ("numpy", "scipy", "matplotlib") if importlib.util.find_spec(m) is None]
    return f"Python packages are missing ({', '.join(missing)}). Run: python3 -m pip install -r python/requirements.txt" if missing else ""


def said(rating: dict | None) -> str:
    """A rating as the listener's words."""
    return "; ".join(x for x in [*(rating or {}).get("tags", []), (rating or {}).get("note", "")] if x)


def available() -> dict:
    if missing := libraries():
        return {"ok": False, "detail": missing}
    if not shutil.which("claude"):
        return {"ok": False, "detail": "Claude Code (claude) is not installed"}
    return {"ok": True, "detail": "", "budget": BUDGET}


def text(value: object, what: str, required: bool) -> str:
    if not isinstance(value, str) or len(value) > MAX_TEXT or (required and not value.strip()):
        raise Refused(400, f"{what} must be {'a non-empty string' if required else 'a string'} of at most {MAX_TEXT} characters")
    return value.strip()


def version(sound: object, v: object) -> Path:
    """Path prefix of an existing version, e.g. described/20261226-231500/v2."""
    if not isinstance(sound, str) or not re.fullmatch(r"[\w-]{1,64}", sound) or type(v) is not int:
        raise Refused(400, "bad sound id or version")
    base = FOLDER / sound / f"v{v}"
    if not Path(f"{base}.meta.json").is_file():
        raise Refused(404, "no such version")
    return base


def _changes(folder: Path, meta: dict, v: int) -> list[str]:
    if not meta.get("based_on"):
        return []
    import describe  # noqa: PLC0415
    old, new = (read(folder / f"v{k}.sheet.json") for k in (meta["based_on"], v))
    return describe.changes(old, new) if old and new else []


def sounds() -> list[dict]:
    """Newest first."""
    out = []
    for folder in sorted(FOLDER.glob("*/"), reverse=True) if FOLDER.is_dir() else []:
        versions = []
        for path in folder.glob("v*.meta.json"):
            m, v = read(path), path.name.split(".")[0]
            doc = read(folder / f"{v}.sfgraph.json")
            if not m or not doc:
                continue
            versions.append({"v": int(v[1:]), "name": doc.get("name", v), "node_count": len(doc.get("nodes", [])),
                             "channels": (doc.get("audio") or {}).get("output_channels"), "prompt": m.get("prompt", ""),
                             "words": m.get("words", ""), "feedback": m.get("feedback"), "based_on": m.get("based_on"),
                             "changes": _changes(folder, m, int(v[1:])), "cost": m.get("cost_usd_estimate", 0),
                             "rating": read(folder / f"{v}.rating.json") or None})
        if versions:
            versions.sort(key=lambda x: x["v"])
            out.append({"id": folder.name, "prompt": versions[0]["prompt"], "versions": versions})
    return out


def document(sound: object, v: object) -> dict:
    return read(Path(f"{version(sound, v)}.sfgraph.json"))


def rate(data: dict) -> dict:
    base = version(data.get("id"), data.get("version"))
    tags = data.get("tags", [])
    if data.get("verdict") not in VERDICTS or not isinstance(tags, list) or len(tags) > 20 or not all(
            isinstance(t, str) and len(t) <= 20 for t in tags):
        raise Refused(400, "bad rating")
    rating = {"verdict": data["verdict"], "tags": tags, "note": text(data.get("note", ""), "note", False),
              "at": time.strftime("%Y-%m-%dT%H:%M:%S")}
    tmp = Path(f"{base}.rating.json.tmp")
    tmp.write_text(json.dumps(rating, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(f"{base}.rating.json")
    return rating


def explain(error: str) -> str:
    """The usual failures in the listener's language; anything else as it came."""
    if error.startswith("CANNOT"):
        return "The engine cannot make this sound: " + error.removeprefix("CANNOT").strip(" ：:")
    low = error.lower()
    if "budget" in low:
        return f"Stopped at the ${BUDGET:.0f} limit without a usable sound."
    if "login" in low or "authenticat" in low or "api key" in low:
        return "Claude Code is not signed in. Run claude in a terminal, sign in and try again."
    if error.startswith("no valid design sheet"):
        return "None of the AI's designs worked. Try again, or describe it in more detail."
    return error


def new_folder() -> str:
    name = stamp = time.strftime("%Y%m%d-%H%M%S")
    k = 1
    while (FOLDER / name).exists():
        k += 1
        name = f"{stamp}-{k}"
    return name


class Jobs:
    """At most one run at a time: a second one would only slow both down and double the spending."""

    def __init__(self, binary: Path):
        self.binary, self.lock, self.job, self.llm = binary, threading.Lock(), None, None

    def status(self) -> dict:
        with self.lock:
            if not self.job:
                return {"state": "none"}
            j = dict(self.job)
            j["seconds"] = round((j.pop("ended") or time.time()) - j.pop("started"), 1)
            j["cost"] = round(self.llm.cost, 4) if self.llm else 0
            return j

    def start(self, data: dict) -> dict:
        ready = available()
        if not ready["ok"]:
            raise Refused(503, ready["detail"])
        import describe  # noqa: PLC0415
        if "id" in data:
            base = version(data.get("id"), data.get("version"))
            said_now = text(data.get("feedback"), "feedback", True)
            sound, v = data["id"], data["version"]
            prompt = read(Path(f"{base}.meta.json"))["prompt"]
            request, more = describe.revise_request(FOLDER / sound, v, said_now), {"based_on": v, "feedback": said_now}
        else:
            prompt = said_now = text(data.get("prompt"), "prompt", True)
            sound, v = None, None
            request, more = describe.first_request(prompt), {}
        with self.lock:
            if self.job and self.job["state"] == "running":
                raise Refused(409, "Another sound is being made; wait for it")
            self.llm = describe.Claude(describe.system_prompt(self.binary), budget=BUDGET)
            self.job = {"state": "running", "stage": "write", "sound": sound, "from": v, "text": said_now, "version": None,
                        "error": None, "started": time.time(), "ended": None}
            threading.Thread(target=self._run, args=(describe, self.job, self.llm, request, prompt, more), daemon=True).start()
        return self.status()

    def _run(self, describe, job: dict, llm, request: str, prompt: str, more: dict) -> None:
        def update(**k) -> None:
            with self.lock:
                job.update(k)
        try:
            result = describe.converse(llm, request, self.binary, stage=lambda s: update(stage=s))
            if llm.cancelled:
                raise describe.Cancelled("cancelled")
            sound = job["sound"] or new_folder()
            base = describe.write(result, llm, FOLDER / sound, prompt, time.time() - job["started"], **more)
            update(state="done", sound=sound, version=int(base.name[1:]), ended=time.time())
        except describe.Cancelled:
            update(state="cancelled", ended=time.time())
        except Exception as e:  # noqa: BLE001  shown to the user, who can try again
            update(state="failed", error=explain(str(e) or type(e).__name__), ended=time.time())

    def cancel(self) -> dict:
        with self.lock:
            llm = self.llm if self.job and self.job["state"] == "running" else None
        if llm:
            llm.cancel()
        return self.status()
