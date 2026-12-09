# Mali-G2 上 LOR 的 GPU 性能分析

**锁 979.2 MHz 时，这个场景每帧相差约 19.0 ms。其中约 11.0 ms 是 GPU 多忙的时间，另有约 8.0 ms 是我们这一侧没有 GPU 工作覆盖的时间。** 前者应优先查 `1920×1280` 热片元管线实际执行的指令，以及 `1920×1308` 带深度 pass。后者应优先查提交完成到下一次可执行工作之间的时间线。单独优化 IRQ、pilot 或寄存器档位，都没有证据能拿回这两部分的全部差距。

本次按只读方式检查源码、原始 JSON、已有 shader 二进制和日志，没有修改文件，也没有运行构建、编译回放或设备命令。源码基准为 `7f42858`。工作区另有尚未提交的 `PANVK_G2_SKIP_FS*` 诊断改动，下面单独说明它的测量限制。

## 1. 差距来自哪里

我按 `pertri.py` 的方法，将计数器归一为每 316,000 个三角形。表中帧率是从抓取窗口反推的值。`l12` 按题意作为基线，但采集脚本显示它已开 `LINK_VARY`。这解释了为什么这组 `COMPUTE_ACTIVE` 是原厂的 2.32 倍，而关闭时的 `l02` 是 3.39 倍。两组的 GPU 时间只差 0.15 ms。[归一化脚本](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pertri.py:14>) · [l12 采集配置](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/chain-lv63.sh:17>) · [l12 原始数据](<C:/Users/freefrank/mali-g2-sync/lorcnt/l12-cnt.json>) · [vf9 原始数据](<C:/Users/freefrank/mali-g2-sync/lorcnt/vf9-cnt.json>)

| 每帧 | panvk `l12` | 原厂 `vf9` | 读法 |
|---|---:|---:|---|
| 帧间隔 | 35.88 ms | 16.92 ms | 27.87 / 59.09 fps |
| `GPU_ACTIVE` | 27.87 ms | 16.92 ms | 差 10.95 ms |
| `ITER_FRAG_ACTIVE` | 25.39 ms | 15.49 ms | 差 9.90 ms，含 deferred vertex、片元及该队列的等待 |
| 帧间隔减 `GPU_ACTIVE` | 8.01 ms | 约 0 ms | 这一对抓取里我们忙约 77.7% |
| `EXEC_ISSUE_SLOT_ANY` | 783.56 M | 379.81 M | 2.06 倍，是算术发射周期 |
| `EXEC_INSTR_CVT / FMA / SFU` | 191.12 / 102.40 / 13.60 M | 77.05 / 61.07 / 5.18 M | 三类实际发射指令分别为 2.48 / 1.68 / 2.62 倍 |
| `FRAG_SHADER_THREADS / TEX_FILT_NUM_OPERATIONS` | 54.14 / 74.58 M | 40.42 / 60.17 M | 这一对分别是 1.34 / 1.24 倍 |

有两处口径会影响判断。第一，`EXEC_ISSUE_SLOT_ANY` 统计任一算术槽发射的周期，不能直接写成“多执行了 4.04 亿条 ISA 指令”。不过 CVT、FMA、SFU 三类指令合计也从 143.30 M 增到 307.12 M，**算术工作确实明显增加**。第二，“线程数相同而发射约两倍”成立于另一组开启 `ZS_PRELOAD` 的对照，那组线程约 1.00 倍、纹理约 1.04 倍、发射周期仍达 1.98 倍。这比直接用 `l12` 的发射量除以片元线程更能排除额外预载线程的干扰。[Arm 发射周期定义](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/references/libGPUCounters-2.5.0/Mali-CounterInfo-04d-ShaderCore-Program.xml:1832>) · [main phase 定义](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/references/libGPUCounters-2.5.0/Mali-CounterInfo-01a-GPUFrontEnd-Scheduling.xml:1610>) · [线程对齐的对照](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:185>)

### 按可能性排序

