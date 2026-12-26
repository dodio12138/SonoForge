# SonoForge（声铸）：技术架构、Sound Graph v0.1 与开发计划

> 文档版本：0.2（架构与接口设计草案）  
> 项目名称：**SonoForge（声铸）**  
> 项目副标题：**AI-Assisted Parametric Sound Synthesis**  
> 建议仓库名：`sonoforge`  
> 日期：2026-11-22  
> 状态：方案设计，尚未实现或完成性能验证

## 1. 项目目标

SonoForge（声铸）旨在构建一个**程序化、参数化、可编辑、可复现**的音效生成系统。用户可以通过语义描述、可视化参数与节点图构建声音，并保存可编辑工程，而不只是得到不可逆的 WAV 文件。

主要能力：

1. 以可组合的 DSP 节点实现冲击、摩擦、振动、气流、周期运动与复合事件。
2. 同一个声音工程可保存、重新加载、编辑、随机变体生成和离线导出。
3. 提供语义参数（材质、尺寸感、撞击力度）与低层 DSP 参数（模态频率、衰减、滤波器系数）的分层控制。
4. 支持未来通过 LLM 生成节点图、解释编辑意图，以及通过参考音频反向拟合参数。
5. 预留 Godot 游戏运行时集成接口，优先保证核心 DSP 与 UI 解耦。

**非目标（V0.1）**：不实现通用的真实物理声学仿真、不要求每个声音都物理准确、不在实时音频线程运行 LLM、不承诺从文本准确恢复真实材料参数。

## 2. 技术选型

| 层次 | 选型 | 用途 | 约束 |
|---|---|---|---|
| DSP 语言/编译 | **Faust** | 定义振荡器、滤波器、共振器等合成模块 | Faust 不是直接可用的动态节点图编辑器 |
| 核心运行时 | **C++20** | 图编排、缓存、参数更新、事件调度、离线/实时处理 | 音频线程避免阻塞及不确定性操作 |
| 编辑器 | **Godot 4** | 节点图、参数面板、波形/频谱、工程管理 | 通过稳定接口调用 C++ 核心 |
| 原生桥接 | **GDExtension** | 将 C++ 引擎接入 Godot | 不将整个系统绑定到第三方桥接项目 |
| AI/离线分析 | **Python + PyTorch** | LLM 语义解析、数据合成、参数拟合与评价 | 不依赖 Python 承担实时 DSP |
| 工程格式 | **JSON + WAV/FLAC** | 配置、版本信息、音频交付 | 定义模式并做版本迁移 |
| 测试 | CTest + Python 测试脚本 | DSP 一致性、数值稳定性、功能和性能测试 | 保持跨平台可复现 |

### 2.1 选型理由

- Faust 提供专业 DSP 描述和可编译实现，适合作为处理器级别的实现手段。
- C++ 维护动态声音图而不是把整个图固定在一个 Faust 程序中，避免动态重连受限。
- Godot 只承担界面与游戏集成，使核心引擎可以无界面使用。
- Python 负责对实时性不敏感的 AI 和优化任务；真实时间要求的路径保持原生。

> 授权注意：开发前需审核 Faust、依赖库、Godot 扩展及用于发布的模型权重许可证；尤其对拟采用的第三方扩展逐一确认版本和维护状态。

## 3. 总体架构

```text
用户文字 / 手动参数 / 参考录音
              │
              ▼
      语义层（可选 LLM）
      ├─ 意图解析
      ├─ 模型类型选择
      └─ 有约束的参数/节点图生成
              │
              ▼
      Sound Graph 工程格式
      ├─ Node / Port / Edge
      ├─ Parameter / Automation
      ├─ Event / Timeline
      └─ Seed / Version / Assets
              │
              ▼
        C++ Audio Runtime
      ├─ 图校验与拓扑排序
      ├─ 渲染计划与 Buffer Pool
      ├─ 参数平滑/事件调度
      └─ DSP 节点封装
            ├─ Faust DSP
            ├─ 原生 C++ DSP
            └─ 未来可选其他后端
              │
      ┌───────┴────────┐
      ▼                ▼
 离线 WAV/FLAC      Godot 实时预览
      │                │
      └───────┬────────┘
              ▼
       听觉评价/参数反演（后续）
```

### 3.1 模块职责

- **Sound Graph**：描述声音如何连接和产生，不包含 GUI 的瞬时状态。
- **Audio Runtime**：执行图，不理解“厚重”“金属”一类语言语义。
- **Semantic Mapping**：把高层描述映射成有边界和先验的模型参数。
- **Editor**：编辑图、自动化曲线、预设及声音资产；不拥有合成算法。
- **AI Service**：生成和优化声明式配置；不能直接绕过验证修改实时运行时。

