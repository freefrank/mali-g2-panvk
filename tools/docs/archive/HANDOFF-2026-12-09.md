# Mali-G2 驱动开发交接（2026-11-25，迁移到 Windows + adb）

接手先读本文件、根目录 [AGENTS.md](../../AGENTS.md) 和 [driver/AGENTS.md](../../driver/AGENTS.md)。构建命令和回归测试的参数见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md)，设备端脚本见 [../device/README.md](../device/README.md)。旧的交接和历史记录已移到 [archive/](archive/)，那些内容只作背景，不是操作清单。

Policy marker: biblioklept

## 1. 工作约束（用户明确要求）

- **只修驱动。** 目标只有 Mali-G2-Ultra-NX（Valhall v15，XRing O3）。上游 `src/panfrost` 对 AI 的限制不适用于这个 fork。
- **随时 commit push** 到 `origin/main`（`https://github.com/freefrank/mali-g2-panvk.git`）。不要 force-push，不要重写已推送的历史，不要向 Mesa/GitLab 提交或评论。提交标题优先用用户原话，正文带 `Generated-by: LLM` 和 `Policy-marker: biblioklept`。
- **性能是主线。不要再调在途数、组优先级、按帧限流这类参数**，直接攻 3 倍差距。
- 用户在玩游戏或反馈整机卡时，不要并行跑合成 GPU 测试。
- 诊断默认关闭，排查完要恢复。
- LOR 诊断 APK 不要卸载重装，否则会丢私有数据和存档。
- 测帧率必须同一天、同一位置先测基线，用 LOR 日志里的 `frame=` 算平均值，不要目测。同一个驱动在不同日子能差 40%。

## 2. 当前状态

| 项目 | 值 |
| --- | --- |
| 代码 HEAD | `main`，最后一个驱动改动是 `cbb43fc`（HSR 实验开关） |
| 推荐日常版 | test68 `flagsonly`（`647ee73`），也就是 test62 加上 v15 `Cull Zero Area` 和 `Disable VRS Clamp 2x2`。之后的 test69–74 默认行为相同，只是多了默认关闭的开关 |
| 最新包 | test74 `panvk-mali-g2-hsr-cbb43fc-b5eaa811.zip`（`tools/artifacts/test74/`），默认等同 test68 |
| 性能 | LOR 同场景我们约 15–25 FPS，原厂约 60 FPS |
| 设备属性 | `debug.mesa.panvk.g2.diagnostics=0`、`kbase.max.inflight=1`、`kbase.group.priority=-1`、`g2.vt.no.frag.wait=0`；残留的 `debug.mesa.panvk.debug=sync` 只在诊断开启时才生效 |

**进行中**：HSR 预处理的游戏内 A/B。开关是 `debug.mesa.panvk.g2.hsr`，0 为默认，1 在 v15 开启 HSR prepass，2 在 1 的基础上把深度刚好占一半预算的 Z/S tile 也当作可流水化。离线 MSAA 48/48 通过，深度、discard、blend 和局部渲染也都通过。设备端脚本是 `tools/device/abtest6.sh`，按 hsr0 → hsr2 → hsr0 跑，**还没在游戏里跑过**。

## 2.1 2026-12-07 夜间自动模式的结论（最新，优先看这里）

- **memory group**（`7767ec5`）在合成测试里收益明显，游戏里还没得到可靠的同场对比。vendor 给图像和 TRANSFER_DST 缓冲分配内存时带 group 10（flags `0x280280f`），storage 缓冲 group 12，CPU-cached、tiler heap、着色器代码在 group 0。我们以前全在 group 0。现在 CSF 上普通读写 BO 默认 group 10（`PANVK_G2_MEM_GROUP`，0 关闭）。979 MHz 定频 vulkan_tiles：texelFetch 3.29 → 1.72 ms（vendor 1.60），写难压缩噪声 1.74 → 1.30 ms（vendor 0.84）。之前“BO 内存标志没差别”的结论只试了低位，没试 group 位。
- `fcb1b38` 的“采样 YTR 慢”是误判，已撤回：慢的是往 AFBC 渲染目标写难压缩内容，纹理采样本身和 vendor 持平。
- TOTKDroid 显存泄漏已修（`6e1d416`，WLS/TLS 全设备共享），稳定在约 1.5 GiB。跑游戏必须用 `tools/device/totkbench.sh`（带显存看门狗）。
- vendor 命令流可以用 `tools/build/bin/libtrace_ioctl.so` 抓：`MALI_G2_TRACE_DIR=... MALI_G2_TRACE_KICKS=32 LD_PRELOAD=...`。分析脚本 `tools/trace_fragment.py`（找 RUN_FRAGMENT2 和渲染目标描述符；队列指针不在环形缓冲开头时，直接在小映射里搜操作码 14 再往回找 MOVE48 r38），分配标志直接解析 `ioctls.jsonl` 里 nr 59。
- 平板无线调试端口会在断网后变化，用端口扫描找（30000–49999）。

## 2.2 2026-12-08 TOTK 计数器、UBO、HSR

- **跑分场景是标题菜单**。`totkbench.sh` 用 `LARECOMP_NO_LAUNCHER=1` 启动后停在“继续游戏”菜单（动态背景），之前所有 TOTK FPS、计数器、着色器统计都来自这个画面。点触屏不生效，进游戏的输入方式见本节最后一条。
- **同场对比**（979 MHz 锁频，`totkab.sh`，每次 40 s 采样）：vendor 28.57 FPS，grp2 21.30，ytr1 19.78（这次 ytr1 平均只到 938 MHz，不能算 group 的收益）。截图里我们和 vendor 画面一致。
- **HSR 预处理关闭**：`debug.mesa.panvk.g2.hsr=1/2` 在游戏里确实生效（FRAG_WARPS_PRE_PASS 非零），但每帧只剔除约 15 万个 quad，主通道却被预处理卡住约 3000 万周期，20.73 / 20.43 FPS，比不开还慢。
- **差距分布**（`fixtures/totk-counters-vendor-vs-grp2-979mhz.txt`，每帧）：GPU_ACTIVE 14.2M → 26.3M；ITER_FRAG_ACTIVE 7.5M → 12.5M，约占差距的 41%；GPU 活跃但没有任何迭代器在跑的时间 4.5M → 10.2M，约占 46%。所以片元着色器全追平也只到约 24 FPS，另一半在命令流和前端（MCU_ACTIVE 2.5 倍，CSHWIF0_WAIT_BLOCKED 19 倍），还没查清。
- **UBO 读取**：`fixtures/tiles_ubo.frag` 每像素读 N 个 vec4。我们 N=0/16/32 分别是 1.73 / 4.59 / 8.56 ms，vendor 是 1.58 / 2.10 / 3.51 ms（`fixtures/tiles-ubo-vendor-vs-grp2.txt`；两边结果都报 TILES_FAIL，坏像素数相同，是 tint 模式参考值舍入问题，不影响计时）。我们每次读都是一条 LD_PKA。
- **vendor 的做法**：ubo16 的 trace 里片元 FAU 有 33 个 64 位字，正好装下 16 个 vec4；提交时这块 FAU 还全是 0，说明是 GPU 执行时写进去的。命令流里没有引用 UBO 地址的 LOAD；FAU 地址只出现在一个结构体里，旁边是另一段着色器代码的地址（和主片元着色器的描述符相邻）。推测是一个配套的“pilot”程序在 GPU 上算好 FAU。具体由谁、在哪个阶段执行还没确认。之前说的“1×1×1 RUN_COMPUTE 就是 pilot”不成立，没有 UBO 的旧 trace 里也有同样的任务。
- **TOTK 着色器统计**：`debug.mesa.panvk.g2.dump.bin=1` 把每个加载的着色器写到 `Download/panvk-bin`，再用 `tools/v15_bin_stats.py` 按 `isa-v15.xml` 解码。现成的反汇编器只支持 v9–v14，v15 用不了。标题画面的片元着色器（`fixtures/totk-fs-opcodes-bin1.txt`）里，MOV 占 13%（7745/59144），其中 6 成以上紧跟在 TEX_SINGLE / LOAD / LD_PKA / STORE / BLEND 前面，是给消息指令拼连续 staging 寄存器的搬移，不是分支汇合；LD_PKA 占 4.8%；最大的几个着色器有很重的 TLS 溢出。
- **每个渲染通道的固定开销**（`vulkan_tiles` 64×64、空片元着色器、多通道，`tools/device/tilescnt.sh`）：我们每通道 13.2 µs，去掉通道间 barrier（`MALI_G2_TILES_NO_BARRIER=1`）11.5 µs；vendor 两种都是 5.4 µs。每通道 MCU_ACTIVE 9491 对 3811 周期。vendor 的 VT→FRAG 同步用共享 scoreboard 指令（opcode 30/31），panvk 用内存 syncobj（SYNC_ADD64/SYNC_WAIT64）。TOTK 每帧约 170–240 个通道，折合 1–1.4M 周期，只解释前端差距的一部分。共享 scoreboard 是未公开行为，有挂死风险，没有尝试。
- **UBO 成本标定**：ATTR_ISSUE 计的是 warp 级 LD_PKA 次数。按合成测试每条 LD_PKA 的代价折算，TOTK 标题画面的 UBO 读取约 1 ms/帧，优先级低于着色器质量。
- **进游戏**：还没解决。触屏、BUTTON_A/ENTER/DPAD_CENTER 都不生效。程序里有 `LARECOMP_INPUT` 脚本输入，格式未知（二进制里的候选格式串 `%lu:%7[a-z]:%399[^:]:%lu`、`%lu:%7[a-z]:%15[a-z_]:%39[^:]`）。试过 `900:press:a:20` 和 `2400:press:a:20`：日志显示“scripted run”生效、游戏在读手柄（`GetNpadState`），但 95 s 时仍停在标题菜单。格式串和按钮名在 `libmain.so`，要确定动词和按钮名得反汇编 sscanf 附近的代码。标题画面本身已经够做 A/B，暂不继续。

## 2.3 2026-12-08 着色器质量、共享 scoreboard、每通道开销

- **RA MOV 偏好**（`261db53`）：寄存器分配先试 MOV 两端同一个寄存器，TOTK 片元 MOV 减 31%。**FAU 常量成对**（`2d693c0`）：v15 一条指令只能用一个 64 位 uniform 槽，两个常量放进同一个对齐槽，片元 MOV+MOV_IMM 7177 → 5326，每 warp 发射槽减 6.5%。两项在 TOTK 里帧率都在噪声内（20.5–21.1）。片元约占 GPU_ACTIVE 的一半，发射槽少 6.5% 最多也只值约 3%，**FPS 分辨不出来**，不能据此说片元不受发射限制（EXEC_ISSUE_SLOT_ANY 仍是 vendor 的 1.67 倍，warp 数只多 18%）。
- **帧时间构成**：in-flight=1 时帧时间约等于 CPU + GPU。vendor 28.57 FPS（35 ms）里 GPU_ACTIVE 14.5 ms，我们 21.3 FPS（47 ms）里 26.9 ms，差距基本就是 GPU 时间差，减 GPU 时间会 1:1 变成帧时间。
- **屏障不等片元**（`PANVK_G2_VT_NO_FRAG_WAIT=1`，不安全，只测量）：21.33 / 21.47 对 20.9 左右，约 +2%，不值得冒险。
- **共享 scoreboard**（`PANVK_G2_SHARED_SB`，默认关）：照 vendor 做法，VT 在 FINISH_TILING 后 `SHARED_SB_INC entry=1 defer=indirect`，FRAG 在 RUN_FRAGMENT2 前 `SHARED_SB_DEC entry=1`，代替 SYNC_ADD64/SYNC_WAIT64 的内存同步。64×64 多通道合成测试每通道 13.4 → 11.6 µs（−13%，两轮一致，渲染结果全对，用的是环境变量）。用属性开启后的回归和游戏 A/B 结果见下。按每帧约 200 个通道算，这项最多省约 0.35 ms/帧。
- **计数器里还没解释的大头**（每帧，我们/vendor）：CSHWIF0_WAIT_BLOCKED 12.7M / 0.68M（约等于 ITER_FRAG_ACTIVE，像是片元流在等自己的作业），EXEC_INSTR_CVT 2.87 倍，LS_MEM_READ_FULL 15 倍、LS_MEM_WRITE_FULL 5.7 倍、BEATS_RD/WR_LSC 3.3 倍（TLS/局部数组访存），EXEC_STARVE_ICACHE 2.1 倍，L2_SNP_MSG_IN 24 倍，L2_RD_MSG_IN_CU 157 倍。
- **TOTK 每帧的屏障和刷新**（rst1，`debug.mesa.panvk.g2.diagnostics=1` 时日志里的 `recstat` 行，按 20.8 FPS 折算）：约 165 个渲染通道、550 个屏障（每通道约 3.3 个），片元队列自等 530 次，三个子队列各做约 530 次 FLUSH_CACHE2（只是 others invalidate）并阻塞等待，合计约 1600 次/帧。vendor 在 `vulkan_tiles` 的命令流（`tools/work/vendor-snap/tiles-vendor-late-decoded.txt`）里每个通道也有约 3 条 FLUSH_CACHE2，所以刷新条数本身不能说明差距。两个对应的实验开关见第 5 节，TOTK 里都看不出收益：
  - `PANVK_G2_FRAG_IMPLICIT_INV`（片元队列依赖 RUN_FRAGMENT 自带的只读缓存失效）：回归 36/36；开 21.15 / 20.79，关 20.73 / 20.61 FPS，约 +1.4%，在噪声内。
  - `PANVK_G2_FLUSH_DEDUP`（连续屏障之间没有任何新指令时，不再重复已做过的刷新）：回归 36/36，刷新从每秒约 11000 次降到 4435 次（−60%）；开 20.80 / 21.68，关 21.18 / 20.62 FPS，在噪声内。
- **TOTK 屏障序列**（seq1，诊断日志里逐条记录屏障、dispatch 和通道，5.2 s 约 100 帧，原始日志在 `tools/work/totk/seq1-events.log`，未入库）。每帧大约：
  - 158 个 `M:780>780`（片元阶段到片元阶段，附件写到附件读写），每个通道开始前一个，只让片元队列自等。
  - 128 个 `M:700>80`（附件写到片元着色器采样读），在通道内部，是模拟器的纹理屏障（反馈环）。
  - 108 个 `M:10000>10000`（ALL_COMMANDS 到 ALL_COMMANDS），大多夹在 50 个 1×1×1 的小 dispatch 前后，三个队列全部排空。
  - 103 个 `M:10000>780`（ALL_COMMANDS 到片元阶段），在通道前。
  - 14 个 `M:10000>4000`（到 HOST 读）。
  其余只有零星几个图像布局转换。也就是说屏障几乎全是不带资源的全局内存屏障，驱动没法按资源缩小范围。
- **每通道命令流**：`tools/work/cstrace/` 里有 `PANVK_DEBUG=trace` 解码的 3 通道命令流。每个通道结束时三个子队列都会遍历时间戳查询链（两次访存往返），现在没有写过时间戳查询的命令缓冲会跳过（默认开启，回归 36/36）。tiler OOM 上下文只写实际用到的 CRC 地址（默认开启，回归 36/36，合成测试里差别在噪声内）。共享 scoreboard 通过属性开启也确认生效（合成测试 135 对 151 ms），TOTK 里 21.22 / 21.21 对 20.70 / 21.42 FPS，计数器前后差 2% 以内，看不出收益。
- **最大的两个片元着色器**：`4-9c431eee`（7450 条，BRANCH 1531、ICMP 969、CSEL 518、ATOM1_RETURN 104，像是间接下标被展开成 if-else 树），`4-0ea21a4a`（6245 条，LOAD 2365、STORE 990，局部数组放在 scratch）。panfrost 对 ≤8 个元素的数组用 if-else 树，更大的进 scratch。哪个着色器热还没测。

## 2.4 2026-12-08 TOTK 帧率曲线、跨队列等待、GPU heap

