# 语义层：文字生成声音

**平时做声音不用直接跑这里的脚本**：把你的 AI 对话通过 MCP 接进 Studio 就行，见[接入 AI](../../docs/studio.zh-CN.md#接入-ai)。这里是底层的代码：

- `design.py`：设计稿 → 配平、测量过的节点图。MCP 的 `create` 和下面的 `describe.py` 都用它。
- `describe.py`：不开 AI 对话时的另一条路，自己启动 Claude Code 命令行，单独计费。Studio 下方的输入框用的就是它（`tools/studio/described.py`）。
- `text_to_sound.py`：早期版本，界面里已经不用，保留作离线的关键词映射。

## 描述 → 设计稿 → 声音（`describe.py`、`design.py`）

```bash
python3 python/semantic/describe.py "一句描述" -o 目录
```

```bash
python3 python/semantic/describe.py --revise 目录 "听完的意见"
```

- 通过本机 Claude Code（`claude -p`）调用模型，不开放任何工具，模型只能回答一份设计稿。
- 每一版留下 `vN.sheet.json`（设计稿）、`vN.sfgraph.json`（可在 Studio 或命令行使用的节点图）、`vN.wav`、`vN.png`（频谱图）、`vN.meta.json`。
- 模型最多根据测量结果自查 2 次；`--budget` 是花费上限（按标价，默认 1 美元）。

设计稿也可以手写，不需要模型：`design.py format` 看格式，`design.py nodes` 看可用节点和参数，`design.py build 稿.json -o 图.sfgraph.json --wav 声音.wav` 生成。例子在 [`.claude/skills/sound-tuning/examples/`](../../.claude/skills/sound-tuning/examples/)。

## 旧版（`text_to_sound.py`，V0.5）

[`text_to_sound.py`](text_to_sound.py) 把一句描述变成**可编辑、已校验**的 Sound Graph 工程。两种后端：

| 后端 | 说明 | 依赖 |
|---|---|---|
| `rules`（规则映射） | 版本化的中英文关键词映射：选场景预设（冲击/摩擦/风/火/钟/齿轮/磨刀），设置材质、尺寸、力度、音色、次数等宏参数。确定性、离线、毫秒级。 | 无 |
| `claude` | Claude（`claude-opus-5-5`，官方 `anthropic` SDK）根据引擎的节点注册表设计整张图：结构化 JSON 输出（受 schema 约束）→ 转换为工程 → `sonoforge validate`；有错误时把诊断发回给模型修正（最多 2 轮）。启用了服务器端拒答回退（`fallbacks: "default"`）和系统提示缓存。 | `pip install anthropic` + 凭据（`ANTHROPIC_API_KEY` 或 `ant auth login`） |

`auto` 模式在 Claude 可用时用 Claude，否则用规则映射。模型只产出文档，不执行代码、不接触音频线程；引擎对生成结果做与手写工程相同的完整校验。

```bash
python3 python/semantic/text_to_sound.py "沉重的铁剑猛击盾牌" --mode rules -o sword.json
```

测试：`tests/python/test_text_to_sound.py`（规则映射 + 用模拟客户端验证 Claude 请求格式、计划转换与修正循环，不联网、不计费）。