## 4. 声音建模范式

### 4.1 六类基础声音机制

| 机制 | 基本构成 | 示例 |
|---|---|---|
| 冲击 Impact | 瞬态激励 + 物体共振 + 接触噪声 | 金属碰撞、木槌敲击、落石 |
| 摩擦 Friction | 接触激励 + 随机/黏滑过程 + 频谱塑形 | 磨刀、拖擦、车轮 |
| 振动 Vibration | 振荡、模态或延迟线/波导模型 | 弦、鼓、铃 |
| 气流 Flow | 宽带噪声 + 时变滤波与调制 | 风、呼啸、火焰 |
| 周期运动 Motion | 周期事件 + 随机扰动 + 状态控制 | 齿轮、机械运转 |
| 复合事件 Composite | 多声源 + 时序规则 + 空间关系 | 马匹行走、战场、集市 |

材料、动作、场景不是固定的一一对应 DSP 模块；它们控制或组合不同声音机制。

### 4.2 冲击模型的第一版

```text
Impact Exciter ─┬─ Modal Resonator ─┐
                └─ Noise → Filter ───┼─ Mixer → Output
                             Envelope┘
```

模态响应可采用：

\[
h(t)=\sum_{k=1}^{N} A_k e^{-t/\tau_k}\sin(2\pi f_k t+\phi_k)
\]

实际输出可表示为 `y(t) = (e * h)(t) + n(t)`，其中 `e` 为激励、`h` 为响应、`n` 为附加噪声。需要控制输出幅度、防止削波，并设置高频采样稳定性约束。

物体大小感、接触硬度、能量、阻尼等可作为宏参数。**归一化语义参数不是严格的物理量**；如果未来使用真实密度、杨氏模量、质量等参数，应另设有单位、经过标定的物理模型。

## 5. Sound Graph v0.1 规范

### 5.1 节点

每个节点包含：

- `id`：工程内唯一且稳定。
- `type`：稳定的节点类型标识。
- `version`：节点模式版本。
- `params`：结构化参数值。
- `inputs`/`outputs`：端口声明由节点注册表定义。
- `ui`：仅编辑器可用的位置等信息；不影响 DSP 结果。

端口至少区别 **audio**、**control** 和 **event**；连接前检查数据类型、通道数及采样率语义。

### 5.2 参数元数据

每个参数定义 `id`、数据类型、单位、默认值、最小/最大值、映射曲线、是否可自动化及版本。

建议范围：

- `float`：连续参数；可选线性、对数映射。
- `int`：离散数量，如共振模态个数。
- `enum`：算法或模式选择。
- `bool`：开关。
- `seed`：可复现随机源。

参数更新应支持平滑，避免音量/频率突变产生点击声。需要区分可音频速率更新、可块速率更新及必须重新编译图的参数。

### 5.3 声音工程 JSON 示例

```json
{
  "format": "procedural-audio.soundgraph",
  "schema_version": "0.1.0",
  "engine_version": "0.1.0",
  "name": "metal_sword_impact",
  "sample_rate": 48000,
  "channels": 2,
  "seed": 12345,
  "macros": {
    "impact_energy": 0.7,
    "object_size": 0.8,
    "contact_hardness": 0.9,
    "damping": 0.2
  },
  "nodes": [
    {
      "id": "exciter_1",
      "type": "impact_exciter",
      "version": 1,
      "params": { "duration_ms": 8.0 }
    },
    {
      "id": "resonator_1",
      "type": "modal_resonator",
      "version": 1,
      "params": { "base_frequency_hz": 420.0, "mode_count": 8 }
    },
    {
      "id": "output_1",
      "type": "audio_output",
      "version": 1,
      "params": {}
    }
  ],
  "connections": [
    { "from": ["exciter_1", "audio_out"], "to": ["resonator_1", "excitation_in"] },
    { "from": ["resonator_1", "audio_out"], "to": ["output_1", "audio_in"] }
  ]
}
```

**注意**：这是拟定的项目格式，不是 Faust/Godot 的现成 JSON 规范。`macros` 到节点参数的映射应单独定义并带版本；否则宏参数改变后不保证能影响播放结果。

### 5.4 图校验与调度

