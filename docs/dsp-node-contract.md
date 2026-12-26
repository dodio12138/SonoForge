# DSP 节点契约 v0.1 与节点库

接口定义：[engine/include/sonoforge/dsp_node.hpp](../engine/include/sonoforge/dsp_node.hpp)、[registry.hpp](../engine/include/sonoforge/registry.hpp)。

## 生命周期

```text
factory(NodeCreateContext{node_seed, project_channels})      非实时
  → set_initial_parameter(i, v)  对每个参数（已校验/夹紧）    非实时
  → prepare(sample_rate, max_block_frames)                     非实时，可分配
  → reset()                                                    实时安全
  → process(ctx, io) × N                                       实时安全
```

`process()` 禁止：分配内存、加锁/等待、抛异常、日志、文件 I/O、动态编译、调用 Python/LLM、按字符串查找参数。

## 输入输出

- 音频为 planar `float32`，`io.audio_inputs` / `io.audio_outputs` 按描述符中音频端口顺序排列。
- 未连接的输入指向共享零缓冲；多输入端口（`multi_input`）由执行计划在节点运行前求和。
- `ctx.parameter_events` / `ctx.trigger_events` 已按 `frame_offset` 排序；同一偏移参数先于触发。
- `TriggerEvent::event_port_index` 是该端口在“事件输入端口”中的序号。

## 编写原生节点

继承 `dsp::SegmentedNode`（[dsp/native/node_base.hpp](../dsp/native/node_base.hpp)）：

```cpp
class MyNode final : public dsp::SegmentedNode {
public:
    MyNode() : SegmentedNode(kParamCount) {}
protected:
    bool on_prepare() override;                                   // 配置平滑器等
    void on_reset() noexcept override;                            // 回到初值
    void on_parameter(uint32_t index, double value) noexcept override;   // 样本精确
    void on_trigger(uint32_t port, uint64_t event_id) noexcept override; // 样本精确
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override;
};
```

然后写 `NodeDescriptor make_xxx_descriptor()`（端口、参数元数据、factory、可选 `validate`），在 [builtin_nodes.cpp](../dsp/native/builtin_nodes.cpp) 注册，加入 CMake 源列表，并在 `test_render` 中加入极值/NaN 测试。参数描述符的 `default` 必须位于 `[min, max]`，静态参数不得 `automatable`（有测试检查）。

## Faust 节点

1. 在 `dsp/faust/` 写 `.dsp`：滑块标签 = 参数 id，`button` 标签 = 事件端口 id；可用 `declare sonoforge_category/description/input`。
2. 在根 `CMakeLists.txt` 的 `sonoforge_add_faust_nodes(...)` 中加入 `name:path:type:version`。
3. 构建期 `faust -lang cpp -a dsp/faust/sonoforge_arch.cpp -cn Faust_<name>` 生成类；[faust_node.hpp](../dsp/faust/adapter/faust_node.hpp) 根据 Faust UI 自动生成描述符并实现 `IDspNode`（zone 在 `prepare()` 中解析，button 触发保持 1 个样本）。

注意：Faust 节点注册为独立的 `sf.faust.*` 类型；`no.noise` 使用 Faust 内部固定种子，不跟随工程种子。

`tests/cpp/test_faust.cpp` 把 Faust 版本与原生节点对照：`sf.faust.impact` 与原生激励脉冲误差 < 1e-6，`sf.faust.modal8` 与原生 bar 模态（8 模态）误差 < 0.1% 峰值，并检查块大小无关、事件边界与参数自动化。

## 节点库（V0.1）