- **帧率曲线**：基准场景是过场动画，游戏日志写着 `cutscene: presents held at 30 fps`，前约 14 s 我们和 vendor 都跑满这个 30 帧上限。t≈15 s 起 vendor 掉到约 28，我们掉到约 20。掉帧那一刻，我们的 GPU 映射里多出一块 55296 KiB（大栈档位的 TLS）。同期 shader 日志里有一个片元 shader `tls 3024 scratch 256 spills 990 fills 2365`（8240 条指令），还有不少顶点 shader 各溢出 50–860 次。这和计数器里 LS_MEM_READ_FULL 15 倍、LS_MEM_WRITE_FULL 5.7 倍对得上，下一步是减少寄存器溢出。
- **跨队列等待按对拆分**（`PANVK_G2_BARRIER_SKIP_PAIRS`，只测量）：基线 20.91 / 20.60 / 20.92 / 21.36。只有去掉 VT 等 FRAG（x01，与 x21 一起去）有效，22.05 / 21.89，约 +5%。单去 x21、x02+x12、x20 都在噪声内。`PANVK_G2_LAZY_WAITS`（默认关）就是为了合法地拿到这 5%：把 VT 对 FRAG 的等待推迟到真正可能读到片元输出的 draw 前。回归和 A/B 结果待补。
- **GPU heap（游戏的 `gpu_heap` 设置，`LARECOMP_VK_MEMFD=1`）**：8gen3 能跑 1080p60，是因为 Adreno 有 IO 一致性，游戏把 guest heap 直接当 GPU 内存。游戏帮助文本说关掉这项帧率约减半，Adreno 830 上是 15 对 35 fps。这颗 SoC 的 GPU 设备树是 `system-coherency = <0x1f>`（COHERENCY_NONE）。游戏的探测在我们驱动上报告 AHB 方式“GPU 看不到 CPU 写入的数据”，所以在 Mali 上，不管哪个驱动，游戏都走 CPU 拷贝（每帧约 34 MB）。这是平台限制，驱动补不上。
- **kbase 内存导出**：原来声明可导出 opaque fd / dma-buf，但 `bo_export` 没实现，`vkGetMemoryFdKHR` 一直失败。现在可导出的分配改从 `/dev/dma_heap/system-uncached` 申请，再以 UMM 导入 kbase。导入的 dma-buf 保留一份 fd，可以再导出。带 dma-buf 的 BO 通过 dma-buf 本身 mmap，所以 placed map 对它们有效；kbase 自己的内存仍不接受 MAP_FIXED。
  - 实测（exp1，回归 36/36）：游戏的探测改为“opaque / dma-buf 都能导出并映射，GPU 和 CPU 互相看得到”。开 `LARECOMP_VK_MEMFD=1` 后，游戏把 2144 MB guest heap 放进导出的内存（类型 1，coherent）。随后 svc 对 heap 里的地址做原子操作，报 SIGBUS 崩溃：这颗 SoC 不支持在非缓存内存上做原子/独占访问。换成带缓存的 `system` heap 又没有一致性。所以 GPU heap 在这个平台上，不光慢，连正确性都保证不了。默认（auto）模式不受影响：游戏仍走 CPU 拷贝，ex0a 20.94 fps，和之前一样。
- **更正：3948dae 说的“TOTK 21→28 fps”是测量假象。** 游戏的 pipeline cache（`files/cache/vk_pipelines.bin`）一换驱动就作废，exp2 和 exp1 交替跑，每轮都是冷编译。游戏在 pipeline 没编好时会跳过对应的 draw，日志里是 `skipped (shader still building)`。exp2 遇到溢出的 shader 会编两次，最重的那个在设备上要编约 45 s。基准窗口里每 2 s 跳过 1200–1700 个 draw，所以帧率顶到 30。跳过停止后（t≈100 s），帧率回到 20。缓存热了以后，exp2 跑 20.5–21.6，和 exp1 一样。以后 A/B 一律先给每个驱动跑一轮预热，再用热缓存测，并且看每 2 s 那行 `[vk] t=` 里的 `skipped` 必须是 0（`chain-exp3.sh` 里有统计）。之前和 vendor 比的 28.32 也要按这个办法重测。
- **lazy waits 在热缓存下**：开 21.19 / 21.62 / 21.28，关 21.04 / 20.51 / 21.17，约 +1.7%。
- **寄存器溢出的根因（host 回放，TOTK 的 dump 在 `tools/work/totknir/`）**：SSA spiller 把需求压到 64 之后，LCRA 还要再溢出几百轮（fs-5 395 轮，vs-1 550 轮）。每轮都要重建干涉图，所以重 shader 在 host 上要编 10–20 s。最大活跃点在循环回边块的末尾：每个溢出的 phi 都先在前驱里 load 或物化到一个寄存器，跨过这条边，再到后继里 store 回去。于是一个循环要重置几十个溢出的累加器时，块边界上就有 60 多个寄存器同时活跃。现在改成：所有前驱都只有这一个后继、源槽也不是同块其他 phi 写的槽时，直接在前驱里写进槽。效果：fs-5 的 tls 3680→2704，fills 2970→2549；vs-1 的 tls 2816→1904，fills 1795→1215；全语料 TLS 21856→19680。同时把“编两次”限制在 LCRA 不超过 64 轮的 shader 上，重 shader 的编译时间减半。spiller 自己的需求计算里，`has_spill_pcopy_reserved` 会多算 8 个寄存器，但 LCRA 并不保留这 8 个，所以把 spiller 的目标往下调（`PAN_G2_SSA_SLACK` 实验）只会更糟。
- **exp4（7f33854）热缓存 A/B**：vendor 28.69 / 28.74 / 28.12，exp4 20.72 / 20.84 / 20.47，exp2 20.87，全部 skipped=0。溢出修复对帧率没有影响。vs-1 在 host 上仍要 325 轮 LCRA。试过两种改法：按程序顺序分配，以及把 SPLIT 保留成 MOV，都没有效果（节点编号本来就接近程序顺序；失败点上真正的问题是 LD_PKA 的 128 位结果只剩 2–3 个分量还活着，却仍占着整块对齐的 4 个寄存器）。
- **游戏自带的 GPU profile**：TOTKDroid 有 `LARECOMP_GPUPROF_AT=<帧号>` 和 `LARECOMP_GPUPROF_SLOW=<ms>`。后者每 91 帧采一帧，日志里每个 pass、dispatch、present 一行 timestamp 间隔。汇总脚本 `tools/totk_gpuprof.py`，会去掉每次提交的最后一行（它一直算到下一次提交开始，含 CPU 侧空闲）。同场景各 10 帧（vendor-16 / exp4-8）：
  - 每帧 GPU 忙碌时间 vendor 8.4 ms，我们 15.4 ms。
  - 小 pass（约 104 个，< 200k 像素）2.85 → 5.09 ms；大 pass（约 36 个）3.85 → 6.35 ms；present（SMAA，1920×1080 放大到 3408×1917 写交换链）0.78 → 2.02 ms；dispatch（约 16 个）0.50 → 1.26 ms。
  - 单 draw 的 pass 拟合下来，固定开销 23 对 44 µs，每百万像素 0.038 对 0.058 ms；很小的 pass 中位数是 12 对 31 µs。也就是每个 pass 固定多约 20 µs，每帧约 140 个 pass，合计接近 3 ms，比合成测试量到的每通道差距（7.8 µs）大。
  - 寄存器溢出最重的 shader 不在热点上：过场动画里没有哪个 pass 特别突出，而是几乎每个 pass 都慢 1.5–3 倍。
  - present 每像素的耗时是 vendor 的 2.6 倍，其他大 pass 是 1.5 倍。交换链是线性（`MALI_GRALLOC_USAGE_NO_AFBC`），而且导入的 dma-buf 不带 memory group，`PANVK_G2_IMPORT_GROUP` 就是为测这个加的（默认 0）。
- **60 fps 设置**：`files/totkrecompandroid.ini` 里 `frame_rate=60` 已经开着，基准场景是过场动画，游戏自己限制在 30。

## 2.5 2026-12-08 同步指令的固定开销

- **派发微基准** `tools/vulkan_dispatch.c`（`tools/device/dispatchlat.sh`，979 MHz，1000 次 32 线程的 atomicAdd 派发，取 5 轮最好值，单位是每次派发的 GPU µs）。模式 0 不加屏障，1 是计算到计算（SHADER_WRITE→SHADER_READ|WRITE），2 是 ALL→ALL（MEMORY_WRITE→MEMORY_READ|WRITE），3 是每 4 次派发加一次模式 2 的屏障：

  | 配置 | 模式 0 | 模式 1 | 模式 2 | 模式 3 |
  | --- | --- | --- | --- | --- |
  | vendor | 0.13 | 0.94 | 1.15 | 0.37 |
  | 基线 | 2.9 | 6.0 | 23 | 9.2 |
  | `QUIET_SKIP=1` | 2.9 | 6.0 | 14.5 | 7.1 |
  | `QUIET_SKIP=3` | 2.9 | 6.0 | 8–9 | 4.9 |
  | `DISPATCH_NOSIG=1` | 0.16 | 3.15 | 19–21 | 4.6–5.3 |
  | 两个都开 | 0.16 | 3.15 | 4.7–5.2 | 1.45 |

- **SYNC_ADD 每次约 2.8 µs**：上游每次派发后都在计算队列的同步对象上做一次 deferred SYNC_ADD。去掉之后模式 0 从 2.9 降到 0.16 µs，和 vendor 一样。同步对象是 kbase 的 CSF_EVENT 内存（GPU 不缓存），开销看起来是一次固件或非缓存内存的往返。屏障本身会先排空计算队列再 signal，所以派发后的这次 signal 是多余的；`PANVK_G2_DISPATCH_NOSIG` 只对应用的 vkCmdDispatch* 生效，图形内部的计算派发和 precomp 不受影响。
- **只读缓存失效每次约 3 µs**：模式 1 去掉缓存刷新（`BARRIER_SKIP=8`）后屏障本身几乎不花时间。TOTK 每帧约 1600 次 FLUSH_CACHE2，分布在三个队列上，之前两个减少刷新的开关在游戏里都没测出收益。
- **跨队列等待的代价在被等的一方**：`QUIET_SKIP=1` 后模式 2 只剩计算队列 signal、VT 和 FRAG 各等一次，仍要 14 µs。拆开看：没人等时 4.9 µs，只有 VT 等 10.8 µs，只有 FRAG 等 15 µs。也就是说，有队列阻塞在 SYNC_WAIT 上时，计算队列每次派发会多花 5–10 µs。`QUIET_SKIP=3` 把空闲队列的等待推迟到它真正录命令（或者自己要 signal、或者 VT 进渲染通道）时，模式 2 降到 8–9 µs。
- **TOTK 热缓存 A/B（exp8，回归 36/36）**：`QUIET_SKIP=3` 21.81 / 21.27，关闭 20.79 / 20.76 FPS，约 +3.6%，skipped≤1，标题画面截图一致。GPU profile 每帧忙碌 16.85 → 16.67 ms，dispatch 1.34 → 1.12 ms，收益主要来自队列间少了互相等待。
- **每个 pass 的同步**：VT 每次 tiling 后、FRAG 每个 pass 后各做一次 SYNC_ADD，FRAG 再 SYNC_WAIT 等 VT。等这两个同步对象的只有屏障和 FRAG 对 VT 的等待；共享 scoreboard 接管后者以后，两次 SYNC_ADD 都可以省掉（`PANVK_G2_PASS_NOSIG`）。`tools/device/passlat.sh`（`vulkan_tiles` 64×64，每帧 600 个 pass，979 MHz，每 pass µs）：

  | 配置 | 无屏障 | 附件屏障 | LOR 型屏障 |
  | --- | --- | --- | --- |
  | vendor | 5.3 | 6.6 | 16.7 |
  | 基线 | 13.3 | 15.3 | 33.9 |
  | 共享 SB | 11.9 | 13.5 | |
  | 共享 SB + PASS_NOSIG=3 | 7.0 | 11.5 | 26.3（加 QUIET=3） |
  | 再加 LAZY 规则的 VT→FRAG 推迟 | 7.0 | 11.5 | 16.0 |

  附件屏障（COLOR_ATTACHMENT_OUTPUT→同阶段，只有附件写）多出的时间全在 FRAG 自等上一个 pass。vendor 不排空，RUN_FRAGMENT2 前只有 SHARED_SB_DEC，靠 `FLAGS_3 = 0x43`（`IRD serialize = Image region`、`IRD tile writeback wait`）和 IRD 缓冲指针让硬件按区域保序。我们没设 FLAGS_3，IRD 指针的含义也还不清楚。带 SHADER_READ 且目标含顶点阶段的屏障（LOR）vendor 也排空。**更正**：TOTK 的屏障目标只有片元阶段，vendor 不排空，见 2.6。
- **四个开关一起**（exp11，回归 36/36）：TOTK 21.91 / 21.90 / 22.09 对 20.95 / 20.89 FPS，约 +5%，截图一致。GPU profile 每帧忙碌 16.85 → 14.27 ms，单 draw pass 固定开销 48.8 → 39.2 µs，每百万像素 0.069 → 0.057 ms，dispatch 1.34 → 0.97 ms。exp12 起 `SHARED_SB`、`PASS_NOSIG=3`、`QUIET_SKIP=3`、`DISPATCH_NOSIG` 默认开启，属性设 0 可关。

## 2.6 2026-12-08 AFBC CRC、LOAD pass、TOTK 屏障对

- **AFBC 写回慢一倍是 CRC 造成的测量差**：`vulkan_tiles` 写噪声（每帧内容相同）时 vendor 0.84 ms、我们 1.55–1.63 ms。两边 tile 大小（4096 px、16 KiB）、AFBC 布局（16×16、YTR、tiled header）一致，差别是 vendor 在 AFBC 目标上开 CRC，跳过内容没变的 tile。我们在 v14+ 上关了 AFBC CRC。`PANVK_G2_AFBC_CRC=1`（exp13，默认关）后噪声 898 µs、tiles.frag 1850–1903 µs，和 vendor 持平；回归 36/36。TOTK 热缓存：开 21.86（skipped=17）/ 21.59，关 22.17 / 22.14 FPS，游戏画面每帧都在变，CRC 只增加开销，保持关闭。
- **LOAD pass**：`vulkan_tiles` 加了 `MALI_G2_TILES_REPEAT_LOAD=1`（第一个之后的 pass 用 LOAD_OP_LOAD）。64×64 每 pass：vendor 6.3 µs（有无屏障相同），我们 13.8 µs（有无屏障相同），清屏 pass 无屏障时我们 6.9 µs。多出来的是 `cmd_init_render_state` 给每个 LOAD pass 自动加的“附件写→片元采样读”屏障：排空片元队列再失效纹理缓存。TOTK 77% 的 pass 颜色是 LOAD，92% 深度是 LOAD。
- **TOTK 的屏障对**：诊断日志（seq1）里几乎每个 pass 前都是 `ALL_COMMANDS→片元阶段（MEMORY_WRITE→MEMORY_READ|WRITE）` 加 `片元阶段→片元阶段（附件写→SHADER_READ|附件读写）`。`MALI_G2_TILES_TOTK_BARRIER=1` 复现这一对：vendor 每 pass 6.4–6.6 µs，和没有屏障一样；我们 17.6 µs（CLEAR）/ 19.9 µs（LOAD）。
- **vendor 怎么做**（`tools/work/vendor-snap/totkb-vendor-decoded.txt`，x86 版 csdecode 用 `wsl-csdecode.sh` 编、`wsl-decode.sh` 解）：片元队列两个 pass 之间没有 FLUSH_CACHE2，也没有等全部迭代器，只有几条 `SHARED_SB_DEC`。RUN_FRAGMENT2 的 `FLAGS_3` 是 `IRD serialize = Image region`，第一个 pass 还带 `IRD tile writeback wait`（0x43，之后 0x03）。IRD 缓冲指针是本 pass 所有输出缓冲的地址，按 Z 头、S 头、CRC 基址、颜色头顺序紧排；只采样的纹理不在里面。推测硬件按图像区域让后面的读等前面的写回，所以片元到片元的屏障不需要排空。我们从没设过 FLAGS_3 和 IRD 指针。

## 2.7 2026-12-08 IRD（`PANVK_G2_IRD`，默认关）