1. 加载 JSON，验证 schema 和版本。
2. 通过节点注册表解析类型与参数，并校验端口连线。
3. 对无反馈部分进行拓扑排序。
4. 反馈连接必须通过显式的非零延迟机制，禁止无延迟代数环。
5. 在非音频线程构建执行计划与缓冲区分配。
6. 将已就绪计划安全发布给音频线程，避免音频线程分配内存或阻塞。

## 6. C++ 核心接口草案

```cpp
struct ProcessContext {
    double sample_rate;
    uint32_t frame_count;
    uint64_t absolute_frame;
};

class AudioNode {
public:
    virtual ~AudioNode() = default;
    virtual void prepare(double sample_rate, uint32_t max_block_size) = 0;
    virtual void reset() noexcept = 0;
    // 输入、输出缓冲区和参数事件由运行时预先分配/准备。
    virtual void process(const ProcessContext& ctx) noexcept = 0;
};

class AudioGraph {
public:
    bool load_and_validate(const std::string& path);
    bool compile_execution_plan(); // 非实时线程执行
    void render_offline(const std::string& output_path);
};
```

上述接口仅说明职责边界，正式实现需要进一步确定缓冲区视图、通道布局、参数事件队列、错误处理与线程同步模型。**不应在 `process()` 中访问文件、执行动态编译或调用 Python。**

## 7. Faust 集成策略

1. 每个稳定 DSP 处理器使用独立 `.dsp` 源文件。
2. 构建流程把 Faust 程序编译为 C++ DSP 类，再用 C++ 适配器接入节点注册表。
3. 参数元数据可以由 Faust UI 声明辅助提取，但最终以项目注册表和版本规则为准。
4. V0.1 使用**构建时编译**，不要求 Godot 内部动态编译 Faust。
5. 允许后续使用原生 C++ DSP 节点，避免框架锁定。

第三方 Faust–Godot 扩展可以用于调研与验证，但核心工程接口不依赖特定第三方扩展。

## 8. 编辑器设计

Godot 4 编辑器分两种视图，共享同一个声音工程：

- **简单模式**：材质、尺寸感、撞击力度、阻尼、清脆度等语义宏参数。
- **高级模式**：DSP 节点图、具体模态、滤波器、调制器、时间曲线与输出路由。

基础界面：项目浏览器、节点画布、参数 Inspector、时间线、播放/停止、波形及频谱视图、A/B 比较、随机变体、导出按钮。

## 9. AI 层（第二阶段及以后）

### 9.1 LLM 的职责

输入：`沉重的铁剑撞击空心盾牌，保留明亮的金属尾音`。

输出：受 JSON Schema 约束的声音类型、节点模板选择、语义宏参数、参数范围与编辑意图。输出必须经过图校验、数值范围裁剪/拒绝和试听，而不是直接执行任意生成代码。

### 9.2 参数反演

使用合成器自动产生 `(参数 θ, 音频 x)` 数据集，训练音频到初始参数的预测器，并用声音相似度进一步细化。参考音频可以使用多分辨率 STFT、响度包络、瞬态特征和感知嵌入。对于离散拓扑选择和不可微处理器，可采用黑箱/混合优化；可微 DSP 仅用于合适的子模块。

注意存在不可辨识性：多个参数组合可产生非常接近的声音，因此输出是合理候选而非唯一真实物理解释。

## 10. 实时性与工程约束

| 项目 | 初始选择 |
|---|---|
| 默认采样率 | 48 kHz；引擎需支持其他值 |
| 内部样本格式 | 32-bit float |
| 默认处理块 | 256 帧；不依赖固定块大小 |
| 声音复现 | 显式随机种子、版本、参数与资产引用 |
| 实时线程 | 不分配、不等待锁、不做磁盘 I/O、不调用 Python/LLM |
| 图修改 | 在工作线程构建新执行计划，安全切换 |
| 输出保护 | 测试峰值、削波、NaN/Inf 和异常静音 |
| 可移植性 | 核心不依赖 Godot UI 或 Python 环境 |

除可复现测试外，还应区分跨平台数值容差与严格逐位一致性；浮点运算、随机实现和编译器优化可能导致不同平台上的细小差异。

## 11. 建议目录结构

```text
procedural-audio-studio/
├── CMakeLists.txt
├── README.md
├── docs/
│   ├── architecture.md
│   ├── soundgraph-schema.md
│   └── dsp-node-contract.md
├── engine/
│   ├── include/pas/
│   ├── src/graph/
│   ├── src/runtime/
│   ├── src/parameters/
│   └── src/io/
├── dsp/
│   ├── faust/
│   │   ├── impact_exciter.dsp
│   │   ├── modal_resonator.dsp
│   │   ├── noise.dsp
│   │   └── filters.dsp
│   └── native/
├── integrations/
│   └── godot/
├── editor/
│   └── godot-project/
├── python/
│   ├── semantic/
│   ├── evaluation/
│   └── optimization/
├── schemas/
│   └── soundgraph-v0.1.schema.json
├── presets/
├── tests/
└── examples/
```

