# 构建与开发

[English](building.md) · 中文

引擎需要 CMake ≥ 3.21、Ninja 和支持 C++20 的编译器，构建命令见 [README](../README.zh-CN.md#自己构建)。要在本机 Studio 里和 AI 一起调，还要装测量声音用的库：

```bash
python3 -m pip install -r python/requirements.txt
```

## 命令行

```bash
./build/release/sonoforge render presets/stone_in_well.sfgraph.json -o well.wav
```

```bash
./build/release/sonoforge variants presets/metal_sword_impact.sfgraph.json --count 100 --out-dir variants/
```

`sonoforge nodes` 列出所有节点和参数，`sonoforge validate` 检查一张图。

## 用脚本生成声音

`describe.py` 和 Studio 下方的输入框做同样的事，调用的是 [Claude Code](https://claude.com/claude-code) 命令行，需要先装好并登录，一次约一分钟。命令行真实用过；输入框目前只用假模型走通过。

```bash
python3 python/semantic/describe.py "把水壶里的水倒进玻璃杯，快满时停下" -o build/water
```

```bash
python3 python/semantic/describe.py --revise build/water "太糊，太闷"
```

## 网页版

介绍页和 Studio 也能做成纯静态网站，引擎编译成 WebAssembly，在访问者的浏览器里运行。预设、滑块、节点图、导出、浏览器内保存，以及通过 MCP 和 AI 一起调都能用；对照录音不行。需要 [Emscripten](dependencies.md)。

```bash
python3 tools/web/build.py
```

```bash
python3 -m http.server --bind 127.0.0.1 -d build/site
```

`node tools/web/check_design.mjs` 检查设计稿在浏览器里和在 Python 里得到同样的节点图和测量。`node tools/web/check.mjs` 用两种引擎渲染全部预设并逐样本比较：61 个里 57 个的差异至少比峰值低 140 dB；另外 4 个含粘滑摩擦，舍入误差会被放大，得到同一个声音的另一次演奏。

## 像不像

目前只有一位听者的小样本，不能当成普遍结论：

- 10 个只凭描述做的声音：第一版 3 个被评为“像”，改一次后 5 个，改两次后 10 个。
- 另外 7 句新描述，用现在的自动流程一次生成：5 个“像”。
- 3 个没过的声音按听者的话各改一次：2 个变成“像”，1 个还差一点。

已知的短板：金属门轴的吱呀声还没做对过。测试过程见[描述生成方案](describe-to-sound-plan.md)，对照真实录音的校准见[校准记录](calibration.md)。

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

## 其他文档

[依赖](dependencies.md) · [最初的设计文档](design/SonoForge_技术架构与SoundGraph_v0.1.md)。Faust 节点可选，默认关闭。

## 用到的录音

15 个预设的参数对照小森平的录音拟合，录音归原作者所有，见 [presets/NOTICE.md](../presets/NOTICE.md)。[ESC-50](https://github.com/karolpiczak/ESC-50) 数据集（CC BY-NC 3.0）只在本机用来评测。仓库里有评测得分，没有它的录音，也没有用它拟合的声音。
