# 架构与实现说明（V0.1）

本文描述**已实现**的结构；目标架构与路线图见 [design/SonoForge_技术架构与SoundGraph_v0.1.md](design/SonoForge_技术架构与SoundGraph_v0.1.md)。

## 数据流

```text
project.json ──parse_json──▶ Json ──project_from_json──▶ Project        （语法校验：必填字段、JSON 类型）
                                                            │
                                    validate_project(Project, NodeRegistry)
                                                            │  （语义校验：版本/引用/类型/结构/运行时约束/资产）
                                                            ▼
                                                      ResolvedGraph      （参数已解析：默认值 → 工程值 → 宏绑定 → 自动化@0）
                                                            │
                                     ExecutionPlan::build（非实时线程：实例化、prepare、分配缓冲与事件队列）
                                                            │
                                     render_offline → process_block × N（实时安全）
                                                            ▼
                                                   RenderedAudio ──write_wav──▶ .wav
```

| 模块 | 位置 | 职责 |
|---|---|---|
| JSON | `engine/src/io/json.cpp` | 严格 RFC 8259，拒绝 NaN/Inf/重复键/注释；保留键顺序；区分整数与浮点 |
| 工程模型 | `engine/src/graph/project.cpp` | `Project` ⇄ JSON；未知字段保留并告警；未知节点类型原样保留 |
| 注册表 | `engine/src/graph/registry.cpp` | `(type, node_version) → NodeDescriptor + factory + validate` |
| 校验器 | `engine/src/graph/validator.cpp` | 六阶段校验，输出 `Diagnostics` 与 `ResolvedGraph` |
| 执行计划 | `engine/src/runtime/execution_plan.cpp` | 拓扑序节点槽、输出缓冲、多输入求和、事件/自动化分发 |
| 渲染 | `engine/src/runtime/renderer.cpp` | 分块渲染、尾音检测、统计（峰值/RMS/NaN/削波/丢弃事件） |
| DSP | `dsp/native/*.cpp` | 原生节点；`SegmentedNode` 基类按事件偏移切分块 |
| Faust | `dsp/faust/` | `.dsp` 源、架构文件、`IDspNode` 适配器（实验，默认关闭） |
| CLI | `tools/cli/main.cpp` | validate / render / variants / format / nodes |

## 关键决定

1. **零第三方依赖的核心**。JSON 与 WAV 自行实现，便于许可证审查与 GDExtension 打包；Faust 仅在构建期可选使用。
2. **样本级精确、块大小无关**。
   - 节点继承 `SegmentedNode`，在每个事件偏移处切分渲染段，因此 64/128/256/任意块大小输出一致（测试要求 ≤1e-6，实测逐位相同）。
   - 自动化在**绝对帧网格**（每 32 帧，`kAutomationGridFrames`）及每个控制点帧上采样成参数事件，与块边界无关；节点内部再做线性平滑。
   - 尾音检测逐样本进行，截断点与块大小无关。
3. **事件排序规则**：同一帧上，参数事件先于触发事件；触发事件按 `(frame, 定义顺序)` 稳定排序。未显式 `event_id` 的事件取 1-based 定义序号。
4. **随机性**：`node_seed = derive_seed(project_seed, fnv1a(node_id))`，每次触发再派生 `derive_seed(node_seed, event_id)`；增删/移动无关节点不影响其他节点（有测试）。
5. **参数优先级**：描述符默认值 → 工程 `parameters` → 宏绑定（基值）→ 自动化（覆盖，帧 0 的值同时作为初值，避免起始斜坡）。
6. **静态参数**（`rebuild_required`，如 `mode_count`）只能经 `set_initial_parameter` 设置；对其自动化会被校验拒绝。
7. **输出节点**：`sf.io.output` 的声道数跟随 `audio.output_channels`；执行计划把主输出缓冲作为它的（未声明的）输出。
8. **禁用节点**（`enabled: false`）输出静音、不接收事件；它仍参与拓扑与连线校验。
9. **数值保护**：渲染统计 NaN/Inf（报 `E_RENDER_NON_FINITE`，并在输出中置 0）、削波（`W_RENDER_CLIPPED`），不做静默限幅。