## 12. 迭代路线

| 版本 | 核心交付物 | 验收标准 |
|---|---|---|
| V0.1 | Faust DSP + C++ 离线渲染 | 生成金属碰撞 WAV，参数变化可听、结果可复现 |
| V0.2 | Sound Graph 节点图运行时 | JSON 加载、连线验证、节点调度和错误报告 |
| V0.3 | 冲击声音模型预设 | 金属、木材、石材等不同风格可连续编辑 |
| V0.4 | Godot 参数编辑器 | 试听、参数保存/加载、波形、WAV 导出 |
| V0.5 | LLM 参数与拓扑控制 | 文字生成通过 schema 验证的可编辑工程 |
| V0.6 | 参考音频参数拟合 | 能从录音恢复可用候选参数并评价相似度 |
| V1.0 | 多类合成与游戏集成 | 复合事件、实时触发与 Godot 运行时使用 |

### V0.1 任务清单

- [ ] 固定依赖版本与许可证审查
- [ ] 创建 CMake + C++20 工程与基础 CI
- [ ] 建立 Faust 编译链与测试处理器
- [ ] 实现 `impact_exciter`、`modal_resonator`、`noise` 与 `envelope`
- [ ] 在 C++ 中封装参数、处理块和 WAV 输出
- [ ] 定义第一版 Sound Graph JSON Schema
- [ ] 制作三组金属碰撞预设与可重复渲染测试
- [ ] 编写振幅/频谱/性能回归测试

## 13. 关键架构决策

1. **从第一天使用 Faust + C++20 原生 DSP**，不把 Python 数组代码作为最终运行时。
2. **Sound Graph 是系统中的中心资产**，音频 WAV 是其渲染产物。
3. **音频事件与声音发生器分离**：例如马匹行走是触地事件的序列，单次马蹄触地才是声学源事件。
4. **语义层与 DSP 层解耦**，让 LLM 可以更换但声音工程不失效。
5. **V0.1 先解决可编辑、可复现的冲击音效**，随后再扩展到摩擦、气流、复合环境与音频反向拟合。

## 14. 参考入口

- Faust 官方网站：https://faust.grame.fr/
- Faust 文档：https://faustdoc.grame.fr/
- Godot 官方文档：https://docs.godotengine.org/
- Godot GDExtension 文档：https://docs.godotengine.org/en/stable/tutorials/scripting/gdextension/
- PyTorch：https://pytorch.org/
- Magenta DDSP：https://github.com/magenta/ddsp

> 本文为工程技术方案，不代表第三方项目接口、兼容性与商业许可证已完成逐项验证。实施前应固定实际版本并执行最小集成测试。


---

## 10. Sound Graph v0.1 正式设计约定

本章将前述概念草案收敛为可供实施的**第一版内部协议**。所有类型名、字段和接口均为 SonoForge 的拟议规范，不代表 Faust 或 Godot 已实现这些 API。

### 10.1 格式与版本策略

- `format` 固定为 `sonoforge.soundgraph`。
- `schema_version` 使用 `MAJOR.MINOR.PATCH`。0.1.x 修订只修复错误或增加向后兼容的可选字段；不兼容变更提升次版本并提供迁移器。
- `engine_min_version` 用于检查工程所需的最低引擎版本，避免把工程与当前软件版本错误地绑定。
- 节点 `type` 采用带域的稳定标识，如 `sf.excitation.impact`、`sf.resonator.modal`、`sf.utility.mix`、`sf.io.output`。
- 节点类型自己的 `node_version` 独立于文件格式版本。
- `ui` 和 `metadata` 不参与音频渲染结果；其余字段变更可能影响声音。
- 使用 UTF-8 JSON；时间统一按**样本帧**标记，音频单位用 SI 或明确的后缀（`hz`、`ms`、`db`）。
- 同一套引擎、版本、采样率、图和种子应产生可复现结果；**不保证不同 CPU、编译器及不同 DSP 后端逐位相同**。

### 10.2 顶层工程字段

