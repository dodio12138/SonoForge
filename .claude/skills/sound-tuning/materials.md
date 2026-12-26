# 材料配方

写进声源的 `params`。范围是起点，不是边界。标 ✓ 的来自被人听过、判为"像"的声音；没标的是物理估计。

## 三条通用规律

- **小而硬 → 短接触、高音；大而软 → 长接触、低音。** `contact_ms` 决定亮度，`fundamental_hz` 决定大小。
- **材料主要靠高音消失得多快来分辨**：`damping_slope` 木 9–16，石 5–10，铁片 2–9，粗铁件 1，薄钢、玻璃 0.1–1。
- **真实物体的高音又密又乱。** 复杂形状用 `mode_count` 20–40、`inharmonicity` 0.5–0.9、`position_jitter` 1、`mode_jitter_cents` 50–100，再给 `noise1k/2k/4k_db`（−10 到 −26，并设 `noise_db` 0）。模态少又整齐，就像小铃铛或电子音。

## `sf.physics.impact` 的材料参数

| 材料 | contact_ms | source / fundamental_hz | mode_count / inharmonicity | base_t60 | damping_slope | 其他 |
|---|---|---|---|---|---|---|
| ✓ 厚木板、木箱板 | 0.2–0.7 | bar 240–450 | 22 / 0.6 | 0.09 | 6–12 | noise1k −24、2k −24；support −12 dB、120 Hz、0.05 s |
| ✓ 木头断裂（一下） | 0.09 | bar 620 | 26 / 0.6 | 0.045 | 9 | click −16；noise1k −16、2k −11、4k −13、8k −20；noise_early_db 8、noise_early_ms 7 |
| ✓ 细木刺、碎屑 | 0.12 | bar 1100 | 20 / 0.6 | 0.022 | 8 | hammer 0.012、object 0.06；noise2k −16、4k −16 |
| ✓ 木箱体、空腔的闷响 | 1.2–2 | membrane 105–115 | 24 / 0.3 | 0.16–0.28 | 9–14 | hammer 2.5、object 6、click −80 |
| ✓ 粗铁环、铁件互碰 | 0.06 | bell 1050–2500 | 32 / 0.9 | 0.2 | 1.0 | hammer 0.09、object 0.25；noise2k −26、4k −24；support 不超过 −13 dB |
| ✓ 薄钢刃的颤鸣 | 0.025 | bar 1900 | 32 / 0.7 | 1.1 | 0.12 | tilt_db_oct 3 |
| ✓ 硬币 | 0.09 | bell 3300 | 20 / 0.6 | 悬空 0.45，贴着桌面 0.17 | 0.5–1.2 | hammer 0.007、object 0.02 |
| ✓ 铁皮、薄板（被固定住） | 0.3–0.4 | membrane 120–200 | 64 / 0.5 | 0.10–0.14 | 7–9 | noise1k −20、2k −11、4k −13 |
| ✓ 碎石、砂砾 | 0.12 | bar 1500–1900 | 14 / 0.7 | 0.022 | 2 | hammer 0.006、object 0.02；noise1k −22、2k −18、4k −18、8k −22 |
| ✓ 石头磕石头 | 0.12 | bar 1100 | 10 / 0.5 | 0.03 | 2 | hammer 0.2、object 3、click −14 |
| ✓ 松软的地、鞋跟 | 9 | membrane 70 | 8 / 0 | 0.07 | 30 | contact_alpha 2.5、hammer 1.5、object 20、click −80 |
| 厚重铁板、铁门 | 0.3–1 | membrane 90–180 | 40 / 0.6 | 0.6–1.5 | 1–3 | hammer 2–8、object 10–30 |
| 陶瓷 | 0.04–0.1 | bell 1200–3000 | 20 / 0.5 | 0.1–0.4 | 1–3 | |
| 玻璃 | 0.03–0.08 | bell 1500–4000 | 20 / 0.5 | 0.3–1.2 | 0.3–1 | 碎裂用 pattern break，再加落地碎片 |
| 橡胶、手、布 | 3–10 | membrane 60–200 | 8 / 0.2 | 0.05 | 20 | click −80 |

重量感来自 `hammer_mass`、`object_mass` 和较低的 `fundamental_hz`，**不是**来自加大 `support_db`：铁链的地面低频加到 +2 dB，就被听成"像石碑挪动"。

## 水（`sf.physics.liquid`）

- 气泡音高约 3.26/r kHz（r 是毫米）：1 mm → 3.3 kHz，3 mm → 1.1 kHz，11 mm → 300 Hz。
- **只有大气泡时，人听不出是水。** **重物砸进水里** ✓（石头落井）：splash，radius 0.7–11、size_slope 1.7、splash_count 320、splash_ms 420、impact_db 4、bubble_probability 1。
- 水花 ✓：再叠一层 `sf.source.texture`（1k −7、2k −6、4k −10，grain_density 700），0.15 秒内落下 8 dB，约 1 秒消失。
- 水珠落回 ✓：splash，radius 1.2–5、count 38、splash_ms 1100，晚 0.3 秒开始，轻 9 dB。
- **轻柔的水**（桨、手拨水）不要套上面这套，会像往水里扔石头。对照实验里被判"像"的做法：入水 splash_count 60、impact_db −16；拨水用低频 texture（250 Hz −9、500 −6、1k −8、4k −20）加 pattern pour、rate 75、radius 1.5–10；两下之间留出安静。✓
- 滴水：drip，radius 3–6。1.6–3.5 mm 的单滴是 1–2 kHz 的纯音，容易显得尖。
