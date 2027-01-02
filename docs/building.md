# Building and development

English · [中文](building.zh-CN.md)

The engine needs CMake 3.21 or later, Ninja and a C++20 compiler. Build it with the commands in [the README](../README.md#build-it-yourself). To work on sounds with an AI in the local Studio, also install the packages that measure sounds:

```bash
python3 -m pip install -r python/requirements.txt
```

## Command line

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
./build/release/sonoforge variants presets/metal_sword_impact.sfgraph.json --count 100 --out-dir variants/
```

`sonoforge nodes` lists every node and parameter; `sonoforge validate` checks a graph.

## Sounds from a script

`describe.py` does what the box at the bottom of the Studio does, through the [Claude Code](https://claude.com/claude-code) command line, which has to be installed and signed in. A run takes about a minute. The command line has been used for real; the box only with a scripted model so far.

```bash
python3 python/semantic/describe.py "Water poured from a jug into a glass, stopping when it is nearly full" -o build/water
```

```bash
python3 python/semantic/describe.py --revise build/water "muddy, too dull"
```

## Web version

The introduction page and the Studio can also run as a plain static site, with the engine compiled to WebAssembly. Presets, sliders, the graph, export, saving in the browser and working with an AI over MCP all work there. Comparing with recordings does not. It needs [Emscripten](dependencies.md).

```bash
python3 tools/web/build.py
```

```bash
python3 -m http.server --bind 127.0.0.1 -d build/site
```

`node tools/web/check_design.mjs` makes sure that design sheets give the same graphs and measurements in the browser as in Python. `node tools/web/check.mjs` renders every preset with both engines. 57 of 61 match to at least 140 dB below the peak. The other four contain stick-slip friction, where rounding differences grow into another take of the same sound.

## Does it sound right?

So far there is one listener and a small sample, so do not read these as general results:

- Ten sounds made from descriptions alone: 3 were accepted as first made, 5 after one revision, 10 after two.
- Seven new descriptions, one automatic attempt each: 5 accepted.
- Three rejected sounds, each revised once from the listener's words: 2 accepted, 1 almost.

A known weakness: the creak of a metal hinge has never come out right. The tests are described in [the plan](describe-to-sound-plan.md), and the calibration against recordings in [the calibration notes](calibration.md).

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

## Other documents

In Chinese: [dependencies](dependencies.md) · [original design](design/SonoForge_技术架构与SoundGraph_v0.1.md). Faust nodes are optional and off by default.

## Recordings used

15 presets were fitted to recordings by Taira Komori, which remain the property of their author: see [presets/NOTICE.md](../presets/NOTICE.md). The [ESC-50](https://github.com/karolpiczak/ESC-50) dataset (CC BY-NC 3.0) was used to evaluate results on our own computer. The repository holds those scores, but not its audio or any sound fitted to it.