| 字段 | 类型 | 必填 | 用途 |
|---|---|---|---|
| `format` | string | 是 | 固定格式标识 |
| `schema_version` | string | 是 | 工程协议版本 |
| `engine_min_version` | string | 是 | 最低兼容引擎版本 |
| `project_id` | string | 是 | 稳定工程标识 |
| `name` | string | 是 | 工程名称 |
| `audio` | object | 是 | 采样率、主输出声道、默认块大小 |
| `seed` | integer | 是 | 全局随机基种子 |
| `nodes` | array | 是 | 节点实例 |
| `connections` | array | 是 | 音频/控制连线 |
| `macros` | object | 否 | 向用户暴露的高层参数定义和值 |
| `bindings` | array | 否 | 宏参数到节点参数的映射 |
| `automation` | array | 否 | 时间自动化轨道 |
| `events` | array | 否 | 触发、停机和其他离散事件 |
| `assets` | array | 否 | 外部音频等资源引用 |
| `metadata`, `ui` | object | 否 | 非声音数据 |

### 10.3 节点对象约定

```json
{
  "id": "resonator_1",
  "type": "sf.resonator.modal",
  "node_version": 1,
  "enabled": true,
  "parameters": {
    "fundamental_hz": 420.0,
    "decay_s": 0.75,
    "mode_count": 8,
    "wet": 1.0
  },
  "ui": { "x": 420, "y": 120 }
}
```

节点的端口**不在每个实例里重复存储**，而由 `NodeRegistry` 提供 `NodeDescriptor` 声明。这可避免同一节点的端口声明与实际 DSP 实现不一致。插件缺失时保留原始 JSON 并明确报告不可渲染，不能静默删除节点。

### 10.4 端口与连接类型

| 类型 | 数据语义 | 典型用途 |
|---|---|---|
| `audio` | 逐样本 `float32` 音频流，显式通道数 | 激励、混音、音频输出 |
| `control` | 控制速率标量或块级控制量 | LFO、动态截止频率 |
| `event` | 带时间戳的离散事件 | 撞击、音符、触发/停止 |

**V0.1 连接限制：**

1. 每个音频端口明确单声道或双声道；不进行隐式声道转换。
2. `audio -> audio` 与 `control -> control` 可连接；其他跨类型连接需显式转换节点。
3. 多个音频源连接到同一输入时，除非该端口声明 `multi_input=true`，否则拒绝；建议用 `sf.utility.mix` 显式混音。
4. 事件不是音频缓冲区，`event` 端口不使用音频拓扑排序规则直接处理。
5. 单向无环音频图优先；反馈必须包含**至少一个样本延迟**且由专门的反馈子图调度支持。V0.1 的 MVP 可直接拒绝所有反馈连接。
6. 端口标识符如 `audio_out`、`excitation_in` 固定且版本化；连接端点按 `node_id` + `port_id` 精确引用。

### 10.5 具体示例：可编辑金属撞击图

下面的 JSON 是规范示例；各节点的默认参数和端口须由后续注册表实现。示例同时定义 `impact_energy` 宏的实际绑定，因此改变这个宏会改变撞击激励增益。

```json
{
  "format": "sonoforge.soundgraph",
  "schema_version": "0.1.0",
  "engine_min_version": "0.1.0",
  "project_id": "example-metal-impact-001",
  "name": "metal_sword_impact",
  "audio": {
    "sample_rate": 48000,
    "output_channels": 2,
    "max_block_frames": 256
  },
  "seed": 12345,
  "nodes": [
    {
      "id": "impact",
      "type": "sf.excitation.impact",
      "node_version": 1,
      "enabled": true,
      "parameters": {"contact_ms": 8.0, "energy": 0.7, "brightness": 0.85}
    },
    {
      "id": "resonator",
      "type": "sf.resonator.modal",
      "node_version": 1,
      "enabled": true,
      "parameters": {
        "fundamental_hz": 420.0,
        "decay_s": 0.75,
        "mode_count": 8,
        "wet": 1.0
      }
    },
    {
      "id": "stereo",
      "type": "sf.utility.mono_to_stereo",
      "node_version": 1,
      "enabled": true,
      "parameters": {"pan": 0.0}
    },
    {
      "id": "out",
      "type": "sf.io.output",
      "node_version": 1,
      "enabled": true,
      "parameters": {}
    }
  ],
  "connections": [
    {"from": {"node": "impact", "port": "audio_out"},
     "to": {"node": "resonator", "port": "excitation_in"}},
    {"from": {"node": "resonator", "port": "audio_out"},
     "to": {"node": "stereo", "port": "audio_in"}},
    {"from": {"node": "stereo", "port": "audio_out"},
     "to": {"node": "out", "port": "audio_in"}}
  ],
  "macros": {
    "impact_energy": {
      "value": 0.7,
      "label": "碰撞强度",
      "type": "float",
      "minimum": 0.0,
      "maximum": 1.0
    }
  },
  "bindings": [
    {
      "source": "macros.impact_energy",
      "target": {"node": "impact", "parameter": "energy"},
      "transform": {"kind": "linear", "scale": 1.0, "offset": 0.0}
    }
  ],
  "events": [
    {"frame": 0, "target": {"node": "impact", "port": "trigger"}, "type": "trigger"}
  ],
  "automation": [],
  "assets": [],
  "metadata": {"description": "示例工程，不代表真实钢材标定"},
  "ui": {"zoom": 1.0}
}
```