| 优先级 | 判断 | 支持证据 | 解释范围与限制 |
|---|---|---|---|
| **1** | **`1920×1280` 后处理实际走到的路径，在 panvk 上做了过多算术。** 首查坐标、范围判断和数学函数的组合。 | 将这一尺寸缩成一块 tile，`ITER_FRAG_ACTIVE` 少 6.74 M 周期，`EXEC_ISSUE_SLOT_ANY` 少 284.39 M；少掉的外部写停顿仅占原来的约 4%。扣掉五次与原厂近乎持平的 copy，八个游戏 pass 合计约 5.5 ms。原始日志可看到 `17664:64` 和 `18176:48` 的单 draw。[尺寸消融](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:254>) · [copy 分账](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:213>) · [实际 draw](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/lor-pass37.log:6689>) | 能解释大量发射、CVT、FMA、SFU。静态长路径大多有条件，按尺寸删除也会删除原厂同样必须做的工作。**6.74 M 是我方整类工作的成本，不能全部算成可追回的差额。** |
| **2** | **`1920×1308` 的几何和带深度 pass 仍可能占相当大的 GPU 差额。** | 旧串行对照中，无深度一类是 561/306 µs，有深度一类是 752/314 µs，带 clear 的有深度一类是 1330/402 µs。该尺寸的跳过实验会使三角形仅剩 23%，不能用它分账。[串行耗时](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/fixtures/lor-pass-timing-serial.txt:4>) · [消融失效原因](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:213>) | 能解释 main-phase 时间，也可能包括顶点、附件和同步。串行测量改变了重叠，两个驱动的 pass 数不同，无法据此归因给某一条 shader。这个未分账的大类使“差距都在两个全屏 shader”不能成立为定论。 |
| **3** | **`3408×2272` 有局部写侧等待；它在当前帧里昂贵，对原厂的净劣势仍不确定。** | 缩小此类 pass 后，少 3.68 M main-phase 周期、72.93 M 发射周期，`L2_EXT_W_STALL` 少 43%。两家交换链都是 linear。旧串行记录中这一类甚至是我们 637 µs、原厂 789 µs。[尺寸消融](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:258>) · [交换链布局](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:409>) · [串行反例](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/fixtures/lor-pass-timing-serial.txt:23>) | 能解释我方局部写停顿和部分片元时间。不能解释全帧 CVT/SFU 翻倍，也不足以把整帧归为带宽受限。 |
| **4** | **pass 边界与 CSF 固定开销是次要的 GPU 忙时差异。CPU 供给、完成通知和提交节奏则是帧间空闲的首要方向。** | `l12` 的 MCU 为 2.30 M，原厂 0.44 M；但 FRAG/TILER 两项 IRQ pending 的**差值**只有 21.4k 和 29.1k 周期。另一方面，既有锁频 LOR 实验中，六线程 ADPF 把 GPU util 从 76% 提到 87%，帧率约 27.7→33。[IRQ 定义](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/references/libGPUCounters-2.5.0/Mali-CounterInfo-01a-GPUFrontEnd-Scheduling.xml:1739>) · [CPU 与 ADPF 对照](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:388>) | 两项 iterator IRQ 差即使完全串行也只约 **0.052 ms/帧**。`MCU_ACTIVE` 可与 shader 重叠。它们都解释不了多出的算术指令；IRQ 的 12 倍尤其不应直接换成毫秒级收益。 |

`EXEC_CORE_OCCUPANCY_75` 的 15.85 倍也不支持继续压寄存器。该指标是每个 core 落在 **50%–75% 占用区间**的周期数。已有实验强制同一二进制声明 64 个寄存器，warp 档位大变，`ITER_FRAG_ACTIVE` 仍为 0.99 倍。`EXEC_STARVE_ICACHE` 可按每个 fetch unit 递增，一个时钟最多加四；`LS_MEM_READ_SHORT` 在热缓存 BDA 对照中降至 0.55 倍，片元时间仍为 0.99 倍。这三项适合解释一项改动如何起效，不适合单独用来预估帧率。[占用率定义](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/references/libGPUCounters-2.5.0/Mali-CounterInfo-04d-ShaderCore-Program.xml:890>) · [I-cache 定义](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/references/libGPUCounters-2.5.0/Mali-CounterInfo-04d-ShaderCore-Program.xml:2092>) · [寄存器对照](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:239>) · [BDA 复测](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:205>)

## 2. 原厂 pilot 做了什么，值不值得实现

**原厂 pilot 有实际算术工作。证据支持它提走了部分 draw-uniform 表达式；具体提走哪一条、每 draw 跑几次、如何向主 shader 发布 FAU，现有记录无法确定。**

