# SonoForge 声铸

[English](README.md) · 中文

**用一句话描述声音，AI 去调物理参数，引擎把它算出来。不用采样，每个环节都能改。**

**[在浏览器里试试](https://dodio12138.github.io/sonoforge/)**

SonoForge 是一个程序化音效引擎。它把声音拆成有单位的量：物体多重、碰撞多快、接触几毫秒、余音几秒、离你几米。这些量组成一张节点图，AI 能调，你也能调。

![Studio 里的节点图：石头掉进深井](docs/images/graph.png)

<sub>“往十几米的深井里丢一颗石头，中途磕了一下井壁，过一会儿传上来咚的落水声。”磕井壁、入水、水花、水珠回落、井筒回响各是一个声源。</sub>

## 怎么工作

```text
一句描述 → AI 写设计稿 → 程序配平响度、生成节点图 → 引擎渲染并测量 → AI 自查 → 你来听
              ↑                                                          │
              └──────────────── “太闷，没有破碎感” ──────────────────────┘
```

- **AI 不直接生成音频。** 它只写一份简短的设计稿：发生了什么、几个声源、各自多响、什么时候响、在哪里听。
- **AI 听不到声音。** 它靠测量结果自查，最后由人的耳朵决定像不像。
- **结果可以复现。** 保存的是节点图（JSON），不是录音。同一张图加同一个种子，声音完全相同；换个种子就是一个新变体。

设计稿里的一个声源长这样：

```json
{"id": "wall", "node": "sf.physics.impact", "why": "石头磕到井壁", "level_db": -16, "at": [0.0],
 "params": {"velocity": 2, "contact_ms": 0.12, "hammer_mass": 0.2, "fundamental_hz": 1100, "base_t60": 0.03}}
```

## 快速开始

需要 CMake ≥ 3.21、Ninja 和支持 C++20 的编译器。引擎没有第三方依赖。

```bash
cmake --preset release
```

```bash
cmake --build --preset release
```

### 打开编辑界面

```bash
python3 tools/studio/server.py
```

浏览器打开 <http://127.0.0.1:8765>：选预设、拖滑块、连节点、换种子、导出 WAV。右上角可以切换中文和英文。介绍页在 <http://127.0.0.1:8765/home.html>。[完整说明](docs/studio.zh-CN.md)

![Studio 的简单模式](docs/images/studio.png)

### 和 AI 一起做声音

你平时用的 AI（Claude Code、Codex 等）通过 MCP 接进 Studio，和你共用网页上打开的那个声音。

1. 装好测量声音用的 Python 库，并让 Studio 开着：

   ```bash
   python3 -m pip install -r python/requirements.txt
   ```

2. 接入 AI。在本项目文件夹里，Claude Code 会自己找到服务，第一次问你是否允许 `sonoforge`。其他文件夹或其他 AI，点 Studio 右上角“接入 AI”，复制命令去运行。

3. 新开一个对话，直接说要什么：

   > 做一个声音：把水壶里的水倒进玻璃杯，快满时停下。

   > 看看我现在打开的声音，太尖了。

AI 能看到参数、测量结果、频谱图和你的评价。它一改，网页马上跟着变并播放，不满意就点“撤销”。新做的声音和新的一版都会另存，不覆盖旧的。SonoForge 不会另外启动模型，用的只是你这个对话自己的额度。[有哪些工具、怎么工作](docs/studio.zh-CN.md#接入-ai)

#### 没开 AI 对话时

Studio 下方的输入框也能做同样的事。它会在后台启动 [Claude Code](https://claude.com/claude-code) 命令行，需要先装好并登录，**每点一次“生成”或“修改”都单独计费**：实测约一分钟，按标价 0.15–1.2 美元，花到 1 美元就不再追加修改。写脚本时可以用：

```bash
python3 python/semantic/describe.py "把水壶里的水倒进玻璃杯，快满时停下" -o build/water
```

```bash
python3 python/semantic/describe.py --revise build/water "太糊，太闷"
```

### 构建网页版

介绍页和 Studio 也能做成纯静态网站，引擎编译成 WebAssembly，在访问者的浏览器里运行。预设、滑块、节点图、导出和浏览器内保存都能用；AI 生成和对照录音不行。需要 [Emscripten](docs/dependencies.md)。

```bash
python3 tools/web/build.py
```

```bash
python3 -m http.server --bind 127.0.0.1 -d build/site
```

`node tools/web/check.mjs` 用两种引擎渲染全部预设并逐样本比较：61 个里 57 个的差异至少比峰值低 140 dB；另外 4 个含粘滑摩擦，舍入误差会被放大，得到同一个声音的另一次演奏。

### 直接用命令行

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
./build/release/sonoforge variants presets/metal_sword_impact.sfgraph.json --count 100 --out-dir variants/
```

`sonoforge nodes` 列出所有节点和参数，`sonoforge validate` 检查一张图。

## 能做什么声音

现有 31 种节点、61 个预设。

| 类别 | 例子 |
|---|---|
| 固体 | 敲击、掉落弹跳、打碎、刮擦、滚动、钟铃 |
| 液体 | 滴水、倒水、溪流、溅水 |
| 气体 | 风、挥剑、吹瓶口、枪声、爆炸、雷 |
| 机器 | 钟表、缝纫机、发动机、电机、电流声 |
| 纹理和空间 | 纸、树叶、火；距离、房间、驶过 |

**做不了：** 人声、动物叫声、乐器演奏。每一类对应的物理依据见[覆盖范围](docs/coverage.md)。

## 现在到哪一步

| 部分 | 状态 |
|---|---|
| 引擎、节点图格式、命令行、离线渲染、实时播放 | 可用，有自动测试 |
| Studio 编辑界面 | 可用 |
| 通过 MCP 和 AI 一起做、改声音 | 可用，需要 Studio 在本机运行 |
| Studio 的输入框和 `describe.py` | 命令行真实用过；输入框目前只用假模型走通过 |
| [静态网页版](https://dodio12138.github.io/sonoforge/) | 已上线，不含 AI |
| Faust 节点 | 可选，默认关闭 |

**像不像？** 目前只有一位听者的小样本，不能当成普遍结论：

- 10 个只凭描述做的声音：第一版 3 个被评为“像”，改一次后 5 个，改两次后 10 个。
- 另外 7 句新描述，用现在的自动流程一次生成：5 个“像”。
- 3 个没过的声音按听者的话各改一次：2 个变成“像”，1 个还差一点。

已知的短板：金属门轴的吱呀声还没做对过。测试过程见[描述生成方案](docs/describe-to-sound-plan.md)，对照真实录音的校准见[校准记录](docs/calibration.md)。

## 目录

```text
engine/  dsp/           C++ 引擎和 DSP 节点
tools/cli/              sonoforge 命令行
tools/studio/           网页编辑界面
python/semantic/        描述 → 设计稿 → 节点图
python/optimization/    调音、测量、对照录音拟合
python/evaluation/      真实感评测
presets/  examples/     声音工程
tools/web/              静态网页版
tools/mcp/              让 AI 接入 Studio 的 MCP 服务
tests/                  C++ 和 Python 测试
```

运行测试：

```bash
ctest --preset release -j4
```

## 文档

- 入门：[Studio 界面](docs/studio.zh-CN.md) · [描述生成](python/semantic/README.md)
- 参考：[节点图格式](docs/soundgraph-schema.md) · [节点库](docs/dsp-node-contract.md) · [架构](docs/architecture.md) · [依赖](docs/dependencies.md)
- 原理：[物理发声机制](docs/physics-synthesis.md) · [覆盖范围](docs/coverage.md) · [文献调研](reports/程序化音效发声机制调研.md) · [最初的设计文档](docs/design/SonoForge_技术架构与SoundGraph_v0.1.md)

## 许可证

[MIT](LICENSE)，© 2026 Lévy Flight Studio。

仓库里没有第三方录音。15 个预设的参数对照小森平的录音拟合，录音归他所有，见 [presets/NOTICE.md](presets/NOTICE.md)。[ESC-50](https://github.com/karolpiczak/ESC-50) 数据集（CC BY-NC 3.0）只在本机用来评测。仓库里有评测得分，没有它的录音，也没有用它拟合的声音。