| 类型 | 端口 | 参数 |
|---|---|---|
| `sf.excitation.impact` | `trigger`(event in) → `audio_out`(1) | `contact_ms` 0.1–50、`energy` 0–1、`brightness` 0–1、`noise_mix` 0–1（触发时读取）；弹跳：`bounces`、`bounce_gap_ms`、`restitution`、`bounce_softening`、`bounce_jitter`（每次回弹的间隔与力度随种子变化）；碎片：`debris`（0–64 个）、`debris_ms`、`debris_energy`（破碎、零件散落，前密后疏） |
| `sf.resonator.modal` | `excitation_in`(1) → `audio_out`(1) | `fundamental_hz` 20–12000、`decay_s`(T60) 0.005–30、`mode_count` 1–32（静态）、`mode_model` harmonic/bar/membrane/bell、`inharmonicity`、`high_damping`、`mode_rolloff` 0–3、`detune_cents` 0–50（随种子）、`wet`、`polarity_seed`（各模态的随机正负号；0 = 全部同相，起音处叠成一个尖峰，旧预设的默认值） |
| `sf.source.noise` | → `audio_out`(1) | `color` white/pink/brown、`gain` |
| `sf.source.sine` | → `audio_out`(1) | `frequency_hz`、`gain`（管线测试节点） |
| `sf.envelope.ad` | `audio_in`(1)、`trigger` → `audio_out`(1) | `attack_ms`、`decay_ms`、`curve` linear/exponential、`level` |
| `sf.filter.svf` | `audio_in`(1) → `audio_out`(1) | `mode` lowpass/highpass/bandpass/notch、`cutoff_hz`、`resonance`(Q) |
| `sf.utility.mix` | `audio_in`(1, multi) → `audio_out`(1) | `gain_db` −96–24 |
| `sf.utility.mono_to_stereo` | `audio_in`(1) → `audio_out`(2) | `pan` −1–1（等功率） |
| `sf.io.output` | `audio_in`(工程声道数) | `gain_db` −96–24 |
| `sf.excitation.friction` | → `audio_out`(1) | `speed`（0 = 无接触，滑移率 5 Hz–2 kHz）、`pressure`、`roughness`（时序不规则度）、`grain`（1 = 粘滑脉冲 / 0 = 刮擦噪声）、`brightness` |
| `sf.source.wind` | → `audio_out`(1) | `spectrum` legacy / turbulence（幂律湍流频谱：`slope_db_oct`、随阵风移动的 `corner_hz`）、`intensity`、`gustiness`、`gust_rate_hz` 0.02–3、`pitch_hz` 80–6000（呼啸中心）、`whistle`（呼啸比例，自动归一化）、`brightness` |
| `sf.source.crackle` | → `audio_out`(1) | `density_hz` 0.5–200（平均每秒爆裂数）、`intensity`、`size_ms` 0.3–30、`brightness` |
| `sf.resonator.modes` | `excitation_in`(1) → `audio_out`(1) | 最多 24 个模态，每个有 `modeN_hz` / `modeN_t60` / `modeN_db`；另有全局 `pitch_scale`、`decay_scale`、`tilt_db_oct`、`gain_db`、`glide_cents`、`glide_ms`、`polarity_seed`（默认 1：随机正负号，避免同相尖峰）、`bloom` / `bloom_ms`（能量转移：高模态在敲击后才逐渐涌起，锣、镲）、`beat_hz` / `beat_depth`（每个模态分裂成一对相近频率，包络像真钟一样起伏“拍”）（由 `analyze_modes.py` 从录音测得） |
| `sf.filter.noise_bank` | `audio_in`(1) → `audio_out`(1) | 由激励驱动的 9 频段噪声（63 Hz–16 kHz），每段有 `bandX_db` / `bandX_ms`；另有 `level_db`、`decay_scale` |
| `sf.effect.room` | `audio_in`(1) → `audio_out`(1) | 小房间混响（早期反射 + 6 级全通扩散 + 16 线 FDN，[late_reverb.hpp](../dsp/native/late_reverb.hpp)）：`size`、`decay_s`、`damping`、`early`、`mix`、`predelay_ms`；可选 `stereo_out`(2) 左右晚期去相关 |
| `sf.utility.stereo_width` | `audio_in`(1) → `audio_out`(2) | `width`（等于 side/mid 比）、`high_boost`、`balance` |
| `sf.filter.graphic_eq` | `audio_in`(1) → `audio_out`(1) | 10 个倍频程峰值滤波（31.5 Hz–16 kHz）`eqX_db` ±24 dB、`gain_db`；用来还原话筒、距离和房间带来的音色染色 |
| `sf.excitation.periodic` | → `audio_out`(1) | `rate_hz` 0.25–200（可自动化：加速/减速）、`jitter`、`accent_every`、`accent_gain`、`swing`、`energy`、`contact_ms`、`noise_mix`；每一下可以是一簇细小撞击：`cluster`（1–32）、`cluster_ms`、`cluster_shape`（>0 渐强，如钟的擒纵先轻后重；<0 渐弱，如齿轮余响） |
| `sf.physics.impact` | `trigger`(event in) → `audio_out`(1)、`force_out`(1) | 物理岛（[physics-synthesis.md](physics-synthesis.md)）：撞击体 `velocity`(m/s)、`hammer_mass`(kg)、`contact_ms`（1 m/s 撞刚体的接触时长，换算成 Hunt–Crossley 刚度）、`contact_alpha`、`dissipation`；物体 `object_mass`、`source` table/harmonic/bar/membrane/bell、最多 64 个 `modeN_hz/t60/db`、`damping_slope`（阻尼律）、`glide_cents`（张力调制）、`beat_hz`、`radiation_size_m`、`position_jitter`；支撑面 `support_*`；噪声连续体 `noise_db`、`noiseX_db/_ms`（0 = 跟随阻尼律）、`noise_early_*`；`click_db`；逐次变化 `timing_jitter_ms`（单次时间偏移）、`contact_jitter`（每次敲击软硬不同）、`mode_jitter_cents`（每次敲击各模态音高微偏）、`wobble_cents` / `wobble_hz`（音高随机颤动）、`rate_wander`（周期过程的节奏慢漂）、`noise_jitter_db`（噪声各频段逐次变化）；`press_n` / `hold_ms`（落下后手的推力和时长）；过程 `pattern` bounce（`bounces`、`restitution`、`irregularity`、`gap_scale`）/ periodic（`rate_hz` 等与 `sf.excitation.periodic` 相同）/ crumple（`grains`、`grain_ms`）/ break（`fragments`、`fragment_spread`、`grain_ms`） |
| `sf.physics.friction` | → `audio_out`(1)、`force_out`(1) | 物理岛：探头 `speed`(m/s)、`pressure`(N)（均可逐样本自动化）及其 `_scale`、`probe_mass`；表面 `texture_depth`(m)、`grain_mm`、`roughness`、`tip_mm`；`motion` slide/roll；弹塑性摩擦 `mu_static`、`mu_dynamic`、`stribeck_speed`、`bristle_stiffness`、`bristle_damping_ms`、`viscous`、`friction_noise`、`friction_coupling`；`oversample`；物体、支撑面、噪声参数同 `sf.physics.impact` |
| `sf.effect.space` | `audio_in`(1) → `audio_out`(1) | 传播：`distance_m`（1/r、空气吸收）、`source_height_m` / `mic_height_m` / `floor_reflect` / `floor_lp_hz`（地面或桌面镜像源）、`room_size_m` / `wall_reflect` / `early_db`（早期反射）、`t60_low` / `t60_mid` / `t60_high` / `reverb_db`（三频段 T60 的晚期混响，与 `sf.effect.room` 共用）；可选 `stereo_out`(2) |
| `sf.filter.third_octave_eq` | `audio_in`(1) → `audio_out`(1) | 27 个 1/3 倍频程峰值滤波（56 Hz–22 kHz，与评分的频带对齐）`bandN_db` ±24 dB、`gain_db` |
| `sf.physics.liquid` | `trigger` → `audio_out`(1) | Minnaert 气泡（f = 3.26/r，阻尼 0.13/r + 0.0072 r^-1.5（r 单位 m），上扬 `rise`）：`pattern` drip / pour / stream / rain / splash / fizz，`rate`（可逐样本自动化）、`radius_min_mm` / `radius_max_mm` / `size_slope`、`bubble_db`、`impact_db`、`hiss_db`、`bubble_probability`、容器共鸣 `vessel_hz` / `vessel_q` / `vessel_harmonics`（一端开口管的 3、5 次谐波）/ `fill_time_s`、`splash_count` / `splash_ms`；`drop_variation`（逐滴差异）、`unsteady_db` / `unsteady_hz` |
| `sf.physics.aero` | `trigger` → `audio_out`(1) | `pattern` swing（Aeolian，`speed`、`swing_ms`、`diameter_mm`、`length_m`、`strouhal`）/ flow（Lighthill）/ cavity（Helmholtz：`volume_ml`、`neck_radius_mm`、`neck_length_mm`、`onset_speed`）/ fan（`rpm`、`blades`）；`tone_db`、`wake_db`；自然变化 `unsteady_db` / `unsteady_hz`、`wander_pct`（频率游动）、`asymmetry`（叶片不等）、`swing_peak` / `swing_variation`（挥动轨迹） |
| `sf.physics.blast` | `trigger` → `audio_out`(1) | `kind` gunshot / explosion / thunder；`energy_kg`（立方根标度）、`distance_m`、`height_m`、`ground_reflect`、`crack_db`（超音速子弹，相对 30 m 处枪口波）、`bullet_mps` / `miss_m`（决定激波提前量）、`variation`（逐发差异）、`reflections` / `reflect_db`（环境反射）、`rumble_db` / `rumble_s`、`debris`、`channel_km` / `pulses`（雷） |
| `sf.physics.engine` | → `audio_out`(1) | `kind` combustion / electric；`rpm`、`load`（逐样本自动化）、`cylinders`、`irregularity`、`misfire`、`pipe_length_m`、`gas_speed`、`muffler_hz`、`intake_db`、`mech_db`、`poles`、`pwm_hz`、`whine_db`、`pipe_q`（排气管共振锐度）、`hunting_pct`（转速慢速游动）、`unsteady_db`、`asymmetry`；每次点火的间隔按 `irregularity` 随机变化（循环间燃烧差异） |
| `sf.source.texture` | → `audio_out`(1) | 统计纹理：`bandX_db`（9 个倍频程）、`mod_rate_hz`、`mod_depth_db`、`coherence`、`grain_density`、`grain_ms`、`grain_db`、`drift` |
| `sf.source.tone` | → `audio_out`(1) | `waveform` sine / saw / square（polyBLEP）/ hum / buzz，`frequency_hz`、`level`、`mains_hz`、`noise`、`mains_wander` |
| `sf.effect.motion` | `trigger`、`audio_in`(1) → `audio_out`(2) | 声源驶过：`speed_mps`、`closest_m`、`pass_time_s`、`direction`、`doppler`、`air`、`running`（1 = 声源一直在响，0 = 触发后才发声） |
| `sf.effect.recorder` | `audio_in`(1) → `audio_out`(1) | 录音链：`lowcut_hz`（二阶高通）、`highcut_hz`（二阶低通，话筒与空气的高频滚降）、`drive_db`（响亮瞬态的软饱和）、`noise_db` / `noise_color`（房间底噪与自噪声）、`bandlimit_hz`（48 dB/oct 陡截止：编码器 / 采样率的频带上限） |
| `sf.utility.drift` | `audio_in`(1) → `audio_out`(1) | 强度的慢速随机起伏：`rate_hz`、`depth_db`、`flutter_hz` / `flutter_db`（5–30 Hz 的快速粗糙颤动） |

