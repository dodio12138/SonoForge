# SonoForge Studio

English · [中文](studio.zh-CN.md)

The Studio is a web page served from your own computer. Build the engine first, then start it:

```bash
python3 tools/studio/server.py
```

Open <http://127.0.0.1:8765>.

![The Studio in its simple mode](images/studio.png)

## Connect an AI

Sounds are made and changed mainly from your own AI conversation. It shares the sound open in the page through the MCP server [`tools/mcp/server.py`](../tools/mcp/server.py). Any agent that speaks MCP will do. The server talks only to this computer.

This page is about the Studio on your own computer. [The one on the web](https://dodio12138.github.io/sonoforge/studio.html) offers the same tools without anything to install: its command downloads the server, and after you press **Connect** the page fetches work from it at 127.0.0.1:8766 and does it with the engine in your browser. If both are open, the web page that is connected comes first.

**You need** a running Studio and the packages in `python/requirements.txt`, which measure the sound and draw its spectrogram.

**To connect**, use Claude Code in this repository: `.mcp.json` already names the server, and you are asked once whether to allow it. For anything else, press **Connect an AI** at the top right. It opens with a request that any agent can carry out itself: send it, then start a new conversation. The other tabs have terminal commands and a settings file.

**Then just say it**: "make the sound of …", or "look at the sound I have open, it is too dull".

| Tool | What it does |
|---|---|
| `look` | the open sound: nodes, parameters, trigger times, measurements, a spectrogram, and your verdict |
| `change` | sets values such as `hit.contact_ms`, `hit.at_s`, `macro.name` or `seed`; if the engine refuses, nothing changes |
| `sounds`, `open` | list the sounds; open one in the page |
| `guide` | the design sheet format, the nodes and their parameters |
| `create` | makes a new sound, or the next version of one, from a design sheet; nothing is overwritten |

- The AI cannot hear. It goes by measurements and by what you say. Whether it sounds right is for you to decide.
- The page shows one sentence on why the AI changed something. Rest the pointer on it to see the values. Undo, or ⌘Z, takes the change back.
- If you and the AI change the sound at the same moment, yours stands, and the AI has to look again.
- What `change` does is not saved by itself: use Save project. `create` always keeps a new version.
- If the Studio is not at its usual address, set `SONOFORGE_STUDIO`. The commands under Connect an AI include it when it is needed.

## The box at the bottom

This is for when no AI conversation is open. Write a description and press Create, or open a version, write what is wrong and press Revise. Enter sends, Shift + Enter starts a new line.

It runs the Claude Code command line (`claude -p`) in the background, which has to be installed and signed in. A run takes about a minute and can be cancelled. It sees only the description, the last design sheet, the measurements and your remarks. Values you changed by hand do not carry over.

## The page

- **Language**: English by default; the switch is at the top right. Every text, preset description and parameter name comes from one table, `tools/studio/web/zh.js`. Write new text in English in the code and add a line of Chinese; the `python_i18n` test finds what is missing.
- **Introduction**: `/home.html`, behind the name at the top left. `tools/studio/home/build.py` renders its sounds.
- **Your verdict**: choose Yes, Almost or No for each version, and tick or write what is wrong. A connected AI reads it.
- Sounds made this way, and your verdicts, are kept on this computer in `described/`, outside the repository. Save project copies one to `projects/`.
- **Simple**: the sliders of a preset. The sound is rendered again as you move them and plays when you let go. Below each slider are the parameters it drives.
- **Advanced**: every parameter of every node. Nodes can be switched off. Parameters driven by a slider are read-only here, and those the engine refuses are marked.
- **Graph**: right-click or double-click the background to add a node there; drag from an output to an input to connect, or let go over nothing to add a node that is already connected. Right-click a node to duplicate, turn off or remove it. Select one to edit it and its trigger times on the right. Connections that cannot work are refused at once. Scroll to zoom, drag the background to pan.
- **Waveform and spectrum**: click the waveform to play from there.
- **Seed**: the same seed gives exactly the same sound; another seed gives a variant.
- **A / B**: two slots to compare. **Undo and redo** (⌘Z, ⇧⌘Z) cover every kind of edit.
- **Export** writes a 16-bit, 24-bit or 32-bit float WAV.
- **Autoplay** plays a sound after every change. **Loop** repeats it, and goes on with the new sound while you turn a value.
- **Keys**: space plays and stops, L switches the loop, R picks a random seed, A and B play the two slots.

## Comparing with recordings

These two pages need the reference recordings, which are not in the repository (see [reference/taira-komori](../reference/taira-komori/README.md)), and numpy and scipy.

- **Compare** (`/compare.html`) puts each calibrated preset beside its recording. Both are matched in loudness and play in step, so A, B or Tab switches between them without a break. It shows the similarity score, where the two differ, and plots of loudness, spectrum, brightness, attack and stereo width.
- **Listening test** (`/listen.html`) asks which of two sounds is synthetic (2AFC), or has you score how real each one seems (MUSHRA). All sounds are set to −23 LUFS. Results stay on this computer in `listening/results.jsonl`.

The server listens only on 127.0.0.1, refuses requests from other web sites, and runs the engine through `sonoforge render --json`.