`pipeline-stats.txt` 前半是原厂，第 9277 行才切到 panvk。原厂段有 3795 条 `Fragment pilot shader` 和 831 条 `Vertex pilot shader` 记录，其中含重复管线。片元 pilot 的 `Arithmetic` 范围是 2–231，SFU 为 0–11，Texture 全为 0。下列两例比跨管线求总和更有辨别力。[原厂记录](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/pipeline-stats.txt:1>) · [驱动分界](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/pipeline-stats.txt:9277>)

| FS key | 原厂 main | 原厂 pilot | 能推出什么 |
|---|---|---|---|
| `793ebbac7e7f1d18` | SFU 0，Texture 2 | FMA 4，CVT 1，SFU 4，LS 6 | panvk 同 key 是 SFU 4、Texture 2。这是 SFU 工作从 main 移出的直接线索，纯数据复制很难解释。[原厂](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/pipeline-stats.txt:8>) · [panvk](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/pipeline-stats.txt:9283>) |
| `3ac7c51f7e4e6dd4` | Arithmetic 592，SFU 25，LS 0 | Arithmetic 34，内含 FMA 19、CVT 11、SFU 4，LS 18 | 与 pilot 先取参数、再计算派生值相符。数字没有标注 SSA 来源，其中也可能有地址或描述符准备。[原厂 main 与 pilot](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/pipeline-stats.txt:197>) |

合成 UBO trace 又补了一层证据：原厂的 FS FAU 空间能容纳全部 16 个 `vec4`，提交时内容为零，附近有另一段 shader 地址。但无 UBO 的 trace 里也有同样的 `1×1×1 RUN_COMPUTE`，所以不能把看到的这个任务认定为 pilot。`v15.xml` 的 `Job is pilot` 位同样没有给出调度频次和内存发布规则。Vulkan 接口提供的是编译期统计，旧比较脚本还按出现顺序 `zip` 不同变体。`1.03×`、`3.7×` 和 `pilot Arithmetic ÷ main Arithmetic` 都不能作为收益依据。[UBO trace](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:44>) · [v15 字段](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/genxml/v15.xml:2313>) · [旧配对脚本](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/pstats/cmp3.py:24>) · [Khronos 统计定义](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineExecutableStatisticKHR.html)

**值得先做离线提取。** 已有文本转储明确对应 `fs-4-bin19200.nir`。我沿 SSA 输入统计出 95 处 `frcp` 中有 **62 处**直接读取同一 UBO、偏移 `0x10` 的四个分量；114 处 `f2i32` 中也有 **62 处**直接读取这四个分量。两类合计 124 个静态出现点，仅对应 **8 种派生值**。同一文件第 94 行的 reciprocal 则依赖纹理结果，必须留在片元侧。已有 `HOIST` 只把重复表达式移到 FS 入口，入口仍随片元运行；这正是完整 preamble 值得单独估算的部分。124 是静态出现次数，实际走过的远少于这个数。[转储身份及 extent 转换](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:32>) · [两种 reciprocal](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:91>) · [四分量与像素依赖的区别](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:693>) · [既有 HOIST 结果](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:223>)

`nir_opt_preamble` 已能做 uniform 来源追踪、可推测执行检查和提取成本计算。第一版宜只选常量偏移 UBO、push constant 及其纯 ALU 链。panvk 还要编译独立入口、给结果分配 FAU 空间、保证生产到消费的可见性，并处理 indirect/multi-draw 与命令缓冲并发重放。旧 BDA 路径会在 VT 子队列拷贝 FS 数据，对仅等待 FS 的生产依赖存在问题，不能照搬。**我的判断是先验证一两个大 draw；目前不值得为所有 draw 增加独立 compute job 和跨队列等待。** [NIR pass 入口](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/compiler/nir/nir_opt_preamble.c:28>) · [内存读取与可移动性](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/compiler/nir/nir_opt_preamble.c:240>) · [现有 FAU 接入点](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/panvk_vX_shader.c:1657>) · [旧 BDA 同步问题](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:359>)

收益应按每个 draw 算：**实际执行这些表达式的 warp 数 × 每个 warp 省下的成本，减去结果读取、pilot、等待和占用率变化的成本**。若八个游戏 pass 的 5.5 ms 中，实测有 20% 的关键路径可净移除，就是约 **1.1 ms/帧**。20% 是示例条件，当前证据没有测出这个比例。

