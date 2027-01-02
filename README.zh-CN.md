# SonoForge 声铸

[English](README.md) · 中文

**用一句话描述声音，AI 去调物理参数，引擎把它算出来。不用采样，每个环节都能改。**

**[在浏览器里试试](https://dodio12138.github.io/sonoforge/)**

![Studio 里的节点图：石头掉进深井](docs/images/graph.png)

<sub>往深井里丢一颗石头。磕井壁、入水、水花、水珠回落、井筒回响各是一个声源。</sub>

这里的声音是一张由物理量组成的节点图：物体多重、碰撞多快、接触几毫秒、余音几秒、离你几米。AI 能调，你也能调。同一张图加同一个种子，声音永远相同。

## 和你的 AI 一起用

支持 MCP 的 agent 都行，比如 Claude Code、Codex。电脑上要有 Python 3。

1. 把这段话发给你的 agent，只需要一次：

   ```text
   Add an MCP server named "sonoforge" for all my projects. Download https://dodio12138.github.io/sonoforge/mcp.py to ~/.sonoforge-mcp.py and register it as a stdio server that runs: python3 followed by the full path of that file. Then tell me to start a new conversation, open the SonoForge page and press Connect.
   ```

2. 新开一个对话，用 Chrome、Edge 或 Firefox 打开 [Studio](https://dodio12138.github.io/sonoforge/studio.html)。Safari 连不上。
3. 点“接入 AI”，再点“连接”。浏览器问是否允许网页访问你的电脑时，选允许。

然后直接说要什么：“做一个把水壶里的水倒进玻璃杯的声音”，或者“看看我现在打开的声音，太尖了”。改动会马上出现在网页里并播放，不满意就点“撤销”。[有哪些工具、怎么工作](docs/studio.zh-CN.md#接入-ai)

AI 听不到声音，它靠测量结果和你说的话来判断。

## 能做什么声音

61 个预设、31 种节点：敲击、掉落、打碎、刮擦、钟铃；滴水、倒水、溅水；风、枪声、雷；钟表、发动机、电机；纸、树叶、火；距离和房间。

**做不了**人声、动物叫声和乐器演奏，金属门轴的吱呀声也还没做对过。目前只有一个人评过：10 个只凭描述做的声音，第一版 3 个被评为“像”，改两次后 10 个都像。[更多结果](docs/building.zh-CN.md#像不像)

## 自己构建

需要 CMake ≥ 3.21、Ninja 和支持 C++20 的编译器。引擎没有第三方依赖。

```bash
cmake --preset release && cmake --build --preset release
```

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
python3 tools/studio/server.py
```

最后一条会在 <http://127.0.0.1:8765> 打开本机 Studio。

## 文档

- [Studio 和 AI 工具](docs/studio.zh-CN.md)
- [构建、命令行、网页版、测试和目录](docs/building.zh-CN.md)
- [描述生成](python/semantic/README.md) · [节点图格式](docs/soundgraph-schema.md) · [节点库](docs/dsp-node-contract.md) · [架构](docs/architecture.md) · [物理发声机制](docs/physics-synthesis.md) · [覆盖范围](docs/coverage.md) · [文献调研](reports/程序化音效发声机制调研.md)

## 许可证

[MIT](LICENSE)，© 2026 Lévy Flight Studio。仓库里没有第三方录音；部分预设和评分用录音做过对照，见 [presets/NOTICE.md](presets/NOTICE.md) 和[用到的录音](docs/building.zh-CN.md#用到的录音)。