- **实现**（eeb204d、81c06f8）：位 0 每个 pass 按 vendor 顺序填 IRD_BUFFER_POINTER_0..10（Z、S、CRC、颜色目标地址），`FLAGS_3 = Image region`，命令缓冲第一个片元任务加 `IRD tile writeback wait`；分层、多平面的 pass 不填。位 1：只在片元之间排序的屏障（没有别的队列等 FRAG、不需要 L2/LSC 维护、不涉及 HOST、主命令缓冲、之前没有片元着色器写存储）不排空片元队列，推迟到下一个 pass；那个 pass 只有在和上次排空以来所有片元任务写同一组目标时才跳过排空。位 2（=7）不做这个检查，和 vendor 一样，**不安全**，只测量。诊断打开时每 5 s 一行 `irdstat`。
- **`tools/vulkan_ird`**（1920×1080，8 轮，跨 tile 镜像采样）：模式 0 写后读（RAW），模式 1 先采样再覆写（WAR）。`IRD_BARRIER=none` 时 IRD 关闭必错，说明测试能抓到冒险。
  - RAW：IRD 打开后即使没有屏障也 bad=0，硬件确实按区域让后面的读等前面的写。
  - WAR：TOTK 式屏障下，vendor 和不检查目标的 IRD（3/7，exp14）都错（14–39 万像素）；`ALL_COMMANDS→ALL_COMMANDS` 屏障下 vendor 正确。也就是 vendor 在 TOTK 这种屏障上本身就有 WAR 冒险。exp15 起位 1 加了同目标检查，WAR 正确。
  - 回归 36/36（IRD=3，exp14、exp15）。TOTK 截图正常。
- **TOTK 结果**：每秒约 4200 个 pass、1.1 万次屏障。能放宽的屏障约 1 万次/s，保留的约 2600 次/s（有别的队列等 FRAG）、290 次/s（其他）。但**每个 pass 的目标都和前一个不同**（`pass=same0/diff4220`），所以写后读安全的 IRD=3 等于把排空挪到下一个 pass 开头，帧率 22.0 对 21.7–22.2，没有收益。不检查目标的 IRD=7 也只有 22.3–22.4。
- **`BARRIER_SKIP=2` 的 24 fps 不是 IRD 能拿到的上界**：skip 后的修正循环会把等 FRAG 的 VT、计算等待一起去掉（recstat 里 x01 从 1600/s 降到 0，x21 从 2050/s 降到 465/s），这部分不安全。IRD=1 + skip=2 是 23.6–23.7，单 skip=2 是 23.9，IRD 本身约 1% 开销。
- **位 3：IRD tile writeback wait 代替排空**（exp17/18，`PANVK_G2_IRD=11`）：目标不同、且上次排空或 writeback wait 之后只有一个片元任务在途的 pass，设 FLAGS_3 的 `IRD tile writeback wait`，不在命令流里排空；其余情况照常排空。exp18 加了“一个任务”的限制（只验证过它能让任务等直接前驱）。
  - `vulkan_ird` 模式 0/1/2（2 是屏障前有两个任务在途）在 work=64/512 下全部 bad=0；IRD=7 在模式 1、2 都错。vendor 在模式 2 正确。回归 36/36（exp17、exp18）。TOTK 截图正常。
  - passlat（64×64，每 pass µs，IRD 0→11）：附件屏障 9.85→5.57（vendor 约 6.6），TOTK 屏障加 LOAD 17.91→11.46，只有 LOAD 的内部 preload 屏障 11.97→6.78，LOR 型屏障 14.10→14.17（不变），无屏障 5.53→5.61（位 0 约 1.5%）。
  - TOTK：irdstat `wb` 约 2700/s，`diff`=0。exp17 三对交替 22.40/22.43/22.66 对 22.08/22.14/22.04（+1.9%），exp18 两对 21.97/22.66 对 21.96/22.00。
  - 仍默认关：LOR 真实场景还没测（需要人进地图）。LOR 测完没有退化，就可以把默认值改成 11。
- **GPU profile**（`LARECOMP_GPUPROF_SLOW=1`，各约 10 帧，exp19）：IRD=11 时小 pass 4.63→4.14 ms/帧，单 draw pass 固定开销 39.7→34.5 µs，很小的 pass 中位数 25→17 µs。

## 2.8 2026-12-08 交换链导入的 memory group、线性目标

- `PANVK_G2_IMPORT_GROUP`（6913a66，默认 0）：dma-buf 导入时带 memory group，kbase 拒绝就不带重试。设 10 时 kbase 接受（没有报错），回归 36/36。TOTK 22.21/22.52 对 22.11/22.00，GPU profile 的 present 1.78（0）对 1.95（10）ms，看不出收益，保持 0。
- `vulkan_tiles` 加 `MALI_G2_TILES_RENDER_LINEAR=1`（线性颜色目标）。1920×1308，979 MHz，单帧 µs：tiles.frag 线性 vendor 710、我们 636；写噪声线性 vendor 94、我们 325，非压缩 93 对 132。vendor 写噪声几乎不随格式变，多半又是对每帧相同的内容做了 CRC 跳写回，不能直接说明 present 慢的原因。

## 2.9 2026-12-08 屏障只读缓存失效按目标阶段（`PANVK_G2_INV_BY_STAGE`，默认关）

- **原因**：`collect_cache_flush_info` 只按子队列的阶段过滤目标访问，不看屏障本身的目标阶段。TOTK 那对屏障的目标只有片元阶段，但 SHADER_SAMPLED_READ 顶点和计算着色器也能做，于是 VT 和计算队列每个屏障各发一次 FLUSH_CACHE2（只读缓存失效）并等它完成。按 Vulkan 规则，目标阶段不在这个子队列上就不需要可见性操作。
- **改法**（c20cfff）：选项打开时目标访问按 `子队列阶段 & 屏障目标阶段` 过滤；HOST 相关的维护不变。
- passlat（64×64，TOTK 屏障加 LOAD，IRD=11，µs/pass）：11.47 → 8.35（vendor 当天 4.97）；再加 `FRAG_IMPLICIT_INV`、`FLUSH_DEDUP` 8.37，没有额外收益。LOR 型屏障 14.17 → 13.81（vendor 14.08）。
- 正确性：vulkan_ird 模式 0/1/2（TOTK 屏障，w512/w64）全部 bad=0，tiles-load 通过，回归 36/36（ird=11 + inv.by.stage=1）。
- TOTK（ird=11 为基线，交替三轮，日志 FPS）：开 22.91 / 22.68 / 22.76，关 22.47 / 22.73 / 22.40，约 +1%，标题画面截图正常。

## 2.10 2026-12-08 时间戳查询链只在真正推迟过时间戳时遍历

- **原因**：`CmdEndRendering` 只要命令缓冲写过时间戳查询（`contains_timestamp_queries`）就调用 `handle_deferred_queries`，在三个子队列上各遍历一次 `render.ts_chain`（约 29 条指令：LOAD_MULTIPLE、WAIT、BRANCH、STORE_STATE……）。LOR 每帧都在 render pass 外写时间戳（帧计时、FSR 计时），这条链永远是空的，但每个 pass 都要白走一遍。它还让计算子队列在下一个屏障里不再算“静默”（QUIET_SKIP 要求自上次 signal 后没有新指令），于是 FRAG 又多等一次计算队列。诊断里看到的 `cqwrite before=beginpass d=29` 就是这段。
- **改法**：新增 `deferred_timestamps`，只有在 render pass 内写、且推迟到 pass 结束的时间戳（`panvk_cs_defer_timestamp`）才置位；执行二级命令缓冲时并入主命令缓冲。`CmdEndRendering` 改用它判断（RESUMING 的情况不变）。
- passlat（64×64，979 MHz，µs/pass，IRD=11 + INV_BY_STAGE=1）：TOTK 屏障加 LOAD exp20 9.60 → exp21 6.37，vendor 6.33；无屏障 6.82 → 6.26。LOR 型屏障 15.65 → 15.78，vendor 16.61（vendor 也排空）。不设属性时 TOTK 屏障仍是 16.36，所以 IRD=11、INV_BY_STAGE=1 的默认值要改。
- 回归：exp21 不设属性、ird=11 + inv.by.stage=1 都是 36/36。
- **LOR 1.2.0 游戏内**（`lorbench.sh`，979 MHz，同一存档进图，30 s 预热、60 s 采样，两边都开 ird=11 + inv.by.stage=1，交替三轮）：exp21 29.69 / 29.63 / 28.82，exp20 25.26 / 27.29 / 25.53，约 +13%。

## 2.11 2026-12-08 IRD=11、INV_BY_STAGE=1 改为默认；LOR 1.2 的屏障对

- **默认值**（1dc9adf、0b6ce75）：`PANVK_G2_IRD` 默认 11，`PANVK_G2_INV_BY_STAGE` 默认 1；设 0 关闭。
- TOTK（exp23，979 MHz，交替三轮，日志 FPS，skipped≤1）：默认 21.64 / 21.70 / 21.38，属性设 0 后 20.65 / 20.08 / 20.70，约 +5%。回归 36/36。
- **LOR 1.2 的屏障对**：每个 pass 之间是 `700>1780 : 500>fa0`（附件写 → 附件读、片元 shader 读、TRANSFER），紧接 `1780>700 : 1520>780`。dst 里的 TRANSFER 让计算子队列等 FRAG，所以第一个屏障里 FRAG 有等待者，IRD 放宽走不到（keep=waiter）。`vulkan_tiles` 的 `MALI_G2_TILES_LOR2_BARRIER=1` 复现这一对。
- passlat（64×64，979 MHz，µs/pass）：LOR2 屏障 vendor 11.17，exp23 19.22，exp23 属性设 0 为 18.86；再加 REPEAT_LOAD：vendor 10.75，exp23 19.68。每 pass 多约 8 µs，按每帧约 160 个 pass 算约 1.3 ms。
- LOR 游戏内 vendor 59.3 fps（60 封顶，GPU 一直满载，约 16.4 M 周期/帧），我们约 29 fps。按三角形数归一的计数器：GPU_ACTIVE 1.44 倍，片元线程 1.34 倍（多出来的基本是 late-ZS kill，LZS_TEST 2.1 倍），指令发射 2.05 倍（CVT 2.5、LD_PKA 2.6、SFU 2.6、LS 读 3.6 倍）。主要差距在 shader 侧，不在屏障。
- **IRD 位 4**（3725fec，默认关，`ird=27` 打开）：第一个屏障有等待者时也放宽，FRAG 的 signal 挂在 fragment 迭代器 scoreboard 上异步完成。passlat LOR2 屏障 18.50 → 9.48 µs/pass（vendor 10.7–16.3），vulkan_ird、tiles-load、回归都通过。但游戏里不快：LOR（979 MHz，交替三轮）默认 28.40 / 28.14 / 26.53，ird=27 27.14 / 27.47 / 29.68，看不出差别；TOTK 日志 FPS 默认 21.99 / 22.04 / 21.80，ird=27 21.29 / 21.41 / 21.27，慢约 3%。所以保持默认关闭。
- **early-ZS 直方图**（LOR 游戏内，约 34 万次 draw）：Force Late 的只有 shader 写深度的约 6%，这是 Xenos shader 真的导出了深度（`oDepth`），去不掉；其余是 early 或 weak early（`zs_always_passes`）。原厂 3812 个片元 shader 里写深度的是 40 个，我们 3851 个里是 32 个，判定逻辑一致。
- **LOR shader 结构**：发布的 shader 包用 push constant 里的设备地址读常量（`vk::RawBufferLoad`），每个 `XeConst`、`xeFlags` 都是一次全局 load。片元 shader 静态指令里 CSEL 22%、FCMP 12%、ICMP 11%，LOAD 只有 2.8%。大头是 `XeDecodeTexture`：每次采样按 uniform 的 `info` 字做 4 个通道的 gamma 分段解码（`XeGammaToLinear`）、偏置和重排，被 `nir_opt_peephole_select`（limit 64）全部拍平，每个像素都把每条分支算一遍。原厂静态指令数和我们差不多（1.03 倍）。
- **`PAN_G2_UNIFORM_IF=N`**（编译器实验开关，默认 0）：条件 uniform、分支体至少 N 条指令的 if 不拍平。开关值并入 `pipelineCacheUUID` 和磁盘缓存 key。N=8 时回归 36/36；LOR 计数器（各自预热后）每三角形指令发射 -10%、DIVERGED 减半、SFU -29%，但每三角形 GPU_ACTIVE 不变（1.01）；LOR 帧率 29.74 vs 29.84，TOTK 日志 FPS 21.42 vs 21.49。算术不是瓶颈，所以保持关闭。
- **计数器重算**（窗口实际 37.1 fps）：Tiler 的三角形、可见图元、剔除数和原厂完全一样，但片元端光栅化的图元 1.29 倍，tile 1.49 倍，quad 1.24 倍，片元线程 1.34 倍，late-ZS kill 2.2 倍。同样的负载放到 `vulkan_tiles` 里（1920×1080，深度、discard、深度拒绝），两边的 quad、tile、线程和 GPU 时间都一样。所以这些差别来自 LOR 在两个驱动上实际执行的工作量不同。
- **真正的原因：LOR 的纹理 info 特化**。LOR 会为每个 pipeline 异步编译一份纹理 info 用 specialization constant 特化的版本，编好之前 draw 用的是通用版本，也就是 `XeDecodeTexture` 全量 CSEL 的那种。原厂在 77 s 时 1628 个变体全部编完（cv.log：`built=1628 building=0`）。我们到 114 s 只编完 1699 个里的 452 个（cx.log）；连 LOR 的 pipeline 缓存命中的那次（k8）也是 83 s 才编完 763 个，每个约 105 ms。所以之前所有 LOR 测量里，我们大部分 draw 跑的都是通用 shader。原厂驱动有自己的磁盘 shader 缓存。Mesa 在 Android 上默认不开磁盘缓存，而 `lorbench` 用 force-stop 结束 LOR，LOR 来不及保存自己的 pipeline 缓存，所以每次启动都要重新编译。另外 LOR 在我们这里会打开 graphics pipeline library 路径（原厂报 unsupported），但只用于绘制时缺 pipeline 的情况（67 个）。
- **改法**（exp26，验证中）：Android 上从 `/proc/self/cmdline` 取包名，把 Mesa 磁盘缓存放到 `/data/user/0/<包名>/cache`（`disk_cache_set_default_dir`，之前只有 Xclipse 的钩子，panvk 没调用）。`MESA_SHADER_CACHE_DISABLE`、`MESA_SHADER_CACHE_DIR` 仍然优先。

## 2.12 2026-12-08 LOR 的 late-ZS、拷贝和深度预载