注意：`sf.excitation.impact` 需实现 `trigger` **事件输入端口**。它并不在加载项目时自动播放；只有收到触发事件后才产生冲击。`mono_to_stereo` 明确执行 1→2 声道转换。

### 10.6 规范化校验阶段

- **语法校验**：JSON 可解析，必填字段存在，无非法 JSON 数值。
- **版本校验**：版本兼容、节点类型及版本可用。
- **引用校验**：节点 ID 唯一，所有连线和事件目标均存在。
- **类型校验**：参数类型与范围正确，所有端口连接类型及声道一致。
- **结构校验**：不接受未定义的代数环；输出节点唯一（MVP）；所有被使用节点可达输出或有合理的事件路径。
- **运行时约束校验**：模态频率低于 Nyquist，模态个数不超上限，缓冲区大小及 CPU 预算符合要求。
- **资源校验**：外部采样路径必须位于允许的资产根目录；记录内容哈希并阻止路径穿越。
- **编译计划校验**：预分配成功后才将新执行计划设为可用。

错误输出推荐为机器可读记录：`{code, message, node_id?, field_path?, severity}`，方便 Godot 在错误字段旁提示。

## 11. DSP 节点接口 v0.1

### 11.1 关键数据类型

```cpp
#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace sonoforge {

enum class PortKind : uint8_t { Audio, Control, Event };
enum class UpdateRate : uint8_t { Static, Block, Sample };
enum class ParameterType : uint8_t { Float, Int, Bool, Enum, Seed };

struct AudioBlockView {
    // 非交错 planar 数据；channels[c][frame]。
    float* const* channels = nullptr;
    uint32_t channel_count = 0;
    uint32_t frame_count = 0;
};

struct ConstAudioBlockView {
    const float* const* channels = nullptr;
    uint32_t channel_count = 0;
    uint32_t frame_count = 0;
};

struct ParameterEvent {
    uint32_t parameter_index;
    uint32_t frame_offset; // [0, frame_count)
    float value;
};

struct TriggerEvent {
    uint32_t event_port_index;
    uint32_t frame_offset;
    uint64_t event_id;
};

struct ProcessContext {
    double sample_rate = 48000.0;
    uint32_t frame_count = 0;
    uint64_t absolute_frame = 0;
    std::span<const ParameterEvent> parameter_events;
    std::span<const TriggerEvent> trigger_events;
};

struct NodeIO {
    std::span<const ConstAudioBlockView> audio_inputs;
    std::span<AudioBlockView> audio_outputs;
    // control/event 端口由渲染计划分发，不依赖共享容器。
};

class IDspNode {
public:
    virtual ~IDspNode() = default;

    // 在非实时线程调用；可分配内存并创建 DSP 状态。
    virtual bool prepare(double sample_rate,
                         uint32_t max_block_frames) = 0;

    // 只重置内部状态；不得分配内存。
    virtual void reset() noexcept = 0;

    // 音频线程安全：不得阻塞、动态分配、抛异常或记录日志。
    virtual void process(const ProcessContext& ctx,
                         const NodeIO& io) noexcept = 0;
};

} // namespace sonoforge
```

上面定义的 `NodeIO` 是 **V0.1 最小音频接口**。`control` 与 `event` 的完整端口缓冲视图、跨节点事件路由及多输入音频端口机制留待实现规格进一步细化；不能把它误当作已可直接编译运行的完整引擎。对于第一版，可通过运行时在每块调用前把事件映射到节点的 `trigger_events`，把控制流转换成参数事件。

### 11.2 注册表与节点描述符

