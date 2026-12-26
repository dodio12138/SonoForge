# 参考音频参数拟合（V0.6）

[`fit_reference.py`](fit_reference.py)：导入一段录音，以引擎为黑盒搜索工程的宏参数和/或节点参数，使渲染结果在感知特征上最接近录音，输出多个候选与 0–100 相似度。方法、指标标定与校准结果见 [docs/calibration.md](../../docs/calibration.md)。

```bash
python3 python/optimization/fit_reference.py ref.wav --base presets/realistic_impact.sfgraph.json --params object.fundamental_hz object.decay_s -o fitted.json
```

测试：`tests/python/test_fit_reference.py`（WAV 解码、起音分割、合成目标参数复原）。

## 分析重合成

[`analyze_modes.py`](analyze_modes.py)：从录音测出每个模态的频率 / T60 / 电平、9 个倍频程的接触噪声、弹跳，生成使用 `sf.resonator.modes` + `sf.filter.noise_bank` 的可编辑工程（带尺寸、阻尼、力度、空间感宏）；`--refine` 再用拟合器微调。测试：`tests/python/test_analyze_modes.py`。

## 音色与立体声匹配

拟合或分析之后，`fit_reference.finish(doc, recording, binary)` 再做两步直接匹配（不靠搜索）：

- **音色**：在立体声节点前插入 `sf.filter.graphic_eq`（节点 id `colour`），迭代调整 10 个倍频程，使长期频谱贴合录音。这一步还原话筒、距离和房间带来的染色。
- **立体声**：按录音实测的各频段 side/mid 比和左右电平，直接设定 `stereo` 节点的宽度、高频宽度和平衡。

只有总分提高才采用。评分时，所有分量都在 40 Hz 以上测量（录音里常有听不到的次声）。录音的背景底噪由 `measure_noise()` 从整段原始文件中估计，比较时两边都垫到同一底噪之上。

`analyze_modes.analyze()` 会判断多次撞击是否像自由回弹（逐次减弱、间隔缩短）。如果不像，就改用按实测时间和力度的事件序列（`as_event_sequence()`）。

## 种子怎么分

拟合只看调参种子（1000 起，默认 4 个取平均），选候选看选择种子（500000 起），报告看报告种子（900000 起，16 个，给均值和标准差）。文档自己的 `seed` 不参与。EQ 的 ±12 dB 限制的是**所有 EQ 节点叠加后的响应**，用量写在 `metadata.calibration.eq`。

## 批量重拟合

[`refit_all.py`](refit_all.py) 对所有有本地录音的校准预设重新拟合，可断点续跑，候选写到 `python/evaluation/candidates/refit/`，不碰 `presets/`。引擎必须是 Release 构建。

```bash
python3 python/optimization/refit_all.py --estimate
```

```bash
python3 python/optimization/refit_all.py --jobs 4
```

## 逐击差异

[`per_hit.py`](../evaluation/per_hit.py) 对比录音和预设中“一击和下一击差多少”：电平标准差、1/3 倍频程谱形标准差、最大互相关；拟合时用它标定各个 jitter。目标是匹配，过大和过小都扣分。

## 物理模型校准（V0.7）

[`physics_fit.py`](physics_fit.py) 把一个已校准预设对应的参考录音重新校准成物理岛模型：撞击类、周期类用 `sf.physics.impact`，摩擦类用 `sf.physics.friction`。流程是：分析录音 → 生成单个物理节点的文档 → 拟合物理参数（接触时长、接触指数与耗散、物体柔顺度、刚体咔嗒、噪声连续体、阻尼律、张力调制、支撑面、房间）→ 音色（EQ 限 ±12 dB）与立体声匹配 → 围绕拟合值加宏。结果默认写到 `python/evaluation/candidates/`，Studio 听测页会把它作为额外条件。

```bash
python3 python/optimization/physics_fit.py presets/ceramic_plate_set_down.sfgraph.json --budget 450
```

`--space` 用 `sf.effect.space`（镜像源、早期反射、三频段 T60）代替 `sf.effect.room`；`--restarts` 设置独立搜索次数。测试：`tests/python/test_realism.py`。评测工具见 [python/evaluation/realism.py](../evaluation/realism.py) 和 [docs/physics-synthesis.md](../../docs/physics-synthesis.md)。

## 整类校准（ESC-50）

[`set_fit.py`](set_fit.py) 让预设产生的一组声音（只换工程种子）在特征分布上接近 ESC-50 某一类的真实录音。演奏差异写进文件的 `macros.*.variation` 和 `events[].jitter_ms`；录音链（[recording_chain.py](../evaluation/recording_chain.py)）只在评测时叠加，参数存到 `<预设>.eval.json`，不写进预设。调参和选候选只用第 1–3 折，结果只在第 4、5 折上报告。评测工具是 [python/evaluation/esc50_bench.py](../evaluation/esc50_bench.py)。ESC-50 需要先下载到本机 `reference/esc-50/`，不入库。

```bash
python3 python/optimization/set_fit.py door_wood_knock water_drops --evals 200 --renders 10
```