- 完全特化、缓存预热后（cnt26）按三角形归一：光栅化 quad 1.23 倍、TEX_FILT 1.23 倍、TIB 写入 1.20 倍，但 BLEND_ISSUE 1.01 倍；LZS_TEST 2.07 倍、LZS_KILL 2.17 倍；early-ZS 测试只多 13%；FRAG_PTILES 1.48 倍。每帧多出约 2.2 M 个 quad，各自做一次纹理读取和一次 late-ZS，但不出颜色。
- **`PANVK_G2_ZS_EXP`**（c7084d6，默认关）：写深度的 shader 保留 early kill。LOR 里写深度的 draw 全部是 `depth_layout=ANY`、比较函数 LEQUAL，没有 stencil 和 depth bias，所以位 0（按保守深度方向）不生效。位 1 无条件 early kill 时 LZS_TEST 不变，但这不能说明 late-ZS 跟写深度的 shader 无关：update 仍是 late，而且位 1 这一轮没开诊断，没确认它真的生效。LOR 写深度的 shader 是 Xenos 真的导出了 `oDepth`（例如 `saturate(varying*c0+c1)`），推不出保守方向。
- **copy_image**：LOR 每帧把 1920×1308→1920×1280、720×853→648×430、672×430→642×430 的 RGBA16F AFBC 图做子区域拷贝，走图形管线。`vulkan_copybench`（979 MHz）单次拷贝：1920×1280 我们 289–293 µs、原厂 267–328 µs；小图我们 68 µs、原厂 55 µs。基本持平，不是差距来源。`PANVK_G2_SKIP_OPS`（只测量）跳过 `clear_attachments` 会让游戏内容整个变掉（每帧三角形只剩 22%，60 fps），不能用来分账。
- **深度预载**：v15 上 ZS 预载 frame shader 用 `PREPASS_ALWAYS`，每个 tile 都跑；颜色预载用 `INTERSECT`。LOR 大量 pass 是深度 LOAD（`z=1 zload=0`）。新开关 `PANVK_G2_ZS_PRELOAD`（默认 0）：1 用 `PREPASS_INTERSECT`，2 用 `INTERSECT`，只预载有图元的 tile；没有图元的 tile 不回写，内存保持原内容。clean tile 写入时退回 `PREPASS_ALWAYS`（TSIX-2033）。
- **exp30 结果**：深度 LOAD 正确性（`vulkan_tiles`，D32S8/D24S8/D32，有无 scissor，回读深度和模板，原厂作对照）三种模式全部通过；`zs.preload=1` 回归 36/36。两次运行的场景不同（每帧三角形 59.8 k 对 53.3 k），所以按每个三角形归一：光栅化 quad 216 → 172（原厂 175），LZS_TEST 84 → 40（原厂 40.5）。也就是说 cnt26 里多出来的 quad、线程和 late-ZS 是深度预载在没有图元的 tile 上跑出来的。“原厂只在有图元的 tile 上预载”是从计数器推出来的，没有解码原厂的 FBD 核实。但每帧 GPU_ACTIVE 和 FRAG_ACTIVE 不变，帧率也不变：LOR 默认 28.10 / 29.80，开关 28.22 / 28.52；TOTK 日志 FPS 默认 21.81 / 22.50 / 21.97，开关 21.63 / 21.70 / 21.83。所以保持默认关闭。合成测试里几何铺满所有 tile，两种模式和原厂一样，复现不出这个差别。
- **对齐 quad 之后剩下的差距**（原厂 cv 对 exp30 `zs.preload=1`，每帧）：GPU_ACTIVE 1.60 倍，FRAG_ACTIVE 1.60 倍，指令发射 1.98 倍（CVT 2.33、FMA 1.65、SFU 2.60），LS_MEM_READ_SHORT 3.61 倍，EXEC_STARVE_ICACHE 4.04 倍，EXEC_MSG_STALLED_LSC 7.6 倍；纹理操作数 1.04 倍，片元线程 1.0 倍。线程数和纹理量相同而指令多一倍，静态指令数却只差 1.03 倍，说明差在动态执行路径（分支）和每线程的常量读取。LOR 的常量全部用 `RawBufferLoad` 从 push constant 里的地址读；原厂推测由 pilot 程序预先写进 FAU（见 2.2），这是未公开的硬件机制。
- **片元 shader 没有寄存器溢出**：exp29 的 diag 里 44 个 FS 全部 `tls=0`，只有 7 个 VS 有 TLS。所以多出来的 LS 读来自常量读取，不是溢出重载。
- **BDA 常量读取（2026-12-09）**：`fixtures/tiles_bda.frag` 用 push constant 里的 64 位地址（`MALI_G2_TILES_BDA=1`，偏移 8）每像素读 N 个 vec4，读法和 LOR 的 `RawBufferLoad` 一样。`device/bdabench.sh`：1920×1308、9 pass、锁 979.2 MHz、两轮。N=0/16/32 时原厂 1.77 / 1.60–1.90 / 2.41 ms，exp30 1.81–1.91 / 2.85 / 5.06 ms；UBO 版本原厂 1.58–1.85 / 2.37 ms（N=16/32），exp30 2.71–2.78 / 5.02 ms。原厂读 BDA 常量和读 UBO 一样便宜，每多 32 个 vec4 原厂加约 0.65 ms，我们加约 3.2 ms，约 5 倍。说明原厂对 push constant 地址读取也做了预载（或有等效的便宜路径），FAU 预载对 LOR 有上界收益。注意：用 `MALI_G2_TILES_BINDING` 时计算 shader 必须用 `tiles_sample_b2.comp.spv`，否则原厂驱动 page fault。

## 2.13 2026-12-09 push constant 指针常量预载进 FAU（PAN_G2_BDA_PUSH）

- **做法**：编译时把“64 位 push constant 指针 + 常量偏移”的 32 位全局读取改成读 FAU 字（`g2_promote_bda_consts`，在 `lower_load_push_consts` 之后），记录要拷的字段（`panvk_shader_fau_info.promo[]`，随 shader 缓存序列化，开关进缓存 key）。draw 时指针值已知，命令流先批量 `LOAD_MULTIPLE` 再 `STORE_MULTIPLE` 写进这次 draw 的 FAU 缓冲（`g2_copy_promoted_consts`），每个 draw 都重拷。空指针的字段在 CPU 上填 0。开关：位 0 片元、位 1 顶点、位 2 允许分支里的读取。
- **LOR 的地址形式**：`pack_64_2x32_split(iadd(lo, imm), hi)`，lo、hi 是两条单独的 32 位 push constant load，偏移只加在低半上。exp34 起能识别。exp34 诊断（`bda.push=3`）：片元 86.5 k 次全局读取里 77.6 k 被提升，顶点 103 k 里 50.7 k；剩下的是分支里的读取和动态下标。
- **合成测试**：`bdabench` 每像素 16 个 vec4 从 2.80 ms 降到 1.4–1.9 ms，和原厂持平，输出不变。原厂在 N=0/32 时 LS 读次数不变（计数器，减去 Wallpaper Engine 动态壁纸的后台负载），确认原厂也把这类读取放进了 FAU。
- **LOR 结果：不提升**。计数器 f0 对 f3（`bda.push=3`）按每帧：LS_MEM_READ_SHORT 减少 38%，但三角形和 tile 多 15% 的同时 FRAG_ACTIVE 也只多 14%，即每 tile 片元耗时不变；MCU_ACTIVE、TILER_ACTIVE 多约 60%（每个 draw 前的拷贝和两次 LS 等待拖慢顶点/tiler 队列）。帧率 A/B（60 s、两轮）：默认 26.57 / 29.96，`=3` 28.22 / 27.40，`=7` 24.88 / 27.81，差别在噪声内。没有 device lost 或 page fault。
- **结论**：常量读取不是 LOR 片元的瓶颈，开关保持默认关闭。这是第三个“计数器对齐原厂、帧率不动”的改动（另两个是 `PAN_G2_UNIFORM_IF` 和 `PANVK_G2_ZS_PRELOAD`）。
- **测量注意**：平板空闲时 Wallpaper Engine（`io.wallpaperengine.weclient`）一直在用 GPU，`counter_percore` 空闲也抓到 GPU_ACTIVE 约 1.9 亿、FRAG_PTILES 280 万。之前合成测试的计数器（`cntiles.sh`、`tiles-vendor/exp24`、RGBA16F 的 `t97-*`）都是在程序跑完后才抓，抓到的是这份后台负载，**作废**。合成测试抓计数器要让负载覆盖整个 6 秒窗口（`tilescnt.sh` 加足帧数），再减空闲基线。壁纸被遮住时停止（Settings 在前台空抓 GPU_ACTIVE 约 200 万），所以 LOR 全屏时的计数器不受影响。LOR 的 bench 有一个约 2 fps 的未控变量：`busy979=0.0%` 的轮次（q0a、q3b、s0b）都是 29.7–30.0，其余平均 27.6。GPU 有两个频率域 `gpufreq_core`（锁 979.2 MHz）和 `gpufreq_top`（不锁，userspace governor，见 2.14），lorbench 现在多打一个 `top_mhz`（采样平均）。A/B 前还要确认缓存热了：日志里 `building=` 必须是 0（f0 那轮还在编译，f0 对 f3 的计数器不干净）。

## 2.14 2026-12-09 LOR 原厂基线、tile 数、AFBC CRC、BDA 复测

- **原厂基线**（vc，锁 979.2 MHz，同一场景，每帧三角形 31.6 万和我们一样）：59.7 fps，每帧 GPU_ACTIVE 16.4 M 周期（16.8 ms，core 负载 99%）。我们 26.2 M（26.7 ms），帧间隔 32–38 ms，GPU 空闲 20–30%，core 负载 71–94%。原厂/我们每帧：FRAG_ACTIVE 1.66 倍、ITER_FRAG_ACTIVE 1.6 倍、EXEC_ISSUE_SLOT_ANY 2.06 倍、EXEC_STARVE_ICACHE 3.98 倍、EXEC_MSG_STALLED_LSC 7.3 倍、COMPUTE_ACTIVE（顶点）3.5 倍、TILER_ACTIVE 2.4 倍、MCU_ACTIVE 6.25 倍、L2 外部读写 1.36 倍。原厂有 FRAG_QUADS_HSR_BUF_EZS_UPDATE 和 FRAG_MAIN_PASS_STALLED_BY_PRE_PASS，我们是 0。
- **FRAG_ACTIVE 不是工作量**：FRAG_ACTIVE ÷ ITER_FRAG_ACTIVE 我们 14.9、原厂 14.6（16 个核），它基本是片元迭代器墙钟时间乘以核数。之前“每 tile 片元周期两边相同”只是巧合。
- **每帧 pass**（`lor-pass34.log`，诊断打开，4.8 s 内 107 帧）：每帧约 113 个渲染通道，按 16×16 算渲染区域合计 77 万个 tile。主要是 1920×1308 / 1920×1280 的颜色和深度 pass，另有 3408×2272、1760×1792 的深度 pass 和若干 640–720 的小图。工具 `tools/work/passstat.sh`。
- **tile 数来源是 tile buffer 预算**：G2 登记的 tile buffer 是 32 KiB，RGBA16F 目标得到 2048 px 的 tile；原厂用 4096 px。`PANVK_G2_TIB_SIZE=65536` 后，`vulkan_tiles` RGBA16F（`tib64cnt.sh`，Settings 在前台，负载覆盖抓取窗口）每 quad 的 PTILES 从原厂的 1.79 倍降到 0.97 倍，输出和原厂一致；LOR（tc0 对 tc1）每帧 PTILES 29.4 万 → 19.7 万（原厂 19.6 万），但 FRAG_ACTIVE 0.98、GPU_ACTIVE 0.99，时间不变。第四个“计数器对齐、时间不动”的改动，保持默认 32 KiB。
- **AFBC CRC 在 LOR 无效**：`PANVK_G2_AFBC_CRC=1`（k0 对 k1）每帧 PTILES、TIB 写入、L2 外部写都是 0.98–1.00。
- **BDA 复测**（exp34b，三个配置各自预热到 `building=0`）：g0 对 g1（`bda.push=1`）同一场景，LS 读 0.55，FRAG_ACTIVE 0.99，GPU_ACTIVE 0.98。帧率三轮 h1 29.34 / 29.10 / 28.03、h0 27.79 / 26.56 / 26.68，但每轮都是 h1 先跑；CRC 那组同样是先跑的偏快（27.85 / 29.86 对 27.85 / 27.92），所以这点差距当作顺序偏差，不当作收益。
- **`gpufreq_top`**：governor 是 `userspace`，由 `vendor.xring.hardware.perfflinger.service` 管（`schedgenius` 写 core 的 `linked_freq_disable`、`user_valid`）。sysfs 标称值：原厂跑 LOR 时 top 约 979 MHz，我们 238 MHz。但 GPU_ACTIVE × fps 在我们的抓取里是 572–812 M/s，高于 238.7 MHz，所以 238 只能当标称值看。`LOR_TOP_HZ=979200000` 锁 top（ot1）后每帧 TILER、COMPUTE、GPU_ACTIVE 和没锁的 g0、k1 一样，看不出影响。
- **64 KiB 帧率**（t 组，轮换顺序）：开 30.29 / 26.88 / 28.18，关 29.80 / 26.84 / 29.81，无差别，dmesg 无错误。
- **变频敏感度**（只改我们自己的 core 频率，exp34 默认）：748.8 对 979.2 MHz（频率比 0.765），每帧 ITER_FRAG_ACTIVE 周期 0.91–0.93，GPU_ACTIVE 0.90–0.93，TILER_ACTIVE 0.71–0.82，顶点 COMPUTE_ACTIVE 0.67–0.78。片元大部分随 core 时钟走（核内执行为主），tiler 和顶点更多受别的东西限制。原厂 vf7/vf9 的 GPU_ACTIVE × fps 都是 979 M/s，748.8 MHz 那次 core 锁频可能没生效，不能作参照。
- **排除**：我们自己的几轮之间 EXEC_STARVE_ICACHE（56–70 M）、EXEC_MSG_STALLED_LSC（5.5–7.6 M）、顶点 COMPUTE_ACTIVE（39–49 M）、TILER_ACTIVE 都摆动 25% 左右，每帧 GPU_ACTIVE 不动，所以它们都不是片元时间的瓶颈。默认配置五次抓取 GPU_ACTIVE 26.2–27.4 M/帧，单对 5% 以内的差别分辨不出来。
- **CPU 采样**（`simpleperf record -p <LOR> -e cpu-clock`，15 s）：驱动只占 LOR 进程 CPU 的 7%，`GPU CmdProc` 约 0.3 个核、`Guest Main` 约 0.35 个核，没有线程跑满；`Guest 82beca90` 主要在自旋、nanosleep 和取时钟。测量时整机可用内存只有约 470 MB，swap 用了 5.3 GB。
- **帧率波动在空档里**：GPU 时间各轮都是 26–28 ms，空档（1/fps − GPU 时间）在 `busy979=0.0%` 的轮次是 5.6–5.8 ms，约 10% 的轮次是 7.9–10.9 ms，`dynamic/util` 同一轮里也在 71 和 94 之间翻。`gpufreq_usage` 不是连续计时（原厂运行时 5 s 内一行不变），lorbench 现在打印 `usage=` 各频点的增量。在途数为 1 时帧时间约等于 CPU 段 + GPU 段；原厂 GPU 时间约等于帧间隔，CPU 和 GPU 完全重叠。
- **按 pass 归因**（exp35，`PANVK_G2_FRAG_SKIP=W*10000+H`，只测量，默认关）：渲染区域等于 W×H 的 pass 片元范围缩成一个 tile，tiler 不变，看每帧 ITER_FRAG_ACTIVE 少多少；每帧 TRIANGLES 必须不变。
  - 结果（x0 对各项，每帧，x0 片元迭代器 23.6 M 周期）：**1920×1280**（每帧约 13 个：8 个颜色 LOAD 的游戏 pass、5 个 copy_image 目标）片元 −6.8 M（−29%，约 6.9 ms），PTILES 只少 15%，帧率 39；**3408×2272**（每帧 2 个颜色 LOAD）−3.7 M（−15.5%），quad 只少 3%，每 quad 成本约平均的 5 倍，帧率 40；1760×1792 深度 −4%；720×853 −3%。三角形数都不变。**1920×1308** 跳过后三角形只剩 23%（游戏逻辑变了，像遮挡查询或读回），不能用。x0b（第二次默认）+4%，在噪声内。
  - copy_image 1920×1280 每帧 5 次、单次约 0.29 ms（`vulkan_copybench` 和原厂持平），所以 1920×1280 那类里约 5.5 ms 在 8 个游戏 pass 里。
  - 帧间空档的两种状态（`obs.sh` 每秒采样）：x0（26.5 fps）core 负载约 70%，`gpufreq_usage` 979 行每秒加约 110；x0b（29.8 fps）负载约 82%，这一行整段不变。每秒约 110 次和每帧 3–4 次提交对得上，推测前一种状态 GPU 在提交之间空闲或下电（`idle_hysteresis_time` 300 µs、`mcu_shader_pwroff_timeout` 50），唤醒有延迟。哪次启动落在哪种状态，原因还没找到。
- **测量注意**：帧率的轮次先后偏差约 1–2 fps，A/B 要轮换顺序；判断收益看每帧 GPU_ACTIVE、ITER_FRAG_ACTIVE（重复性 2% 以内），不只看帧率。诊断时 core 负载用 `gpufreq_core/dynamic/util`，`tools/work/topsample.sh` 每 2 s 采一次。

## 2.15 2026-12-09 差距集中在 LOR 自己的全屏后处理 shader