## 3. 提交、同步与可合并的 pass

**每 pass 的固定开销确实存在，但这条分支已经省掉了最明显的两次 signal。** 当前普通 `EndRendering` 会 `flush_tiling()` 并 `issue_fragment_jobs()`。VT 做 `FINISH_TILING` 和 shared scoreboard increment，FRAG 对应 decrement，设置 IRD、tiler OOM handler，发 fragment job，最后回收 heap chunks。涉及 image load 的 pass 还会插入附件写到 fragment sampled read 的屏障，因为附件预载走纹理单元。默认配置已经是 `SHARED_SB=1`、`PASS_NOSIG=3`、`QUIET_SKIP=3`、`IRD=11`、`INV_BY_STAGE=1`。[LOAD 屏障](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/panvk_vX_cmd_draw.c:723>) · [VT 完成与 shared scoreboard](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c:4611>) · [EndRendering](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c:5442>) · [开关默认值](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:467>)

**相邻 pass 合并的机会比“约 80 次 LOAD+STORE”暗示的小。** 我按 `passstat37.txt` 首列加权，9863 个记录中，有颜色附件的 6711 个，颜色 `LOAD` 3221 个，占 **48.0%**；有深度附件的 4459 个，深度 `LOAD` 4372 个，占 **98.0%**。实际存在的附件全部 `STORE`。我又检查了保留顺序的 `lor-pass37.log`。9862 对相邻记录中，按区域、层、附件数、格式、颜色采样数及布局初筛，515 对形状相同；再要求后一个 pass 的实际附件全部 `LOAD`，剩 **428 对**。这 428 对中间**全部**有 `M:700>1780:500>fa0`，且都有 image barrier。日志没有 image/subresource 身份，无法确认任何一对可以直接合并。[聚合表](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/passstat37.txt:22>) · [一对形状相同但中间发生布局转换的原始记录](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/lor-pass37.log:6278>)

值得处理的是以下三个具体位置。

| 位置 | 可以省什么 | 需要保留的语义与收益尺度 |
|---|---|---|
| **确实使用同一附件的连续 pass** | 对相同 subresource、兼容区域和 sample count，且中间没有可观察操作的一对，保留 tile 内容，省一次结束、重启及可能的 store/reload。 | 普通纹理跨 tile 采样、transfer、resolve、query、外部同步都要先核对。LOR 的屏障明确含 `TRANSFER`。已试过的 `IRD=27` 在合成中省约 9 µs/pass，游戏没有稳定收益。即使把约 8 µs 的合成固定差套到全部 80 个 pass，也只有 **0.64 ms**；附件数据传输另算。[LOR 屏障对与实测](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:167>) |
| **每次提交强制涉及三个 ring** | `panvk_queue_submit_kbase()` 总传完整 mask，kbase 对 mask 内每个 ring 都发 `FLUSH_CACHE2`、全 scoreboard `WAIT`、`ERROR_BARRIER`、`SYNC_ADD64` 和 kick。可按实际工作、未完成依赖及脏缓存跟踪活跃 ring，减少空 ring 的尾部工作。 | 没有 CALL 的 ring 仍可能有前序工作或同步责任。需要保留错误传播、host 可见性及 fence 完成条件。这能降低 MCU、doorbell 和提交固定成本。原厂每帧完成的 fragment job 反而更多，约 **179 对 112**，不支持把 IRQ 比值归因为 panvk 发了更多 fragment job。[完整 mask](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/csf/panvk_vX_gpu_queue.c:1723>) · [每 ring 的尾部与 kick](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/lib/kmod/kbase_kmod.c:2937>) |
| **完成通知及 external fence** | 默认提交后会等 `seq-max_inflight`；事件线程更新 `done_seq` 后才唤醒等待方。未就绪的 external fence 还有 1 ms 级轮询路径。若时间线显示这里有空洞，可改为 fd 就绪唤醒，并保留同组 GPU wait。 | 事件线程的 2 ms 是 fallback poll 周期，不能按每次提交固定扣 2 ms。最有价值的测量是同帧的 **GPU seqno 到位 → 完成线程醒来 → wait 返回 → 下次 kick**。这样能区分驱动唤醒延迟和游戏线程尚未准备好下一次提交。[限流等待](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/csf/panvk_vX_gpu_queue.c:1759>) · [完成线程](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/lib/kmod/kbase_kmod.c:2509>) · [external wait](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/lib/kmod/kbase_kmod.c:1284>) |

