# 音效覆盖范围

按日常声音的生态学分类（Gaver 1993：振动的是固体、液体还是气体，加上机器和统计纹理），列出每一类由哪种机制、哪个节点合成，以及有哪些示例预设。目标是让这套系统在机制层面能表达绝大多数音效；具体某个声音像不像，由校准和听测决定（见 [calibration.md](calibration.md)）。

| 大类 | 基本事件 | 机制（物理依据） | 节点 | 示例预设 |
|---|---|---|---|---|
| 固体 | 敲击、碰撞、放下 | 模态物体 + Hunt–Crossley 闭环接触 | `sf.physics.impact`（bounce） | 校准的放置、敲门类预设，`physical_ceramic_drop` |
| 固体 | 弹跳、滚落 | 重力飞行 2v/g、恢复系数 | `sf.physics.impact`（bounce） | `physical_ceramic_drop` |
| 固体 | 碎裂 | 断裂冲击 + 按尺寸缩放的碎片 | `sf.physics.impact`（break） | `physical_glass_shatter` |
| 固体 | 揉皱、碎石、散落 | 能量服从指数分布的微撞击流 | `sf.physics.impact`（crumple） | `physical_gravel_pour` |
| 固体 | 刮擦、摩擦、吱嘎 | 表面轮廓法向微撞击 + 弹塑性粘滑 | `sf.physics.friction`（slide） | `chair_drag`、`wooden_wall_rub`、`physical_metal_scrape` |
| 固体 | 滚动 | 球的轮廓低通 v/(πr) | `sf.physics.friction`（roll） | `physical_marble_roll` |
| 固体 | 钟、铃、金属回响 | 模态（拍频、张力调制） | `sf.physics.impact` | `small_temple_bell`、`sword_clash` |
| 液体 | 滴水 | 水面撞击 + Minnaert 气泡 f = 3.26/r | `sf.physics.liquid`（drip） | `physical_tap_drip` |
| 液体 | 倒水、灌满 | 气泡流 + 空气柱共鸣 c/4L 随水位上升 | `sf.physics.liquid`（pour） | `physical_water_pour` |
| 液体 | 溪流、水龙头 | 大量气泡 + 湍流 | `sf.physics.liquid`（stream） | `physical_brook` |
| 液体 | 雨落水面 | 撞击 + 部分成泡 | `sf.physics.liquid`（rain） | （可用 `rain` 模式组合） |
| 液体 | 溅水、落水 | 气泡爆发 | `sf.physics.liquid`（splash） | `physical_splash` |
| 液体 | 起泡、沸腾 | 大量微小气泡 | `sf.physics.liquid`（fizz） | （可用 `fizz` 模式组合） |
| 气体 | 风 | 幂律湍流频谱（`spectrum = turbulence`）+ 阵风 + 可选呼啸 | `sf.source.wind` | `wind_gusts` |
| 气体 | 挥动、破风、嗖 | Aeolian 涡声 f = 0.2·v/d，偶极 ∝ v³ | `sf.physics.aero`（swing） | `physical_sword_swing` |
| 气体 | 喷气、嘶嘶、蒸汽 | Lighthill U⁸ | `sf.physics.aero`（flow） | （可用 `flow` 模式组合） |
| 气体 | 吹瓶口、管子哨声 | Helmholtz 共鸣 + 边棱音起振 | `sf.physics.aero`（cavity） | `physical_bottle_blow` |
| 气体 | 风扇、螺旋桨 | 叶片通过频率 | `sf.physics.aero`（fan） | `physical_desk_fan` |
| 气体 | 枪声、爆炸 | Friedlander 冲击波，立方根标度，地面反射 | `sf.physics.blast` | `physical_gunshot`、`physical_explosion` |
| 气体 | 雷声 | 曲折通道上的 N 波序列 | `sf.physics.blast`（thunder） | `physical_thunder` |
| 气体 | 火 | 噼啪事件 + 燃烧噪声 | `sf.source.crackle` + `sf.source.wind` | `campfire` |
| 机器 | 钟表、齿轮、缝纫机 | 周期接触（擒纵、簇撞击） | `sf.physics.impact`（periodic） | `wall_clock`、`sewing_machine` |
| 机器 | 内燃机 | 点火脉冲 → 排气管共鸣 → 消声器 | `sf.physics.engine`（combustion） | `physical_car_rev` |
| 机器 | 电机 | 极通过频率啸叫、PWM、轴承 | `sf.physics.engine`（electric） | `physical_electric_motor` |
| 纹理 | 纸、布、树叶、背景 | 频带包络统计（McDermott & Simoncelli 2011） | `sf.source.texture` | `physical_paper_rustle`、`physical_leaves_wind` |
| 电气 | 嗡鸣、电流声 | 工频谐波、整流、电弧 | `sf.source.tone`（hum / buzz） | `electrical_buzz` |
| 运动 | 驶过、飞过 | 多普勒（可变延迟）、1/r、空气吸收、声像 | `sf.effect.motion` | `physical_car_passby` |
| 录音 | 话筒、录音机、房间底噪 | 高频滚降、低切、软饱和、底噪 | `sf.effect.recorder` | 整类校准自动加入 |
| 起伏 | 火势、风势、发动机的不稳定 | 慢速随机强度变化 | `sf.utility.drift` | 整类校准自动加入 |
| 空间 | 距离、房间、桌面 | 镜像源、早期反射、三频段 T60 | `sf.effect.space` | 大多数新预设 |

复合事件（脚步 = 鞋跟撞击 + 地面颗粒，开门 = 门轴吱嘎 + 撞击，倒酒 = 液体 + 玻璃共振）都由这些节点在节点图里组合出来。

**目前不覆盖：** 人声和动物叫声（需要声带激励加声道共振的发声模型），以及音乐乐器的演奏（模态和波导能做单个音，但没有演奏控制）。

**未校准：** 新增的液体、气流、冲击波、发动机、纹理、电气、运动这几类示例都还没有对照真实录音校准，参数按物理量手工设定。校准需要每类多段真实录音，见 [calibration.md](calibration.md) 和开源数据集调研。
