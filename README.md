# SonoForge 声铸

English · [中文](README.zh-CN.md)

**Describe a sound in a sentence. An AI sets the physical quantities, the engine computes it. No samples, and every part can be changed.**

**[Try it in the browser](https://dodio12138.github.io/sonoforge/)**

![The node graph of a stone falling into a deep well](docs/images/graph.png)

<sub>A stone dropped into a deep well. The knock on the wall, the plunge, the spray, the drops falling back and the hum of the shaft are one source each.</sub>

A sound here is a graph of quantities with units: how heavy the object is, how fast it hits, how many milliseconds the two touch, how long it rings, how far away you stand. An AI can adjust them, and so can you. The same graph with the same seed always gives the same sound.

## Use it with your AI

Any agent that speaks MCP will do, such as Claude Code or Codex. It needs Python 3.

1. Send this to your agent once:

   ```text
   Add an MCP server named "sonoforge" for all my projects. Download https://dodio12138.github.io/sonoforge/mcp.py to ~/.sonoforge-mcp.py and register it as a stdio server that runs: python3 followed by the full path of that file. Then tell me to start a new conversation, open the SonoForge page and press Connect.
   ```

2. Start a new conversation and open [the Studio](https://dodio12138.github.io/sonoforge/studio.html) in Chrome, Edge or Firefox; Safari cannot connect.
3. Press **Connect an AI**, then **Connect**, and allow the page to reach your own computer if the browser asks.

Then say what you want: "Make the sound of water poured from a jug into a glass", or "Look at the sound I have open. It is too shrill." Changes appear and play in your page, and Undo takes them back. [The tools and how they behave](docs/studio.md#connect-an-ai)

The AI cannot hear. It goes by measurements and by what you tell it.

## What it can make

61 presets and 31 kinds of node: knocks, drops, breaking, scraping, bells; drips, pouring, splashes; wind, gunshots, thunder; clocks, engines, motors; paper, leaves, fire; distance and rooms.

**It cannot make** voices, animals or musical performance, and the creak of a metal hinge has never come out right. So far one person has judged the results: of ten sounds made from descriptions alone, 3 were accepted as first made and all 10 after two revisions. [More on the results](docs/building.md#does-it-sound-right)

## Build it yourself

You need CMake 3.21 or later, Ninja and a C++20 compiler. The engine has no third-party dependencies.

```bash
cmake --preset release && cmake --build --preset release
```

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
python3 tools/studio/server.py
```

The last one serves the Studio at <http://127.0.0.1:8765>.

## Documentation

- [The Studio and its AI tools](docs/studio.md)
- [Building, command line, web version, tests and repository layout](docs/building.md)
- In Chinese: [sounds from a description](python/semantic/README.md) · [graph format](docs/soundgraph-schema.md) · [nodes](docs/dsp-node-contract.md) · [architecture](docs/architecture.md) · [the physics](docs/physics-synthesis.md) · [coverage](docs/coverage.md) · [literature review](reports/程序化音效发声机制调研.md)

## License

[MIT](LICENSE), © 2026 Lévy Flight Studio. There are no third-party recordings here; some presets and scores were made with the help of recordings, see [presets/NOTICE.md](presets/NOTICE.md) and [the evaluation data](docs/building.md#recordings-used).