```cpp
struct ParameterDescriptor {
    std::string_view id;
    ParameterType type;
    double default_value;
    double min_value;
    double max_value;
    UpdateRate update_rate;
    // display_unit、display_mapping、smoothing_ms、
    // step、enum_values、dependency_rules 留在元数据层定义。
};

struct PortDescriptor {
    std::string_view id;
    PortKind kind;
    uint32_t channel_count;   // 仅 Audio 有意义
    bool is_input;
    bool multi_input;
};

// NodeRegistry: type + node_version -> descriptor + factory。
// 注册表在引擎启动阶段构造，音频线程中不进行注册和查找。
```

Faust 生成的 C++ 处理器需通过适配器实现 `IDspNode`。其 UI 参数路径需在 `prepare()` 或图编译阶段映射为稳定参数索引，不得在 `process()` 中做动态字符串查找。

### 11.3 生命周期

```text
JSON -> Parse -> Validate -> Resolve Registry
     -> Build Graph -> Topological Sort
     -> Allocate Buffers -> prepare() -> Ready
     -> render/process blocks -> reset()/release
```

图编辑应走**控制线程构建新计划 → 原子发布可用计划 → 音频线程在安全块边界切换 → 延后释放旧计划**。推荐使用不可变的 `ExecutionPlan` 和有界 SPSC 事件队列；不要在音频回调里抢互斥锁。

### 11.4 渲染及调度基本约束

1. 采样率默认 `48000 Hz`，支持明确配置，不允许混合采样率节点隐式连接。
2. 音频数据为 planar `float32`；**输出 WAV 格式与内部处理精度分离**。
3. 每个节点的最大块大小由 `prepare()` 固定，最后一个不足块大小的块也必须正常处理。
4. 所有事件有绝对样本帧号；渲染计划将其转换成块内 `frame_offset`，相同时刻事件采用稳定排序规则。
5. 块边界不允许丢失或重复触发；事件量超过有界队列容量时必须计数并向控制线程报告。
6. 参数跳变可通过插值、slew limiter 或指定平滑时间实现；不同参数可选择不同平滑方式。
7. 非法浮点数须在节点测试中检查；输出可加最终安全限制器，但不能掩盖内部数值错误。

## 12. 参数规范 v0.1

### 12.1 参数元数据模型

```json
{
  "id": "fundamental_hz",
  "label": "基频",
  "description": "模态振动的基准频率",
  "type": "float",
  "unit": "Hz",
  "default": 420.0,
  "minimum": 40.0,
  "maximum": 10000.0,
  "step": 0.1,
  "display_mapping": "log",
  "update_rate": "block",
  "smoothing_ms": 10.0,
  "automatable": true,
  "rebuild_required": false
}
```

元数据主要在节点注册表中声明，工程文件只存储值和可选覆盖的 UI 显示信息。

- **type**：`float`、`int`、`bool`、`enum`、`seed`。
- **unit**：`Hz`、`s`、`ms`、`dB`、`ratio`、`normalized` 等明确单位。
- **minimum/maximum**：运行合法边界；滑块显示区间可以额外设置，但不得超出运行范围。
- **display_mapping**：线性或对数仅影响 UI 映射；**不得偷偷变更实际存储值**。
- **update_rate**：`static`（重建或重置）/ `block`（块级）/ `sample`（采样级）。
- **automatable**：是否允许时间轨道驱动。
- **smoothing_ms**：参数目标值变化的平滑建议时间；需要按节点具体实现。
- **rebuild_required**：例如 `mode_count` 改变内部数组大小时，必须在控制线程重建。

### 12.2 参数约束与依赖

参数校验不仅检查范围，还要检查跨参数逻辑：

- `fundamental_hz * max_mode_ratio < 0.49 * sample_rate`，或要求自动禁用超出 Nyquist 的模态。
- `decay_s > 0`，若允许极短值，明确数值下限。
- `mode_count` 是静态整数，MVP 限制在如 `[1, 32]` 的受控区间。
- `wet`、`energy`、`brightness` 使用 `[0, 1]` 无单位归一化参数。
- `seed` 用固定宽度无符号整数；节点随机流应使用 `hash(project_seed, node_id, event_id)` 派生，避免增加/移动节点改变不相干声音的随机结果。
- 需要物理量时优先明确真实单位，如 `mass_kg`、`velocity_m_s`；不能把“质量感 0.8”标成 0.8 kg。

### 12.3 宏参数及绑定

使用单独的 `bindings` 映射宏参数到具体节点参数。V0.1 只允许白名单转换：

