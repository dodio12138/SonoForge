# Sound Graph v0.1 格式参考

机器可读结构定义：[schemas/soundgraph-v0.1.schema.json](../schemas/soundgraph-v0.1.schema.json)（JSON Schema 2020-12，适合编辑器与 LLM 结构化输出）。节点参数范围、端口类型、环、宏绑定等语义规则以引擎 `sonoforge validate` 为准。

## 顶层字段

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `format` | string | 是 | 固定 `sonoforge.soundgraph` |
| `schema_version` | string | 是 | 本引擎读取 `0.1.x` |
| `engine_min_version` | string | 是 | 最低引擎版本（当前 `0.1.0`） |
| `project_id`, `name` | string | 是 | `name` 也用作变体文件名前缀 |
| `audio` | object | 是 | `sample_rate`（8000–384000）、`output_channels`（1 或 2）、`max_block_frames`（默认 256） |
| `seed` | integer ≥ 0 | 是 | 全局随机基种子 |
| `nodes` | array | 是 | 节点实例 |
| `connections` | array | 是 | `{"from": {"node", "port"}, "to": {"node", "port"}}` |
| `macros` | object | 否 | `id → {value, type, label?, minimum?, maximum?, options?, variation?}`；简写 `id: 0.7` |
| `bindings` | array | 否 | 宏 → 节点参数映射 |
| `automation` | array | 否 | 参数时间轨道 |
| `events` | array | 否 | 离散事件（V0.1 只有 `trigger`） |
| `assets` | array | 否 | `{id, path, sha256?}`，`path` 相对资产根目录 |
| `render` | object | 否 | 渲染截止条件（见下）；V0.1 新增的向后兼容可选字段 |
| `metadata`, `ui` | object | 否 | 不影响音频 |

未知顶层字段会保留（保存时写回）并产生 `W_UNKNOWN_FIELD`。

## 节点

```json
{"id": "resonator", "type": "sf.resonator.modal", "node_version": 1, "enabled": true,
 "parameters": {"fundamental_hz": 420.0, "mode_count": 8, "mode_model": "bar"}, "ui": {"x": 260, "y": 80}}
```

- 端口不存于实例中，由注册表的 `NodeDescriptor` 定义：`sonoforge nodes [--json]` 查看。
- 参数值类型：`float` → number，`int`/`seed` → integer，`bool` → boolean，`enum` → 选项字符串。
- 未写出的参数取描述符默认值。
- 未知 `type` 或版本：报错（不可渲染），但节点及其原始参数在保存时完整保留。

## 宏与绑定

```json
"macros": {"object_size": {"value": 0.45, "type": "float", "minimum": 0, "maximum": 1, "label": "尺寸感"}},
"bindings": [{"source": "macros.object_size", "target": {"node": "resonator", "parameter": "fundamental_hz"},
              "transform": {"kind": "exponential", "minimum": 1400.0, "maximum": 160.0}}]
```

| `kind` | 定义 | 必需字段 |
|---|---|---|
| `linear` | `y = scale·x + offset` | `scale`（默认 1）、`offset`（默认 0） |
| `clamped_linear` | 线性后夹紧到 `[minimum, maximum]` | 同上 + 可选 `minimum`/`maximum` |
| `exponential` | `y = minimum · (maximum/minimum)^clamp(x,0,1)` | `minimum`、`maximum` 均 > 0（可 min > max 实现反向） |
| `lookup` | `table[macro value]` | `table`：对象（enum/bool/int 键）或数组（int 索引） |
| `piecewise` | 经过断点 `points: [[x, y], …]` 插值，两端保持 | `points`（≥ 2 个，x 严格递增）；`interpolation`：`linear`（默认）或 `log`（几何插值，要求 y > 0，适合频率与时间） |

- 浮点宏可带 `stops: [{"value": 0, "label": "金属"}, …]`，仅作界面提示（Studio 在滑块下显示可点击的标签），不影响渲染。材质宏就是“一个宏 + 多条 `piecewise` 绑定”，见 `presets/material_impact.sfgraph.json`。
- 浮点宏可带 `variation`（0–0.5，默认 0；必须同时给 `minimum` 和 `maximum`）：每次演奏的取值 = `value + N(0,1)·variation·(maximum − minimum)`，截断到范围内。随机数由工程种子和宏 id 派生，同种子结果不变，增减别的宏不影响它。实时触发时按 `event_id` 重抽。错误码 `E_MACRO_VARIATION`；静态参数（如 `mode_count`）只在 `load()` 时抽一次（`I_VARIATION_STATIC`）。
- 一个宏可驱动多个参数；**同一参数只允许一个绑定**（`E_BINDING_CONFLICT`）。
- 结果超出参数范围时夹紧并告警 `W_BINDING_CLAMPED`；int/enum 参数四舍五入。
- 不支持任何表达式或代码。

## 自动化

