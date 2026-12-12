# Mali-G2 驱动开发交接（2026-12-09 整理，迁移到 Windows + adb）

接手先读本文件、根目录 [AGENTS.md](../../AGENTS.md) 和 [driver/AGENTS.md](../../driver/AGENTS.md)。构建命令和回归测试的参数见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md)，设备端脚本见 [../device/README.md](../device/README.md)。旧的交接和历史记录已移到 [archive/](archive/)，那些内容只作背景，不是操作清单。

Policy marker: biblioklept

**整理说明（2026-12-09）**：正文已压缩为结论和关键数字。整理前的完整原文逐字节保存在 [archive/HANDOFF-2026-12-09.md](archive/HANDOFF-2026-12-09.md)，其中的相对链接以 `tools/docs/` 为基准。正文里的“详见 2.x”指快照里同编号的章节。编号 2.1–2.22 保持不变，新增 2.23。今后的新结论直接写在对应编号下，并注明日期。

## 0. 结论速查

接手先看这一节。数字和开关都有出处，细节在对应的 2.x 节。

### 0.1 现状

| 项目 | 值 |
| --- | --- |
| 代码 HEAD | 以 `git log -- driver` 为准。最近的驱动改动是 `PANVK_G2_CRC_BPP`（`f3fcb6b`，2.28，构建 exp72） |
| 日常包 | 文档里没有写 HEAD 对应的推荐包。test74（`cbb43fc`，`tools/artifacts/test74/`）的默认行为等同 test68 `flagsonly`（`647ee73`）。**2.5 和 2.11 之后多项默认已经改变（见 0.3），test68 和 test74 都不代表当前 HEAD 的默认行为。当前日常包待用户指定。** |
| 设备属性 | `debug.mesa.panvk.g2.diagnostics=0`、`kbase.max.inflight` 不设（默认 2，2.54）、`kbase.group.priority=-1`、`g2.vt.no.frag.wait=0`。残留的 `debug.mesa.panvk.debug=sync` 只在诊断开启时才生效 |
| 当前 A/B 状态 | 文档中没有记录进行中的 A/B。平板回来的检查单见 2.18，第 1、4 步已完成（2.20），其余见第 4 节 |

### 0.2 关键数字

LOR 同场景，主要对比 979.2 MHz 锁频（2.14、2.20）：

| 指标 | 我们 | 原厂 | 出处 |
| --- | --- | --- | --- |
| 帧率 | 26–30 fps（慢/快两种状态 27 / 30，2.20） | 59.7 fps（2.14），59.07 / 59.61（2.20） | 2.14、2.20 |
| 每帧 GPU_ACTIVE | 26.2 M 周期（26.7 ms） | 16.4 M 周期 | 2.14 |
| 每帧 ITER_FRAG_ACTIVE | 25 M | 15 M | 2.22 |

**最重要的两条（2.24、2.25）**：(1) LOR 自带的环境光遮蔽（用户设置 `ambient_occlusion=1`）每帧花我们 5.0 M 个 GPU 周期，原厂只花 1.74 M；真正关掉它是 26.9 → 31.5 fps（2.24 写的 48.5 fps 不对，那次连呈现 shader 一起丢了）。(2) 关 AO 以后差得更多：我们 20.7 M、原厂 14.75 M 周期。`PAN_G2_GCM_VN=1`（默认 0）把 AO 的重复计算合并掉，每帧 GPU_ACTIVE 27.19 M → 24.93 M（−8.3%，三轮交替）；帧率三轮平均 27.2 → 29.0，单轮波动比这个差值大。

**2.26 更正上面的基线**：单轮之间 13–16% 的 GPU 时间波动来自 DDR 频率（系统自己调，和驱动无关）。把 DDR 锁在最高档（`LOR_DDR=1`）后，同场景 979 MHz、`PAN_G2_GCM_VN=4`：我们每帧 GPU_ACTIVE 20.8 M，原厂 14.36 M（1.45 倍）；不锁时两边分别是 21.5–24.8 M 和 16.5 M。此后的 A/B 都要锁 DDR。我们的 GPU 多数轮次只忙 68–70%（帧间隔 ≈ GPU 时间 + 约 10 ms），原厂 88–100%。

原厂对我们的每帧比值（2.14）：FRAG_ACTIVE 1.66 倍，ITER_FRAG_ACTIVE 1.6 倍，EXEC_ISSUE_SLOT_ANY（指令发射）2.06 倍，EXEC_STARVE_ICACHE 3.98 倍，EXEC_MSG_STALLED_LSC 7.3 倍，MCU_ACTIVE 6.25 倍，TILER_ACTIVE 2.4 倍，L2 外部读写 1.36 倍。

**2.27**：`GCM_VN=4` 加 `UNIFORM_IF=8` 时每帧 GPU_ACTIVE 19.83 M，原厂 14.36 M（1.38 倍）。再叠 `ZS_PRELOAD=1`（−4.8%）、`FUSE_CSEL=1`（−1.5%）、`TIB_SIZE=65536`（−1.2%）各有收益，这五个都还是默认关。LOR 自带的 AO 和呈现 shader 单独拿出来计时，开了前两个开关以后和原厂持平；剩下的差距在场景 pass（片元 17.8 对 12.9 M，tiler 3.0 对 1.57 M）。原厂每个管线带一段每个 draw 跑一次的 pilot 程序，把只依赖 uniform 的计算搬出主 shader，但它平均只有 44 条指令（主 shader 的约 7%），不是差距的主要来源。

其他条件：

- LOR 不锁频、关闭 ADPF：19.7 fps（2.20，exp57）。原厂同条件 59.4 fps。
- LOR 不锁频、`PANVK_G2_ADPF=60` 加 `PANVK_G2_ADPF_THREADS=6`：36.5 fps（2.20）。
- TOTK 同场（979 MHz，2.2）：原厂 28.57，我们 21.3。2.11 之后默认配置为 21.4–21.7（exp23）。

**2.55、2.56 的现状（2026-12-11，默认配置，不设属性）**：LOR 锁 979.2 MHz、DDR 最高档每帧 15.6 M 周期、60 fps，原厂 14.36 M（1.086 倍）。不锁频时系统的逐帧调频已经接管（2.56），GPU 定在 979 MHz，日常 54–59 fps（原厂 59；我们没有余量，系统把 DDR 放低时掉帧），拉通知栏 50–53 fps、界面和原厂一样。TOTK 标题场景不锁频 14.6 fps，原厂 22 fps；同一锁定频率下每帧 GPU 周期是原厂的 1.5–1.6 倍（2.57：412.8 MHz 21.7 对 27.7 fps），片元迭代器和无迭代器时段各占差距的约一半和四成。

**2.62 的现状（2026-12-12，`PANVK_G2_BARRIER_SB` 3 和 `PANVK_G2_IRD` 27 默认开，不设属性）**：LOR 锁 979.2 MHz、DDR 最高档每帧 14.58 M 周期，原厂 14.36 M（**1.016 倍**；2.55 时 1.086 倍）。TOTK 标题场景 412.8 MHz、DDR 锁定每 quad `GPU_ACTIVE` 0.487，原厂 0.349（1.39 倍；这一节之前 0.531，1.52 倍），24.1 对 27.7 fps。LOR 剩下的差距全在片元迭代器；TOTK 是片元迭代器七成、tiler 两成。

**2.28、2.29**（979 MHz、DDR 锁最高档、每帧 GPU_ACTIVE）：五个开关一起是 18.37 M，原厂 14.22 M（1.29 倍）；再加 `PAN_G2_BDA_PUSH=5` 是 17.07 M（1.20 倍）。差的 4.15 M 里阴影 1.35、AO 0.48、bloom 等后处理 0.49、其余 1.83。阴影一项按另一种换算是 2.4，其余相应是 0.8（2.29）。TOTK 锁 DDR 后默认配置和原厂在 2% 以内（28.46 对 28.97 fps，没有交替跑）。LOR 两种配置扣除 GPU 忙时各剩 5.6 和 10.5 ms。若保留这样的空档，GPU 成本追平原厂时约为 40–50 fps（2.30）。

### 0.3 优化方向一览

“默认”列是代码里的默认值（已对 `driver/src` 核对）。“结果”列只写文档里的测量，合成测试和游戏测试分开标注。

| 方向 | 开关（默认） | 结果 | 详见 |
| --- | --- | --- | --- |
| VT→FRAG 共享 scoreboard | `PANVK_G2_SHARED_SB`（1） | 合成每通道 13.4 → 11.6 µs。与下面三项合计 TOTK +5%（exp11） | 2.3、2.5 |
| 应用派发后不 signal 计算队列 | `PANVK_G2_DISPATCH_NOSIG`（1） | 派发 2.9 → 0.16 µs（vendor 0.13） | 2.5 |
| 静默队列不 signal、不等 | `PANVK_G2_QUIET_SKIP`（3） | TOTK +3.6%（exp8，热缓存） | 2.5 |
| pass 不 signal | `PANVK_G2_PASS_NOSIG`（3） | 与上一行合计见 exp11 | 2.5 |
| 上面四项合计 | — | TOTK 21.9 对 20.9 FPS，约 +5%（exp11） | 2.5 |
| 屏障不等片元 | `PANVK_G2_VT_NO_FRAG_WAIT`（0，不安全） | 约 +2%，不采用 | 2.3 |
| 片元队列隐式只读失效 | `PANVK_G2_FRAG_IMPLICIT_INV`（0） | TOTK 在噪声内 | 2.3 |
| 连续屏障去重缓存刷新 | `PANVK_G2_FLUSH_DEDUP`（0） | 刷新 −60%，帧率在噪声内 | 2.3 |
| 延迟跨队列等待 | `PANVK_G2_LAZY_WAITS`（0） | 热缓存 TOTK 约 +1.7% | 2.4 |
| 只读缓存失效按目标阶段 | `PANVK_G2_INV_BY_STAGE`（1） | TOTK 约 +1%（2.9）；与 IRD 合计 +5%（2.11） | 2.9、2.11 |
| IRD 片元间屏障放宽 | `PANVK_G2_IRD`（11） | 位 3 与 INV_BY_STAGE 合计：TOTK 默认 21.4–21.7 对关闭 20.08–20.70（exp23）。位 2（7）不安全 | 2.7、2.11 |
| IRD 位 4（第一个屏障有等待者也放宽） | `PANVK_G2_IRD`（**27**，2.62 起） | 信号用推迟的 `SYNC_ADD` 时 LOR 无变化、TOTK 约 −3%（2.11）；改成共享 scoreboard 令牌后 LOR −4.5%、TOTK 持平 | 2.11、2.62 |
| 跨队列等待走共享 scoreboard 令牌 | `PANVK_G2_BARRIER_SB`（**3**，2.62 起） | TOTK 每 quad `GPU_ACTIVE` −8.2%，LOR 每帧 −2.9%（与 IRD 位 4 一起 −7.4%，到原厂的 1.016 倍）；无迭代器时间和 MCU 降到原厂水平 | 2.62 |
| 时间戳查询链只在推迟时遍历 | 无开关 | LOR 约 +13%（exp21 对 exp20，两边都开 ird=11） | 2.10 |
| 普通 BO 的 memory group | `PANVK_G2_MEM_GROUP`（10，0 关闭） | 合成 texelFetch 3.29 → 1.72 ms（vendor 1.60）。LOR 游戏内（DDR 锁频）：设 0 时每帧 GPU_ACTIVE 20.8 → 24.1 M（+16%），所以默认 10 是对的 | 2.1、2.2、2.26 |
| dma-buf 导入的 memory group | `PANVK_G2_IMPORT_GROUP`（0） | TOTK 与 present 无收益 | 2.8 |
| AFBC 渲染目标的 CRC（transaction elimination） | `PANVK_G2_AFBC_CRC`（0）、`PANVK_G2_CRC_BPP`（4） | 合成写回与 vendor 持平（RGBA8 和 RGBA16F 都是）。TOTK 略慢（21.86 对 22.14–22.17）。LOR：单开无变化，加 `CRC_BPP=8` 后跳过的 tile 数到原厂水平但整帧 +2.8%（读变多，原因未查） | 2.6、2.14、2.28、2.29 |
| 交换链的 CRC | `PANVK_G2_ANB_CRC`（0；2 只用于测量） | LOR 无收益（GPU_ACTIVE 约 +3%） | 2.21 |
| 交换链改用 AFBC | `PANVK_G2_WSI_AFBC`（0） | LOR 上 gralloc 仍给 linear，没有效果 | 2.18、2.20 |
| tile buffer 64 KiB | `PANVK_G2_TIB_SIZE`（0 为不覆盖，默认 32 KiB） | PTILES 降到原厂水平，GPU_ACTIVE 0.99，帧率不变（2.14）。DDR 锁频重测设 65536：每帧 GPU_ACTIVE −1.2%（2.27） | 2.14、2.27 |
| HSR 预处理 | `PANVK_G2_HSR`（0） | TOTK 比不开慢（20.73 / 20.43，2.2）。LOR 无收益，+10% 为噪声 | 2.2、2.23 |
| HSR 对有 discard 的片元 | `PANVK_G2_HSR_DISCARD`（0） | 剔除约 3.9 万图元，但 GPU_ACTIVE +9–12%，帧率无收益 | 2.23 |
| ZS 深度预载模式 | `PANVK_G2_ZS_PRELOAD`（0） | 计数器的 quad 和线程减少，帧率不变（LOR 28.10 / 29.80 对 28.22 / 28.52，2.12）。DDR 锁频重测设 1：每帧 GPU_ACTIVE −4.8%，片元线程、quad、late-ZS 测试数都落在原厂值上（2.27） | 2.12、2.27 |
| 写深度 shader 保留 early kill | `PANVK_G2_ZS_EXP`（0，不安全） | 没有有效结论 | 2.12 |
| push constant 指针常量预载进 FAU | `PAN_G2_BDA_PUSH`（0） | 锁 DDR 后 `=5` 是 −7.1%（LS 读 59 → 23 M，片元 −9%，tiler +0.44 M），两个构建上重复。2.19 的三个问题修了两个（旧值、分支外读取，2.37），每 draw 重拷没动，默认关。原厂对应的做法是 pilot 程序（2.27） | 2.13、2.27、2.28、2.29、2.37 |
| `x * frag_w * (1/frag_w)` 折成 `x` | `PAN_G2_FOLD_FRAG_W`（**1**，2.61 起） | TOTK 每 quad `GPU_ACTIVE` −2.2%，指令 −4.4%，FMA −8.3%；LOR 的 shader 不命中 | 2.61 |
| 三输入按位逻辑按真值表重建 | `PAN_G2_LUT3`（**1**，2.61 起） | TOTK CVT −2%，时间在噪声内；逐位精确，回放里没有变长的 | 2.61 |
| 不发 `ATEST` | `PAN_G2_NO_ATEST`（0） | TOTK 指令 −1%，时间看不出 | 2.61 |
| 常量偏移的 UBO 读标成可推测 | `PAN_G2_UBO_SPEC`（0） | 静态 CVT −1.9%，游戏里 TOTK +1.3%、LOR 持平偏差（拍平后原来跳过的读每个片元都执行）；位 2 变体持平 | 2.62 |
| 条件 uniform 的 if 不拍平 | `PAN_G2_UNIFORM_IF`（0） | LOR（DDR 锁频）设 8：每帧 GPU_ACTIVE −4.4%，指令发射 −11.6%（2.26）。2.11 的“不变（1.01）”是被 DDR 波动盖住了。阈值 2 / 4 / 8 结果一样（2.27） | 2.11、2.26、2.27 |
| uniform 重复计算提到入口块 | `PAN_G2_HOIST`（0） | 计数器不变，帧率在噪声内（2.15）。DDR 锁频重测：+0.7%，无收益（2.27） | 2.15、2.27 |
| 寄存器需求刚过档位时降档 | `PAN_G2_RA_TIGHT`（0） | ITER_FRAG_ACTIVE 1.01，帧率在噪声内 | 2.16 |
| 片元寄存器档位（只测量） | `PANVK_G2_FS_REGS_MIN`（0） | 全部声明 64 时 GPU_ACTIVE 0.98，不慢 | 2.16 |
| SSA 溢出余量 | `PAN_G2_SSA_SLACK`（2） | 调小只会更糟（2.4） | 2.4 |
| 只用一次的比较并入 CSEL | `PAN_G2_FUSE_CSEL`（0） | CVT −5%，LOR 帧率不变（2.20、2.22）。DDR 锁频重测：每帧 GPU_ACTIVE −1.5%（2.27） | 2.18、2.20、2.22、2.27 |
| 片元直接用 r0–r4 输入 | `PAN_G2_PRELOAD_DIRECT`（0） | LOR 帧率不变（2.20），指令发射 0.999 / 1.008（2.22）。DDR 锁频重测：+0.5%，无收益（2.27） | 2.18、2.20、2.22、2.27 |
| VS 只写 FS 用到的 varying | `PAN_G2_LINK_VARY`（0） | DVS 图元增加，外部写 −9%，帧时间不变（2.22）。DDR 锁频重测（和 `VARY_NOFS` 一起开）：每帧 GPU_ACTIVE +2.3%，tiler 少 0.5 M、片元多 0.5 M（2.27） | 2.22、2.27 |
| 没有 FS 的 draw 把 VARY_SIZE 设为 0 | `PANVK_G2_VARY_NOFS`（0） | GPU_ACTIVE、片元时间都是 1.00 | 2.22 |
| 晚期 GCM 打开值编号 | `PAN_G2_GCM_VN`（0，位 0 片元、位 1 其它、位 2 片元两种都编择优） | 位 0：LOR 每帧 GPU_ACTIVE −8.3%（27.19 → 24.93 M，三轮交替）。位 2（=4）：LOR −8.4%（同状态 27.07 → 24.80 M），指令发射 −12.3%；TOTK 的 7 个片元 shader 离线全部不采用，二进制和关时一样。合成回归 36/36。TOTK 游戏内未测 | 2.25、2.26 |
| 片元 shader 的 if 拍平上限 | `PAN_G2_SELECT_LIMIT`（0 = 沿用 64） | LOR（DDR 锁频）设 8：每帧 GPU_ACTIVE −3.8%，指令发射 −10.4%（2.26）。叠在 `UNIFORM_IF=8` 上没有额外收益，两者是同一件事（2.27） | 2.26、2.27 |
| ADPF 性能提示会话 | `PANVK_G2_ADPF`（0）、`PANVK_G2_ADPF_THREADS`（0） | 979 MHz 锁频 +19%（exp57，32.96 对 27.68）。不锁频 19.7 → 36.5 fps。TOTK 无收益。**默认待用户决定** | 2.20 |
| 在途数 2 | `PANVK_KBASE_MAX_INFLIGHT`（**2026-12-11 起默认 2**） | LOR 锁频 36 → 60 fps（栈 i + guard），默认配置 30 → 43；拉通知栏时界面比原厂差一档（2.56 的帧 fence 默认开以后和原厂持平） | 2.53、2.54 |
| 让系统的逐帧调频接管 | `PANVK_KBASE_FRAME_FENCE`（**2026-12-11 起默认 1**） | LOR 不锁频：GPU 定在 979 MHz，54–59 fps（跟 DDR 档位走；不接管是 51 或 60 两种状态，平均相当），SoC 低 5–15 °C；拉通知栏 14 轮没有慢档（不带标志 5 轮里 2 轮 28 fps）。TOTK 系统不接管，无变化 | 2.56 |
| 降低组优先级、缩短调度周期 | `PANVK_KBASE_GROUP_PRIORITY`（−1） | 没有收益 | 3 |
| BO 内存标志、提交结束刷新方式 | `PANVK_KBASE_MEM_SET/CLR`、`PANVK_KBASE_FLUSH_MODE`（0） | 合成测试 4% 以内。**`FLUSH_MODE=1` 在 LOR 里第 8 次提交卡死，内核软复位 GPU，游戏里不要再用** | 3、2.26 |
| 跳过 clear / copy（只测量） | `PANVK_G2_SKIP_OPS`（0） | 不能分账，游戏内容会变 | 2.12 |
| 屏障 kbase 同步对象归属（修复） | 无开关（`d0635cf`） | 修复复用 semaphore 时 present 拿到 −1 的问题。2.20 验证：exp42 early=64/64，exp55 early=0 | 2.19、2.20 |
| 间接 draw 后脏标记（修复） | 无开关 | 间接 draw 之后的直接 draw 读到副本数据。2.20 的 instbase 用例：exp42 FAIL，exp55 PASS | 2.19、2.20 |

### 0.4 不要重复做的实验

下面这些已经有结论，重做前先看对应的节。

- 深度预载 `PANVK_G2_ZS_PRELOAD` 的 1/2 模式（2.12）。“只预载有图元的 tile”是从计数器推出来的，不要再推一遍。
- LOR 上的编译器开关：`PAN_G2_HOIST`、`PAN_G2_PRELOAD_DIRECT`、`PAN_G2_FUSE_CSEL`（2.15、2.20、2.22）。计数器会变，帧率不变。这些都是 DDR 不锁时测的，小于 3% 的差别当时看不出来；`PAN_G2_UNIFORM_IF` 锁 DDR 重测后有 −4.4%（2.26）。
- 片元寄存器档位：全部 r64、`PAN_G2_RA_TIGHT`（2.16，平板 exp42）。
- push constant 常量预载 FAU（2.13）。
- 交换链的 CRC、交换链 AFBC、tile buffer 64 KiB、dma-buf group（2.8、2.14、2.20、2.21）。
- DVS 比例和 varying 大小（2.22）。
- LOR 上的 AFBC CRC（2.14）。
- 屏障缓存刷新的微调：`PANVK_G2_FRAG_IMPLICIT_INV`、`PANVK_G2_FLUSH_DEDUP`（2.3）。
- HSR 对 LOR（2.23）。HSR 对 TOTK 也已变慢（2.2）。
- 不锁频下的编译器开关 A/B。调频器会让结果跳 2–3 fps 档（2.20）。
- 调 kbase 组优先级和调度周期（第 3 节）。
- kbase 的电源参数 `idle_hysteresis_time`、`mcu_shader_pwroff_timeout`（2.26）：调大没有任何变化，“空闲掉电”不是原因，不用做 keep-alive。
- `PANVK_KBASE_FLUSH_MODE=1` 进游戏（2.26）：会卡死并触发 GPU 软复位。
- “同一构建的三种状态”（2.25、2.26）：就是 DDR 频率，不用再找驱动里的原因。
- `PANVK_G2_MEM_GROUP=0` 的游戏内对照，以及把 group 10 扩到 CPU-cached 池和增长堆（2.26）。
- “8 ms 空档”的来源（2.26）：LOR 每帧两次提交加在途数 1，不是驱动里哪一步慢。
- “静态指令数 3.6 / 3.7 倍”这种比值。它是静态指令的比值，不等于执行时间（见 0.5）。

### 0.5 还没解决、还没试过

- **2026-12-10 全库只读审计**：结果在 `docs/AUDIT-2026-12-10.md`（58 条，高 2、中 19、低 37；没有改代码，没有一条上机复现过）。默认配置可达、此前没记录、主代理亲自核过代码的三条：没有命令缓冲的提交提前 signal（`panvk_vX_gpu_queue.c:1651`）；v15 预载掩码把顶点 `ViewIndex`（r31）丢掉，multiview 读到旧值（`va_pack.c:1288`）；`lorbench.sh` 没有 trap，被 `lorstop.sh` 或 TERM 停掉后 DDR 锁频、测试属性、vendor 偏好都不还原。回归用例里深度/模板值没读回（`regress.sh:41`）、`vulkan_draw` 多帧只真正验了第一帧。修不修、先修哪些等用户决定。
未解决的根因：

- **（2.29 更新）开关栈之后差距是 1.29 倍，其中阴影部分最集中（发射 2.7 倍、CVT 4.5 倍），打开阴影时多跑的片元 shader 还没有离线对过。外部纹理读偏多也没查清。** 以下是之前的记录：LOR 片元每线程指令数约为原厂 2 倍（CVT、SFU、LS 读），来源未定。静态指令只差 1.03 倍，差距在动态分支和每线程的常量读取（2.12、2.15、2.17）。下一步是把实际 UBO 值代入 `replay_nir` 看剩下什么（2.17）。
- 1920×1280 类 pass 是指令发射打满（2.17）。3408×2272 类 pass 是写侧 L2 停顿，原因是线性交换链目标（2.17、2.20）。“照常着色但丢弃写回”的测量还没做（2.17）。
- TOTK 的前端差距（CSHWIF0_WAIT_BLOCKED 等）还没查清（2.3）。vendor 的 FAU 预载机制已确认是 pilot 程序（2.27），我们还没有对应实现。
- 进游戏的输入（TOTK 标题菜单之后）还没解决（2.2）。
- exp26（把 Mesa 磁盘 shader 缓存放到应用目录）的结果在文档中没有记录（2.11 写“验证中”）。
- 2.2 中的 `grp2`、`ytr1` 变体名文档里没有定义。

2.18、2.19 的审计中没修、默认路径上的问题（只按代码阅读，没有运行验证；列表全文在快照的 2.18、2.19）：

- `panvk_DestroyImage` 等待 GPU 空闲没有超时（2.18）。
- kbase 有两处错误路径的泄漏，`MAX_INFLIGHT` 的等待不看超时返回值（2.18）。
- SHARED_SB 的计数器溢出、出错不上报、tiler OOM 时卡在 `SHARED_SB_DEC`（2.18）。
- 每个带 signal 的提交都先建内核 fence；等导入 sync file 时每 1 ms 轮询；`vkWaitSemaphores` 的 `WAIT_ANY` 空转（2.19）。
- 事件线程从 seqno 到位到 `csf_wait` 返回的延迟没有测过。在途数为 1 时它直接变成 GPU 空闲，平板回来值得量一次（2.19）。
- blend shader 从 r29 读 sample ID，但片元 shader 的寄存器分配没有保留它，寄存器用满时可能被覆盖。2.18 认为 `PAN_G2_PRELOAD_DIRECT` 模式下改为保留。默认路径是否要修，待定（2.18）。
- `PAN_G2_BDA_PUSH`：2.19 的旧值和分支外读取两个问题已修并有用例（2.37）。剩每个 draw 重新分配并拷贝；subpass 依赖代替屏障的写法没有覆盖。它是最大的一项已测收益（−7.1%，2.28），默认开不开等用户决定。
- `PANVK_G2_CRC_BPP=8` 打开后读变多的原因（2.29）。

没有上平板或没有覆盖的测试：

- `PAN_G2_PRELOAD_DIRECT`、`PAN_G2_FUSE_CSEL`：MSAA 加 blend shader、多 RT 没有测（2.20）。`CSEL.f32` 的结果是否正确没有明确记录（2.18）。alpha test 的记录没有（2.18）。
- `PANVK_G2_IRD` 乒乓测试、`PANVK_G2_TILER_MAX_CHUNKS=8` 下的 SHARED_SB 回归（2.18 检查单第 5 步）未做。
- `PANVK_G2_ANB_CRC=1`：平板上还没有真正建出 CRC 的应用跑过（2.21）。
- `PANVK_G2_WSI_AFBC=1`：LOR 上无效，其他应用未测（2.20）。
- 片元 shader 的 r64 测试里约 55% 的低档 warp 是 frame shader（预载），`PANVK_G2_FS_REGS_MIN` 没有覆盖到它（2.14、2.17）。

需要核实的记录冲突（已在正文中注明，未自行裁决）：

- TOTK 基准场景：2.2 写“标题菜单”，2.4 写“过场动画”。
- 静态指令比值：2.15 写“约 3.6 倍”，2.22 认为静态比值不能代表执行时间，原来的“3.7 倍”不成立。两处都不作为依据。
- `PANVK_G2_TIB_SIZE` 代码默认值为 0，文档写“默认 32 KiB”。按 2.14 的写法理解为“0 表示不覆盖”，未核对 `pan_props.c` 的 0 分支。

### 0.6 等用户决定

- `PANVK_G2_ADPF` 和 `PANVK_G2_ADPF_THREADS` 要不要默认开（2.20）。依据：LOR 不锁频 19.7 → 36.5 fps，9 分钟持续测试 20.31 → 35.76 fps，TOTK 无收益也无变差。这是调频策略，按文档约定要先问用户。
- 在途数：LOR 每帧提交两次（场景、呈现），在途数 1 时第二次提交要等第一次跑完，录制和 GPU 完全串行，GPU 只忙约 70%（2.26）。按 DDR 锁频后的 GPU 成本，重叠起来是 32 → 约 45 fps，但之前在途数 2 时安卓界面会卡。要不要再试（例如只按“帧”计数），由用户决定。
  - 2026-12-10 按现在的成本重算（979.2 MHz）：原厂 59 fps × 14.36 M = 每秒 847 M 周期，GPU 利用率约 86%；我们开关栈 i 加 guard 在 41.6–45.8 fps × 15.84 M，利用率 67–74%。帧时间约等于 GPU 段 16.2 ms 加 CPU 录制段约 6–8 ms。把每帧成本追平原厂（−1.5 M）只到约 44–48 fps；CPU 段和 GPU 段重叠起来按现在的成本就是约 60 fps。所以现在帧率上最大的一块是重叠，不是每帧成本。当初“在途数 2 界面会卡”是在每帧 26 M 周期（锁频下 GPU 一直满载）时观察到的；现在每帧 16 M，不锁频（上限 1593.6 MHz）时 60 fps 只占约六成，界面是否还卡没有重测。这是推算，没有上机验证；做不做仍由用户决定。
  - **2026-12-10 用户同意重测**（只是重测，默认值不动）。脚本：`work/lor-if104/chain-if104.sh`（配 `sgif-p2.sh`、`device/uijank.sh`），只过了 `sh -n`。
    - **只有两档**：1（默认）和 2。`-2`（带 signal 的提交只等上一个带 signal 的提交）对 LOR 等同于 1：LOR 每帧两次提交都带 signal（`work/lor-pass37.log` 的 `submitstat`：`per_s` 等于 `signalling_per_s`），第二次还是等同一帧的第一次。对每帧提交两次的 LOR，在途数 2 正好是“领先一帧”。
    - A 段：锁 979.2 MHz 加 DDR，抓计数器，两轮交替，得帧率、每帧 `GPU_ACTIVE`、利用率。
    - B 段：日常条件（不锁频），每档各跑不带和带界面负载两种。界面负载是采样窗口里拉 12 次通知栏（`lorbench` 新加的 `LOR_SAMPLE_HOOK`），读 `dumpsys gfxinfo com.android.systemui` 的掉帧比例和分位数；同一档带不带负载的帧率对比用来确认拉通知栏时游戏没有停渲染。参照：不开游戏时的界面（`ui-idle`）、原厂驱动跑游戏。
- 是否限制核数（`create_group` 的 `shader_core_count`），留给系统界面余量。这和“不再调参”的约定冲突，做之前先问用户（第 4 节）。
- 日常包：当前 HEAD 之后要用哪个构建作为日常包（0.1）。
- 测出收益的五个开关要不要默认开：`PAN_G2_GCM_VN=4`、`PAN_G2_UNIFORM_IF=8`、`PANVK_G2_ZS_PRELOAD=1`、`PAN_G2_FUSE_CSEL=1`、`PANVK_G2_TIB_SIZE=65536`。LOR 合计 −7.3%（相对前两个已开的基线；2.27、2.28）。TOTK 上前两个是中性（2.27），后三个没有在 TOTK 上锁 DDR 测过；`FUSE_CSEL` 的 MSAA、多 RT 用例没测（0.5）。
- LOR 应用自己设的 `MESA_SHADER_CACHE_MAX_SIZE=256M`：三种以上编译器配置交替时缓存会互相挤掉（2.27）。这是应用侧的设置。

## 1. 工作约束（用户明确要求）

- **只修驱动。** 目标只有 Mali-G2-Ultra-NX（Valhall v15，XRing O3）。上游 `src/panfrost` 对 AI 的限制不适用于这个 fork。
- **随时 commit push** 到 `origin/main`（`https://github.com/freefrank/mali-g2-panvk.git`）。不要 force-push，不要重写已推送的历史，不要向 Mesa/GitLab 提交或评论。提交标题优先用用户原话，正文带 `Generated-by: LLM` 和 `Policy-marker: biblioklept`。
- **性能是主线。** 原来这里写着“不要再调在途数、组优先级、按帧限流这类参数，直接攻 3 倍差距”。2026-12-10 用户同意重测在途数，随后说“不需要询问我，你自己独立决定”；2026-12-11 重测后在途数默认值改成了 2（2.53、2.54），这是 Claude 自己的判断，改回去设 `debug.mesa.panvk.kbase.max.inflight=1`。组优先级重测过，没用（2.53）；按帧限流（`-2`）对 LOR 等同于 1，没再动。
- 用户在玩游戏或反馈整机卡时，不要并行跑合成 GPU 测试。
- 诊断默认关闭，排查完要恢复。
- LOR 诊断 APK 不要卸载重装，否则会丢私有数据和存档。
- 测帧率必须同一天、同一位置先测基线，用 LOR 日志里的 `frame=` 算平均值，不要目测。同一个驱动在不同日子能差 40%。

### 1.1 测量注意事项（集中）

这些是踩过的坑。每次 A/B 之前先过一遍。

- **同一天、同一位置先测基线，轮换 A/B 顺序。** 轮次先后会带来 1–2 fps 的偏差，先跑的那一轮偏快（2.14、2.13）。判断收益时以每帧计数器为主，帧率为辅（2.14）。
- **先预热，再看 skipped 和 building。** pipeline 和 shader 缓存一换驱动就作废。没有预热的轮次会跳过 draw，帧率虚高（2.4）。TOTK 日志每 2 s 的 `[vk] t=` 行里 `skipped` 必须是 0（`chain-exp3.sh` 统计）。LOR 日志里 `building=` 必须是 0（2.13、2.20）。
- **换驱动库会让 LOR 管线缓存失效。** exp42 和 exp55 不能交错跑，要分块，每块先预热。只改编译器 key 的构建（PD、FC）可以交错（2.20）。
- **锁 GPU 频率，并注意 CPU 调频。** 不锁频时，单轮帧率主要取决于 GPU 和 CPU 簇（policy4）的调频状态。LOR 分快、慢两种状态，A/B 要按状态分组（2.20）。`gpufreq_usage` 那一行不动，只说明 GPU 没下电，不是原因（2.20）。锁定用 `gpufreq_core` 的 979.2 MHz。`gpufreq_top` 的 sysfs 标称值不能直接当频率用（2.14）。
- **锁 DDR 频率。** `LOR_DDR=1 sh lorbench.sh …` 在这一轮里把 `ddr_devfreq` 的 `min_freq` 抬到最高档，结束后恢复。不锁时 DDR 在 4200–9600 MHz 之间跳，我们和原厂的每帧 GPU 时间都跟着变 13–16%，比大多数开关的效果大（2.26）。链脚本被 `kill -9` 时不会恢复，要手工写回 836000000。
- **计数器按每帧或每三角形归一。** 每帧 GPU_ACTIVE 和 ITER_FRAG_ACTIVE 的重复性在 2% 以内（2.14）。不同场景之间要先归一（2.12、2.17）。
- **后台 GPU 负载。** 平板空闲时 Wallpaper Engine（`io.wallpaperengine.weclient`）一直在用 GPU。计数器要覆盖整个采样窗口，并减去空闲基线。壁纸被遮住时停止，Settings 在前台空抓 GPU_ACTIVE 约 200 万（2.13）。LOR 全屏时不受影响（2.13）。
- **合成测试的限制。** `vulkan_tiles` 的 tiles.frag 适合做 pass 耗时对照，不能用来判断 shader 质量（2.16）。`tilescnt.sh` 每秒的片元线程只有满屏的约 3%，写回也可能被 CRC 跳过（2.16）。抓计数器要让负载覆盖整个窗口（2.13）。
- **LOR 的 Mesa 磁盘缓存只有 256M。** 应用自己设的上限，已经满了。一条链里交替三组以上编译开关会互相挤掉缓存，每一轮都在后台重编（`building>0`）。每帧 GPU_ACTIVE 不受影响，帧率和 CPU 侧的观察不可信。一条链最多两组设置，或者每组先预热到 `building=0`（2.27）。
- **无人值守时游戏可能起不来。** LOR 在启动时崩过一次，`lorbench` 的按键发到了前台的别的应用上。脚本现在连续 8 次查不到游戏进程就停（2.27）。新写的设备脚本只要发按键，都要先确认前台是目标应用。
- **单 shader 计时用斜率。** `vulkan_fsrun` 每次提交有 0.1–1 ms 的固定开销，用两个 pass 数之间的差算每个 pass 的时间；输入是合成的，带分支的 shader 在游戏内容下会更便宜（2.27）。
- **LOR 的纹理特化缓存。** 2.11 之前，文档中所有 LOR 测量里，大部分 draw 跑的都是通用 shader，纹理 info 没有特化。2.11 之后的数字要先确认 `building=0`（2.11）。
- **TOTK 的场景。** 2.2 和 2.4 对基准场景的描述不一致（见 0.5）。比较时要写清楚用的是哪个画面。
- **TOTK 显存。** 必须用 `tools/device/totkbench.sh`，它带显存看门狗（2.1）。
- **工具的坑。** toybox grep 不认 `\|`，过滤要用 `grep -E` 或分两条管道（2.20）。`.gitattributes` 让 `*.sh` 和 `*.py` 保持 LF。Windows 端不要用会把换行改成 CRLF 的编辑器保存设备脚本（6.3）。
- **设备连接。** 平板的无线调试端口断网后会变。用端口扫描（30000–49999）找（2.1）。2.20 时端口为 34275，2026-12-11 起为 34765，`st-send.sh` 和 `tablet-st-scan.sh` 已改。
- **内存。** 2.14 的 CPU 采样时整机可用内存只有约 470 MB，swap 用了 5.3 GB。这种状态下的数字要注意。

## 2. 实验记录（2.1–2.61）

每节先给结论。旧实验的细节和原始数字见快照中同编号的章节，新增实验附有对应证据路径。

### 2.1 2026-12-07 夜间自动模式（memory group 等）

- **memory group**（`7767ec5`）。CSF 上普通读写 BO 默认 group 10（`PANVK_G2_MEM_GROUP`，代码默认 10，0 关闭）。图像和 TRANSFER_DST 缓冲由 vendor 分配在 group 10，storage 缓冲在 12，CPU-cached、tiler heap、着色器代码在 0。合成测试（979 MHz）：texelFetch 3.29 → 1.72 ms（vendor 1.60），写难压缩噪声 1.74 → 1.30 ms（vendor 0.84）。游戏内没有 group 开关的同场对照（见 2.2）。
- **撤回**：`fcb1b38` 的“采样 YTR 慢”是误判，慢的是往 AFBC 渲染目标写难压缩内容，纹理采样本身与 vendor 持平。
- **TOTK 显存泄漏**已修（`6e1d416`，WLS/TLS 全设备共享），稳定在约 1.5 GiB。
- **工具**：vendor 命令流用 `tools/build/bin/libtrace_ioctl.so` 抓；分析用 `tools/trace_fragment.py`；分配标志从 `ioctls.jsonl` 的 nr 59 解析。

### 2.2 2026-12-08 TOTK 计数器、UBO、HSR

- **基准场景**：`totkbench.sh` 用 `LARECOMP_NO_LAUNCHER=1` 启动，停在标题菜单（动态背景）。2.4 把同一基准写作过场动画（见 0.5）。进游戏的输入没有解决（见 0.5）。
- **同场对比**（979 MHz 锁频，`totkab.sh`，每次 40 s）：vendor 28.57 FPS，grp2 21.30，ytr1 19.78（ytr1 平均只有 938 MHz）。
- **HSR 预处理（TOTK）**：`debug.mesa.panvk.g2.hsr=1/2` 生效（FRAG_WARPS_PRE_PASS 非零），但每帧只剔除约 15 万个 quad，主通道被预处理卡住约 3000 万周期。20.73 / 20.43 FPS，比不开慢。
- **差距分布**（每帧，vendor 对我们）：GPU_ACTIVE 14.2M 对 26.3M；ITER_FRAG_ACTIVE 7.5M 对 12.5M，占差距约 41%；GPU 活跃但没有迭代器在跑的时间 4.5M 对 10.2M，占约 46%。片元全部追平也只到约 24 FPS。另一半在命令流和前端（MCU_ACTIVE 2.5 倍，CSHWIF0_WAIT_BLOCKED 19 倍），还没查清。
- **UBO 读取**（`fixtures/tiles_ubo.frag`，每像素 N 个 vec4）：N=0/16/32 时我们 1.73 / 4.59 / 8.56 ms，vendor 1.58 / 2.10 / 3.51 ms（`fixtures/tiles-ubo-vendor-vs-grp2.txt`）。我们每次读都是一条 LD_PKA。vendor 的片元 FAU 在提交时为 0，由 GPU 执行时写入；推测是配套的 pilot 程序，未确认。按合成测试折算，TOTK 标题画面的 UBO 读约 1 ms/帧，优先级低于着色器质量。
- **每通道固定开销**（`tools/device/tilescnt.sh`）：我们 13.2 µs/通道（去掉通道间 barrier 为 11.5 µs），vendor 5.4 µs。共享 scoreboard 当时视为有挂死风险，未尝试；2.3 后来实现。
- **TOTK 着色器统计**：`debug.mesa.panvk.g2.dump.bin=1` 把着色器写到 `Download/panvk-bin`，用 `tools/v15_bin_stats.py` 按 `isa-v15.xml` 解码（现成反汇编器只支持 v9–v14）。标题画面片元中 MOV 占 13%（7745/59144），其中 6 成以上是给消息指令拼连续寄存器的搬移。LD_PKA 占 4.8%。
- **进游戏**：没有解决。触屏、按键都不生效，`LARECOMP_INPUT` 的格式未知（见 0.5）。

### 2.3 2026-12-08 着色器质量、共享 scoreboard、每通道开销

- **RA MOV 偏好**（`261db53`）：TOTK 片元 MOV 减 31%。**FAU 常量成对**（`2d693c0`）：片元 MOV+MOV_IMM 7177 → 5326。两项在 TOTK 上都在噪声内（20.5–21.1 FPS）。片元只占 GPU_ACTIVE 的一半，发射槽少 6.5% 最多值约 3%，FPS 分辨不出来。
- **帧时间构成**：in-flight=1 时帧时间约等于 CPU 加 GPU。vendor 28.57 FPS（35 ms）里 GPU_ACTIVE 14.5 ms，我们 21.3 FPS（47 ms）里 26.9 ms。
- **屏障不等片元**（`PANVK_G2_VT_NO_FRAG_WAIT=1`，不安全）：约 +2%，不采用。
- **共享 scoreboard**（`PANVK_G2_SHARED_SB`）：照 vendor 做法实现。合成每通道 13.4 → 11.6 µs（−13%），渲染结果正确。TOTK 属性开启时 21.22 / 21.21 对 20.70 / 21.42，计数器前后差在 2% 以内。当时看不出收益；2.5 起默认开。
- **计数器里未解释的大头**（每帧，我们对 vendor）：CSHWIF0_WAIT_BLOCKED 12.7M 对 0.68M，EXEC_INSTR_CVT 2.87 倍，LS_MEM_READ_FULL 15 倍，LS_MEM_WRITE_FULL 5.7 倍，BEATS_RD/WR_LSC 3.3 倍，EXEC_STARVE_ICACHE 2.1 倍，L2_SNP_MSG_IN 24 倍，L2_RD_MSG_IN_CU 157 倍。
- **刷新和屏障**：TOTK 每帧约 165 个渲染通道、550 个屏障，约 1600 次 FLUSH_CACHE2。vendor 每通道也有约 3 条 FLUSH_CACHE2，所以刷新条数本身不解释差距。`PANVK_G2_FRAG_IMPLICIT_INV` 和 `PANVK_G2_FLUSH_DEDUP` 在 TOTK 上都在噪声内（2.3）。
- **屏障类型**（seq1 诊断）：几乎全是不带资源的全局内存屏障。每帧约 158 个 `M:780>780`、128 个 `M:700>80`（模拟器的纹理屏障，反馈环）、108 个 `M:10000>10000`、103 个 `M:10000>780`、14 个 `M:10000>4000`。驱动没法按资源缩小范围。
- **最大的两个片元着色器**：`4-9c431eee`（7450 条，像是间接下标被展开成 if-else 树）和 `4-0ea21a4a`（6245 条，局部数组放在 scratch）。哪个热还没测。

### 2.4 2026-12-08 帧率曲线、跨队列等待、GPU heap

- **帧率曲线**：TOTK 的基准是过场动画（日志 `cutscene: presents held at 30 fps`）。前约 14 s 双方都跑满 30 FPS。t≈15 s 起 vendor 降到约 28，我们降到约 20。掉帧时我们的 GPU 映射多出一块 55296 KiB（大栈档位的 TLS）。片元 shader `tls 3024 scratch 256 spills 990 fills 2365`。
- **跨队列等待按对拆分**（`PANVK_G2_BARRIER_SKIP_PAIRS`，只测量）：只去掉 VT 等 FRAG（x01，与 x21 一起去）有效，约 +5%。`PANVK_G2_LAZY_WAITS` 就是为了合法地拿到这部分而加的，热缓存下约 +1.7%（21.19 / 21.62 / 21.28 对 21.04 / 20.51 / 21.17）。默认关。
- **GPU heap**：游戏的 `LARECOMP_VK_MEMFD=1` 在这颗 SoC 上不可用。把 guest heap 放进导出的非缓存内存后，原子访问报 SIGBUS；换成缓存的 system heap 又没有一致性。默认 auto 模式回退到上传路径。复核 TOTKDroid 的 `runtime/nvn/vulkan/exec.c:1660`，`stat_upload_bytes` 在分配上传区间时累加申请大小。按该指标，原厂每帧分配 34.00 MiB，PanVK 为 33.94–33.98 MiB。实际 CPU 拷贝字节数和耗时需要另测。
- **kbase 内存导出**（修复）：可导出的分配改从 `/dev/dma_heap/system-uncached` 申请，`vkGetMemoryFdKHR` 可以用。游戏的探测结果改为 opaque 和 dma-buf 都能导出、映射（exp1）。
- **更正**：3948dae 说的“TOTK 21 → 28 fps”是测量假象。pipeline cache 一换驱动就作废，exp2 每轮都是冷编译，基准窗口里每 2 s 跳过 1200–1700 个 draw。以后 A/B 必须先预热，并确认 `skipped=0`（1.1）。
- **寄存器溢出的根因**：SSA spiller 之后，LCRA 还要再溢出几百轮（fs-5 395 轮，vs-1 550 轮）。修复后循环回边的 phi 直接写进槽：fs-5 的 tls 3680 → 2704，fills 2970 → 2549；vs-1 的 tls 2816 → 1904；全语料 TLS 21856 → 19680。编译时间也减半。但帧率不变（exp4：vendor 28.69 / 28.74 / 28.12，exp4 20.72 / 20.84 / 20.47，exp2 20.87，都是 skipped=0）。溢出最重的 shader 不在热点上。
- **游戏自带 GPU profile**（`LARECOMP_GPUPROF_SLOW`，`tools/totk_gpuprof.py`）：每帧 GPU 忙碌时间 vendor 8.4 ms，我们 15.4 ms。小 pass 2.85 → 5.09 ms，大 pass 3.85 → 6.35 ms，present 0.78 → 2.02 ms，dispatch 0.50 → 1.26 ms。每个 pass 的固定开销约多 20 µs，每帧约 140 个 pass。
- **60 fps 设置**：`files/totkrecompandroid.ini` 中 `frame_rate=60` 已开，基准场景是过场动画，游戏自己限制在 30。

### 2.5 2026-12-08 同步指令的固定开销

- **派发微基准**（`tools/vulkan_dispatch.c`，`tools/device/dispatchlat.sh`，979 MHz，每次派发的 GPU µs）。模式 0 无屏障，模式 2 是 ALL→ALL 屏障，模式 3 是每 4 次派发加一次模式 2 的屏障：

  | 配置 | 模式 0 | 模式 1 | 模式 2 | 模式 3 |
  | --- | --- | --- | --- | --- |
  | vendor | 0.13 | 0.94 | 1.15 | 0.37 |
  | 基线 | 2.9 | 6.0 | 23 | 9.2 |
  | `QUIET_SKIP=1` | 2.9 | 6.0 | 14.5 | 7.1 |
  | `QUIET_SKIP=3` | 2.9 | 6.0 | 8–9 | 4.9 |
  | `DISPATCH_NOSIG=1` | 0.16 | 3.15 | 19–21 | 4.6–5.3 |
  | 两个都开 | 0.16 | 3.15 | 4.7–5.2 | 1.45 |

- **SYNC_ADD 每次约 2.8 µs**：上游每次派发后都在计算队列的同步对象上做一次 signal。屏障本身会先排空计算队列，所以这次 signal 是多余的。`PANVK_G2_DISPATCH_NOSIG` 只对应用的 `vkCmdDispatch*` 生效。
- **只读缓存失效每次约 3 µs**。TOTK 每帧约 1600 次 FLUSH_CACHE2，分布在三个队列上。
- **跨队列等待的代价在被等的一方**：有队列阻塞在 SYNC_WAIT 上时，计算队列每次派发多花 5–10 µs。`QUIET_SKIP=3` 把空闲队列的等待推迟到它真正需要时。
- **TOTK 热缓存 A/B**（exp8）：`QUIET_SKIP=3` 21.81 / 21.27，关闭 20.79 / 20.76 FPS，约 +3.6%。
- **每个 pass 的同步**（`tools/device/passlat.sh`，`vulkan_tiles` 64×64，979 MHz，每 pass µs）：

  | 配置 | 无屏障 | 附件屏障 | LOR 型屏障 |
  | --- | --- | --- | --- |
  | vendor | 5.3 | 6.6 | 16.7 |
  | 基线 | 13.3 | 15.3 | 33.9 |
  | 共享 SB | 11.9 | 13.5 | |
  | 共享 SB + PASS_NOSIG=3 | 7.0 | 11.5 | 26.3（加 QUIET=3） |
  | 再加 LAZY 规则的 VT→FRAG 推迟 | 7.0 | 11.5 | 16.0 |

- **四个开关一起**（exp11，36/36 回归）：TOTK 21.91 / 21.90 / 22.09 对 20.95 / 20.89 FPS，约 +5%，截图一致。exp12 起 `SHARED_SB`、`PASS_NOSIG=3`、`QUIET_SKIP=3`、`DISPATCH_NOSIG` 默认开启（代码默认值与此一致）。

### 2.6 2026-12-08 AFBC CRC、LOAD pass、TOTK 屏障对

- **AFBC 写回慢一倍是 CRC 造成的测量差**。vendor 在 AFBC 目标上开 CRC，跳过内容没变的 tile。`PANVK_G2_AFBC_CRC=1`（exp13，默认关）后，噪声 898 µs，tiles.frag 1850–1903 µs，与 vendor 持平。TOTK 上开 21.86（skipped=17）、关 22.17 / 22.14。游戏画面每帧都在变，CRC 只增加开销，保持关。
- **LOAD pass**：我们 13.8 µs/pass（vendor 6.3）。多出来的是 `cmd_init_render_state` 给每个 LOAD pass 加的“附件写→片元采样读”屏障，它排空片元队列并失效纹理缓存。TOTK 有 77% 的颜色 pass 和 92% 的深度 pass 是 LOAD。
- **TOTK 的屏障对**（`MALI_G2_TILES_TOTK_BARRIER=1`）：vendor 每 pass 6.4–6.6 µs，与无屏障相同。我们 17.6 µs（CLEAR）、19.9 µs（LOAD）。
- **vendor 的做法**：片元队列两个 pass 之间没有 FLUSH_CACHE2，只有 `SHARED_SB_DEC`。RUN_FRAGMENT2 的 `FLAGS_3` 是 `IRD serialize = Image region`，第一个 pass 还带 `IRD tile writeback wait`。IRD 缓冲指针是本 pass 所有输出缓冲的地址。推测硬件按图像区域让后面的读等前面的写回。见 2.7。

### 2.7 2026-12-08 IRD（`PANVK_G2_IRD`）

- **位的含义**：位 0 每个 pass 填 IRD_BUFFER_POINTER_0..10 和 `FLAGS_3 = Image region`。位 1 让只在片元之间排序的屏障不排空片元队列，目标相同的 pass 才跳过。位 2（=7）不检查目标，和 vendor 一样，**不安全**。位 3（=11）目标不同且只有一个任务在途时，用 `IRD tile writeback wait` 代替排空。位 4（=27）见 2.11。
- **正确性**：`tools/vulkan_ird`（RAW、WAR 两种模式）。RAW 在没有屏障时 IRD 也正确。WAR 下 vendor 在 TOTK 式屏障上也会错，所以 exp15 起位 1 加了同目标检查。回归 36/36。
- **TOTK**：每秒约 4200 个 pass、1.1 万次屏障，但每个 pass 的目标都和前一个不同。所以 IRD=3 只是把排空挪到下一个 pass 开头，帧率 22.0 对 21.7–22.2，没有收益。位 3 之后 `wb` 约 2700/s，`diff`=0。exp17 三对交替测试 22.40 / 22.43 / 22.66 对 22.08 / 22.14 / 22.04（+1.9%）。
- **LOR**：2.7 写时还没测。2.10 的 LOR 对比两边都开着 `ird=11`，不能算作 IRD 的收益。
- **GPU profile**（`LARECOMP_GPUPROF_SLOW=1`，exp19）：IRD=11 时小 pass 4.63 → 4.14 ms/帧。
- **`BARRIER_SKIP=2` 的 24 fps 不是 IRD 的上界**：它包含不安全的修正，IRD 只能拿到其中一部分。

### 2.8 2026-12-08 dma-buf 导入的 memory group、线性目标

- `PANVK_G2_IMPORT_GROUP`（默认 0）：设 10 时 kbase 接受。TOTK 22.21 / 22.52 对 22.11 / 22.00，present 1.78 对 1.95 ms，看不出收益。
- `vulkan_tiles` 线性颜色目标（`MALI_G2_TILES_RENDER_LINEAR=1`）：tiles.frag 线性 vendor 710、我们 636 µs；写噪声线性 vendor 94、我们 325 µs。vendor 写噪声几乎不随格式变，多半是对每帧相同的内容做了 CRC 跳写回。

### 2.9 2026-12-08 屏障只读缓存失效按目标阶段（`PANVK_G2_INV_BY_STAGE`）

- **原因**：`collect_cache_flush_info` 只按子队列的阶段过滤目标访问，不看屏障本身的目标阶段。TOTK 那对屏障的目标只有片元阶段，但 VT 和计算队列也各发一次 FLUSH_CACHE2。
- **改法**（c20cfff）：目标访问按 `子队列阶段 & 屏障目标阶段` 过滤；HOST 相关的维护不变。
- **结果**：passlat 11.47 → 8.35 µs（vendor 当天 4.97）。TOTK 开 22.91 / 22.68 / 22.76，关 22.47 / 22.73 / 22.40（约 +1%）。正确性：vulkan_ird 和回归 36/36 通过。
- 默认值后来改为 1（2.11）。

### 2.10 2026-12-08 时间戳查询链只在推迟过时间戳时遍历

- **原因**：`CmdEndRendering` 只要命令缓冲写过时间戳查询就遍历 `render.ts_chain`，在三个子队列上各一次。LOR 每帧在 render pass 外写时间戳，这条链每个 pass 都是空的，却要白走一遍。它还让计算子队列失去“静默”状态，于是 FRAG 多等一次。
- **改法**：新增 `deferred_timestamps`，只有 render pass 内写、且推迟到 pass 结束的时间戳才置位。**没有开关。**
- **结果**：passlat TOTK 屏障加 LOAD 9.60 → 6.37 µs（vendor 6.33）；无屏障 6.82 → 6.26。LOR 型屏障 15.65 → 15.78（vendor 16.61）。
- **LOR 1.2.0 游戏内**（`lorbench.sh`，979 MHz，同一存档，两边都开 `ird=11` 和 `inv.by.stage=1`，交替三轮）：exp21 29.69 / 29.63 / 28.82 对 exp20 25.26 / 27.29 / 25.53，约 +13%。这是本节的收益，不是 IRD 的。

### 2.11 2026-12-08 默认值、LOR 1.2 屏障对、LOR 的纹理特化

- **默认值**（1dc9adf、0b6ce75）：`PANVK_G2_IRD` 默认 11，`PANVK_G2_INV_BY_STAGE` 默认 1。设 0 关闭。TOTK（exp23，979 MHz，交替三轮）：默认 21.64 / 21.70 / 21.38，属性设 0 为 20.65 / 20.08 / 20.70，约 +5%。回归 36/36。
- **LOR 1.2 的屏障对**：每个 pass 之间是 `700>1780 : 500>fa0`，紧接 `1780>700 : 1520>780`。dst 里的 TRANSFER 让计算子队列等 FRAG，所以第一个屏障里 FRAG 有等待者，IRD 放宽走不到。`MALI_G2_TILES_LOR2_BARRIER=1` 复现这一对。
- **IRD 位 4**（3725fec，`PANVK_G2_IRD=27`，默认关）：第一个屏障有等待者时也放宽。passlat 屏障 18.50 → 9.48 µs/pass，但游戏里不快。LOR 默认 28.40 / 28.14 / 26.53，`ird=27` 27.14 / 27.47 / 29.68，看不出差别。TOTK 默认 21.99 / 22.04 / 21.80，`ird=27` 21.29 / 21.41 / 21.27，慢约 3%。
- **纹理特化（LOR 计数器的主要原因）**：LOR 为每个 pipeline 异步编译一份用 specialization constant 特化的纹理 info 版本。编好之前 draw 用的是通用版本，`XeDecodeTexture` 的全部 CSEL 都在。原厂在 77 s 时 1628 个变体全部编完（cv.log），我们到 114 s 只编完 452 / 1699（cx.log）。Mesa 在 Android 上默认不开磁盘 shader 缓存，`lorbench` 用 force-stop 结束 LOR，所以每次启动都要重新编译。exp26 把磁盘缓存放到应用目录，结果没有记录（见 0.5）。
- **LOR 的计数器**（按三角形归一，窗口 37.1 fps）：GPU_ACTIVE 1.44 倍，片元线程 1.34 倍（多出的基本是 late-ZS kill，LZS_TEST 2.1 倍），指令发射 2.05 倍（CVT 2.5、LD_PKA 2.6、SFU 2.6、LS 读 3.6）。同样的负载放到 `vulkan_tiles` 里两边一样（2.11 的合成对照）。差距来自 LOR 在两个驱动上实际执行的工作量，不是 tiler。
- **early-ZS 直方图**（LOR，约 34 万次 draw）：Force Late 的只有写深度的 shader，约 6%，这是 Xenos shader 真的导出了 `oDepth`。原厂写深度的片元 shader 有 40 个（共 3812），我们 32 个（共 3851），判定逻辑一致。
- **shader 结构**：LOR 用 push constant 里的设备地址读常量（`RawBufferLoad`）。`XeDecodeTexture` 的 gamma 分段解码每次采样都算，被 `nir_opt_peephole_select` 全部拍平。原厂静态指令数和我们差不多（1.03 倍）。
- **`PAN_G2_UNIFORM_IF=N`**（默认 0）：条件 uniform、分支体至少 N 条指令的 if 不拍平。N=8 时回归 36/36；LOR 每三角形指令发射 −10%、DIVERGED 减半、SFU −29%，但每三角形 GPU_ACTIVE 不变（1.01）；LOR 帧率 29.74 对 29.84，TOTK 21.42 对 21.49。算术不是瓶颈，保持关闭。

### 2.12 2026-12-08 LOR 的 late-ZS、拷贝和深度预载

- **完全特化、缓存预热后**（cnt26，按三角形归一）：光栅化 quad 1.23 倍，TEX_FILT 1.23 倍，TIB 写入 1.20 倍，BLEND_ISSUE 1.01 倍；LZS_TEST 2.07 倍，LZS_KILL 2.17 倍，FRAG_PTILES 1.48 倍。每帧多约 2.2 M 个 quad，各做一次纹理读取和一次 late-ZS，但不出颜色。
- **`PANVK_G2_ZS_EXP`**（默认 0，不安全）：写深度的 shader 保留 early kill。LOR 写深度的 draw 都是 `depth_layout=ANY`、LEQUAL，位 0 不生效。位 1 时 LZS_TEST 不变，但 late-ZS 仍然存在，没有确认它真的生效。
- **copy_image**：LOR 每帧有几次 RGBA16F AFBC 图的子区域拷贝。单次拷贝和原厂持平（1920×1280 我们 289–293 µs、原厂 267–328 µs），不是差距来源。`PANVK_G2_SKIP_OPS` 跳过 clear 会让游戏内容变掉，不能用来分账。
- **深度预载**（`PANVK_G2_ZS_PRELOAD`，默认 0）：v15 上 ZS 预载 frame shader 原来用 `PREPASS_ALWAYS`，每个 tile 都跑。1 用 `PREPASS_INTERSECT`，2 用 `INTERSECT`，只预载有图元的 tile。exp30 的深度 LOAD 正确性（D32S8、D24S8、D32，有无 scissor）三种模式都通过，回归 36/36。按三角形归一，光栅化 quad 216 → 172（原厂 175），LZS_TEST 84 → 40（原厂 40.5）。帧率不变：LOR 默认 28.10 / 29.80，开关 28.22 / 28.52；TOTK 默认 21.81 / 22.50 / 21.97，开关 21.63 / 21.70 / 21.83。默认保持关闭。
- **片元没有寄存器溢出**：exp29 的 diag 里 44 个 FS 的 `tls=0`，只有 7 个 VS 有 TLS。所以多出的 LS 读是常量读取，不是溢出重载。
- **对齐 quad 后的剩余差距**（原厂 cv 对 exp30 `zs.preload=1`，每帧）：GPU_ACTIVE 1.60 倍，FRAG_ACTIVE 1.60 倍，指令发射 1.98 倍（CVT 2.33、FMA 1.65、SFU 2.60），LS_MEM_READ_SHORT 3.61 倍，EXEC_STARVE_ICACHE 4.04 倍，EXEC_MSG_STALLED_LSC 7.6 倍。纹理操作数 1.04 倍，片元线程 1.0 倍。
- **BDA 常量读取**（2026-12-09，`fixtures/tiles_bda.frag`，`device/bdabench.sh`，979.2 MHz，1920×1308，9 pass，两轮）：N=0/16/32 时原厂 1.77 / 1.60–1.90 / 2.41 ms，exp30 1.81–1.91 / 2.85 / 5.06 ms。UBO 版本原厂 N=16/32 为 1.58–1.85 / 2.37 ms，exp30 为 2.71–2.78 / 5.02 ms。原厂每多 32 个 vec4 约加 0.65 ms，我们约加 3.2 ms（文档原数，约 5 倍）。用 `MALI_G2_TILES_BINDING` 时计算 shader 必须用 `tiles_sample_b2.comp.spv`，否则原厂驱动 page fault。

### 2.13 2026-12-09 push constant 指针常量预载进 FAU（`PAN_G2_BDA_PUSH`，默认 0）

- **做法**：编译时把“64 位 push constant 指针 + 常量偏移”的全局读取改成读 FAU 字（`g2_promote_bda_consts`），draw 时命令流把值批量拷进本 draw 的 FAU 缓冲。开关位：位 0 片元、位 1 顶点、位 2 允许分支里的读取。
- **LOR 地址形式**：`pack_64_2x32_split(iadd(lo, imm), hi)`。exp34 起能识别。诊断中片元 86.5 k 次全局读取里 77.6 k 被提升；顶点 103 k 里 50.7 k 被提升。
- **合成测试**：`bdabench` 每像素 16 个 vec4 从 2.80 ms 降到 1.4–1.9 ms，与原厂持平。
- **LOR 结果：不提升**。LS_MEM_READ_SHORT 减少 38%，但每 tile 片元耗时不变；MCU_ACTIVE、TILER_ACTIVE 多约 60%（每个 draw 前的拷贝和两次 LS 等待拖慢顶点和 tiler 队列）。帧率 A/B（60 s，两轮）：默认 26.57 / 29.96，`=3` 28.22 / 27.40，`=7` 24.88 / 27.81，都在噪声内。没有 device lost 或 page fault。
- **结论**：常量读取不是 LOR 片元的瓶颈，保持默认关闭。
- **测量注意**：原来的合成计数器是在程序跑完后才抓的，抓到的是 Wallpaper Engine 的后台负载，已作废（见 1.1）。A/B 前还要确认 `building=0`。

### 2.14 2026-12-09 LOR 原厂基线、tile 数、AFBC CRC、BDA 复测

- **原厂基线**（vc，979.2 MHz，同一场景，每帧三角形 31.6 万，两边一样）：59.7 fps，每帧 GPU_ACTIVE 16.4 M 周期（16.8 ms），core 负载 99%。我们 26.2 M（26.7 ms），帧间隔 32–38 ms，GPU 空闲 20–30%，core 负载 71–94%。原厂有 FRAG_QUADS_HSR_BUF_EZS_UPDATE 和 FRAG_MAIN_PASS_STALLED_BY_PRE_PASS，我们是 0。
- **FRAG_ACTIVE 不是工作量**：FRAG_ACTIVE ÷ ITER_FRAG_ACTIVE 我们 14.9，原厂 14.6（16 个核）。它基本是片元迭代器墙钟时间乘以核数。
- **每帧 pass**（`lor-pass34.log`，诊断开，4.8 s 内 107 帧）：每帧约 113 个渲染通道，按 16×16 算渲染区域合计 77 万个 tile。主要是 1920×1308 和 1920×1280 的颜色、深度 pass，另有 3408×2272、1760×1792 的深度 pass 和若干小图（工具 `tools/work/passstat.sh`）。
- **tile 数来源**：G2 登记的 tile buffer 为 32 KiB，RGBA16F 目标得到 2048 px 的 tile；原厂用 4096 px。`PANVK_G2_TIB_SIZE=65536` 后，`vulkan_tiles` 的 PTILES 从原厂的 1.79 倍降到 0.97 倍，输出一致。LOR 每帧 PTILES 29.4 万 → 19.7 万（原厂 19.6 万），但 FRAG_ACTIVE 0.98、GPU_ACTIVE 0.99，时间不变。保持默认 32 KiB。
- **AFBC CRC 在 LOR 无效**（k0 对 k1）：每帧 PTILES、TIB 写入、L2 外部写都是 0.98–1.00。
- **BDA 复测**（exp34b）：`bda.push=1` 与 0 对比，LS 读 0.55，FRAG_ACTIVE 0.99，GPU_ACTIVE 0.98。帧率的顺序偏差大于差距（每轮都是先跑的偏快）。
- **`gpufreq_top`**：governor 是 `userspace`，由 perfflinger 管理。sysfs 标称值原厂约 979 MHz，我们 238 MHz，但 GPU_ACTIVE × fps 说明 238 只能当标称值看。锁 top（ot1）后计数器没有变化。
- **64 KiB 帧率**（t 组，轮换顺序）：开 30.29 / 26.88 / 28.18，关 29.80 / 26.84 / 29.81，无差别。
- **变频敏感度**（只改我们自己的 core 频率）：748.8 对 979.2 MHz（频率比 0.765），每帧 ITER_FRAG_ACTIVE 周期 0.91–0.93，GPU_ACTIVE 0.90–0.93，TILER_ACTIVE 0.71–0.82，顶点 COMPUTE_ACTIVE 0.67–0.78。片元大部分随 core 时钟走，tiler 和顶点更多受别的因素限制。
- **排除项**（2.26 更正：这些摆动是 DDR 频率造成的，GPU_ACTIVE 会跟着动 13–16%）：我们自己几轮之间 EXEC_STARVE_ICACHE、EXEC_MSG_STALLED_LSC、顶点 COMPUTE_ACTIVE、TILER_ACTIVE 摆动约 25%，但每帧 GPU_ACTIVE 不动，所以它们不是片元时间的瓶颈。默认配置五次抓取 GPU_ACTIVE 为 26.2–27.4 M/帧。
- **CPU 采样**（`simpleperf`，15 s）：驱动只占 LOR 进程 CPU 的 7%。GPU CmdProc 约 0.3 个核，Guest Main 约 0.35 个核，没有线程跑满。
- **帧间空档**：在途数为 1 时，帧时间约等于 CPU 段加 GPU 段。原厂 GPU 时间约等于帧间隔，CPU 和 GPU 完全重叠。
- **按 pass 归因**（exp35，`PANVK_G2_FRAG_SKIP=W*10000+H`，只测量）：x0 的片元迭代器 23.6 M 周期（每帧）。1920×1280 跳过后 −6.8 M（−29%），PTILES 只少 15%；3408×2272 −3.7 M（−15.5%），quad 只少 3%；1760×1792 深度 −4%；720×853 −3%。1920×1308 跳过后三角形只剩 23%（游戏逻辑变了），不能用。
- **空档两种状态**（`obs.sh`，每秒采样）：26.5 fps 时 core 负载约 70%，`gpufreq_usage` 979 行每秒加约 110；29.8 fps 时负载约 82%，那一行不变。哪次启动落在哪种状态，原因在 2.20 查明。

### 2.15 2026-12-09 差距集中在 LOR 自己的全屏后处理 shader

- **按 pass 类对账**（exp35 对原厂 vc，每帧）：我们比原厂多 8.58 M 个片元迭代周期。跳过 3408×2272 少 3.66 M，跳过 1920×1280 少 6.78 M，两类合计是多出部分的 122%。这两类也占了多出的发射指令约 87%、SFU 约 113%、LS 读约 88%、CVT 约 60%。
- **这两类用的 shader**（exp37，`device/passstat2.py`）：1920×1280 RGBA8 每帧 7 个 pass，5 个是 128 字节的小 shader，另外是 17664:64 和 18176:48。3408×2272（交换链尺寸，非 AFBC）每帧 2 个，18176:48 和 1408:32。960×640 RG32F 用 37376:48。
- **shader 内容**：fs-3、fs-4 的参数块是 projection、extent、raster、radius、strength、mode、debugView。每像素 32 次 texelFetch，每次采样前都在小 if 里重新读 UBO 的 extent，算 1/extent。fs-4 的 106 次 UBO 读里 95 次和别处重复。原厂把只依赖 uniform 的计算放进 pilot shader，每个 draw 算一次。
- **`PAN_G2_HOIST`**（默认 0，位 0 片元、位 1 其它阶段）：把不发散、来源都在入口块的 uniform 读取和 ALU 提到入口块，再 CSE。replay 字节：fs-4 18176 → 15616，fs-3 17664 → 15488，fs-2 37376 → 34048，fs-1 18176 → 17920。
- **LOR 结果：不提升**（exp39）：GPU_ACTIVE 1.016，ITER_FRAG_ACTIVE 1.015，指令发射 1.017，LS 读 0.79，但 DIVERGED 1.63、SFU 1.15。帧率：默认 27.88；开关 30.69 和 27.93，在 2 fps 波动内。保持关闭。这些 shader 慢，不是因为重复算 uniform。
- **合成对照注意**：`vulkan_tiles` tiles.frag，LOAD，9 pass。1920×1308 我们 1.6–2.0 ms、原厂 1.4–1.8 ms；3408×2272 我们 8.1–8.4 ms、原厂 4.6–4.8 ms。每 pass 要读一张同尺寸纹理再写回，3408×2272 下完全受带宽限制，所以这个差距不能直接当成 LOR 的原因。
- **工具**：`tools/build_helpers.py` 的 `build_android_replay` 可以链出 `replay_nir_android`，推到平板用 `BIFROST_MESA_DEBUG=shaders` 看最终 MIR。

### 2.16 2026-12-09 寄存器需求刚过档位（`PAN_G2_RA_TIGHT`，默认 0）

- **需求**（`PAN_G2_RA_STATS` 打印的 `demand=`）：fs-1 33（分到 48 档）、fs-2 42（48）、fs-3 49、fs-4 49（64）、fs-30 57（64）。
- **`PAN_G2_RA_TIGHT=N`**（dbd8244）：片元需求在 (32, 32+N] 或 (48, 48+N] 时封顶再编一次，溢出不超过 4N 条才换用。离线 N=4：fs-1、fs-39 从 48 降到 32；fs-6、fs-15、fs-18、fs-20 从 64 降到 48（每个多 32 字节 TLS）；fs-3、fs-4 硬压要 180 条以上回填，自动放弃。
- **另一种 RA 前排序**（d1479fd，`g2_sched_mode=1`）：超过 32 个寄存器的片元再编一次，取档位低的。两种排序一起用时 N=4 下 10/50 个降一档，没有升档。
- **平板结果**（exp42，979.2 MHz，计数器按 fps 归一到每帧）：全部片元声明 64 时 GPU_ACTIVE 0.98，ITER_FRAG_ACTIVE 0.99，`EXEC_WARP_REG_BLOCKS_3_5` 变为 ×3.75，说明开关生效。RA_TIGHT=4 时 GPU_ACTIVE 1.00，ITER_FRAG_ACTIVE 1.01，出现溢出读写。fps（t0 25.79、r64 26.44、t1 29.68、t0b 26.86、t1b 26.50）在噪声内。**RA_TIGHT 保持关闭。** r64 下仍有 55% 的片元 warp 停在最低档，来自 frame shader（`panvk_vX_cmd_frame_shaders.c:253`，没被 `PANVK_G2_FS_REGS_MIN` 覆盖）。
- **vulkan_tiles fetch32 / samp32**（render_median，9 pass）：1920×1280 我们 3.0–3.2 ms，原厂 2.75–2.9 ms；3408×2272 我们 8.9–9.1 ms，原厂 7.5–7.7 ms。fetch 和 samp 差不多。这组不能用来判断 shader 质量（见 1.1）。

### 2.17 2026-12-09 两类慢 pass 是两种问题；平板测试暂停，转离线检查

- **用户决定**：平板测试先停，改做离线开发和逻辑验证（2.18）。2.20 已恢复平板测试。
- **数据**（每帧，计数器 × 316000 / 三角形数；跳过某类 pass 后减少的量）：

  | | 1920×1280 | 3408×2272 |
  |---|---|---|
  | ITER_FRAG_ACTIVE | −6.74 M | −3.68 M |
  | 发射指令 | −284 M（原厂整帧 380 M） | −73 M |
  | 发射 ÷ EXEC_CORE_ACTIVE | 2.68 | 1.24 |
  | 外部读 / 写 | −48% / −60% | −1% / −12% |
  | L2_EXT_W_STALL | −4% | −43% |

  整帧的发射 ÷ EXEC_CORE_ACTIVE：我们 2.24，原厂 1.81。
- **含义**：1920×1280 类是指令发射打满，描述符层面的开关（纹理 interleave、预载 kill 模式、TE、dithering）救不了。跳过的线程里每线程只有 3.1 次纹理采样、34.5 条指令，说明 32 次采样的路径大多被分支跳过。下一步要代入实际 UBO 值。3408×2272 类是唯一的线性颜色目标（交换链，gralloc NO_AFBC），在等写侧 L2 停顿（每条写消息约 12 次写查找，别处约 3.2）。
- **外部内存不是瓶颈**：每帧外部读写 1.35 倍，与线程数 1.35 倍一致。
- **未测的描述符差异**（子代理排查，原厂描述符来自合成抓包，LOR 没有原厂描述符抓包）：
  1. 纹理描述符 `Texel interleave`：我们 AFBC 纹理全是 true（`lib/pan_texture.c:1346`、`:1409`），原厂 25 个全是 false。
  2. 3408×2272 线性目标（见上）。
  3. 颜色预载 kill 模式：我们 FORCE_EARLY（`panvk_vX_cmd_frame_shaders.c:722-725`），原厂 Weak Early 且允许被 kill。
  4. Transaction elimination 覆盖：FRAG_TRANS_ELIM 原厂 73.5k，我们 20.8k（`pan_desc.c:120`、`panvk_image.c:499`、`:513`）。预期时间收益小。
  5. FBD/RT 标志：我们每个 RT 都开 dithering（`pan_desc.c:1125`、`:1147`），原厂关。原厂开 blend 的 Inf/NaN/负零抑制。
- **`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS`**：fetch32 合成里两个驱动都是 0，所以不是 texelFetch 编码造成的。要看慢 pass 的输入纹理是线性还是 u-interleaved。

### 2.18 2026-12-09 离线审计：对照上游 panvk、逻辑检查、理论优化

**本节的改动只做过编译和主机 replay。平板检查单的第 1、4 步已在 2.20 执行，其余仍未做。**

- **上游对照**：导入点约为上游 `3e7b0b6313`（2026-10-16），对照到 `65315b5`（2026-12-09），其间 264 个提交改 `src/panfrost`。上游的 Kraid（Rust）编译器不支持 arch ≥ 15，Android 构建也没有 Rust。结论：按需把单个 pass 移到我们的 C 后端。
- **已移植（默认生效）**：`37a0836` 编译器 5 个（`45ea3ed8c`、`763ae2afa`、`4be8828ef`、`ea40598a6`、`13ebbc00a`）；`32100ca` panvk 12 个（`ec7b2f322`、`75217eabf`、`0a65740a9`、`e90d50892`、`c1584b1bb`、`0ac3efa9f`、`c309b6126`、`fc930002f`、`087e1fe4e`、`25e1e2397`、`a2de3317a`、`13835ddc2`）；`151c40e`：`aa0c65155`、`1fe05a796`、`bf4721021`。`37a0836` 的提交说明写 replay 输出不变，但实际 fs-8、fs-23、fs-28 里部分 `TEX_SINGLE` 多了 `.skip`，这是 helper 依赖修正的预期结果。
- **未移植**：`141f953e8`（tiler OOM 时保留 FBD）、`63454ef4e`（inline uniform block 跨 binding）、`764198392`/`8222022a7`（maxUniformBufferRange 2 GiB）、`332f1a891`（blend shader 的 sample_id）、`a0d593804`（compute max_threads，`STATUS-2026-10.md:506` 记过相关闪退，不能默认开）。
- **本地修复（默认生效）**：编译器缓存 key 漏了 `PAN_G2_RESCHED`、`PAN_G2_SSA_SLACK` 且被截断（`151c40e`）；不支持几何着色器时 `maxGeometryShaderInvocations` 报 1，改为 0。
- **未修的逻辑问题**：列表全文在快照 2.18 节。要点见 0.5。
- **新增开关（默认关）**：
  - `PANVK_G2_WSI_AFBC`：交换链不再向 gralloc 要 linear。2.20 测过，LOR 上无效。
  - `PAN_G2_PRELOAD_DIRECT`：v15 片元输入在 r0–r4，开头的 MOV 省掉，blend shader 的颜色输入挪到 r8–r15，片元 shader 全程保留 r1。LOR 50 个片元 shader 中开头的 MOV 是 2–3 条/个（静态估算占 CVT 的 14–21%）。主机 replay 全部编过。2.20 测过 LOR 帧率，无收益。
  - `PAN_G2_FUSE_CSEL`：`m = FCMP/ICMP(a, b)`、`d = CSEL.eq(m, 0, x, y)` 且 m 只用一次时并成 `CSEL.cmp`。LOR 50 个片元 shader 静态指令 107216 → 87520，但两类慢 pass 的 shader（fs-1、fs-2、fs-3、fs-4）几乎不变。
- **FAU 规则（结论：不做）**：Kraid 说 v14 起一条指令可读两个 uniform 槽，但 `2d693c0` 已经做了同一条指令的常量合并。真正起作用的是“零也占一个 FAU 字”，3245 处修补。v15 上没有证据说零可以不占。
- **未测的性能线索**（都要平板）：交换链和 AHB 图像被强制 linear（`panvk_android.c:430-448`、`panvk_physical_device.c:561-563`）；深度/模板带 mip 或数组时不用 AFBC（`panvk_image.c:241`，原因未记录）；tiler hierarchy mask 写 0（上游注释说硬件当成 0xAC，v15 未验证）。
- **原厂 shader 对照**：`tools/v15_trace_shaders.py` 解码了 52 个原厂 shader（2896 条指令，样本小）。片元 shader 开头没有搬寄存器的 MOV；`CSEL.u32` 有 245 条（共 346 条 CSEL），原厂把整数比较并进了 CSEL；698 条读 FAU 的非消息指令里没有一条读两个 uniform 槽。
- **检查单**（平板回来后执行，用当时的 HEAD 重新构建，不用 exp43–exp54）：
  1. 正确性回归 `fb1741a` 对当前 HEAD。**2.20 已完成**，见 2.20。
  2. `PAN_G2_PRELOAD_DIRECT=1`：回归、logic op（blend shader）、MSAA、多 RT、alpha test，再测 LOR 帧率和每帧 `EXEC_INSTR_CVT`。**2.20 完成了回归、logic op、LOR 帧率；MSAA、多 RT、alpha test 未记录。**
  3. `PAN_G2_FUSE_CSEL=1`：回归加 LOR 画面，确认 `CSEL.f32` 结果，再看计数器。**2.20 完成了回归和 LOR 画面；`CSEL.f32` 结果未记录。**
  4. `PANVK_G2_WSI_AFBC=1`：**2.20 完成。**
  5. IRD 乒乓测试（渐变加 `1-uv` 采样，3 个 pass 来回，对 IRD=3）；SHARED_SB（`PANVK_G2_TILER_MAX_CHUNKS=8`，300 个以上无屏障 pass）。**未做。**
  6. 2.17 的未测差异清单；fs-1、fs-3 的实际 UBO 值。**未做。**

### 2.19 2026-12-09 补充审计：队列、kbase kmod、间接 draw、延迟等待（离线）

- **已修（默认生效，无开关）**。前两项 2.20 已在平板验证；第三项只在 `PANVK_G2_LAZY_WAITS=1` 时有效，未在平板验证：
  - `d0635cf` kbase 同步对象归属。完成回调现在只标记代号没变的对象（`ks_obj.gen`）。原来，应用每帧复用同一个 semaphore 时，present 导出的 sync file 会是 −1，合成器不等 GPU。
  - 间接 draw 之后，`VS_PUSH_UNIFORMS`（顶点 shader 用 first_vertex、base_instance 时）和 `VB`（按 draw 复制了描述符时）标脏。
  - 屏障里 signal 之前冲掉本子队列挂着的延迟等待。只在 `PANVK_G2_LAZY_WAITS=1` 时生效。
- **未修，默认路径**：列表见 0.5 和快照 2.19。
- **未修，开关默认关**：`PAN_G2_BDA_PUSH` 每个 draw 都重新分配并拷贝（旧值和 bit 2 越界保护两条已在 2.37 修）。`ks_transfer` 没有带 `external`。
- **测不出的**：事件线程从 seqno 到位到 `csf_wait` 返回的延迟（见 0.5）。

### 2.20 2026-12-09 平板回来：2.18 检查单第 1、4 步

- **驱动**：exp55 = HEAD `9a62abf`。基线用平板上已有的 exp42（`fafc349`），它和 `fb1741a` 只差默认关的 `PANVK_G2_FS_REGS_MIN`。平板无线调试端口换成 34275，`st-send.sh`、`tablet-st-scan.sh` 已改。
- **回归**（`work/chain-exp55.sh`）：exp42 和 exp55 都是 36/36。dmesg 无 page fault 或 reset。
- **2.19 的两个用例都能抓到原问题，修复后通过**：

  | | exp42 | exp55 |
  |---|---|---|
  | `vulkan_draw … instbase` | FAIL，128/256 像素对，中心蓝 | PASS 256/256 |
  | `MALI_G2_COMPLETION_REUSE=1 vulkan_completion … 16 64 1048576`（两次） | FAIL，early=64/64 | PASS，early=0，overlapped=64 |

  exp42 上每帧复用 semaphore 时，第二次导出的 sync file 每帧都是 −1。
- **编译器开关的合成正确性**（`work/chain-syn55.sh`，exp55）：`PAN_G2_PRELOAD_DIRECT=1`、`PAN_G2_FUSE_CSEL=1` 各自回归 36/36；`vulkan_draw` 的 texture、vertex_store、fragcoord、drawid、instbase 全过；`MALI_G2_TEST_LOGIC_OP=1` 三种设置都过。LOR 结束画面三种设置都正常。没测到 MSAA 加 blend shader、多 RT。
- **`vulkan_draw` 的 native、texture_native、texture_ahb 模式**在 `adb shell su -c` 下卡在 `AHardwareBuffer_allocate`（exp42 也一样），是运行环境问题，不是驱动问题。
- **`PANVK_G2_WSI_AFBC=1`**（`work/chain-afbc55.sh`）：LOR 的 10 个交换链 buffer 全是 `3408x2272 format 37 modifier 0x0 row pitch 13632`，去掉 NO_AFBC 后 gralloc 照样给 linear。没有拒绝，没有警告。对 LOR 没有作用。
- **LOR 帧率分两种状态**，A/B 必须分组。`busy979≈10%` 的轮次约 27 fps，`busy979=0.0%` 的约 30 fps。哪一轮落在哪种状态与驱动、开关无关。979 MHz 锁频，采样窗口内 building 都是 0：

  | | 慢状态 | 快状态 |
  |---|---|---|
  | exp42 | 28.14 / 27.88 / 27.77（另一轮 33.33 离群） | 29.84 / 29.91 |
  | exp55 | 26.85 / 26.77 / 26.79 / 27.68 / 25.89 / 27.90（均值 26.98） | 29.83 |
  | exp55 + PRELOAD_DIRECT | 26.89 / 28.18 / 26.78 / 26.85 | 29.98 / 29.97 |
  | exp55 + FUSE_CSEL | 27.21 / 28.24 / 27.07 / 26.95 / 27.42 | 30.27 |

- **两种状态来自 CPU 频率，不是 GPU 下电**：
  - GPU 电源策略（exp55，都只测量，跑完恢复）：`power_policy=always_on` 30.18 / 27.73 / 28.32；`idle_hysteresis_time` 5 ms 28.45 / 27.33 / 29.88；`mcu_shader_pwroff_timeout` 5 ms 29.94 / 29.93；两者都 5 ms 28.01 / 28.00；默认 26.63 / 26.80 / 29.94 / 27.82 / 29.92。都不能稳定进入快状态。
  - CPU 采样（`chain-st55.sh`）：LOR 的线程在 4–7 号核（policy4，硬件上限 3.69 GHz）。26.7 fps 的轮次 policy4 平均 556 MHz（最低档），28 fps 的轮次 810–1120 MHz。在途数为 1 时 CPU 线程多半在等 GPU，负载看起来低，调频器就把这簇压在最低。
  - 锁 policy4 下限（`chain-cpu55.sh`）：默认 27.74 / 27.96 / 29.82；1.4688 GHz 32.42 / 30.67 / 30.67；2.1312 GHz 31.64 / 31.73 / 31.62。只要不停在最低档就有约 +10%，再往上没有差别。perf HAL 会动态改 `scaling_min/max_freq`，写这两个值只适合测量。
  - 原厂对照（`chain-vst55.sh`）：原厂 59.07 / 59.61 fps，policy4 平均 2428 / 2671 MHz，GPU util 94–99%，还有一个 `mali-compiler` 线程常驻 30–45%。两种驱动下 LOR 都没有 hint session，原厂的高频来自更高的帧率和后台编译线程，不是 ADPF。
  - LOR 的线程（`work/thcpu.sh`，10 s）：`GPU CmdProc`（提交和 present，37%）、`Guest Main`（36%）、`Guest 82beca90` 几个、`Guest 82cc4d98`（20%），全在 4–7 号核。驱动直接见到的只有 `GPU CmdProc`。
- **`PANVK_G2_ADPF=<fps>`**（默认 0，6a07418）：打开后，给调用提交和 present 的线程建 hint session，每次 present 按 1/fps 的目标上报帧间隔。`PANVK_G2_ADPF_THREADS=<k>`（默认 0，最多 6）每约 4 s 扫一次 `/proc/self/task`，把本进程最忙的 k 个线程放进会话。
  - 979 MHz 锁频，各 3 轮：exp56 只登记 Vulkan 线程 27.81 / 29.78 / 27.95，对关 26.67 / 27.74 / 26.72；exp57 同样设置 27.46 / 26.29 / 26.46，对关 27.68 / 26.54 / 32.00（32.00 那轮没有会话，policy4 1130 MHz，是离群值）。只登记 Vulkan 线程的收益不可靠。
  - exp57 `ADPF=60` + `ADPF_THREADS=6`：33.40 / 34.48 / 31.00，均值 32.96，比关的中位数 27.68 高约 19%。会话里 6 个线程，GPU util 87%（关 76%），dmesg 无错误。
  - **GPU 不锁频**（`LOR_HZ=0`，用户实际玩的状态，`work/chain-adpf57u.sh`）：关 19.73 / 19.68 / 19.74，GPU 调频器停在约 576 MHz，policy4 556 MHz；`ADPF=60` + `ADPF_THREADS=6` 37.68 / 35.85 / 36.09（均值 36.5），GPU 约 930 MHz，policy4 2.55–2.69 GHz。原厂同场景 59.39 / 59.42。dmesg 无错误。
  - 持续 9 分钟（`work/chain-long57.sh`，开始前冷却 3 分钟）：关 20.31（首分钟 19.88，末分钟 19.90），开 35.76（首分钟 36.97，末分钟 35.32，降约 4.5%）。开的时候 `cpu-ss-max` 53 → 58 °C、`gpu-ss-max` 60 → 67 °C；关的时候约 38 / 42 °C。perf HAL 中途把 policy4 上限从 3686 降到过 2668 MHz。
  - TOTK（exp58，`totkab.sh gov`，`work/chain-totk58.sh`，取 t ≥ 50 s）：关 12.05 / 11.50，开 12.01 / 12.83。TOTK 是 GPU 瓶颈，没有收益也没有变差。
  - exp58 修了两处：`/proc` 扫描上限从 256 改为 1024 个线程；已登记的线程退出后，组会话时去掉它（否则 `setThreads` 整体失败）。会话仍然到进程退出才释放。
  - **这是调频策略，要先问用户才能默认开（0.6）。**
- **GameNative 调研**：它的 Mali 支持是套在 ARM 原厂驱动上的 Vulkan 包装层，没有调频、ADPF 或帧节奏方面的工作。它补的功能我们大多已有。留给兼容性的两条：`MAX_SETS` 是 7（vkd3d 要 8），v15 上 `shaderClipDistance` 是 false（DXVK 的 D3D9 路径会用到）。
- **二分结论**（`work/chain-bis55u.sh`，不锁频，每个构建预热 2 轮后测 2 轮）：bis3 25.06 / 19.88，bis1 22.14 / 22.18，exp55 23.40 / 20.05，bis2 22.05 / 29.70，exp42 22.01 / 19.79。每个构建都在约 20、约 22、偶尔 25–30 之间跳。**exp42 和 exp55 之间没有代码造成的差距，“exp55 慢 3.5%”是调频器落档的随机性，此项关闭。**
- **不锁频重测**（`work/chain-chk55u.sh`，分块预热）：exp55 18.36 / 19.59 / 19.90；exp42 22.02 / 22.03 / 23.38；PRELOAD_DIRECT 19.20 / 19.31 / 19.50；FUSE_CSEL 19.43 / 19.97 / 23.64。两个编译器开关和基线持平，结论不变。
- **结论**：两个编译器开关在 LOR 上看不出收益，保持默认关。

### 2.21 2026-12-09 交换链的 transaction elimination（`PANVK_G2_ANB_CRC`，默认 0）

- **原厂的交换链也是 linear**：`dmabuf_dump` 显示原厂和我们的 5 个 SurfaceView buffer 都是 30248 kB，heap 都是 `system-uncached`，合成方式都是 DEVICE。所以 3408×2272 pass 的差距不在布局。
- **我们的交换链没有 CRC**：`panvk_should_checksum` 只给 Mesa 自己的 WSI 图像开 CRC，而 gralloc buffer 只比像素多 2 KB，放不下 CRC 表（约 243 KB）。
- **实现**（exp59–exp61）：`crc_external` 布局只算 CRC 的行跨度和大小；绑定内存时另建一个 BO 放 CRC 头和表。
  - `PANVK_G2_ANB_CRC=1`：和 Mesa WSI 图像同样的条件，带 STORAGE usage 的不开。LOR 交换链 usage 是 `0x1f`（含 STORAGE），所以对 LOR 不生效。
  - `PANVK_G2_ANB_CRC=2`：带 STORAGE 也开，**只用于测量**。通过 storage 描述符写交换链的 shader 不会更新 CRC 表，会留下旧 tile。
- **LOR 结果**（exp61，979 MHz，各 3 轮，按每帧）：开 2 后 10 个交换链图像都建了 CRC，画面正常。`FRAG_TRANS_ELIM` 20.7k → 31.8k，外部写 −4%，但外部读 +6%，每帧 GPU_ACTIVE 对同状态的关（27.1 M）是 27.96 M（+3%）。帧率关 26.96 / 27.97 / 27.96，开 28.23 / 28.22 / 28.09，在噪声内。**结论：交换链 TE 在 LOR 上没有收益，保持关。** `=1` 在平板上还没有一个真正建出 CRC 的应用跑过（LOR 带 STORAGE 不生效），正确性未验证。
- 同一配置下每帧 GPU_ACTIVE 也分两档（26.0 M 和 27.1 M），比较时要注意。
- 回归（开关关）36/36。

### 2.22 2026-12-09 LOR 没有 DVS：varying 大小，不是瓶颈

- **现象**：原厂每帧 11.7 万个可见图元里 9.87 万走 DVS（`PRIM_VISIBLE_DVS`），我们是 0。`VAR_SHADER_WARPS` 7817 对 1503。v15 的 `RUN_IDVS2` 早就设了 `Vertex Shading Mode = Deferred`，`vulkan_tiles` 里我们和原厂的 DVS 图元数一样，所以是 LOR 的 draw 让硬件退回了 early。
- **draw 统计**（exp62，`dvsstat` 行）：LOR 每个 VS 都写满 256 字节 generic varying，连没有 FS 的纯深度 draw（占 58%）也是。我们没做 VS/FS 之间的 varying 链接。
- **`PAN_G2_LINK_VARY=1`**（exp63，默认 0）：VS 和 FS 一起编译时删掉 FS 不读的输出。有 FS 的 draw 降到 32–176 字节；DVS 图元 0 → 3.36 万，外部写 −9%，`L2_EXT_W_STALL` −42%，`COMPUTE_ACTIVE` −25%，tiler −16%。同状态的 GPU_ACTIVE +0.5%，片元 +1%，帧率在噪声内。
- **`PANVK_G2_VARY_NOFS=1`**（exp64，默认 0）：没有 FS 的 draw 把 `VARY_SIZE` 设成 0。DVS 图元再翻倍到 6.9 万（59%），GPU_ACTIVE、片元时间、外部读写全都 1.00。
- **结论**：DVS 比例和 varying 大小都不影响 LOR 的帧时间，两个开关保持关。剩下的差距仍在片元：每帧 `ITER_FRAG_ACTIVE` 25 M 对原厂 15 M，指令发射 2.07 倍。
- **979 MHz 锁频、不开 ADPF 时**，每帧 GPU_ACTIVE 约 27 M（27.6 ms），帧率 26–28，GPU 只忙约 75%。A/B 最好在开 ADPF 的条件下做（2.20）。
- **fs-3 的 NIR**（`MALI_G2_REPLAY_PRINT_NIR=1`）：5×5 卷积加十字，31 个 texelFetch，各自在越界检查的 if 里，正常路径全部执行。`MALI_G2_REPLAY_FASTMATH=1` 只小 1.5%。`pipeline-stats.txt` 里原厂的 Texture 14 / Arithmetic 592 是周期数，和我们的指令数不能直接比，“3.7 倍”不成立。
- **PD / FC 计数器对**（exp61，979 MHz，各两轮）：`PRELOAD_DIRECT` 指令发射 0.999 / 1.008；`FUSE_CSEL` 0.980 / 0.974（CVT −5%），同状态 GPU_ACTIVE 0.98。编译器开关这条线空间很小。

### 2.23 2026-12-09 LOR 上的 HSR 预处理（exp65，结论：无收益，保持默认关）

- **开关**：`PANVK_G2_HSR`（0/1/2，见 2.2）。新增 `PANVK_G2_HSR_DISCARD`（`debug.mesa.panvk.g2.hsr.discard`，默认 0）：有 discard 但不写内存的片元 shader 也允许被 HSR prepass 剔除。代码在 `driver/src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c`，已在 `7f42858` 提交（整理时用 `git log` 核对）。
- **离线**（原 2.2 之前的测试，见快照）：HSR 离线 MSAA 48/48 通过，深度、discard、blend 和局部渲染也都通过。
- **LOR 游戏内**（exp65，同一场景，979 MHz 锁频，带计数器，各两轮）：

  | 配置 | 两轮 FPS |
  |---|---|
  | 基线 | 26.78 / 27.88 |
  | `HSR=1` | 29.98 / 30.09 |
  | `HSR=1` + `HSR_DISCARD=1` | 26.34 / 28.50 |

- **每帧计数器（相对基线）**：
  - `HSR=1`：GPU_ACTIVE 1.05 倍，FRAG_MAIN_PASS_STALLED_BY_PRE_PASS 约 9800 万周期，FRAG_PRIMITIVES_HSR_CULLED 为 0（没有剔除任何图元）。
  - 加 `HSR_DISCARD=1`：剔除约 3.9 万个图元、17 万个 quad，但片元线程 1.07 倍，GPU_ACTIVE 1.09–1.12 倍，主通道被卡约 1.5 亿周期。
- **不带计数器的确认**（交替三轮）：基线 26.99 / 26.96 / 28.02；`HSR=1` 27.97 / 28.08 / 28.08。不锁频加 ADPF：基线 35.90 / 36.20，`HSR=1` 35.81。
- **结论**：HSR 在 LOR 上没有收益，第一次看到的 +10% 是噪声。两个开关保持默认关。TOTK 上 HSR 变慢（2.2）。

### 2.24 2026-12-09 LOR 自带的环境光遮蔽（AO）和呈现 shader；跳过两者 26.8 → 48.5 fps

- **更正（见 2.25）**：这一节原来把 48.5 fps 全算在 AO 头上，不对。`PANVK_G2_SKIP_FS` 按字节数匹配，18176 这个值同时丢掉了 3408×2272 上的呈现程序。真正关 AO 只到 31.5 fps。下面“读法”里“占 GPU 时间三分之一”“去掉以后和原厂持平”说的是 AO 加呈现两部分。

- **身份**：2.15 里那几个带 projection / extent / raster / radius / strength / mode 参数的全屏 shader，是 LOR 运行时自己加的环境光遮蔽，不是游戏原生 shader。源码在 LOR 仓库 `LostOdysseyRecomp/gpu/shader/ambient_occlusion_hlsl.h`（`origin/main`），设置项 `ambient_occlusion`（0 关、1 SSAO、2 GTAO，默认 0）。用户的配置是 1：原厂和我们的日志里都有 `renderer: ambient occlusion mode=1`，没有初始化失败的记录，所以原厂也在跑同一套 shader。
- **每帧三个大 draw**：960×640 RG32F 的 `visibility`（37376 B），1920×1280 的 `composite`（17664 B 和 18176 B，5×5 滤波，每个 tap 用 `positionAt` 同样的算法重建位置），3408×2272 上还有一个 18176 B 的。
- **测量开关** `PANVK_G2_SKIP_FS` / `PANVK_G2_SKIP_FS2`（默认 0，只用于测量，画面会错）：片元 shader 二进制字节数等于给定值的 draw 直接丢掉。
- **结果**（exp66，979 MHz，带计数器，`skip.fs=17664` 加 `skip.fs2=18176`，各两轮，`work/chain-skip66.sh`）：帧率 26.66 / 31.02 → 48.94 / 48.33。每帧 GPU_ACTIVE 26.1 M → 17.3 M 周期（原厂整帧 16.6 M），ITER_FRAG_ACTIVE 23.5 M → 15.5 M，指令发射 0.62 倍，FMA 0.51，CVT 0.69，SFU 0.41，DIVERGED 0.07，纹理操作 0.72，LS 读 0.56，L2_EXT_W_STALL 0.60。片元线程只少 7%。
- **读法**：
  - 这三个 draw 占片元线程的 7%，占我们每帧 GPU 时间的三分之一、帧间隔的 45%（37 ms → 20.6 ms）。帧间隔省下的（约 17 ms）比 GPU 忙时省下的（约 9 ms）多，GPU 的空档也跟着缩小。
  - 去掉以后我们的 GPU_ACTIVE 和原厂带 AO 的整帧差不多。原厂整帧 FMA 61 M、SFU 5.2 M，我们不含 AO 的部分已经是 52 M、5.65 M，所以原厂跑 AO 的算术量比我们少得多（我们 AO 部分 FMA 51 M、SFU 8 M）。
  - 不含 AO 的部分 CVT 仍是 133 M，原厂整帧才 77 M：场景 shader 的转换和搬移指令也偏多，这是第二个目标。
  - 按字节数匹配会连带丢掉同尺寸的其它程序，下游输入也变了，所以这是粗定位，不是精确分账。
- **astra（gpt-6.2-astra）独立分析**：全文在 [archive/astra-analysis-2026-12-09.md](archive/astra-analysis-2026-12-09.md)。要点：
  - 每帧差 19 ms，其中约 11 ms 是 GPU 多忙，约 8 ms 是没有 GPU 工作覆盖的空档。
  - `fs-4` 最终 MIR 开头有一组恒真的判断：两个 16 位无符号坐标零扩展后取有符号 `min` 再比 `>= 0`，`CSEL + ICMP + BRANCH` 一直留到寄存器分配之后（`work/rp/fs4.txt:9276`）。
  - 采样后的“有限、`x>0`、`x<=1`”用四条 `FCMP_OR` 加一个物化的 `Inf`；两个有序比较就能同时排除 NaN 和无穷。
  - `bi_fexp_32` 是三条指令、`bi_flog2_32` 是五条，v15 另有单源的 `FEXPF.f32`、`FLOG.f32`。3408×2272 那个程序有 61 个 `FEXP` 和 61 个 `FLOGD`，静态最多省约 16%，语义要先核对。
  - 95 处 `frcp` 里 62 处、114 处 `f2i32` 里 62 处只读同一个 UBO 的 extent，合起来只有 8 个不同的值。`nir_opt_preamble` 可以做离线收益核算。
  - IRQ 的 12 倍差换算成时间只有约 0.05 ms，不值得做。相邻 pass 合并的候选 428 对，中间全有布局转换，收益上限约 0.64 ms。
  - 按现有数据，1080p120 没有依据：原厂整帧 16.9 ms，按像素数线性缩到 1080p 也要约 14 ms。
- **离线估算**（`tools/nir_uniform_share.py`，对打印出的 NIR）：fs-3、fs-4 里只依赖 uniform 的 ALU 占 10.5%（主要是 `f2i32`、`frcp`、`iadd`），加上全部 106 次 UBO 读，pilot 式提走的上限约 15% 的指令，解释不了几倍的差距。

### 2.25 2026-12-09 AO 开关 2×2；`PAN_G2_GCM_VN`（默认 0）LOR 每帧 GPU 时间 −8.3%

- **AO 开关 2×2**（exp66 对原厂，979 MHz，每帧，各两轮，两轮相差 1% 以内；改的是 LOR 的 `settings.ini` 里 `ambient_occlusion`，测完已恢复用户原值；`work/chain-ao67.sh`）：

  | | 我们 AO 开 | 我们 AO 关 | 原厂 AO 开 | 原厂 AO 关 |
  |---|---|---|---|---|
  | fps | 26.97 / 26.76 | 31.43 / 31.53 | 59.2 / 59.3 | 60.0 / 60.0 |
  | GPU_ACTIVE | 25.7 M | 20.7 M | 16.5 M | 14.75 M |
  | ITER_FRAG_ACTIVE | 23.2 M | 18.3 M | 15.15 M | 12.95 M |
  | EXEC_ISSUE_SLOT_ANY | 778 M | 542 M | 381 M | 248 M |
  | CVT | 190 M | 147 M | 77.4 M | 46.3 M |
  | FMA | 101.8 M | 59.6 M | 61.4 M | 40.4 M |
  | SFU | 13.57 M | 7.38 M | 5.21 M | 2.15 M |
  | 纹理过滤操作 | 74.5 M | 56.2 M | 60.4 M | 41.9 M |
  | FRAG_SHADER_THREADS | 54.1 M | 53.3 M | 40.6 M | 39.7 M |
  | LS_MEM_READ_SHORT | 74.7 M | 57.7 M | 20.67 M | 20.64 M |
  | L2_EXT_W_STALL | 10.3 M | 10.0 M | 4.0 M | 4.1 M |

- **读法**：
  - AO 花我们 5.0 M 个 GPU 周期，原厂 1.74 M（2.9 倍）。两边的纹理操作和线程数一样（18.3 M 对 18.5 M，0.81 M 对 0.85 M），差在算术：发射 236 M 对 133 M，FMA 42 M 对 21 M，SFU 6.2 M 对 3.1 M，LS 读 17 M 对 0.02 M。原厂 AO 一次 UBO 都不读，说明只依赖 uniform 的值在别处算好了。
  - 关掉 AO 以后差距更大：GPU_ACTIVE 20.7 M 对 14.75 M，发射 2.18 倍，CVT 3.2 倍，SFU 3.4 倍，LS 读 2.8 倍，线程 1.34 倍。
  - 2.24 的跳过实验比真正关 AO 多省了约 3.8 M 周期，这部分是同样 18176 字节的呈现程序（`work/lorbin24/4-ba810a0c.bin`：2266 条指令，61 个 `FEXP` 加 61 个 `FLOGD`，即 61 次 `pow`，28 次采样）。原厂在它上面花多少不知道。
- **`PAN_G2_GCM_VN`**（`debug.mesa.pan.g2.gcm.vn`，默认 0，位 0 片元、位 1 其它阶段，进编译器缓存 key）：`bi_optimize_late` 里那次 `nir_opt_gcm` 打开值编号。各个兄弟块里算的同一个值，合并到离它们最近的公共支配块，不提到入口块，所以提前退出的像素不用为它付钱。`PAN_G2_HOIST` 当时变慢就是因为提到了入口块（2.15）。
  - 离线（`replay_nir`，LOR 的 50 个片元 shader）：AO 的 `composite` 两个变体 16768 → 9728 字节、17152 → 9984 字节（−42%），`visibility` 37376 → 35072（−6%），其余 45 个 ±1% 以内，合计 −2.1%。TLS 没有增加，只有 fs-1 的寄存器档位从 48 升到 64。
  - fs-3 的指令：2082 → 1207 条。采样 31 次、`FEXP` 26 条不变；`LD_PKA` 104 → 8，`FRCP` 94 → 14，`F32_TO_S32` 140 → 44，`FMUL` 359 → 143。少掉的是每个采样点各算一遍的 extent 换算。
  - **LOR**（exp68，979 MHz，AO 开，默认 / 开关 / 开关加 `PAN_G2_RA_TIGHT=16` 三方交替三轮，`work/chain-gcm68b.sh`；九轮都在同一种状态）。每帧：

    | | 默认 | `GCM_VN=1` | 加 `RA_TIGHT=16` |
    |---|---|---|---|
    | GPU_ACTIVE | 27.37 / 27.02 / 27.17 M | 24.97 / 25.11 / 24.71 M | 26.50 / 26.68 / 26.75 M |
    | ITER_FRAG_ACTIVE | 24.48 M | 22.30 M | 24.05 M |
    | EXEC_ISSUE_SLOT_ANY | 783 M | 718 M | 728 M |
    | FMA / SFU | 102.3 M / 13.6 M | 89.3 M / 10.8 M | 89.5 M / 10.8 M |
    | LS 读（short / full） | 75.1 M / 0.13 M | 58.7 M / 0.13 M | 61.3 M / 9.3 M |
    | EXEC_CORE_OCCUPANCY_75 | 80.7 M | 81.6 M | 53.1 M |
    | fps | 25.78 / 29.91 / 26.03 | 27.64 / 29.24 / 30.07 | 34.46 / 30.40 / 28.34 |

    开关单独用：GPU_ACTIVE −8.3%，片元迭代 −8.9%，线程数和纹理操作不变。帧率三轮平均 27.2 → 29.0，但同一配置单轮能差 4–6 fps，帧率只能当旁证。上一条链（`work/chain-gcm68.sh`，两轮）是 26.56 / 27.60 → 29.67 / 30.00，同样不能单独当证据。`skipped=0`；`building=` 只出现在启动后 2 秒，不在采样窗口里。
  - **`RA_TIGHT=16` 叠上去变差**（比只开 `GCM_VN` 多 6.9%）：fs-3、fs-4 用 16 条溢出进了 48 档，占用率计数器也变了，但同时有 23 个场景 shader 被压低一档并带上溢出（LS full 读 9.3 M、写 5.7 M）。溢出的代价比档位的好处大。只压 AO 两个 shader 的情况没有单独测。
  - 按 AO 开减 AO 关算，AO 部分现在是：发射 175 M（原厂 133 M），FMA 29.6 M（21.0 M），SFU 3.38 M（3.06 M），LS 读 1.0 M（0.02 M）。AO 关的那组没有带这个开关重测，用的是 exp66 的数。
  - **正确性证据有限**：结束画面和基线看上去一致，但两张截图不是同一时刻。`regress.sh` 36/36、`vulkan_draw` 五项与基线相同（`work/chain-syn68.sh`），可这些用例的 shader 很简单，不清楚开关有没有改到它们的二进制；native、texture_native、texture_ahb、logicop 四项在这次环境里基线也没有输出。默认开之前要补。
  - **没测**：TOTK；位 1（顶点等其它阶段，之前在 LOR 的顶点 shader 上让溢出从 6 KB 涨到 62 KB，见 `bifrost_nir.c` 里的注释）。
- **同一构建的两种状态**（原因见 2.26：DDR 频率）：有的轮次顶点侧更贵：COMPUTE_ACTIVE 39.5 M 对 47 M，TILER_ACTIVE 3.7 M 对 4.3 M，L2_EXT_W_STALL 10.3 M 对 12.8 M，GPU_ACTIVE 多 1.1–1.4 M。比较 GPU_ACTIVE 之前先看 COMPUTE_ACTIVE 是不是同一档。原因没查。
- **`PANVK_G2_ZS_PRELOAD=1` 用每帧计数器复测**（exp68，`work/chain-zs68.sh`，两轮）：线程 0.745、光栅化 quad 0.80、纹理操作 0.815、LZS 0.45–0.48，都和原厂对上；外部读 0.86，外部写不变。GPU_ACTIVE 同状态下 26.0 M → 25.33 M（−2.6%），另一轮落在贵的状态，26.40 M 对那一档的 27.19 M（−2.9%）。和 2.12 的结论一致：每帧 1380 万个预载线程只值约 0.7 M 周期。和 `GCM_VN` 一起开（一轮）23.18 M，原厂 16.48 M。
- **top 时钟域**：`gpufreq_top` 的 `gpufreq_usage` 在我们跑的时候只有 979200 那一行在涨（`work/topobs.sh`），所以 top 域跟着 core 走，`cur_freq` 的 238 MHz 是标称值。和 2.14 的结论一致，不用再查。
- **占用率计数器**：AO 部分我们 `EXEC_CORE_OCCUPANCY_75` 是 62.8 M（占那部分 core 周期的 82%），原厂三个档都接近 0。fs-3、fs-4 用 64 寄存器档（需求 49，开关打开后 55）。把它们压进 48 档的尝试见上面 `RA_TIGHT=16` 一条。

### 2.26 2026-12-10 `GCM_VN` 位 2；“三种状态”是 DDR 频率；memory group 游戏内对照；GPU 只忙 70%

- **`PAN_G2_GCM_VN` 位 2（=4，默认仍是 0，`513c272`）**：片元 shader（不含 blend、不走 kraid）在晚期 GCM 之前克隆一份 NIR，一份带值编号、一份不带，两份都编到二进制。带值编号的那份只有同时满足这些条件才采用：NIR 指令数少 5% 以上、二进制小 5% 以上、溢出和回填不多、寄存器档位和 TLS 不变大、寄存器分配没有放弃。克隆放在 `pan_nir_lower_bool_to_bitsize` 之前，否则 `nir_opt_gcm` 的循环分析会在已降级的比较上断言。
  - 离线：LOR 采用 fs-2（37376 → 35072 字节）、fs-3（16768 → 9728）、fs-4（17152 → 9984），fs-1 留在 48 档（位 0 会把它推到 64 档），合计 −1.9%。TOTK 的 7 个片元 shader 一个都不采用，二进制和关时逐字节相同（位 0 会让 fs-5 的 TLS 2576 → 4144、字节 +12.5%，fs-2/6/7 的 TLS 0 → 48）。
  - LOR（exp69，979 MHz，AO 开，关 / =4 交替三轮，`work/chain-gcm69.sh`）：每帧指令发射 780 / 784 / 781 M → 684 / 685 / 686 M（−12.3%），CVT 0.92，FMA 0.84，SFU 0.72，LS short 读 0.79，`EXEC_CORE_OCCUPANCY_75` 80 M → 47 M。同状态的 GPU_ACTIVE 27.11 / 27.03 M → 24.75 / 24.84 M（−8.4%）。`skipped=0`，回归 36/36，没有 page fault 或 device lost。
  - 默认开之前还差：TOTK 游戏内的热缓存 A/B（离线已确认二进制不变，所以预期无变化）、一个证明 AO 输出没变的正确性用例。
- **`PAN_G2_SELECT_LIMIT=N`**（默认 0，进编译器 key，`513c272`）：v15 片元 shader 的 `nir_opt_peephole_select` 上限从 64 改成 N（`bifrost_nir.c` 的优化循环和 `panvk_vX_shader.c` 的 push constant 降级两处）。fsdump 出来的 NIR 已经拍平过，离线看不出效果，只能上平板。
- **“三种状态”就是 DDR 频率**（更正 2.25 的“原因没查”和 2.14 排除项里“COMPUTE_ACTIVE 摆动而 GPU_ACTIVE 不动”的说法：它们一起动）。
  - 现象（exp69/exp70，同一构建、指令数相同，`tools/work/states.py`）：每帧 COMPUTE_ACTIVE 落在约 31.8 / 39.5 / 47.2 M，ITER_TILER_ACTIVE 3.3 / 4.0 / 4.6 M，L2_ANY_LOOKUP 36 / 49 / 55 M，L2_EXT_W_STALL 7.1 / 10.2 / 12.8 M，GPU_ACTIVE 21.5 / 23.8 / 24.8 M。片元队列落在 CSHWIF0 还是 CSHWIF2 和状态无关。
  - `ddr_devfreq`（governor 显示 `powersave`，实际由投票驱动）在我们跑的时候每 5 s 采样一次，一轮 23 个样本里 9600 MHz 6 个、7500 5–6 个、5472 9 个、4200 1–3 个（`work/freqlog.sh`；mksh 的 32 位算术会溢出，要按 9600 → 1010、7500 → −1089、5472 → 1177、4200 → −94 解码）。
  - 对照（`work/chain-ddr70.sh`，exp70，`GCM_VN=4`，不锁 / 把 `min_freq` 写成 9600000000 交替三轮）：

    | 每帧 | 不锁（三轮） | DDR 锁 9600 MHz（三轮） |
    |---|---|---|
    | GPU_ACTIVE | 23.82 / 23.72 / 23.79 M | 20.76 / 20.77 / 20.74 M |
    | COMPUTE_ACTIVE | 39.5 / 39.6 / 39.8 M | 28.6 / 28.5 / 28.3 M |
    | ITER_TILER_ACTIVE | 4.0 M | 3.0 M |
    | L2_ANY_LOOKUP | 49 M | 32.2 M |
    | L2_EXT_W_STALL | 10.2 M | 5.8 M |
    | fps | 28.8 / 28.7 / 28.8 | 33.1 / 31.8 / 31.9 |

  - 原厂同样敏感：不锁（v11，平均 8.2 GHz）16.48 M，锁 9600（qv1 / qv2）14.33 / 14.40 M；COMPUTE_ACTIVE 14.7 → 11.5 M，L2_ANY_LOOKUP 38 → 25.3 M。所以这不是我们特有的访存问题，是测量时要控制的变量。**锁频后的差距是 20.8 M 对 14.36 M，1.45 倍**（不锁时 23.8 对 16.48，也是 1.44 倍）。
  - `lorbench.sh` 加了 `LOR_DDR=1`（见 1.1）。
- **已否定：空闲掉电**。这台平板的 kbase 把 `idle_hysteresis_time` 设成 300 µs、`mcu_shader_pwroff_timeout` 设成 50 µs（kbase 自己的默认是 10000 / 800），`power_policy` 是 `coarse_demand`。用 sysfs 改成 10000 / 50 和 10000 / 800 各跑三轮（`work/chain-pm70.sh`，测完恢复 300 / 50）：GPU_ACTIVE 还是 23.3–24.6 M，COMPUTE_ACTIVE 还是 39.5 或 47 M，和不改一样。
- **提交结束的缓存刷新不能简单去掉**。`pan_kmod_kbase_csf_submit` 在每次提交的三个子队列末尾都发 `FLUSH_CACHE2`（L2、LSC clean+invalidate，other invalidate，flush id 0，即无条件），上游 panthor 是在每个 job 的 CALL 之前按用户态给的 `latest_flush` 号发，重复的会被跳过。`PANVK_KBASE_FLUSH_MODE=1`（只 clean 不 invalidate）在 LOR 里：第 8 次提交一直不完成（`CQS_WAIT_OPERATION live_value 7`），约 10.5 s 后 kbase fence 超时，内核软复位 GPU 并重载固件，LOR 的 context 被踢掉。平板没重启。这个开关只在合成测试里用过，游戏里不要再设。按 panthor 的方式重做需要改代码，而且每帧 CACHE_FLUSH_CYCLES 只有 0.13 M（原厂 0.06 M），不值得冒险。
- **memory group 的游戏内对照**（`work/chain-grp70.sh`，DDR 锁频，exp70，`GCM_VN=4`，两轮）：`PANVK_G2_MEM_GROUP=0` 时每帧 GPU_ACTIVE 24.12 / 24.09 M，默认（10）20.86 / 20.81 M（+16%）；ITER_FRAG_ACTIVE 18.8 → 22.2 M，L2_ANY_LOOKUP 32.3 → 54.2 M，L2_WRITE_LOOKUP 7.9 → 14.75 M，L2_EXT_AR_STALL 2.5 → 10.9 M；帧率 31.5 / 32.6 → 28.7 / 28.7。group 0 的访存计数器和“DDR 低频状态”很像。2.1 留下的“游戏内没有同场对照”到此补上。
- **DDR 锁频下我们对原厂的每帧比值**（qg1 对 qv1）：GPU_ACTIVE 1.46，ITER_FRAG_ACTIVE 1.45，ITER_TILER_ACTIVE 1.90，COMPUTE_ACTIVE 2.43，指令发射 1.81，CVT 2.28，FMA 1.41，SFU 1.90，片元线程 1.34，纹理过滤 1.24，LS short 读 2.87，L2_ANY_LOOKUP 1.26，L2 外部读写拍数 1.34 / 1.36，L2_EXT_W_STALL 2.19，EXEC_MSG_STALLED_LSC 4.4，MCU_ACTIVE 2.87，`EXEC_CORE_OCCUPANCY_75` 9.9；IDVS 任务数 1.23 倍而 warp 数 0.77 倍。`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` 我们每帧 343 万、原厂 90，含义没查。
- **GPU 只忙 70%**。用 GPU_ACTIVE × fps ÷ 979.2 M 算占用率：原厂 88%（锁 DDR，被 60 fps 封顶）到 100%；我们 DDR 锁频的轮次 68%，不锁的 70%，个别轮次 91%（41.7 fps 那轮）。多数轮次帧间隔 ≈ GPU 时间 + 约 10 ms：按 DDR 锁频后的 GPU 成本，跑满是 47 fps，实际 32。这段空档和 2.14、2.20 说的是同一件事；采样时三个 CPU 簇平均 1.1–1.4 GHz，原厂跑的时候中簇 2.1–2.3 GHz。
- **帧时间线：LOR 每帧提交两次，在途数 1 让 CPU 段和 GPU 段完全串行**（`work/framecap.sh`：采样窗口里 4 s 的 `atrace gfx sched`，exp70，DDR 锁频，这一轮 34 fps）。
  - LOR 的 `GPU CmdProc` 线程每帧：`vkQueueSubmit`（场景，0.1 ms 返回）→ `vkAcquireNextImageKHR`（0.1 ms）→ `vkQueueSubmit`（呈现那一步，**阻塞 19.8 ms**，135 次平均）→ `vkQueuePresentKHR`（0.6 ms）→ 约 8 ms 录下一帧 → 下一次场景提交。第二次提交在等第一次提交跑完（在途数 1 等的是 seq−1，而 seq−1 就是同一帧的场景）。
  - 所以帧间隔 29.35 ms ≈ GPU 约 20–21 ms + CmdProc 录制约 8 ms，GPU 忙 68–70%。present 间隔是 3 或 4 个 8.33 ms（屏幕 120 Hz），各占一半。
  - `dequeueBuffer` 平均 0.01 ms，不缺缓冲；`GPU CmdProc` 在窗口里占 CPU 32%（每帧约 9.5 ms），`Guest Main` 32%、最忙的 `Guest` 线程 33%，都在 4–7 号核。
  - 诊断构建（exp71，`submitstat` 多了 `extwait_ms`，新增 `acqstat`；`work/chain-dg71.sh`，这一轮 37.7 fps）把同一轮拆成了两种相位，每 5 s 一行，交替出现：

    | | 快相位 | 慢相位 |
    |---|---|---|
    | 帧率（`acqstat per_s`） | 44 | 32.5 |
    | 每帧提交数 | 2 | 2 |
    | 每帧在途等待（`blocked_ms` × 2） | 19.7 ms | 20.3 ms |
    | 每帧两次提交之外的时间（`between_ms` × 2） | 3.0 ms | 10.5 ms |
    | release 到下一次 acquire | 3.0 ms | 10.0 ms |

    两种相位的 GPU 段一样长，差的是 present 之后到下一帧开始提交的那一段：3 ms 对 10 ms。这段是游戏自己的线程在跑（驱动只占进程 CPU 的 7%，2.14），和 2.20 查到的 CPU 簇调频是同一件事。所以“2.20 的快慢两种状态”其实是一轮之内来回切换的相位，单轮帧率 32–39.5 取决于两种相位各占多少。
  - acquire 拿到的 fence 从来不是未触发的（`pending_per_s=0`，`extwait_ms=0`），提交没有在等合成器。
  - 推算（DDR 锁频、979 MHz）：一直停在快相位是约 44 fps（ADPF 的作用就是这个，2.20）；CPU 和 GPU 再重叠起来是约 50 fps。
  - 这就是“在途数 2 约 +40%”的来源：对 LOR 来说在途数 2 才等于“领先一帧”。按 1 节的约定没有去动它，是否改由用户决定（0.6）。
- **memory group 扩到所有 BO 没有用**（`PANVK_KBASE_MEM_SET=0x2800000`，CPU-cached 的池和按缺页增长的堆也进 group 10；回归 36/36）：每帧 GPU_ACTIVE 20.81 / 20.75 M，对照 20.79 / 20.68 M。
- **`PAN_G2_UNIFORM_IF=8` 和 `PAN_G2_SELECT_LIMIT=8` 在 DDR 锁频下各有约 4%**（`work/chain-mg70.sh`，exp70，都带 `GCM_VN=4`，交替两轮，先各自预热，`skipped=0`）：

  | 每帧 | `GCM_VN=4` | 加 `UNIFORM_IF=8` | 加 `SELECT_LIMIT=8` |
  |---|---|---|---|
  | GPU_ACTIVE | 20.79 / 20.68 M | 19.93 / 19.71 M（−4.4%） | 19.92 / 19.99 M（−3.8%） |
  | ITER_FRAG_ACTIVE | 18.8 M | 17.8 M | 17.9 M |
  | 指令发射 | 686 / 682 M | 606 / 604 M（−11.6%） | 613 / 613 M（−10.4%） |

  2.11 当时写“GPU_ACTIVE 不变（1.01）”，是被 DDR 状态的波动盖住了。基线四轮（qg1/qg2/qh1/qh2）在 20.68–20.86 M 之间，重复性约 ±0.5%。带 `SELECT_LIMIT=8` 的合成回归结果见链日志。阈值 4 / 2 和两者叠加在测（`work/chain-u70.sh`）。
- **帧率仍然不能当证据**：同样的每帧 GPU 成本下，日志帧率有 32–34 和 37–39.5 两档（2.20 的 CPU 调频状态）。另外 `states.py` 按每帧 31.6 万三角形折算的 fps 在场景里物体数变化时会偏（qs1 那轮 draw 数多 30%），只用 `lorbench` 打出来的 `fps=`。
- **原厂 LOR 的 shader 二进制拿不到**：`/proc/<pid>/mem` 读不了（应用不可调试、user 版系统、SELinux enforcing）。要拿就得出一个带 `wrap.sh` 的可调试 LOR 诊断包，由用户决定。
- **这次的事故**：`FLUSH_MODE=1` 那一轮卡死后清理时，链的下一轮已经起来，被留下成了孤儿进程；之后改成先 `kill -9` 链、等当前这一轮自己跑完再接新链。受影响的轮次（fk2）已丢弃。

### 2.27 2026-12-10 单 shader 对照（`vulkan_fsrun`）；原厂的 pilot 程序确认；开关锁 DDR 重测；LOR 的 Mesa 缓存上限

都在 exp70、979 MHz、DDR 锁最高档下测，看每帧 GPU_ACTIVE（M 周期）。原厂同条件 14.33 / 14.40（qv1 / qv2）。

- **`UNIFORM_IF` 的阈值没有影响**（`work/chain-u70.sh`，都带 `GCM_VN=4`，交替两轮）：

  | 设置 | 每帧 GPU_ACTIVE |
  |---|---|
  | `GCM_VN=4` | 20.79 / 20.86 |
  | 加 `UNIFORM_IF=8` | 19.89 / 19.98 |
  | 加 `UNIFORM_IF=4` | 19.88 / 19.83 |
  | 加 `UNIFORM_IF=2` | 19.86 / 20.20 |
  | 加 `UNIFORM_IF=8` 和 `SELECT_LIMIT=16` | 19.88 / 19.87 |

  指令发射 683 → 605 M。`SELECT_LIMIT` 叠在 `UNIFORM_IF` 上没有额外收益，两个开关是同一件事，只留 `UNIFORM_IF=8`。
- **其余开关叠在 `GCM_VN=4` + `UNIFORM_IF=8` 上重测**（`work/chain-re70.sh`，交替两轮，`skipped=0`，dmesg 无 page fault / reset）：

  | 设置 | GPU_ACTIVE | 相对基线 | 其他 |
  |---|---|---|---|
  | 基线（sk） | 19.92 / 19.74 | | 发射 604 M，片元线程 53.9 M，PTILES 29.3 万 |
  | `PAN_G2_FUSE_CSEL=1` | 19.53 / 19.53 | −1.5% | 发射 591 M，CVT 156 → 150 M |
  | `PAN_G2_PRELOAD_DIRECT=1` | 19.88 / 19.97 | +0.5% | |
  | `PAN_G2_HOIST=1` | 19.96 / 19.99 | +0.7% | |
  | `PAN_G2_LINK_VARY=1` + `PANVK_G2_VARY_NOFS=1` | 20.32 / 20.25 | +2.3% | ITER_TILER 3.0 → 2.5 M，ITER_FRAG 17.8 → 18.3 M |
  | `PANVK_G2_ZS_PRELOAD=1` | 18.83 / 18.94 | −4.8% | 片元线程 40.3 M、quad 54.5 M、LZS_TEST 12.7 M，都落在原厂值上；L2 外部读 16.7 → 14.4 M 拍 |
  | `PANVK_G2_TIB_SIZE=65536` | 19.57 / 19.62 | −1.2% | PTILES 19.6 万（原厂 19.7 万） |

  有收益的是 `ZS_PRELOAD=1`、`FUSE_CSEL=1`、`TIB_SIZE=65536`。前两轮重测（2.12、2.14、2.20）说“帧率不变”，是被 DDR 状态的波动盖住了。这一组的帧率在 27.5–43.2 之间乱跳，不能用（见下面缓存一条）。
- **基线对原厂还剩什么**（sk 对 qv，每帧）：GPU_ACTIVE 1.38 倍；ITER_FRAG 17.8 对 12.9 M；ITER_TILER 3.0 对 1.57 M；MCU 2.0 对 0.8 M；发射 604 对 379 M，其中 CVT 156 对 77 M，FMA 72.6 对 61.2 M，SFU 5.85 对 5.19 M；LS short 读 58.5 对 20.7 M；L2 外部写 8.46 对 6.25 M 拍，`FRAG_TRANS_ELIM` 2.1 万对 7.4 万 tile。原厂有 `ITER_COMP_ACTIVE` 0.36 M，我们是 0。
- **LOR 给 Mesa 磁盘缓存设了 256M 上限**（应用里 `MESA_SHADER_CACHE_MAX_SIZE=256M`，目录 `cache/mesa_shader_cache`）。缓存已经满了（约 4.3 万个文件）。每组编译开关的 key 不同，三组以上交替跑就互相挤掉，这两条链每一轮结束时都还有 900–1300 个变体在编（`building>0`）。每帧 GPU_ACTIVE 不受影响（和之前同一设置连续跑的值一样），帧率和 CPU 侧的观察会受后台编译线程影响。2.26 的“快相位 / 慢相位”是在这种状态下看的，要在完全预热后复核。以后一条链里最多放两组设置，或者每组先预热到 `building=0`。
- **事故：预热轮游戏启动时崩了，`lorbench` 把按键发给了前台的别的应用**。`pwb` 那一轮 LOR 在 hwui 里 abort，`lorbench` 没检查进程还在不在，之后约 140 次按键落到了前台的 `com.netease.uuremote` 上。已加保护：连续 8 次查不到游戏进程就停（`tools/device/lorbench.sh`）。这一轮的输出作废。
- **`tools/vulkan_fsrun.c`：把一个 SPIR-V 单独拿出来跑**。按模块反射出描述符、push constant 和颜色输出，片元跑全屏三角形，compute 按目标大小 dispatch；纹理内容、UBO、push constant 用环境变量给。用途：抓原厂对同一个 shader 的编译结果、比两个驱动的画面、给单个 shader 计时。构建用 `tools/fsrun-build.sh`。
  - LOR 自带的 shader 在 `files/cache/shaders/builtin_v28_spirv.lostore`：32 字节文件头（`LOSTORE1`），每条记录 64 字节头（标记 `LSSR`，SPIR-V 长度在 +48）加 SPIR-V。66 个模块里有 AO 的 `visibility` / `composite` / `compositePair`、呈现的 `pixel` 和 `presentCompute`。源码在 LOR 工程的 `gpu/shader/ambient_occlusion_hlsl.h`、`gpu/presentation.cpp`。
  - 用默认开关在 harness 里编出来的大小：呈现 18176 字节、`composite` 17664，和游戏里一致；`visibility` 37504，游戏里是 37376（差 16 条指令）。harness 编的基本就是游戏里那份。
  - **原厂二进制现在拿得到，不需要可调试的 LOR 包**。原厂用用户态门铃提交，建完管线以后没有 kick ioctl，`libtrace_ioctl.so` 原来按 kick 触发的快照抓不到。加了 `mali_g2_trace_snapshot()`，`vulkan_fsrun` 跑完后调用。原厂的可执行内存是 gpu_va `0x8000_0000_x000` 的映射，应用的片元 shader 在 `0x80000000d000` 那一块。
- **LOR 的呈现路径**：`aa=1` 时先用 `pixel` 在 1920×1280 上做一遍 FXAA（片元），再用 `presentCompute`（compute，16×16 一组）双三次放大到 3408×2272，每像素 20 次采样。
- **原厂的 pilot 程序确认了**（2.2、2.12 的推测）。每个管线除了主 shader，在 `0x80000000c000` 还有一小段代码，里面有 `LOAD`（读 UBO）→ `FRCP` / `FMUL` / `FADD` / `F32_TO_S32` → `STORE.i128` 的程序，以及 `LEA_BUF_IMM` + `LOAD.i128` + `STORE.i128` 的整段拷贝。`composite` 和 `compositePair` 的这一段完全相同（两者的 uniform 表达式相同）。它每个 draw 跑一次，把只依赖 uniform 的值算好写进 FAU，主 shader 直接当操作数用。原厂的计数器里有 `ITER_COMP_ACTIVE`（每帧 0.36 M），我们没有。还差一步没做：对上主 shader 读的 FAU 槽就是这段代码写的那几个。
  - 静态指令数：`composite` 原厂主 shader 566 条，我们默认 2208、`GCM_VN=4` 1216；`visibility` 原厂 1382，我们 4384（我们按 `[unroll]` 全展开，原厂没有）；呈现 `pixel` 原厂 1671，我们 2288。
  - **场景 shader 里约三成指令只依赖 uniform**（`work/pilotest.py`，对 `work/lorbin25u` 的 2341 个片元二进制做线性的寄存器追踪，是默认开关编的）：193 万条里 29.8% 的源全部来自 FAU、常量和 uniform 地址的读取，主要是 `ICMP` 15.8 万、`MOV` 13.6 万、`AND` 6.4 万、`IADD_IMM` 5.3 万、`RSHIFT` 4.5 万、`CSEL` 3.1 万。另有 uniform 地址的 `LOAD` 2.5%、`MOV_IMM` 3.1%、条件是 uniform 的 `BRANCH` 7.7%。这是 Xenos 翻译出来的 shader 里“读标志字、移位、与、比较”的模式。
  - **但原厂没有把这三成搬走。** `fixtures/lor-pipeline-stats-compare.txt`（3029 对片元变体，管线统计）里原厂主 shader 合计 182.8 万条、pilot 13.4 万条，我们 202.1 万条。pilot 平均每个变体 44 条，只占主 shader 的约 7%；原厂主 shader 比我们少约 10%。所以静态上 pilot 只对应约 7% 的指令，上面的 29.8% 是我们自己代码里“可以搬”的上限，不是原厂实际搬走的量。
  - 动态上我们每帧 CVT 146.5 M、原厂 77 M（带 `ZS_PRELOAD=1`），差 69 M。这个数和 29.8% 只是量级相近，没有按执行次数加权，不能当证据。静态指令数接近而执行数差这么多，更像是执行路径不同（哪些块被跳过），不是 pilot。
  - 按已有的弹性估收益：`UNIFORM_IF=8` 是发射 −11.6% 换 GPU_ACTIVE −4.4%。发射数完全追平原厂（580 → 379 M）按这个比例也只有约 −13%，pilot 是其中一部分，大概是个位数百分比。实现它要动编译器和 draw 路径（每个 draw 一个 compute 任务），先不做。
  - pilot 写的 FAU 槽和主 shader 读的槽没有逐个对上：`composite` 的 `STORE` 覆盖 0–103 字节，主 shader 读的 FAU 半字是 0–25 连续再加 27 / 29 / 31–36；`visibility` 写 0–109 字节，主 shader 读 0–27 连续、跳过 28。边界对得上，但 pilot 里有一段三个 shader 完全相同的代码，没有拆开看。保持“静态证据，槽位未逐个核对”。
  - 2.13 的 `BDA_PUSH` 是这个思路的一小部分（只搬读取，用命令流指令在 tiler 队列上拷），当时没有锁 DDR，“无收益”的结论不能当成对 pilot 的否定。
- **AO 和呈现 shader 单独计时：开 `GCM_VN=4` + `UNIFORM_IF=8` 以后和原厂持平**（`work/fsrun-check.sh`，每个 pass 的时间取两个 pass 数之间的斜率，两轮；每次提交的固定开销 0.1–1 ms，已经不在里面）：

  | shader（目标） | 原厂 | 我们默认 | 我们 `GCM_VN=4` + `UNIFORM_IF=8` |
  |---|---|---|---|
  | `visibility` SSAO（960×640） | 1.43 ms | 0.91 | 0.80–0.87 |
  | `visibility` GTAO（960×640） | 1.43 | 1.41 | 1.22 |
  | `composite`（1920×1280） | 1.67 | 4.00 | 1.81 |
  | `pixel` FXAA（1920×1280） | 0.18 | 0.40 | 0.26 |
  | `presentCompute` 放大（3408×2272） | 2.03 | 2.24 | 1.85 |
  | `pixel` 放大（片元后备路径） | 2.1–2.2 | 1.7–2.3 | 1.85 |

  - 画面对过：FXAA 逐位相同；放大的 RGBA8 结果有 0.02% 的像素差 1；`visibility` 的深度分量相同，遮蔽分量 38400 个像素里 5 个差超过 0.01（SSAO 一个采样点落在阈值两边）。原厂 compute 的目标确实被写了。我们的默认 / `GCM_VN=4` / 加 `UNIFORM_IF=8` 三种设置在所有用例上哈希相同，这几个 shader 上两个开关的输出没有变。
  - **限制**：输入是合成的（深度是带台阶的斜坡，没有天空，UBO 是手填的）。游戏里按 AO 开关算，原厂的 AO 每帧只花 1.74 M 周期（2.25），harness 里是 3.1 ms，说明游戏里的内容让带分支的代码提前退出得更多。所以这张表只说明“同样的输入下两边一样快”，游戏里各占多少由 `work/chain-ao70.sh`（AO 开 / 关，我们对原厂，锁 DDR）来回答。
- **TOTK 上 `GCM_VN=4` 和 `UNIFORM_IF=8` 没有影响**（`work/chain-totk70.sh`，exp70，标题画面，979 MHz，DDR 锁最高档，每组先预热一轮再交替三轮，取 t ≥ 50 s）：

  | 设置 | 三轮 fps |
  |---|---|
  | 默认 | 27.63 / 28.18 / 27.83 |
  | `GCM_VN=4` | 28.27 / 27.65 / 28.41 |
  | 加 `UNIFORM_IF=8` | 28.03 / 27.39 / 28.12 |

  三组平均 27.88 / 28.11 / 27.85，在噪声内。个别轮次有 1–34 个跳过的 draw（预热不完全），不影响结论。**锁 DDR 以后 TOTK 是约 27.9 fps**，之前不锁时是 21.4–21.7（2.11）；原厂的 28.57（2.2）是不锁 DDR 测的，两边要在同样的 DDR 状态下重测才能比。
- **结论**：后处理这几个 shader 在合成输入下已经持平。剩下的差距在哪些 pass 上，要看 `work/chain-ao70.sh` 的游戏内对账。pilot 不是主要来源（静态约 7%）。

### 2.28 2026-12-10 开关叠加后的对账；`BDA_PUSH` 锁 DDR 是 −7%；RGBA16F 目标没有 transaction elimination

都是 979 MHz、DDR 锁最高档，看每帧 GPU_ACTIVE（M 周期）。

- **五个开关一起，AO 开 / 关各测两轮**（`work/chain-ao70.sh`，exp70，`GCM_VN=4`、`UNIFORM_IF=8`、`ZS_PRELOAD=1`、`FUSE_CSEL=1`、`TIB_SIZE=65536`，下面叫“开关栈”；先预热到 `building=0`）：

  | 每帧 | 原厂 AO 开 | 我们 AO 开 | 原厂 AO 关 | 我们 AO 关 |
  |---|---|---|---|---|
  | GPU_ACTIVE | 14.22 / 14.25 | 18.37 / 18.42 | 12.08 / 12.13 | 15.76 / 15.80 |
  | ITER_FRAG_ACTIVE | 12.81 | 16.34 | 10.47 | 13.77 |
  | ITER_TILER_ACTIVE | 1.56 | 2.99 | 1.55 | 2.99 |
  | 指令发射 | 379 | 567 | 245.6 | 423 |
  | CVT | 77.2 | 140.6 | 46.2 | 112 |
  | LS short 读 | 20.7 | 59.0 | 20.7 | 57.2 |
  | 纹理读拍数（`BEATS_RD_TEX`） | 38.8 | 45.4 | 29.4 | 37.0 |
  | L2 外部写拍数 | 6.26 | 8.50 | 6.18 | 8.21 |
  | `FRAG_TRANS_ELIM` | 7.4 万 | 2.1 万 | 6.7 万 | 2.1 万 |
  | `TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` | 0 | 3.52 | 0 | 1.49 |
  | 日志帧率 | 60（封顶） | 34.2 / 34.4 | 60 | 37.9 / 38.0 |

  - 开关栈把我们从 19.83 M 降到 18.39 M（−7.3%），对原厂 1.29 倍。
  - **AO 不是差距所在**：AO 本身我们 2.61 M、原厂 2.13 M，只差 0.48 M。关掉 AO 还差 3.67 M（1.30 倍），在场景和呈现部分。
  - 片元线程数、tile 数两边已经一样（40.5 M、19.6 万）。
  - 画面对过（b11 对 n11 的结束截图）：一致。场景里有火星、烟和角色身上的光球在动，不是完全静止的画面。
- **`PAN_G2_BDA_PUSH=5` 是 −7.1%**（`work/chain-bp70.sh`，叠在开关栈上，交替两轮，测量轮 `building=0`）：

  | 每帧 | 开关栈 | 加 `BDA_PUSH=5` |
  |---|---|---|
  | GPU_ACTIVE | 18.40 / 18.34 | 17.01 / 17.13 |
  | ITER_FRAG_ACTIVE | 16.43 / 16.38 | 14.91 / 14.93（−9.0%） |
  | ITER_TILER_ACTIVE | 3.05 / 2.99 | 3.46 / 3.45 |
  | MCU_ACTIVE | 1.98 / 1.97 | 2.07 / 2.18 |
  | LS short 读 | 59.0 / 59.2 | 23.2 / 23.3（原厂 20.7） |
  | 指令发射 | 568 | 515 |
  | CVT | 141 | 127 |

  对原厂 1.20 倍。2.13、2.14 说“LS 读少了但时间不变”，是没锁 DDR 时被波动盖住了；位 2（分支里的读取也搬）当时也没单独测。代价是 tiler 多 0.44 M（每个 draw 前在命令流里拷）。**2.19 记的三个问题还在**（片元的常量在顶点队列上拷，目标阶段是片元的屏障管不到；位 2 会无条件读分支里才会读的地址；每个 draw 都重新拷），所以仍然默认关，只适合 LOR 这种 CPU 写常量、指针始终有效的应用。
- **RGBA16F 的渲染目标上我们没有 transaction elimination，原厂有**。LOR 的场景目标都是 RGBA16F 的 AFBC 图像（格式 97，每帧约 29 个 1920×1308 的 pass）。
  - 两处把它挡掉了：`panvk_should_checksum` 只给不超过 4 字节的格式建 CRC 表；v14 以上 AFBC 目标的 CRC 要 `PANVK_G2_AFBC_CRC=1` 才开。所以 2.14 测 `AFBC_CRC` 在 LOR 上“无效”：它只管到 RGBA8 的几个 pass。
  - 新开关 `PANVK_G2_CRC_BPP`（默认 4，exp72）：CRC 表的像素字节数上限。
  - 合成测试（`work/te-probe.sh`，`vulkan_tiles` 1920×1308，每帧 400 个内容相同的 pass，两轮；每个 pass 的时间 = 帧中位数 ÷ 400）：

    | 目标格式 | 原厂 | 我们默认 | `AFBC_CRC=1` | `AFBC_CRC=1` + `CRC_BPP=8`（exp72） |
    |---|---|---|---|---|
    | RGBA8 | 105 µs | 120–125 | 104–110 | |
    | RGBA16F | 120–126 | 202–203 | 210–215 | 111–113 |

    计数器：原厂在两种格式上 `FRAG_TRANS_ELIM` 都满（每个 tile 都跳过）；我们默认是 0，RGBA16F 上外部写拍数是原厂的 89 倍、`L2_EXT_W_STALL` 75 倍；exp72 打开后和原厂一样。**内容不变的 RGBA16F pass，我们默认比原厂慢 1.65 倍，全部是写回。**
  - 这只说明内容没变的 tile。游戏里能跳过多少要看 `work/chain-x72.sh`（exp72，开关栈 / 加 CRC / 再加 `BDA_PUSH=5`）。内容变化时的正确性还没有专门的用例。
  - 另外 RGBA16F 上我们的 `FRAG_PTILES` 是原厂的 1.85–1.94 倍，就是 2.14 的 tile buffer 大小（`TIB_SIZE=65536` 修）。

### 2.29 2026-12-10 按功能拆分；exp72 的 CRC 在游戏里是负收益；TOTK 锁 DDR 和原厂在 2% 以内；纹理读偏多还没查清

条件同 2.28（979 MHz、DDR 锁最高档、每帧 M 周期，开关栈 = 2.28 的五个开关）。

- **差距按功能拆开**（`work/chain-feat70.sh` 逐项改 LOR 的 `settings.ini`，跑完恢复并 `cmp` 过；AO 一行取自 2.28）：

  | 部分 | 原厂 | 我们 | 差 | 比值 |
  |---|---|---|---|---|
  | 整帧（n11 / b11） | 14.22 | 18.37 | 4.15 | 1.29 |
  | 动态阴影（`dynamic_shadows=0`） | 1.71 | 3.06（另一种换算 4.1） | 1.35（2.4） | 1.79 |
  | AO | 2.13 | 2.61 | 0.48 | 1.23 |
  | bloom、景深、运动模糊 | 0.51 | 1.00 | 0.49 | 1.96 |
  | 其余 | 9.87 | 11.70（10.7） | 1.83（0.8） | 1.19 |

  - **阴影最集中**。打开阴影多出来的量：指令发射我们 83.5 M、原厂 30.8 M（2.7 倍），CVT 24.0 对 5.4（4.5 倍），LS short 读 10.1 对 0.45，`CSHWIF0_WAIT_BLOCKED` 7.7 对 0，粗 quad 数两边一样（14–15 M）。打开阴影时多跑的 shader 在我们这边多做了一倍半的算术，常量全靠 LS 读。数据分不出是阴影图 pass 还是接收阴影的场景 shader。下一步从这里入手：抓 `dynamic_shadows` 开 / 关时不同的那几个片元 shader，离线对指令。
  - **阴影一行是一个范围**。关掉阴影后每帧三角形数变了，`cntdiff.py` 的归一要换数。表里按原厂稳定 60 fps 反推出每帧 25.2 万（基线 31.6 万），两边都用它；这样换算，我们每帧的 tile 数也和原厂对上（11.5 万）。如果改用我们自己的日志帧率（45.39）换算，是每帧 23.4 万，阴影成本变成 4.1、差 2.4，“其余”只剩 0.8。计数器窗口只有 6 秒，日志帧率是 20 秒平均，所以我更信前一种，但没有直接证据。“先查阴影”两种算法下都成立。同一配置下两边的比值不受影响：关阴影后是 1.22 倍。
  - **原厂的 `vsh`、`vpp` 两轮没确认锁在 979 MHz**：日志里 `usage=` 是空的（`busy979=0.0%`），进地图也多按了几次键。阴影和后处理两行的原厂数字按“可能没锁频”看待。
  - 后处理三项：我们多出来的主要是纹理读（`BEATS_RD_TEX` 7.3 对 3.1）和 `EXEC_MSG_STALLED_TEX`（4.2 对 0）；指令发射也多 6.6 M（原厂 −0.6）。
  - 内部分辨率 720：8.67 对 11.17（1.29 倍）。按片元线程数线性拟合，每线程成本 1.29 倍，固定部分 1.28 倍（2.92 对 3.75 M）。差距不随分辨率变。
- **exp72 在游戏里打开 CRC 是负收益**（`work/chain-x72.sh`，两轮交替，`building=0`）：

  | 每帧 | 开关栈 | 加 `AFBC_CRC=1`、`CRC_BPP=8` | 再加 `BDA_PUSH=5` |
  |---|---|---|---|
  | GPU_ACTIVE | 18.34 / 18.30 | 18.92 / 18.74（+2.8%） | 17.37 / 17.64 |
  | `FRAG_TRANS_ELIM` | 2.1 万 | 8.4 万（原厂 7.5 万） | 8.4 万 |
  | L2 外部写拍数 | 8.51 | 6.81（原厂 6.24） | 6.84 |
  | L2 外部读拍数 | 14.42 | 16.40 | 16.41 |
  | 纹理读拍数 | 45.4 | 49.3 | 49.4 |
  | 指令发射 | 567 | 582 | 530 |

  - 跳过的 tile 数和写拍数都到了原厂的水平，但读多了 2.0 M 拍、纹理读多 3.9 M、发射多 14.5 M，净结果变慢。多出来的像是预载：CRC 打开后有更多 tile 要先读回再写（猜测是 CRC 还没有效时强制写干净 tile，`pan_crc_maybe_enable_flushed` 的 `force_clean_tile_write`；没有验证）。查清这一条之前 `PANVK_G2_CRC_BPP` 没有用处。
  - exp70 上单开 `AFBC_CRC=1`（`work/chain-crc70.sh`）：18.35 对 18.34，没有变化，只多跳过 1.4 万个 tile。
  - 画面：x11、x21 的结束截图各看了一张，没有残留块。只有静止截图，不算正确性验证。
  - `BDA_PUSH=5` 在 exp72 上重复出来：比同一行的 CRC 配置低 7.0%。
- **TOTK 锁 DDR 对原厂**（`work/chain-tv70.sh`，标题场景，各预热一轮再测两轮，`skipped` 0 或 1）：原厂 28.79 / 29.03（预热轮 29.08），exp70 默认 28.49 / 28.41（预热轮 28.47）。三轮平均 28.46 对 28.97。两边是先后跑的，没有交替；同一个默认配置在 2.27 那次是 27.88，场次间的漂移和这个差一样大，所以只能说“在 2% 以内”。之前记的“21.5 对 28.6”是我们没锁 DDR、原厂那次 DDR 恰好在高档的结果。
- **纹理读偏多、direct path：没查清**。`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` 在游戏里我们 3.5 M、原厂 0。
  - `vulkan_tiles` 探针（`work/dp-probe.sh`）没有在我们这边复现出 direct path（默认、`noafbc`、`linear` 三种布局都是 0），触发条件没找到。原厂关掉压缩后走 direct path，那两组也更慢（37.9 对 34.8 ms，26.9 对 21.3 ms），但和压缩本身分不开。
  - 单 shader 计数器（`work/fsrun-cnt.sh`）：`visibility` 我们全走 direct path，每个 pass 862 µs，原厂走纹理缓存，1455 µs，我们快 41%。但两个 shader 上我们的外部纹理读都更多：`BEATS_RD_TEX_EXT` 在 `visibility` 是 41.6 万对 26.1 万，`composite` 是 42.9 万对 34.7 万（多 24–59%）。游戏里同一个量是 26.8 对 23.4 M。
  - 所以“外部纹理读偏多”在单 shader 测试里复现了。单独跑快，不代表在带宽吃紧的整帧里没有代价。
- **`composite` 在合成输入下慢的 8% 是 transaction elimination**（1814 对 1675 µs）：测试里每个 pass 内容相同，原厂的外部写拍数是 0，我们照写。和 2.27 的“持平”不矛盾。
- **之前几段链打印的 dmesg 计数无效**：`chain-re70`、`chain-totk70`、`chain-ao70` 用的是 `grep "a\|b"`，toybox 的 grep 不认 `\|`，永远是 0。这一节和 2.28 的链都改成 `grep -E`，结果都是 0；07:14 手工用 `-E` 查过一次也是 0。
- **GPU 之外的帧时间（2.30 复核）**。`p11` 打开了 `BDA_PUSH=5`，为 43.58 fps。`b11` 只用五个开关，为 34.15 fps。从各自的平均帧间隔扣除 GPU 忙时，分别剩约 5.6 和 10.5 ms。若保留这样的空档，即使 GPU 成本追平原厂的 14.5 ms，整帧也约为 40–50 fps。同一配置内的快慢相位见 2.26，仍需在缓存预热到 `building=0` 后复核（2.27）。

### 2.30 LOR 原始帧时间复核与两倍性能预算

离线复算 `work/framecap-qh1.ftrace` 中进程 4708、提交线程 12632 的 135 个完整帧。相邻两次 `QueuePresentKHR` 入口间隔平均 29.35 ms，P95 为 34.21 ms。前一次 present 返回到下次场景 submit 入口平均 8.44 ms，P95 为 11.16 ms。第二次 submit 平均 19.85 ms，P95 为 21.55 ms，其中包含等待本帧场景 GPU 工作完成的时间。acquire 平均只用 0.10 ms。

GPU 979.2 MHz、DDR 锁最高档，以同场景每帧 31.6 万个三角形折算 `GPU_ACTIVE`，单位为百万周期。原厂两轮（n11/n12）为 14.219 / 14.252，五个实验开关（b11/b12）为 18.368 / 18.421，加 `BDA_PUSH=5`（p11/p12）为 17.005 / 17.130。

| 同画质目标 | 每帧 GPU 预算 | 相对 17.07 M 还需削减 |
| --- | ---: | ---: |
| 120 个真实帧/秒，整帧 8.33 ms | 最多 8.16 M | 52% |
| 同频、同工作量的 GPU 吞吐达到原厂两倍 | 约 7.12 M | 58% |

原厂这组游戏设置封顶 60 fps。验证 120 fps 需要无此上限的同场景样本并测实际呈现。按 2.29 的分项，即使把阴影、AO 和三项后处理都视为零成本，原厂其余部分仍用 9.87 M 周期。要达到两倍还要分析基础场景中高频 draw 的实际 GPU 成本。

阴影优先区分阴影图绘制和之后读取阴影的 draw。相邻 LOR 源码 `patches/graphics_effects.cpp:42–54` 显示关闭 `dynamic_shadows` 会直接跳过逐光源绘制投影物深度的函数。应先核对被测应用对应版本，再按 draw 和 pipeline 区分两端的开销。另一个可验证的线索来自 RGBA16F CRC。v15 的 `csf/panvk_vX_cmd_draw.c` 与 `pan_desc.h` 在有 CRC header 时可将局部预载改为全 tile 预载（TSIX-2033）。原始四轮（x01/x02、x11/x12）的光栅化 quad 从 54.69 / 54.77 M 升至 63.73 / 63.59 M。还需记录哪些 pass 实际更改了预载模式才能确定原因。

**与骁龙 8 Gen 3 的对照。** 用户提供的 3DMark Wild Life Extreme 分数约为 O3 12000、8 Gen 3 4600。按分数等于平均 fps 乘以 167 换算，约为 71.9 和 27.5 fps。2.61 倍描述的是这一 4K 测试场景，两台设备的驱动版本和测试模式仍待核实。[UL 计分公式](https://support.benchmarks.ul.com/support/solutions/articles/44002201775-how-is-the-3dmark-wild-life-extreme-score-calculated-)

用户确认骁龙 8 Gen 3 的 TOTK 1080p 60 fps 使用 Turnip，同机高通原厂驱动达不到该帧率。另一组上游记录采用不同条件，Adreno 750 在 720p 空岛场景关闭 GPU heap 约 15 fps，打开后为 27.6–30 fps。O3 的上传分配量约为 34 MiB/帧（2.4），实际 CPU 拷贝量和时间待测。O3 的现有帧率来自标题或过场，跨平台游戏差距仍需同场对照。用相同游戏构建、存档位置、内部分辨率和输出分辨率，在 8 Gen 3 同机比较高通原厂与 Turnip，在 O3 同机比较原厂与 PanVK，记录每帧 GPU 毫秒数、呈现间隔、CPU 拷贝量与耗时。[TOTK 上游 GPU heap 记录](https://github.com/mamcjr/TOTKDroid/blob/727915858666f3381a2cc244c5b077a0de4b86e9/runtime/nvn/vulkan/device.c#L2164-L2169)

### 2.31 v15 BDA 常量预载合并相邻写入

同一批 BDA 常量写向连续的 FAU 目标字时，用一条 `STORE_MULTIPLE` 合并写入，源地址和读取数量保持不变。`PAN_G2_BDA_PUSH` 仍默认关闭。2.19 记载的跨阶段可见性、条件分支提前读取和每个 draw 重复拷贝问题仍需处理。

[离散 BDA 测试 shader](../fixtures/tiles_bda_sparse.frag) 从 12 个间距 32 字节的源地址读取 vec4，逐分量核对预填值。日志为 `globals=12 cand=12 promoted=12 words=48 runs=12`。测试在 64×64 目标上每帧绘制 1 个全屏 draw 和 256 个单像素 draw，GPU 锁 979.2 MHz，DDR 锁 9600 MHz。每轮取 61 帧的 GPU 时间戳中位数。

| GPU 时间（µs） | 旧版 exp72（第 1、4、5、8 轮） | 仅含合并写入的候选版（第 2、3、6、7 轮） |
| --- | --- | --- |
| 各轮中位数 | 572.192、568.032、568.576、573.856 | 454.112、461.728、460.064、459.744 |
| 四轮中位数 | 570.384 | 459.904 |

八轮均为 `render_bad=0`，故意跳过数据填充时检出 8192 个像素不匹配。ASan/UBSan 模型另测了 1.5 万个场景。此次合并令该合成负载的 GPU 时间下降 19.4%。LOR 的 7.1%（2.28）来自旧版 BDA 开关对比，合并写入与编译器改动叠加后的游戏实测见 2.33。

### 2.32 v15 省去零扩展后的符号判断

16 位无符号数零扩展到 32 位后必定非负。v15 编译器将 `zext16(a) >= 0` 折叠为真，将 `imin(zext16(a), b) >= 0` 简化为 `b >= 0`，随后清理因此恒真的分支。离线重编 50 份 LOR NIR，默认配置下 48 份二进制逐字节相同。fs-3 从 16768 降至 16512 字节，fs-4 从 17152 降至 16896 字节，两者均保持 64 寄存器档、TLS 为 0。开 `GCM_VN=4`、`UNIFORM_IF=8`、`FUSE_CSEL=1` 重编全部 50 份时仍有 48 份逐字节相同。fs-3 和 fs-4 的字节数持平，fs-4 的 `CSEL.s32.lt` 从 15 条降至 10 条，`BRANCHZ` 从 109 条降至 107 条。

在 Mali-G2 上用只含本节改动的 exp74 跑 LOR 环境光遮蔽合成 shader（`composite.spv`），输入为合成纹理，目标 1920×1280。GPU 锁 979.2 MHz，DDR 锁 9600 MHz。默认和调优配置各按基线、候选、候选、基线顺序测量。每次分别跑 4 和 16 个 pass，各取 20 帧的中位时间，两者相减后除以 12，得到下表每个 pass 的耗时。原始数据见本地 `tools/work/nir-comp-test-result.log`。

| 编译配置 | 基线两轮（ms） | exp74 两轮（ms） | 两轮均值（ms） | 变化 |
| --- | ---: | ---: | ---: | ---: |
| 默认 | 4.042、4.018 | 3.866、3.869 | 4.030 → 3.867 | −4.04% |
| `GCM_VN=4`、`UNIFORM_IF=8` | 1.813、1.820 | 1.804、1.784 | 1.816 → 1.794 | −1.24% |

16 次输出的哈希均为 `26464d9b81045988`。调优配置的差值只有 0.022 ms，两轮对照尚不足以确认稳定收益。这组离屏实测覆盖 AO 合成这一个 pass。动态阴影尚待单独测量。与 2.31 的 BDA 合并写入叠加后的整帧结果见 2.33。

### 2.33 LOR 实际场景复测 BDA 合并写入与 NIR 简化

A 为 exp72，B 为包含 2.31、2.32 两项改动的 exp75（与 `f0caad2` 源码树一致）。两边使用同一存档 `u11_0_scrw`、相同画质、2.28 的五项开关及 `BDA_PUSH=5`。GPU 锁 979.2 MHz、DDR 锁 9600 MHz。B1 开始采样时仍有 346 个变体在编译，列为预热。以下四轮均为 `building=0`、`max skipped=0`。

| 按采样顺序 | A1 | B2 | B3 | A2 |
| --- | ---: | ---: | ---: | ---: |
| 计数器窗口内实际显示帧数 | 213 | 209 | 246 | 243 |
| GPU_ACTIVE，按实际显示帧数折算（M 周期/帧） | 17.1138 | 17.2336 | 16.9165 | 16.9104 |
| GPU_ACTIVE，按历史三角形数折算（M 周期/帧） | 17.0176 | 17.1349 | 16.8183 | 16.8856 |
| 游戏日志平均帧率（fps） | 35.23 | 41.02 | 40.51 | 39.71 |

B 相对 A 的两轮均值，按实际显示帧折算的 GPU_ACTIVE 增加 0.37%，按历史三角形数折算增加 0.15%。`ITER_TILER_ACTIVE` 下降 3.19%，片元成本持平，四轮呈现间隔 P95 在 33.27–33.37 ms。两项改动叠加后，这个场景未显示出整帧提升，现有对照只覆盖组合效果。截图中的场景有动态内容，画质检查未做逐像素比对。测试结束后已恢复设置、驱动、频率和前台应用。

### 2.34 O3 上 64 MiB 连续上传的分段计时

在设备端运行 `./vulkan_submit DRIVER.so upload [source_memory_type]`。可选参数指定源缓冲区的 Vulkan 内存类型索引。原有提交测试仍用 `./vulkan_submit DRIVER.so COMMANDS FRAMES BYTES`。上传测试先用 CPU 写入映射缓冲区，再用 GPU 拷贝至读回缓冲区，等待 fence 后逐字节校验。

在同一台 O3 上依次测原厂、exp72、原厂、exp72。绑 CPU 6（1.8048 GHz），GPU core/top 设为 979.2 MHz，DDR 为 9.6 GHz。原厂和 PanVK 的源内存类型分别为 8、1（flags 均为 `0x7`），读回类型为 12、2（均为 `0xb`）。每轮传输 64 MiB，预热 2 次，取随后 9 次的中位数。含预热在内，44 次读回全部正确。

| 每次 64 MiB（ms） | 原厂 1 | exp72 1 | 原厂 2 | exp72 2 |
| --- | ---: | ---: | ---: | ---: |
| CPU memcpy 到映射内存 | 3.348 | 4.514 | 3.580 | 4.484 |
| GPU copy 时间戳 | 2.300 | 2.203 | 2.301 | 2.209 |
| CPU 开始写入至 fence 完成 | 8.316 | 8.457 | 8.792 | 8.912 |

两次配对中，PanVK 的 CPU 写入各多用 1.17 和 0.90 ms，GPU copy 各少用约 0.10 ms，写入开始到 fence 完成的差距是 +0.14 和 +0.12 ms。各行独立取中位数。源内存为 host-coherent，显式 flush 未执行。两个读回类型均需在 fence 完成后 invalidate，其耗时在表外。两次 exp72 的 GPU 忙时统计各含一个 576 MHz 计数，其余记录在 979.2 MHz；四轮运行中的频率采样均见目标档位。这组结果适用于单次连续传输，TOTK 每帧实际拷贝的大小、次数和耗时仍需游戏采样。原始日志为本地 `tools/work/upload-bench/o3-ab.log`。

### 2.35 LOR 动态阴影的整帧成本与绘制命令

在 LOR 1.2.0 的同一存档 `u11_0_scrw`，内部设置 1080 档（主目标 1920×1280），交换链 3408×2272，AO 开启。PanVK 用 exp72（驱动 SHA-256 前缀 6d3c8d72ee）、2.28 的五项开关加 `BDA_PUSH=5`。各轮 GPU core 979.2 MHz、DDR 9600 MHz，未采 CPU 频率和温度。每轮以 6 秒计数器窗口内实际显示的帧数为分母，按 SurfaceFlinger 呈现时间去重。单位为百万 GPU_ACTIVE 周期/显示帧。

| 动态阴影 | PanVK | 显示帧数 | 原厂 | 显示帧数 |
| --- | ---: | ---: | ---: | ---: |
| 2× 阴影图 | 17.0856 / 17.2044 | 259 / 211 | 14.2772 | 360 |
| 1× 阴影图 | 16.7893 | 239 | 14.1927 | 360 |
| 关闭 | 14.2957 | 291 | 12.4151 | 361 |

从关到 2×，PanVK 整帧增加 2.79–2.91 M，原厂增加 1.86 M，差额约 **0.93–1.05 M**。这组比较采用六项开关和实际显示帧计数，与 2.29 的五项开关、三角形归一口径不同。2× 降到 1× 会同时改变 CPU 和 GPU 负载，整帧差值无法单独归给绘制投影物深度的 pass。PanVK 各轮已预热到 `building=0`。原厂达到 60 fps 上限，采样起点仍有纹理变体后台编译，其数据保留作带后台工作的对照。

在 2×、1×、关闭、原厂 2× 四种运行中各用 F1 抓连续三帧，共 12 帧，抓取与硬件计数窗口分开。逐帧使用 `python tools/lor_shadow_draws.py CAPTURE_DIR`（`4b6f7c7`），将投影 draw 实际绑定的 t1 地址追到同帧最近一次深度 resolve。开阴影多出的 101 条 guest 命令中，52 个 draw 使用 resolve 对应的主阴影深度目标（候选写入者）、10 个 draw 进行投影、31 个 draw 使用主场景深度目标、7 个 draw 使用其他 pitch 的目标，另有 1 次 resolve。投影管线为 VS `99c2b4b0960a9ccd`、PS `d55a20d004031279`。这些计数确定了后续分别计时的目标，各类 draw 的 GPU 时间仍待测。

原始计数、F1 捕获和七轮结束截图在本地 `tools/work/lor-shad76/`。截图核对为同一山谷镜头，动态特效相位有差异。应用内打包报告 ZIP 写入不受支持，12 份逐帧状态文件完整。七轮应用日志未见 device lost、page fault 或 GPU reset 字样。测后已恢复原设置、驱动选择、频率范围及前台应用。

### 2.36 v15 片元 shader 复用纹理句柄的寄存器对

`PAN_G2_REUSE_TEX_PAIR=1` 允许同一基本块的 `TEX_SINGLE` 复用已对齐的 64 位句柄寄存器对。低字必须为同一 SSA 值，高字必须为同一 SSA 值或同一 FAU uniform。编译器只在估算寄存器需求至少还有两个空位时启用复用。开关默认关闭，关闭时沿用原编译器缓存 key，开启时使用不同的 key。

对 50 份历史 LOR 片元 NIR 回放，新增开关默认关闭时每份二进制的 SHA 与改动前相同。两边都开启 `GCM_VN=4`、`UNIFORM_IF=8`、`FUSE_CSEL=1`，仅切换寄存器对复用，有 13 份二进制改变，其中 12 份指令减少，指令总数从 86767 降到 86411。每份 shader 的 TLS、寄存器溢出与回填、寄存器档位均持平。三个 shader 在同一档内分别多用 2、4、2 个寄存器。

取游戏 shader 包中的投影 VS `99c2b4b0960a9ccd`、PS `d55a20d004031279`，在 G2 上用五组游戏描述符布局、24 字节 push constant、RGBA16F 单采样目标创建管线。投影片元模块的特化值为 `SpecId 0=0x68800`、`SpecId 1=0xb6800`。实机编译结果如下。游戏内是否选中这个特化变体及其实际耗时，仍需运行时验证。

| 投影片元编译配置 | 关闭 → 开启复用的指令数 | MOV | 代码大小（字节） |
| --- | ---: | ---: | ---: |
| `BDA_PUSH=5` | 368 → 339 | 85 → 56 | 3072 → 2816 |
| `BDA_PUSH=0` | 425 → 405 | 93 → 73 | 3456 → 3328 |

`BDA_PUSH=5` 两边均使用 34 个寄存器，含 17 条纹理指令，未发生溢出。另用 64×64 RGBA16F 双纹理测试验证输出。命中复用后，片元指令从 46 降到 44，两个结果逐字节比较，32 KiB 全部相同。单独替换任一纹理都会改变输出。日志与读回数据保存在本地 `tools/work/lor-shad76/offscreen/`。

双纹理用例放大到 512×512 后，每帧连续执行 4 个 pass，以 G2 硬件时间戳计时。GPU core 锁 979.2 MHz、DDR 锁 9600 MHz。开关按 ABBA、BAAB 交替共八轮，每轮 80 帧。关闭时四轮的帧内中位 GPU 时间为 322.976、322.880、323.776、322.880 µs，开启时为 323.072、322.176、322.304、322.176 µs。两组中位数为 322.928 和 322.240 µs（−0.21%），分布有重叠，未测到清晰提速。八轮输出哈希均为 `99e3de28e4202885`。本地记录在 `tools/work/lor-shad76/timing-result.log`。

### 2.37 `PAN_G2_BDA_PUSH` 的两个正确性问题已修，加了 GPU 写入用例

2.19 记的三个问题里修了两个，开关仍默认关（exp77，源码在 `970c680` 之上）。

- **片元常量读到旧值。** 提升到 FAU 的片元常量由命令流在顶点/tiler 子队列上拷。目标阶段只有片元的屏障原来不让这个子队列等，前面的 GPU 写入还没完成就拷了。现在 `add_cs_deps` 对 render pass 之外的内存屏障和缓冲屏障做一步加宽：目标含片元阶段、访问含 uniform / storage / shader 读，并且开了片元提升时，顶点子队列也一起等（`g2_bda_push_widen_dst`）。图像屏障不动。
- **分支里的读取被提到分支外。** 位 2 原来把所有分支里的读取都提上去，应用的越界保护就没了。现在分支里的读取只有落在“同一个指针上无条件读取的首尾字节之间”才提升，这段字节肯定在同一个缓冲里。位 3（`=13`）保留原来不设限的行为，只用于测量。
- **会写内存的 shader 不提升**（`store_global`、`store_ssbo`、atomic，或 `info.writes_memory`），它自己的读取可能要看到自己的写入。
- 每个 draw 重新分配并拷贝这一条没动。

验证（平板，`tools/vulkan_bdawrite.c`，64×64，每帧两次“GPU 写缓冲 → 只指定片元阶段的屏障 → draw”，写入分别走 `vkCmdCopyBuffer` 和 compute）：

| 驱动 | `BDA_PUSH` | 拷贝写入 | compute 写入 |
| --- | --- | --- | --- |
| 原厂 | – | 200 帧全对 | – |
| exp72（未修） | 5 | 每帧全错，读到上一次的值 | 每帧全错 |
| exp77 | 0 | 全对 | – |
| exp77 | 5 | 全对 | 全对 |
| exp77 | 13 | 全对 | 全对 |

trace 确认 exp77 上确实做了提升（`promoted=3 words=12`），不是空过。`BDAWRITE_OUTSIDE=1` 把分支里的读取挪到无条件读取范围之外（偏移 48）：`=5` 只提升 2 个（多出来的一个按范围规则丢掉），`=13` 提升 3 个，两边输出都对。

回归（`work/chain-syn77.sh`）：exp77 默认设置 36/36；六个开关（`GCM_VN=4`、`UNIFORM_IF=8`、`ZS_PRELOAD=1`、`FUSE_CSEL=1`、`TIB_SIZE=65536`、`BDA_PUSH=5`）一起开也是 36/36。`vulkan_draw` 的 texture、vertex_store、fragcoord、drawid、instbase 两种设置都过。稀疏 BDA 用例（`tiles_bda_sparse`）在 `BDA_PUSH` 0、1、5、13 下都过。测后 dmesg 没有 page fault、device lost、GPU reset。`native`、`texture_native`、`texture_ahb` 和 logic op 这四项这次没有输出，exp72 上也一样（平板前台是别的应用，窗口模式起不来），所以六个开关下的 logic op 这次没有验证到。

没覆盖的情况：render pass 的 subpass 依赖代替显式屏障的写法；屏障在 render pass 里面。

### 2.38 LOR 片元 shader 的公共尾段：指令数差很多，计时持平

LOR 每个翻译出来的片元 shader 结尾都是同一段：按 uniform 选比较函数的 alpha test、按 `xeFlags` 钳位颜色、两个按位判断。阴影图的片元 shader `1936817ead3b7b7d` 只有一行深度计算加这一段，并写 `SV_Depth`。`fixtures/tiles_xe_epilogue.frag` 照着这段写了一个用例（`-DXE_DEPTH` 写深度，`-DXE_PLAIN` 去掉尾段作对照），`tools/v15_disasm.py` 把原厂和我们编出来的 v15 二进制反汇编出来对照。

- **静态对比**（flags 全清的路径）：我们默认 96 条；开关栈（`GCM_VN=4 UNIFORM_IF=8 FUSE_CSEL=1 BDA_PUSH=5`）95 条，实际执行约 48 条；原厂 61 字，实际执行约 18 条。原厂直接对 FAU 字做 `BRANCH`，钳位用 `FCLAMP`，`BLEND` 不用先搬到 r0–r3，没有开头的 MOV。
- **计时**（`work/xe-epi-time.sh`，1920×1308、每帧 9 个 pass、41 帧取中位、GPU 979.2 MHz、DDR 锁最高档、两轮，单位 µs）：

  | 用例 | 原厂 | exp77 默认 | exp77 开关栈 |
  | --- | ---: | ---: | ---: |
  | 彩色，带尾段 | 1419 / 1425 | 1610 / 1613 | 1422 / 1416 |
  | 彩色，无尾段 | 1365 / 1365 | 1438 / 1427 | 1434 / 1429 |
  | 写深度，带尾段 | 1458 / 1457 | 1698 / 1697 | 1335 / 1337 |
  | 写深度，无尾段 | 1939 / 1941 | 1988 / 1989 | 1986 / 1982 |

- **结论**：开关栈下带尾段的用例和原厂持平（彩色）或更快（写深度 −8%），执行指令数 48 对 18 没有变成时间。按尾段改指令选择（对 AND 结果直接分支、`AND_IMM`、`FCLAMP`、`BLEND` 的寄存器、开头的 MOV）这条路停掉，没有写代码。这是第三次“指令数差很多、时间不动”（静态 1.03 倍、2.36 的 −0.2%、这次），以后不拿指令数挑目标。
- 默认设置比开关栈慢 13%（彩色）和 27%（写深度），是开关默认开的又一个依据。
- “写深度，无尾段”三个配置都比带尾段慢 0.3–0.65 ms，这组对照不可用，只看绝对值。
- 无尾段的彩色用例上开关栈比原厂稳定慢约 66 µs（4.8%），原因未查，是目前最便宜的复现。
- 用例只走了 flags 全清的路径。
- **2.39 更正**：上面“没有变成时间”只在这个轻用例里成立。前面垫上重的 shader 主体以后，同一段尾段我们比原厂多花 1.5–2.8 倍的时间，“这条路停掉”的结论作废。

### 2.39 2026-12-10 尾段在核心忙的时候是要花时间的；`PAN_G2_ISEL`（默认 0）；`BDA_PUSH` 的屏障加宽收窄

条件：GPU 979.2 MHz、DDR 锁最高档。LOR 的数是每帧（每 31.6 万三角形）的百万周期。

- **exp77 的基线**（`work/chain-def77.sh`，预热到 `building=0`，dmesg 0）：全默认 22.93（d71）；六个开关（`GCM_VN=4 UNIFORM_IF=8 ZS_PRELOAD=1 FUSE_CSEL=1 TIB_SIZE=65536 BDA_PUSH=5`）17.33 / 17.40 / 17.31（s71 / s73 / s74）；原厂 14.33 / 14.40（qv1 / qv2）。`BDA_PUSH=13`（多一条范围规则）17.25 / 17.32，和 `=5` 没有差别。
- **`BDA_PUSH` 的屏障加宽只对能写缓冲区的源生效**（`518202e`）。exp77 比 exp72 慢 1.2%（17.28 对 17.07）是 2.37 加的加宽造成的：游戏每个 pass 之间那条“附件写 → 片元读”的屏障也被加宽，tiler 要等上一个 pass 的片元作业。现在源访问里没有 `SHADER_WRITE`、`STORAGE_WRITE`、`TRANSFER_WRITE`、`MEMORY_WRITE`、变换反馈写入就不加宽。`vulkan_bdawrite` 各配置 200 帧全对（exp79）。
- **轻用例的扫描**（`work/xe-sweep.sh`，无尾段的彩色用例，原厂 / 开关栈，µs，两轮）：1920×1308 时 1 个 pass 307 / 274（我们快），9 个 1364–1376 / 1410–1415，33 个 4373–4527 / 4642–4732；64×64 时 1 个 10 / 17，9 个 50.5 / 64.5，33 个 145 / 176。每个 pass 多出来的量随面积变（64×64 约 0.75 µs，全尺寸 10–14 µs），不是固定开销。`NO_BARRIER`、`REPEAT_LOAD` 没有影响。
- **重用例**（`fixtures/tiles_xe_epilogue.frag -DXE_HEAVY=N`，尾段前面垫 N 轮纹理加算术；`work/xe-heavy.sh`）。尾段的成本 = 带尾段 − 不带尾段，µs，9 个 pass 1920×1308，两轮一致：

  | 主体 | 原厂 | exp77 默认 | exp77 开关栈 |
  | --- | ---: | ---: | ---: |
  | N=2 | 193 | 821 | 547 |
  | N=6 | 365 | 784 | 574 |
  | N=16 | 375 | 782 | 569 |

  核心被主体占住以后，尾段的指令数就变成时间。不带尾段的主体我们每轮慢约 4%（N=6：3241 对 3366）。这个用例是 FMA 为主（每 warp 23 条 FMA 对 2–4 条 CVT），LOR 是 CVT 为主，所以它只说明“会变成时间”，不能用来估 LOR 里的份额；两边的计数器采样长度差 15 倍，也不能用。
- **指令发射换时间的斜率**（已有的锁频计数器）：只动编译器的开关是每少 1 次发射省 0.16–0.22 个 core 周期（`UNIFORM_IF` 684 → 605 M 次，`FRAG_ACTIVE` 277.7 → 264.2；`FUSE_CSEL` −12.6 M 次，GPU_ACTIVE −0.30）。`EXEC_ISSUE_SLOT_ANY + EXEC_STARVE_ARITH` 约等于 3.5 × `EXEC_CORE_ACTIVE`，像是每个 core 四条算术通道；通道利用率原厂 53%、我们 58%。发射差 136 M 次（515 对 379）全补上值 1.6–2.7 M 的 GPU_ACTIVE，不够到 14.2。
- **AO 关掉以后差得更集中**（b01 / n01 对 b11 / n11，五个开关时）：AO 自己我们 145.7 M 次发射、40.6 M core 周期，原厂 133 M、36.1 M，只差 12%。不带 AO 的部分发射 423 对 246 M 次、CVT 112 对 46 M。`EXEC_CORE_OCCUPANCY_75` 我们 37.9 M、原厂 4.4 M，其中 28 M 属于 AO（AO 关时 9.8 对 4.2），但 AO 的时间差很小，所以这个计数器不是差距的指标。
- **不在片元里的那部分**：`GPU_ACTIVE − GPU_ITER_ACTIVE`（没有迭代器在跑、GPU 还醒着）我们 1.5–1.67 M，原厂 0.77 M。`MCU_ACTIVE` 2.1–2.4 对 0.77 M。按片元作业数摊，LOR 里我们每个 19–21 千周期（每帧 112 个作业），原厂 4.3 千（179 个）；合成用例里两边一样，都是 6.3–7.2 千。也就是 LOR 的命令流里有合成用例没有的东西在占 MCU。探针 `work/mcu-probe.sh`（LOR 1.2 的屏障对、每个 pass 多个 draw、BDA）已排队。tiler 侧 `ITER_TILER_ACTIVE` 3.5 对 1.56，`PRIMASSY_POS_SHADER_WAIT` 2.7 对 0.9（tiler 在等位置着色）。
- **我们后端的 FAU 规则比硬件严**。原厂二进制和上游参考编译器（`references/upstream-reference/mesa-26.2.5/src/panfrost/compiler/kraid/legalize.rs`）都表明：常量 0 不占那 64 位（原厂有 `AND r0 <- k, 0, u0`、`CSEL r7 <- u4, 0, k, r1`，24 处）；两个 uniform 字可以来自同一页的不同 64 位槽（`FCLAMP r1 <- r7, u0, u8`，8 处）。原厂没有一条指令带三个非零 FAU 字。
- **`PAN_G2_ISEL`**（`debug.mesa.pan.g2.isel`，默认 0，位掩码，进编译器缓存 key，只对 v15）：

  | 位 | 作用 | LOR 50 个片元 dump 的静态指令数（基线 84661） |
  | --- | --- | ---: |
  | 0（1） | `if (x != 0)` / `(x == 0)` 直接对 x 分支，不先比较 | 84544 |
  | 1（2） | 多处使用的比较折进每个判零的 CSEL | 84525 |
  | 2（4） | 在两条以上指令里和别的 FAU 冲突的 uniform 字只搬一次寄存器 | 84526 |
  | 3（8） | `UNIFORM_IF` 把每个被选的值算两条指令 | 不变（这批 dump 里 if 已经拍平） |
  | 4（16） | 常量 0 不占 FAU 的 64 位 | 84516 |
  | 5（32） | 两个 uniform 字可以在同一页的不同槽 | 84659 |
  | 6（64） | 寄存器分配：拷进对齐寄存器对的值落在对子能起头的位置 | 83340 |
  | 7（128） | 指针低字加的常量变成 LOAD 的 `byte_offset` | 79937 |
  | 8（256） | `FMIN(FMAX(x, lo), hi)` 合成一条 `FCLAMP` | 84206 |
  | 9（512） | 寄存器分配：从 BLEND 的颜色寄存器往回，沿着产生它的指令链要同一个寄存器 | 84661（6 个 shader 变差） |
  | 10（1024） | AND 的小常量掩码用常量表里的一个字节或半字，不先 MOV | 84517（要和位 4 一起用） |

  位 0–7 一起 78572（−7.2%，CVT 46241 → 40237，4 个 shader 从 64 档降到 48 档）；位 0–8 加位 10 是 77987。每种组合 50 个 shader 都能编，`ISEL=0` 的二进制和不带这些改动的逐字节相同。这批 dump 是 `UNIFORM_IF`、`BDA_PUSH` 之前的 NIR，位 0、3 的效果只能看游戏里的对照。
  - `FCLAMP` 在 IR 里借 `FCMP_OR.f32` 带一个 `fclamp` 标志（布局相同），打包时改两个操作码字段：位 30–32 写 0b010，位 51–52 写 0b11。NaN、`lo > hi` 的行为要靠 `fixtures/tiles_clamp.frag` 在实机上对（位 8 开和关的图必须一样）。
  - 位 7 假设 32 位加法不回绕，和 `BDA_PUSH` 的假设一样。
- **exp79 实机正确性**（位 0–7，`work/chain-syn79.sh`）：`fixtures/tiles_flagbits.frag`（对 uniform 字和逐像素字的单个位做分支和选择，结果按字节输出）在 64×64 和 320×200 下，原厂、默认、每一位单开、255、开关栈各组合共 18 种配置的图 md5 全部相同；尾段用例彩色和写深度各 9 种配置 PASS；`vulkan_bdawrite` 8 种配置全对；回归默认 36/36、开关栈加 `isel=255` 36/36，`vulkan_draw` 五项通过。位 8–10 在 exp80 里，还没上机。（2.42 A 更正：已在 exp80 上机，见那里。）
- **exp79 计时**（N=6 的重用例，带尾段，µs，两轮）：原厂 3609 / 3608，开关栈 3940 / 3943，加 `ISEL=15` 3809 / 3820，加 `ISEL=255` 3825 / 3827；不带尾段的主体我们 3366。尾段成本从 574 降到 443–459，原厂 368。位 0–3 拿到了这部分，位 4–7 在这个用例里没有贡献。
- 回放剩下的差别（开关栈加全部位，flags 全清的路径 23 条对原厂 18 条）：三处 `AND` 加 `BRANCHZ`（原厂直接对 pilot 预先算好的 FAU 字分支）、一处给 CSEL 用的 `AND`、钳位下界的四个常量 0、两条只带流控的 NOP。再往下要像原厂那样把只依赖 uniform 的值在 draw 之前算好。
- `tiles_xe_h6` 在 `vulkan_tiles` 里对任何驱动（含默认配置）都是 `TILES_FAIL`：重主体改了颜色，和内置的期望值对不上。它只用来计时，exp80 的链改为比各配置的图 md5。
- **LOR 里的对照**（exp79，`work/chain-isel79.sh`，预热到 `building=0`，交替两轮）：

  | 每帧 M | 六个开关（s81 / s82） | 加 `ISEL=255`（a81 / a82） | 原厂（qv1） |
  | --- | ---: | ---: | ---: |
  | GPU_ACTIVE | 16.86 / 16.91 | 16.56 / 16.75 | 14.33 |
  | ITER_FRAG_ACTIVE | 14.87 / 14.93 | 14.59 / 14.63 | 12.93 |
  | EXEC_ISSUE_SLOT_ANY | 513 / 515 | 477 / 479 | 379 |
  | EXEC_INSTR_CVT | 126.6 / 127.0 | 109.0 / 109.4 | 77.2 |
  | EXEC_CORE_ACTIVE | 215.0 / 215.9 | 211.1 / 211.0 | 178.2 |
  | EXEC_WARP_REG_BLOCKS_3_5 | 1.46 / 1.47 | 1.10 / 1.10 | 1.01 |
  | COMPUTE_ACTIVE | 29.4 / 29.5 | 28.2 / 27.9 | 11.7 |

  `ISEL=255` 是 GPU_ACTIVE −1.4%（−0.23 M），发射 −36 M 次。同样六个开关，exp79 比 exp77（17.31–17.40）低约 0.47 M，就是上面屏障加宽收窄拿回来的。按这个斜率，剩下的 100 M 次发射差最多值 0.8 M，而差距还有 2.3 M，所以后面不再单独追片元尾段。
- 链脚本里又写了一次 `grep "a\|b"`（toybox 不认，见 2.29），`chain-isel79.sh` 第 17 行那道检查无效，这次靠人工看日志补上。以后一律 `grep -E`。

### 2.40 2026-12-10 顶点 shader 的三份 IDVS 拷贝没有被专门化；`PAN_G2_IDVS_SPEC`（默认 0）

- **现象**：DDR 锁频下顶点侧 `COMPUTE_ACTIVE` 我们 28–31 M、原厂 11.7 M（2.4–2.7 倍），`LS_MEM_WRITE_SHORT` 1.92 对 0.54 M，`LSU_ACTIVE` 1.5 对 0.43 M，`PRIMASSY_POS_SHADER_WAIT` 2.7 对 0.9 M。`EXEC_CORE_ACTIVE` 的差（211 对 178 M）里有一半量级是它。顶点 warp 只有片元的 0.3%，但 `work/lorbin25u` 里 376 个顶点二进制平均 3400 条指令。
- **原因**（`bifrost_nir.c` 的 `bifrost_make_unified_idvs_shader`）：v12 以上把顶点 shader 做成一份“统一 IDVS”程序，整个 shader 克隆三份，分别套在 `shader_output & POSITION / ATTRIB / VARY` 的 if 里，再把每份里的 `load_shader_output_pan` 换成对应的常量，让常量折叠删掉别的输出。换常量的循环写的是 `nir_foreach_block_in_cf_node_safe(block, &out_block->cf_node)`，`out_block` 是 then 分支的第一个基本块，块节点只包含它自己，所以**只有第一个块里的读取被替换**。`pan_nir_lower_vs_outputs` 把这次读取和输出的 store 放在函数末尾；shader 只要有控制流（LOR 的顶点 shader 都有，`UNIFORM_IF` 留下的分支、循环），末尾就不在第一个块里，三份拷贝全都保留整个 shader，输出的 store 变成运行时判断。结果是位置那一遍把所有 varying 也算一遍，点大小那份再算一遍，varying 那一遍把位置也算一遍。单块的顶点 shader（`vulkan_tiles`、回归用例）不受影响，所以合成用例一直看不出来。
  - 证据：`lorbin25u/0-9ed77ae3.bin` 里三份拷贝各 451–475 条，每份都有全部 `LOAD` 和全部 17 个 `STORE`，位置拷贝里还留着 `AND u232`（shader output 字）加 `BRANCH`。
- **`PAN_G2_IDVS_SPEC=1`**（`debug.mesa.pan.g2.idvs.spec`，默认 0，进编译器缓存 key 的 flags 位 16）：替换改成遍历整个 if。关着时二进制逐字节不变。
- **主机回放**（`work/isel/vs.sh`，`work/vsdump` 的 64 个 LOR 顶点 NIR dump，都是原来会溢出到栈的，开关栈加 `ISEL=255`）：

  | | 关 | 开 |
  | --- | ---: | ---: |
  | 指令数 | 152654 | 66242（−57%） |
  | CVT | 76851 | 31048 |
  | LOAD / STORE 消息 | 23476 | 8120 |
  | 代码字节 | 2455296 | 1071872 |
  | 有栈溢出的 shader | 28 | 5 |

  `vs-1` 开了以后：位置拷贝 400 条，点大小拷贝 24 条，varying 拷贝 922 条（原来三份各约 1000 条）。
- **实机正确性**（exp82，`work/chain-idvs82.sh`）：`fixtures/fsrun_vsflow.vert/.frag`（位置、点大小、16 个 varying 都出自次数随顶点变的循环；片元给每个 varying 不同的权重，alpha 写深度）在 64×64 和 320×200、RGBA16F 和 RGBA8 下，默认、`IDVS_SPEC=1`、开关栈、开关栈加 `IDVS_SPEC`、再加 `ISEL=255`、`GCM_VN=6 UNIFORM_IF=2` 六种配置的 hash 相同；RGBA8 下和原厂相同（RGBA16F 下我们和原厂本来就差末位，和这个开关无关）。这个顶点 shader 的代码从 17936 字节降到 4880。单块的 `fsrun_vary16.vert` 不变。回归单开 `IDVS_SPEC=1` 36/36，开关栈加 `ISEL=255` 加 `IDVS_SPEC=1` 36/36，`vulkan_draw` 五项两种配置都通过，dmesg 0。回归和 `vulkan_draw` 的顶点 shader 都是单块的，只说明开关没有碰坏别的；真正走到改动的是 `fsrun_vsflow` 和 LOR。
- **LOR 里的对照**（exp82，交替两轮，预热到 `building=0`；a = 开关栈加 `ISEL=255`，i = a 加 `IDVS_SPEC=1`）：

  | 每帧 M | a91 / a92 | i91 / i92 | 原厂 |
  | --- | ---: | ---: | ---: |
  | GPU_ACTIVE | 16.59 / 16.55 | 16.81 / 16.52 | 14.33 |
  | ITER_FRAG_ACTIVE | 14.48 / 14.61 | 14.51 / 14.53 | 12.93 |
  | ITER_TILER_ACTIVE | 3.20 / 3.21 | 2.84 / 2.84 | 1.59 |
  | COMPUTE_ACTIVE | 27.8 / 27.9 | 23.9 / 23.9 | 11.7 |
  | PRIMASSY_POS_SHADER_WAIT | 2.44 / 2.45 | 2.07 / 2.07 | 0.92 |
  | EXEC_STARVE_ICACHE | 29.6 / 30.2 | 25.0 / 24.6 | 13.3 |
  | MCU_ACTIVE | 2.15 / 1.99 | 2.35 / 2.03 | 0.74 |

  **顶点侧变轻了（tiler −11%，顶点核心时间 −14%），整帧没有变。** 指令少了一半多而顶点时间只少 14%，说明顶点着色的时间主要不在指令数上；`LS_MEM_WRITE_SHORT` 没变（1.92 对原厂 0.54），那是 17 个输出的 store。原厂 84% 的可见图元走 DVS，被剔除的图元不算 varying 也不写，我们是每个顶点都写。下一步看 `LINK_VARY=1` 加 `VARY_NOFS=1`（2.22 测的时候 varying 那一遍还是整个 shader，现在不是了）：`work/chain-lv82.sh`。
- **管线统计里顶点 shader 的静态数**（`work/pstats/pipeline-stats.txt`，LOR 的 `diag/pipeline-stats` 分支打出来的，默认开关时抓的；788 对顶点变体）：原厂 23.5 万条算术指令（平均 298），我们 129.6 万（平均 1644），5.5 倍。单块的小 shader 两边一样（20 对 22），所以单位可比。三份拷贝占了 3 倍，剩下约 1.8 倍。原厂另有 `Vertex pilot shader`。
- **延迟 varying 着色重测：顶点侧降到接近原厂，整帧还是不变**（`work/chain-lv82.sh`，exp82，交替两轮，`building=0`；i = 开关栈加 `ISEL=255` 加 `IDVS_SPEC=1`，l = i 加 `LINK_VARY=1`、`VARY_NOFS=1`）。合成闸门：`fsrun_vsflow` 五种配置哈希一致，回归 36/36，`vulkan_draw` 五项通过，dmesg 0。

  | 每帧 M | i93 / i94 | l93 / l94 | 原厂 |
  | --- | ---: | ---: | ---: |
  | GPU_ACTIVE | 16.56 / 16.48 | 16.69 / 16.48 | 14.33 |
  | ITER_FRAG_ACTIVE | 14.59 / 14.53 | 14.67 / 14.61 | 12.93 |
  | ITER_TILER_ACTIVE | 2.83 / 2.83 | 2.24 / 2.21 | 1.59 |
  | COMPUTE_ACTIVE | 23.96 / 23.94 | 15.34 / 15.43 | 11.7 |
  | FRAG_ACTIVE | 215.9 / 215.0 | 213.3 / 212.6 | 185.2 |
  | LS_MEM_WRITE_SHORT | 1.92 | 0.83 | 0.54 |
  | EXEC_MSG_STALLED_LSC | 3.46 / 3.43 | 1.12 / 1.14 | 0.67 |
  | L2_EXT_W_STALL | 7.26 / 7.24 | 4.10 / 4.13 | 2.64 |
  | EXEC_STARVE_ICACHE | 25.2 / 25.1 | 20.8 / 20.7 | 13.3 |
  | PRIM_VISIBLE_DVS | 0 | 6.9 万 | 9.9 万 |

  顶点核心时间 −36%，varying 写入、LS 停顿、外部写停顿都大幅下降，tiler −0.6 M。片元 +0.07 M（两轮一样），GPU_ACTIVE 持平或略高。**2.22 的结论成立：顶点侧现在不在整帧的关键路径上。** tiler 和片元是并行的，`GPU_ITER_ACTIVE − ITER_FRAG_ACTIVE` 两边都只有 0.44–0.64 M。要降 GPU_ACTIVE 只有两处：片元迭代器的时间（14.6 对 12.9 M）和没有迭代器在跑的时间（`GPU_ACTIVE − GPU_ITER_ACTIVE`，1.5 对 0.76 M）。`LINK_VARY`、`VARY_NOFS` 维持默认关（没有收益；省下的外部写对整机带宽有没有好处没测）。
- **exp82 两条链结束时 `am force-stop` 都卡住了**（`cmd activity force-stop` 不返回，游戏进程已经不在）。手工杀掉这条命令后链继续。之后的链脚本用 `timeout 30 am force-stop`。

### 2.41 2026-12-10 CRC 目标把预载改成了每个 tile 都跑；`PANVK_G2_CRC_INTERSECT`（默认 0）；帧时间的三块

- **GPU_ACTIVE 拆成三块**（exp82，开关栈加 `ISEL=255`，每帧 M，a92 / i92 对原厂 qv1）：

  | 部分 | 算法 | 我们 | 原厂 | 差 |
  | --- | --- | ---: | ---: | ---: |
  | 片元迭代器在跑 | `ITER_FRAG_ACTIVE` | 14.5–14.6 | 12.93 | 1.6 |
  | 只有 tiler 在跑 | `GPU_ITER_ACTIVE − ITER_FRAG_ACTIVE` | 0.44 | 0.64 | −0.2 |
  | 没有迭代器在跑 | `GPU_ACTIVE − GPU_ITER_ACTIVE` | 1.5 | 0.76 | 0.75 |

  以后判断一个改动看 `ITER_FRAG_ACTIVE` 和 `GPU_ITER_ACTIVE`，`MCU_ACTIVE` 每轮自己会摆 ±0.2 M。tiler 侧的改动（`IDVS_SPEC`、延迟 varying）进不了 GPU_ACTIVE，见 2.40。
- **2.29 里“CRC 打开后读变多”的原因找到了**。`panvk_vX_cmd_draw.c` 的 `init_layer_fragment_state` 里 `force_clean_tile = ct.rts || ct.zs || ct.s || has_crc`，传给 `pan_fix_frame_shader_mode` 以后 INTERSECT 变成 ALWAYS、PREPASS_INTERSECT 变成 PREPASS_ALWAYS（TSIX-2033 的规避，针对的是 clean tile write）。也就是说只要目标带 CRC，`ZS_PRELOAD=1` 换来的 INTERSECT 就被改回去，颜色预载也在每个 tile 上跑。exp72 的计数器对得上（x01/x02 关 CRC，x11/x12 开，每帧 M）：`FRAG_QUADS_RAST` 54.7 → 63.7，`FRAG_LZS_TEST` 12.76 → 16.16，纹理过滤 60.9 → 67.0，`BEATS_RD_TEX` 45.4 → 49.3，L2 外部读 7.21 → 8.2；同时 L2 外部写 4.33 → 3.48、`BEATS_WR_TIB` 14.67 → 11.44（原厂 12.1）、`FRAG_TRANS_ELIM` 2.1 万 → 8.4 万（原厂 7.4 万）。写省下来了，读回去多花的更多。
- **原厂的做法**（`work/vendor-snap/totkb-vendor-decoded.txt`，64×64 RGBA8 合成用例）：LOAD 的 FBD 是 `CRC Read/Write Enable: true`、`Empty Tile Read/Write: true`、`Pre Frame 1: Intersect`、`Color clean tile write enable: 0x0`；清屏的 FBD 是 CRC 加 clean tile write 0x1、pre-frame Never；不带 CRC 的 FBD 才用 `Pre Frame 1: Always`。规则是“没有任何缓冲要 clean tile write 时用 INTERSECT”。v11 以上 CRC 无效时靠 `crc_init` 种子（`patch_crc_init`，`cmd_invalidate_crc` 会换种子），不需要为 CRC 强制写干净 tile（`patch_crc_valid` 只在 v10）。
- **`PANVK_G2_CRC_INTERSECT=1`**（`debug.mesa.panvk.g2.crc.intersect`，默认 0，`0ae2571`，exp83）：`force_clean_tile` 里去掉 `has_crc` 这一项，`ct.rts`、`ct.zs`、`ct.s` 照旧强制 ALWAYS。只有和 `PANVK_G2_AFBC_CRC=1`、`PANVK_G2_CRC_BPP=8` 一起开才有意义。预期上限约 0.45 M（写回省的那部分）。
- **`tools/vulkan_teseq.c`**（`fixtures/teseq.frag`、`teseq_spv.h`，`fsrun-build.sh` 一起编）：同一个目标上连续 18 步，覆盖清屏后整屏画、LOAD 局部画、同内容重画、A→B→A、不画只 LOAD、`vkCmdClearColorImage` 后 LOAD、renderArea 小于目标、一个 command buffer 三个 pass。每步读回算哈希，自检（应相等的步相等、每轮和第 0 轮一致），格式 37 有 CPU 参考。`TESEQ_ROUNDS` 轮数，`TESEQ_DEPTH=1` 带 D32。用法 `vulkan_teseq <driver.so> <w> <h> [97|37]`。

### 2.42 2026-12-10 `PAN_G2_ISEL` 位 8–10 上机；片元标志位测试移到命令流（`PAN_G2_PILOT`，默认 0）

#### A. exp80：`PAN_G2_ISEL` 位 8–10 的合成回归和计时

- 位 8 = FCLAMP，位 9 = 寄存器偏好，位 10 = AND 掩码取自常量表。
- 合成回归（`work/chain-syn80.sh`）：
  - `tiles_xe_epilogue` 在 64×64 和 320×200 下，所有配置的图像 md5 一致（`919c7b719c7a`、`12ea3a578ea3`）。
  - `TILES_PASS`（颜色和深度）：`ISEL=256`、`ISEL=2047`、开关栈加 `ISEL=2047`。
  - `vulkan_bdawrite` 三种模式 200 帧 bad=0。
  - `regress` 默认 36/36，开关栈 36/36。`vulkan_draw` 两种配置各 5/5。`dmesg` 0。
- 计时（µs，`render_median_us`，1920×1308，979.2 MHz，两轮）。v = 原厂，s = 开关栈，a = 开关栈加 `ISEL=255`，b = 开关栈加 `ISEL=1535`。`1535` 是位 0–8 和位 10，比 a 多位 8 和位 10，不含位 9。

  | 夹具 | 轮 | v | s | a | b |
  | --- | --- | ---: | ---: | ---: | ---: |
  | tiles_xe_epilogue | 1 | 1420 | 1424 | 1418 | 1420 |
  | tiles_xe_epilogue | 2 | 1422 | 1429 | 1427 | 1429 |
  | tiles_xe_h6 | 1 | 3608 | 3941 | 3828 | 3717 |
  | tiles_xe_h6 | 2 | 3607 | 3946 | 3826 | 3715 |
  | tiles_xe_h6p | 1 | 3245 | 3371 | 3335 | 3350 |
  | tiles_xe_h6p | 2 | 3249 | 3373 | 3340 | 3342 |

- 结论：h6 上比 a 再降 2.9%（3828 → 3717）。h6 上 b 和 v 的差是 109 / 108 µs（两轮），s 和 v 的差是 333 / 339 µs。
- LOR 里 `ISEL=2047`（或 1535）对 `ISEL=255` 的对照未测。

#### B. 片元核心周期的账

- LOR 同一场景，六个开关加 `ISEL=255` 对原厂：`EXEC_CORE_ACTIVE` 209.5 M 对 178 M（+31.5 M）。
- 两边（issue 数 + `EXEC_STARVE_ARITH` + `EXEC_STARVE_ICACHE`）/ `EXEC_CORE_ACTIVE` 分别约 3.6 和 3.5。这里不含消息等待，它的计数未列。
- 三项的增量合计里：`EXEC_ISSUE_SLOT_ANY` 473 M 对 379 M（+94 M，约 75%），`EXEC_STARVE_ARITH` 251 M 对 231 M（+20 M，约 16%），`EXEC_STARVE_ICACHE` 25 M 对 13.3 M（+11.7 M，约 9%）。
- 分单元：`EXEC_INSTR_CVT` 108.8 M 对 77.2 M（+41%），`EXEC_INSTR_FMA` 72.1 M 对 61.3 M（+18%），`EXEC_INSTR_SFU` 5.8 M 对 5.2 M。`FRAG_SHADER_THREADS`（40.4 M）和 `FRAG_WARPS`（10.1 M）两边相等。每个 quad 约 75 条执行指令对 58 条。
- 16 个核心里约 14.4 个在忙，所以片元墙钟时间和核心工作量成正比。
- 原厂有 `ITER_COMP_ACTIVE` 0.364 M（pilot 计算作业），我们是 0。

#### C. CVT 多出来的来源：标志位测试

- LOR 翻译出来的 shader 对每个纹理分量测打包的标志字。NIR 里是 `ieq(iand(ushr(flags,k),3),3)`、`== 2`、`(flags>>8)&7 == 5`、`ult/ilt(x, c)`。中等大小的变体 `fs-122`（4.7 KB，620 字）有 44 个 if。
- 我们每个测试花 RSHIFT + AND + ICMP + BRANCH（+NOP）。原厂主 shader 直接 `BRANCH u11`，测的是 pilot shader 预先算好的 FAU 字（还有 `CSEL u4,...`、`FCLAMP r, u0, u8`）。
- 4579 个 LOR 片元变体的静态 CVT 构成（`PANVK_G2_DUMP_FS_MIN` 抓的 NIR，主机回放，4194 个不同的二进制，2.65 M 条指令）：CSEL 32%、BRANCH 20%、MOV_IMM 14%、ICMP 10%、AND 7%、RSHIFT 4%（AND + RSHIFT + ICMP 合计 21%）。只依赖 uniform 的指令占 18.0%。uniform 分支 263769 个，对 uniform 的 select 占 4.8%。

#### D. `PAN_G2_PILOT`（提交 `84d3a5e`，构建 exp84）

- 做法：只依赖 FAU 字的整数/布尔表达式从片元 shader 里摘出来，编成一段直线程序（`struct pan_g2_pilot`，最多 16 个叶子、256 条运算、44 个寄存器）。支持的运算：iand、ior、ixor、iadd、isub、umin、inot、常数移位、ieq/ine、ult/uge、两边上界都不超过 INT32_MAX 时的 ilt/ige、b2i32、bcsel。
- `prepare_push_uniforms()` 里的 `g2_emit_pilot()` 在每个 draw 把这段程序发成顶点/tiler 命令流指令（`cs_and32/or32/xor32/add32/sub32/umin32/not32`、立即数移位）。结果用 `cs_store32` 写进 FAU 末尾的新字。shader 里原来的表达式换成 `load_push_constant`，布尔值是“字 != 0”或“字 == 0”。求值发生在 GPU 执行到这个 draw 的时候，和 BDA_PUSH 的拷贝一样，不会读到旧值。
- 叶子是 FAU 字。BDA_PUSH 提升上来的常量经同一个指针用 `cs_load32_to` 读；其余 FAU 字在 CPU 侧已知，直接用立即数。所以标志字要成为叶子，需要同时开 `PAN_G2_BDA_PUSH`。
- 代码位置：编译器侧 `driver/src/panfrost/compiler/pan_nir_g2_pilot.c`（`pan_nir_g2_pilot()`）；panvk 侧 `panvk_vX_shader.c` 的 `g2_pilot_hoist()`（排在 `g2_promote_bda_consts()` 之后）；命令流侧 `csf/panvk_vX_cmd_draw.c` 的 `g2_emit_pilot()`。开关进编译器缓存 key，位 0 = 片元 shader，默认 0，只对 v15。属性名 `debug.mesa.pan.g2.pilot`。
- 自检：`PAN_G2_PILOT_CHECK=N`（默认 0）在改写 shader 之前，用 N 组随机 FAU 字在 CPU 上跑一遍 pilot 程序，逐个根对比 NIR 表达式的值（`nir_eval_const_opcode`）。不一致就不改这个 shader，并打 `PILOT_CHECK_FAIL`。
- 条件根优先。新字从 `fau.total_count*2` 开始，预算是 `(FAU_WORD_COUNT − 8)*2 − 基址` 个 32 位字（`FAU_WORD_COUNT` = 64 个 64 位槽）。
- 离线结果（`tools/work/isel/pilall.sh`，4579 个变体，开关栈加 `ISEL=255` 加 `BDA_PUSH=5`，`PAN_G2_PILOT_CHECK=32`）：
  - 回放失败 0，自检失败 0。
  - 静态指令 2751128 → 2486971（−9.6%）；CVT 1725567 → 1461695（−15.3%）；FMA 993377 和 SFU 33880 不变。
  - 4566 个变体有候选。候选根 401489 个，放进去 230399 个（223743 个字，716250 条运算，平均每个 shader 约 157 条）。2810 个变体被 FAU 字预算截断，丢掉 171090 个候选（43%）。单个 shader 最多 247 条运算、80 个字。
- 样本 `fs-122`：616 → 537 条指令，CVT 402 → 323；68 个根、6 个叶子、222 条运算。
- 真机：`vulkan_bdawrite` 新增 `BDAWRITE_PILOT=1`（片元 shader 对 X 缓冲区最后 4 个字和一个 push constant 字做 13 种整数测试，z/w 通道输出，逐像素对照 CPU 算出的值）。exp84 加 `PAN_G2_BDA_PUSH=5 PAN_G2_PILOT=1` 跑 20 帧 bad=0，trace 行 `pilot stage=4 nodes=80 cand=15 roots=15 words=14 leaves=5 ops=85 base=26`，`dmesg` 0。
- 未测：完整合成回归和 LOR 对照（chain-pil84）未跑完，结果待补。（2026-12-10 更正：exp84 的合成闸门已通过，见 2.43 F；LOR 对照和计时仍未测。）
- 已知限制：
  - v15 上 FAU 字 128 以上能不能用未验证。原厂抓到的 shader 最高到 u65；上游参考编译器 kraid 不支持 v15；我们的编译器按 `PAN_MAX_PUSH=128` 写的。
  - 每个 draw 的命令流指令数对 `ITER_TILER_ACTIVE` 的影响未测。

#### E. 工具

- `tools/replay_nir.c`：`PAN_G2_PILOT=1` 时对片元 dump 跑同一趟 pilot，打印 `PILOT nodes= cand= roots= check= words= leaves= ops= base=` 和 `PILOT_OPS`（各运算的条数）。
- `tools/vulkan_bdawrite.c`：`BDAWRITE_PILOT=1`（和 `BDAWRITE_OUTSIDE` 互斥），着色器 `tools/fixtures/bdawrite.frag` 的 `-DPILOT` 变体。
- `am force-stop` 在链脚本末尾会挂住（`cmd activity force-stop` 不返回）。新脚本用 `timeout 30 am force-stop`。
- `vulkan_tiles` 拒绝大于 1000 的帧数。mcu-probe 第一版因此全空，mcu-probe2 改成 1000 帧 × 400 passes。

### 2.43 2026-12-10 `PANVK_G2_CRC_INTERSECT` 上机；`PAN_G2_ISEL` 位 11–13；`PAN_G2_PILOT` 按删除指令数排名；exp84 合成闸门通过

#### A. exp83：`PANVK_G2_CRC_INTERSECT` 上机

- 机制见 2.41。
- 合成闸门（`work/chain-te83.sh`）：
  - `vulkan_teseq` 96 行全部 `rc=0 steps=54`。12 组（格式 37 / 97 × 尺寸 64×64 / 320×200 / 1920×1308 × 深度 0 / 1）里，8 种配置（原厂、默认、`ZS_PRELOAD=1`、CRC、CRC+`ZS_PRELOAD`、CRC+INTERSECT、CRC+INTERSECT+`ZS_PRELOAD`、再加 `TIB_SIZE=65536`）每组的 md5 都相同。
  - `regress` 带 CRC+INTERSECT 属性 36/36，默认 36/36；`vulkan_draw` 5/5 `VULKAN_DRAW_PASS`；`dmesg` 0；`GATE_PASS`。
- LOR 对照：979.2 MHz，DDR 锁定，每次运行 `building=0`。i = 六个开关（2.39）+ `ISEL=255` + `IDVS_SPEC=1`；c = i + `debug.mesa.panvk.g2.afbc.crc=1`、`debug.mesa.panvk.g2.crc.bpp=8`、`debug.mesa.panvk.g2.crc.intersect=1`。每帧 M，顺序 i95、c95、i96、c96：

  | 每帧 M | i95 | c95 | i96 | c96 |
  | --- | ---: | ---: | ---: | ---: |
  | GPU_ACTIVE | 16.483 | 16.302 | 16.628 | 16.303 |
  | GPU_ITER_ACTIVE | 14.983 | 14.761 | 14.974 | 14.813 |
  | ITER_FRAG_ACTIVE | 14.540 | 14.306 | 14.533 | 14.366 |
  | ITER_TILER_ACTIVE | 2.835 | 2.792 | 2.791 | 2.784 |
  | MCU_ACTIVE | 1.990 | 2.009 | 2.161 | 1.951 |
  | FRAG_TRANS_ELIM | 0.021 | 0.083 | 0.021 | 0.083 |
  | L2_EXT_WRITE_BEATS | 8.502 | 6.829 | 8.489 | 6.810 |
  | BEATS_WR_TIB | 14.694 | 11.464 | 14.675 | 11.426 |
  | FRAG_QUADS_RAST | 54.722 | 54.556 | 54.715 | 54.553 |
  | BEATS_RD_TEX | 45.964 | 45.870 | 45.931 | 45.752 |

- c 比 i 低：`ITER_FRAG_ACTIVE` 0.17–0.23 M，`GPU_ACTIVE` 0.18–0.33 M（两对都是）；外部写 beats 约 −20%。
- c95 运行结束时的截图（裁剪）看过，没有陈旧的 tile。
- 三个属性仍默认关，默认开由用户决定。之后的开关栈应包含它们。

#### B. 图像 modifier（`PANVK_G2_LOG_MODS=1`，`mods83.txt` 在平板上，57 个不同的行）

- BC 纹理（VkFormat 133、137）和格式 103：`0x0810000000000001`（16×16 块，u 向交错）。
- 渲染目标：格式 37 / 97 为 AFBC `0x0800000000000351`；格式 130、16 为 `0x0800000000000341`；格式 9 为 `0x0800000000000041`。
- 唯一线性（`mod 0x0`）的图像是 4 个 1×1 格式 37。
- 因此没有任何尺寸的采样图像仍是线性的。
- 这些 modifier 解释不了 direct path 纹理操作（2.29：`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` 我们每帧 3.5 M，原厂 0）。未解决。

#### C. 常量阈值排序（`PAN_G2_ISEL` 位 11，值 2048；`814f498`）

- 原因：`bifrost_compile.c` 的 `compare_u32()` 把元素指针强转成整数比较，`util_qsort_r` 因此不排序，使用次数列表保持哈希表顺序。`min_count_for_fau = sorted[max_amount-1]` 取的是该下标处那个常量的次数。例：`fs-193` 有 24 个常量、34 个空闲 FAU 字，阈值算成 52，产生 100 条 `MOV_IMM`。
- 位 11 按解引用后的值降序排序。
- 离线（4579 个 LOR 片元变体，主机回放，开关栈加 `BDA_PUSH=5`）：

  | 配置 | 指令 | CVT |
  | --- | ---: | ---: |
  | `ISEL=255` | 2751128 | 1725567 |
  | `ISEL=2303` | 2607266（−5.2%） | 1581661（−8.3%） |

- `MOV_IMM` 233323 → 46345；`fs-193` 1659 → 1592，`fs-122` 616 → 574。
- 副作用：静态 NOP 117888 → 149925。block 开头的 `MOV_IMM` 原来是等待可以附着的指令（见 E）。

#### D. `PAN_G2_PILOT`：字按能删掉的指令数排名（`814f498`）

- 每个候选根的分数是删掉它时一起消失的 shader 指令数（它独占的 cone；共享的表达式平分给能到达它的根）。非条件根要付一条读取的指令。
- 共享同一个值的根共用一个字，字的分数是各根分数之和。分数小于 1 的根，以及单纯的 `ieq/ine(FAU 字, 0)` 测试，被丢掉（不省指令）。
- 只选了部分根时，表达式只有在所有使用者都被改写后才消失；被选根的其余使用者改读新字。
- `tools/replay_nir.c` 打印 `condcand= condkept= ranked= gone=`，以及 `PILOT_OPS` 直方图。
- 离线（同一语料，`PAN_G2_PILOT_CHECK=32`，回放失败 0，自检失败 0）：

  | 配置 | 指令 | CVT | 说明 |
  | --- | ---: | ---: | --- |
  | `ISEL=255` + PILOT | 2523295 | 1497999 | ranked 267118，roots 191420，words 184482，command-stream ops 593775（每 shader 129.7，最多 242），1939 个 shader 因 FAU 字预算截断 |
  | `ISEL=2303` + PILOT | 2410421 | 1385125 | 相对 `ISEL=255`（无 PILOT，2751128 / 1725567）：−12.4% / −19.7%。`fs-122` 517（CVT 303），`fs-193` 1532 |
  | 2.42 D 的未排名结果（对照） | 2486971 | 1461695 | 716250 条运算 |

  排名版的 `ISEL=255` + PILOT（2523295）比未排名的（2486971）多 1.5%，命令流运算少 17%（593775 对 716250）。两行开关相同（开关栈 + `ISEL=255` + `BDA_PUSH=5`），但 `ISEL=255` 下常量阈值是乱的（C），pilot 占掉的字数一变，被 `MOV_IMM` 物化的常量就跟着变，这个差不能当成排名的效果。未排名的版本没有在位 11 下重跑。

- 运算种类：LOR 语料只用 shr / xor / and / umin / movi / store / flush。`vulkan_bdawrite` 的 `BDAWRITE_PILOT=1` 覆盖所有运算类型（主机回放其 dump：`movi=13 and=13 or=2 xor=11 add=1 sub=3 umin=4 not=1 shl=1 shr=3 store=9`）。

#### E. 分支前的等待：`PAN_G2_ISEL` 位 12、13（值 4096、8192；`8698223`）与 `PAN_G2_FLOW_CHECK`

- 发现：block 开头的等待没有可以附着的指令，要单独一条 NOP。LOR 的 shader 取一次纹理，然后对 uniform 字做一串 if；每个碰到纹理结果的分支臂都以 `NOP.wait` 开头，因为跳过前一个分支臂的那条路径上，结果还没写完。
- 位 12：条件分支的两个后继都以同一个 slot 的等待开头（第一条指令；只有分支的 block 会穿过去看它的后继）时，等待提到分支前做一次，然后重新跑 scoreboard 分析，让它留下的多余等待消失。
- 位 13（需要位 12）：等待只要在后继的前四条指令之内、且在任何消息指令之前，就算数。
- 代码：`va_insert_flow.c`（`va_assign_scoreboard()`、`g2_entry_waits()`）；block 字段 `g2_ant` / `g2_hoist` / `g2_hoist_flow`。
- `PAN_G2_FLOW_CHECK=1`（调试，默认 0）：`va_g2_validate_flow()` 在 `va_merge_flow()` 之后检查最终指令流，统计读或写某个消息可能仍在写入的寄存器（或内存、varying 隐藏寄存器）的指令，打印 `FLOW_CHECK_FAIL n`；同时打印 `G2_HOIST blocks=n`。
- 离线（同一语料，`ISEL` 如下 + PILOT，validator 开；validator 失败在所有行都是 0，包括位关着的行）：

  | ISEL | 指令 | CVT | NOP | 有提前等待的 block |
  | ---: | ---: | ---: | ---: | ---: |
  | 2303 | 2410421 | 1385125 | 149172 | 0 |
  | 6399（位 12） | 2395490 | 1370194 | 134217 | 16129 |
  | 14591（位 12+13） | 2281189 | 1255893 | 19934 | 24391 |

- 不带 PILOT 的 `ISEL=14591`：2482106 / CVT 1456501，NOP 24759。
- `fs-122`（`ISEL=2303` + PILOT 对 `ISEL=14591` + PILOT）：517 → 482 条指令，NOP 37 → 2；它的纹理取指现在自己带等待。
- 静态 NOP 149172 个中，140324 个直接跟在 `BRANCH` 后面（`ISEL=2303` + PILOT）。
- 位 12+13 之后剩下的：4565 个 `NOP.wait0126` 在 `ATEST` 前（每个 shader 一个，前面的 block 以 reconverge 结束）；2593 个 `NOP.discard` 在一条现在带等待的 `TEX_SINGLE` 之后；约 12000 个在分支之后。
- 相对 `ISEL=255`（无 PILOT，2751128 / 1725567）：指令 −17.1%，CVT −27.2%，都是离线数。平板上还没跑。

#### F. exp84 合成闸门（`work/chain-pil84.sh`）：`GATE_PASS`

- `vulkan_bdawrite` `BDAWRITE_PILOT=1`，每个配置 200 帧，`bad_rt1=0 bad_rt2=0`：原厂（两次：片元写和计算写）、exp84 默认、`PILOT=1`、`BDA_PUSH=5`、`BDA_PUSH=5` + `PILOT=1`（两种写入；trace `roots=15 words=14 leaves=5 ops=85`）、开关栈 + `PILOT=1`（两种写入）。
- 三个较早的 `vulkan_bdawrite` 模式加 PILOT：bad 0。
- tile 夹具：我们各配置之间没有 md5 不一致；`tiles_xe_epilogue` 颜色和深度 `TILES_PASS`。
- `regress` 开关栈 + PILOT 36/36，默认 36/36；`vulkan_draw` 10/10；`dmesg` 0。
- **计时**（979.2 MHz、DDR 锁最高档、9 个 pass 1920×1308、41 帧中位，µs，两轮；v 原厂，a 开关栈加 `ISEL=255`，p = a 加 `PILOT=1`，q = p 换成 `ISEL=1535`）：

  | 用例 | v | a | p | q |
  | --- | ---: | ---: | ---: | ---: |
  | tiles_xe_epilogue | 1418 / 1414 | 1460 / 1479 | 1455 / 1487 | 1475 / 1533 |
  | tiles_xe_h6 | 3609 / 3619 | 3826 / 3832 | 3761 / 3768 | 3656 / 3652 |
  | tiles_xe_h6p | 3243 / 3242 | 3342 / 3339 | 3330 / 3355 | 3329 / 3332 |

  `PILOT` 只在 h6 上快 1.7%。`tiles_xe_epilogue` 的 a 比 exp80 同配置（1418–1427）慢约 3%，原厂没变；`work/chain-bis86.sh` 排在队尾按构建二分。LOR 里 exp83 和 exp84 的 i 行 `ITER_FRAG_ACTIVE` 相同，这 3% 没有出现在游戏里。

#### G. `PAN_G2_PILOT` 在 LOR 里：净亏，保持默认 0；这一类（uniform 测试）到此为止

exp84，交替两轮，预热到 `building=0`；i = 开关栈加 `ISEL=255` 加 `IDVS_SPEC=1`，p = i 加 `PILOT=1`。每帧 M：

| | i97 | p97 | i98 | p98 |
| --- | ---: | ---: | ---: | ---: |
| GPU_ACTIVE | 16.69 | 17.23 | 16.52 | 16.71 |
| GPU_ITER_ACTIVE | 14.97 | 15.20 | 15.01 | 15.19 |
| ITER_FRAG_ACTIVE | 14.54 | 14.44 | 14.56 | 14.43 |
| ITER_TILER_ACTIVE | 2.83 | 3.33 | 2.85 | 3.34 |
| LSU_ACTIVE | 1.63 | 2.63 | 1.64 | 2.65 |
| MCU_ACTIVE | 2.22 | 2.55 | 2.01 | 2.03 |
| EXEC_INSTR_CVT | 108.50 | 104.70 | 108.34 | 104.71 |
| EXEC_ISSUE_SLOT_ANY | 474.2 | 466.6 | 473.5 | 466.6 |
| EXEC_CORE_ACTIVE | 209.5 | 209.3 | 209.8 | 209.3 |

- 开关进了游戏：`EXEC_INSTR_CVT` 两轮都是 −3.5%。
- 片元只省 0.10 / 0.13 M；命令流里按 draw 算字的代价是 tiler 侧 +0.5 M、`LSU_ACTIVE` +1.0 M，`GPU_ITER_ACTIVE` +0.2 M。代价约是收益的三倍。
- 即使命令流代价为零，上限也只有片元那 0.1 M。所以 STORE 合批、FAU 字数放宽、pilot 支持 phi / `fneg` / `b2f32` 都不再做。
- **静态语料总数不能再当目标。** 离线静态 CVT −20%，游戏里动态 CVT −3.5%，`EXEC_CORE_ACTIVE` 没动：热的片元变体不是语料里按数量占多的那些。下一个编译器改动之前先要知道采样窗口里实际画的是哪些变体。
- 位 12/13（分支前等待）没有上机：比 pilot 更小的静态改动，不单独为它出构建；有别的构建时顺带测一对。

#### H. 离线试过、没有提交的两项（补丁在 `work/isel/pilot-fau-ext.patch`）

- **FAU 字数上限**。v15 的源操作数是 9 位：`256 | page<<6 | idx`，448 以上是特殊常量，所以字 128–191 在编码上放得下（`fau_page_index` = 1）；上游注释说已知硬件都只有 64 个 FAU 槽，没有实机验证。把上限放到 192 字回放语料（`ISEL=14591` 加 `PILOT=1`）：2281189 → 2247688 条（−1.5%），被字数截断的 shader 1939 → 1274（剩下的卡在 256 条 pilot 指令上）。160 字是 2254648。收益太小，没有做实机探针。
- **pilot 认 uniform 的 phi、`fneg`、`b2f32`**。LOR 每个片元 shader 尾段的颜色钳位下界是 `flag ? -max : 0`（一个 if 包四条取负）；swizzle 的常量分支是 `b2f32(sel == 5)`。把这些也算进字里，`fs-122` 482 → 472 条，但 44 个基础字加 68 个 pilot 字已经到 128 上限，要和条件抢字。原厂在同一处用 `FCLAMP r, u0, u8`，上下界都是 pilot 字。

#### I. 和原厂的计数器再对一遍（i97 / i98 对 qv1 / qv2，每帧 M）

- 纹理操作数相同（`TEX_FILT_NUM_OPERATIONS` 61.0 对 60.2），读得多：`BEATS_RD_TEX` 46.0 对 38.8（+7.2），`L2_READ_LOOKUP` 22.6 对 17.2，`TEX_TFCH_STARVED_PENDING_DATA_FETCH` 107.6 对 86.0。
- `TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` 3.65 对 0；我们的 L1 CT / CL 操作各少约 4 M，`RP` 16.3 对 19.2。多读的 7.2 M 拍约等于每个 direct path 操作 2 拍。
- LOR 里我们不是 AFBC 的采样图像（`mods83.txt`）：BC 纹理、R32G32F 960×640 两张（AO）、R32F 1920×1280（AO 的线性深度）、R32F 1728×1728（阴影图）。AO 关掉后 direct path 是 1.49 M（2.29）。
- 已有的描述符快照里，原厂的 AFBC 纹理 `Texel interleave: false`、非 AFBC 的 RGBA8 是 `Clump ordering: Linear`；我们的 AFBC 纹理 `Texel interleave: true`，非 AFBC 用 `Tiled U-Interleaved`。v15 的 `Clump Ordering` 还多出 `Block-linear interleaved 16x16 / 8x16 / 8x8` 和 `Interleaved 64k`，我们没有用。
- 原厂对 R32F / R32G32F 采样纹理写的 plane 还没看到：`work/chain-vcap87.sh` 抓 `vulkan_fsrun visibility`（2.29 里我们全走 direct path、原厂走缓存的那个用例）两边的 kick 快照。
- 另外两处差距没变：`GPU_ACTIVE − GPU_ITER_ACTIVE` 1.5–1.7 对 0.76–0.96（`MCU_ACTIVE` 2.0–2.2 对 0.74–0.91），`EXEC_CORE_OCCUPANCY_75` 35.5 对 4.4（其中约 28 M 属于 AO，2.25）。

### 2.44 2026-12-10 片元回放、exp85 游戏对照、片元样本采集与 AFBC

- **片元回放工具 `0719c1f`**：`vulkan_fsrun` 支持跨描述符集、BDA 和仅编译模式。llvmpipe 上旧版单集 set 2 用例的读回逐字节一致。新用例覆盖 set 0/2 同号 binding、20 元素纹理数组和 push constant 中的 BDA 指针，8×8 读回 64/64 像素符合 CPU 期望值 `[64,128,191,255]`。仅编译路径调用了快照 hook，且未生成像素转储；五种非法 BDA 偏移均被拒绝。Android NDK 构建已通过，像素 oracle 跑在 llvmpipe。证据见本机 `tools/work/sol-fsrun/{compat,check}.log`。
- **exp85，LOR 同场景六次运行**：i 为开关栈加 `ISEL=255`、`IDVS_SPEC=1`，k 仅把 `ISEL` 改为 2303，q 在 k 上加 `PILOT=1`。同一地图 `u11_0_scrw`（id=2）、`building=0`，GPU 约 979 MHz、DDR 9600 MHz。每次合计三个窗口（约 6.01 s），按 `TRIANGLES / 316000` 估算帧数，计数器总数除以估计帧数，单位为百万。两轮 i/k/q 的 `GPU_ACTIVE` 分别为 16.660 / 16.629 / 16.835 和 16.530 / 16.676 / 16.524。k 对 i 无一致整帧收益；q 对 k 的 `ITER_TILER_ACTIVE` 增加 9.17% / 9.44%，`LSU_ACTIVE` 增加 27.26% / 28.07%，`GPU_ACTIVE` 一升一降。原始日志和计算脚本在本机 `tools/work/sol-fsrun/lor-exp85/`，见 `comparison.log` 和 `compare.py`。
- **片元样本采集 `2bdd386`**：`PANVK_G2_FS_PROFILE` 默认 0，正值每录制 1024 个可采集 draw 检查秒数阈值，负值按录制 draw 数触发 `partial`。已有应用遮挡查询的 draw 跳过采集，继续写应用自己的查询。正常销毁时追加 `final`，输出到 `Download/panvk-fsprof/<pid>-<device_id>.txt`。Mali-G2 用 0 和 −1 各跑一次 [合成探针](../fixtures/vulkan_draw_fsprof_probe.patch)（`8009abd`）。每次同进程建立两个逻辑 `VkDevice`，每设备 3/3 帧、256/256 像素正确，应用自己的两次查询均为 256。关闭时无采集日志；开启后两个设备各有独立 `final`，均为 1536 个通过样本、2 个录制 draw、6 个顶点，`overflow=0`，未见新增 GPU fault、reset 或 device lost。部分记录可能早于 GPU 完成，通过样本数只反映覆盖量，不能当作 GPU 时间。覆盖限于合成探针，尚无游戏内的变体排名。见本机 `tools/work/sol-fsrun/sol-prof-probe.log`。
- **AFBC texel interleave `a474652`**：Mali-G2 上 `PAN_G2_TEX_INTERLEAVE=1` 只关闭 AFBC 采样描述符的该位，默认 0。exp86 在 320×200、每例 5 帧、partial LOAD / scissor 下用 RGBA8（`VK_FORMAT_R8G8B8A8_UNORM`，37）和 RGBA16F（`VK_FORMAT_R16G16B16A16_SFLOAT`，97）各跑 AFBC 和非 AFBC 对照。开关共八例均通过 CPU 像素检查，同格式的读回逐字节一致。夹具通过 `vkGetImageSubresourceLayout2EXT` 查询实际压缩属性，PanVK 按图像的 DRM modifier 返回 AFBC 为 0，非 AFBC 为 0x4。1920×1308、61 帧 × 16 pass 的首个计时基线在 14 s 超时。缩小到 960×640 RGBA8 AFBC、17 帧 × 9 pass，锁 GPU 979.2 MHz / DDR 9600 MHz，关闭三次渲染中位数为 297.760 / 298.240 / 298.912 µs，开启为 299.328 / 199.872 / 299.008 µs。开关各三次的中位数为 299.008 / 298.240 µs（+0.26%）。开启第二次渲染快约三分之一，计算也同时变快，其余两次未复现。合成用例无可复现收益，游戏内性能仍未测。证据见本机 `tools/work/sol-fsrun/sol-afbc-exp86.log` 和 `tools/work/sol-fsrun/afbc-perf86-slot/run.log`。
- **设备恢复**：已核对 LOR 原驱动库、设置和存档的 SHA-256，UU 远程控制已回前台。见本机 `tools/work/sol-fsrun/sol-restore-after-spv-verified.log`。

### 2.45 2026-12-10 阴影两组 draw 分别计时：投影那 10 个 draw 每帧 2.1 M，深度图那组 0.1 M

**结论：先优化投影（B 组）。** 同一存档 `u11_0_scrw`，开关栈 i（六项加 `ISEL=255`、`IDVS_SPEC=1`），exp88（`79272d4` 加下面的测量开关），GPU 979.2 MHz、DDR 9600 MHz，每轮 `building=0`，两轮交替。做法是把一组 draw 丢掉看整帧少多少。

- **新测量开关** `PANVK_G2_SKIP_FS_HASH` / `_HASH2`（默认 0，画面会错）：按片元二进制的哈希丢 draw，哈希就是 `PANVK_G2_FS_PROFILE` 和 `PANVK_G2_DUMP_BIN` 打出来的那个。按字节数的 `SKIP_FS` 这次不能用：896 字节在场景里有 4 个二进制，2688 字节有 2 个。
- **前提更正**：阴影深度目标上的 52 个 draw 是 34 个 PS `1936817e`（我们的二进制 `d0e6c756`，896 字节，96 条）、8 个 PS `eb679494`（`d50d6128`，采一张纹理的 alpha 变体）、10 个没有 PS 的深度清屏矩形。“丢 A”只丢了那 34 个。投影 10 个 draw 是 `f6a2f615`（2688 字节，327 条，17 条 `TEX_SINGLE`），中间夹 4 个只写模板的 draw。
- **每帧的量**（剖析，40 s 窗口）：A 34 个 draw、10.5 万顶点、通过深度的样本 19.9 万；B 10 个 draw、360 顶点、样本 196.7 万。

| 每帧 M，相对基线，第 1 / 2 轮 | 丢 A | 丢 B | `FRAG_SKIP` 1760×1792 |
| --- | ---: | ---: | ---: |
| `GPU_ACTIVE` | −0.087 / −0.122 | −2.060 / −2.178 | −0.514 / −0.436 |
| `ITER_FRAG_ACTIVE` | −0.087 / −0.093 | −2.094 / −2.111 | −0.509 / −0.406 |
| `ITER_TILER_ACTIVE` | −0.192 / −0.160 | −0.090 / −0.080 | −0.023 / +0.014 |
| `MCU_ACTIVE` | −0.000 / −0.028 | +0.008 / −0.096 | −0.010 / −0.035 |
| `EXEC_ISSUE_SLOT_ANY` | −2.90 / −1.61 | −72.44 / −74.06 | −5.71 / −3.48 |
| `EXEC_INSTR_CVT` | −0.66 / −0.39 | −17.02 / −17.35 | −1.42 / −0.94 |
| `BEATS_RD_TEX` | −0.21 / −0.11 | −7.91 / −7.99 | −0.86 / −0.74 |
| `FRAG_SHADER_THREADS` | −0.15 / −0.09 | −7.32 / −7.38 | −1.02 / −0.90 |

基线 `GPU_ACTIVE` 16.633 / 16.579。两次基线之间差 0.05，A 的数接近噪声。

- **B 全是片元时间**：每帧 730 万线程、7400 万指令发射、1700 万 CVT、800 万拍纹理读；tiler 和 MCU 可以忽略。B 是在 A 没丢的情况下测的。
- **和原厂的对照**（2.35 的逐帧文件，开阴影的增量；是整块阴影的差，不是这一组单独的原厂数）：片元线程、quad、纹理过滤次数两边一样；指令发射我们 +72.7 M、原厂 +35.7 M；CVT +21.8 对 +6.3；`BEATS_RD_TEX` +8.3 对 +5.8；direct path 纹理操作 +1.02 M 对 0。我们多出来的指令发射和丢 B 少掉的量对得上，所以差距在投影 shader 每个线程执行的指令数上（下面的单独复现量到了：105 条对 164 条）。
- **整块阴影的成本**：原厂 `wfu` − `wsh` 约 1.77 M（`chain-feat83` 的文件，原厂锁 60 fps）。我们 2.6–2.9 M，其中 B 2.1 M，深度图整个 pass 的片元部分约 0.47 M（`FRAG_SKIP` 那一列，含另外 18 个 draw 和预载）。
- **每帧归一**：这次按计数窗口里 SurfaceFlinger 实际呈现的 LOR 帧数。丢 draw 会改三角形数，不能再用 `TRIANGLES / 316000`。LOR 日志的 `frame=` 速率最多偏 20%（`sgf2`：日志 272 帧，实际呈现 328 帧），`lorbench.sh` 报的 fps 只能当参考。
- **离线看两组 shader**（`work/lor-shadgrp87/offline/`）：
  - A：`fs-17` 静态 96 条、执行 38 条，其中约 27 条只给颜色输出和 `BLEND` 用，而这些 draw 没有颜色附件。编译时拿得到管线状态（`vk_graphics_pipeline_state`，`panvk_hash_state` 进 key），可以在没有颜色附件时删掉颜色输出。A 太小，排在 B 后面。
  - B：`fs-2301`，不在半影里的像素执行 165 条（cvt 96、fma 53、sfu 7、msg 9；采样 5 次），半影里 262 条、采样 17 次，每次采样前有一条 `MOV r9<-u88` 重新取句柄。`ISEL=1535` 静态 313 条并留在 32 寄存器档；`REUSE_TEX_PAIR` 省指令但掉进 48 档。
  - 两个 shader 都没有原厂编出来的二进制。投影的 SPIR-V 在平板 `/data/local/tmp/lor-recv.ULSdbU/`（特化值 `SpecId 0=0x68800`、`1=0xb6800`，RGBA16F 目标）。
- **游戏内片元热度表**（同一次剖析，`work/lor-shadgrp87/prof-table.txt`）：场景里画了 80 个片元二进制，每帧通过深度的样本 85.9 M、580 个 draw。样本最多的是 `b9732f51`（128 字节，7 个 draw，17.7 M）、没有片元 shader 的 draw（114 个，11.3 M）、`b55dfd12`（17280 字节，2 个 draw，10.2 M）、`324346d2`（1664 字节，4 个 draw，10.0 M）。样本数只是覆盖量，不是时间。
- 证据：`work/lor-shadgrp87/`（`sg87-p1.sh`、`sg87-p2.sh`、`analyze.py`、`analysis.txt`、`bin/`），计数器在 `mali-g2-sync/lorcnt/`。测后属性清空，频率、LOR 驱动库已恢复，dmesg 0。

**投影 PS 单独复现，原厂对我们**（`work/lor-proj88/`：`fsrun88.c`、`tim88.sh`、`paths.py`、`causes.py`；exp88，开关栈 i）

- 复现：游戏的 SPIR-V（特化值同上），1920×1280 RGBA16F 目标，场景深度 1920×1280，阴影图 R32F 1728²（非 AFBC），每个 pass 一个全屏 draw，`xeFlags = 0`，BDA 缓冲两套值分别走“半影外”和“半影内”。两个驱动的输出和 lavapipe 的一致率 98–99%。GPU 979.2 MHz、DDR 9600 MHz，交替 3 轮，轮内差 < 0.5%。
- 原厂的二进制已拿到（215 字，`vendor-fs-main.txt`）：没有内存 load，常量全在 FAU（PS 常量、句柄、纹理尺寸、标志位布尔值）。它怎么填这些 FAU 没查清，没有看到按 draw 的 pilot job。

| 路径 | 原厂 µs / pass | 我们 µs / pass | 执行指令 原厂 / 我们 | cvt 原厂 / 我们 |
| --- | ---: | ---: | ---: | ---: |
| 半影外（5 次采样） | 174.4 | 248.9（+43%） | 105 / 164 | 46 / 95 |
| 半影内（17 次采样） | 360.1 | 413.7（+15%） | 175 / 261 | – |

- **shader 里没有早退。** 唯一的 `DISCARD` 是 `xeFlags` 位 0 的 alpha test，在全部采样之后。每个执行的线程至少跑 164 条、5 次采样。
- **计数器单位**（复现里校准，4 次采集都对得上静态路径）：`FRAG_SHADER_THREADS` = quad 数；`EXEC_INSTR_x` = 每线程条数 × 线程数 / 16；`TEX_MSGO_NUM_MSG` = 采样次数 × 线程数 / 2。
- 用这个单位回看游戏里丢 B 的差：每线程 cvt 37、fma 23、sfu 2.2、采样 2.7 次，是最短路径的 40–54%。所以 730 万个线程里约一半没有执行 shader 主体（`FRAG_LZS_TEST` 438 万、`FRAG_LZS_KILL` 389 万；存活 49 万个 quad）。这批 draw 在游戏里的 `Pixel Kill` / `ZS Update` 还没抓。丢 B 的差也可能含别的 draw 受到的连带影响（`QUAD_FPK_KILLER` −2.5 M）。
- **半影外路径差的 59 条，按原因**（每线程）：
  1. 尾段 −16 cvt：输出钳位 `MOV_IMM + FMAX + FMIN + CSEL` 16 条，原厂 `FCLAMP + CSEL` 8 条；`xeFlags` 位测试 4 组 `MOV_IMM + AND`，原厂直接 `BRANCH` FAU 里的布尔值。
  2. 寄存器搬运 −12 cvt：入口 r0–r2、汇合处、`ATEST` / `BLEND` 前的 `MOV`。
  3. 纹理尺寸查询 −11（9 cvt、2 sfu）：原厂把尺寸放 FAU；我们 `LD_PKA` 读描述符再转换。uv 块里对 uniform 的 `FRCP` 再 −2 sfu。
  4. 采样句柄 −4 cvt：每次 `TEX_SINGLE` 前一条 `MOV r9<-u88`（半影内再多约 19 条）。
  5. `FRCP` 后的 `FMAX + FMIN` 改 `FCLAMP` −3。
  6. 动态 sampler 下标的 `LD_PKA` 和 `MOV u83` −3。
  7. 位置重建的 FMA 折叠 −5。
  8. 阴影比较 `FCMP + FCMP_AND + CSEL` 改 `FCMP + CSEL.f32` −2（半影内约 −15）。

**投影 draw 提前做模板更新的测量**（exp89，`PANVK_G2_ZS_NODISCARD_HASH=0xf6a2f615`；开关栈 i，同一存档，`building=0`，979 MHz，DDR 9600，按 SurfaceFlinger 帧数归一，M / 帧，第 1 轮 / 第 2 轮）

- 原因：这个 PS 静态含一个 `DISCARD`（`xeFlags` 位 0 的 alpha test，`(u10 & 1) != 0` 才会走到），所以 `can_discard` 让这批写模板的 draw 用 `ZS Update = FORCE_LATE`。10 层几乎全屏的 draw 靠模板 NOTEQUAL / REPLACE 互斥，后面的层要等前面的层在 late 阶段写回模板，先把整条 shader 跑完再被杀。
- 开关把匹配的 draw 当作不会 discard 来算状态。logcat 每轮确认：`kill=0->0 upd=3->0 smc=1->0 pipezs=1 oq=0 a2c=0 zsread=0`。

| 计数器 | 差（开 − 关） | 基线 |
| --- | ---: | ---: |
| `GPU_ACTIVE` | −0.573 / −0.983 | 16.57 / 17.00 |
| `ITER_FRAG_ACTIVE` | −0.727 / −0.880 | |
| `FRAG_SHADER_THREADS` | −1.427 / −1.628 | 40.64 / 40.86 |
| `FRAG_LZS_TEST` | −1.897 / −1.932 | 12.82 |
| `FRAG_LZS_KILL` | −1.400 / −1.433 | 11.53 |
| `FRAG_QUADS_EZS_KILL` | +1.405 / +1.337 | 14.09 |
| `EXEC_INSTR_CVT` | −8.16 / −8.93 | 108.8 |
| `EXEC_ISSUE_SLOT_ANY` | −33.7 / −37.2 | 475 |
| `BEATS_RD_TEX` | −3.43 / −3.56 | 46.2 |

- 第 2 轮基线的 `GPU_ACTIVE` 偏高约 0.4 M，以 `ITER_FRAG_ACTIVE` 和杀掉的 quad 数为准。少跑的线程每个约 91 条 cvt，和完整路径的 95 条吻合。
- 画面核对：`f6a2f615` 通过的采样数 1.966 M 对 1.961 M / 帧，其余二进制在轮间噪声内。
- 只有约 140 万个 late kill 变成 early kill；B 相关的 late test 还剩约 250 万个，原因没查。
- 这个开关是测量用的：`xeFlags` 位 0 为 1 的 draw 上画面会错。正式做法是编译器报告“discard 只在某个 FAU 字的某一位为 1 时执行”，按 draw 在命令流里选状态。按之前的整块阴影对照，原厂这里线程数和我们一样，这是原厂没有的收益。

**缩短投影 PS 的执行路径**（单独复现 `work/lor-proj88/`，每 pass µs，半影外 / 半影内；各配置输出图像同一哈希，都在 32 寄存器档）

| 配置 | 半影外 | 半影内 | 执行指令 |
| --- | ---: | ---: | ---: |
| 原厂 | 175.1 | 360.5 | 105 / 175 |
| 开关栈 i | 248.9 | 414.1 | 164 / 261 |
| 加 `ISEL=1535 RA_TIGHT=2 REUSE_TEX_PAIR=1 PRELOAD_DIRECT=1` | 225.1 | 370.0 | 145 / 221 |
| 再加 `ISEL` 位 14 | 222.0 | 361.2 | 140 / 200 |
| 再加 `PAN_G2_TEX_SIZE_FAU=1` | 210.6 | 357.4 | 129 / 189 |

- 全库回放（4579 个）全开：0 失败，寄存器档不变，指令总数下降；全关时二进制和 `binmap.txt` 相同。
- 回归（exp91 / exp96）：tile 夹具各配置同图，`regress` 36/36（开关栈加新开关、默认），`vulkan_draw` 10/10，dmesg 0。
- 没做的几类：尾段位测试改成直接 `BRANCH` FAU 布尔值、汇合处的 `MOV`、动态 sampler 下标、位置重建的 FMA 折叠。游戏里还没测。

**`PANVK_G2_ZS_GUARD`：按 draw 选早 / 晚模板更新**（exp96）

- 语料库 4579 个片元 shader 里 3108 个有守卫（3104 个是字 10、掩码 1，即 `xeFlags` 位 0）；1459 个没有，基本是开头另有一个不受标志位控制的 discard。热度表里对得上的有守卫二进制每帧 292 个 draw、2585 万个通过采样。
- 合成测试（`work/lor-zsg92/`）：模板 NOTEQUAL / REPLACE、每 pass 多层全屏，标志为 0、标志为 1 且真的 discard、同一 pass 内标志翻转，开关 0 / 1 / 2 图像相同；把所有 draw 强制成不 discard 的反向对照会让后两种出错。CPU 字的路径用一个 push constant 守卫的 shader 测过，和 lavapipe 逐字节相同。
- 第一版每个有守卫的 draw 都在命令流里选一次（每帧约 290 次），`ITER_TILER_ACTIVE` +0.63 M；测量开关那两轮是 −0.06 M，所以这是命令流选择的代价。1 档只在 kill / update 不同的 draw 上选。

**`PANVK_G2_ZS_GUARD` 游戏内对照**（exp96，开关栈 i，同一存档，基线 / 1 档 / 2 档交替两轮，6 份计数器都有效，`building=0`，979 MHz，DDR 9600；按 SurfaceFlinger 帧数归一，M / 帧，第 1 轮 / 第 2 轮；原始文件 `work/lor-zsg92/r96/`）

| 计数器 | 1 档 − 基线 | 2 档 − 基线 |
| --- | ---: | ---: |
| `GPU_ACTIVE` | −0.792 / −0.797 | −0.566 / −0.938 |
| `ITER_FRAG_ACTIVE` | −0.809 / −0.813 | −0.821 / −0.813 |
| `ITER_TILER_ACTIVE` | +0.539 / +0.512 | +0.674 / +0.682 |
| `MCU_ACTIVE` | +0.010 / +0.005 | +0.218 / −0.165 |
| `CSHWIF0_WAIT_BLOCKED` | −2.004 / −1.057 | −0.827 / −0.866 |
| `FRAG_SHADER_THREADS` | −1.366 / −1.401 | −1.323 / −1.474 |

- 2 档的两对帧率档位不同（35.8 对 41.0、42.3 对 35.6 fps），它的 `GPU_ACTIVE` 和 MCU 两行不可靠；1 档两对帧率一致。
- 每帧命令流选择次数（logcat 直方图）：1 档约 76 次（有守卫 draw 的 19%），其余约 316 个只有覆盖率标志不同、不发指令；2 档约 413 次。CPU 判定的那条路径在 LOR 里从不出现，守卫字都是 BDA 提升的字。
- 1 档比 2 档少 5–6 倍选择，tiler 的增量却还剩约 75%，所以它不随选择次数走；测量开关（只动 10 个投影 draw）是 −0.06 M。原因没定，待测的猜想：不 discard 的那套状态同时把 `DCD2` 的 `hsr_update_operation` 从 LATE 变成 EARLY，1 档下每帧另有约 66 个写深度的 draw 走了这套状态。这约 66 个 draw 是哪些 shader 还没查。
- profile（每个配置一对）：各二进制每 draw 的通过采样数相对基线在 ±3.4% 内、1 档和 2 档符号相反，`f6a2f615` +0.15% / +0.18%，每帧总数 86.00 / 86.00 / 85.95 M。前一轮看到的 −2% 到 −3.6% 没有重现。
- 逐 draw 日志：10 个投影 draw 在标志为 0 时是 kill 0 / update 0（否则 0 / 3），ztest 关，模板 NOT_EQUAL / REPLACE、ref 0；夹在中间的是没有 FS 的模板 draw（ALWAYS，zfail INCR_WRAP 的 4 个，ALWAYS / REPLACE ref 1 的 18 个）。
- exp92 那轮 LOR 在 74 秒退出不是驱动问题：当时有一次上滑手势把桌面切到前台，游戏正常收到退出请求，没有 tombstone。

**tiler 增量的来源和指令缩短开关的游戏内结果**（exp97，`work/lor-zsg92/r97/`；1 档 / 加 `TEX_SIZE_FAU=1` 和 `ISEL=16639`（tb）/ 完整复现那组（fu）/ 3 档交替两轮，8 份计数器都有效；第 1 轮全在约 36 fps，第 2 轮 tb 和 3 档换了帧率档，那两格不可靠）

- 1 档相对基线多出来的 tiler 时间全是等位置着色：`TILER_ACTIVE` +0.52 / +0.52，`PRIMASSY_POS_SHADER_WAIT` +0.51 / +0.52，同时 `COMPUTE_ACTIVE`（16 核合计）+6.67、`L2_EXT_W_STALL` +2.0、`L2_WR_MSG_IN_STALL` +1.2、`FRAG_FPK_ACTIVE` +3.7 / +3.3；三角形、图元、IDVS 任务、warp 数不变。测量开关（只动投影 draw）下这些都不动。
- **不是 HSR / 覆盖率标志**：3 档（只改 `DCD0` 的 kill / update，`Shader Modifies Coverage` 和 `DCD2` 保持保守）相对 1 档 `ITER_TILER_ACTIVE` +0.005 / +0.012，`GPU_ACTIVE` −0.04 / −0.09，片元收益相同。增量跟着“深度更新从 late 变 early”走。
- 每帧约 77 次命令流选择是谁（`panvk-zscs`）：投影 `f6a2f615` 10 次（写模板）；其余全是写深度的 alpha test draw，更新 late → early：`b0f33cc2` 约 20、`399c21d9` 约 16、`92197845` 约 7、`83b2cb6d` 约 6、`0c951481` 约 5、`0928c414` 约 4……前 10 个占 97%。这约 66 个 draw 没带来片元收益（1 档和只动投影的测量开关片元差相同），却带来 tiler 的 +0.5 M。
- 这几个开关只让整帧的发射量变了不到 1%，所以这一轮没有检验“缩短执行路径”本身（相对 1 档，M / 帧，第 1 轮 / 第 2 轮）：

| 计数器 | tb | fu |
| --- | ---: | ---: |
| `GPU_ACTIVE` | −0.05 / −0.20 | +0.23 / +0.10 |
| `ITER_FRAG_ACTIVE` | −0.11 / +0.00 | +0.03 / +0.09 |
| `EXEC_INSTR_CVT` | −0.29 / +0.05 | −8.62 / −7.79 |
| `EXEC_INSTR_FMA` | −0.03 / +0.21 | +3.73 / +4.40 |
| `EXEC_INSTR_SFU` | +0.00 / +0.02 | +1.67 / +1.71 |
| `LS_MEM_READ_SHORT` | −0.68 / −0.71 | +0.66 / +0.77 |

  `TEX_SIZE_FAU` 只让 4601 个片元 shader 里的 17 个拿到尺寸字。fu 的 CVT −8.6、FMA +4、SFU +1.7 合计约 −3 M（整帧约 186 M），`EXEC_ISSUE_SLOT_ANY` −2.9 / +0.8（整帧 474），`GPU_ACTIVE` 两轮都略差；是哪个开关加了 FMA / SFU 没查。tb 对 1 档的 profile 一对：每帧总采样 86.11 对 86.00 M，各行在 ±9% 的轮间波动内。
- 整帧对照原厂（qv1 / qv2 对 i97 / i98，2.35 的文件）：`FRAG_SHADER_THREADS` 40.5 对 40.5、`FRAG_LZS_TEST` 12.8 对 12.8、`FRAG_LZS_KILL` 11.6 对 11.5，原厂同样 late kill；`PANVK_G2_ZS_GUARD` 少跑的 140 万线程是原厂没有的。剩下的差在每线程的发射量（`EXEC_ISSUE_SLOT_ANY` 379 对 474）、纹理读拍数（`BEATS_RD_TEX` 38.8 对 46.0，`TEX_FILT` 次数相同）和片元迭代器之外的时间（`ITER_TILER_ACTIVE` 1.57 对 2.84）。

**片元时间跟什么走**（已有的整帧计数器成对相减，同场景、979 MHz、DDR 9600，按 31.6 万三角形折算，M / 帧）

| 对照 | `ITER_FRAG_ACTIVE` | `EXEC_ISSUE_SLOT_ANY` | `EXEC_INSTR_CVT` | `LS_MEM_READ_SHORT` | `BEATS_RD_TEX` |
| --- | ---: | ---: | ---: | ---: | ---: |
| 五开关（b11/b12）→ 加 `ISEL` 等、无 `BDA_PUSH`（n83/n84） | −0.65 | −68 | −31 | 0 | 0 |
| 加 `BDA_PUSH=5`（p11/p12）→ 开关栈 i（i91–i98） | −0.37 | −40.5 | −18.5 | −1.1 | 0 |
| n83/n84 → 开关栈 i（只差 `BDA_PUSH`） | −1.15 | −25 | −1 | −36.6 | 0 |
| 开关栈 i → 丢投影 draw | −2.10 | −73 | −17 | −3.7 | −7.95 |
| 开关栈 i → `ZS_NODISCARD_HASH` | −0.80 | −35.5 | −8.5 | – | −3.5 |
| 开关栈 i → 原厂（qv1/qv2） | −1.70 | −95 | −31 | −1.4 | −7.2 |

- 只减 CVT 发射的两行都是每 M 个发射槽约 0.0095 M 片元时间。只差 `BDA_PUSH` 的那行扣掉发射槽后，每 M 次 LS 读约 0.025 M。
- 按这两个价格，丢投影 draw 和测量开关两行还各剩 1.3 M 和 0.46 M 解释不了，除以纹理读拍数是每 M 拍 0.13–0.165 M。
- 套到“开关栈 i → 原厂”：发射槽 95 M 约值 0.9 M，剩下约 0.8 M 和多读的 7.2 M 拍纹理（`TEX_FILT` 次数相同）量级相当。所以纹理读拍数和发射量是并列的两块，前者一直没查到原因；阴影一项里原厂 +5.8 对我们 +8.3 M 拍。
- 这是用现成数据反推的价格，不是受控实验：各行里发射、LS 读、纹理拍数一起变，价格之间有相关。

**MCU 探针（`work/mcu-probe2.sh`，exp80，64×64、每帧 400 个 pass）**：每个 pass 的周期按 `ITER_TILER_JOB_COMPLETED` 归一（`ITER_FRAG_JOB_COMPLETED` 在我们这边是它的一半，不能用）。

| 每个 pass | 原厂 | 我们 | 我们加 `BDA_PUSH=5` |
| --- | ---: | ---: | ---: |
| 普通：`GPU_ACTIVE` / `MCU_ACTIVE` | 3229 / 2942 | 3514 / 2964 | 3541 / 3049 |
| LOR 1.2 屏障对：`GPU_ACTIVE` / `MCU_ACTIVE` | 5308 / 3064 | 7576 / 4981 | 7389 / 4973 |
| 屏障对：`CSHWIF0_WAIT_BLOCKED` | 605 | 3195 | 2976 |

屏障对让我们每个 pass 多约 2000 个 MCU 周期，原厂约 120。按每帧约 100 个 pass 算是 0.2 M，解释不了游戏里每个片元 job 约 2 万 MCU 周期。没有屏障、每个 pass 9 个 draw 时，`BDA_PUSH=5` 的中位时间是 3555 µs 对 1890 µs（每帧 400 个 pass），即每个 draw 约 0.46 µs 的拷贝；有屏障时这个差看不到。

### 2.46 2026-12-10 纹理读拍数：R32F / RG32F 改成原厂同款 AFBC（`PAN_G2_AFBC_R32`，默认 0），游戏里片元时间没降

起因是 2.45 的反推：`TEX_FILT` 次数相同而 `BEATS_RD_TEX` 多 18%。这一轮逐字段对比了纹理、plane、sampler 描述符，并在单独复现里按纹理类别量了每次过滤的读拍数。原始文件和脚本在 `work/lor-tex98/`（`vendor-desc.txt`、`ana-*.txt`、`fsrun98.c`、`r98/`、`ig/`）。

**描述符差别**（原厂是运行后快照；我们是 vcap87 解码和 `LOG_MODS`）

| 纹理 | 原厂 | 我们（默认） |
| --- | --- | --- |
| R32F | AFBC 16x16，tiled header，YTR 关，压缩模式 R8G8B8A8 | 不压缩，Tiled U-Interleaved，RAW32 |
| RG32F | AFBC，YTR 关，R16G16B16A16 | 不压缩，U-Interleaved，走 direct path |
| RGBA8 / RGBA16F | AFBC，YTR 开，tiled，prefetch | 相同（修饰符另带 sparse、SC） |
| D32F | AFBC，YTR 关，R8G8B8A8，像素格式 Z32 | 相同 |
| 所有 AFBC 纹理的 texel interleave | false | true（`PAN_G2_TEX_INTERLEAVE=1` 可关，读拍数不变） |
| sampler 的 compare（比较关闭时） | Always | Never |

levels、LOD、samples、交换顺序、像素格式、过滤、wrap、seamless、各向异性都相同。原厂 256² 的 header 行跨度是 2048（32 位）/ 1024（64 位），和 `pan_afbc_row_stride()` 算出来的一样（16 个超块 × tile 8 或 4 × 16 字节）。

**每次过滤读多少拍**（1920×1280 RGBA8 目标，每像素 nearest 采样一次，979.2 MHz，DDR 最高档；括号里是每 pass µs；m0 平滑加噪声，m3 全零，m4 全噪声）

| 纹理 | 原厂 | 我们默认 | `AFBC_R32=3` | `AFBC_R32=7` |
| --- | --- | --- | --- | --- |
| R32F m0 | 0.57–0.58（78–120） | 0.78（96） | 0.69（87） | 0.53–0.58（78） |
| R32F m3 | 0.14（50） | 0.74（93） | 0.13 | 0.14（47） |
| R32F m4 | 0.71–0.73（90） | 0.80–0.82（104） | 0.80 | 0.77–0.80（95–100） |
| RG32F m0 | 0.90–0.92（143） | 1.25（203） | 1.11（171） | 0.91（140–145） |
| RG32F m4 | 1.08–1.09（171） | 1.23（232） | 1.22 | 1.11–1.13（193–226） |
| D32F m0 / m4 | 0.57 / 0.72 | 0.60 / 0.78 | – | 0.59–0.62 / 0.79 |
| RGBA8 m0 / m4 | 0.45–0.47 / 0.78–0.80 | 0.49–0.52 / 0.86–0.91 | – | 不变 |
| RGBA16F m0 / m4 | 0.95–0.96 / 1.54–1.57（184） | 1.01–1.03 / 1.56（224–294） | – | 不变 |
| BC1 / BC3 m0 | 0.155 / 0.20 | 0.163 / 0.19 | – | 不受影响 |
| BC1 / BC3 m4 | 0.16 / 0.195 | 0.175 / 0.226 | – | 不受影响 |

- 只开 AFBC（3）还差一段：R32 / RG32 不能做 YTR，但修饰符列表里第一个带 YTR 的被选中了。位 2 拒绝这种修饰符后（7），m0 / m3 的读拍数和时间追平原厂。
- `PANVK_G2_TIB_SIZE=65536` 对读拍数没有影响。
- 没解释的残差：开关碰不到的 AFBC 纹理在噪声内容下每次过滤仍多读 8–14%（RGBA8 0.86–0.91 对 0.78–0.80，D32F 0.78–0.79 对 0.72–0.73），RGBA8 的 starved / op 约 2.3–2.7 对 1.6。描述符里看得到的差别只剩 texel interleave（已测无影响）和 sparse / SC 修饰符。原厂图像内存的映射一读就卡住，压缩后数据大小没比成。

**`PAN_G2_AFBC_R32`**（`pan_afbc.{c,h}`、`pan_mod.c`，只在 arch 15 生效，不改 shader，没有缓存键）：位 0 让 R32 单通道用 AFBC R8G8B8A8；位 1 让 R32G32 用 AFBC R16G16B16A16；位 2 让 `pan_afbc_can_ytr` 为假的格式拒绝带 YTR 的修饰符（也影响 R8、RG8；从修饰符看它们本来就没选 YTR，缺一次开关关闭时的 `LOG_MODS` 确认）。

**正确性和闸门**（exp98 = 3，exp99 = 7，md5 2ebedabd…）
- `cor98.sh`：4 种目标 × 4 种纹理 × 3 种内容共 48 组，原厂、开关关、开关开三者的输出哈希完全一致，dmesg 0。
- `chain-g98.sh`：tile fixtures 四种配置每个 fixture 一张图；`regress` 带开关栈 36/36、默认 36/36；`vulkan_draw` 全过；dmesg 0。
- 没测：整数类型的 R32 / RG32；LOR 实际用的 D32S8（fmt 130）；开关打开时我们自己的描述符快照（表里按修饰符和代码推出）；游戏内画面没有核对（截图被脚本删了）。

**游戏内**（`u11_0_scrw`，开关栈 i 加 `ZS_GUARD=1`，`building=0`，M / SurfaceFlinger 帧；**两对的帧率档都不一致**，基线约 36 fps、开关 42 / 45 fps，按 2.45 的规则不能当收益）

| 计数器 | g11 | r321 | g12 | r322 | 差（1 / 2 轮） |
| --- | ---: | ---: | ---: | ---: | ---: |
| `BEATS_RD_TEX` | 42.75 | 42.27 | 42.63 | 42.23 | −0.48 / −0.40 |
| `BEATS_RD_TEX_EXT` | 24.37 | 22.63 | 24.33 | 22.61 | −1.74 / −1.72 |
| `TEX_FILT` | 57.77 | 57.52 | 57.70 | 57.58 | −0.26 / −0.12 |
| direct path | 2.86 | 0 | 2.84 | 0 | 全部消失 |
| `ITER_FRAG_ACTIVE` | 13.79 | 13.94 | 13.81 | 14.05 | +0.16 / +0.24 |
| `GPU_ACTIVE` | 15.97 | 15.89 | 16.15 | 16.10 | −0.09 / −0.05 |
| `ITER_TILER_ACTIVE` | 3.38 | 3.56 | 3.39 | 3.53 | +0.18 / +0.14 |

- LOR 被转换的图像只有 R32F 1920×1280、R32F 1728²（阴影图）和 RG32F 960×640 ×2；采样最多的是 BC1 / BC3，复现里和原厂基本持平。
- 开关补上了 `BEATS_RD_TEX` 差距（这次基线 42.7 对原厂 38.8）的约十分之一，`BEATS_RD_TEX_EXT` −1.7 M、direct path 2.9 M 次全部消失，片元时间没有下降。投影 PS 复现（`proj98.sh`）里每个 quad 的读拍数 1.18 → 0.98，每 pass 时间不变（半影外 265 → 262 µs，半影内 423 → 429 µs）。
- 游戏内这一轮没有检验 2.45 里“每 M 拍纹理值 0.13–0.165 M 片元时间”的反推：那个价格算在 `BEATS_RD_TEX` 上，它只动了 0.40–0.48 M（差距的约 11%），按价格只该省 0.06–0.07 M，远小于基线漂移，而且两对都跨了帧率档。唯一的受控检验是上面的投影 PS 复现：每 quad 读拍数 −17%，每 pass 时间不变，说明这个 shader 受执行限制而不是受纹理读限制；别的 shader 没有检验。剩下的约 3.4 M 拍差在哪类纹理上没有定位。
- 两次开关运行都落在较高的帧率档（2 次中 2 次），只记录，不归因。

**`PANVK_G2_ZS_GUARD=4`**：选法同 1，但只对不写深度的 draw 生效（2.45 里 tiler 增量来自约 66 个写深度的 alpha test draw 提前更新深度，而这些 draw 对片元时间没有贡献）。exp98 / exp99 都带这段代码，编译通过；闸门是在 guard=1 下跑的，4 档本身没有上机验证，也没有游戏内数据。

### 2.47 2026-12-10 剩余差距的两半：片元迭代器 +0.85 M，无迭代器时段 +0.77 M；离线标定不成立

**整帧拆分**（每 31.6 万三角形，M；原厂 qv1/qv2、开关栈 i97/i98、i 加 `ZS_GUARD=1`（r97 的 g11/g12）、fu）

| 互不重叠的时段 | 原厂 | 栈 i | i+guard | fu | guard − 原厂 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `ITER_FRAG_ACTIVE` | 12.87 | 14.55 | 13.72 | 13.78 | +0.85 |
| 只有别的迭代器在跑（`GPU_ITER_ACTIVE − ITER_FRAG_ACTIVE`） | 0.63 | 0.44 | 0.49 | 0.49 | −0.14 |
| 没有迭代器在跑（`GPU_ACTIVE − GPU_ITER_ACTIVE`） | 0.86 | 1.62 | 1.63 | 1.73 | +0.77 |
| `GPU_ACTIVE` | 14.36 | 16.60 | 15.84 | 16.00 | +1.48 |

**指令类别**：`EXEC_INSTR_CVT` 77.2 / 108.4 / 99.8 / 91.6，`EXEC_INSTR_FMA` 61.3 / 71.8 / 66.7 / 70.7，`EXEC_INSTR_SFU` 5.19 / 5.80 / 5.16 / 6.85，`EXEC_ISSUE_SLOT_ANY` 378.7 / 473.8 / 436.4 / 435.3（约等于 2.6 × 三类之和）。guard 之后剩下的差是 CVT +22.6、FMA +5.4。

**fu 的 FMA / SFU 增量静态上找不到来源**（`work/lor-issue99/sw.txt`，8 份配置全语料 4579 个回放 0 失败）：位 8、10、14、`RA_TIGHT`、`REUSE_TEX_PAIR`、`PRELOAD_DIRECT`、`TEX_SIZE_FAU` 逐个打开，56 个热 shader 的静态 FMA / SFU 条数都不变；全语料只有 `PRELOAD_DIRECT` 多 FMA +59、SFU +127 条（0.38%）。全语料静态 CVT：位 8 −1.87%，位 10 −1.96%，`PRELOAD_DIRECT` −0.97%，fu 合计 −4.91%。位 8 是 `FMAX + FMIN → FCLAMP`（v15 上都在 CVT 单元）。实测 fu 对 guard 的 FMA +4.0、SFU +1.7 M 应来自执行路径或线程构成，不是开关加了指令。

**离线按热度加权的标定不成立**（`work/lor-issue99/calib.txt`、`sens.txt`）：热度表给的是每个哈希通过深度的样本数，不是线程数（投影 `f6a2f615` 每样本 3.7 个线程，整帧平均 0.53）；大 shader 最短 / 最长路径差 5 倍以上；按哈希只对上 75.8% 的样本（`b55dfd12`、`324346d2` 各约 10 M 样本没有精确对应）。不同假设下预测偏 −19% 到 +27%，不能用来给 shader 排名。顶点侧按丢 A 组外推约 0.8–2.1 M CVT，不到剩余差距的 10%。改用上机丢 draw 实测（`work/lor-zsg92/chain99.sh`，采样最多的 5 个哈希），结果另记。

**前端计数器**（每帧原始值；原厂 / 栈 i / i+guard / 五开关不带 `BDA_PUSH`（p01/p02））

| 计数器 | 原厂 | 栈 i | i+guard | 无 `BDA_PUSH` |
| --- | ---: | ---: | ---: | ---: |
| `MCU_ACTIVE` | 0.82 M | 2.11 M | 2.16 M | 1.97 M |
| `ITER_FRAG_JOB_COMPLETED` | 179 | 113 | 112 | 113 |
| `ITER_TILER_JOB_COMPLETED` | 1033 | 1064 | 1062 | 1064 |
| `ITER_COMP_JOB_COMPLETED` | 83 | 0 | 0 | 0 |
| `LSU_ACTIVE` | 0.43 M | 1.63 M | 1.73 M | 0.61 M |
| `ITER_FRAG_IRQ_ACTIVE` | 8.9 k | 42 k | 58 k | 7.8 k |
| `CACHE_FLUSH` / `CACHE_FLUSH_CYCLES` | 12 / 57 k | 17 / 118 k | 18 / 122 k | 15 / 133 k |
| 各路 `CSHWIFn_ENABLED`（M） | 13.8 / 13.1 / 13.8 / 13.0 | 14.3 / 0.12 / 2.97 / 0 | 13.8 / 0.07 / 3.2 / 0 | 0.11 / 2.69 / 16.4 / 0 |
| 各路 `CSHWIFn_WAIT_BLOCKED`（M） | 0.46 / 0.05 / 0.27 / 0.21 | 14.08 / 0.09 / 1.96 / 0 | 13.5 / 0.06 / 2.15 / 0 | 0.10 / 2.10 / 16.2 / 0 |

- 原厂的 `MCU_ACTIVE` 约等于它的无迭代器时间（0.74 对 0.76、0.91 对 0.96）；我们是无迭代器时间加约 0.52 M。按片元作业摊，MCU 我们约 1.8 万周期 / 作业，原厂 0.42 万；合成探针里两边持平（2.45 末尾）。
- 我们跑片元的那一路 HWIF 整帧 98% 都在 `WAIT_BLOCKED`，原厂四路都常开而很少阻塞，另有每帧 83 个 compute 作业。原厂的队列用法和我们不同，具体没解码。
- 我们的无迭代器时间和窗口帧数有关：高帧率档的抓取 1.42–1.52，低帧率档 1.6–1.85，像有一部分跟墙上时间走。五开关、`ISEL`、`BDA_PUSH`、guard、fu 都没动过这块。
- 这块在 2.39、2.41 记过但没归因。现在它和片元迭代器的差一样大，单列一条线查（`work/lor-mcu99/`）。

**Codex 第二次只读分析**（`work/lor-issue99/astra2-report.md`）的候选，都是推断，未验证：输出 phi 与 `BLEND` 前颜色拷贝合并（投影路径上入口、汇合、出口合计 12 条 CVT）；`build_dcd_flags(no_discard)` 仍用静态 `can_fpk`，guard 清零的 draw 没有成为 FPK 遮挡者；`xeFlags` 常见掩码的短尾段；单用的 `RSHIFT → AND` 选成 `RSHIFT_AND.i32`；相邻 draw 复用 BDA→FAU 快照。979.2 MHz 下 120 fps 的预算是 8.16 M 周期 / 帧，比原厂的 14.36 M 还低 43%。

### 2.48 2026-12-10 无迭代器时间：合成探针的单价；LOR 屏障对让片元队列每个 pass 排空一次；exp100 回归门

原始文件和脚本在 `work/lor-mcu99/`（`notes.txt`、`probe99.sh`、`r99/`、`gap.py`、`fe.py`、`fpk/`、`t100.log`）。

**更正**：2.45 末尾说我们的 `ITER_FRAG_JOB_COMPLETED` 少计一半，在 LOR 里不成立。旧诊断日志 `lor-pass37.log`（exp37，场景没确认是同一存档）每秒 60.2 次提交（每帧 2 次）、3411 个 pass，即每帧 113 个 pass，和计数器的 112 相符。原厂同一帧跑 179 个片元作业，多出的 66 个是什么没查。

**读代码（当前默认值）**
- 每个 tiled pass，片元队列：`SET_EXCEPTION_HANDLER` ×2、`SHARED_SB_DEC`、FBD 状态、`RUN_FRAGMENT2`、`FINISH_FRAGMENT`（defer）；没有 `SYNC_ADD`（`PASS_NOSIG` 位 0）。VT 队列：每个 draw 一条 `RUN_IDVS2` 加状态；pass 末尾 `FINISH_TILING`、`SHARED_SB_INC`。
- 屏障（`emit_barrier_csf`）：自等是 WAIT 全部迭代器；缓存刷新是 `FLUSH_CACHE2` 加 WAIT；signal 是 csg 范围 `SYNC_ADD64`；跨队列等待是 `SYNC_WAIT64`（`QUIET_SKIP` 位 1 推迟）。
- 每次提交每个队列（`kbase_kmod.c`）：全量 `FLUSH_CACHE2`、WAIT 全部、`ERROR_BARRIER`、system 范围 `SYNC_ADD64`。LOR 每帧 2 次提交。
- **LOR 1.2 屏障对的目标阶段含 TRANSFER，panvk 把它也映射到计算子队列。** LOR 的计算子队列一个作业都不跑，却成了片元队列的等待者，IRD 走 `KEEP_WAITER`，片元队列每个 pass 排空一次：上一个片元作业结束、signal 之后才开始准备下一个 `RUN_FRAGMENT`。旧日志的 `recstat` / `irdstat`：每帧 197 个屏障，片元自等 116 次，计算等片元 100 次，`keep=waiter` 196。
- 原厂（`work/vendor-snap/tiles-vendor-late-decoded.txt`，合成用例）：`RUN_FRAGMENT2` 之后是 defer 的 `FINISH_FRAGMENT` 和 `SHARED_SB_INC`，不等迭代器；队列之间没有 `SYNC_WAIT`；每次提交只在环里做一次 `SYNC_ADD32`；每帧 2 个 `RUN_COMPUTE`。

**探针 `probe99.sh`**（exp100，64×64、每帧 400 个 pass，979.2 MHz，两轮相差 5% 以内；相对普通 pass 每个 pass 多出的周期，无迭代器 / MCU）

| 用例 | 原厂 | 我们 |
| --- | ---: | ---: |
| LOR 1.2 屏障对 | +460 / +270 | +2925 / +2115 |
| 屏障对 + `PANVK_G2_IRD=27` | – | +620 / +1450 |
| 屏障对 + `BARRIER_SKIP_PAIRS=128`（只测量，画面错，排空还在） | – | +2020 / +1280 |
| 屏障对 + 上面两个（下限，画面错） | – | +36 / +435 |
| 每多一个 draw（屏障对加每 pass 5 个 draw） | +270 / +570 | +720 / +930 |
| 每次提交（每帧 20 对 400 个 pass） | +206 k / +232 k | +206 k / +229 k |

- 屏障对按每帧约 100 次算，是无迭代器 0.25–0.29 M、MCU 0.18–0.19 M。这是差距（无迭代器 0.6–0.9 M，MCU 1.1–1.4 M）里目前唯一落在串行路径上、定位了的一项。
- **每 draw 的单价不能直接搬进游戏。** 探针里没有别的东西在跑，VT 队列的每一条指令都算无迭代器时间；游戏里 VT 队列和片元作业并行。游戏内的反证：`BDA_PUSH` 在探针里每 draw 约 450 周期，游戏里无迭代器时间不带它 1.44（p01/p02）、带它 1.50–1.52（同帧率档）；guard 2 档每帧 413 次命令流选择，`MCU_ACTIVE` 在噪声内；2.40 的 tiler 侧削减进不了 `GPU_ACTIVE`。所以“draw 1063 × 450 = 0.48 M”不算已解释的部分。
- 每次提交的固定开销两边相同，不是差距来源。
- 剩下约 0.3–0.6 M 无迭代器时间没有定位。

**exp100 回归门**（`PANVK_G2_ZS_GUARD_FPK`、guard 4 档；`work/lor-mcu99/t100.log`、`chain-g100.sh`）
- tile fixtures 各配置同图；`regress` 在开关栈 + guard=1 + fpk=3、guard=4、默认配置下都是 36/36；`vulkan_draw` 5/5；guard 模板用例（one / a / b / b2 / c）和 `guardpc.frag` 在 fpk=3、guard=4、两者同开时与关闭逐字节一致，CPU 字用例与 lavapipe 逐字节一致；dmesg 0。
- 新用例 `fpk.frag`（慢的全屏层之后画一个不 discard 的三角形和一个真 discard 的三角形，5 种顺序）：关 / g1 / g1+fpk3 / g4+fpk3 各 3 次同图，逐层对 lavapipe 0 个像素不同（整帧字节只差 fp16 的 1 ulp）。反向对照 exp101（任何 draw 都能当 FPK 遮挡者，只测量，没入库，补丁在 `work/builds/exp101/`）在 guard 打开时打坏 5 例中的 4 例（每例 1.8 k–14 k 像素，每次运行不同）。

**游戏内对照没做完**（exp100，基线 g1 / `IRD=27` / guard=4 / fpk=3）：第 1 轮四个配置都在高帧率档（45.8 / 43 / 41 / 45 fps）；第 2 轮只有 g1（41 fps）和 `IRD=27`（三次都落在约 37 fps 的低档）。计数器在平板的 `/data/local/tmp/mali-g2/sg100/`，没拉回，没分析。平板回来后的顺序：先拉回并分析第 1 轮；补第 2 轮的 guard=4 和 fpk；跑一对只测量的 `BARRIER_SKIP` 给屏障相关部分定上限；再跑 5 个热 shader 的丢 draw 链（`work/lor-zsg92/chain99.sh`，上次因 `run99.sh` 推送路径写错没跑起来）。

### 2.49 2026-12-10 `PANVK_G2_OWED_COMPUTE`：没录工作的计算子队列不再让片元队列排空（离线完成，未上机）

- **为什么 `QUIET_SKIP` 位 1 没挡住排空**（读代码）：IRD 的放宽判定 `g2_ird_relax_barrier` 在 `emit_barrier` 之前跑，那时 `deps.dst[COMPUTE].wait_subqueue_mask` 里还有片元位，判定直接落到 `KEEP_WAITER`。`QUIET_SKIP` 位 1 只在 `emit_barrier_csf` 里把计算队列自己的 `SYNC_WAIT` 推后，片元这边照样排空、照样 signal。
- **新开关**（`debug.mesa.panvk.g2.owed.compute`，默认 0；要求 `QUIET_SKIP` 位 1 开、`LAZY_WAITS` 关、主命令缓冲）：
  - 位 0：屏障本来可以被 IRD 放宽、片元队列外面的等待者只有计算队列、计算队列自上个屏障后没录过东西时，判定不把它算等待者。计算队列对片元的等待记成欠账（`g2_lazy.owed_frag`），片元队列在这个屏障既不排空也不 signal。
  - 欠账结清的时机：计算队列要录任何东西之前（`panvk_get_cs_builder`）、计算队列要 signal 时、顶点队列等计算队列或遇到条件屏障时（`emit_barrier_csf` 开头）、`EndCommandBuffer`、`CmdExecuteCommands`。结清时先发片元队列自己被推后的等待，再在片元流当前末尾发一个推迟到全部迭代器之后的 `SYNC_ADD`，计算队列等这个点。等的是片元流的当前末尾，比屏障要求的多，不会少。
  - 位 1：这个屏障上计算队列的只读缓存失效也挪到等待之后。
  - 位 2（值 4）：**不安全，只做反向对照**，直接丢掉欠的等待。
  - 诊断计数 `PANVK_G2_REC_OWED_DEFER` / `OWED_EMIT`，`irdstat` 行尾多了 `owed=<推后>/<结清>`（开关全关时为 `owed=0/0`，这是默认路径上唯一的可见差别）。
- **`IRD=27` 之后剩下的 MCU**（读代码，单条指令的价没量过）：每对屏障片元队列还有一个推迟的 `SYNC_ADD64` 加三条准备指令；计算队列有 `FLUSH_CACHE2` 加 `WAIT`（目的访问含 `TRANSFER_READ`）。探针里 `IRD=27` 到下限（+36 / +435）的差大概就是前者，下限里剩的 +435 MCU 大概是后者。
- **原厂合成抓包里的两个 `RUN_COMPUTE`**（`work/lor-mcu102/vcomp/`）：一个是测试程序自己的 `vkCmdDispatch`；另一个是 1 个 workgroup 的 pilot 运行器，读三个指针（pilot 代码、下一个作业的 FAU、资源表），跑 4 条指令，把 SSBO 地址写进下一个作业的 FAU。不做清除、不碰图像。LOR 里原厂每帧 83 个 compute 作业很可能是这一类（推断，抓包里每帧只有一个 dispatch，对不上数）。
- **正确性用例**（`work/lor-mcu102/owed/vulkan_owed.c`，NDK aarch64 和 x86 都编过，**没上过平板**）：便宜 pass → LOR 屏障对 → 慢 pass（1024²，循环 12000 步）→ 屏障对 → `vkCmdCopyImageToBuffer`（在 panvk 里走计算队列），每个 texel 必须等于慢 pass 的值。三种情形：同一命令缓冲、同一次提交里靠后的命令缓冲、另一次提交。回归门要求 `owed=` 计数非零；反向对照 `OWED_COMPUTE=5` 必须读出错值。主机上只在 lavapipe 上跑通过，说明不了我们的驱动。
- **构建**：exp102（md5 `db20bd70…`），`driver.patch` 与提交的 `vulkan/` 改动逐字节一致。
- **预期（未验证）**：探针里位 0 应接近下限；游戏里 116 次片元排空中约 100 次只有计算队列一个等待者（exp37 的统计），但放宽之后目标不同的 pass 仍可能自己排空，实际收益可能比探针小得多。上限看平板上 `sg100/` 里 `IRD=27` 那几轮。
- **平板回来后**：按 `work/lor-mcu102/manifest102.txt` 传文件 → `chain-g102.sh`（回归门）→ `probe102.sh` → 游戏内 `chain102.sh`（g1 / ow1 / ow3）。

### 2.50 2026-12-10 `PAN_G2_ISEL` 位 15、16：汇合块拷贝合并和 `RSHIFT_AND`（主机回放，未上机）；位 9 是没测过的现成杠杆

- **位 15（32768）`g2_merge_join_copies`**：寄存器分配之后，把汇合块开头的拷贝（出 SSA 时 phi 临时到 phi 寄存器的那一步，以及能挪到块首的进 `BLEND` 寄存器的 MOV）和各前驱末尾的拷贝合成每个前驱一组并行拷贝。只在所有前驱都只通向这个块、都排在它前面、没有前驱的拷贝变多、整个 shader 的拷贝总数不增加时才改；交换环借用的寄存器必须是被替换的拷贝本来就写、之后已死、又不被读的。
- **位 16（65536）`g2_fuse_rshift_and`**：单用的逻辑右移接 AND 选成一条 `RSHIFT_AND.i32`。
- 两个位都只对 v15，经 `(isel >> 14) << 17` 进缓存键。`compare → 扩宽 → 判零 CSEL` 没做。
- **回放验收**（4579 个 LOR 片元 shader）：全关时二进制和 `isel/binmap.txt` 逐字节一致；位 15 单开、位 16 单开、两位全开、再叠 `RA_TIGHT=2 / REUSE_TEX_PAIR=1 / PRELOAD_DIRECT=1 / TEX_SIZE_FAU=1` 都是 0 失败；`PAN_G2_FLOW_CHECK` 全语料 0 失败。
- **拷贝等价**（`work/lor-issue99/eqcheck.py`、`eqcheck.txt`、`audit/`）：符号检查器沿控制流比较每条非拷贝指令读到的值，变异测试（交换相关拷贝、改成自移动、删一条）都能查出来。四组配置对比里没有真的不等价；47 个 shader 非拷贝代码也变了，原因是代码变小后 GCM 换选了另一个调度候选，固定 `GCM_VN=0` 后 45 个等价，剩下 2 个是同一个 shader 里两条互不相关指令换了顺序。手工读了 fs-707（三元轮换借 r5）、fs-2301（4 环置换借 r4）。
- **收益很小**（56 个热 shader 最短路径加权的每线程 CVT，回放）：位 15 −0.36，位 16 −0.00，两位全开 −0.37；全语料静态 CVT 位 15 −0.12%，位 16 −3.96%（71284 条 `RSHIFT_AND.i32`，但热最短路径上一对都没有）。投影 fs-2301 半影外 96 条不变（4 环置换前后都要 6 次移动）。热路径上每线程的寄存器间 MOV，开关栈 i 下 7.26 条，位 9 加 `PRELOAD_DIRECT` 之后只剩 1.95 条，再好的合并也只有这么多。**公共尾段省 3–4 条的目标靠这条路到不了。**
- **现成的更大杠杆是位 9（512，寄存器分配偏向 `BLEND` 颜色寄存器）**：回放每线程 −1.90，exp80 合成回归过了，但 LOR 里从没对照过（2.39 已记“未测”）。平板回来后先测 `ISEL=767`（255 加位 9）对 255，再叠位 15。
- **已知回退**：位 16 让 fs-371 多 49 条 spill 的 `LOAD.i32`（52 → 101，位 10 也有同样的 +49；不是热 shader）。位 15 会让 23–28 个 shader 换选 GCM 候选，上机二分时要知道。
- **构建**：exp103（md5 `339a19a8…`，`driver.patch` 与提交的编译器改动逐字节一致，含 2.49 的 `OWED_COMPUTE`）。合成回归夹具没跑，要等平板。
- `work/lor-issue99/run99.sh` 的 adb 推送路径改成了 `C:/...`，只过了 `sh -n`。

### 2.51 2026-12-10 平板回来后的顺序（离线一轮的收尾）

- **一个包跑全部**：exp104（md5 `35dd374d…`，等于 `7d5a680` 的驱动树），含这一轮所有默认关的开关：`PANVK_G2_OWED_COMPUTE`、`PAN_G2_ISEL` 位 15 / 16、`PANVK_G2_PASS_NOSIG` 位 2。exp102 / exp103 不用再传；`lor-mcu102` 的脚本用 `TAG=exp104` / `DRV=exp104` / 参数 `exp104` 调。
- **先验工具再用工具**（审计后改过，都没上机）：
  1. `lorbench.sh` 第一次用先跑一轮短的，中途用 `lorstop.sh` 停掉，手工核对每个还原点：没有 `pinfreq` 进程、`gpufreq_core` 1593600000 / 119370000、`gpufreq_top` 1593600000 / 238740000、DDR 下限 836000000、`debug.mesa` 只剩 `log.alloc=0`、`lorbench.state` 已删、LOR 的驱动偏好没变。再跑一轮被 TERM 的，核对同样的点。
  2. 新的 `vulkan_draw`（每帧重置读回区）和 `regress.sh` 的 `depthrb` 用例先在原厂驱动和 exp100 上跑，确认测试本身的期望值没问题，再用来把关。
- **然后**：① 拉回并分析 `sg100/` 第 1 轮；② `chain-g102.sh`（`TAG=exp104`）回归门，另用 `ISEL=767`、`ISEL=33535`（767 加位 15）、`PASS_NOSIG=7` 各跑一遍 `regress` 和 tiles 夹具图；③ **在途数重测**（`chain-if104.sh exp104`，预期收益最大，提到前面）；④ `probe102.sh`；⑤ 游戏内对照：g1 / `OWED_COMPUTE` 1、3 / `ISEL=767` / FPK / guard 4；⑥ 丢 draw 链 `run99.sh`。
- **BCn（用户 2026-12-10 问）**：v15 上 BC 走硬件解码，没有仿真（`panvk_bc_emu` 只对 arch 6–7）。`textureCompressionBC` 要求 GPU 的 `TEXTURE_FEATURES_0` 里 BC1–BC7 十个格式位全有（`panvk_vX_physical_device.c:298`），单个格式按各自的位判断。BC1 / BC3 在平板上实测过采样，和原厂持平（2.46）；BC2、BC4–BC7 没单独测过，寄存器的值也没记录。平板回来后读一次格式支持（`vulkaninfo` 或 `vkGetPhysicalDeviceFormatProperties`）补上。
- **平板清理**：只留最新两个驱动（exp100、exp104），删 exp98 / exp99 / exp101 和旧日志、截图。

### 2.52 2026-12-11 平板回来：`sg100` 的结果（exp100，栈 i + guard 1，979.2 MHz，DDR 最高档）

平板没有重启过，状态干净；无线调试端口换成 34765。数据在 `work/lor-mcu99/sg100/`。

| 配置 | `GPU_ACTIVE` | `ITER_FRAG_ACTIVE` | 无迭代器 | `MCU_ACTIVE` | 帧率（SF） | 2 / 3 / 4 个 vsync 的帧 |
| --- | --- | --- | --- | --- | --- | --- |
| g1 第 1 轮 | 15.70 | 13.76 | 1.45 | 1.97 | 45.9 | 38 / 62 / 0 % |
| g1 第 2 轮 | 15.79 | 13.80 | 1.50 | 2.02 | 42.3 | 23 / 71 / 7 % |
| `IRD=27` 第 1 轮 | 14.97 | 13.41 | 1.00 | 2.17 | 43.7 | 29 / 66 / 4 % |
| `IRD=27` 第 2 轮 | 15.13 | 13.38 | 1.20 | 2.36 | 40.0 | 18 / 64 / 18 % |
| guard 4 第 1 轮 | 15.91 | 13.94 | 1.52 | 2.02 | 42.3 | 25 / 66 / 9 % |
| `ZS_GUARD_FPK=3` 第 1 轮 | 15.47 | 13.52 | 1.44 | 1.99 | 46.6 | 42 / 58 / 0 % |

（周期数单位 M / 帧。原厂 14.36。）

- **`IRD=27` 每帧少约 0.7 M 周期**（片元迭代器 −0.37，无迭代器时间 −0.3 到 −0.45），但帧率没有跟着涨，`MCU_ACTIVE` 多 0.2–0.35 M，片元中断时间多 10–20 倍。它在 TOTK 上慢 3%（2.11），所以只当作 `OWED_COMPUTE` 能拿到的上限，不是默认候选。
- **`ZS_GUARD_FPK=3` 少约 0.25 M**，只有一轮。**guard 4 没有收益**（tiler 少 0.55，片元多 0.18，总量持平）。
- **帧率随运行顺序下滑，不随开关变**：按时间顺序是 45.9、43.7、42.3、46.6、42.3、40.0 / 38.8 / 36.8、36.0（最后一个是没跑完的 guard 4 第 2 轮）。“两个帧率档”其实是 2 / 3 / 4 个 vsync 的帧的比例在变。GPU 频率是锁住的，每帧周期数没变，所以限制帧率的不是 GPU 每帧成本，更像 CPU 一侧或温度。这支持先做在途数重测，也说明游戏内对照要看每帧周期数，不能看帧率。

### 2.53 2026-12-11 在途数重测（exp104，LOR `u11_0_scrw`，栈 i + guard 1）

脚本 `work/lor-if104/chain-if104{,b,c,d}.sh`，数据 `work/lor-if104/sgif/` 和平板日志。只测了 1 和 2 两档（`-2` 对 LOR 等同于 1，见 0.6）。界面负载：采样窗口里拉 12 次通知栏（`device/uijank.sh`），读 SystemUI 的 `gfxinfo`。

**锁 979.2 MHz、DDR 最高档（两轮）**

| 配置 | 帧率 | `GPU_ACTIVE` / 帧 | 无迭代器 | `MCU_ACTIVE` | GPU 利用率 |
| --- | --- | --- | --- | --- | --- |
| 在途数 1（默认） | 36.3 / 35.8 | 15.81 / 15.99 M | 1.63 / 1.72 | 2.18 / 2.26 | 约 58% |
| 在途数 2 | 60.00 / 60.00 | 15.56 / 15.62 M | 1.27 / 1.26 | 1.80 / 1.81 | 约 95% |
| 在途数 2 + 组优先级低 | 59.99 / 59.99 | 15.65 / 15.62 M | 1.25 / 1.28 | 1.79 / 1.82 | 约 95% |

60 fps 是 LOR 自己的上限（原厂 59）。在途数 2 没有让每帧周期数变多，反而少 0.3 M（无迭代器时间和 MCU 各少约 0.4）。

**日常条件（不锁频）**

| 配置 | 不拉通知栏 | 拉通知栏时游戏帧率 | 界面帧中位 / 90 分位 | 界面掉帧 | 慢档轮次 |
| --- | --- | --- | --- | --- | --- |
| 不开游戏 | – | – | 5 / 7–8 ms | 0.4% | – |
| 原厂 | 58.9 | 51.2–53.6 | 10–11 / 27 ms | 0.8–1.3% | 10 轮里 1 轮（32 fps，20 / 46 ms，3.6%） |
| 在途数 1 | 26.6 / 31.1 | 27.5 / 28.0 | 5 / 6 ms | 0.7% | 2 轮里 0 |
| 在途数 2 | 51.2 / 51.5 / 60.0 | 45.3–49.6 | 14–15 / 36–38 ms | 1.2–1.4% | 10 轮里 2 轮（28–34 fps，34 / 46 ms，13%） |
| 在途数 2 + 组优先级低 | 60.0 | 45.5–49.5 | 14–15 / 36–38 ms | 1.3–1.4% | 8 轮里 3 轮（28–30 fps，34 / 46 ms，13%） |

- **帧率的决定因素是在途数，不是每帧 GPU 成本。** 在途数 1 时日常帧率只有 27–31：GPU 一直在等 CPU，调频器看到负载低，把 GPU 压在 570–650 MHz（2.20 的旧结论）。在途数 2 日常条件下跑到 51–60。
- **拉通知栏时比原厂差一档，但同一量级**：界面帧中位 14–15 ms 对 10–11 ms，游戏帧率 45–50 对 51–54。在途数 1 时界面完全不受影响（比原厂还顺），代价是游戏帧率减半。
- **慢档**：拉通知栏时偶发游戏和界面一起变慢，原厂也有（1/10），我们更重、更常见（5/18）。慢档里 DDR 平均频率更低、top 域标称值更高。原因没查。
- **调低组优先级没用**：慢档照样出现，其余数字不变。
- **TOTK**（标题场景，979.2 MHz，`skipped=0`）：在途数 1 是 29.56 / 28.43，在途数 2 是 29.99 / 28.70，不变差。

第一段有 4 次运行被 `lorbench` 新加的检查误拒：上一轮的 `pinfreq` 被 kill 后要等它的 `sleep 5` 返回才退出。已改成还原频率前先 `wait`（`75ecc82`）。改过的 `lorbench` / `lorstop` 三条路径（锁频被 `lorstop` 停、不锁频加钩子、原厂驱动被 TERM）上机演练过，还原点全部核对。exp104 默认配置 `regress` 36/36。

### 2.54 2026-12-11 在途数默认值改成 2（exp105）

exp105 只改了 `PANVK_KBASE_MAX_INFLIGHT` 的默认值（1 → 2），md5 `6470bf93…`。改回去：`setprop debug.mesa.panvk.kbase.max.inflight 1`。

**改之前核对的**（`work/lor-if104/gate-if2.sh`、`chain105.sh`）
- exp104 在在途数 1 和 2 下各跑一遍：`regress` 36/36，`vulkan_draw` 五种模式全过，`vulkan_owed` 的顺序用例（不开实验开关，S / L / E）全对，`dmesg` 0。
- LOR 结束帧截图（裁剪后）：在途数 1、在途数 2、栈 i + 在途数 2 三张画面一致，看过后已删。
- 10 分钟不锁频长跑（不设属性）：第 1 分钟 47.8 fps，之后稳定在 40.5–41.6；GPU 1497 MHz，最热的温区 85 °C 左右不再升，显存不涨，`dmesg` 0。

**不设任何属性时的数（这才是装上 exp105 实际得到的）**

| 配置 | 锁 979.2 MHz | `GPU_ACTIVE` / 帧 | 日常 | 日常 + 拉通知栏 |
| --- | --- | --- | --- | --- |
| exp105 默认（在途数 2） | 42.8 / 42.9 | 22.68 M | 42.4 / 45.7（GPU 1400–1560 MHz） | 26.0 / 26.1，界面中位 36 ms，掉帧 14–16% |
| exp105 + 在途数 1 | 29.6 / 31.2 | 22.9–23.0 M | – | – |
| exp105 + 栈 i + guard 1 | 60.0 / 60.0 | 15.59 M | 51–60（2.53） | 45–50，界面中位 14–15 ms（2.53） |

- **默认配置每帧 22.7 M 周期，栈 i + guard 是 15.6 M（少 31%）。** 在途数放开以后，这些默认关的开关直接决定帧率：默认配置 GPU 一直满载，43 fps；开了才到 60。
- **2.53 的“慢档”就是 GPU 满载**：默认配置下拉通知栏每次都是慢档（游戏 26 fps，界面掉帧 14–16%）。栈 i 在更高频率下有余量，所以只偶尔掉进去。
- 所以下一步是把栈 i + guard 的开关做成默认开（单独的提交，先过回归门），不然在途数 2 的好处只拿到一半，界面还更卡。

### 2.55 2026-12-11 栈 i + guard 默认开（exp106）

九个默认值改了（值就是一直在用的“栈 i + guard 1”）：`PAN_G2_GCM_VN=4`、`PAN_G2_UNIFORM_IF=8`、`PANVK_G2_ZS_PRELOAD=1`、`PAN_G2_FUSE_CSEL=1`、`PANVK_G2_TIB_SIZE=65536`、`PAN_G2_BDA_PUSH=5`、`PAN_G2_ISEL=255`、`PAN_G2_IDVS_SPEC=1`、`PANVK_G2_ZS_GUARD=1`。每个都能用对应的属性设 0 关掉。exp106 md5 `ecb61961…`，等于这次提交的驱动树。这也是 Claude 自己定的（原来记在 0.6 等用户决定）。

**依据**（`work/lor-if104/chain106.sh`，exp106 对 exp105，全程不设属性）
- `regress` 36/36，`vulkan_draw` 五种模式全过；tiles 夹具图 16 组 md5 和 exp105 相同；`dmesg` 0。
- LOR 锁 979.2 MHz：59.97 / 60.00 fps，每帧 15.65 / 15.61 M 周期（exp105 默认是 42.8 fps、22.68 M）。结束帧截图正常。
- LOR 日常：51.5 / 60.0 fps；拉通知栏时 32.5 / 33.9 fps，两轮都在慢档（界面中位 36 ms，掉帧 13%）。
- TOTK 标题场景（979.2 MHz）：exp105 28.32 / 28.56，exp106 28.39 / 27.91 / 28.28，`skipped=0`，截图一致。两边都在游戏自己约 30 fps 的上限上，帧率看不出差别；按三角形数归一的 `GPU_ACTIVE` exp106 多 4.5–5.9%（14.93 / 14.75 → 15.61 / 15.62），**哪个开关在 TOTK 上变贵没查**。

**没解决的**
- **拉通知栏时的慢档**（`work/lor-if104/chain-slow.sh` + `uihook.sh`，每秒采 GPU 当前 / 最高频率、DDR、CPU 各簇、最热温区）：
  - 次数：exp106 不设属性 5 轮里 4 轮慢，同时交替跑的原厂 5 轮全部正常。累计在途数 2 下 35 轮里 18 轮，原厂 15 轮里 1 轮。
  - **慢档和系统给的 GPU 最高频率一起出现**：慢的轮次 `gpufreq_core/max_freq` 平均 1140–1230 MHz、DDR 平均 6.2–6.7 GHz；正常的轮次最高频率 1275–1320 MHz、DDR 8.0–8.2 GHz。最热温区在慢的轮次反而低（64–66 对 73–77 °C），所以不是简单的过热降频。谁在压最高频率没查。
  - 原厂这时 GPU 固定在约 965 MHz、DDR 一直是 9600，游戏 51–54 fps。我们同样的事要 1100 MHz 以上。
  - **DDR 锁在最高档**（`LOR_DDR=1`）后慢档变轻：5 轮里 4 轮是游戏 35–41 fps、界面中位 25 ms、掉帧 3%（和原厂那一轮慢档相当），1 轮完全正常（52 fps，界面 13 / 28 ms）。
  - `PANVK_G2_ADPF=60` + `ADPF_THREADS=6` 没用（5 轮里 3 轮慢）。组优先级没用（2.53）。
  - 仓库里没有原厂怎么让 DDR 升档的记录（只读子代理查过）：`vsnap_trace` 只钩了 `ioctl` / `mmap`，原厂发而我们没发的 ioctl 有 nr 6、13、17、24、54、63，含义没解。要定位得在平板上对原厂驱动下的游戏进程抓 `openat` / `ioctl` / binder，并对比 `ddr_devfreq` 的投票节点。
  - **原因在 2.56 查清并解决**：系统的逐帧调频没有接管我们的驱动。
- **不锁频时有两种状态**：GPU 1392 MHz / 60 fps 和 GPU 1593 MHz / 51 fps。在途数 2 下队列里一直有提交，调频器看到的“忙”不代表迭代器真的满载。原因见 2.56（系统没接管时由普通调频器管）。
- 每帧成本还比原厂多 8.6%（15.6 对 14.36 M）。锁 979 MHz 时利用率约 95%，原厂约 86%。

### 2.56 2026-12-11 系统的逐帧调频没有接管我们的驱动：内核要求 fence 带一个私有标志（`PANVK_KBASE_FRAME_FENCE`）

**现象**（`work/lor-if104/` 的 `chain-diag.sh`、`chain-long.sh`、`chain-hotcold.sh`，LOR `u11_0_scrw`，不锁频）
- 原厂驱动下游戏一启动，`gpufreq_core/dynamic/user_freq` 就被写成 854–979 MHz，`gpufreq_top` 跟着核心频率走，DDR 投票通道 3 的下限在 4200–9600 之间逐帧变，SoC 温度 67–70 °C，59.0 fps。
- 我们的驱动下 `user_freq` 一直是 0，`gpufreq_top` 停在 238 MHz，DDR 自己浮动。GPU 被普通调频器顶到 1392 MHz（60 fps）或 1593 MHz（51 fps，2.55 里“两种状态”的那一种），SoC 80–83 °C。冷启动、热启动都一样（`chain-hotcold.sh`），所以和启动时的系统状态无关。

**是谁在调**（`perfprobe.sh`、`chain-log.sh`、`chain-tr.sh`）
- `vendor.xring.hardware.schedgenius.service`（logcat 标签 `SchedGenius`）握着 `user_freq`、`gpufreq_top/userspace/set_freq`、`l3_devfreq/min_freq`、`/dev/ddr_vote_dev`。原厂驱动下它打印 `schedGovernor: pid …, addLayer … regulator resume`，之后一个线程每秒投票约 75 次。我们的驱动下只有 `gpu collection add layerId`，过约 30 秒 `layer … destroyed`，从不 `addLayer`。
- 小米的 `com.xiaomi.joyose` 每 10 秒给游戏开或关 `SpMode:AnonymousMode2`。这个模式和接管无关：原厂在模式为 0 时就被接管，我们在模式为 1 时也没被接管。
- 每帧的账由 `libgui` 通过 `/dev/xr_fbt`（内核模块 `perf_actuator`）记：`queueBuffer` 的 ioctl 带着这一帧的 fence fd，内核用进程号和 sync file 地址做键登记（`insert_fence_addr`）。两个驱动下这些 ioctl 一样。

**差在哪**（把平板的 `mali_kbase.ko` 拉回来反汇编，`work/lor-if104/ko/`）
- 这个内核的 `struct base_fence` 是 12 字节：上游的 `fd`、`stream_fd` 之后多一个字节标志。`kbasep_kcpu_fence_signal_init` 把它存进命令（`info + 0x29`），`kbasep_kcpu_fence_signal_process` 在 `dma_fence_signal` 之后检查它，为 1 才调用 `on_gpu_fence_signal(tgid, tid, sync_file, seqno)`。`tid` 是最近一次往这个 KCPU 队列入队的线程。
- 原厂驱动每帧入队一组 `CQS_WAIT`、`FENCE_SIGNAL`（带标志）、`CQS_SET`，4 秒里回调 261 次、每次都配上登记（`fetch_fence_id` 返回 1）。
- 我们每个带信号量的提交都建一个 fence（LOR 每帧 2 个），标志是 0，回调 0 次。`perf_actuator` 里登记的条目没人取走，同一地址再来时就不再登记（4 秒里 226 次只登记了 41 次）。`kbase_kmod.c` 里的 `struct base_fence` 早就有 `fence_signal` 这个字段，一直填的是 0。

**改法**：`PANVK_KBASE_FRAME_FENCE`
- `1`：`panvk_QueueSignalReleaseImageANDROID` 在公共代码消费信号量之前，找出这些信号量挂在哪次 CSF 提交上（`pan_kmod_kbase_sync_frame_fence_fd`），另建一个带标志的 fence 等同一次提交，把它交给合成器。每帧一个，和原厂一样。它和被换掉的 fence 等的是同一个条件，所以上屏时机不变。信号量都已完成、不是 CSF 提交、或跨了两个组时不建，沿用原来的 fd。
- `2`：每个提交 fence 都带标志（第一版试验，exp107）。系统也接管，但没上屏的那个 fence 回调时配不上登记，`perf_actuator` 会把它当“先完成后登记”的条目插进表里（4 秒 194 条），留下脏条目。只留作对照。
- `0`：不带。

**结果**（LOR `u11_0_scrw`，不锁频，日常条件）
- 内核追踪（`chain-tr.sh` + `trhook.sh` 的 kprobe，4 秒窗口）：exp108 标志 1 时回调 261 次、`fetch_fence_id` 返回 1 共 260 次、`queueBuffer` 登记 260 / 260，没有脏条目。和原厂的计数一样。
- 190 秒长跑（`chain-ff.sh` → `chain-long.sh`）：

  | 配置 | fps | `user_freq` | GPU 核心 / 顶层 | SoC 温度 |
  |---|---|---|---|---|
  | exp106，不带标志，冷启动 | 58.50 | 0 | 先 1593 后 1392 / 238 MHz | 72–82 °C |
  | exp106，不带标志，热启动 | 60.00 | 0 | 1392 / 238 MHz | 75–84 °C |
  | exp108，标志 1 | 59.44 | 979 | 979 / 979 MHz | 68–78 °C |
  | exp107，标志 2 | 58.17 | 979 | 979 / 979 MHz | 68–73 °C |
  | 原厂 | 59.03 | 854–979 | 876–979 / 同核心 | 67–71 °C |

  logcat 里带标志后出现 `schedGovernor: pid …, addLayer … regulator resume`，和原厂一样。
- 拉通知栏（`chain-slow.sh`，每轮 30 秒，界面是 SystemUI 的帧统计）：

  | 配置 | 轮数 | 游戏 fps | 界面中位 / 90 分位 | 掉帧 |
  |---|---|---|---|---|
  | exp108 标志 1 | 6 | 50.1–53.3 | 10–11 / 27 ms | 1.0–1.2% |
  | 原厂（和上一行交替） | 6 | 51.3–53.2 | 10–11 / 27 ms | 1.1–1.3% |
  | exp109 标志 1 | 5 | 50.3–52.7 | 11 / 27 ms | 1.1–1.2% |
  | exp109 标志 0（和上一行交替，同一个驱动） | 5 | 49.0、46.0、45.9、28.2、28.2 | 13 / 36–38 ms；慢的两轮 32–34 / 46 ms | 1.4%；慢的两轮 12.3–12.7% |

  带标志的 11 轮没有一轮进慢档，GPU 全程 979 MHz、DDR 9600。2.55 里没解决的“拉通知栏时的慢档”和“不锁频时的两种状态”都是系统没接管造成的。
- 带标志跑完的结束帧截图正常；每条链跑完 `dmesg` 0，属性清空，游戏库还原。
- exp109 比 exp108 多一个条件（审查提出）：上屏等的信号量里只要有一个不是挂在同一个组的 CSF 提交上（导入的 sync file、别的组、还没提交、不是 drm syncobj），就不建新 fence，沿用公共代码给的那个。否则新 fence 会比被丢下的那个等待先完成，合成器可能提前取帧。

**接管之后的限制**：系统把 GPU 定在 979 MHz（原厂 854–979）。我们每帧 15.6 M 周期，在 979 MHz 上约占 96%，原厂约 86%。所以接管以后帧率能不能稳在 60，取决于每帧成本还差的 8.6%；比这个存档更重的场景会先掉帧。

**TOTK**（`chain-totk-ff.sh`，exp109，标题场景，不锁频，每个驱动先预热一轮）
- 系统不对 TOTK 做逐帧调频：原厂驱动下 `user_freq` 也是 0，`gpufreq_top` 238 MHz。所以标志对它没有作用，也没有副作用：标志 0 是 14.51 / 14.66 fps，标志 1 是 14.55 / 14.59 fps，`skipped` 1–2，`dmesg` 0。
- **新发现的差距**：同样不锁频，原厂 22.0–22.2 fps，我们 14.5–14.7 fps。普通调频器看到约 70% 的占用，把 GPU 留在 330–470 MHz。按三角形归一，我们的 `GPU_ACTIVE` 是原厂的 2.1 倍（20.0–20.7 对 9.3–9.5），`GPU_ITER_ACTIVE` 约 1.9 倍，`MCU_ACTIVE` 92 对 54–58 M/s。以前 TOTK 只在锁 979 MHz 下比过（两边都顶在游戏约 30 fps 的上限上），所以一直没看到。**这里的周期比值是初步的，同频率的复核见 2.57（412.8 MHz 下 1.59 倍）**：两边的工作点不一样（我们 405–467 MHz、DDR 到过 7.5–9.6 GHz；原厂 329–378 MHz、DDR 不超过 5.4 GHz），而每帧周期随这两样变；我们每一轮 `skipped` 都不是 0（1–8），不符合预热规则。下一步先在同一个锁定频率、DDR 锁定下抓两边的计数器。

- 按日志帧率换算成每帧（`sgtotk/ff-*-cnt.json`，我们四轮平均对原厂两轮平均，单位千）：

  | 计数器 | 我们 | 原厂 | 比值 |
  |---|---|---|---|
  | `FRAG_QUADS_RAST` | 23 831 | 23 467 | 1.02（像素量相同） |
  | `GPU_ACTIVE` | 18 444 | 10 248 | 1.80 |
  | `ITER_FRAG_ACTIVE` | 10 641 | 6 422 | 1.66 |
  | `ITER_TILER_ACTIVE` | 2 076 | 1 384 | 1.50 |
  | `MCU_ACTIVE` | 6 362 | 2 541 | 2.50 |
  | `EXEC_ISSUE_SLOT_ANY` | 182 869 | 112 953 | 1.62 |
  | `EXEC_INSTR_CVT` | 30 555 | 12 807 | 2.39 |
  | `EXEC_STARVE_ICACHE` | 12 959 | 6 024 | 2.15 |
  | `ATTR_ISSUE` | 12 262 | 1 328 | 9.24 |
  | `LS_MEM_READ_SHORT` | 12 258 | 1 983 | 6.18 |
  | `BEATS_RD_LSC` / `BEATS_WR_LSC` | 4 026 / 4 206 | 1 316 / 1 163 | 3.06 / 3.62 |
  | `BEATS_WR_TIB` | 8 517 | 5 197 | 1.64 |
  | `CSHWIF0_WAIT_BLOCKED` | 10 923 | 412 | 26.5 |
  | `FRAG_PRIM_RAST` | 79 | 166 | 0.47（原厂另有 `FRAG_PRIMITIVES_OUT_PRE_PASS` 62.5，我们是 0） |
  | `FRAG_TRANS_ELIM` | 0 | 19 | — |

  初步的起点（同样受上面工作点不同的限制）：属性单元消息多 9 倍、load/store 读多 6 倍、CVT 多 2.4 倍，都在片元侧；`CSHWIF0_WAIT_BLOCKED` 和 `MCU_ACTIVE` 是命令流里的等待。这些开关此前都是按 LOR 的 shader 调的，TOTK 的 shader 没有离线对过。注意这组数是在 330–470 MHz 下采的，锁 979 MHz 下原厂的每帧周期还没有。

**决定：默认值改成 1**（exp110，我自己定的）。依据是上面同一驱动的通知栏对照、190 秒长跑、内核追踪，以及 TOTK 上没有变化。改回去：`setprop debug.mesa.panvk.kbase.frame.fence 0`。

exp110（md5 `09d5a962…`，不设任何属性，`chain110.sh`）：
- `regress` 36/36；`dmesg` 0；LOR 结束帧和 TOTK 标题画面截图正常。
- LOR 拉通知栏 3 轮：52.8 / 51.1 / 50.3 fps，界面 10 / 27 ms，掉帧 1.1–1.3%。
- LOR 日常 190 秒：**55.49 fps**（exp108 那次是 59.44）。这一轮紧跟在 `regress` 后面、SoC 80 °C 起跑，所以又补了一组冷却后交替的（`chain-daily.sh`，exp110，默认对属性关掉标志，中间不跑合成负载）：

  | 轮次 | 配置 | fps | GPU | DDR 平均 | SoC |
  |---|---|---|---|---|---|
  | d1（34 °C 起跑） | 默认（接管） | 54.22 | 979 MHz | 7.84 GHz | 58–64 °C |
  | z1 | 标志 0 | 59.99 | 1392 MHz | 8.32 GHz | 73–83 °C |
  | d2 | 默认（接管） | 58.18 | 979 MHz | 8.85 GHz | 68–79 °C |
  | z2 | 标志 0 | 51.69 | 1593 MHz | 7.78 GHz | 79–87 °C |

  接管的四次长跑（含 exp108、`chain110`）帧率跟着 DDR 平均档位走：7.84 → 54.2，8.38 → 55.5，8.85 → 58.2，9.07 → 59.4 fps。热启动不是原因（最冷的一轮最慢）。`user_freq` 四次都是 979 MHz，系统在调的是 DDR；我们在 979 MHz 上没有余量，DDR 一低就掉帧，原厂有 14% 的余量所以稳在 59。不接管的十次长跑是两种状态：六次 58.5–60，四次 51–52。**两边平均都在 56–57 fps，默认开换来的是通知栏不掉慢档和低 5–15 °C，不是日常帧率。**
- TOTK 标题场景 15.08 fps（`skipped` 8，没预热），和不带标志时一样。

**同一天的其他结果**（都在 exp106 上，接管机制查清之前做的）
- 合成闸门（`lor-mcu102/chain-g102.sh`、`lor-g104/gate104.sh`，`TAG=exp106`）：`vulkan_owed` 的两个反例照常报错，off / w1 / w3 / w3i 的 `bad_iterations=0`；`regress` 在默认、`OWED_COMPUTE=3`、`ISEL` 767 / 33535 / 98303、`PASS_NOSIG=7` 下都是 36/36；`vulkan_draw` 五种模式全过；48 张夹具图 err=0；`dmesg` 0。
- 游戏内开关（`lor-g104/chain104.sh`，锁 979.2 MHz、DDR 最高档，全部 60 fps，两轮每帧 M 周期）：

  | 配置 | 第一轮 | 第二轮 | 结论 |
  |---|---|---|---|
  | 默认 | 15.58 | 15.68 | 基线，两轮差 0.1 |
  | `PANVK_G2_ZS_GUARD_FPK=3` | 15.49 | 15.44 | 约 −1%，两轮都低；进默认前还差 TOTK 的周期数 |
  | `PAN_G2_ISEL=767` | 15.60 | 15.54 | 没有差别 |
  | `PANVK_G2_PASS_NOSIG=7` | 15.58 | 15.62 | 没有差别 |
  | `PANVK_G2_OWED_COMPUTE=1` | 15.78 | 15.80 | 变差（MCU 2.3–2.4 对 1.8） |
  | `PANVK_G2_OWED_COMPUTE=3` | 15.65 | 15.85 | 变差 |

- 负载受内存限制（`lor-if104/util.py`）：锁 979 MHz、DDR 最高档时每帧 15.6 M 周期，`GPU_ACTIVE` 约 940 M/s（96%）；不锁频跑到 1392–1466 MHz、DDR 浮动时每帧约 21 M 周期。频率高了 45%，每帧的 GPU 时间只从 15.9 ms 降到约 15.1 ms。所以提 GPU 频率换不来多少帧率，DDR 和 L3 的档位更要紧，这也是系统接管后（DDR 被投在高档）979 MHz 就够的原因。
- TOTK 多出来的 GPU 时间（`lor-if104/chain-totk.sh`，exp106，锁频，标题场景；两轮之间噪声有 8%）：按百万三角形归一的 `GPU_ACTIVE`，默认 52.1 / 48.3，关三个 panvk 开关 49.5 / 47.6，关六个编译器开关 47.0 / 45.6。编译器那组让 shader 工作量下降（`COMPUTE_ACTIVE` 44.6 → 40.6），但没有迭代器在跑的时间变多（13.2–13.7 → 15.6–17.2）。标题场景在游戏自己约 30 fps 的上限上，GPU 只忙 42%，帧率不受影响。是六个里的哪一个没有定位。
- 原厂发而我们不发的 kbase ioctl 都认出来了：nr 6 `MEM_QUERY`、13 `GET_DDK_VERSION`、17 `GET_CONTEXT_ID`、24 `STREAM_CREATE`（时间线流）、54 `CONTEXT_PRIORITY_CHECK`、63 是 128 字节的建组（我们用 nr 58 的 112 字节版本，优先级同为 1）。没有一个带性能提示。游戏进程打开的设备节点和性能库两边相同。

### 2.57 2026-12-11 TOTK 同频率对原厂：每帧 GPU 周期 1.5–1.6 倍是真的；CPU 不是瓶颈；热点 shader

脚本和数据在 `work/lor-if104/`（`chain-totk-pin.sh`、`chain-totk-cpu.sh`、`chain-totk-prof.sh`、`totkhot.py`、`sgtotk/`）。exp110，默认配置，标题场景，DDR 锁最高档（CPU 采样和热点采样两轮没锁）。

**同一锁定频率下的差距**（`totkab.sh`，每个驱动先预热一轮，交替两轮，t ≥ 50 s；每帧，千）

| | 979.2 MHz 我们 | 原厂 | 比值 | 412.8 MHz 我们 | 原厂 | 比值 |
|---|---:|---:|---:|---:|---:|---:|
| 帧率 | 28.39 / 27.82 | 28.99 / 29.13 | | 21.76 / 21.58 | 27.71 / 27.73 | |
| `skipped` | 1 / 0 | 0 / 43 | | 0 / 0 | 1 / 1 | |
| `TRIANGLES` | 298 / 312 | 330 / 326 | 0.93 | 350 / 355 | 351 / 357 | 1.00 |
| `GPU_ACTIVE` | 14 756 / 15 543 | 10 019 / 10 005 | 1.51 | 14 024 / 14 254 | 8 798 / 8 953 | 1.59 |
| `ITER_FRAG_ACTIVE` | 7 973 / 8 344 | 5 132 / 5 113 | 1.59 | 7 936 / 8 040 | 5 350 / 5 450 | 1.48 |
| `ITER_TILER_ACTIVE` | 1 756 / 1 834 | 1 251 / 1 232 | 1.45 | 1 689 / 1 714 | 1 179 / 1 201 | 1.43 |
| 无迭代器（`GPU_ACTIVE − GPU_ITER_ACTIVE`） | 4 717 / 5 036 | 3 297 / 3 317 | 1.47 | 3 945 / 4 044 | 1 919 / 1 951 | 2.06 |
| `MCU_ACTIVE` | 5 611 / 5 971 | 3 741 / 3 763 | 1.54 | 4 921 / 5 033 | 2 379 / 2 417 | 2.08 |

- 979 MHz 两边都顶在游戏约 30 fps 的上限上，帧率看不出差别；412.8 MHz 是 GPU 受限的（21.7 对 27.7 fps），**以后 TOTK 的对照都在 412.8 MHz、DDR 锁定下做**。
- 412.8 MHz 每帧多 5.26 M 周期：片元迭代器 +2.59 M，无迭代器时段 +2.06 M，tiler +0.51 M，compute −0.25 M（原厂用 compute 跑 pilot）。
- 其余计数器（412.8 MHz，我们 / 原厂，千）：`EXEC_ISSUE_SLOT_0 + _1` 290 250 / 184 496（1.57）；`EXEC_INSTR_CVT` 31 868 / 13 841（2.30）；`EXEC_INSTR_FMA` 35 295 / 28 826；`EXEC_INSTR_NARROW` 316 / 2 744；`ATTR_ISSUE` 13 485 / 1 270；`LS_MEM_READ_SHORT` 13 578 / 1 948；`LS_MEM_READ_FULL` 1 322 / 80；`LS_MEM_WRITE_FULL` 1 435 / 250；`BEATS_WR_TIB` 8 883 / 5 648（1.57）；`L2_EXT_WRITE_BEATS` 5 132 / 2 867（1.79）；`FRAG_QUADS_RAST` 23 951 / 25 388；`FRAG_SHADER_THREADS` 17 873 / 15 883（1.13）；`CSHWIF0_WAIT_BLOCKED` 8 166 / 281。原厂有 `FRAG_WARPS_PRE_PASS` 142、`FRAG_QUADS_HSR_BUF_*`，四个 CSHWIF 各自 enabled 约 6.6–7.2 M，我们是 8.5 / 1.2 / 1.9 / 0 M。
  - 我们用少 6% 的 quad 着色了多 13% 的线程：原厂在 early-ZS 之后还丢掉约 18% 的 quad（FPK 或 HSR），我们约 1.5%。
  - 属性消息和短读几乎一比一，是 `LD_PKA`（动态 UBO 的 `load_ubo`，常量下标加常量偏移）。按条数只占发射指令的约 4.6%（原厂 0.7%）。

**CPU 不是瓶颈**（`chain-totk-cpu.sh`，不锁频，`/proc/<pid>/task/*/schedstat` 30 秒差值，各两轮）：游戏线程（`Thread-N`）两边都占 1.35–1.5 个核（我们 89–94 ms/帧，原厂 65–66 ms/帧，随时间而不是随帧数走）；`SDLThread` 我们 7.3–8.2 ms/帧，原厂 2.2–2.3 ms/帧；原厂另有 `mali-event-hand` 1.9 ms/帧。帧率 15.05 / 14.52 对 22.87 / 22.39，GPU 378–390 MHz、占用 71–72，原厂 296–335 MHz、占用 63–65。不锁频时帧率由每帧 GPU 周期决定（调频器按占用率把频率留在低档）。脚本里的 `window_ms` 不可用（toybox `date` 没有 `%N`），按 30.3 秒算。

**热点 shader**（`chain-totk-prof.sh`：`PANVK_G2_FS_PROFILE=5`、`PANVK_G2_DUMP_BIN=1`，14.63 fps，`skipped=1`；`totkhot.py` 按“样本数 × 静态指令数”排，不计循环和分支）

| 哈希 | 字节 | 样本 / 帧 | 指令 | 寄存器 | FAU 字 | 权重 | 最多的指令 |
|---|---:|---:|---:|---:|---:|---:|---|
| `3a73c962` | 5376 | 2 147 829 | 672 | 32 | 54 | 19.8% | FADD 115、FMUL 88、BRANCH 77、FMA 68、TEX_SINGLE 63、MOV_IMM 52、FCMP 49 |
| `7d5010c1` | 3584 | 2 147 829 | 448 | 64 | 20 | 13.2% | FMA 145、FMUL 111、FADD 40、MOV 28 |
| `7a11f887` | 3456 | 2 147 829 | 432 | 64 | 34 | 12.7% | FMUL 93、FMA 47、MOV 38、U32_TO_F32 28、FADD_IMM 28、F32_TO_U32 26 |
| `06684f3b` | 4096 | 1 484 919 | 512 | 48 | 50 | 10.4% | FMUL 121、FMA 109、MOV_IMM 42、LD_PKA 27 |
| `08eaafce` | 9088 | 371 230 | 1136 | 64 | 126 | 5.8% | FMA 213、FMUL 194、MOV 114、LD_PKA 82、LOAD 33 |
| `9160acde` | 1280 | 2 147 829 | 160 | 32 | 12 | 4.7% | FMAX 26、FADD 21、FMIN 20 |

- 前五个占有片元 shader 的 draw 的静态权重约 62%，都是每帧一次的全屏 pass（2 147 829 个样本是一整屏）。槽 `00000000`（每帧 41 个 draw、62 万顶点、351 万样本）是没有片元 shader 的 draw（`g2_fsprof_slot` 里 `fs == NULL`），不算在内；带应用自己遮挡查询的 draw 不采集。
- 按权重的指令构成：FMUL 18.0%、FMA 16.6%、FADD 8.5%、MOV 7.0%、BRANCH 4.6%、没解出来的 4.4%、MOV_IMM 4.0%、TEX_SINGLE 3.0%、`LD_PKA` 2.9%。
- 手上的 TOTK NIR dump（`work/totknir/`）只有 14000 字节以上的 7 个，都不是热点。它们里 `load_ubo` 80–516 条，常量下标加常量偏移的占 50–255 条，全部来自动态 UBO（表 0）；`fs-5` 有 1057 次溢出。
- **UBO 搬进 FAU 先不做**：条数占比小（上面的 4.6%），最热的三个 shader 几乎没有 `LD_PKA`，`08eaafce` 的 FAU 已经用到 126 字；拷贝在顶点 / tiler 队列上做，`g2_bda_push_widen_dst` 的加宽会让那个队列在 TOTK 每帧约 200 个全局屏障上等片元，正好是已经占差距四成的无迭代器时段。要做的话先用 `tiles_ubo` 合成用例量出每条属性消息的周期数。
- `g2_bda_push_widen_dst` 只看全局开关 `PAN_G2_BDA_PUSH`，不看命令缓冲里有没有带预载字的 shader。TOTK 没有这样的 shader，加宽却照样生效。

### 2.58 2026-12-11 TOTK：`PAN_G2_BDA_PUSH` 的屏障加宽白等，改成只在建过 device address buffer 的设备上加宽（−6% 周期）；HSR 复测；热点 shader 单独对原厂

脚本 `work/lor-if104/chain-totk-sw.sh`，数据 `sgtotk/{s1d,s2d,s3d,swd,s1b,s2b,swb,s1f,s2f}-cnt.json`。exp110，412.8 MHz，DDR 锁最高档，只改属性；改了编译缓存键的开关先预热一轮。每帧，千。

| | 默认（4 轮） | `PAN_G2_BDA_PUSH=0`（3 轮） | `PANVK_G2_ZS_GUARD_FPK=3`（2 轮） |
|---|---:|---:|---:|
| 帧率 | 21.94 / 22.05 / 21.72 / 21.63 | 24.97 / 22.88 / 21.89 | 21.96 / 22.14 |
| `skipped` | 0 | 0 / 0 / 4 | 0 |
| `GPU_ACTIVE` | 13 491 / 13 580 / 14 098 / 13 839 | 12 771 / 12 247 / 12 731 | 14 004 / 13 066 |
| 无迭代器 | 3 830 / 3 834 / 3 950 / 3 947 | 3 452 / 3 027 / 3 102 | |
| `CSHWIF0_WAIT_BLOCKED` | 7 782 – 8 170 | 5 908 / 5 747 / 5 982 | |
| `MCU_ACTIVE` | 4 766 – 4 926 | 4 708 / 4 264 / 4 396 | |
| `ITER_FRAG_ACTIVE` | 7 613 – 7 992 | 7 322 / 7 235 / 7 558 | |
| 每千三角形 `GPU_ACTIVE` | 40.86 / 41.46 / 40.20 / 39.91 | 38.35 / 36.46 / 35.80 | |
| 线程 / quad | 0.744 – 0.746 | | 0.746 / 0.745 |

- **`PAN_G2_BDA_PUSH=0` 每帧少约 8.5% 周期**（无迭代器 −0.7 到 −0.8 M，`CSHWIF0_WAIT_BLOCKED` −2 M）。TOTK 没有一个 shader 带预载字（导出的 247 个模块里没有 `PhysicalStorageBufferAddresses`），这部分全是 `g2_bda_push_widen_dst` 的加宽：TOTK 每帧约 200 个只挡片元的屏障，加宽以后顶点 / tiler 队列也跟着等。帧率的变化比周期小（2–4%），因为帧时间里还有一段串行的 CPU。24.97 那一轮是带诊断的预热轮，周期数和另两轮一样，只是空闲少，原因没查。
- **`ZS_GUARD_FPK=3` 对 TOTK 没有影响**（线程 / quad 不变，周期在默认的范围里）。2.55 欠的 TOTK 检查补上了。
- 预热轮顺带导出了 157 个 TOTK 片元 shader 的 NIR（`sgtotk/nir/`）。主机重放出来的大小和平板上的二进制对不上（`replay_nir` 的输入和驱动里不完全一样），所以改成在驱动里直接导 SPIR-V 并记下对应的二进制哈希，见下。

**exp111（按特性位判断，对 TOTK 无效）。** `g2_bda_push_widen_dst` 先看设备：没有开 `bufferDeviceAddress` 特性、也没有加载过带预载字的 shader（`dev->g2_promo_seen`，`panvk_shader_upload` 里置位）就不加宽；`PANVK_G2_BDA_WIDEN_ALWAYS=1`（`debug.mesa.panvk.g2.bda.widen.always`）恢复成总是加宽。`chain111.sh`（数据 `sgtotk/{xw,x1,a1,x2,a2}-cnt.json`、`sg111/`）：

- 回归 36/36；`vulkan_bdawrite` 四个用例 200 帧全对，但 trace 文件没建出来，没拿到 `promoted=` 的计数，而且这个用例自己开了特性位，测不到新逻辑。
- TOTK（412.8 MHz）默认两轮 `GPU_ACTIVE` 13 713 / 13 511、`CSHWIF0_WAIT_BLOCKED` 7 962 / 7 806，总是加宽两轮 13 507 / 13 909、7 795 / 8 081：**没有差别**。TOTK 的 247 个模块里没有 `PhysicalStorageBufferAddresses`，但它开了特性位（开了不用），所以门控恒为真。
- LOR（979.2 MHz、DDR 锁定、带计数器）默认 59.99 / 59.99 fps、`GPU_ACTIVE` 15 814 / 15 738；总是加宽 57.57 / 59.98、16 431 / 15 731。两臂在 LOR 上走同一条路径，57.57 那轮（`CSHWIF0_WAIT_BLOCKED` 10 883，其余 61–78）是离群值。

**exp112 / exp113：改成看有没有建过带 `SHADER_DEVICE_ADDRESS` 用途的 buffer**（`dev->g2_bda_buffer_seen`，`panvk_CreateBuffer` 里置位；`g2_promo_seen` 留着兜底）。预载字读的地址只能来自这种 buffer，而 buffer 一定先于对它的写入和屏障建出来，所以这个条件没有“屏障录完才出现第一个 promo shader”的窗口。两个标志第一次置位时各打一行日志（`panvk g2: first ...`）。exp113 = exp112 加下面的 `PANVK_G2_HSR_PASS`，默认行为相同。`chain113.sh`（exp113，md5 `232752a9cfca7ae97c7378fc6907ee3e`；数据 `sgtotk/{xw,x1,a1,x2,a2,x3}-cnt.json`、`sg113/`）：

| TOTK 412.8 MHz，每帧，千 | 默认 x1 / x2 / x3 | 总是加宽 a1 / a2 |
|---|---:|---:|
| 帧率 | 22.35 / 22.54 / 22.79 | 21.64 / 21.54 |
| `GPU_ACTIVE` | 12 744 / 12 871 / 12 725 | 13 779 / 13 399 |
| 无迭代器 | 3 116 / 3 136 / 3 094 | 3 905 / 3 790 |
| `CSHWIF0_WAIT_BLOCKED` | 6 007 / 6 059 / 5 993 | 7 963 / 7 736 |
| `MCU_ACTIVE` | 4 415 / 4 437 / 4 386 | 4 854 / 4 720 |

- **TOTK 默认配置每帧少约 6% 周期，帧率 +4.5%**（22.56 对 21.59），`skipped` 0–1。TOTK 整轮没有打出 “first buffer with a device address”。
- `vulkan_bdawrite`（trace 文件先建好）：拷贝写入和 compute 写入各 200 帧全对，trace 里 `bdapush stage=4 ... promoted=3 words=12`，日志里两个标志都置位，即门控在用到预载字的程序里自己打开；`PAN_G2_BDA_PUSH=0` 对照 `promoted=0`、全对。回归 36/36。
- LOR（979.2 MHz、DDR 锁定）59.99 / 59.98 fps，`GPU_ACTIVE` 15 739（exp111 是 15 814 / 15 738），不变。LOR 的 `CSHWIF0_WAIT_BLOCKED` 各轮之间在 61–78 和一万多之间跳，是队列绑到哪个接口的差别，不是性能信号。
- dmesg 0，属性、DDR、GPU 频率、LOR 的库都已还原。

另加 `PANVK_G2_DUMP_SPV=1`（`debug.mesa.panvk.g2.dump.spv`，默认关）：`vk_spirv_to_nir` 把每个翻译的模块写到 `Download/panvk-spv/<stage>-<hash>.spv`，并把哈希放进 shader 名字；`panvk_compile_nir` 往 `Download/panvk-spv/map.txt` 追加一行“阶段、二进制哈希、字节数、模块名”，哈希和 `PANVK_G2_DUMP_BIN` / `PANVK_G2_FS_PROFILE` 打出来的是同一个。只有没命中管线缓存的模块会经过这里。

**命令流开关在 TOTK 上没有收益**（`chain-totk-ni.sh`，exp111，412.8 MHz，`sgtotk/{n1,nfd,nfi,nlw,n2,nall}-cnt.json`）：`GPU_ACTIVE` 默认 13 339 / 13 080；`PANVK_G2_FLUSH_DEDUP=1` 13 068；`PANVK_G2_FRAG_IMPLICIT_INV=1` 13 215；`PANVK_G2_LAZY_WAITS=1` 14 507（`MCU_ACTIVE` 6 285，默认 4 600–4 700）；三个都开 14 111。前两个在噪声里，`LAZY_WAITS` 变差。

**HSR 预处理复测**（`chain-totk-hsr.sh` exp111、`chain113.sh` exp113；每帧，千；原厂是 2.57 的 `a412v1`）

| | 关 | `HSR=1` | `HSR=1` 只开带颜色和深度的 pass | 只开带颜色、无深度的 pass | 只开纯深度 pass | 原厂 |
|---|---:|---:|---:|---:|---:|---:|
| `FRAG_PRIMITIVES_OUT_PRE_PASS` | 0 | 67 | 60 | 6 | 0 | 58 |
| `FRAG_QUADS_HSR_BUF_EZS_UPDATE` | 0 | 7 530 | 1 445 | 5 714 | 0 | 2 300 |
| `FRAG_QUADS_HSR_BUF_KILLED` | 0 | 180 | 173 | 5 | 0 | 178 |
| `FRAG_PRIMITIVES_HSR_CULLED` | 0 | 7 | 6 | 1 | 0 | 6 |
| `FRAG_WARPS_PRE_PASS` | 0 | 792 | 768 | 0 | 2 | 141 |
| `FRAG_MAIN_PASS_STALLED_BY_PRE_PASS` | 0 | 35 532 | 26 960 | 6 742 | 156 | 5 135 |
| `FRAG_SHADER_THREADS` | 17 887 | 17 577 | 16 805 | 17 271 | 17 895 | 15 748 |
| `GPU_ACTIVE` | 12 744 – 14 100 | 14 176 | 12 525 | 12 288 | 12 965 | 8 798 |

- `PANVK_G2_HSR_PASS`（`debug.mesa.panvk.g2.hsr.pass`，exp113，配合 `PANVK_G2_HSR`）：0 所有 pass；1 带颜色附件；2 带颜色和深度 / 模板；3 带颜色、无深度；4 纯深度。
- 我们开 HSR 以后剔除的量和原厂一样（约 6–7 千图元、18 万 quad），所以**原厂比我们少的约 165 万线程不是 HSR 剔掉的**，来源没查到。
- 多出来的预处理 quad 是无深度的全屏 pass（6 千图元 571 万 quad，什么也剔不掉）。只开带深度的 pass 以后图元数、剔除数和原厂对上，但预处理里跑 shader 的 warp 是 768 对 141，主通道被卡 2 696 万对 513 万核周期。猜想是带 discard 的 draw：我们让它们 `hsr_can_cull`、`HSR_UPDATE_LATE`，预处理就得先跑 shader；没验证。
- 各档的 `GPU_ACTIVE` 都在默认的波动范围里（按每千三角形算 36.0–37.1），HSR 现在是不赚不赔，保持默认关。原厂抓包（`work/lor-tex98/vcap87/vendor-small`）里单个全屏 pass 的 `FLAGS_0` 是 `0x17808`（四个 HSR 位全开），draw 的 `DCD2` 是 `0x0f001000`，和我们开 HSR 时一样；`DCD0` 原厂 `0x04811003`、我们 `0x0481100b`（Pixel Kill 原厂 FORCE_EARLY，我们 WEAK_EARLY）。

**热点 shader 单独对原厂**（`chain-fsrun-totk.sh`，`vulkan_fsrun`，979.2 MHz、DDR 锁定，1920×1120，uniform 全零、默认纹理；每 pass 耗时取 9 个 pass 减 1 个 pass 再除以 8，两轮；原厂代码从 `sgfs/cap-*` 的快照里数非零字）

| 二进制（模块） | 权重 | 每 pass µs 原厂 | 我们 | 指令字 原厂 | 我们 |
|---|---:|---:|---:|---:|---:|
| `3a73c962`（`475519b1`，SMAA 权重） | 19.8% | 439 / 445 | 460 / 410 | 336 | 661 |
| `7d5010c1`（`35e1a81a`） | 13.2% | 226 / 235 | 262 / 236 | 385 | 448 |
| `9160acde`（`4eee7720`） | 4.7% | 169 / 175 | 202 / 187 | 约 137 | 160 |

- 六个热点 shader 都对上了模块（`sgtotk/spv/map.txt`）。这三个只读 `gl_FragCoord`，能单独跑；输出哈希两边一致。耗时是原厂的 1.0–1.15 倍，**不是游戏里发射指令 1.5 倍的来源**。uniform 全零时走哪条路径不保证和游戏里一样，这个结论只对这组输入成立。
- `3a73c962` 的条数差一倍是因为我们把搜索循环展开了（`TEX_SINGLE` 63 对 35，`BRANCH` 77 对 25），默认纹理下每个像素都走重路径，耗时相同。
- 原厂把带 `RelaxedPrecision` 的 shader 编成 16 位双通道指令（`FADD.v2f16`、`FMUL.v2f16`、`FMA.v2f16`、`MKVEC.v2i16`）。TOTK 的 123 个片元模块里只有 3 个带这个标记（`35e1a81a` 是其中之一），不是主因。
- 另外三个（`eee75a23`、`1ae1c032`、`522a3d75`）在 `vulkan_fsrun` 里跑不了：它们用了工具不提供的 set 1 资源，原厂驱动下 GPU 在地址 0 缺页（dmesg 20 行，只影响测试进程），`522a3d75` 有 5 个颜色输出。**不要再用原厂驱动这样跑它们。**
- 下一步用 `PANVK_G2_SKIP_FS_HASH` 逐个丢掉热点 shader 的 draw，量它们在游戏里各占多少周期（`chain-totk-skip.sh`）。

### 2.59 2026-12-11 TOTK：逐个丢掉热点 shader 量游戏内开销；UBO 读是唯一差一个量级的消息

**跳过链**（`chain-totk-skip.sh`，exp113，412.8 MHz、DDR 锁定，`PANVK_G2_SKIP_FS_HASH` 每次丢一个二进制的 draw，画面不对；`sgtotk/k*-cnt.json`；每帧，千；首尾两次不丢的基线 `GPU_ACTIVE` 12 711 / 12 722、`ITER_FRAG_ACTIVE` 7 519 / 7 583、`EXEC_ISSUE_SLOT_ANY` 189 445 / 189 443，`skipped` 0–5）

| 丢掉 | 静态权重（2.57） | 片元迭代器 | 发射指令 | 每线程约执行 | 其它 |
|---|---:|---:|---:|---:|---|
| `3a73c962`（SMAA 权重，672 条） | 19.8% | −191（2.5%） | −6.8 M（3.6%） | 51 条 | 绝大多数像素走提前退出 |
| `7d5010c1`（448 条） | 13.2% | −388（5.1%） | −16.0 M（8.5%） | 119 条 | 纹理过滤 −3.5 M |
| `7a11f887`（432 条） | 12.7% | −309（4.1%） | −22.8 M（12.0%） | 170 条 | CVT −4.2 M |
| `06684f3b`（512 条） | 10.4% | −653（8.6%） | −31.3 M（16.5%） | 337 条 | `ATTR_ISSUE` −2.5 M |
| `08eaafce`（1136 条，5 个输出） | 5.8% | −677（9.0%） | −17.2 M（9.1%） | 741 条 | `LS_MEM_WRITE_FULL` 1 410 → 633 |
| `9160acde`（160 条） | 4.7% | 约 0 | −6.1 M（3.2%） | 45 条 | |
| `10f0b1bc` | 3.6% | 约 0 | −1.2 M | | |
| `18033fcb`（每帧 7 个 draw） | 3.1% | −268 | −24.3 M（12.8%） | | `ATTR_ISSUE` −3.6 M；丢它会露出后面的几何，三角形少 4 万 |
| `33e794fd`（2080 条，9 万样本） | 2.6% | −586（7.7%） | −8.1 M（4.3%） | 约 1400 条 | 每条指令占的时间是别人的 3 倍 |

- **没有哪一个 shader 占大头**：九个加起来是片元迭代器的 41%（3.1 M / 7.55 M），却占发射指令的 71%（134 M / 189 M）。2.57 的“静态权重”（指令条数 × 样本数）不能当开销用：`3a73c962` 排第一，实际只占 2.5%；`33e794fd` 排第九，实际占 7.7%。
- **片元迭代器时间大约一半不随 shader 指令走**：各 shader 每 M 发射指令对应 0.014–0.028 M 片元迭代器周期（`08eaafce` 0.039，`33e794fd` 0.072）。按 0.02 算，189 M 条指令是 3.8 M，剩下约 3.7 M 是每 tile / 每 pass 的固定工作（预载、写回等）。原厂 120 M 条按同样的价是 2.4 M，固定部分约 2.95 M。也就是差的 2.2 M 里约 1.4 M 来自多发射的 69 M 条指令，约 0.75 M 来自别处。
- `08eaafce` 一个 shader 占了我们 `LS_MEM_WRITE_FULL` 的一半多（78 万次，原厂整帧 25 万）：它用满 64 个寄存器，是溢出到 TLS。
- 2.58 单独对过原厂的三个（`3a73c962`、`7d5010c1`、`9160acde`）合计只占发射指令的 15%。占 55% 的五个（`7a11f887`、`06684f3b`、`08eaafce`、`18033fcb`、`33e794fd`）都读 UBO，还没有和原厂对过。

**UBO 读**（412.8 MHz，exp113 默认对原厂，每帧）：`ATTR_ISSUE` 13.4 M 对 1.26 M（10.6 倍），`LS_MEM_READ_SHORT` 13.5 M 对 1.93 M（7 倍），`LS_MEM_READ_FULL` 1.31 M 对 0.08 M。这是两边唯一差一个量级的消息数。TOTK 的 shader 全用动态 UBO（`load_ubo`，资源表 0），每次读是一条 `LD_PKA`（一条属性消息加一次 LS 读）；原厂把这些值放进 FAU。LOR 上同类改动（`PAN_G2_BDA_PUSH`，LS 读 59 → 23 M）是 −7.1%（2.28）。

### 2.60 2026-12-11 TOTK：`PAN_G2_UBO_PUSH`（UBO 读搬进 FAU）有 −4.7% 指令，但屏障加宽把它吃掉；`7a11f887` 对原厂代码

**实现**（`3b1b0df`，默认关）：`PAN_G2_UBO_PUSH` 位 0 片元、位 1 顶点。句柄和偏移都是常量的 32 位 `load_ubo` 改成 `load_push_constant`，和 `PAN_G2_BDA_PUSH` 共用 `fau.promo[]`：每个 draw 由命令流在 VT 队列上把字从绑定的 buffer 拷进 FAU（`g2_promo_run_src()` 在录制时解出地址；动态 UBO 用 `dyn_bufs[].dev_addr` 加动态偏移，普通 UBO 读 set 的主机副本；范围之外补零）。带提升字的 shader 每个 draw 都重发 FAU，所以换 set 或动态偏移不会读到旧值。

**exp115**（`chain115.sh`、`chain117.sh`；回归默认和 `=3` 都是 36/36，dmesg 0；TOTK 412.8 MHz、DDR 锁定，每帧，千）

| | 默认 x1 / x2 | `UBO_PUSH=1` u1 / u2 | 加 `BDA_WIDEN_NEVER=1`（只测量）n1 / n2 |
|---|---:|---:|---:|
| fps | 22.97 / 23.11 | 22.43 / 21.48 | 23.02 / 23.50 |
| `GPU_ACTIVE` | 12 105 / 11 881 | 13 099 / 13 124 | 12 573 / 12 370 |
| `FRAG_SHADER_THREADS` | 16 625 / 16 303 | 16 912 / 16 844 | 17 758 / 17 417 |
| `GPU_ACTIVE` / 线程 | 0.728 / 0.729 | 0.775 / 0.779 | 0.708 / 0.710 |
| `EXEC_ISSUE_SLOT_ANY` / 线程 | 10.80 / 10.81 | 10.28 / 10.33 | 10.28 / 10.30 |
| `ATTR_ISSUE` | 12 572 / 12 371 | 5 485 / 5 648 | 5 845 / 5 725 |
| `LS_MEM_READ_SHORT` | 12 659 / 12 458 | 5 568 / 5 739 | 5 934 / 5 814 |
| `CSHWIF0_WAIT_BLOCKED` | 5 683 / 5 593 | 7 419 / 7 443 | 5 869 / 5 759 |
| `MCU_ACTIVE` | 4 238 / 4 142 | 4 709 / 4 697 | 4 462 / 4 425 |

- 提升统计（156 个片元 shader）：`load_ubo` 3264 个，常量句柄和偏移的 1998 个，提升 1200 个、2739 个字（其余受 FAU 余量限制）。属性消息和 LS 读少了 55%，每线程发射指令 −4.7%。
- **不加宽时每线程 `GPU_ACTIVE` −2.6%；带加宽 +6.5%**（VT 等 FRAG 从每秒 1456 次到 3788 次）。标题画面每帧线程数会差 ±4%，所以按线程归一。
- **加宽省不掉**（`bufwstat`、`chain116.sh` 的 dispatch 行）：每帧够条件加宽的屏障约 209 个；compute dispatch 约 51 次，其中约 30 次是 `vk_meta` 的 buffer copy（同一个 shader `7721496d`，4 / 8 / 12 组 × 64），也就是游戏每帧用 `CmdCopyBuffer` 上传约 30 次 uniform，其余约 20 个是各跑一次的 compute shader；带内存写的 draw 约 42 个。UBO 是 GPU 拷出来的，VT 上的预载必须等 compute 队列，而 compute 队列每帧又等 FRAG 83 次，等于把 VT 串到了 FRAG 后面。
- 截图：u2（`UBO_PUSH=1` 带加宽）那张背景全黑、只剩标题和菜单。`chain117.sh` 重跑五张（带加宽两张、只加宽、默认、不加宽各一张）背景都在，**没有复现，原因未定**：偶发读到旧 FAU 也会是这个样子。`UBO_PUSH` 要默认开之前必须先查清。
- `PANVK_G2_BDA_WIDEN_TRACK`（只在源队列记过写操作之后才加宽）写了、默认关、没验证：按上面的数，写操作每帧约 93 次，最多省一半加宽，抵不掉。**结论：`PAN_G2_UBO_PUSH` 保持关**。要拿到这 2.6–4.7%，得让小的 buffer copy 不经过 compute 队列，或者把片元的预载放到 FRAG 队列上做（增量渲染时 FAU 还没填的问题要先解决）。

**`7a11f887`（模块 `eee75a23`，占游戏内发射指令 12%）单独对原厂**（`chain116.sh`、`chain118.sh`，`vulkan_fsrun` 新加 `FSRUN_DYN_UBO` / `FSRUN_UBO_RANGE`，1920×1120，uniform 用浮点图案，979.2 MHz、DDR 锁定；每 pass µs 取 9 个 pass 的最小值除以 9，两轮；输出哈希各配置一致，但零 uniform 和图案 uniform 的哈希也一样，画面是常数，不能当正确性验证）

| 配置 | 指令条数 | 每 pass µs |
|---|---:|---:|
| 原厂 | 264 | 369 / 377 |
| 默认 | 396 | 614 / 624 |
| `PAN_G2_UNIFORM_IF=0`（16、32 结果相同） | 338 | 501 / 512 |
| `PAN_G2_ISEL=511`（加 `FCLAMP`） | 394 | 621 / 618 |
| `PAN_G2_ISEL=131071`（全部位） | 382 | 604 / 603 |
| `UNIFORM_IF=0` 加 `ISEL=131071` | 324 | 496 / 495 |
| `PAN_G2_HOIST=1` | 396 | 628 / 623 |
| `UNIFORM_IF=0` 加 `UBO_PUSH=1` | 318 | 455 / 458 |
| 三个都开 | 316 | 453 / 452 |

- 这个 shader 是 12 次 `texelFetch` 的滤波，每次取样前有一个 `if (uniform 标志) 坐标 = uint(float(坐标 + 0.5) * 比例)`。`PAN_G2_UNIFORM_IF=8` 把这 12 个条件相同的 if 都留成了分支：25 个 `BRANCHZ`、36 个 `MOV`，换算做了 24 份（`U32_TO_F32` 28、`F32_TO_U32` 26）。原厂全拍平成 `CSEL`，换算合并成 8 份，整个 shader 只有 1 个分支。
- 原厂代码（`sgfs2/run-eee75a23/kick-6-map-13.bin`，264 字）里没有一条 UBO 读，34 个 uniform 字全在 FAU；`(x + 0.5) * s` 写成 `FMA x, s, 0.5s`，`0.5s` 是预先算好的 FAU 字；有 20 条我们的 `isa-v15.xml` 解不出的三源指令（操作码 `0x1f8`，出现在 min / max 的位置）。
- 原厂的 `vulkan_fsrun` 快照要带 draw 才有片元代码（`FSRUN_COMPILE_ONLY=1` 抓不到），现成的 `v15_disasm.py` 目录模式遇到解不出的字会把 shader 切断，要按非零字段落找。

### 2.61 2026-12-12 TOTK：原厂消掉了 shader 自带的 `x * w * (1/w)` 和展开的三输入逻辑；`PAN_G2_FOLD_FRAG_W`、`PAN_G2_LUT3` 默认开；`UNIFORM_IF` 阈值、三输入 min/max、不发 `ATEST`

脚本和数据在 `work/lor-if104/`（`chain119.sh`–`chain126.sh`、`replay-*.sh`、`sgtotk/c119`、`c124`、`c125`、`c126`、`sgfs3`、`sgfs5`、`dis/`）。构建：exp118（min/max3、`NO_ATEST`）、exp119（加两个新 pass，默认关）、exp120（两个新 pass 默认开）。

**其余四个热点模块对原厂**（`chain120.sh`，exp115，`vulkan_fsrun.img`；原厂代码用 `va_v15_isa` 解）：

| 模块 | 我们（默认）| 原厂 | 备注 |
|---|---|---|---|
| `5f0fa05c` | 148 | 81 | 输出与原厂逐位相同 |
| `1ae1c032` | 463 | 284 | fsrun 下原厂输出是常数（我们与 lavapipe 一致），见下 |
| `522a3d75` | 1172 | 643 | 同上 |
| `c4c0d3cf` | 2017 | 1184 | 同上 |

**逐条对 `5f0fa05c` 找到两处**：

- **`(x * gl_FragCoord.w) * (1.0 / gl_FragCoord.w)`**。Switch 重编译出来的片元 shader 对每个 varying 分量都这样写（SPIR-V 里就是：`OpFMul attr, FragCoord.w` 再乘 `OpFDiv 1.0, FragCoord.w`）。我们照做：每个分量两条 FMA，外加一条 `FRCP` 和一次 `LD_VAR_SPECIAL frag_w`；原厂代码里完全没有，纹理坐标直接用 `VAR_TEX_SINGLE`。
- **三输入逻辑写成积之和**。`a | b | c` 在 SPIR-V 里是 7 个 AND 项用 OR 连起来（Switch 的 LOP3 按真值表展开），我们 16 条 `LSHIFT_AND / LSHIFT_OR / MUX`，原厂几条 `OR`。

**实现**（`d708542` 加默认值提交，`pan_nir_lower_var_special.c`、`pan_nir_g2_lut3.c`，都进编译器缓存 key，只对 v15）：

- `PAN_G2_FOLD_FRAG_W`（`debug.mesa.pan.g2.fold.frag.w`，**默认 1**）：`(x*w)*(1/w)`、`(x*(1/w))*w`、`(x*w)/w` 折成 `x`，`w` 必须是 `gl_FragCoord.w`（`load_frag_coord_w`、`load_frag_coord.w`、`load_var_special_pan` 的 FRAG_W），带 exact 标记的指令不动。在 `bifrost_postprocess_nir`（`pan_nir_lower_var_special_pan` 之后）和 `pan_shader_compile` 开头各跑一次，后一处让回放的 dump 也生效。对光栅化出来的片元 `w` 有限且非零，差别只在舍入。
- `PAN_G2_LUT3`（`debug.mesa.pan.g2.lut3`，**默认 1**）：以 `iand / ior / ixor / inot / bitfield_select` 为内部结点、至多三个叶子的表达式，用 0xF0 / 0xCC / 0xAA 代入求出 8 位真值表，按预先搜好的 256 项最短表达式重建；只有比会死掉的指令数少才替换。非 0 / ~0 的常量先当叶子，超过三个叶子时改成“带这种常量的运算整体当叶子”（`x & 0xfc` 算一个输入）。逐位恒等，对任何输入都精确。
- 构建脚本只带 `git diff HEAD`：新文件要先 `git add -N`，否则 WSL 那边 meson 找不到。

**离线回放**（`replay-fw.sh`、`replay-lor.sh`）：

| 语料 | 折叠 | 逻辑重建 | 两项 |
|---|---|---|---|
| TOTK 157 个片元 shader（67 918 条）| 115 个命中，−3.52%，FMA −7.9% | 13 个命中，−0.34%，CVT −0.73%，没有变长的 | −3.84% |
| LOR 4579 个片元变体（2 751 128 条）| — | — | 3 个命中，−6 条，没有变长的 |

`5f0fa05c`（回放里是 fs-90）155 → 112；命中折叠的 shader 中位数 −12.7%，最多 −34%。回放里另有 3 个 LOR 小 shader 在默认配置下就失败（`fs-195/310/379`），与这次改动无关。

**上机**（`chain124.sh`，exp119）：

- 用例 `fsrun_fragw`（24 → 13 条）、`fsrun_lut3`（71 → 39 条）图像不变，且与原厂逐位相同；四个热点模块和 `eee75a23` 的图像在各档下都不变。指令数：`5f0fa05c` 148 → 105，`1ae1c032` 463 → 438，`522a3d75` 1172 → 1157，`c4c0d3cf` 2017 → 1882，`eee75a23` 384 → 378。
- `regress` 默认、三项全开（折叠、逻辑、`NO_ATEST=1`）都是 36/36，dmesg 0。
- TOTK 标题场景 412.8 MHz、DDR 锁最高档，各自预热，`skipped` 0–1。标题场景每次运行的 quad 数差 ±3%，所以按每 quad 比：

  | 每 quad | x1 / x2（默认）| f1 / f2（折叠）| l1 / l2（加逻辑）| a1 / a2（再加 `NO_ATEST=1`）| 原厂 |
  |---|---|---|---|---|---|
  | fps | 22.42 / 22.81 | 23.23 / 23.07 | 22.73 / 22.97 | 23.01 / 23.00 | 27.7 |
  | `GPU_ACTIVE` | 0.5402 / 0.5382 | 0.5275 / 0.5273 | 0.5328 / 0.5287 | 0.5307 / 0.5336 | 0.349 |
  | 指令发射 | 8.02 / 8.00 | 7.66 / 7.66 | 7.66 / 7.61 | 7.58 / 7.59 | 4.77 |
  | FMA | 1.473 / 1.469 | 1.349 / 1.349 | 1.362 / 1.353 | 1.359 / 1.354 | 1.134 |
  | CVT | 1.329 / 1.326 | 1.320 / 1.320 | 1.299 / 1.293 | 1.272 / 1.273 | 0.545 |
  | SFU | 0.114 / 0.114 | 0.102 / 0.102 | 0.103 / 0.102 | 0.102 / 0.103 | — |

  折叠：`GPU_ACTIVE` −2.2%，指令 −4.4%，FMA −8.3%，SFU −11%。逻辑重建：CVT −2%，时间在噪声内。`NO_ATEST=1`：指令再 −1%，时间看不出；统计 `noatest=4189–4774/a2c0/late0`（每秒 draw 数里约 65% 的 shader 没有 ATEST，没有 alpha-to-coverage 开着或 late ZS 的）。
- `5f0fa05c` 单跑计时各档都是 1640–1650 µs（原厂 1598），这个 shader 的耗时不在指令上。
- **默认开之后**（exp120，`chain126.sh`）：两个用例默认 13 / 39 条、关掉 24 / 71 条，图像相同。LOR `u11_0_scrw`（979.2 MHz、DDR 锁定）默认对两项都关：每帧 `GPU_ACTIVE` 15 712 / 15 828 对 15 728 / 15 775，`EXEC_ISSUE_SLOT_ANY` 439.1 / 439.4 M 对 438.5 / 439.0 M，59.99 / 60.00 对 59.98 / 59.98 fps，没有差别（LOR 的 shader 不命中）。
- **截图的明暗大体随时间走**（`chain125.sh`）：默认和开关各两次、每 8 秒截一张，左上墙面亮度随时间 13 → 36 → 40 → 42 → 27 → 59 → 32 → 42 → 24 → 60，开关下 11 → 35 → 37 → 42 → 24 → 54 → 34 → 43 → 29 → 60。`chain124` 里同一配置的两张也差一倍，还有一张接近全黑，所以单张截图不能当证据。但有三个时刻两组之间差 4–7，比同组两次的差大：约 52 秒 27.9 / 27.0 对 24.0 / 21.5，约 63 秒 59.4 / 59.2 对 53.9 / 51.5，约 97 秒 24.6 / 24.2 对 28.8 / 28.2。可能是开关那组帧率高 1–3%、动画按帧推进造成的相位差，**没有证实**（`chain127.sh` 在 44–74 秒每 2 秒截一张来区分平移和变形）。正确性的依据是 fsrun 的模块图像、用例和 `regress`，不是这些截图。2.60 的 u2 黑底多半也是时间造成的。

**`PAN_G2_UNIFORM_IF` 阈值**（`chain119.sh`，exp115）：TOTK 每线程 `GPU_ACTIVE` 默认（8）0.719 / 0.721，16 是 0.715 / 0.716（−0.6%），0 是 0.709 / 0.704（−1.6%）；指令 −2.2% / −3.0%。LOR `u11_0_scrw` 8 对 16：每帧 `GPU_ACTIVE` 15.75 M 对 15.69 / 15.70 M，没有差别（`ld1` 的计数文件是坏的，只有一轮基线）。默认值没动。同一条链的 `barrier.skip=1`（只测量）：25.06 fps，每线程 `GPU_ACTIVE` 0.581（−19%），这是跨队列等待的上限。

**三输入 min / max**（`PAN_G2_ISEL` 位 17，默认关）：v15 的 `dst32_operands3cmp` 类（opcode1 = 3）里 opcode2 = 1 是 `FCLAMP`，0 是 min3，3 是 max3。`fsrun_minmax3` 上位 17 图像不变、157 → 147 条，位 18（交换两个操作码）图像改变，映射是对的。TOTK 回放 −0.21%，没上游戏量。这个用例和 `tiles_clamp` 的默认图像与原厂不同（含 NaN 的 min/max 和超越函数），不是这次引入的。

**不发 `ATEST`**（`PAN_G2_NO_ATEST`，默认关）：位 0 无 discard 的 shader 不发，位 1 有 discard 的也不发，位 2 只在管线状态确定 alpha-to-coverage 关且非动态时生效，位 3 有 discard 的把 `ATEST` 提到最后一个 discard 之后。原厂旧抓包 23 个片元 shader 里 22 个没有 `ATEST`。用例图像在 1 / 3 / 9 下都不变。TOTK 上没有可测的时间收益，先不开。

**纹理探针**（`chain122.sh`，`fsrun_tx_*.frag`，乱序坐标）：2D、gather、2D 数组、阴影比较、`textureSize` 两个驱动图像逐位相同、耗时相同；cube 有 18–19 个像素差 1 个 half 的最低位。

**fsrun 下三个模块与原厂输出不同：我们是对的**（`lvp-mod.sh`：主机上用同一个 `vulkan_fsrun.c`、同样的 SPIR-V、顶点 shader 和 UBO 图案跑 lavapipe，256×256）。`1ae1c032`、`522a3d75`、`c4c0d3cf` 我们与 lavapipe 只差舍入（平均 1–4e-4，`1ae1c032` 个别像素最多 0.024），原厂是整屏常数、与 lavapipe 平均差 0.02–0.32。`5f0fa05c` 三边都是全 0（不能当证据）。纹理探针 2D / 数组 / cube 上我们和原厂与 lavapipe 的差相同（最低位）。所以原厂在这个测试里没读到 fsrun 给的 UBO 或 varying（原因没查，是测试程序和原厂驱动之间的事），2.58–2.61 里这三个模块的原厂 fsrun 计时不能用；`1ae1c032` 我们每遍 11–12 ms 正好是乱序采 1920×1120×4 数组纹理的耗时（探针里两边都是 11.6 ms）。

### 2.62 2026-12-12 TOTK 差距按时段拆开；屏障等待按对量；`PAN_G2_UBO_SPEC`；跨队列等待改用共享 scoreboard（`PANVK_G2_BARRIER_SB`）

脚本和数据在 `work/lor-if104/`（`chain127.sh`–`chain130.sh`、`sbprobe.sh`、`perquad.py`、`replay-spec.sh`、`sgtotk/c127`、`c129`、`c130`）。构建：exp120（= `b98aa39`）、exp121（加 `UBO_SPEC`）、exp126（加 `BARRIER_SB`）。

**TOTK 差距按互不重叠的时段拆**（`chain127.sh`，exp120 默认 x1 对原厂 v1，412.8 MHz、DDR 锁定，每 quad；`perquad.py` 直接出这张表）：

| 每 quad | 我们 | 原厂 | 占差距 |
|---|---:|---:|---:|
| `GPU_ACTIVE` | 0.535 | 0.349 | 0.186 |
| `ITER_FRAG_ACTIVE` | 0.312 | 0.213 | 53% |
| 没有迭代器在跑（`GPU_ACTIVE − GPU_ITER_ACTIVE`） | 0.135 | 0.076 | 32% |
| `ITER_TILER_ACTIVE` | 0.075 | 0.047 | 15% |
| 迭代器重叠 | 0.028 | 0.035 | 原厂不靠重叠 |
| `MCU_ACTIVE` | 0.190 | 0.094 | |
| `CSHWIF0_WAIT_BLOCKED` | 0.246 | 0.011 | |

原厂四路 CSHWIF 各开 0.26–0.285，我们三路（0.30 / 0.05 / 0.08）。

**屏障等待按对去掉**（`PANVK_G2_BARRIER_SKIP_PAIRS`，不安全、只测量；每 quad `GPU_ACTIVE` / 无迭代器 / `MCU_ACTIVE`）：

| 配置 | fps | `GPU_ACTIVE` | 无迭代器 | MCU |
|---|---:|---:|---:|---:|
| 默认 x1 / x2 | 23.37 / 22.93 | 0.5352 / 0.5335 | 0.1349 / 0.1340 | 0.190 / 0.189 |
| 全部去掉（`BARRIER_SKIP=1`） | 25.32 | 0.4234 | 0.0833 | 0.120 |
| VT←FRAG（位 1） | 23.95 | 0.5049 | 0.1238 | 0.176 |
| VT←计算（位 2） | 23.35 | 0.5244 | 0.1269 | 0.183 |
| FRAG←VT（位 3） | 23.30 | 0.5308 | 0.1332 | 0.188 |
| FRAG←计算（位 5） | 23.66 | 0.5234 | 0.1256 | 0.181 |
| 计算←VT（位 6） | 23.31 | 0.5279 | 0.1292 | 0.177 |
| 计算←FRAG（位 7） | 23.92 | 0.5177 | 0.1251 | 0.181 |

- 没有哪一对占大头。每次 `SYNC_WAIT` / `SYNC_ADD` 固件都要把队列从硬件接口上摘下来再挂回去，代价按次数算。
- 全部去掉时迭代器重叠升到 0.132，那是不安全的并行，不是目标。能追的是无迭代器时间：0.135 → 0.083，约占 `GPU_ACTIVE` 的 10%。
- **LOR 上同样的上限**（`chain129.sh`，exp121，979.2 MHz、DDR 锁定，每帧 M）：默认 ld1 / ld2 15.76 / 15.73，`BARRIER_SKIP=1` lb1 / lb2 15.24 / 15.26（−3.2%）；无迭代器时间 1.38 → 0.92（原厂 0.86），`MCU_ACTIVE` 1.91 → 1.45（原厂 0.82）。也就是 LOR 的无迭代器差距几乎全是屏障等待；去掉以后是原厂的 1.062 倍。
- **屏障加宽在 LOR 没有可测代价**（`chain127.sh`，`BDA_WIDEN_NEVER`，每帧 K）：nd1 / nd2 15 705 / 15 720，nn1 / nn2 15 756 / 15 754。所以“把 FAU 预载搬到 FRAG 队列”这条线可以放下（TOTK 上限 2.6%）。

**原厂怎么排队列**（`work/vendor-snap/totkb-vendor-decoded.txt`，合成用例的抓包，6 个队列）：整份抓包没有一条 `SYNC_WAIT`，每个 ring 结尾一条 `SYNC_ADD32.error_propagate.system.defer_indirect`。跨队列顺序全走共享 scoreboard，每个有序对一个 entry：entry 1 是 VT→FRAG（每个 pass VT 上 3 条 `SHARED_SB_INC.defer_indirect`，FRAG 上 3 条 `SHARED_SB_DEC`），entry 2–6 是其余队列对；源一侧 `SHARED_SB_INC.defer_immediate #0xfffc, #entry`（挂在 slot 2–15 上，源队列自己不停），等待一侧 `SHARED_SB_DEC #entry`。同一个 entry 上最多见到 3 个未取的 INC。

**`PAN_G2_UBO_SPEC`**（`d1595bd`，默认 0；`debug.mesa.pan.g2.ubo.spec`，进编译器 key）：`nir_opt_peephole_select` 不拍平 `if (c) v = load_ubo(常量, 常量)`，因为 `load_ubo` 没有 `ACCESS_CAN_SPECULATE`。开关在 `bi_optimize_nir` 里先给这类读打上标记。位 0 片元、位 1 其它阶段、位 2 只标 shader 里读了不止一处的字。

- **越界安全是测出来的**：`fixtures/fsrun_uboob.frag` 把描述符 range 缩到 64 字节再读第 640 字节（`FSRUN_UBO_RANGE=64`），我们和原厂的图一致、与完整 range 的图不同，dmesg 无 fault，说明 `LD_PKA` 按描述符大小截断。lavapipe 在这个用例上不截断，不能当参照。
- `fixtures/fsrun_ubospec.frag` 46 → 32 条，图与原厂一致。回归带 `=3` 36/36。
- 离线回放 TOTK 157 个：`=1` 指令 −0.38%、CVT −1.86%，33 个变小、2 个变大（`fs-82` 4841 → 5289，溢出 1057 → 1317）；`=5` 指令 −0.59%、CVT −1.35%，`fs-82` 5014。LOR 4579 个 −0.01%。
- 模块五遍叠画计时（979.2 MHz）：`c4c0d3cf` 1882 → 1840 条，−4%；`522a3d75` 1157 → 1151 条，+2–3%。
- **游戏里变差**（`chain129.sh`，TOTK 每 quad，d1 / d2 默认对 s1 / s2 `=1`）：`GPU_ACTIVE` 0.5266 / 0.5321 对 0.5365 / 0.5365（+1.3%），`ATTR_ISSUE` 0.554 / 0.561 对 0.596 / 0.599（+7%），`EXEC_INSTR_CVT` 不变。拍平以后原来被分支跳过的 UBO 读每个片元都执行。LOR 同样：`ATTR_ISSUE` 13.8 → 15.2 M，`GPU_ACTIVE` 15.74 → 15.78 M。**结论：保持 0。** 这条路不解释 `LD_PKA` 多出来的部分；重复读要靠提升到公共支配块，或者搬进 FAU（2.60）。

**截图序列**（`chain127.sh`，默认对折叠 / 逻辑关，45–70 s 每 2 s 一张，裁掉右 15% 后的平均亮度）：50 s 落在淡入上（24.7 对 12.8），其余各点差 1–4（59 s 55.5 对 54.1，64 s 57.7 对 56.4）。每档只有一轮，按墙上时间对齐，只能说**与相位差一致**，不算已验证画面一致。要证实得按帧号对齐。

**`PANVK_G2_BARRIER_SB`**（`f9f3954`，`debug.mesa.panvk.g2.barrier.sb`）：屏障的跨队列等待照原厂的办法改走共享 scoreboard。

- **做法**：每个有序队列对一个 entry（`2 + src*2 + (dst > src ? dst-1 : dst)`，即 2–7；entry 1 仍是 tiling 的 VT→FRAG）。源队列在发信号的位置 `SHARED_SB_INC`，等待方 `SHARED_SB_DEC`，不再读写子队列的 sync object。相对同步点照常计数，所有“等某子队列 sync object”的地方（`emit_barrier_insert_waits`、`g2_flush_lazy_waits`、`g2_quiet_emit_extra`、`wait_finish_tiling` 的非 tiler 路径）先走 `g2_sbw_wait()`。
- **没有令牌可取的等待**（`QUIET_SKIP` 等旧同步点的那种）在源队列当前位置现放一个，挂在全部迭代器 slot 上。
- **选项值 N 是一个 entry 里最多留几个未取的令牌**（原厂抓包里见过 3 个）。等待方把等待推迟了的时候，源队列再放之前先让它把旧的取掉。条件屏障（`finish_queries`）里的等待改成无条件发。每个命令缓冲结束时 `g2_sbw_drain()` 把各 entry 清空；`g2_sbw` 状态和 `relative_sync_point` 在 `flush_sync_points()` 同一处清零，所以 `CmdExecuteCommands` 前后不会拿旧值跳过等待。
- **固件的一条限制**（exp125，`sbprobe.sh`）：立即模式的 `SHARED_SB_INC` 掩码为 0 是 `FATAL_CS_INVALID_INSTRUCTION`（`EXCEPTION_DATA` 0x1e 就是这条指令的操作码）；掩码 1、4、0xfffc 都通过，entry 0、6、7 都通过。没有可挂 slot 的令牌挂在 LS slot 上。调试旋钮 `PANVK_G2_BARRIER_SB_MASK`（给每个令牌的掩码再并上这些 slot）、`PANVK_G2_BARRIER_SB_E7`（compute→FRAG 换用的 entry）留着。
- **统计**：`sbwstat per_s token= dec= ondemand= covered= cap= over= block= end= e7=`。`block`（INC 或 DEC 录进了条件块）和 `over`（超过 N 又取不掉）必须是 0，`token` 应等于 `dec`。

**exp126 验证**（`chain130.sh`，开关用属性打开）：

- `vulkan_tiles`（1920×1308、9 pass）、`vulkan_bdawrite` compute 路径 4000 帧：token = dec，`block` / `over` 0，`e7` 每秒 740（compute→FRAG 的 entry 实际跑到），无坏帧。回归带 `=3`、`=1`、`=8` 都是 36 / 36。
- TOTK 带诊断一轮：每秒 4250 个 pass、6100 个屏障，令牌 8900 个（现放的 1150 个，上限触发 385 次），`block` / `over` 0。
- **TOTK**（412.8 MHz、DDR 锁定，每 quad，d = 默认，b = `=3`，ps = 2.62 上表的全部去掉，v1 = 原厂）：

  | 每 quad | d1 / d2 | b1 / b2 | ps | v1 |
  |---|---:|---:|---:|---:|
  | fps | 22.76 / 22.99 | 23.50 / 23.84 | 25.32 | 27.7 |
  | `GPU_ACTIVE` | 0.5288 / 0.5320 | 0.4934 / 0.4859 | 0.4234 | 0.3494 |
  | 无迭代器 | 0.1332 / 0.1349 | 0.0943 / 0.0920 | 0.0833 | 0.0762 |
  | `ITER_FRAG_ACTIVE` | 0.3084 / 0.3093 | 0.3112 / 0.3070 | 0.3165 | 0.2125 |
  | 迭代器重叠 | 0.0265 / 0.0270 | 0.0278 / 0.0274 | 0.1321 | 0.0347 |
  | `MCU_ACTIVE` | 0.1880 / 0.1895 | 0.1136 / 0.1111 | 0.1200 | 0.0945 |

  `GPU_ACTIVE` −7.7%，无迭代器时间 −31%，`MCU_ACTIVE` −41%。迭代器重叠没变，说明等待照常生效；省下的是固件摘挂队列的时间。
- **LOR**（979.2 MHz、DDR 锁定，每帧 M）：

  | 每帧 M | ld1 / ld2 | lb1 / lb2 | `BARRIER_SKIP=1` | 原厂 |
  |---|---:|---:|---:|---:|
  | `GPU_ACTIVE` | 15.73 / 15.76 | 15.31 / 15.26 | 15.25 | 14.36 |
  | 无迭代器 | 1.383 / 1.388 | 0.863 / 0.877 | 0.908 | 0.86 |
  | `ITER_FRAG_ACTIVE` | 13.85 / 13.87 | 13.91 / 13.84 | 13.84 | 12.87 |
  | `MCU_ACTIVE` | 1.94 / 1.94 | 1.12 / 1.15 | 1.44 | 0.82 |

  `GPU_ACTIVE` −2.9%，到了全部去掉等待的水平；无迭代器时间与原厂持平。LOR 剩下的差距（1.065 倍）都在片元迭代器里。`CSHWIF0_WAIT_BLOCKED` 在同一配置的两轮之间能差 13.6 M 对 0.08 M（看片元队列落在哪一路 HWIF），不要拿它归因。
- 步骤 2 的每 pass 计时没有记下来（脚本把那一行截断了）。dmesg 只能回看约 13 分钟，`chain130.sh` 的判据也没有包含 `CS FATAL`；各用例自己的结果（PASS、无坏帧、fps 正常）是这一轮没有 fault 的依据。`chain131.sh` 起把 `CS FATAL` 加进判据并缩短检查间隔。

**默认值：`PANVK_G2_BARRIER_SB` 3、`PANVK_G2_IRD` 27**（exp127 只改前者，exp128 两个都改；`chain131.sh`、`chain132.sh`）

- **`IRD` 位 4 现在有收益**。它让有等待者的屏障也不排空片元队列，信号挂在片元迭代器上异步发。2.11 用推迟的 `SYNC_ADD` 发信号，固件时间和省下的排空差不多（LOR 无变化，TOTK −3%）；信号换成令牌以后这份代价没了。
- **exp127，TOTK 每 quad**（d = `barrier.sb=0`，b = 不设属性，i = 加 `ird=27`，p = 加 `PAN_G2_UBO_PUSH=1`）：

  | 每 quad | d1 / d2 | b1 / b2 | i1 / i2 | p1 / p2 |
  |---|---:|---:|---:|---:|
  | fps | 23.21 / 23.41 | 24.46 / 23.64 | 24.12 / 24.53 | 22.96 / 23.88 |
  | `GPU_ACTIVE` | 0.5317 / 0.5294 | 0.4870 / 0.4875 | 0.4862 / 0.4858 | 0.5015 / 0.5000 |
  | 无迭代器 | 0.1327 / 0.1321 | 0.0913 / 0.0906 | 0.0910 / 0.0897 | 0.1052 / 0.1033 |
  | `ITER_FRAG_ACTIVE` | 0.3109 / 0.3096 | 0.3085 / 0.3092 | 0.3085 / 0.3087 | 0.3056 / 0.3056 |
  | `MCU_ACTIVE` | 0.1877 / 0.1869 | 0.1104 / 0.1096 | 0.1094 / 0.1084 | 0.1199 / 0.1180 |
  | `ATTR_ISSUE` | 0.557 / 0.554 | 0.556 / 0.559 | 0.550 / 0.554 | 0.247 / 0.245 |

  默认开复现了 exp126 的结果（−8.2%）。`ird=27` 在 TOTK 持平（片元队列排空每秒 1980 → 930 次，但时间不变），不再是 −3%。**`UBO_PUSH=1` 仍然更差**（+2.8%）：属性消息少了 56%、片元迭代器 −1%、tiler −7%，但加宽多出来的等待让无迭代器时间多 0.013、迭代器重叠从 0.027 掉到 0.019。保持 0。
- **exp127，LOR 每帧 M**（ld = `barrier.sb=0`，lb = 不设属性，li = 加 `ird=27`；lb2 的计数器文件是空的）：

  | 每帧 M | ld1 / ld2 | lb1 | li1 / li2 | 原厂 |
  |---|---:|---:|---:|---:|
  | `GPU_ACTIVE` | 15.73 / 15.72 | 15.25 | 14.53 / 14.58 | 14.36 |
  | 无迭代器 | 1.371 / 1.385 | 0.881 | 0.531 / 0.537 | 0.86 |
  | `ITER_FRAG_ACTIVE` | 13.87 / 13.83 | 13.83 | 13.51 / 13.56 | 12.87 |
  | `MCU_ACTIVE` | 1.90 / 1.93 | 1.15 | 1.04 / 1.04 | 0.82 |
  | 三路 `CSHWIFn_ENABLED` | 0.08 / 3.3 / 13.9 | 14.9 / 14.5 / 14.1 | 14.2 / 13.8 / 13.5 | 四路各 13–13.8 |

  两项一起 −7.5%，**LOR 每帧 14.55 M，原厂 14.36 M（1.013 倍）**。三路 HWIF 现在都常开，和原厂的用法一样；`ird=27` 让片元那一路的 `WAIT_BLOCKED` 从 13.6 M 降到 1.6 M。片元中断时间没有变（2.11 担心的那一项）。带 `ird=27` 的每一轮系统调频器给 `gpufreq_top` 的标称值都是 854 MHz（其余轮 979），核心锁在 979.2。计数器不在 854 MHz 的时钟上：这几轮 `GPU_ACTIVE` 每秒 14.58 M × 60 = 875 M 周期，已经超过 854 M。标称值变低是系统看到负载降了。
- **正确性**：exp127 回归不设属性和带 `ird=27` 都是 36 个 PASS、0 个 FAIL（`chain131.sh` 打印的 “24 / 36” 是计数表达式漏了带计时的行）；`vulkan_tiles`、`vulkan_bdawrite` 4000 帧带 `ird=27`：token = dec、`block` / `over` 0、无坏帧；TOTK 带诊断一轮令牌配平。TOTK 的 d1 / b1 / i1 和 LOR 的 ld1 / lb1 / li1 截图画面完整（标题背景、场景都在；只看了有没有缺东西，没有逐像素比）。每段之后查 dmesg（含 `CS FATAL`）都是 0。
- **exp128（两个默认值都改，不设属性）**（`chain132.sh`）：回归 36 个 PASS、0 个 FAIL；`vulkan_bdawrite` 三种路径各 2000 帧无坏帧；dmesg 0。TOTK 每 quad `GPU_ACTIVE`：旧默认（`barrier.sb=0`、`ird=11`）o1 0.5307，新默认 n1 / n2 0.4899 / 0.4842（−8.2%），fps 23.40 对 24.05 / 24.13，`skipped` 0。LOR 每帧：旧默认 lo1 15.75 M，新默认 ln1 / ln2 14.58 / 14.59 M（−7.4%，原厂的 1.016 倍），无迭代器 1.38 → 0.53 M，`MCU_ACTIVE` 1.91 → 1.04 M。
- **LOR 带诊断一轮**（`lordiag133.sh`，exp128）：每秒 6780 个 pass、11 750 个屏障，令牌 10 430 个（现放 1856 个，上限触发 2100 次：计算队列在 LOR 里不录东西，令牌到 3 个就由它取掉），22 万个令牌 token = dec，`over` / `block` 0，dmesg 0。
- **还直接等子队列 sync object 的地方**：没有。`panvk_instr_sync64_wait` 四处（`panvk_vX_cmd_buffer.c` 三处、`panvk_vX_cmd_draw.c` 一处）都先走 `g2_sbw_wait()`；`PANVK_CSF_BARRIER_WAIT`（precomp）只等自己的 slot；`panvk_vX_cmd_event.c` 和 tiler ringbuf 等的是别的对象。dispatch 的 `PANVK_CSF_BARRIER_SYNC` 和 pass 结尾的信号仍然写 sync object 并加相对同步点，没有对应令牌；等这种同步点的一方走“现放一个”的路径。
- **回退**：`debug.mesa.panvk.g2.barrier.sb=0`、`debug.mesa.panvk.g2.ird=11`。
- **平板现状（2026-12-12）**：LOR 选中的驱动槽（目录名仍是 `panvk-mali-g2-vtnowait-8a1dd93-cd5aea84`）里的库已原位换成 exp128（md5 `d9e6ecb3…`，meta 的 name 改成 `PanVK Mali-G2-exp128-74dcc07`），换完后启动过一次，日志和 `/proc/<pid>/maps` 确认加载的是它。上一个库在 `/data/local/tmp/mali-g2/lor-prev-8a1dd93.so`，meta 在 `lor-prev-8a1dd93-meta.json`；`lor-orig.so`（链脚本还原用）现在是 exp128。TOTK 应用里用户选的驱动（`panvk-mali-g2-hsr-cbb43fc-b5eaa811`）没动。`drv/` 只留 exp120、exp128；同步目录 `drv/` 只留这两个 zip。exp128 的包是 `work/builds/exp128/panvk-mali-g2-exp128-f9f3954-9f1fe3a2.zip`（`f9f3954` 加未提交的默认值改动，源码等于 `74dcc07`；从 `74dcc07` 干净重编的库 md5 不同，没上过机，没保留）。
- **没覆盖到的**：secondary command buffer 路径只有读代码的结论（上面“同一处清零”），两个游戏和回归可能都没走到；令牌计数器的位宽不知道，靠 N = 3 的上限和 `over` 统计兜着；源队列出错时等待方拿不到错误（整个 group 会被内核终止）；2.3 记过的 tiler OOM 卡在 `SHARED_SB_DEC` 的情形对这些 entry 同样成立。

**这一节之后 TOTK 剩下的差距**（每 quad，新默认对原厂）：`GPU_ACTIVE` 0.487 对 0.349（1.39 倍，差 0.138）；片元迭代器 0.309 对 0.213（占 70%），tiler 迭代器 0.074 对 0.047（19%），无迭代器 0.089 对 0.076（9%）。片元线程 0.746 对 0.626（多 19%），CVT 1.30 对 0.545，`ATTR_ISSUE` 0.556 对 0.050。LOR 剩下的全在片元迭代器（13.57 对 12.87 M）。

## 3. 差距目前的结论

**已经排除（不是主因）**
- 片元 shader 静态编译质量：和原厂（主 shader 加 pilot）相比是 1.03 倍。数据在 `fixtures/lor-pipeline-stats-compare.txt`。静态比值的其他说法见 0.5。
- early-ZS 判定：没有 Force Late；LOR 的彩色 pass 本来就没有深度附件。
- render pass 固定开销：每帧多 0.4–2 ms。2.10 修了时间戳查询链，LOR 约 +13%，是其中一部分。
- 驱动 CPU 开销：每帧多约 0.5 ms。
- 屏障里 tiler 等 fragment：游戏内只占 5–10%。
- BO 内存标志、提交结束时的刷新方式（`PANVK_KBASE_MEM_SET/CLR`、`FLUSH_MODE`）：合成测试里在 4% 以内，看不出差别。
- 片元 shader 用 48 寄存器档位、开 AFBC CRC、降档、全部 r64：游戏里没有收益（2.14、2.16）。

**仍然存在**
1. **单个 pass 慢。** 早期数据显示，把 pass 串行跑来比，最差的是纯深度 pass（D32S8，2.4–2.8 倍）和带深度的 1920×1308 pass（2.4–3.3 倍）。2.17 按类拆开：1920×1280 类是指令发射打满，3408×2272 类是写侧 L2 停顿。数据：`fixtures/lor-pass-timing-serial.txt`。
2. **GPU 空闲。** 在途数为 1 时，GPU 要等 CPU 录完下一次提交。2.20 查明空档和 CPU 簇的调频有关（policy4 在最低档时 CPU 段变长）。ADPF 不锁频时 19.7 → 36.5 fps（2.20），见 0.6。
3. **片元每线程指令约 2 倍（CVT、SFU）。** 2.25 把它拆成两块：AO 的几个 shader 重复算 uniform 派生值（`PAN_G2_GCM_VN` 去掉大部分，剩 1.3 倍）；关掉 AO 以后场景和呈现部分仍是发射 2.18 倍、CVT 3.2 倍，这块还没动。

**2.29 的现状（锁 DDR，开关栈）**：整帧 1.29 倍，加 `BDA_PUSH=5` 是 1.20 倍。标题里原来的“3 倍”是没锁 DDR、没开这些开关时的帧率比。剩下的 4.15 M 周期：阴影 1.35–2.4（指令 2.7 倍）、AO 0.48、后处理 0.49（主要是纹理读）、其余 0.8–1.8。后处理的几个大 shader 单独跑已经持平（2.27），pilot 只占静态约 7%（2.27），transaction elimination 在游戏里目前是负收益（2.29）。外部纹理读偏多（游戏里 26.8 对 23.4 M，单 shader 测试里多 24–59%）还没查清（2.29）。

## 4. 下一步

（阴影依据已更新到 2.35，其余项目保留 2.28、2.29 的记录。）

0. **TOTK 每帧 GPU 周期是原厂的 1.5–1.6 倍**（2.57，412.8 MHz、DDR 锁定下 14.1 M 对 8.9 M，21.7 对 27.7 fps）。差的 5.26 M 里片元迭代器 2.59、无迭代器时段 2.06、tiler 0.51。2.58 之后默认配置是 12.8 M（22.6 fps，约 1.45 倍）：`BDA_PUSH` 的屏障加宽对没建过 device address buffer 的设备不再生效（−6%）。片元侧：三个只读 `gl_FragCoord` 的热点 shader 单独跑和原厂持平（1.0–1.15 倍），不是来源；下一步用 `PANVK_G2_SKIP_FS_HASH` 量每个热点 shader 在游戏里的真实开销。我们多着色约 10% 的线程，不是 HSR 剔掉的（开 HSR 后剔除量和原厂一样），来源没查到。无迭代器侧还多约 1.2 M（原厂没有跨队列等待，`CSHWIF0_WAIT_BLOCKED` 6.0 M 对 0.28 M）。
   - 2.61 之后（折叠和逻辑重建默认开）每 quad `GPU_ACTIVE` 0.527–0.533 对原厂 0.349；指令发射 7.6 对 4.77，其中 CVT 1.30 对 0.545 是最大的一块，FMA 1.35 对 1.13。跨队列等待的上限是每线程 −19%（`barrier.skip=1`，只测量）。下一步按这个顺序：① 用 `PANVK_G2_FS_PROFILE` 的权重算 TOTK 热 shader 执行到的 CVT 指令构成（回放 `sgtotk/nir/` 的 157 个），对着原厂代码（`sgfs3/`）找下一类；② `VAR_TEX_SINGLE`（折叠之后纹理坐标是原始 varying，`pan_nir_opt_var_tex` 现在只在 `bi_use_kraid` 时跑）；③ `UNIFORM_IF` 在 TOTK 上设 0 有 −1.6%，LOR 上 8 和 16 没差别，默认值要不要按内容区分；④ 每帧 51 次 compute dispatch 里的 buffer copy 与屏障等待（`chain127.sh` 按队列对重量）。
   - **2.62 之后**：④ 做完了。跨队列等待改走共享 scoreboard 令牌、`IRD` 位 4 默认开，每 quad 0.487（1.39 倍），无迭代器时间 0.089 对原厂 0.076，这块基本到头。剩下的 0.138 里片元迭代器占 70%、tiler 迭代器 19%。下一步：⑤ 片元线程多 19%（0.746 对 0.626）：`chain128.sh` 已经在平板上抓了原厂和我们带 / 不带 discard 的 `vulkan_tiles` 命令流（`sgtotk/c128/cap.tgz`，99.8 MB，没拉回），对一下 discard draw 的 HSR / pixel kill / ZS update 标志；⑥ ①–③ 照旧；⑦ tiler 迭代器 0.074 对 0.047 还没有拆过。`PAN_G2_UBO_SPEC`、`PAN_G2_UBO_PUSH` 都量过，不采用（2.62）。
1. **投影 shader 每线程的指令数。** 2.45 已分别计时：投影 10 个 draw 每帧 2.1 M，深度图 34 个 draw 0.1 M。单独复现里原厂每线程 105 条、我们 164 条，半影外每个 pass 174 µs 对 249 µs。按 2.45 的八类原因改编译器和 panvk，验收用复现的每 pass 时间和游戏里丢 B 的差。深度图那组的候选（没有颜色附件时删掉颜色输出）排在后面。
2. **`PAN_G2_BDA_PUSH`**：旧值和分支外读取已修（2.37）。剩每个 draw 重新拷；默认开不开等用户决定。它是目前最大的一项已测收益（−7.1%）。
3. **`CRC_BPP=8` 为什么读变多**（2.29）：先离线看 CRC 无效时的 `force_clean_tile_write` 和预载模式，再决定要不要上平板。
4. **纹理读偏多**：2.46 查了描述符和每次过滤的读拍数。R32F / RG32F 没用 AFBC 是 direct path 和外部读偏多的来源（`PAN_G2_AFBC_R32=7` 消掉），游戏里 `BEATS_RD_TEX` 只少 0.4–0.5 M，量太小看不出片元时间变化；投影 PS 复现里读拍数 −17% 而时间不变。剩约 3.4 M 拍没有定位，这条线先放下。
5. 等用户决定的几项见 0.6：五个开关默认开不开、ADPF、在途数。若两轮测得的 5.6–10.5 ms 空档持续存在，GPU 成本追平原厂时约为 40–50 fps（2.30）。
6. 平板检查单（2.18）剩余项：MSAA、多 RT、alpha test；`CSEL.f32` 结果未记录；第 5、6 步未做。
7. 2.18 和 2.19 中没修的默认路径问题（0.5），以及 blend shader 的 sample ID（r29）是否要修。
8. 之前列的 `pow`（`FPOW`）、8 ms 空档时间线两项还没做（2.25、2.19）。

## 5. 实验开关

Android 上的属性名由环境变量名转换而来：全部小写，`_` 换成 `.`，再加 `debug.mesa.` 前缀，例如 `PANVK_G2_HSR` → `debug.mesa.panvk.g2.hsr`。

“默认”列是代码里的默认值（2026-12-09 对 `driver/src` 核对）。其中已默认开的（`SHARED_SB`、`DISPATCH_NOSIG`、`QUIET_SKIP`、`PASS_NOSIG`、`IRD=27`、`BARRIER_SB=3`、`INV_BY_STAGE`、`MEM_GROUP=10`、`EXPERIMENTAL`）是经 A/B 确认的默认路径，不是“不改变行为”的实验开关。

| 开关 | 默认 | 含义 |
| --- | --- | --- |
| `PANVK_G2_DIAGNOSTICS` | 0 | 1 时记录事件日志到 `Download/panvk-g2-driver-events.log`（文件要预先建好，8 MiB 上限），每 5 s 输出一行 `submitstat`（含 `extwait_ms`：提交在 CPU 上等外来 fence 的时间）和 `acqstat`（每秒 acquire 数、fence 未触发的次数、release 到下一次 acquire 的时间，2.26），每 2 万次绘制输出一次 early-ZS 直方图，并转储大 shader 的 NIR。这时 `PANVK_DEBUG` 才会被解析 |
| `PANVK_G2_HSR` | 0 | 0/1/2，见 2.2 和 2.23。LOR 无收益，TOTK 变慢 |
| `PANVK_G2_HSR_PASS` | 0 | 配合 `PANVK_G2_HSR`：哪些 pass 开预处理。0 全部，1 带颜色附件，2 带颜色和深度，3 带颜色无深度，4 纯深度（2.58） |
| `PANVK_G2_DUMP_SPV` | 0 | 把翻译的 SPIR-V 模块写到 `Download/panvk-spv/`，`map.txt` 记二进制哈希到模块的对应（2.58） |
| `PANVK_G2_HSR_DISCARD` | 0 | 有 discard 但不写内存的片元 shader 也允许被 HSR 剔除。LOR 上剔除图元但主通道变慢，见 2.23 |
| `PANVK_G2_SKIP_FS`、`PANVK_G2_SKIP_FS2` | 0 | 只用于测量：片元 shader 二进制字节数等于给定值的 draw 直接丢掉，画面会错。见 2.24 |
| `PANVK_G2_SKIP_FS_HASH`、`PANVK_G2_SKIP_FS_HASH2` | 0 | 只用于测量：片元二进制哈希（`FS_PROFILE` / `DUMP_BIN` 打出来的）等于给定值的 draw 直接丢掉。见 2.45 |
| `PANVK_G2_ZS_NODISCARD_HASH` | 0 | 只用于测量：片元二进制哈希等于给定值的 draw 按“shader 不会 discard”算 early-ZS 状态（`ZS Update` 提前、`Shader Modifies Coverage` 关），logcat 打一行 `panvk-zsnd`。shader 真的 discard 时画面会错。见 2.45 |
| `PANVK_G2_ZS_GUARD` | **1**（2.55 起） | 片元 shader 的所有 discard 都在同一个 FAU 字的标志位测试之下时（`pan_nir_g2_discard_guard()`，LOR 是 `xeFlags` 位 0），标志位为 0 的 draw 用“不会 discard”的 early-ZS 状态（第二张表 `earlyzs_lut_nd`）。CPU 填的字在录制时判断；BDA 提升的字在命令流里从 FAU 拷贝读出来判断。1：只在 kill / update 不同的 draw 上选；2：只有覆盖率标志不同的 draw 也选；3：选法同 1，但只换 `DCD0` 的 kill / update 位（测量用，结果和 1 相同）；4：选法同 1，但只对不写深度的 draw 生效（exp100 回归门通过，游戏内对照没做完）。见 2.45、2.46、2.48 |
| `PANVK_G2_ZS_GUARD_FPK` | 0 | 需要 `PANVK_G2_ZS_GUARD`。位 0：guard 判定不会 discard 的那份状态重新算 `Allow forward pixel to kill`（静态 `can_fpk` 只要 shader 能 discard 就是假）；位 1：1、4 档里两份状态只差这一位的 draw 也做选择。exp100 回归门通过（2.48），游戏内对照没做完。见 2.47、2.48 |
| `PANVK_G2_ZS_LOG` | 0 | 只用于排查：给片元二进制哈希，logcat 打 `panvk-zslog`（那组 draw 的 early-ZS、覆盖率、模板状态）和 `panvk-zsguard`（各类 draw 的累计数） |
| `PANVK_G2_TEXSZ_LOG` | 0 | 只用于排查：`TEX_SIZE_FAU` 打开时每编一个片元 shader 在 logcat 打一行 `panvk-texsz`（尺寸字个数） |
| `PAN_G2_TEX_SIZE_FAU` | 0 | 1：固定 binding、LOD 0 的 `textureSize()` 由驱动在录制 draw 时从描述符的主机副本填进 FAU 字，shader 不再 `LD_PKA` 读描述符和转换。只接受绑定后内容不会变的 set（非 update-after-bind、非 push descriptor、非 descriptor buffer）。见 2.45 |
| `PAN_G2_ISEL` 位 14 | 0 | 阴影比较 `FCMP + FCMP_AND + CSEL` 写成 `FCMP + CSEL.f32`。见 2.45 |
| `PAN_G2_ISEL` 位 15、16 | 0 | 位 15（32768）：汇合块开头的拷贝和前驱末尾的拷贝合成并行拷贝；位 16（65536）：单用的右移接 AND 选成 `RSHIFT_AND.i32`。回放 0 失败、拷贝等价已核；热路径每线程只省约 0.37 条 CVT；未上机（2.50） |
| `PAN_G2_AFBC_R32` | 0 | 位 0：R32 单通道图像用 AFBC R8G8B8A8；位 1：R32G32 用 AFBC R16G16B16A16；位 2：不能做 YTR 的格式拒绝带 YTR 的修饰符。原厂的布局；复现里读拍数追平，游戏里没测出片元时间变化，游戏内画面没核对。见 2.46 |
| `MALI_G2_REPLAY_GUARD` | 未设 | `replay_nir` 打印每个片元 shader 的 discard 守卫（字、掩码、discard 条数） |
| `PANVK_G2_VT_NO_FRAG_WAIT` | 0 | 屏障处 tiler 不等 fragment。**不安全**，只用来测量 |
| `PANVK_KBASE_MAX_INFLIGHT` | 2 | 在途数：`vkQueueSubmit` 返回时这个队列还允许几次提交在跑。2026-12-11 从 1 改成 2（2.53、2.54）。1：每次提交等上一次跑完，界面完全不受游戏影响，LOR 帧率少 30–40%。`-2`：带 signal 的提交等上一个带 signal 的提交。其它负数：不限 |
| `PANVK_KBASE_FRAME_FENCE` | 1 | 上屏时另建一个带内核私有标志的 fence，系统的帧调度服务（SchedGenius）才接管游戏的 GPU / L3 / DDR 调频（2.56）。2026-12-11 加入并默认开。`0`：不带，系统不接管，LOR 拉通知栏时会掉进慢档。`2`：每个提交 fence 都带，会在 `perf_actuator` 里留脏条目，只作对照。 |
| `PANVK_KBASE_GROUP_PRIORITY` | −1 | kbase 组优先级原值：0 高、1 中、2 低；−1 跟随 Vulkan |
| `PANVK_G2_TIB_SIZE` | **65536**（2.55 起） | 覆盖 tile buffer 大小。0 为不覆盖，默认 32 KiB（2.14）。代码 0 的分支未核对 |
| `PANVK_KBASE_MEM_SET`、`PANVK_KBASE_MEM_CLR`、`PANVK_KBASE_FLUSH_MODE` | 0 | BO 内存标志、提交结束时的缓存刷新模式。合成测试中差别在 4% 以内 |
| `PANVK_G2_MEM_GROUP` | 10 | 普通读写 BO 的 memory group，0 关闭。2.1 |
| `PANVK_G2_IMPORT_GROUP` | 0 | dma-buf 导入（交换链、可导出内存）的 memory group。TOTK 里没测出收益（2.8） |
| `PANVK_G2_TILER_INITIAL_CHUNKS` / `PANVK_G2_TILER_MAX_CHUNKS` | 5 / 1024 | tiler heap 大小 |
| `PANVK_G2_EXPERIMENTAL` | 1 | 0 时关闭实验性特性 |
| `PANVK_G2_SHARED_SB` | 1 | VT→FRAG 用共享 scoreboard（SHARED_SB_INC/DEC）代替内存同步（2.3、2.5） |
| `PANVK_G2_PASS_NOSIG` | 3 | 位 0：FRAG 每个 pass 后不 signal；位 1（要求 SHARED_SB）：VT 每次 tiling 后不 signal；位 2（值 7）：不 signal 的队列也不再读同步对象地址（FRAG 每个 pass 少一条 load、一条加法和随之而来的等 LS；VT 每次 tiling 少一条 load、一条 move）。审计查出的死指令，exp104，未上机；合成探针里不带屏障的 pass 我们和原厂的 MCU 单价本来就持平（2964 对 2953 周期），预期收益很小 |
| `PANVK_G2_QUIET_SKIP` | 3 | 位 0：屏障里自上次 signal 后没有新工作的源队列不再 signal；位 1：管线屏障的跨队列等待推迟到等待方录新命令、自己 signal 前。LAZY_WAITS 打开时见 2.4 |
| `PANVK_G2_OWED_COMPUTE` | 0 | 需要 `PANVK_G2_QUIET_SKIP` 位 1、`LAZY_WAITS` 关。位 0：只有没录过工作的计算队列在等片元队列时，IRD 放宽照常进行，计算队列的等待记成欠账，到它要录命令、signal、命令缓冲结束等时机再结清；位 1：计算队列的只读缓存失效一起推后；位 2（值 4）**不安全**，只做反向对照。未上机（2.49） |
| `PANVK_G2_DISPATCH_NOSIG` | 1 | 应用的派发后不再 signal 计算队列的同步对象（屏障自己会排空再 signal） |
| `PANVK_G2_FRAG_IMPLICIT_INV` | 0 | 1 时片元队列在屏障处不再显式失效只读缓存，依赖 RUN_FRAGMENT 自带的失效（2.3） |
| `PANVK_G2_FLUSH_DEDUP` | 0 | 1 时连续屏障之间没有新指令、也没有新的自等时，跳过已经做过的缓存刷新（2.3） |
| `PANVK_G2_LAZY_WAITS` | 0 | 1 时 VT 对 FRAG 的等待和计算队列的等待推迟到可能读到结果的 draw/dispatch 前再发（2.4） |
| `PANVK_G2_BARRIER_SKIP` | 0 | **不安全，只测量**。按位丢掉不涉及 HOST 的管线屏障里的部分内容：1 跨队列等待，2 片元自等，4 VT/计算自等，8 缓存刷新 |
| `PANVK_G2_BARRIER_SKIP_PAIRS` | 0 | **不安全，只测量**。第 i*3+j 位：子队列 i 不再等 j（0 VT、1 FRAG、2 计算）（2.4） |
| `PANVK_G2_BARRIER_SB` | **3**（2.62 起） | 屏障的跨队列等待走共享 scoreboard 令牌（entry 2–7），不再读写子队列 sync object。值是一个 entry 里最多留几个未取的令牌；0 关闭，回到 sync object。统计行 `sbwstat`。见 2.62 |
| `PANVK_G2_BARRIER_SB_MASK` | 0 | 探针：给每个令牌的 defer 掩码再并上这些 slot（掩码为 0 的立即模式 `SHARED_SB_INC` 固件判非法，2.62） |
| `PANVK_G2_BARRIER_SB_E7` | 7 | 探针：compute→FRAG 换用的 entry |
| `PANVK_G2_INV_BY_STAGE` | 1 | 屏障的只读缓存失效只放在跑目标阶段的子队列上（2.9、2.11） |
| `PANVK_G2_HOST_BY_STAGE` | 0 | 1 时 MEMORY_READ/WRITE 只在屏障阶段含 HOST 时才按主机访问处理。文档没有记录结果 |
| `PANVK_G2_IRD` | **27**（2.62 起；之前 11） | 位 0：片元任务填 IRD 缓冲指针和 FLAGS_3；位 1：片元间屏障推迟排空，目标相同的 pass 才跳过；位 2（=7，含 0、1）不检查目标，**不安全**，vendor 行为；位 3（=11）目标不同且只有一个任务在途时用 IRD tile writeback wait 代替排空；位 4（=27）第一个屏障有等待者也放宽，信号挂在片元迭代器上异步发；配合 `BARRIER_SB` 时 LOR −4.5%、TOTK 持平（2.62），用 sync object 发信号时 TOTK 约 −3%（2.11）。设 0 关闭，设 11 回到 2.62 之前 |
| `PANVK_G2_AFBC_CRC` | 0 | 1 时 v15 的 AFBC 渲染目标也开 CRC（transaction elimination）。TOTK 略慢，LOR 无变化（2.6、2.14、2.29） |
| `PANVK_G2_CRC_BPP` | 4 | 建 CRC 表的像素字节数上限。8 时 RGBA16F 目标也有 CRC（AFBC 目标还要 `AFBC_CRC=1`）。合成测试持平原厂，LOR 整帧 +2.8%（2.28、2.29） |
| `PANVK_G2_CRC_INTERSECT` | 0 | 1 时 `force_clean_tile` 不再因为有 CRC 把 INTERSECT 改成 ALWAYS（去掉 `has_crc` 项）；只和 `PANVK_G2_AFBC_CRC=1`、`PANVK_G2_CRC_BPP=8` 一起开才有意义。默认关（2.41）。上机结果见 2.43 A |
| `PANVK_G2_ZS_EXP` | 0 | 写深度的 shader 保留 early kill：位 0 按声明的保守深度方向，位 1 无条件（**不安全**，只测量）（2.12） |
| `PANVK_G2_ZS_PRELOAD` | **1**（2.55 起） | ZS 预载 frame shader 的模式：0 `PREPASS_ALWAYS`（默认），1 `PREPASS_INTERSECT`，2 `INTERSECT`（2.12） |
| `PANVK_G2_SKIP_OPS` | 0 | **不安全，只测量**。位 0 丢掉 `vkCmdClearAttachments`，位 1 丢掉写 AFBC 的 `vkCmdCopyImage2`（2.12） |
| `PANVK_G2_FRAG_SKIP` | 0 | 只测量：W×10000+H，渲染区域为 W×H 的 pass 片元范围缩成一个 tile，输出错误（2.14） |
| `PANVK_G2_FS_REGS_MIN` | 0 | **只测量**：片元 SPD 声明的寄存器数至少为该值（只往上取整），同一个二进制按更低占用率跑（2.16） |
| `PANVK_G2_ANB_CRC` | 0 | 1：Android 交换链图像用单独的 BO 放 CRC 表，开 transaction elimination（带 STORAGE usage 的不开）；2：带 STORAGE 也开，只用于测量。LOR 上无收益（2.21） |
| `PANVK_G2_WSI_AFBC` | 0 | 交换链不再向 gralloc 要 linear，按 gralloc 报的布局导入，不能用就拒绝。LOR 上无效（2.18、2.20） |
| `PANVK_G2_VARY_NOFS` | 0 | 1：没有 FS 的 draw 报 `VARY_SIZE` 0。LOR 上 DVS 再翻倍，帧时间不变（2.22） |
| `PANVK_G2_ADPF` | 0 | 目标帧率。0 关。给提交和 present 的线程建 Android performance hint 会话，每次 present 上报帧间隔（2.20）。**默认待用户决定（0.6）** |
| `PANVK_G2_ADPF_THREADS` | 0 | 和 `PANVK_G2_ADPF` 一起用：每约 4 s 把本进程最忙的 k 个线程（最多 6）放进会话。LOR 979 MHz 锁频约 +19%，不锁频 19.7 → 36.5 fps（2.20） |
| `PANVK_G2_TRACE_AFTER_S` | 0 | 诊断日志在启动多少秒后才开始写逐条事件（`submitstat`/`recstat` 不受影响） |
| `PANVK_G2_TRACE_FILE` | — | 诊断日志路径；TOTK 要指向应用自己的外部目录并预先建好文件（见 `tools/work/chain-rec.sh`） |
| `PANVK_G2_DUMP_BIN` | 0 | 1：把加载的着色器写到 `Download/panvk-bin`，用 `tools/v15_bin_stats.py` 解码（2.2） |
| `PAN_G2_RESCHED` | 1 | 编译器的重新调度开关，进编译器 key（151c40e 修了 key 漏掉它的问题，见 2.18） |
| `PAN_G2_SSA_SLACK` | 2 | SSA 溢出的余量，进编译器 key。设得过大时 `bi_ra.c:1514` 会下溢（2.4、2.18） |
| `PAN_G2_RA_STATS` | 未设 | 设置后打印 `demand=`，即 SSA 阶段测出的寄存器需求（2.16） |
| `PAN_G2_RA_TIGHT` | 0 | N：片元 shader 寄存器需求只比 32/48 多不到 N 个时封顶再编，溢出少量值换低一档，进编译器 key。LOR 上无收益（2.16） |
| `PAN_G2_FOLD_FRAG_W` | **1**（2.61 起） | 片元 shader 里 `(x * gl_FragCoord.w) * (1 / gl_FragCoord.w)` 折成 `x`，进编译器 key，只对 v15。0 关闭。见 2.61 |
| `PAN_G2_LUT3` | **1**（2.61 起） | 至多三个输入的按位表达式按真值表重建，进编译器 key，只对 v15。0 关闭。见 2.61 |
| `PAN_G2_UBO_SPEC` | 0 | 位 0 片元、位 1 其它阶段：句柄和偏移都是常量的 `load_ubo` 标成可推测，select 就能拍平包着它的分支；位 2 只标读了不止一处的字。进编译器 key，只对 v15。游戏里没有收益（2.62） |
| `PAN_G2_NO_ATEST` | 0 | 位 0：无 discard 的片元 shader 不发 `ATEST`；位 1：有 discard 的也不发；位 2：只在管线状态确定 alpha-to-coverage 关时；位 3：有 discard 的把 `ATEST` 提到最后一个 discard 之后。`debug.mesa.panvk.g2.diagnostics=1` 时 `bufwstat` 行有 `noatest=…/a2c…/late…`。见 2.61 |
| `PAN_G2_ISEL` 位 17、18 | 0 | 位 17（131072）：两条同种 `FMIN` / `FMAX` 合成三输入 min3 / max3；位 18 交换两个操作码，只用来验证映射。见 2.61 |
| `PAN_G2_UNIFORM_IF` | **8**（2.55 起） | N：条件 uniform、分支体至少 N 条指令的 if 不拍平，进编译器 key。LOR（DDR 锁频）每帧 GPU_ACTIVE −4.4%（2.26）；TOTK 的 `7a11f887` 因此留了 12 个同条件的小分支，单独跑慢 18%（2.60） |
| `PAN_G2_HOIST` | 0 | 位 0 片元、位 1 其它阶段：分支里重复的 uniform 值提到入口块再合并，进编译器 key。LOR 上无收益（2.15） |
| `PAN_G2_BDA_PUSH` | **5**（2.55 起） | push constant 指针常量预载进 FAU：位 0 片元、位 1 顶点、位 2 允许分支里的读取（只限无条件读取的首尾字节之间），位 3 去掉这个范围限制（只用于测量）。会写内存的 shader 不提升。LOR 锁 DDR 后 `=5` 是 −7.1%（2.28，范围规则之前测的）；旧值和分支外读取已修（2.37）。配套的屏障加宽只在建过 `SHADER_DEVICE_ADDRESS` buffer 的设备上生效（2.58） |
| `PANVK_G2_BDA_WIDEN_ALWAYS` | 0 | 1 = 屏障加宽对所有设备生效（2.58 之前的行为），只用于对照 |
| `PAN_G2_LINK_VARY` | 0 | 1：VS 和 FS 一起编译时删掉 FS 不读的 VS 输出（进编译器缓存 key）。LOR 上帧时间不变（2.22） |
| `PAN_G2_GCM_VN` | **4**（2.55 起） | 位 0 片元、位 1 其它阶段：`bi_optimize_late` 里的 `nir_opt_gcm` 打开值编号，兄弟块里相同的值合并到最近的公共支配块（进编译器缓存 key）。LOR 每帧 GPU_ACTIVE −8.3%，TOTK 未测（2.25） |
| `PAN_G2_PRELOAD_DIRECT` | 0 | v15 片元 shader 直接用 r0–r4 里的输入，不在开头搬寄存器；blend shader 的寄存器约定一起变，进编译器 key。LOR 帧率不变（2.18、2.20） |
| `PAN_G2_FUSE_CSEL` | **1**（2.55 起） | 只用一次的比较并进 CSEL，进编译器 key。LOR 帧率不变（2.18、2.20） |
| `PAN_G2_REUSE_TEX_PAIR` | 0 | 在寄存器容量允许时复用同块 v15 片元纹理句柄的寄存器对，进编译器缓存 key。实机投影管线的静态指令数及像素校验见 2.36。 |
| `PAN_G2_ISEL` | **255**（2.55 起） | 位掩码，进编译器缓存 key，只对 v15。位 0–10 见 2.39 的表；位 11 = 常量阈值按次数排序（2.43 C）；位 12、13 = 分支前的等待（2.43 E）。位 8–10 在 exp80 上机，合成图 md5 一致（2.42 A）。常用值：255、2303（255 + 2048）、14591（2303 + 4096 + 8192） |
| `PAN_G2_FLOW_CHECK` | 0 | 只用于调试和回放。1 时 `va_g2_validate_flow()` 检查最终指令流里读或写消息可能仍在写入的寄存器（或内存、varying 隐藏寄存器）的指令，打印 `FLOW_CHECK_FAIL n` 和 `G2_HOIST blocks=n`（2.43 E） |
| `PAN_G2_PILOT` | 0 | 位 0 = 片元 shader：只依赖 FAU 字的整数/布尔表达式摘出来，每个 draw 在命令流里求值。需要 `PAN_G2_BDA_PUSH`，进编译器缓存 key，只对 v15。字按能删掉的指令数排名（2.43 D；2.42 D） |
| `PAN_G2_PILOT_CHECK` | 0 | N：改写 shader 之前用 N 组随机 FAU 字在 CPU 上比对 pilot 程序和 NIR 表达式，不一致就不改该 shader。只用于调试和回放（2.42 D） |
| `PAN_G2_IDVS_SPEC` | **1**（2.55 起） | 1 时顶点 shader 的三份统一 IDVS 拷贝各自专门化（常量替换遍历整个 if），进编译器缓存 key 的 flags 位 16。关着时二进制逐字节不变。LOR 上顶点侧变轻、整帧不变（2.40） |
| `BDAWRITE_PILOT` | — | `vulkan_bdawrite` 的环境变量，不是驱动属性。1 时片元 shader 做 13 种整数测试，和 `BDAWRITE_OUTSIDE` 互斥（2.42 E） |

代码中存在、文档没有记录用途的诊断开关（未核实，这里只列名字，不说明含义）：`PANVK_G2_AFBC_DROP`、`PANVK_G2_FLAGS0_XOR`、`PANVK_G2_RT_XOR0/1/2`、`PANVK_G2_LOG_ALLOC`、`PANVK_G2_LOG_MODS`（2.43 B 用它打印图像 modifier）、`PANVK_G2_LOG_RT`、`PANVK_G2_LOG_SHADERS`、`PANVK_G2_TRACE`、`PAN_G2_TD_DEBUG`。

## 6. 迁移到 Windows + adb

### 6.1 什么在 Git 里，什么不在

Git 里有：驱动源码、`tools/` 下的源码和脚本、`tools/device/` 设备端脚本、`tools/fixtures/` 测试输入和结果摘要、文档。

**只在本机（手机的 PRoot 里）、clone 拿不到的：**

| 路径 | 大小 | 迁不迁 |
| --- | --- | --- |
| `tools/artifacts/` | 161 MB | **要迁**。test45–74 的 ZIP 和 `symbols/*.zst`，tombstone 符号化离不开它们 |
| `tools/work/` | 218 MB | **要迁**。`vendor-snap/`（原厂命令流快照、解码工具、`compare.md`）、`vsdump/` 和 `fsdump/`（LOR shader NIR）、各轮 A/B 原始数据 |
| `tools/build/bin/` | 187 MB（整个 `build/`） | 建议迁。Android 版辅助程序（`vulkan_tiles`、`counter_percore`、`replay_nir_android` 等）可以直接推到设备上用，换了工具链之后也能重建 |
| `references/malibridge/`、`references/eden-upstream/` | 22 MB | 可迁，也可以重新获取（来源见 `references/SOURCES.md`） |
| `toolchain/`、`driver/build-*` | 1.2 GB | **不迁**，已随 PRoot 工作区删除（2026-12-01）。这些依赖 Termux clang 和 PRoot 路径，在 Windows 上用不了。要在手机上重建，见 [BUILD_AND_TEST.md「从零重建 PRoot 环境」](BUILD_AND_TEST.md#从零重建-proot-环境) |
| Claude Code 项目记忆 `/root/.claude/projects/-root-mali-g2-project/memory/` | 6 个小文件 | **已迁**，复制到共享存储副本的 `tools/work/claude-memory/`。在新环境里复制到 `~/.claude/projects/<新项目路径改写后的目录名>/memory/`（例如 `/home/u/mali-g2-project` 对应 `-home-u-mali-g2-project`），否则新会话读不到 |
| `/root/lor/LostOdysseyRecomp` | — | 不用迁。诊断分支 `diag/pipeline-stats`（`9850419`）已推到 GitHub |

**2026-11-25 已完成搬迁**：仓库和上表中“要迁”“建议迁”“可迁”的本地数据，已复制到手机共享存储 `/storage/emulated/0/mali-g2-project`（约 521 MB）。复制方式是 `git clone` 加 tar，文件数和 `tools/artifacts` 的内容已核对一致。`references/eden-upstream` 只带了源码，没带它的 `.git`（PRoot 里的符号链接已损坏）。`origin` 已指向 GitHub，`core.filemode=false`。PC 上直接拉取：

```sh
adb pull /storage/emulated/0/mali-g2-project
```

拉到 Windows 以后，建议在 WSL2 的 ext4 里再 `git clone` 一份用于构建，`tools/artifacts`、`tools/work` 等本地数据从拉下来的副本里拷过去。原来的 `/root/mali-g2-project`（PRoot）已在 2026-12-01 删除。删除前核对过：本地独有的 `tools/references/`、`tools/build/{crashprobe,devcaps,shaders}` 已补进共享存储副本；`backup/pre-github-shallow` 分支和 `v1.4.0` 标签的内容与 GitHub `main` 上的 `c3da772`、`30ffe1b` 树完全相同（它们是浅克隆，推不上 GitHub），共享存储副本里仍保留了这两个引用。在 Windows 能出包之前，如果要临时在手机上构建，按 BUILD_AND_TEST.md 重建 PRoot 环境。

共享存储不支持符号链接和可执行位。这份副本只适合查看、`adb pull` 和提交文档，不要在里面构建。

### 6.2 构建环境

建议用 **WSL2 Ubuntu** 构建，adb 用 Windows 端的 platform-tools；WSL 里也可以直接调用 `adb.exe`。原生 Windows 不行：第一步的 host 工具（`mesa_clc`、`vtn_bindgen2`、`panfrost_compile`）需要 LLVM、libclc 和 SPIR-V LLVM Translator，`driver/build.sh` 已经写明只支持 Linux 和 WSL。

1. 装依赖：meson、ninja、python3（mako、packaging、pyyaml）、pkg-config、glslangValidator，以及**同一主版本**的 llvm-dev、libclang-dev、libclc-XX-dev、libllvmspirvlib-XX-dev 和 clang。SPIRV-Tools 要比 2023.6 新；旧环境是自己编译后用 `PKG_CONFIG_PATH` 指过去的。
2. 下载 Android NDK r29，然后运行 `driver/build.sh <NDK 路径>`。它会依次构建 `build-host`，生成 gralloc 桩，再交叉编译 `build-android`（API 31，arm64）。旧环境里手写的 `toolchain/android-cross.ini` 和 Termux clang 的包装脚本都不再需要。
3. 构建完必须检查：`llvm-readelf -d libvulkan_panfrost.so` 的 NEEDED 列表里**不能有 `libc++.so`**，否则应用一创建设备就闪退（test8 出过这个问题）。
4. 改了 `src/panfrost/compiler` 里的结构体以后，要先重编 host 的 `panfrost_compile`，再删掉 `libpan_shaders_v*` 重新生成。
5. 打包：`python3 driver/android/package.py <stripped.so> <输出目录> <标签>`。标签必须是新的，否则应用不会替换已装的驱动。
6. 第一次在新环境出包时，先用同一个提交构建，和 `tools/artifacts/test74` 里的库对比；行为一致之后再开始改代码。

**2026-12-07 已跑通**：WSL2 Ubuntu 26.04，apt 装 `llvm-17-dev libclang-17-dev clang-17 libclc-17-dev libllvmspirvlib-17-dev spirv-tools-dev`（SPIRV-Tools 2026.1，不用自己编），以及 meson、ninja、glslang-tools、python3-mako/packaging/yaml/pycparser；NDK r29 在 `/opt/android-ndk-r29`，构建用的 clone 在 `/root/mali-g2-project`。构建时 PATH 只留 Linux 路径并把 `/usr/lib/llvm-17/bin` 放最前（WSL 默认会混入 Windows 的 PATH）。`build.sh` 现在按路径静态链接 NDK libc++，并在构建后检查 NEEDED。用 `24db87d`（驱动代码等于 `cbb43fc`）出的包和 test74 比：NEEDED、导出符号相同；`regress.sh` 下原厂、test74 和新包都是 MSAA 24/24、tiles 12/12 通过。

### 6.3 待适配（迁移后先做）

- **设备端回归**：`tools/device/regress-prep.sh` 用设备上已有的文件准备 `/data/local/tmp/mali-g2`（测试程序和 SPIR-V 来自共享存储副本，驱动 ZIP 来自 Download 或单独 push），`tools/device/regress.sh vendor <tag>...` 跑 MSAA 和 tiles 回归，结果写到 `Download/panvk-regress/<tag>.txt`。Python 的 `test_*.py` 仍然只能在手机上跑，见下。

- `tools/build_helpers.py` 第 57 行写死了 `/data/data/com.termux/files/usr/bin/clang`，要改成 NDK 的 `aarch64-linux-android31-clang`。（2026-12-09 核对：仍然是这样。）
- `test_android.py`、`test_msaa.py`、`test_eden_compute.py` 和 `fixtures/sweep*.sh` 默认在手机本机执行测试程序（`LD_LIBRARY_PATH=/vendor/lib64...`，驱动路径 `/vendor/lib64/hw/vulkan.mali.so`）。要加一层 adb 封装：把程序、驱动和 SPIR-V 推到 `/data/local/tmp/mali-g2/`，再用 `adb shell` 执行，然后把输出拉回来。
- **未验证**：`shell` 用户能不能直接打开 `/dev/mali0` 跑 Vulkan 测试。不能的话改用 `adb shell su -c`。2.20 的平板测试都是用 `adb shell su -c` 跑的。
- 仓库已加 `.gitattributes`，`*.sh` 强制 LF。Windows 端不要用会把换行改成 CRLF 的编辑器保存设备脚本。

### 6.4 设备操作对照

| 以前（PRoot + TermuxService） | 现在（adb） |
| --- | --- |
| `tools/work/takeover/run.sh x.sh marker` | `tools/device/adb-run.sh x.sh [--bg]` |
| 直接读写 `/storage/emulated/0/...` | `adb pull` / `adb push` |
| 读 LOR 私有目录要 `nsenter -t 1 -m --` | `adb shell su -c 'cp ... /storage/emulated/0/Download/...'`，再 `adb pull` |
| `pm install` 报 binder 错误 | `adb install -r <apk>`，签名冲突时**不要卸载** |
| `/system/bin/getprop`、`setprop` | `adb shell getprop`、`adb shell su -c 'setprop ...'` |
| 本地 `llvm-symbolizer` | NDK 里的 `llvm-symbolizer`，配合 `tools/artifacts/symbols/` |

- KernelSU 管理器里要给 `com.android.shell` 授予 root。
- LOR 日志在 `/storage/emulated/0/Android/data/io.github.freefrank.lostodyssey/files/logs/runtime-*.log`；驱动在应用私有目录的 `files/gpu_driver`。
- GPU 频率：`/sys/class/devfreq/gpufreq_core/cur_freq`；kbase 调度周期：`/sys/class/misc/mali0/device/csg_scheduling_period`（默认 100 ms）。

## 7. 文档地图

| 文件 | 内容 |
| --- | --- |
| 本文件 | 当前状态、速查、实验记录、下一步、迁移 |
| [BUILD_AND_TEST.md](BUILD_AND_TEST.md) | 构建，以及各个合成回归测试的参数 |
| [DATA_LAYOUT.md](DATA_LAYOUT.md) | 目录职责和发布规则 |
| [../device/README.md](../device/README.md) | 设备端脚本 |
| [../continuation.json](../continuation.json) | 机器可读的当前状态 |
| [archive/HANDOFF-2026-12-09.md](archive/HANDOFF-2026-12-09.md) | 2026-12-09 整理前的完整交接原文（逐字节保留，相对链接以 `tools/docs/` 为基准） |
| [archive/HANDOFF-2026-11-10.md](archive/HANDOFF-2026-11-10.md) | 10-30 到 11-10 的逐日实验记录（LOR 性能排查、test46 Eden 退出分析） |
| [archive/STATUS-2026-10.md](archive/STATUS-2026-10.md) | test10 时期的状态和更早的快照 |