- **按 pass 类对账**（exp35 跳过结果对原厂 vc，每帧）：我们比原厂多 8.58 M 片元迭代周期。跳过 3408×2272 少 3.66 M，跳过 1920×1280 少 6.78 M，两类合计是多出部分的 122%。也就是说，这两类之外的工作我们和原厂整帧差不多。这两类也占了多发指令的 87%、SFU 的 113%、LS 读的 88%、CVT 的 60%、`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS`（原厂 93、我们 339 万）的 70%。
- **每类用哪个 shader**（exp37 诊断，`device/passstat2.py`，endpass 行带 draw 数和片元 shader 的 bytes:regs）：1920×1280 RGBA8 每帧 7 个 pass，5 个是 128 字节的小 shader，另外两个是 17664:64 和 18176:48；3408×2272（交换链尺寸，非 AFBC）每帧 2 个，18176:48 和 1408:32；960×640 RG32F 用 37376:48。字节数 ÷8 对得上 `work/fsdump` 里的 fs-3、fs-1、fs-2（还有同类的 fs-4）。这几个就是 `fixtures/lor-pipeline-stats-compare.txt` 的 worst 列表，我们的静态指令数是原厂（main+pilot）的约 3.6 倍；全帧 1.03 倍是被 Xenos 翻译的 shader 平均掉的。
- **shader 内容**：fs-3/fs-4 的参数块是 projection、extent、raster、radius、strength、mode、debugView，每像素 32 次 texelFetch。每次采样前都在自己的小 if 里重新读 UBO 里的 extent（LD_PKA）、F32_TO_S32、算 1/extent（FRCP）；HLSL 的 `&&` 编成了分支加 phi，分支里有 UBO 读，所以 peephole select 拍不平。fs-4 的 106 次 UBO 读里 95 次和别处重复。原厂把这类只依赖 uniform 的计算放进 pilot shader，每个 draw 算一次。
- **`PAN_G2_HOIST`**（703980a，默认 0；位 0 片元，位 1 其它阶段；开关值并入编译器 key）：在 `bi_optimize_late` 开头，把不在入口块、来源都已在入口块（或是常量）且不发散的 UBO/push constant 读取和 ALU，**至少出现两份相同**的才提到入口块，再 CSE 合并，重复到没有可提的。常量不单独提升，只给被提升的指令复制一份（常量合并后会一直占寄存器：第一版 fs-1 从 48 涨到 64 个寄存器）。replay（字节，前/后）：fs-4 18176→15616，fs-3 17664→15488，fs-2 37376→34048，fs-1 18176→17920（寄存器 48 不变），Xenos 的 fs-30、fs-12 不变。
- **LOR 结果：不提升**（exp39，各自预热到 `building=0`，计数器按每三角形归一，h1/h0）：GPU_ACTIVE 1.016、ITER_FRAG_ACTIVE 1.015、指令发射 1.017，LS 读 0.79，但 DIVERGED 1.63、SFU 1.15。fps：默认 h0b 27.88；开关 h1 30.69、h1b 27.93，在已知的 2 fps 波动内（h0 的 fps 行丢了）。开关保持关闭。这是第四个"计数器向原厂靠拢、时间不变"的改动：这几个 shader 慢，不在重复算 uniform。
- **静态对比要打折**：`work/pstats/pipeline-stats.txt` 里 fs=3ac7c51f7e4e6dd4 原厂 main 是 Arithmetic 592（FMA 188、CVT 379、SFU 25）、Texture 14、寄存器 48 分配 / 38 使用、Load Store 0（pilot 里 18）；我们 ALU 2248、Texture 32、寄存器 52。纹理数都对不上，而 compare 是按出现顺序配对的（584 个 key 变体数不一致），可能比的是不同特化版本，3.6 倍不可靠。
- **下一个线索**：`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS` 原厂每帧 93、我们 339 万，70% 在这两类 pass 里，即我们的 texelFetch（TEX_FETCH）走 direct path，原厂基本不走。可以在 `vulkan_tiles`（tiles.frag 本身就是 texelFetch）里对比 TEX_FETCH 和 nearest 采样的 TEX_SINGLE，看原厂和我们各自的耗时和这个计数器；其次是寄存器 64（fs-3、fs-4）对占用率的影响。
- **合成测试注意**：`vulkan_tiles` tiles.frag、LOAD、9 pass，1920×1308 我们 1.6–2.0 ms、原厂 1.4–1.8 ms；3408×2272 我们 8.1–8.4 ms、原厂 4.6–4.8 ms，线性和 AFBC 目标一样。每 pass 要读一张同尺寸纹理再写回，3408×2272 下完全受带宽限制，而测试纹理内容规律、容易压缩，所以这个差距不能直接当成 LOR 3408×2272 pass 的原因。
- **工具**：`tools/build_helpers.py` 的 `build_android_replay` 可以在 WSL 里对着 `driver/build-android` 链出 `replay_nir_android`，推到平板上用 `BIFROST_MESA_DEBUG=shaders` 看最终 MIR。

## 2.16 2026-12-09 寄存器需求刚过档位（PAN_G2_RA_TIGHT，待平板验证）

- **需求**（`PAN_G2_RA_STATS` 现在打印 `demand=`，即 SSA 阶段测出的寄存器需求）：fs-1 33（分到 48 档）、fs-2 42（48）、fs-3 49 和 fs-4 49（64）、fs-30 57（64）。几个重的后处理 shader 都是比档位多 1 个。
- **`PAN_G2_RA_TIGHT=N`**（dbd8244，默认 0，进编译器 key）：v15 片元 shader 需求在 (32, 32+N] 或 (48, 48+N] 时封顶再编一次，SSA 溢出多留 4 个寄存器余量（用默认余量时 LCRA 自己再溢出，fs-1 要 35 条溢出/回填，多留后 14 条），溢出加回填不超过 4N 条才换用。
- **离线结果**（WSL x86 `replay_nir`，50 个 LOR 片元 shader，N=4）：fs-1、fs-39 从 48 降到 32；fs-6、fs-15、fs-18、fs-20 从 64 降到 48，各多 32 字节 TLS；fs-3、fs-4 硬压要 180 条以上回填，自动放弃。
- **另一种 RA 前排序**（d1479fd，同一个开关）：超过 32 个寄存器的片元 shader 再用 `g2_sched_mode=1` 编一次，取档位低的。单独用这种排序时 fs-30、fs-41、fs-45、fs-48 从 64 降到 48，但 fs-24、fs-32 从 48 升到 64，所以两种都编。合起来 N=4 时 10/50 个降一档、没有升档；fs-3、fs-4 两种排序都是 49。安卓构建 exp42，LOR A/B 脚本是 `work/chain-tight.sh`（属性 `debug.mesa.pan.g2.ra.tight=4`）。
- **要先确认的前提**：第 3 节已记录"片元 shader 用 48 寄存器档位，游戏里没有收益"，那次已经把 fs-1、fs-2 从 64 降到 48；这次 10 个降档里 8 个也是 64→48，新的只有 fs-1、fs-39 的 48→32。v15 上档位和占用率、耗时的关系没有测过。所以加了只测量用的 `PANVK_G2_FS_REGS_MIN`（只往上取整，同一个二进制按更高档位跑）：`chain-tex.sh` 里 fetch32 按 0/48/64 各跑一次，`chain-tight.sh` 里 LOR 全部片元 shader 声明 64 跑一次（r64）。r64 不比 t0 慢，就说明降档帮不了 LOR，不必再看 RA_TIGHT 的 fps。chain-tight 第一步是开关下的诊断运行，用 endpass 的 `fs=bytes:regs` 确认平板上真的降到 32（主机 replay 和平板的字节数本来就不完全一样）。判断用每帧 ITER_FRAG_ACTIVE、GPU_ACTIVE，不用 fps（同设置两次 30.69 / 27.93）。
- **texelFetch 对照**：`fixtures/tiles_fetch32.frag`、`tiles_samp32.frag`（32 次 texelFetch 对同位置 nearest textureLod），SPIR-V 已放进同步目录，脚本 `work/chain-tex.sh`，1920×1280 和 3408×2272，exp41（开关默认关）对原厂。

- **平板结果（exp42，同日，979.2 MHz）**：
  - **LOR 寄存器档位无效**（计数器按 fps 归一到每帧）：
    - 全部片元 shader 声明 64（r64/t0）：GPU_ACTIVE 0.98、ITER_FRAG_ACTIVE 0.99；EXEC_WARP_REG_BLOCKS_3_5 ×3.75，说明开关生效了。
    - RA_TIGHT=4（t1/t0）：GPU_ACTIVE 1.00、ITER_FRAG_ACTIVE 1.01；3_5 块 warp ×0.25，出现溢出读写（LS_MEM_*_FULL ×6–11）。
    - fps（t0 25.79、r64 26.44、t1 29.68、t0b 26.86、t1b 26.50）在噪声内。
    - RA_TIGHT 保持关闭。这是第五个"计数器变了、时间不变"的改动。r64 下仍有 55% 的片元 warp 停在最低档，可能是开关没覆盖的 frame shader（`panvk_vX_cmd_frame_shaders.c:253`）。
  - **vulkan_tiles fetch32/samp32**（render_median，9 pass）：
    - 1920×1280：我们 3.0–3.2 ms，原厂 2.75–2.9 ms。
    - 3408×2272：我们 8.9–9.1 ms，原厂 7.5–7.7 ms。
    - fetch 和 samp 差不多。fetch32 按 0/48/64 档：3.01–3.15 / 3.10–3.18 / 3.17–3.19 ms。
  - **这组合成测试不能用来判断 shader 质量**（`tilescnt.sh`，600 pass）：每秒 FRAG_SHADER_THREADS 只有满屏应有的约 3%，TEX_FILT/线程约 3.4（shader 有 32 次采样），GPU 占空比约 17%。原厂几乎不写显存（L2_EXT_WRITE 0.5M 对 44M），应是每帧输出相同、被 CRC 跳过了写回。所以 texelFetch direct path 这条仍算未测；要重测得先改 fixture：全覆盖、不 LOAD、每 pass 输出不同，按线程数归一。

## 2.17 2026-12-09 两类慢 pass 是两种问题；平板测试暂停，转离线检查

- **用户决定**：平板测试先停，goal 取消。改做离线开发和逻辑验证：全量驱动逻辑检查、理论性能优化，并对照最新上游 panvk。
- **数据**（每帧 = 计数器 × 316000 / TRIANGLES；原厂用 `vf9-cnt.json`，我们用 `x0`、`t0`；脚本 `work/pertri.py`）。跳过某类 pass 后减少的量：

  | | 1920×1280 | 3408×2272 |
  |---|---|---|
  | ITER_FRAG_ACTIVE | −6.74 M | −3.68 M |
  | 发射指令 | −284 M（原厂整帧 380 M） | −73 M |
  | 发射 ÷ EXEC_CORE_ACTIVE | 2.68 | 1.24 |
  | 外部读 / 写 | −48% / −60% | −1% / −12% |
  | L2_EXT_W_STALL | −4% | −43% |

  整帧：我们 2.24，原厂 1.81。也就是 1920×1280 这类是指令发射打满，3408×2272 这类是在等（写侧 L2 停顿；每条写消息约 12 次写查找，别处和原厂约 3.2）。
- **含义**：
  - 1920×1280：描述符层面的开关（纹理 interleave、预载 kill 模式、TE、dithering）救不了发射打满的 pass，只能减少实际执行的指令。跳过这类少掉的线程里每线程只有 3.1 次纹理采样、34.5 条指令，说明 32 次采样的路径大多被分支跳过，静态指令数不代表执行路径。下一步要拿到实际 UBO 值，在 `replay_nir` 里代入折叠后再看剩下什么。
  - 3408×2272：唯一的线性颜色目标（交换链，gralloc NO_AFBC）。先做只测量的"照常着色但丢弃写回"，把着色和写回分开。
- **外部内存不是瓶颈**：每帧外部读写 1.35 倍，和线程数 1.35 倍一致；RRESP 延迟分布和原厂一样；按每秒算原厂的外部流量是我们的 1.7 倍。
- **排查出的未测差异**（子代理，原厂描述符都来自 64×64 或 1920×1080 的合成抓包，LOR 本身没有原厂描述符抓包）：
  1. 纹理描述符 `Texel interleave`：我们 AFBC 纹理全是 true（`lib/pan_texture.c:1346`、`:1409`），原厂 25 个全是 false。证据只有 fetch32 合成（每次纹理操作的取数饥饿 1.04 对 0.65），LOR 里只有 1.24 倍。
  2. 3408×2272 线性目标（见上）。
  3. 颜色预载 kill 模式：我们 FORCE_EARLY（`panvk_vX_cmd_frame_shaders.c:722-725`），原厂 Weak Early 且允许被 kill。
  4. Transaction elimination 覆盖：FRAG_TRANS_ELIM 原厂 73.5k、我们 20.8k（开 AFBC_CRC 也只有 34.4k）。限制在 `pan_desc.c:120`、`panvk_image.c:499`、`:513`。只省写，预期时间收益小。
  5. FBD/RT 小标志：我们每个 RT 都开 dithering（`pan_desc.c:1125`、`:1147`），原厂关；原厂开 blend 的 Inf/NaN/负零抑制。
- **r64 下 55% 的低档 warp** 是 frame shader（预载），`panvk_vX_cmd_frame_shaders.c:250-254` 是唯一没被 `PANVK_G2_FS_REGS_MIN` 覆盖的片元 SPD。约等于每帧 1.2 亿预载像素，但 ZS_PRELOAD=1 去掉这部分 quad 后时间不变。
- **`TEX_CFCH_NUM_DIRECT_PATH_OPERATIONS`**：fetch32 合成里两个驱动都是 0，所以不是 texelFetch 编码造成的；要看慢 pass 的输入纹理是线性还是 u-interleaved。

## 2.18 2026-12-09 离线审计：对照上游 panvk、逻辑检查、理论优化（全部未上平板）

**这一节的改动都只做过编译和主机 replay，没有在平板上跑过。** 平板回来先做本节末尾的检查单。

- **上游对照**：导入点约为上游 `3e7b0b6313`（2026-10-16），对照到 `65315b5`（2026-12-09），其间 264 个提交改 `src/panfrost`。克隆在 WSL `/root/mesa-upstream`，`tools/work/upstream/show.sh <hash>` 导出单个提交。
  - 上游的新默认编译器 Kraid（Rust）不支持 arch ≥ 15，Android 构建也没有 Rust。结论：按需把单个 pass 移到我们的 C 后端。
  - 上游没有我们缺的热路径优化；屏障、同步方面我们的开关比上游多。
  - 已移植（默认生效）：
    - `37a0836` 编译器 5 个：`45ea3ed8c`、`763ae2afa`、`4be8828ef`（helper 分析）、`ea40598a6`、`13ebbc00a`。**更正**：提交说明写 replay 输出不变，实际 fs-8、fs-23、fs-28 里部分 `TEX_SINGLE` 多了 `.skip`，这是 helper 依赖修正的预期结果。
    - `32100ca` panvk 12 个：`ec7b2f322`、`75217eabf`、`0a65740a9`、`e90d50892`、`c1584b1bb`、`0ac3efa9f`、`c309b6126`、`fc930002f`、`087e1fe4e`、`25e1e2397`、`a2de3317a`、`13835ddc2`。
    - `151c40e`：`aa0c65155`（fpow 常数指数）、`1fe05a796`（向量化前 CSE）、`bf4721021`。
  - 没移植：`141f953e8`（tiler OOM 时保留 FBD，依赖 `34ce9f05b`）、`63454ef4e`（inline uniform block 跨 binding）、`764198392`/`8222022a7`（maxUniformBufferRange 2 GiB，原厂也报 2 GiB）、`332f1a891`（blend shader 的 sample_id）、`a0d593804`（compute max_threads；`STATUS-2026-10.md:506` 记过相关闪退，不能默认开）。