| 转换 | 定义 | 用途 |
|---|---|---|
| `linear` | `y = scale*x + offset` | 强度、湿度 |
| `clamped_linear` | 线性映射后夹紧目标区间 | 安全限定 |
| `exponential` | 根据正数范围做指数曲线 | 高频率/时间参数 |
| `lookup` | 有限离散值映射 | 材料、激励类型 |

禁止在工程 JSON 内执行任意代码或 JavaScript 表达式。复杂映射应成为版本化的 C++ `SemanticMapper`。

当多个源影响同一目标参数时，**V0.1 直接拒绝冲突绑定**；以后引入优先级与组合运算（相加、相乘、覆盖）。这样可以避免 LLM 自动生成不可预测的参数竞争。

### 12.4 自动化与事件格式

```json
{
  "automation": [
    {
      "target": {"node": "resonator", "parameter": "wet"},
      "interpolation": "linear",
      "points": [
        {"frame": 0, "value": 0.2},
        {"frame": 24000, "value": 0.8}
      ]
    }
  ],
  "events": [
    {
      "frame": 0,
      "target": {"node": "impact", "port": "trigger"},
      "type": "trigger",
      "event_id": 1
    }
  ]
}
```

- 自动化的时间基准为采样帧而非毫秒，避免循环四舍五入误差。
- 时间点必须按 `frame` 单调非降排列，重合点的优先级必须稳定；MVP 可以要求严格递增。
- 插值 V0.1 仅支持 `step`、`linear`。对指数频率变化可在参数域选择变换，不能直接对非正数取对数。
- **优先级定义**：工程初始参数 → 宏绑定得到的基值 → 自动化轨道在对应时间覆盖。用户实时操作通过高优先级临时覆盖值呈现；保存时必须明确“烘焙覆盖”还是“撤销覆盖”。
- 不允许静态参数被逐块自动化修改；静态参数变化需触发受控重建。
- 延迟尾音的渲染截止条件应明确（固定长度或检测尾音阈值），防止过早裁剪混响/共振。

## 13. 验收测试与实现顺序

### 13.1 V0.1 最低测试集

| 测试 | 输入 | 期望 |
|---|---|---|
| JSON 往返 | 读取工程→保存→重载 | 有声学意义字段不变 |
| 端口类型校验 | `audio` 接 `event` | 明确拒绝并返回错误位置 |
| 环检测 | 无延迟反馈连接 | 明确拒绝 |
| 确定性 | 同配置、种子和构建版本连续渲染 | 波形在定义的容差内一致 |
| 分块一致性 | 用 64/128/256 帧分别渲染 | 结果在定义容差内一致 |
| 事件边界 | 触发在块最后/下一块第一帧 | 不重复、不遗漏 |
| 参数边界 | 最大/最小频率与零能量 | 不出现 NaN/Inf |
| 宏绑定 | `impact_energy` 从 0.2 改成 0.8 | 输出出现可测差异 |
| 自动化 | `wet` 在指定帧渐变 | 在目标帧生效，无意外跳变 |
| 资源保护 | 资产路径使用 `../` 逃逸 | 拒绝加载 |

### 13.2 推荐的开发切片

**切片 A：可离线渲染**  
CMake 构建 C++ 核心，完成 `NodeRegistry`、JSON 加载、图验证、输出 WAV；先接入一个手写常数/正弦节点验证管线。

**切片 B：Faust + Impact**  
新增 Faust 生成的激励器和模态共振器，通过 C++ 适配器接入；实现 `trigger`、`energy`、`decay_s` 和基础参数平滑。

**切片 C：参数可编辑**  
完成 macro/binding/automation 验证和 JSON 保存；通过 CLI 批量渲染 100 个种子变体，并自动运行一致性测试。

**切片 D：Godot 前端**  
使用 GDExtension 封装预览与工程接口；先完成加载、参数滑块、试听、导出和错误提示，再实现可拖拽的节点编辑 UI。

**切片 E：LLM 与反向优化（后续）**  
LLM 只输出符合 JSON Schema 的图和宏参数；引擎校验后合成。参考录音拟合模型只能在非实时服务中执行，不得直接调用音频线程。

### 13.3 本次设计的明确边界

- 这是一份**工程接口规范和实现计划**，不是已完成的软件。
- Faust 生成代码的 C++ API 需要以实际编译器生成结果适配；本文件的 `IDspNode` 属于 SonoForge 自定义抽象。
- 完整的控制/事件节点流调度、图切换、音频设备输出以及 Godot UI 尚未实现。
- V0.1 先支持单个离线声音事件和简单无环 DSP 图；复杂物理接触、实时游戏事件系统、LLM 生成以及参考音频参数反演属于后续阶段。

