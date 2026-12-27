# SonoForge 声铸

English · [中文](README.zh-CN.md)

**Describe a sound in a sentence. An AI sets the physical quantities, the engine computes it. No samples, and every part can be changed.**

**[Try it in the browser](https://dodio12138.github.io/sonoforge/)**

SonoForge is a procedural sound engine. It takes a sound apart into quantities with units: how heavy the object is, how fast it hits, how many milliseconds the two touch, how long it rings, how far away you stand. Together they form a node graph that an AI can adjust, and so can you.

![The node graph of a stone falling into a deep well](docs/images/graph.png)

<sub>"A stone dropped into a deep well: it knocks the wall on the way down, a moment later the splash comes up, and the shaft hums." The knock, the plunge, the spray, the drops falling back and the hum of the shaft are one source each.</sub>

## How it works

```text
a sentence → the AI writes a design sheet → levels are balanced, a graph is built → rendered and measured → the AI checks → you listen
                      ↑                                                                                                       │
                      └──────────────────────────── "too dull, nothing breaks" ───────────────────────────────────────────────┘
```

- **The AI does not generate audio.** It writes a short design sheet: what happens, which sources there are, how loud each is, when it sounds, and where it is heard.
- **The AI cannot hear.** It checks itself against measurements. A person's ear decides whether it sounds right.
- **Results are reproducible.** What is saved is the graph (JSON), not a recording. The same graph with the same seed gives exactly the same sound; another seed gives a variant.

One source in a design sheet:

```json
{"id": "wall", "node": "sf.physics.impact", "why": "the stone knocks the wall", "level_db": -16, "at": [0.0],
 "params": {"velocity": 2, "contact_ms": 0.12, "hammer_mass": 0.2, "fundamental_hz": 1100, "base_t60": 0.03}}
```

## Getting started

You need CMake 3.21 or later, Ninja and a C++20 compiler. The engine has no third-party dependencies.

```bash
cmake --preset release
```

```bash
cmake --build --preset release
```

### Open the Studio

```bash
python3 tools/studio/server.py
```

Then open <http://127.0.0.1:8765>: choose a preset, move sliders, connect nodes, change the seed, export a WAV. The page is in English and can be switched to Chinese. An introduction with sounds to play is at <http://127.0.0.1:8765/home.html>.

![The Studio in its simple mode](docs/images/studio.png)

### Work on sounds with an AI

Your own agent, such as Claude Code, Codex or anything else that speaks MCP, connects to the page. You both work on the sound that is open in it. Nothing has to be built:

1. Send this to your agent once. It downloads one small file and registers it; Python 3 is all it needs.

   ```text
   Add an MCP server named "sonoforge" for all my projects. Download https://dodio12138.github.io/sonoforge/mcp.py to ~/.sonoforge-mcp.py and register it as a stdio server that runs: python3 followed by the full path of that file. Then tell me to start a new conversation, open the SonoForge page and press Connect.
   ```

   If you would rather do it yourself, **Connect an AI** in the Studio has ready-made terminal commands.

2. Start a new conversation with your agent and open [the Studio in the browser](https://dodio12138.github.io/sonoforge/studio.html).
3. Press **Connect an AI**, then **Connect**. The browser may ask whether the page may reach your own computer; allow it. Chrome, Edge and Firefox can do this, Safari cannot.

Then say what you want:

> Make the sound of water poured from a jug into a glass, stopping when it is nearly full.

> Look at the sound I have open. It is too shrill.

The AI reads the parameters, the measurements, a spectrogram and your verdict. What it changes appears and plays in your page at once, and Undo takes it back. A new sound, or a new version of one, is kept beside the earlier ones. [The tools and how they behave](docs/studio.md#connect-an-ai)

The Studio on your own computer works the same way. It also needs the packages that measure sounds: `python3 -m pip install -r python/requirements.txt`. In this folder Claude Code finds the server by itself and asks once whether to allow `sonoforge`.

#### Without a conversation open

The box at the bottom of the Studio does the same job through the [Claude Code](https://claude.com/claude-code) command line, which has to be installed and signed in. Write a description and press Create, or say what is wrong and press Revise. A run takes about a minute. For scripts:

```bash
python3 python/semantic/describe.py "Water poured from a jug into a glass, stopping when it is nearly full" -o build/water
```

```bash
python3 python/semantic/describe.py --revise build/water "muddy, too dull"
```

### Build the web version

The introduction page and the Studio can also run as a plain static site, with the engine compiled to WebAssembly. Presets, sliders, the graph, export, saving in the browser and working with an AI over MCP all work there. Comparing with recordings does not. It needs [Emscripten](docs/dependencies.md).

```bash
python3 tools/web/build.py
```

```bash
python3 -m http.server --bind 127.0.0.1 -d build/site
```

`node tools/web/check_design.mjs` makes sure that design sheets give the same graphs and measurements in the browser as in Python. `node tools/web/check.mjs` renders every preset with both engines. 57 of 61 match to at least 140 dB below the peak. The other four contain stick-slip friction, where rounding differences grow into another take of the same sound.

### Use the command line

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
./build/release/sonoforge variants presets/metal_sword_impact.sfgraph.json --count 100 --out-dir variants/
```

`sonoforge nodes` lists every node and parameter; `sonoforge validate` checks a graph.

## What it can make

There are 31 kinds of node and 61 presets.

| | Examples |
|---|---|
| Solids | knocks, drops and bounces, breaking, scraping, rolling, bells |
| Liquids | drips, pouring, brooks, splashes |
| Air | wind, a sword swung, blowing across a bottle, gunshots, explosions, thunder |
| Machines | clocks, sewing machines, engines, motors, electrical hum |
| Texture and space | paper, leaves, fire; distance, rooms, passing by |

**It cannot make** voices, animals or musical performance. The physics behind each group is in [the coverage notes](docs/coverage.md).

## Where it stands

| | |
|---|---|
| Engine, graph format, command line, offline and real-time rendering | works, with automated tests |
| Studio | works |
| Making and revising sounds with an AI over MCP | works in the web version and in the local Studio |
| The box in the Studio, and `describe.py` | the command line has been used for real; the box only with a scripted model so far |
| [Static web version](https://dodio12138.github.io/sonoforge/) | online; an AI can connect to it |
| Faust nodes | optional, off by default |

**Does it sound right?** So far there is one listener and a small sample, so do not read these as general results:

- Ten sounds made from descriptions alone: 3 were accepted as first made, 5 after one revision, 10 after two.
- Seven new descriptions, one automatic attempt each: 5 accepted.
- Three rejected sounds, each revised once from the listener's words: 2 accepted, 1 almost.

A known weakness: the creak of a metal hinge has never come out right. The tests are described in [the plan](docs/describe-to-sound-plan.md), and the calibration against recordings in [the calibration notes](docs/calibration.md).

## Layout

```text
engine/  dsp/           the C++ engine and its DSP nodes
tools/cli/              the sonoforge command line
tools/studio/           the web Studio and its introduction page
tools/web/              the static web version
tools/mcp/              the MCP server that lets an AI work in the Studio
python/semantic/        description → design sheet → graph
python/optimization/    tuning, measuring, fitting to recordings
python/evaluation/      realism benchmarks
presets/  examples/     sounds
tests/                  C++ and Python tests
```

Run the tests:

```bash
ctest --preset release -j4
```

## Documentation

- Start: [the Studio and its AI tools](docs/studio.md)

The rest is in Chinese:

- [Sounds from a description](python/semantic/README.md)
- Reference: [graph format](docs/soundgraph-schema.md) · [nodes](docs/dsp-node-contract.md) · [architecture](docs/architecture.md) · [dependencies](docs/dependencies.md)
- Background: [physical mechanisms](docs/physics-synthesis.md) · [coverage](docs/coverage.md) · [literature review](reports/程序化音效发声机制调研.md) · [original design](docs/design/SonoForge_技术架构与SoundGraph_v0.1.md)

## License

[MIT](LICENSE), © 2026 Lévy Flight Studio.

There are no third-party recordings here. 15 presets were fitted to recordings by Taira Komori, which belong to him: see [presets/NOTICE.md](presets/NOTICE.md). The [ESC-50](https://github.com/karolpiczak/ESC-50) dataset (CC BY-NC 3.0) was used to evaluate results on our own computer. The repository holds those scores, but not its audio or any sound fitted to it.