- **导入方改动**（第三方移植相对上游基线）：号称的“更快 draw”只编进 JM（v9）路径，v15 不走；BC 纹理模拟在 arch > 7 上不启用。v15 默认路径上没发现确定的 bug。
- **逻辑检查，已修**：编译器缓存 key 漏了 `PAN_G2_RESCHED`、`PAN_G2_SSA_SLACK` 且截断（`151c40e`）；`maxGeometryShaderInvocations` 在不支持几何着色器时报 1，改成 0。
- **逻辑检查，没修，记录在案**：
  - `panvk_DestroyImage` → `pan_kmod_kbase_csf_wait_idle`（`panvk_image.c:980`、`kbase_kmod.c:2990`）没有超时。
  - `kbase_kmod.c:2647` 和 `kbase_import_dmabuf`（`:840-856`）的错误路径有泄漏。
  - `MAX_INFLIGHT` 的等待不看超时返回值（`gpu_queue.c:1753`）。
  - SHARED_SB：计数器溢出（和 QUIET_SKIP 位 1 一起）、出错不上报（会卡住而不是 DEVICE_LOST）、tiler OOM 时卡在 `SHARED_SB_DEC`。
  - IRD=11 是整个 job 放宽还是按区域放宽，没测过；导入的 dma-buf 没有 CPU cache 同步。
  - kbase 每次提交开头的 flush 去掉后（`39fd585`）理论上有竞争：一个环跑完 N 立即开始 N+1，另一个环还在跑 N，只剩提交结束时的 clean+invalidate。要两帧共用同一个 64 字节行才会出错（UBO 最小对齐 16）。当时去掉是实测的收益，panthor 也不做，保持现状。
  - `PAN_G2_HOIST`（默认关）把 `if` 里的 `load_ubo` 提到入口块时只查 `ACCESS_VOLATILE`，没查能否推测执行；v9+ 上描述符读取也是 `load_ubo`，`if (i < count) x = ubos[i]` 提出来后越界下标也会读。要用就先改成只提 push constant 和常量偏移的读取。
  - `v15_encode` 生成器遇到 v14 有而 v15 没有的字段时直接丢掉，不报错。
  - 小开销：`g2_emit_ird_state`（`cmd_draw.c:4761`）每个 pass 发 11 条 MOVE + FLAGS_3；kbase 事件线程每 2 ms 一次 dup/close（`kbase_kmod.c:2491`）；`bi_pressure_schedule.c:500`、`bi_ra.c:1538,1607` 每次编译都 `getenv`；只换 vertex buffer 也会连带重建片元的 driver set 和资源表（`csf/panvk_vX_cmd_draw.c:454`、`:608`，上游也这样，只费 CPU）。
  - 顶点 shader 里读 vertex ID 的那条 MOV 不能溢出：`bi_ra.c` 里“覆盖率寄存器的 MOV 不溢出”的判断不看阶段，而 vertex ID 和覆盖率是同一个寄存器号。放开后 TOTK vs-10 的 TLS 624 → 432、指令 3392 → 3376。这会改默认输出，没动，留作线索。
  - `PAN_G2_RA_TIGHT`（默认关）封顶到 32 时，溢出循环会把刚失败的 32 寄存器分配再做一遍（`bi_ra.c:1546` 对 `:1573`）；`PAN_G2_SSA_SLACK` 设得过大时 `bi_ra.c:1514` 会下溢；`panvk_physical_device_can_use_afbc` 没算 v15 的深度规则和 3D 图像，会多报。
  - 潜在问题（按代码阅读）：blend shader 从 r29（v14 的 r61）读 sample ID，但片元 shader 的寄存器分配没有保留它，寄存器用满时会被覆盖。`PAN_G2_PRELOAD_DIRECT` 模式下改成保留。
- **未测的性能线索**（都要平板）：
  - 交换链和 AHB 图像被强制 linear（`panvk_android.c:430-448`、`panvk_physical_device.c:561-563` 加 `NO_AFBC`），3408×2272 的写侧停顿 pass 正是这个目标。导入方是为 Exynos、联发科的 gralloc 加的，没在 XRing 上验证过。开关已写，见下面的 `PANVK_G2_WSI_AFBC`。
  - 深度/模板带 mip 或数组时不用 AFBC（`panvk_image.c:241`），来自早期调通阶段，没有记录原因。
  - tiler hierarchy mask 写 0（上游注释说硬件会当成 0xAC，和原厂值相同，v15 未验证）。
- **原厂 shader 当对照**：`tools/v15_trace_shaders.py` 在 `libtrace_ioctl` 抓包（`tools/work/tr-vendor`、`vendor-snap`）里找 v15 shader 代码并用 `isa-v15.xml` 解码，共 52 个 shader、2896 条指令（样本小，以内部和 compute shader 为主）。看到的：
  - 片元 shader 开头没有搬寄存器的 MOV，第一条指令直接读 r2（位置）；`BLEND` 的覆盖率操作数是 r0，颜色放在 r2 或 r4 开始的寄存器。
  - `CSEL.u32` 带 gt、lt 条件的有 245 条（共 346 条 CSEL），原厂把整数比较并进了 CSEL；样本里没有 `CSEL.f32`。
  - 698 条读 FAU 的非消息指令里，没有一条读两个 uniform 槽，也没有零加两个 FAU 字。
- **`PAN_G2_PRELOAD_DIRECT`（默认 0，进编译器 key）**：v15 把片元输入放在 r0–r4（覆盖率、sample、位置、图元标志、帧参数）。我们沿用 v14 的寄存器号（v15 上是 r26–r30），每个片元 shader 开头用 2–3 条 MOV 搬过去（LOR 50 个片元 shader：40 个 2 条，10 个 3 条）。
  - 账（估算）：假设 `EXEC_INSTR_*` 按 warp 计一次（每 warp 4 个线程），我们每帧 13.6 M 个片元 warp，开头的 MOV 就是 27–41 M 条 CVT，占我们 CVT 的 14–21%（191.6 M），占和原厂 CVT 差距（114.5 M）的 24–36%。frame shader（预载）很短，占比更高：原厂的预载 shader 到 `BLEND` 为止是 4 条指令（`BLEND` 后面还有 4 条调 blend shader 的指令，是否执行没有确认）。
  - 实现：`bi_preload_reg` 在 v15 上直接返回 r0–r4；blend shader 的颜色输入挪到 r8–r11 / r12–r15；blend shader 不写 r0、r1；片元 shader 全程保留 r1，`BLEND` 的覆盖率固定在 r0；打包时不再发开头的 MOV。SPD 的预载掩码不变（50 个 LOR 加 7 个 TOTK 片元 shader 开关前后逐个比过）。只影响片元和 blend shader：13 个 TOTK 顶点 shader 开关前后二进制一致；构建时预编译的 shader 都是 kernel 阶段，不受影响。
  - 主机 replay（50 个 LOR 片元 shader）：全部编过；解码后 `ATEST` 读写 r0，`BLEND` 覆盖率 r0、颜色 r8，形式和原厂一致。静态指令数 106768 → 106797：开头少 110 条，别处多出一些 MOV；fs-12 因为少一个寄存器多溢出了 252 条（去掉 r1 保留就没有）。32/48/64 档 0/9/41 → 1/6/43。每个 warp 必走的是开头那几条，多出来的 MOV 是否在常走路径上要平板测。
  - blend shader 这一侧主机上测不到，只能上平板（logic op、MSAA 加 blend shader、多 RT）。
- **`PANVK_G2_WSI_AFBC`（默认 0）**：打开后 kbase 上不再给交换链加 `MALI_GRALLOC_USAGE_NO_AFBC` 和 composer usage，gralloc 给什么布局就按什么导入。usage 只改交换链，AHB 图像（`android_ahb_image_usage`）照旧要 linear。只确认能编译，XRing 的 gralloc 会给什么、原厂在交换链上用不用 AFBC 都不知道。预期要压低：2.17 的合成测试里 3408×2272 线性和 AFBC 目标耗时一样。
  - 布局来源：先问 IMapper 5/4 的元数据（modifier、plane layout），问不到才解析 ARM 的 handle（`u_gralloc_fallback.c`，只认 Exynos、联发科两种）。平板的旧 logcat（`work/eden-test45`）里是 `Using IMapper v5 API`，没有出现过 handle 解析的日志，所以 XRing 上走的是元数据这条路。
  - 打开时会拒绝的情况（交换链创建失败，没法事后要回 linear）：modifier 是 AFBC 但不在 `PAN_SUPPORTED_MODIFIERS` 里（CBR、DB、BCH、USM、64×4 这些我们没实现的标志；TILED 不带 SC 按带 SC 算），或者 `panvk_image_can_use_mod` 不接受（比如交换链带 STORAGE usage）；按 modifier 算出的布局比 dma-buf 大；handle 布局不认识（默认是当 linear 猜，开关下改成拒绝；这一条对所有走 handle 解析的 buffer 生效，包括 AHB 导入）。
  - 每个交换链 buffer 打一行 `panvk: swapchain buffer … modifier … row pitch … layout … buffer …`。AFBC 导入不是严格模式，头部行跨度按图像宽度算，不取 gralloc 的 pitch；两者不一致时打 `AFBC header row stride` 警告，画面会斜。
  - 没法离线确认的：元数据给 AFBC buffer 报 modifier 0 的话发现不了，画面会花；gralloc 的 AFBC body 起始位置和 Mesa 算的是否一致（Exynos 上不一致但能用，因为读的一方按头部里的偏移走）；HWC 直接扫描我们写的 AFBC 是否正常；BGRA 请求在 ARM gralloc 里按 RGBA 存。
  - 平板上的顺序：先只看日志里的 modifier（是不是 AFBC、哪一种），画面对了再测 3408×2272 那个 pass 的 `GPU_ACTIVE` 和写侧停顿计数。
- **`PAN_G2_FUSE_CSEL`（默认 0，进编译器 key）**：`m = FCMP/ICMP(a, b)`、`d = CSEL.eq(m, 0, x, y)` 且 m 只用一次时并成 `d = CSEL.cmp(a, b, y, x)`（`va_fuse_cmp_csel`）。
  - 50 个片元 shader 静态指令 107216 → 87520（−18.4%），47 个有变化；但两类慢 pass 用的 fs-1、fs-2、fs-3、fs-4 几乎不变（fs-1 −0.7%，其余 0），fs-30 −18%、fs-12 −13%。48 档的 shader 9 → 5（升到 64 档，按 2.16 档位不影响时间）。融合后一条 CSEL 要读三个 FAU 字的情况多出 3179 处，各补一条 MOV（已算在上面的数里）。
  - `CSEL.f32` 默认输出里从没出现过，v15 上没跑过。`test_v15_encode.py` 加了 f32/s32/u32 × 6 种条件的编码测试，和 `isa-v15.xml` 一致；`gtlt`、`total` 两种条件不融合。能不能在硬件上跑要平板确认。
- **FAU 规则（结论：不做）**：
  - 上游 Kraid 说 v14 起一条指令可以读两个 uniform 槽。给校验器加开关后，50 个 shader 只少 4 处修补，其余完全一样，开关已删。原因是 `2d693c0` 已经把同一条指令的常量放进同一个槽。
  - 真正在起作用的是“零也占一个 FAU 字”：3245 处修补（合并后约 1663 条 `MOV`）都是零加另外两个字。Kraid 说 v12 起零不占，但原厂样本里没有这种指令，v15 上没有证据。
- **没覆盖到的**：gallium 一侧；compute dispatch 和预编译 shader 路径里有没有在 `cs_if`/`cs_while` 里取 builder（延迟等待会变成有条件的）。队列、kbase kmod、timeline 模拟、间接 draw、`PAN_G2_BDA_PUSH`、延迟等待见 2.19。本节所有结论都没有运行时验证。
- **平板回来后的检查单**（按顺序）。平板用的驱动要从当时的 HEAD 重新构建，不要用 exp43–exp54（只是编译检查）：
  1. 正确性回归：`fb1741a` 对当前 HEAD（17 个上游修复、3 个移植、2.19 的修复默认生效）。出问题时注意 `01f7f9b` 里有两处互不相关的改动（间接 draw 标脏、屏障冲等待），要按改动块分开排查，不能只按提交二分；`d0635cf` 是同步对象的代号。
     - 两个针对 2.19 修复的用例，只在 PC 上用 NDK 编译过，没在平板上跑过，先在 `fb1741a` 上跑一遍看它们能不能抓到原问题：
       - `vulkan_draw <driver> instbase.vert.spv instbase.frag.spv instbase`（已加进 `test_android.py`）：两个 firstInstance=5 的间接 draw 后接一个同状态、base 都是 0 的直接 draw，顶点 shader 同时检查 push constant、`gl_InstanceIndex` 和按实例步进的属性。左半红、右半绿算过，出现蓝色说明直接 draw 用了间接 draw 留下的数据。
       - `MALI_G2_COMPLETION_REUSE=1 vulkan_completion <driver> 16 64 1048576`：每帧两次重叠的提交 signal 同一个 semaphore，各取一次 sync file。第二次拿到 -1 而它的 fence 还没完成记一次 `early`，有 `early` 就是 `COMPLETION_REUSE_FAIL`；`overlapped=0` 时输出 `INCONCLUSIVE`，说明负载太轻没形成重叠，要加大参数。先跑 36 项回归，再进 LOR、TOTK 看画面。编译器 key 多了几项，旧的着色器缓存全部失效，测帧率前先预热（看 skipped=0）。
  2. `PAN_G2_PRELOAD_DIRECT=1`：回归、`MALI_G2_TEST_LOGIC_OP=1 vulkan_draw`（blend shader）、MSAA、多 RT、alpha test（discard），再测 LOR 帧率和每帧 `EXEC_INSTR_CVT`。
  3. `PAN_G2_FUSE_CSEL=1`：回归加 LOR 画面，先确认 `CSEL.f32` 结果对，再看计数器。
  4. `PANVK_G2_WSI_AFBC=1`：先看 logcat 里每个交换链 buffer 的 modifier 和有没有拒绝、警告，再看画面，最后测 present pass。交换链创建失败就关掉，改做 RT_NOWRITE 测量把着色和写回分开。
  5. IRD 乒乓测试（渐变加 `1-uv` 采样，3 个 pass 来回，对 IRD=3）；SHARED_SB（`PANVK_G2_TILER_MAX_CHUNKS=8`，300 个以上无屏障 pass）。
  6. 2.17 的未测差异清单（Texel interleave、颜色预载 kill 模式、dithering）；fs-1、fs-3 的实际 UBO 值。

## 2.19 2026-12-09 补充审计：队列、kbase kmod、间接 draw、延迟等待（离线，未上平板）

两个只读审查分别读了 2.18 没覆盖的部分。修掉的三处我对着代码核实过，只确认能编译（exp51–exp54）；没修的各条是审查的阅读结论，我没有逐条复核。前两处修复默认生效，是我们自己写的改动，不是上游移植，也不带开关，平板回归时要单独留意。

- **修了**：
  - `d0635cf` kbase 同步对象没有归属：完成回调无条件 signal 提交时记下的 handle。应用每帧复用同一个 semaphore、每帧一次带 signal 的提交时，第 N 帧的回调会把已经 reset、交给第 N+1 帧的对象标成已完成，并关掉它的 fence fd；present 导出得到 -1，合成器不等 GPU。现在对象每次状态变化换一个代号（`ks_obj.gen`），回调只标记代号没变的（`pan_kmod_kbase_sync_signal_submitted`）。LOR、TOTK 踩没踩到不知道。
  - 间接 draw 之后 `VERTEX_FAU`、`VERTEX_SRT` 停在每个 draw 副本的后面，而且副本里是间接参数。后面紧跟一个状态相同、firstVertex 和 firstInstance 都是 0 的直接 draw 时什么都不脏，会读到副本后面的内容。上游同样。现在间接 draw 后把 `VS_PUSH_UNIFORMS`（顶点 shader 用 first_vertex / base_instance 时）和 `VB`（按 draw 复制了描述符时）标脏。
  - 屏障里 signal 之前冲掉本子队列挂着的延迟等待，原来只在 `g2_plan.defer` 时做。`PANVK_G2_LAZY_WAITS=1`（默认 0）下会出现先 signal、后补等待，B1（片元→顶点）加 B2（顶点→计算）这样的链会断。现在 LAZY_WAITS 打开且屏障不是有条件的时候也冲。默认路径（LAZY_WAITS=0）的条件和原来完全一样；有条件的屏障不冲，因为冲出来的等待只在走到的分支上执行，而且调用方在 scratch 寄存器里留着值。
- **没修，默认路径**：
  - 每个带 signal 的提交都先建一个内核 fence：两次 `KCPU_QUEUE_ENQUEUE`、一个 sync_file fd、每个 handle 一次 dup。fd 只有导出（present、`vkGetFenceFdKHR`）和合并时才用。可以改成导出时才建。估计每次提交几十微秒。
  - 等导入的 sync file（acquire 的 fence 还没到）时在提交线程里每 1 ms 轮询一次，同时让本来能在 GPU 上等的同组等待也改成 CPU 等。可以把两类等待拆开，对外部 fd 用 `poll()`。触发频率不知道。
  - `vkWaitSemaphores` 用 `WAIT_ANY` 等两个以上 timeline semaphore 时空转（模拟的 timeline 没有 `wait_many`）。上游行为，目标应用用不用不知道。
  - 只有 signal 的提交（`vkQueueWaitIdle`、只带 fence 的提交）也走完整的三个 ring 加 KCPU fence。
  - `PANVK_G2_INV_BY_STAGE`（代码里默认是开，2.9 写的“默认关”是当时的状态）下只有读的一方做只读缓存失效，而且在它等生产方之前做；quiet-defer 把等待推后，却不像 LAZY_WAITS 那样在等待之后重做失效。计算或顶点 shader 采样上一个 pass 刚画的图时可能读到旧的缓存行。是否真有问题取决于 `RUN_FRAGMENT` 自带的失效发生在什么时候，代码里看不出来。
  - 同一进程两个 VkDevice 共用一个 kbase fd 时各有一个事件线程，一个可能读走另一个的出错通知。
  - `patch_vs_attribs` 每个按实例步进的属性用约 31 步加法和分支做乘法，间接 draw 且 firstInstance 非 0 才走。
