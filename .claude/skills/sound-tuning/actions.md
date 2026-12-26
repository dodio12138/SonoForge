# 动作配方

先写清楚有几个动作，每个动作一个声源。标 ✓ 的来自被判为"像"的声音。

## 单次撞击，然后弹跳
`impact` 的 bounce，`bounces` 4、`restitution` 0.5、`irregularity` 0.5 ✓。掉落速度 v = √(2gh)，1 米约 4.4 m/s。间隔太长用 `gap_scale` 0.45 ✓（板子翻倒比自由弹跳快）。弹不起来就加大 `object_mass`。

## 很多小东西一起落（碎石、链子、碎片、雨）
`impact` 的 crumple：`grains` 颗在 `grain_ms` 内随机落下，**力度从头到尾逐渐变弱**。
- 要持续或越来越强：每 0.15–0.5 秒重新触发一次，用 [时间, 速度] 逐次加大 ✓。
- 用 2–3 个 `fundamental_hz` 不同的声源，比例约 1 : 1.6 : 2.4 ✓。
- 结束后留几颗零星的：另一个声源，grains 9–14 ✓。没有它，结尾会像被剪断。
- 能听出一颗颗：每个声源每秒不超过约 130 颗 ✓；每秒几百颗就成了一片沙声。
- 同时排队的撞击不能超过 320 颗。

## 断裂、砸碎 ✓
1. 主体一声闷响。
2. **一串不均匀的硬脆断裂**：同一个声源触发 8–14 次，先密后疏，间隔 8–80 毫秒，力度 2–6 忽大忽小。例：0, .008, .021, .029, .048, .078, .085, .097, .14, .147, .186, .26, .35。
3. 碎屑：crumple，120 颗，520 毫秒。
4. 几块大碎片，**各用一个声源**，音高不同，各自弹跳，从 0.3 秒起错开。
细小的东西只需要 2 和 3，次数减少。只有闷响加噪声，会被评"没有破碎感"。`pattern: break` 断后立刻停振，单用太单薄。

## 慢速摩擦、吱呀（门轴、椅子、绳索）✓
用 `sf.physics.friction`，它自己会起振：motion slide、**source bar**（默认的 table 会忽略音高和余音设置）、pressure 20、mu_static 1.1、mu_dynamic 0.15、stribeck_speed 0.05、bristle_stiffness 2e5、object_mass 0.3、probe_mass 1、tip_mm 3、grain_mm 2、texture_depth 2e-6、contact_ms 0.5、friction_noise 0.25、inharmonicity 0.5、mode_count 20。
- 音高由 `fundamental_hz` 定，木门轴 300。木头 base_t60 0.09、damping_slope 9；金属门轴还没做对过：base_t60 0.22、damping_slope 3 时锁在 1.5 和 3 kHz 几条稳定的线上，像哨声，被评"不像"。
- **手不是匀速的**：`curves.speed` 要断断续续。每一声 0.1–0.55 秒，速度从 0.01 升到 0.07–0.13 再落回，中间留 0.05–0.3 秒空隙，长短不一；`fade` 在同一时刻起落，空隙里 −50。整个动作 5–9 声。
- 用两级 highpass（300 和 340 Hz）去掉闷撞，再用 lowpass 2600。
- 声与声之间加几下轻的"嗒"（impact，fundamental 260，轻 12 dB）。
- 用低于 200 Hz 的脉冲串代替：被评"像打鼾"。用锯齿波连续滑音：被评"太机械、太尖"。

## 快速摩擦（拔刀、撕、刮）✓
friction：pressure 4→9、speed 0.4→2.6 在 0.35 秒内加速、mu_static 0.35、mu_dynamic 0.3、friction_noise 1、tip_mm 0.1、probe_mass 0.03、contact_ms 0.03、texture_depth 6e-6。叠一层 `texture`（4k −9、8k −3、16k −6）随动作变响，才显得锐利。动作一停就要静，余音不超过 1 秒。

## 滚动、越转越快 ✓
每次碰触一个触发时间，间隔由 1/8 秒缩到 1/85 秒，力度逐渐减小、上下浮动 25%。再垫一层很轻的 `texture` 当滚动的细响。开头要有落下的一两声。

## 在空气里飞过 ✓
`sf.physics.aero` 的 swing：speed 55、swing_ms 260、diameter_mm 7、wake_db 0、tone_db −10，swing_peak 0.8 让最响处靠近命中的一刻。

## 颤动的杆、弦 ✓
bounce 触发一次，source harmonic、fundamental 82、mode_count 9、beat_hz 17、beat_depth 0.35、base_t60 0.9、damping_slope 3。不要用 periodic，那会变成一下下敲。

## 走路 ✓
每步三层：脚跟（crumple 140 颗 / 240 毫秒，力度 1.6）；0.13 秒后脚尖（150 颗，1.1）；0.24 秒后零星 14 颗；再加一声软的地面闷响。步距约 0.62 秒，前后差 10–20 毫秒。层与层要重叠，不然中间会断声。

## 有节奏的重复动作
每一下都写成单独的触发，间隔和力度各浮动 5–15%。机器才用 `periodic`。每一下内部仍有先后，例如入水、推动、带出水滴。

## 雷、爆炸
`sf.physics.blast`。远雷 ✓：distance 7000、channel_km 6、pulses 450、rumble_db 10、rumble_s 7，加起伏的 `fade` 和长混响（t60_low 5、reverb_db 12）。混响不够时会断成机关枪。