### 声音机制（设计文档 §4.1）

| 机制 | 节点 | 预设 |
|---|---|---|
| 冲击 | `sf.excitation.impact` + `sf.resonator.modal` | metal_*、material_impact、wood_block_knock、stone_hit、glass_tap |
| 摩擦 | `sf.excitation.friction` → 共振器 / 滤波器；对 `speed` 做自动化表达来回动作 | knife_sharpen、wood_drag |
| 气流 | `sf.source.wind`、`sf.source.crackle` | wind_gusts、campfire |
| 周期运动 | `sf.excitation.periodic` → 共振器；对 `rate_hz` 自动化表达启动/停止 | clock_tick、gear_machine |
| 振动 | `sf.resonator.modal`（谐波 / 梁 / 圆膜） | 所有共振类预设 |
| 复合事件 | 多个触发 + 多声源混合（节点图中编辑） | double_hit |
| 物理冲击（V0.7） | `sf.physics.impact`：接触力每个样本读取物体状态；弹跳 / 机构 / 揉皱 / 破碎过程 | 校准的撞击类预设、physical_ceramic_drop、physical_glass_shatter、physical_gravel_pour |
| 液体 / 气流 / 冲击波 / 机器 / 纹理 / 运动 | 见 [coverage.md](coverage.md) | physical_water_pour、physical_sword_swing、physical_thunder、physical_car_passby 等 |
| 物理摩擦（V0.7） | `sf.physics.friction`：表面轮廓上的法向微撞击 + 弹塑性粘滑；滑动或滚动 | chair_drag、physical_marble_roll、physical_metal_scrape |