```json
{"target": {"node": "tone", "parameter": "cutoff_hz"}, "interpolation": "linear",
 "points": [{"frame": 0, "value": 12000.0}, {"frame": 48000, "value": 2500.0}]}
```

- 时间单位为样本帧；帧严格递增；首点之前保持首值，末点之后保持末值。
- 仅 `float` 且 `automatable` 的非静态参数；每个参数最多一条轨道。
- 运行时在绝对帧网格（32 帧）与控制点帧上采样。带 `smoothing_ms` 的参数在线性自动化下逐样本跟随曲线，没有滞后；没有平滑的参数按 32 帧网格取值。手动修改仍按 `smoothing_ms` 平滑，并在这段时间内接回曲线。

## 事件

```json
{"frame": 0, "target": {"node": "impact", "port": "trigger"}, "type": "trigger", "event_id": 1}
```

`event_id` 可选，用于派生该次触发的随机流；缺省为 1-based 定义序号。

`jitter_ms` 可选（≥ 0，默认 0）：触发时刻在 ±`jitter_ms` 内均匀偏移，由工程种子和事件序号派生，不早于第 0 帧，自动化不跟着移动。错误码 `E_EVENT_JITTER`。第 0 帧的事件约有一半会被截到第 0 帧，需要时请留出至少 `jitter_ms` 的前置时间。

## 渲染截止 `render`

| `mode` | 字段 | 行为 |
|---|---|---|
| `tail`（默认） | `tail_threshold_db`（-90）、`tail_hold_frames`（0.1 s）、`max_frames`（30 s） | 最后一个事件/自动化点之后，所有声道 \|x\| 低于阈值持续 `hold` 帧即在静音起点截断 |
| `fixed` | `duration_frames`（必填） | 精确渲染 N 帧 |

CLI `--duration-frames N` 覆盖为固定长度。

## 校验阶段与诊断码

诊断记录：`{code, message, node_id?, field_path?, severity}`，`field_path` 形如 `nodes[1].parameters.decay_s`。

| 阶段 | 代码 |
|---|---|
| 语法 | `E_JSON_PARSE` `E_MISSING_FIELD` `E_FIELD_TYPE` `E_FIELD_RANGE` `W_UNKNOWN_FIELD` |
| 版本 | `E_FORMAT` `E_SCHEMA_VERSION` `E_ENGINE_VERSION` `E_NODE_VERSION` `E_UNKNOWN_NODE_TYPE` `E_AUDIO_SETTINGS` |
| 引用 | `E_NODE_ID` `E_DUPLICATE_NODE_ID` `E_UNKNOWN_NODE` `E_UNKNOWN_PORT` `E_UNKNOWN_PARAMETER` `E_EVENT_TARGET` |
| 类型 | `E_PARAM_TYPE` `E_PARAM_RANGE` `E_PORT_DIRECTION` `E_PORT_KIND_MISMATCH` `E_CHANNEL_MISMATCH` `E_MULTIPLE_INPUTS` `E_UNSUPPORTED_CONNECTION` |
| 宏/绑定 | `E_MACRO_TYPE` `E_MACRO_VALUE` `E_MACRO_RANGE` `E_MACRO_VARIATION` `I_VARIATION_STATIC` `E_BINDING_SOURCE` `E_BINDING_CONFLICT` `E_BINDING_TRANSFORM` `W_BINDING_CLAMPED` |
| 自动化/事件 | `E_AUTOMATION_STATIC` `E_AUTOMATION_TYPE` `E_AUTOMATION_INTERPOLATION` `E_AUTOMATION_POINTS` `E_AUTOMATION_ORDER` `E_AUTOMATION_CONFLICT` `E_EVENT_TYPE` `E_EVENT_FRAME` `E_EVENT_JITTER` |
| 结构 | `E_CYCLE` `E_OUTPUT_COUNT` `W_UNREACHABLE_NODE` |
| 运行时约束 | `E_NYQUIST` `W_MODES_ABOVE_NYQUIST` `W_CUTOFF_CLAMPED` `E_RENDER_SETTINGS` |
| 资源 | `E_ASSET_PATH` `E_ASSET_MISSING` `E_DUPLICATE_ASSET_ID` `I_ASSET_HASH_UNVERIFIED` |
| 计划/渲染 | `E_PLAN_BLOCK_SIZE` `E_PLAN_FACTORY` `E_PLAN_PREPARE` `E_RENDER_NON_FINITE` `W_RENDER_CLIPPED` `W_RENDER_DROPPED_EVENTS` `W_RENDER_MAX_LENGTH` `W_RENDER_SILENT` |

## 版本策略

- `0.1.x`：仅修复与向后兼容的可选字段（如 `render`）。
- 不兼容变更提升次版本并提供迁移器（尚未需要）。
- 节点 `node_version` 独立演进；引擎可同时注册同一类型的多个版本。
