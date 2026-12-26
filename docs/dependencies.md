# 依赖与许可证审查清单

> 本文是审查清单，不是法律意见。发布前需按实际固定的版本逐项确认。

## 构建与运行时（当前）

| 依赖 | 用途 | 是否必需 | 许可证（需按版本确认） | 状态 |
|---|---|---|---|---|
| C++20 标准库 | 全部 | 是 | 随工具链 | — |
| CMake ≥ 3.21 / Ninja | 构建 | 构建期 | BSD-3 / Apache-2.0 | 仅构建工具，不随产品分发 |
| Python 3 + `jsonschema` | Schema 测试 | 否（缺失时跳过） | MIT | 仅测试 |
| Python 3 + `numpy` | `python/evaluation/analyze_wav.py` | 否 | BSD-3 | 离线工具 |

核心引擎**没有第三方 C++ 依赖**：JSON 解析与 WAV 写入为项目自有代码。

## 可选：Faust（`SONOFORGE_WITH_FAUST=ON`）

| 项 | 说明 |
|---|---|
| 已验证版本 | **Faust 2.88.0**（仅 C++ 后端） |
| 安装（推荐，几分钟） | 源码编译 C++-only 编译器，见下方命令；CMake 会自动在 `~/.local/opt/faust/bin` 查找 |
| 安装（其他） | Ubuntu `apt install faust`；Apple Silicon 可用 `brew install faust`。Intel Mac 上 Homebrew 无预编译包，会从源码编译 LLVM 等依赖（数小时），不推荐 |
| 用法 | 仅构建期调用 `faust` 编译器，不在运行时 JIT |
| 许可证要点 | Faust 编译器本身为 GPL 系列；Faust 文档声明生成代码的许可证由用户 `.dsp` 源和所用架构文件决定。本项目使用自写架构文件 `dsp/faust/sonoforge_arch.cpp` 与自写基类，**不包含** Faust 标准架构头文件。`stdfaust.lib` 中各库函数有各自的许可证声明（多为 LGPL/MIT/STK 类），生成代码会内联这些实现，需按所用函数（`fi.*`、`no.*`、`ba.*`、`si.*`）逐一核对。 |
| 待办 | 对 `stdfaust.lib` 引用函数（`ba.impulsify`、`ba.countup`、`ba.take`、`fi.tf2`、`fi.resonlp`、`no.noise`、`si.smoo`）逐一列出许可证 |

源码编译 C++-only Faust（不需要 LLVM）：

```bash
git clone --depth 1 --branch 2.88.0 --recurse-submodules --shallow-submodules https://github.com/grame-cncm/faust.git ~/.local/src/faust
```

```bash
cd ~/.local/src/faust && cmake -S build -B build/sf-cpponly -G Ninja -C build/backends/light.cmake -DCMAKE_BUILD_TYPE=Release -DINCLUDE_OSC=OFF -DINCLUDE_HTTP=OFF -DINCLUDE_EMCC=OFF -DINCLUDE_WASM_GLUE=OFF -DWASM_BACKEND=OFF -DCMAKE_INSTALL_PREFIX=$HOME/.local/opt/faust && cmake --build build/sf-cpponly && cmake --install build/sf-cpponly
```

## 可选：网页版（`tools/web`）

用 Emscripten（已验证 7.0.5，MIT / NCSA 许可证）把命令行程序编译成 WebAssembly，只在构建时需要，下载约 275 MB，解压后占 1.6 GB：

```bash
git clone --depth 1 https://github.com/emscripten-core/emsdk.git ~/.local/opt/emsdk && ~/.local/opt/emsdk/emsdk install 7.0.5 && ~/.local/opt/emsdk/emsdk activate 7.0.5
```

## 计划中（未引入）

| 依赖 | 阶段 | 注意 |
|---|---|---|
| PyTorch / DDSP | V0.6 | BSD / Apache-2.0；模型权重许可证另行审查 |
| FLAC 编码（libFLAC 等） | 视需要 | BSD-3 |
| LLM API / 本地模型 | V0.5 | 服务条款与权重许可证 |