## 4. 编译器后端发现

**找到了可以直接在已有 MIR 核对的冗余，也找到了对特定大 shader 有意义的指令选择问题。现有证据没有定位到一个能让全帧动态指令翻倍的单一缺陷。**

| 候选 | 已核实的证据 | 判断 |
|---|---|---|
| **像素坐标的范围信息丢失** | `fs-4` 最终寄存器 MIR 开头把两个无符号 16 位坐标扩为 32 位，取有符号 `min`，再比较 `min >= 0` 并分支。两个输入都已零扩展，条件恒真。这组 `CSEL + ICMP + BRANCH` 一直保留到了寄存器分配以后。[最终 MIR](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:9276>) | **最先修的确定性候选。** 在 NIR 仍保留位宽和范围信息时折叠，再跑 dead-CF。只折叠有证明的比较，`coord-1` 等邻域边界仍须保留。这个实例每个进入 shader 的 warp 都会遇到；整帧收益取决于覆盖多少热 shader。 |
| **浮点有效性和范围判断重复** | 采样后的实际谓词是“有限、`x>0`、`x<=1`”。最终 MIR 仍物化 `Inf`，用四条 `FCMP_OR` 串联 NaN、Inf、下界、上界检查。两个有序范围比较已经能同时拒绝 NaN 和两种无穷。[NIR 谓词](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:64>) · [最终 MIR](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:9307>) | 可在 `nir_opt_algebraic` 或 panfrost 的 NIR algebraic 规则中针对该形状折叠。用 NaN、±Inf、±0、subnormal 和边界值验证原有浮点语义。这个方向保留 `preserve:inf,nan`，与已测过的宽泛 fast-math 不同。 |
| **FP32 exp/log 沿用较长序列** | `bi_fexp_32` 生成 `FMA_RSCALE + F32_TO_S32 + FEXP`，`bi_flog2_32` 是五条。v15 XML 另有单源 `FEXPF.f32`、`FLOG.f32`。归档 `4-ba810a0c.bin`（18176 B、48 regs）含 61 个 `FEXP`、61 个 `FLOGD`。若两种单源形式均语义等价，该二进制静态最多省 **366 条，约 16%**；另两个 17664/18176 B 的 fetch 型程序仅约 **2.5%–2.7%**。[exp lowering](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/bifrost_compile.c:2387>) · [log lowering](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/bifrost_compile.c:2435>) · [v15 编码](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/valhall/isa/isa-v15.xml:6353>) · [归档二进制](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/lorbin24/4-ba810a0c.bin>) | 优先确认底数、精度、特殊值及原厂是否使用，再决定是否改指令选择。旧序列每次也只发一个 SFU，替换主要省 CVT/FMA，**解释不了 SFU 数本身的 2.62 倍**。归档中相同字节数对应不同程序，必须按 hash、寄存器数和管线关联。 |
| **分支、常量与纹理 staging** | NIR 的 `peephole_select` 确实允许 `limit=64`、`expensive_alu_ok=true`。但 LOR 的 `UNIFORM_IF` 已使发射下降 10%、SFU 下降 29%，GPU 时间仍为 1.01 倍。常量已有 LUT/FAU/配对逻辑；普通二维 `txf` 直接用整数坐标，实际 MIR 可见取样前的两条 staging MOV。[if 转换](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/bifrost_nir.c:536>) · [实测](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/docs/HANDOFF.md:173>) · [常量配对](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/valhall/va_lower_constants.c:286>) · [取样 MIR](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/tools/work/rp/fs4.txt:9308>) | 方向应缩到热路径中残留的 MOV、常量和转换。源码不支持“每条指令都物化常量”或“所有 texelFetch 都做浮点坐标转换”。 |
| **调度可能损失延迟隐藏** | v15 先作寄存器压力调度及 RA，再给普通异步消息轮流分配 slot 0/1/2，最后插入并合并 wait。可以在现有最终 MIR 上统计 load/texture 到首次消费的距离，以及同 slot 复用是否连带等待无关消息。[编译顺序](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/bifrost_compile.c:4544>) · [slot 分配](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/compiler/bifrost/valhall/va_insert_flow.c:507>) | 能解释相同指令工作量为何耗时更长，尤其适合查低发射密度 pass。它不能解释 CVT/FMA 实际发射数翻倍，优先级低于上面的热路径核算。 |