- **没修，开关默认关**：
  - `PAN_G2_BDA_PUSH`：片元 shader 的提升常量在顶点/tiler 子队列上拷，目标阶段是片元的屏障不让这个子队列等，会拿到旧值；只排除 volatile/coherent，不看 shader 自己写不写内存；bit 2 把分支里的读提到无条件，越界保护失效；每个 draw 都重新分配并拷贝。要再用先解决这几条。
  - `ks_transfer` 把提交中的对象拷给另一个对象时不带 `external`，没有 fd 就没人 signal 它。kbase 上走不到。
- **测不出来的**：事件线程从 seqno 到位到 `csf_wait` 返回的延迟。in-flight 是 1，这段延迟直接变成两次提交之间的 GPU 空闲，可能比上面几项都大。平板回来值得量一次。

## 2.20 2026-12-09 平板回来：2.18 检查单第 1 步

- 驱动：exp55 = HEAD `9a62abf`；基线用平板上已有的 exp42（`fafc349`，驱动代码和 `fb1741a` 只差默认关的 `PANVK_G2_FS_REGS_MIN`）。平板无线调试端口换成了 34275，`st-send.sh`、`tablet-st-scan.sh` 已改。
- 回归（`work/chain-exp55.sh`）：exp42、exp55 都是 36/36，dmesg 无 page fault / reset。
- 两个 2.19 用例都能抓到原问题，修复后通过：

  | | exp42 | exp55 |
  |---|---|---|
  | `vulkan_draw … instbase` | FAIL，128/256 像素对，中心蓝 | PASS 256/256 |
  | `MALI_G2_COMPLETION_REUSE=1 vulkan_completion … 16 64 1048576`（两次） | FAIL，early=64/64 | PASS，early=0，overlapped=64 |

  也就是 exp42 上每帧复用 semaphore 时，第二次导出的 sync file 每帧都拿到 -1（合成器不等 GPU）。
- 两个编译器开关的合成正确性（`work/chain-syn55.sh`，exp55）：`PAN_G2_PRELOAD_DIRECT=1`、`PAN_G2_FUSE_CSEL=1` 各自回归 36/36，`vulkan_draw` 的 texture、vertex_store、fragcoord、drawid、instbase 全过，`MALI_G2_TEST_LOGIC_OP=1`（logic op 一定走 blend shader，`panvk_vX_blend.c` 的 `blend_needs_shader`）三种设置都过。LOR 结束画面三种设置都正常。没测到：MSAA 加 blend shader、多 RT。
  - `vulkan_draw` 的 native、texture_native、texture_ahb 模式在 `adb shell su -c` 下卡在 `AHardwareBuffer_allocate`（exp42 一样），是运行环境的问题，不是驱动。
- `PANVK_G2_WSI_AFBC=1`（`work/chain-afbc55.sh`）：LOR 的 10 个交换链 buffer 全是 `3408x2272 format 37 modifier 0x0 row pitch 13632`，即去掉 NO_AFBC 后 gralloc 照样给 linear；没有拒绝、没有警告。这个开关对 LOR 没有作用，2.18 检查单第 4 步结束。（toybox grep 不认 `\|`，链里的过滤没打出来，是事后 `logcat -s MESA` 看到的。）
- **LOR 帧率分两种状态**，A/B 必须按状态分组：`busy979≈10%`（`gpufreq_usage` 979 行每秒在涨）的轮次约 27 fps，`busy979=0.0%`（这一行不动）的约 30 fps，哪一轮落在哪种状态和驱动、开关无关。另外：换驱动库会让 LOR 的管线缓存失效（`building` 上千，跳 draw，帧率虚高），exp42 和 exp55 不能交错跑，要分块、每块先预热；PD/FC 只改编译器 key，可以交错。
  - 979 MHz 锁频，采样窗口内 building 都是 0（`work/chain-lor55.sh`、`chain-lor55c.sh`）：

    | | 慢状态 | 快状态 |
    |---|---|---|
    | exp42 | 28.14 / 27.88 / 27.77（另一轮 33.33 离群） | 29.84 / 29.91 |
    | exp55 | 26.85 / 26.77 / 26.79 / 27.68 / 25.89 / 27.90（均值 26.98） | 29.83 |
    | exp55 + PRELOAD_DIRECT | 26.89 / 28.18 / 26.78 / 26.85 | 29.98 / 29.97 |
    | exp55 + FUSE_CSEL | 27.21 / 28.24 / 27.07 / 26.95 / 27.42 | 30.27 |

  - **两种状态的来源是 CPU 频率，不是 GPU 下电**（都只测量，跑完恢复）：
    - GPU 电源（`work/chain-pm55.sh`、`chain-pm55b.sh`，exp55）：`power_policy=always_on` 30.18 / 27.73 / 28.32，`idle_hysteresis_time` 5 ms 28.45 / 27.33 / 29.88，`mcu_shader_pwroff_timeout` 5 ms 29.94 / 29.93，两者都 5 ms 28.01 / 28.00；同期默认 26.63 / 26.80 / 29.94 / 27.82 / 29.92。都不能稳定进入快状态。`gpufreq_usage` 不跳只说明 GPU 没下电，是结果不是原因。
    - 采样（`work/chain-st55.sh`，每秒读各簇 `scaling_cur_freq`）：LOR 的线程都在 4–7 号核（policy4，硬件上限 3.69 GHz）。26.7 fps 的轮次 policy4 平均 556 MHz（最低档），28 fps 的轮次 810–1120 MHz。在途数为 1 时 CPU 线程多半在等 GPU，负载看起来低，调频器（`xres`）就把这簇压在最低，CPU 段变长，GPU 再跟着空等。
    - 锁 policy4 下限（`work/chain-cpu55.sh`）：默认 27.74 / 27.96 / 29.82，1.4688 GHz 32.42 / 30.67 / 30.67，2.1312 GHz 31.64 / 31.73 / 31.62。只要不停在最低档就有约 +10%，再往上没有差别。perf HAL 会动态改 `scaling_min/max_freq`（链结束时读到过 3686400），写这两个值只适合测量。
    - 原厂对照（`work/chain-vst55.sh`）：原厂 59.07 / 59.61 fps，policy4 平均 2428 / 2671 MHz，GPU util 94–99%，还有一个 `mali-compiler` 线程常驻 30–45%；同期 exp55 26.62 / 26.71，policy4 556 MHz。两种驱动下 LOR 都没有 hint session（`dumpsys performance_hint`），原厂的高频来自更高的帧率和后台编译线程，不是 ADPF。
    - LOR 的线程（`work/thcpu.sh`，10 s）：`GPU CmdProc`（提交和 present，37%）、`Guest Main`（36%）、`Guest 82beca90` 几个（35%、20%、8%…）、`Guest 82cc4d98`（20%），全在 4–7 号核。驱动直接见到的只有 `GPU CmdProc`。
    - **`PANVK_G2_ADPF=<fps>`（默认 0，`6a07418`）**：开关打开时才 `dlopen` libandroid.so，给调用提交和 present 的线程建 hint session，每次 present 按 1/fps 的目标上报两次 present 的间隔。`PANVK_G2_ADPF_THREADS=<k>`（默认 0，最多 6）再每约 4 s 扫一次 `/proc/self/task`，把本进程最忙的 k 个线程放进会话（`APerformanceHint_setThreads`）。
      - 979 MHz 锁频，各 3 轮：exp56 只登记 Vulkan 线程 27.81 / 29.78 / 27.95，对关 26.67 / 27.74 / 26.72；exp57 同样设置 27.46 / 26.29 / 26.46，对关 27.68 / 26.54 / 32.00（32.00 那轮没有会话、policy4 1130 MHz，是离群值）。只登记 Vulkan 线程的收益不可靠。
      - exp57 `ADPF=60` + `ADPF_THREADS=6`：33.40 / 34.48 / 31.00，均值 32.96，比关的中位数 27.68 高约 19%；会话里 6 个线程，policy4 平均 2254 MHz，GPU util 87%（关 76%），dmesg 无错误。和锁 policy4 下限的结果（31–32）一致。
      - **GPU 不锁频**（`LOR_HZ=0`，用户实际玩的状态，`work/chain-adpf57u.sh`）：关 19.73 / 19.68 / 19.74，GPU 调频器停在约 576 MHz、policy4 556 MHz；`ADPF=60` + `ADPF_THREADS=6` 37.68 / 35.85 / 36.09（均值 36.5，约 +85%），GPU 约 930 MHz、policy4 2.55–2.69 GHz。CPU 段变短后 GPU 空闲变少，GPU 调频器也跟着升频，两者叠加。原厂同场景不锁频 59.39 / 59.42（GPU 约 930 MHz，基本顶在 60）。dmesg 无错误。
      - 持续 9 分钟（`work/chain-long57.sh`，开始前冷却 3 分钟）：关 20.31（首分钟 19.88、末分钟 19.90），开 35.76（首分钟 36.97、末分钟 35.32，降约 4.5%）。开的时候 `cpu-ss-max` 53 → 58 °C、`gpu-ss-max` 60 → 67 °C，关的时候约 38 / 42 °C；perf HAL 中途把 policy4 上限从 3686 降到过 2668 MHz。
      - TOTK（exp58，`totkab.sh gov`，`work/chain-totk58.sh`，日志帧率取 t ≥ 50 s）：关 12.05 / 11.50，`ADPF=60` + `ADPF_THREADS=6` 12.01 / 12.83；TOTK 是 GPU 瓶颈，没有收益也没有变差，会话 6 个线程正常，skipped 两边都是每轮 1–2。
      - exp58 修了两处：`/proc` 扫描上限 256 → 1024 个线程；已登记的线程退出后组会话时去掉它（否则 `setThreads` 整体失败，会话不再更新）。会话仍然到进程退出才释放。
      - 这是调频策略，按第 4 节要先问用户才能默认开。
  - GameNative 调研（utkarshdalal/GameNative、GameNative/mesa 的 `wrapper-25`）：它的 Mali 支持是套在 ARM 原厂驱动上的 Vulkan 包装层，补原厂缺的功能；没有调频、ADPF 或帧节奏方面的工作。它补的 `KHR_maintenance5`、`KHR_pipeline_library`、`shaderInt64`、`dualSrcBlend`、BC 格式我们都已有，HOST_CACHED 非一致内存也已排在一致内存后面。留给兼容性的两条：`MAX_SETS` 是 7，vkd3d 要 8（它把 bindless 的几个集折叠成一个，`wrapper_set_fold.c`）；v15 上 `shaderClipDistance` 是 false（`PAN_ARCH < 9`），DXVK 的 D3D9 路径会用到。代价是 CPU 功耗；更合适的位置是 LOR 自己（应用知道自己的线程和目标帧时间）。
  - 结论：两个编译器开关在 LOR 上看不出收益，保持默认关。快状态下 exp42、exp55 一样；慢状态下 exp55 低约 3.5%（exp42 只有 3 轮），没有二分。可能的来源是 `d0635cf`：修复前 present 导出的 fence 是 -1，合成器不等 GPU。二分包已构建：`builds/bis1`（`151c40e`，只有上游移植）、`bis2`（`33df346`）、`bis3`（`d0635cf`）。
  - **不锁频重测**（`LOR_HZ=0`，`work/chain-chk55u.sh`，分块预热）：exp55 18.36 / 19.59 / 19.90（GPU 调频器约 560 MHz）；exp42 22.02 / 22.03 / 23.38（约 650 MHz），高约 14%——不锁频时差距被调频器放大。PRELOAD_DIRECT 19.20 / 19.31 / 19.50，FUSE_CSEL 19.43 / 19.97 / 23.64（最后一轮调频器跳到 652 MHz），和基线持平，两个开关结论不变。计数器那一对没采到：`LOR_HZ=0` 时 lorbench 的采样起点每秒被重置，已修。二分见下一条。
  - **二分（`work/chain-bis55u.sh`，不锁频，每个构建预热 2 轮后测 2 轮）**：bis3 25.06 / 19.88，bis1 22.14 / 22.18，exp55 23.40 / 20.05，bis2 22.05 / 29.70，exp42 22.01 / 19.79。每个构建都在同样几档之间跳：约 20 fps（GPU 调频器 ~570 MHz）、约 22 fps（~650 MHz），偶尔 25–30；exp55 那轮 20.05 时 GPU 平均 979 MHz，瓶颈在 CPU 那边。**结论：exp42 和 exp55 之间没有代码造成的差距，"exp55 慢 3.5%" 和上面 exp42 高 14% 都是调频器落档的随机性，此项关闭。** 不锁频的单轮帧率主要取决于 CPU、GPU 两个调频器的状态，比较驱动改动时仍要锁 GPU 频率并多轮轮换。

## 2.21 2026-12-09 交换链的 transaction elimination（`PANVK_G2_ANB_CRC`，默认关）

- **原厂的交换链也是 linear**：`dmabuf_dump` 看 LOR 进程，原厂和我们的 5 个 SurfaceView buffer 都是 30248 kB（3408×2272×4 按页对齐；AFBC 会更大），heap 都是 `system-uncached`，合成方式都是 DEVICE。所以 3408×2272 pass 的差距不在布局。
- **我们的交换链没有 CRC**：Android 交换链图像是带 `VkNativeBufferANDROID` 导入的 linear 图像，`panvk_should_checksum` 只给 Mesa 自己的 WSI 图像开 CRC；而且 gralloc 的 buffer 只比像素多 2 KB，放不下 CRC 表（3408×2272 约 243 KB）。
- **实现**（exp59–exp61）：`pan_image_props.crc_external`：布局只算 CRC 的行跨度和大小，不占图像内存，也不挡显式布局。绑定内存时另建一个 BO 放 CRC 头和表、清零，把 `slices[0].crc` 的偏移设成"BO 地址 − plane.base"（所有使用处都是 `base + 偏移`，u64 回绕）。销毁图像时释放（ANB 图像销毁前已经等 GPU 空闲）。这类图像算作 `crc_safe_external`：只有 GPU 写，合成器只读。
  - `PANVK_G2_ANB_CRC=1`：和 Mesa WSI 图像同样的条件，带 STORAGE usage 的不开。LOR 的交换链 usage 是 `0x1f`（含 STORAGE），所以对 LOR 不生效（c 组：`FRAG_TRANS_ELIM` 不变）。
  - `PANVK_G2_ANB_CRC=2`：带 STORAGE 也开，**只用于测量**：通过 storage 描述符写交换链的 shader 不会更新 CRC 表，会留下旧 tile。正式用要在 GENERAL / TRANSFER_DST 布局的屏障上让 CRC 失效，附件布局是 GENERAL 的 pass 不选它做 CRC 目标。
- **LOR 结果（exp61，979 MHz，各 3 轮，计数器按每帧）**：开 2 后 10 个交换链图像都建了 CRC（日志 `ANB CRC on`、`ANB CRC buffer 248896 bytes`），画面正常。`FRAG_TRANS_ELIM` 20.7k → 31.8k，外部写 −4%（和多跳过的约 1.1 万个 tile 对得上），但外部读 +6%，每帧 GPU_ACTIVE 对同状态的关（27.1 M）是 27.96 M（+3%）。帧率关 26.96 / 27.97 / 27.96，开 28.23 / 28.22 / 28.09，在噪声内。只有不到两成的 tile 没变，算 CRC 的代价比省下的写回多。**结论：交换链 TE 在 LOR 上没有收益，开关保持关**；`=1` 在平板上还没有一个真正建出 CRC 的应用跑过（LOR 带 STORAGE，不生效），正确性未验证。
- 同一配置下每帧 GPU_ACTIVE 也分两档（e01 26.0 M，e02/e03 27.1 M，c 组同样），差 4%，比较时要注意。
- 回归（exp59，开关关）36/36。

## 2.22 2026-12-09 LOR 没有 DVS：varying 大小，不是瓶颈