这些节点都由节点种子派生随机流、样本精确、与处理块大小无关（有测试）。

**起伏深度的约定**：所有 `*_depth_db`、`unsteady_db`、`turbulence_db`、`flutter_db`、`hunting_pct`、`wander_pct` 都是**标准差**，由 [slow_noise.hpp](../dsp/native/slow_noise.hpp) 的单位方差慢噪声产生，不随采样率和速率变化；电平起伏不改变平均功率。

**噪声电平的约定**：白噪声按 √(采样率 / 48000) 归一化，可听频段的谱密度与采样率无关。

**平滑与自动化**：`LinearSmoother` 要在 `on_prepare()` 里 `configure()`、在 `on_parameter()` 里 `set_target()`，描述里的 `smoothing_ms` 要与实际一致。`ParameterEvent::ramp_frames` 为 0 是普通修改，为 N 表示在第 N 帧到达目标。`reset()` 会在音频线程上被调用，不得分配内存。

### 模态共振器模型

每个模态是二阶谐振器 `y[n] = 2r·cos(w)·y[n-1] − r²·y[n-2] + A_k·sin(w)·x[n]`，单位冲激响应幅度为 `A_k`：

- `ratio_k = base_ratio_k ^ (1 + 0.25·inharmonicity)`；bar 为自由梁 `(β_k/β_1)²`（1, 2.756, 5.404, 8.933…），membrane 为圆膜 Bessel 零点比（近似值）。
- `f_k = fundamental_hz · ratio_k · 2^(detune_k/1200)`，`f_k ≥ 0.49·sr` 的模态自动禁用（`W_MODES_ABOVE_NYQUIST`）。
- `T60_k = decay_s / ratio_k^(1.5·high_damping)`，`r = exp(−ln(1000) / (T60_k·sr))`。
- `A_k ∝ 1/k^mode_rolloff`，归一化为 `Σ A_k = 1`（峰值安全，响度用输出增益调整）。

（以下是旧的开环节点。V0.7 的 `sf.physics.*` 使用带物理单位的状态空间模态和闭环接触，见 [physics-synthesis.md](physics-synthesis.md)。）

冲击激励器输出单位面积 × `energy` 的半正弦脉冲，因此低阶模态的响应幅度约等于 `energy`，与接触时间无关；接触越长，高频激励越弱（越“软”）。这些都是**归一化的设计参数，不是物理标定量**。