## 实时安全

`process_block()` 与所有节点 `process()` 不分配、不加锁、不抛异常、不做 I/O：缓冲、指针数组、每节点事件队列（容量 `kMaxEventsPerNodePerBlock = 1024`，溢出计数）均在 `build()` 中预分配；参数事件用无分配的插入排序。

## 实时引擎（`RealtimeEngine`，[realtime.hpp](../engine/include/sonoforge/realtime.hpp)）

供需要边放边改的宿主使用；离线渲染不经过它。

| 线程 | 接口 | 说明 |
|---|---|---|
| 控制线程 | `load(project)` | 校验 + 编译新的 `ExecutionPlan`，经 `std::atomic` 指针发布；校验失败时保留当前计划 |
| 控制线程 | `set_parameter(node, param, value)` / `trigger(node, port)` / `restart()` | 在控制线程完成名称解析与范围夹紧，命令进入有界 SPSC 队列（4096） |
| 控制线程 | `collect_garbage()` | 释放音频线程退回的旧计划（`load()` 也会调用） |
| 音频线程 | `process(out, channels, frames)` | 块起点换入新计划 → 应用命令 → 分块渲染；任意帧数、任意声道数 |

- **换计划**：音频线程在块边界 `exchange` 取走待发布计划，把旧计划推入“退役”SPSC 队列，绝不在音频线程释放内存；若退役队列已满则推迟切换。控制线程连续 `load()` 两次时，未被音频线程看到的计划直接在控制线程释放。
- **命令代际**：每条命令记录其解析时的计划代号；旧代命令被丢弃并计数。新计划已发布但尚未换入时，到达的新代命令暂存一个槽位，等换入后再应用（队列中代号单调不减）。
- **实时事件**：命令在下一块的偏移 0 处作为参数事件 / 触发事件注入（`ExecutionPlan::add_live_parameter/add_live_trigger`，每节点 256 条上限）。实时触发默认使用独立递增的 `event_id`，每次击打得到不同的随机流。
- **每次演奏都不同**：每次 `trigger()` 用自己的 `event_id` 重抽带 `variation` 的宏（不分配、不加锁）；`restart(take)` 对工程里的定时事件做同样的事，take 0 逐样本重复原演奏。用 `set_parameter` 手动设过的参数不再重抽，直到 `restart` 或 `load`。只由节点种子决定的持续噪声换 take 不变，要改 `project.seed` 再 `load()`。
- **非有限值保护**：某个节点输出 NaN / Inf 时，该块静音并在音频线程里 `reset()` 这个节点，其他支路不中断；`stats().non_finite_resets` 计数。离线渲染仍报 `E_RENDER_NON_FINITE`。
- **换采样率**：`set_project_sample_rate(Project&, rate)` 换算事件、自动化和 `render` 的帧数。
- **静态参数**（如 `mode_count`）不能实时修改，需改工程后重新 `load()`。
- 测试：`test_realtime` 覆盖 SPSC 顺序、实时触发与离线渲染逐样本一致、换计划与延后释放、旧代命令丢弃、双线程压力测试；CI 在 ThreadSanitizer 下运行。

尚未实现：`control` 端口的块级控制流；实时音频设备输出（由宿主提供）。

## 已知限制

- 不支持反馈连接（全部拒绝）；`event → event` 节点间路由暂不支持，事件只能来自工程 `events`。需要闭环的物理模型（接触力读取物体状态）因此封装在单个“物理岛”节点内部（`sf.physics.*`，见 [physics-synthesis.md](physics-synthesis.md)），对外仍是无环图。
- 自动化仅支持 `float` 参数，插值仅 `step`/`linear`，控制点帧须严格递增。
- 资产的 `sha256` 只记录不校验（`I_ASSET_HASH_UNVERIFIED`）；V0.1 节点也尚未使用资产。
- 跨平台只保证容差内一致，不保证逐位一致（`std::sin/exp/pow` 实现差异）。