- **现象**：原厂每帧 11.7 万个可见图元里 9.87 万走 DVS（延迟顶点着色，`PRIM_VISIBLE_DVS`），我们是 0；`VAR_SHADER_WARPS` 7817 对 1503，顶点相关的 `COMPUTE_ACTIVE` 47 M 对 14 M。v15 的 `RUN_IDVS2` 早就设了 `Vertex Shading Mode = Deferred`（959bd56），`vulkan_tiles` 里我们和原厂的 DVS 图元数一样，所以是 LOR 的 draw 让硬件退回了 early。
- **draw 统计**（exp62，`debug.mesa.panvk.g2.diagnostics=1` 时日志里的 `dvsstat` 行，每 5 秒一次，按拓扑、索引、varying 大小、VS TLS、provoking vertex、tiler 层级等组合计数）：LOR 每个 VS 都写满 256 字节 generic varying（16 个 vec4），连没有 FS 的纯深度 draw（占 58%）也是。我们没做 VS/FS 之间的 varying 链接，`VARY_SIZE` 和 vertex packet 都按 256 字节。tiler 层级掩码在 v12+ 是 0（硬件决定），provoking vertex 是 first，这些和合成测试一样。
- **`PAN_G2_LINK_VARY=1`**（exp63，默认 0，进编译器缓存 key）：VS 和 FS 一起编译时用 `nir_remove_unused_varyings` 删掉 FS 不读的输出。有 FS 的 draw 降到 32–176 字节；DVS 图元 0 → 3.36 万，外部写 −9%，`L2_EXT_W_STALL` −42%，`COMPUTE_ACTIVE` −25%，tiler −16%。同状态的 GPU_ACTIVE +0.5%，片元 +1%，帧率在噪声内。
- **`PANVK_G2_VARY_NOFS=1`**（exp64，默认 0，运行时）：没有 FS 的 draw 把 `VARY_SIZE` 设成 0（这类 draw 本来就不跑 varying shader）。DVS 图元再翻倍到 6.9 万（59%），GPU_ACTIVE、片元时间、外部读写全都 1.00。
- **结论**：DVS 比例和 varying 大小都不影响 LOR 的帧时间，两个开关保持关。剩下的差距仍是片元：每帧 `ITER_FRAG_ACTIVE` 25 M 对原厂 15 M，指令发射 2.07 倍。
- **另外**：979 MHz 锁频、不开 ADPF 时每帧 GPU_ACTIVE 约 27 M（27.6 ms），帧率 26–28，GPU 只忙约 75%；原厂 16.6 M × 59 fps 约等于 979 M，基本满载。所以不开 ADPF 时 GPU 端的改进只有一部分会变成帧率，A/B 最好在开 ADPF 的条件下做。
- **fs-3 的 NIR**（host `replay_nir`，`MALI_G2_REPLAY_PRINT_NIR=1`）：5×5 卷积加十字，31 个 texelFetch，各自在越界检查的 if 里，正常路径全部执行；25 个用 `.xy`。每次采样后有 isinf/isnan 检查（`preserve:inf,nan`），`MALI_G2_REPLAY_FASTMATH=1` 只小 1.5%。`pipeline-stats.txt` 里原厂的 Texture 14 / Arithmetic 592 是周期数（31 次 64 位 texel 约 0.5 周期一次），和我们的指令数不能直接比，"3.7 倍"不成立。
- **PD / FC 计数器对**（exp61，979 MHz，各两轮）：`PRELOAD_DIRECT` 指令发射 0.999 / 1.008；`FUSE_CSEL` 0.980 / 0.974（CVT −5%），同状态 GPU_ACTIVE 0.98。编译器开关这条线空间很小。

## 3. 3 倍差距目前的结论

**已经排除（不是主因）**
- 片元 shader 静态编译质量：和原厂（主 shader 加 pilot）相比是 1.03 倍。数据在 `fixtures/lor-pipeline-stats-compare.txt`。
- early-ZS 判定：没有 Force Late；LOR 的彩色 pass 本来就没有深度附件。
- render pass 固定开销：每帧多 0.4–2 ms。
- 驱动 CPU 开销：每帧多约 0.5 ms。
- 屏障里 tiler 等 fragment：游戏内只占 5–10%。
- BO 内存标志、提交结束时的刷新方式（`PANVK_KBASE_MEM_SET/CLR`、`FLUSH_MODE`）：合成测试里在 4% 以内，看不出差别。
- 片元 shader 用 48 寄存器档位、开 AFBC CRC：游戏里没有收益。

**仍然存在**
1. **单个 pass 慢约 1.5 倍。** 把 pass 串行跑来比，最差的是纯深度 pass（D32S8，阴影图一类，2.4–2.8 倍）和带深度的 1920×1308 pass（2.4–3.3 倍）。把最高频率压到 979 MHz，全屏 pass 的耗时几乎不变（**这句已过时**：2.14 里降频到 0.765 倍时片元周期是 0.91–0.93，大部分片元周期跟着核心时钟走；按类的结论见 2.17）。数据：`fixtures/lor-pass-timing-serial.txt`。
2. **GPU 空闲约 1.9 倍。** 在途数为 1 时，GPU 要等 CPU 录完下一次提交；LOR 在两次提交之间约 4.3 ms，governor 于是降频到 652 MHz。在途数改成 2 能多约 40%，但安卓界面会卡。降低组优先级、把调度周期缩到 20 ms 都没用，判断是 GPU 被我们占满，系统界面分不到资源。

## 4. 下一步

（2026-12-09 更新。HSR A/B 已做，结果为负，见 2.2。）
0. 平板测试暂停期间做了离线审计，平板回来先按 2.18 末尾的检查单走。
1. LOR 多出来的 quad、片元线程和 late-ZS 已查明是深度预载（2.12），常量读取用 FAU 预载对齐（2.13），两者帧率都不变。片元侧剩下的是每线程指令 2 倍（CVT、SFU）。先确认 LOR 全屏时 Wallpaper Engine 的后台负载是否还在：在的话，2.12 里原厂对我们的每帧比值要先减基线再看。
2. tile 数多 1.5 倍的来源是 tile buffer 预算（RGBA16F 2048 px 对原厂 4096 px），64 KiB 可以对齐，但时间不变（2.14）。下一步按敏感度找瓶颈：只改我们自己的配置（频率、开关），看每帧 ITER_FRAG_ACTIVE、GPU_ACTIVE 怎么变，不再按原厂比值挑目标。
3. GPU 空闲约 30%（在途数 1，不调）；可以看能否缩短提交之间 CPU 的时间。
4. 折中方案：用 `create_group` 的 `shader_core_count` 限制我们的核数，给系统界面留余量，以此缓解在途数 2 的界面卡。这和第 1 节说的“不再调参”有冲突，做之前先问用户。

## 5. 实验开关

Android 上的属性名由环境变量名转换而来：全部小写，`_` 换成 `.`，再加 `debug.mesa.` 前缀，例如 `PANVK_G2_HSR` → `debug.mesa.panvk.g2.hsr`。所有开关默认不改变行为。

| 开关 | 含义 |
| --- | --- |
| `PANVK_G2_DIAGNOSTICS` | 1 时记录事件日志到 `Download/panvk-g2-driver-events.log`（文件要预先建好，8 MiB 上限），每 5 s 输出一行 `submitstat`，每 2 万次绘制输出一次 early-ZS 直方图，并转储大 shader 的 NIR。这时 `PANVK_DEBUG` 才会被解析 |
| `PANVK_G2_HSR` | 0/1/2，见第 2 节 |
| `PANVK_G2_VT_NO_FRAG_WAIT` | 屏障处 tiler 不等 fragment。**不安全**，只用来测量 |
| `PANVK_KBASE_MAX_INFLIGHT` | 默认 1；-2 为按帧限流 |
| `PANVK_KBASE_GROUP_PRIORITY` | kbase 组优先级原值：0 高、1 中、2 低；-1 跟随 Vulkan |
| `PANVK_G2_TIB_SIZE` | 覆盖 tile buffer 大小（默认 32 KiB） |
| `PANVK_KBASE_MEM_SET/CLR`、`PANVK_KBASE_FLUSH_MODE` | BO 内存标志、提交结束时的缓存刷新模式 |
| `PANVK_G2_TILER_INITIAL_CHUNKS/MAX_CHUNKS`、`PANVK_G2_EXPERIMENTAL` | tiler heap 大小；关闭实验性特性 |
| `PANVK_G2_SHARED_SB` | 默认 1：VT→FRAG 用共享 scoreboard（SHARED_SB_INC/DEC）代替内存同步 |
| `PANVK_G2_PASS_NOSIG` | 默认 3。位 0：FRAG 每个 pass 后不 signal；位 1（要求 SHARED_SB）：VT 每次 tiling 后不 signal |
| `PANVK_G2_FRAG_IMPLICIT_INV` | 1 时片元队列在屏障处不再显式失效只读缓存，依赖 RUN_FRAGMENT 自带的失效 |
| `PANVK_G2_FLUSH_DEDUP` | 1 时连续屏障之间没有新指令、也没有新的自等时，跳过已经做过的缓存刷新 |
| `PANVK_G2_BARRIER_SKIP` | **不安全，只测量**。按位丢掉不涉及 HOST 的管线屏障里的部分内容：1 跨队列等待，2 片元自等，4 VT/计算自等，8 缓存刷新 |
| `PANVK_G2_BARRIER_SKIP_PAIRS` | **不安全，只测量**。第 i*3+j 位：子队列 i 不再等 j（0 VT、1 FRAG、2 计算） |
| `PANVK_G2_LAZY_WAITS` | 1 时 VT 对 FRAG 的等待和计算队列的等待推迟到可能读到结果的 draw/dispatch 前再发 |
| `PANVK_G2_QUIET_SKIP` | 默认 3。位 0：屏障里自上次 signal 后没有新工作的源队列不再 signal，等它的队列改等上次的点（已经等过就不再等）；位 1：管线屏障的跨队列等待推迟到等待方录新命令、自己 signal 前；VT 只等 FRAG 时按 LAZY_WAITS 的规则，等别的队列时在进入渲染通道前发出 |
| `PANVK_G2_DISPATCH_NOSIG` | 默认 1：应用的派发后不再 signal 计算队列的同步对象（屏障自己会排空再 signal） |
| `PANVK_G2_AFBC_CRC` | 1 时 v15 的 AFBC 渲染目标也开 CRC（transaction elimination）。TOTK 里略慢，默认关 |
| `PANVK_G2_IRD` | 位 0：片元任务填 IRD 缓冲指针和 FLAGS_3；位 1（含位 0）：片元间屏障推迟排空，目标相同的 pass 才跳过；位 2 不检查目标（**不安全**，vendor 行为）；位 3（=11）目标不同且只有一个任务在途时用 IRD tile writeback wait 代替排空，各项测试正确、TOTK 约 +2%，LOR +13%（2.10）。见 2.7。**默认 11**（2.11），设 0 关闭 |
| `PANVK_G2_IMPORT_GROUP` | dma-buf 导入（交换链、可导出内存）用的 memory group，默认 0；TOTK 里没测出收益 |
| `PANVK_G2_INV_BY_STAGE` | 1 时屏障的只读缓存失效只放在跑目标阶段的子队列上（TOTK 屏障每 pass 少约 3 µs），见 2.9。**默认开**（2.11），设 0 关闭 |
| `PANVK_G2_HOST_BY_STAGE` | 1 时 MEMORY_READ/WRITE 只在屏障阶段含 HOST 时才按主机访问处理 |
| `PANVK_G2_ZS_EXP` | 写深度的 shader 保留 early kill：位 0 按声明的保守深度方向，位 1 无条件（**不安全**，只测量）。见 2.12 |
| `PANVK_G2_SKIP_OPS` | **不安全，只测量**。位 0 丢掉 `vkCmdClearAttachments`，位 1 丢掉写 AFBC 的 `vkCmdCopyImage2` |
| `PANVK_G2_ZS_PRELOAD` | ZS 预载 frame shader 的模式：0 `PREPASS_ALWAYS`（默认），1 `PREPASS_INTERSECT`，2 `INTERSECT`。见 2.12 |
| `PAN_G2_BDA_PUSH` | push constant 指针常量预载进 FAU：位 0 片元、位 1 顶点、位 2 允许分支里的读取。LOR 无收益。见 2.13 |
| `PANVK_G2_FRAG_SKIP` | 只测量：W×10000+H，渲染区域为 W×H 的 pass 片元范围缩成一个 tile，输出错误。见 2.14 |
| `PANVK_G2_ANB_CRC` | 默认 0。1：Android 交换链图像用单独的 BO 放 CRC 表，开 transaction elimination（带 STORAGE usage 的不开）；2：带 STORAGE 也开，只用于测量。LOR 上无收益。见 2.21 |
| `PAN_G2_LINK_VARY` | 默认 0。1：VS 和 FS 一起编译时删掉 FS 不读的 VS 输出（进编译器缓存 key）。LOR 上 DVS 图元增加、外部写 −9%，帧时间不变。见 2.22 |
| `PANVK_G2_VARY_NOFS` | 默认 0。1：没有 FS 的 draw 报 `VARY_SIZE` 0。LOR 上 DVS 再翻倍，帧时间不变。见 2.22 |
| `PANVK_G2_ADPF` | 目标帧率，默认 0 关。给提交和 present 的线程建 Android performance hint 会话，每次 present 上报帧间隔。见 2.20 |
| `PANVK_G2_ADPF_THREADS` | 默认 0。和 `PANVK_G2_ADPF` 一起用：每约 4 s 把本进程最忙的 k 个线程（最多 6）放进会话。LOR 979 MHz 锁频约 +19%。见 2.20 |
| `PAN_G2_HOIST` | 位 0 片元、位 1 其它阶段：分支里重复的 uniform 值提到入口块再合并，进编译器 key。见 2.15 |
| `PANVK_G2_FS_REGS_MIN` | **只测量**：片元 SPD 声明的寄存器数至少为该值（只往上取整），同一个二进制按更低占用率跑。见 2.16 |
| `PAN_G2_RA_TIGHT` | N：片元 shader 寄存器需求只比 32/48 多不到 N 个时封顶再编，溢出少量值换低一档，进编译器 key。见 2.16 |
| `PAN_G2_PRELOAD_DIRECT` | v15 片元 shader 直接用 r0–r4 里的输入，不在开头搬寄存器；blend shader 的寄存器约定一起变，进编译器 key。未上平板。见 2.18 |
| `PAN_G2_FUSE_CSEL` | 只用一次的比较并进 CSEL，进编译器 key。未上平板。见 2.18 |
| `PANVK_G2_WSI_AFBC` | 交换链不再向 gralloc 要 linear，按 gralloc 报的布局导入，不能用就拒绝。未上平板。见 2.18 |
| `PANVK_G2_TRACE_AFTER_S` | 诊断日志在启动多少秒后才开始写逐条事件（`submitstat`/`recstat` 不受影响），用来跳过加载阶段 |
| `PANVK_G2_TRACE_FILE` | 诊断日志路径；TOTK 要指向应用自己的外部目录并预先建好文件（见 `tools/work/chain-rec.sh`） |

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

- `tools/build_helpers.py` 第 57 行写死了 `/data/data/com.termux/files/usr/bin/clang`，要改成 NDK 的 `aarch64-linux-android31-clang`。
- `test_android.py`、`test_msaa.py`、`test_eden_compute.py` 和 `fixtures/sweep*.sh` 默认在手机本机执行测试程序（`LD_LIBRARY_PATH=/vendor/lib64...`，驱动路径 `/vendor/lib64/hw/vulkan.mali.so`）。要加一层 adb 封装：把程序、驱动和 SPIR-V 推到 `/data/local/tmp/mali-g2/`，再用 `adb shell` 执行，然后把输出拉回来。
- **未验证**：`shell` 用户能不能直接打开 `/dev/mali0` 跑 Vulkan 测试。不能的话改用 `adb shell su -c`。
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
| 本文件 | 当前状态、下一步、迁移 |
| [BUILD_AND_TEST.md](BUILD_AND_TEST.md) | 构建，以及各个合成回归测试的参数 |
| [DATA_LAYOUT.md](DATA_LAYOUT.md) | 目录职责和发布规则 |
| [../device/README.md](../device/README.md) | 设备端脚本 |
| [../continuation.json](../continuation.json) | 机器可读的当前状态 |
| [archive/HANDOFF-2026-11-10.md](archive/HANDOFF-2026-11-10.md) | 10-30 到 11-10 的逐日实验记录（LOR 性能排查、test46 Eden 退出分析） |
| [archive/STATUS-2026-10.md](archive/STATUS-2026-10.md) | test10 时期的状态和更早的快照 |