## 5. 行动清单

以下按**值得优先投入的预期整帧收益**排序。数字是现有数据给出的预算或带条件的估算，项目之间有重叠，不能相加。

| 顺序 | 改哪里、先做什么 | 最少设备验证 | 可追回的量 |
|---|---|---|---|
| **1** | **按热 draw 收敛编译器工作。** 用 `lor-pass37.log`、shader hash、regs 和已有 MIR 配对两个 `1920×1280` 大程序；先做零扩展范围折叠和有限区间谓词简化，再核算 exp/log。同步给 `1920×1308` 带深度 pass 做无损归因。 | 一次固定场景、同频率、热缓存采集，保留实际 UBO 值，并只对选定 pass 做稀疏时间戳。随后只 A/B 一个候选，比较整 pass、整帧 GPU 时间和画面。工作区的 `SKIP_FS` 按字节数跳过整个 draw，会误中同尺寸程序并改变下游输入，只适合粗定位。[诊断代码](<C:/Users/freefrank/ownCloud/Git/mali-g2-project/driver/src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c:3788>) | `1920×1280` 八个游戏 pass 约 **5.5 ms**；若其实际关键路径削减 10%–20%，整帧约 **0.55–1.1 ms**。`1920×1308` 另有预算，目前不能可靠量化。 |
| **2** | **定位提交间空闲。** 在 `gpu_queue.c` 和 `kbase_kmod.c` 对齐 seqno、完成线程、提交线程和下一次 kick。先判断谁已经有工作却没被唤醒，再动轮询或 ring mask。 | 一次锁频时间线，同时记录 CPU policy4 和 ADPF 状态。只有出现反复的完成后迟唤醒，才做对应的一组 A/B。 | 此对抓取的整段空闲预算为 **8.0 ms**；全消除也只从 27.9 到 **35.9 fps**。既有 ADPF 已证明其中数毫秒会随 CPU 供给改善；驱动唤醒能拿回的份额未知。 |
| **3** | **给 `nir_opt_preamble` 加离线收益核算。** 对确定匹配的 shader 输出可移动 SSA、结果 FAU 字数、主程序热路径少掉的工作。先评估上面八个 extent 派生值，只为能摊薄固定成本的大 draw 做原型。 | 一个 fullscreen draw，对比普通版和 preamble 版的**包含 pilot 在内的总 pass 时间**，并校验输出。若只降 LS、总时间不动，就停止扩大范围。 | 与第一项共享 5.5 ms 预算。命中关键路径的 10% 约 **0.55 ms**；额外 dispatch、等待或 FAU 读取足以将净收益降到零。 |
| **4** | **单独测 `3408×2272` 的写回。** 保持相同 shader 和输入，用单 pass 回放把着色成本与最终写回分开，同时对比原厂。 | 同一输入的一组保留/抑制最终写回对照；选择输出不会反馈到后继工作的回放，核对 shader 工作量相同。 | 我方整类 main-phase 成本约 **3.8 ms**，真实可追回的两驱动差额可能很小。只有总时间与写停顿一起下降才继续。 |
| **5** | **最后处理空 ring 和确证可合并的 pass。** 先在离线命令流里数各 ring 的实质工作；对那 428 对候选补 attachment/subresource 身份及中间读者。 | 一个确证空闲的 ring 或一对确证等价的 pass，分别验证图像、同步和整帧时间。 | 单削 pass 固定成本按 80 个全覆盖约 **0.64 ms**，实际覆盖会低得多。iterator IRQ pending 本身约 **0.05 ms** 差额，单独降低它的优先级最低。 |

对 **1080p120**，当前数据还不足以支持。120 fps 的预算是 **8.33 ms**。即使假设原厂 16.92 ms 的全部工作都按内部像素数线性缩放，从 `1920×1280` 降到 `1920×1080` 也约为 **14.28 ms**，而实际还有固定尺寸的阴影、交换链和提交工作。现阶段最有区分度的两个数字，是**那几条热管线究竟多花多少毫秒**，以及 **8 ms 空闲里有多少发生在工作已经准备好之后**。