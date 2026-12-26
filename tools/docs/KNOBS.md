# 实验开关

驱动和编译器的全部 `PANVK_G2_*`、`PAN_G2_*`、`PANVK_KBASE_*` 开关：上半是按优化方向汇总的测量结果，下半是逐个开关的含义。原是 HANDOFF 的 0.3 节和第 5 节。改了默认值或新加开关时同步这里；默认值以代码为准，2026-12-14 用 `DEBUG_GET_ONCE_*_OPTION` / `debug_get_*_option` 的调用核对过一遍。

Policy marker: biblioklept

## 优化方向一览

“默认”列是代码里的默认值。“结果”列只写文档里的测量，合成测试和游戏测试分开标注。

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
| IRD 位 4（第一个屏障有等待者也放宽） | `PANVK_G2_IRD`（27，2.62–2.63 默认；2.64 默认 11；**2.67 起默认 59**） | 位 4 单用会读到旧数据（2.64 第 6 条）；位 5（`IRD=59`）保留读缓存失效，8 进程负载 0 失败，LOR 每帧 −4%，TOTK 持平 | 2.11、2.62、2.64、2.67 |
| 交换链清屏延后 | `PANVK_G2_EMPTY_CLEAR`（**2**，2.67 起） | TOTK 每三角形 `GPU_ACTIVE` −6.4%（1.35 → 1.27 倍原厂），LOR 不受影响 | 2.67 |
| 跨队列等待走共享 scoreboard 令牌 | `PANVK_G2_BARRIER_SB`（**3**，2.62 起） | TOTK 每 quad `GPU_ACTIVE` −8.2%，LOR 每帧 −2.9%（与 IRD 位 4 一起 −7.4%，到原厂的 1.016 倍）；无迭代器时间和 MCU 降到原厂水平 | 2.62 |
| 时间戳查询链只在推迟时遍历 | 无开关 | LOR 约 +13%（exp21 对 exp20，两边都开 ird=11） | 2.10 |
| 普通 BO 的 memory group | `PANVK_G2_MEM_GROUP`（10，0 关闭） | 合成 texelFetch 3.29 → 1.72 ms（vendor 1.60）。LOR 游戏内（DDR 锁频）：设 0 时每帧 GPU_ACTIVE 20.8 → 24.1 M（+16%），所以默认 10 是对的 | 2.1、2.2、2.26 |
| dma-buf 导入的 memory group | `PANVK_G2_IMPORT_GROUP`（0） | TOTK 与 present 无收益 | 2.8 |
| AFBC 渲染目标的 CRC（transaction elimination）和没用的附件 | `PANVK_G2_AFBC_CRC`（**1**）、`PANVK_G2_CRC_INTERSECT`（**1**）、`PANVK_G2_UNUSED_ATT`（**3**），都是 2.69 §46 起；`PANVK_G2_CRC_BPP`（4） | 三项一起：TOTK 约 −1.2%，LOR −1.5～2%，负载下 `vulkan_unatt` 0 失败。早期单开 `AFBC_CRC` 时 TOTK 略慢（`CRC_INTERSECT` 之前每个 tile 都预载）；LOR 加 `CRC_BPP=8` 整帧 +2.8% | 2.6、2.14、2.28、2.29、2.69 |
| 交换链的 CRC | `PANVK_G2_ANB_CRC`（**1**，2.68 起；2 只用于测量） | TOTK −1.6%（8 轮）；LOR 交换链带 STORAGE，不生效 | 2.21、2.68 |
| 交换链改用 AFBC | `PANVK_G2_WSI_AFBC`（**1**，2.69 起；Linux 版 **0**，2.72） | TOTK 每三角形 `GPU_ACTIVE` −6.5%，写停顿减半；2.20 无效是因为 Android 16 loader 从 `android_ahb_image_usage` 取 usage。LOR 交换链带 STORAGE，仍是 linear | 2.18、2.20、2.69 |
| tile buffer 64 KiB | `PANVK_G2_TIB_SIZE`（**65536**，2.55 起；0 为不覆盖，即 32 KiB） | PTILES 降到原厂水平，GPU_ACTIVE 0.99，帧率不变（2.14）。DDR 锁频重测设 65536：每帧 GPU_ACTIVE −1.2%（2.27） | 2.14、2.27 |
| HSR 预处理 | `PANVK_G2_HSR`（0） | TOTK 比不开慢（20.73 / 20.43，2.2）。LOR 无收益，+10% 为噪声 | 2.2、2.23 |
| HSR 对有 discard 的片元 | `PANVK_G2_HSR_DISCARD`（0） | 剔除约 3.9 万图元，但 GPU_ACTIVE +9–12%，帧率无收益 | 2.23 |
| ZS 深度预载模式 | `PANVK_G2_ZS_PRELOAD`（**1**，2.55 起） | 计数器的 quad 和线程减少，帧率不变（LOR 28.10 / 29.80 对 28.22 / 28.52，2.12）。DDR 锁频重测设 1：每帧 GPU_ACTIVE −4.8%，片元线程、quad、late-ZS 测试数都落在原厂值上（2.27） | 2.12、2.27 |
| 写深度 shader 保留 early kill | `PANVK_G2_ZS_EXP`（v15 Linux 1，Android 0） | exp439a 重视角短测值 1 减少约 31% 片元线程。exp440a 收紧条件，exp464a Android 版 0/1 各通过 1728 个平板深度用例 | 2.72 §16–§18、§53 |
| push constant 指针常量预载进 FAU | `PAN_G2_BDA_PUSH`（Linux **32453**，Android **5**，其他 **133**。低四位均为 5，另开位 1 加顶点，2.69 测过无额外收益） | 锁 DDR 后 `=5` 是 −7.1%（LS 读 59 → 23 M，片元 −9%，tiler +0.44 M），两个构建上重复。2.19 的三个问题修了两个（旧值、分支外读取，2.37），每次绘制重新拷贝的选项仍默认关闭。原厂对应的做法是 pilot 程序（2.27） | 2.13、2.27、2.28、2.29、2.37 |
| `x * frag_w * (1/frag_w)` 折成 `x` | `PAN_G2_FOLD_FRAG_W`（**1**，2.61 起） | TOTK 每 quad `GPU_ACTIVE` −2.2%，指令 −4.4%，FMA −8.3%；LOR 的 shader 不命中 | 2.61 |
| 三输入按位逻辑按真值表重建 | `PAN_G2_LUT3`（**1**，2.61 起） | TOTK CVT −2%，时间在噪声内；逐位精确，回放里没有变长的 | 2.61 |
| 不发 `ATEST` | `PAN_G2_NO_ATEST` 位 0、1（均关） | TOTK 指令 −1%，时间看不出 | 2.61 |
| 提前深度测试 | `PANVK_G2_EARLY_ZS`（**1**，exp570 起） | v15 合成回放在部分遮挡场景有收益，无遮挡时可能稍慢 | 2.72 §201 |
| UBO 读搬进 FAU | `PAN_G2_UBO_PUSH`（**23**，位 0 片元、位 1 顶点、位 2 含写内存的 shader、位 4 计算。位 6、7 的索引预载默认关） | 位 2：TOTK fs `522a3d75` spill 16:37 → 0:0，每三角形 `GPU_ACTIVE` 约 −3%，`LS_MEM_READ_FULL`、L2 snoop 降到原厂附近。位 1：`COMPUTE_ACTIVE` −7%，`GPU_ACTIVE` 在波动内不变（TOTK、LOR）（2.69）。位 0 见 2.63 §2 | 2.69 §108、2.72 §80、§148 |
| 写入跟踪加宽只在可能写到被预载 buffer 时 | `PANVK_G2_BDA_WIDEN_TRACK`（**1**，2.63 起） | TOTK 诊断 `bufwstat per_s widen=6082/1283`，每帧约 47 次真正加宽，细化没有把它降到个位数（2.63 §2） | 2.63 |
| 常量偏移的 UBO 读标成可推测 | `PAN_G2_UBO_SPEC`（0） | 静态 CVT −1.9%，游戏里 TOTK +1.3%、LOR 持平偏差（拍平后原来跳过的读每个片元都执行）；位 2 变体持平 | 2.62 |
| 条件 uniform 的 if 不拍平 | `PAN_G2_UNIFORM_IF`（**8**，2.55 起） | LOR（DDR 锁频）设 8：每帧 GPU_ACTIVE −4.4%，指令发射 −11.6%（2.26）。2.11 的“不变（1.01）”是被 DDR 波动盖住了。阈值 2 / 4 / 8 结果一样（2.27） | 2.11、2.26、2.27 |
| uniform 重复计算提到入口块 | `PAN_G2_HOIST`（0） | 计数器不变，帧率在噪声内（2.15）。DDR 锁频重测：+0.7%，无收益（2.27） | 2.15、2.27 |
| 寄存器需求刚过档位时降档 | `PAN_G2_RA_TIGHT`（0） | ITER_FRAG_ACTIVE 1.01，帧率在噪声内 | 2.16 |
| 片元寄存器档位（只测量） | `PANVK_G2_FS_REGS_MIN`（0） | 全部声明 64 时 GPU_ACTIVE 0.98，不慢 | 2.16 |
| SSA 溢出余量 | `PAN_G2_SSA_SLACK`（2） | 全局调小在 2.4 中变差。exp440b 只对部分计算着色器另试余量 0，按编译结果择优 | 2.4、2.72 §19 |
| 只用一次的比较并入 CSEL | `PAN_G2_FUSE_CSEL`（**1**，2.55 起） | CVT −5%，LOR 帧率不变（2.20、2.22）。DDR 锁频重测：每帧 GPU_ACTIVE −1.5%（2.27） | 2.18、2.20、2.22、2.27 |
| 片元直接用 r0–r4 输入 | `PAN_G2_PRELOAD_DIRECT`（**1**，exp185 起，2.69 §63） | LOR 帧率不变（2.20），指令发射 0.999 / 1.008（2.22）。DDR 锁频重测：+0.5%，无收益（2.27） | 2.18、2.20、2.22、2.27 |
| VS 只写 FS 用到的 varying | `PAN_G2_LINK_VARY` 位 0（关） | DVS 图元增加，外部写 −9%，帧时间不变（2.22）。DDR 锁频重测（和 `VARY_NOFS` 一起开）：每帧 GPU_ACTIVE +2.3%，tiler 少 0.5 M、片元多 0.5 M（2.27） | 2.22、2.27 |
| 没有 FS 的 draw 把 VARY_SIZE 设为 0 | `PANVK_G2_VARY_NOFS`（0） | GPU_ACTIVE、片元时间都是 1.00 | 2.22 |
| 晚期 GCM 打开值编号 | `PAN_G2_GCM_VN`（Linux **62340**，Android **24580**，其他 **132**。位 0 片元、位 1 其它、位 2 片元两种都编择优、位 7 计算循环外提、位 8/9 共享读取配对和循环不变量外提、位 12 分支内生成图像写入地址与坐标、位 13 简化片元默认分支、位 14 延后计算条件、位 15 合并分支中的共享内存读取） | 位 0：LOR 每帧 GPU_ACTIVE −8.3%（27.19 → 24.93 M，三轮交替）。位 2（=4）：LOR −8.4%（同状态 27.07 → 24.80 M），指令发射 −12.3%；TOTK 的 7 个片元 shader 离线全部不采用，二进制和关时一样。合成回归 36/36。TOTK 游戏内未测 | 2.25、2.26 |
| 片元 shader 的 if 拍平上限 | `PAN_G2_SELECT_LIMIT`（0 = 沿用 64） | LOR（DDR 锁频）设 8：每帧 GPU_ACTIVE −3.8%，指令发射 −10.4%（2.26）。叠在 `UNIFORM_IF=8` 上没有额外收益，两者是同一件事（2.27） | 2.26、2.27 |
| ADPF 性能提示会话 | `PANVK_G2_ADPF`（0）、`PANVK_G2_ADPF_THREADS`（0） | 979 MHz 锁频 +19%（exp57，32.96 对 27.68）。不锁频 19.7 → 36.5 fps。TOTK 无收益。**默认待用户决定** | 2.20 |
| 在途数 2 | `PANVK_KBASE_MAX_INFLIGHT`（**2026-12-11 起默认 2**） | LOR 锁频 36 → 60 fps（栈 i + guard），默认配置 30 → 43；拉通知栏时界面比原厂差一档（2.56 的帧 fence 默认开以后和原厂持平） | 2.53、2.54 |
| 按帧计的在途上限 | `PANVK_KBASE_INFLIGHT_FRAMES`（**2**，exp314 起；2.63 起为 1，`ea91cc8`） | 上限 = n × 上一帧的提交次数（不低于 `MAX_INFLIGHT`，不超过 64）。锁频 TOTK 24.56 / 23.71 → 26.84 / 26.11（`=1`）；系统调频器 16.55 / 16.59 → 20.45 / 21.37 fps（+26%，原厂 22.40 / 22.18）；LOR 无变化（上限仍是 2）。与 `UBO_PUSH`、`WIDEN_TRACK` 一起，TOTK 每三角形 `GPU_ACTIVE` 旧 32.84 / 32.61 → 新 30.28 / 30.79（−6.7%，2.63 §13、§14） | 2.63 |
| 让系统的逐帧调频接管 | `PANVK_KBASE_FRAME_FENCE`（**2026-12-11 起默认 1**） | LOR 不锁频：GPU 定在 979 MHz，54–59 fps（跟 DDR 档位走；不接管是 51 或 60 两种状态，平均相当），SoC 低 5–15 °C；拉通知栏 14 轮没有慢档（不带标志 5 轮里 2 轮 28 fps）。TOTK 系统不接管，无变化 | 2.56 |
| 降低组优先级、缩短调度周期 | `PANVK_KBASE_GROUP_PRIORITY`（−1） | 没有收益 | 3 |
| BO 内存标志、提交结束刷新方式 | `PANVK_KBASE_MEM_SET/CLR`、`PANVK_KBASE_FLUSH_MODE`（0） | 合成测试 4% 以内。**`FLUSH_MODE=1` 在 LOR 里第 8 次提交卡死，内核软复位 GPU，游戏里不要再用** | 3、2.26 |
| 跳过 clear / copy（只测量） | `PANVK_G2_SKIP_OPS`（0） | 不能分账，游戏内容会变 | 2.12 |
| 屏障 kbase 同步对象归属（修复） | 无开关（`d0635cf`） | 修复复用 semaphore 时 present 拿到 −1 的问题。2.20 验证：exp42 early=64/64，exp55 early=0 | 2.19、2.20 |
| 间接 draw 后脏标记（修复） | 无开关 | 间接 draw 之后的直接 draw 读到副本数据。2.20 的 instbase 用例：exp42 FAIL，exp55 PASS | 2.19、2.20 |


## 全部开关

Android 上的属性名由环境变量名转换而来：全部小写，`_` 换成 `.`，再加 `debug.mesa.` 前缀，例如 `PANVK_G2_HSR` → `debug.mesa.panvk.g2.hsr`。

“默认”列是代码里的默认值（2026-12-14 核对）。非 0 的默认值都是经 A/B 确认的默认路径，不是“不改变行为”的实验开关。驱动侧：`SHARED_SB`、`DISPATCH_NOSIG`、`QUIET_SKIP=3`、`PASS_NOSIG=3`、`IRD=59`、`EMPTY_CLEAR=2`、`BARRIER_SB=3`、`INV_BY_STAGE`、`MEM_GROUP=10`、`EXPERIMENTAL`、`ZS_GUARD`、`ZS_PRELOAD`、`TIB_SIZE=65536`、`AFBC_CRC`、`CRC_INTERSECT`、`UNUSED_ATT=3`、`ANB_CRC`、`WSI_AFBC`、`BDA_WIDEN_TRACK`、`KBASE_MAX_INFLIGHT=2`、`KBASE_INFLIGHT_FRAMES=2`、`KBASE_FRAME_FENCE`。编译器侧：`BDA_PUSH`（Linux 32453，Android 5，其他 133，2026-12-26 更新）、`UBO_PUSH=7`、`GCM_VN`（Linux 62340，Android 24580，其他 132，2026-12-25 更新）、`UNIFORM_IF=8`、`FUSE_CSEL`、`PRELOAD_DIRECT`、`IDVS_SPEC`、`FOLD_FRAG_W`、`LUT3`、`TEX_SIZE_FAU=3`、`EMPTY_IF`、`ISEL=131327`、`MEDIUMP=1`、`AFBC_R32=5`、`AFBC_YTR`、`RESCHED`。

| 开关 | 默认 | 含义 |
| --- | --- | --- |
| `PANVK_G2_DIAGNOSTICS` | 0 | 1 时记录事件日志到 `Download/panvk-g2-driver-events.log`（文件要预先建好，8 MiB 上限），每 5 s 输出一行 `submitstat`（含 `extwait_ms`：提交在 CPU 上等外来 fence 的时间）和 `acqstat`（每秒 acquire 数、fence 未触发的次数、release 到下一次 acquire 的时间，2.26），`gapstat`（exp336 起：GPU 每秒空多久、几次、按长短分布；exp338 起空档前后等的是谁才有效，2 ms 以上的空档另写一行 `kbase gap:`，2.70 §49），每 2 万次绘制输出一次 early-ZS 直方图，并转储大 shader 的 NIR。v15 kbase 销毁最后一个 GPU 队列时，另输出尚未报告的非空末段，含 `submitstat final` 原始计数（2.72 §181）。仅开启诊断时解析 `PANVK_DEBUG` |
| `PANVK_G2_HSR` | 0 | 0/1/2，见 2.2 和 2.23。LOR 无收益，TOTK 变慢 |
| `PANVK_G2_HSR_PASS` | 0 | 配合 `PANVK_G2_HSR`：哪些 pass 开预处理。0 全部，1 带颜色附件，2 带颜色和深度，3 带颜色无深度，4 纯深度（2.58） |
| `PANVK_G2_DUMP_SPV` | 0 | 把翻译的 SPIR-V 模块写到 `Download/panvk-spv/`，`map.txt` 记二进制哈希到模块的对应（2.58） |
| `PANVK_G2_HSR_DISCARD` | 0 | 位 0：有 discard 但不写内存的片元 shader 也允许被 HSR 剔除（原厂这样设）。LOR 上剔除图元但主通道变慢，见 2.23；TOTK 上配合 `HSR_PASS=2` 在波动内（2.69）。位 1：HSR 更新为 LATE 的 draw 不在预处理里遮挡（2.69，无效果） |
| `PANVK_G2_SKIP_FS`、`PANVK_G2_SKIP_FS2` | 0 | 只用于测量：片元 shader 二进制字节数等于给定值的 draw 直接丢掉，画面会错。见 2.24 |
| `PANVK_G2_SKIP_FS_HASH`、`PANVK_G2_SKIP_FS_HASH2` | 0 | 只用于测量：片元二进制哈希（`FS_PROFILE` / `DUMP_BIN` 打出来的）等于给定值的 draw 直接丢掉。见 2.45 |
| `PANVK_G2_PROMO_IMM` | 8 | 驱动提升（UBO、BDA、纹理尺寸）留给编译器立即数的 FAU 槽数，进编译缓存 key。0 时 `ATTR_ISSUE` −7.5% 但 `GPU_ACTIVE` +0.7%（2.69 第 27 条） |
| `PANVK_G2_VS_PROFILE` | 0 | 只用于测量：CPU 侧按顶点二进制记 draw、顶点×实例、indirect 数，每 N 秒追加到 `Download/panvk-fsprof/vs-<pid>.txt`（2.69 第 25 条） |
| `PANVK_G2_DUMP_VS_LS` | 0 | 只用于测量（诊断模式下）：导出 ls ≥ N 的顶点 shader NIR（最多 2048 个，exp268 前 64 个）到 `Download/panvk-vsdump/`，文件名带模块名 |
| `PANVK_G2_DUMP_PRE` | 0 | 只用来查崩溃（exp304 起）。1：每个编译线程在编译前把 NIR 写到 `/data/data/<包名>/cache/g2pre-<线程号>.nir`，编完删掉，进程崩了剩下的就是正在编的着色器；2：全部保留，按哈希命名，`replay_nir` 能读。查 Eden 跑《星之卡比》崩溃时用过（2.70 §47） |
| `PANVK_G2_ZS_NODISCARD_HASH` | 0 | 只用于测量：片元二进制哈希等于给定值的 draw 按“shader 不会 discard”算 early-ZS 状态（`ZS Update` 提前、`Shader Modifies Coverage` 关），logcat 打一行 `panvk-zsnd`。shader 真的 discard 时画面会错。见 2.45 |
| `PANVK_G2_ZS_GUARD` | **1**（2.55 起） | 片元 shader 的所有 discard 都在同一个 FAU 字的标志位测试之下时（`pan_nir_g2_discard_guard()`，LOR 是 `xeFlags` 位 0），标志位为 0 的 draw 用“不会 discard”的 early-ZS 状态（第二张表 `earlyzs_lut_nd`）。CPU 填的字在录制时判断；BDA 提升的字在命令流里从 FAU 拷贝读出来判断。1：只在 kill / update 不同的 draw 上选；2：只有覆盖率标志不同的 draw 也选；3：选法同 1，但只换 `DCD0` 的 kill / update 位（测量用，结果和 1 相同）；4：选法同 1，但只对不写深度的 draw 生效（exp100 回归门通过，游戏内对照没做完）。见 2.45、2.46、2.48 |
| `PANVK_G2_ZS_GUARD_FPK` | 0 | 需要 `PANVK_G2_ZS_GUARD`。位 0：guard 判定不会 discard 的那份状态重新算 `Allow forward pixel to kill`（静态 `can_fpk` 只要 shader 能 discard 就是假）；位 1：1、4 档里两份状态只差这一位的 draw 也做选择。exp100 回归门通过（2.48），游戏内对照没做完。见 2.47、2.48 |
| `PANVK_G2_ZS_LOG` | 0 | 只用于排查：给片元二进制哈希，logcat 打 `panvk-zslog`（那组 draw 的 early-ZS、覆盖率、模板状态）和 `panvk-zsguard`（各类 draw 的累计数） |
| `PANVK_G2_TEXSZ_LOG` | 0 | 只用于排查：`TEX_SIZE_FAU` 打开时每编一个片元 shader 在 logcat 打一行 `panvk-texsz`（尺寸字个数） |
| `PAN_G2_TEX_SIZE_FAU` | **3**（exp185 起，2.69 §63） | 1：固定 binding、LOD 0 的 `textureSize()` 由驱动在录制 draw 时从描述符的主机副本填进 FAU 字，shader 不再 `LD_PKA` 读描述符和转换。只接受绑定后内容不会变的 set（非 update-after-bind、非 push descriptor、非 descriptor buffer）。见 2.45 |
| `PAN_G2_ISEL` 位 14 | 0 | 阴影比较 `FCMP + FCMP_AND + CSEL` 写成 `FCMP + CSEL.f32`。见 2.45 |
| `PAN_G2_ISEL` 位 15、16 | **开**（exp209 起） | 位 15（32768）：汇合块开头的拷贝和前驱末尾的拷贝合成并行拷贝；位 16（65536）：单用的右移接 AND 选成 `RSHIFT_AND.i32`。回放 0 失败、拷贝等价已核；热路径每线程只省约 0.37 条 CVT；未上机（2.50）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PAN_G2_AFBC_R32` | **5**（2.69 起） | 位 0：R32 单通道图像用 AFBC R8G8B8A8；位 1：R32G32 用 AFBC R16G16B16A16；位 2：不能做 YTR 的格式拒绝带 YTR 的修饰符。原厂的布局；复现里读拍数追平，游戏里没测出片元时间变化，游戏内画面没核对。见 2.46 |
| `PAN_G2_AFBC_R32` 位 3 | 关（2.72 §153） | 8，默认 5 → 试验 13。位 1 关闭时，仅为 v15 的 `R32G32_UINT` 颜色附件增加无 YTR 的 AFBC R16G16B16A16 选项。要求 2D、最优平铺、单采样、单 mip、单层，创建标志和外部句柄类型均为零。排除 WSI、显式 DRM 修饰符、STORAGE 和 HOST_TRANSFER，不走 `PANVK_G2_AFBC_STORAGE` 转换。位 1 同时开启时沿用原 RG32 规则，不受位 3 收窄。见[整数附件回读](BUILD_AND_TEST.md#整数颜色附件回读)。 |
| `MALI_G2_REPLAY_GUARD` | 未设 | `replay_nir` 打印每个片元 shader 的 discard 守卫（字、掩码、discard 条数） |
| `PANVK_G2_VT_NO_FRAG_WAIT` | 0 | 屏障处 tiler 不等 fragment。**不安全**，只用来测量 |
| `PANVK_KBASE_MAX_INFLIGHT` | 2 | 在途数：`vkQueueSubmit` 返回时这个队列还允许几次提交在跑。2026-12-11 从 1 改成 2（2.53、2.54）。1：每次提交等上一次跑完，界面完全不受游戏影响，LOR 帧率少 30–40%。`-2`：带 signal 的提交等上一个带 signal 的提交。其它负数：不限 |
| `PANVK_KBASE_INFLIGHT_FRAMES` | **2**（exp314 起；2.63 到 exp313 为 1，`ea91cc8`） | 0 关闭。n > 0 时在途上限 = n × 上一帧的提交次数（帧以 `QueueSignalReleaseImageANDROID` 为界，Linux 上从 exp429a 起以 `vkQueuePresentKHR` 为界，以前没有计帧，上限停在 2 次提交），不低于 `PANVK_KBASE_MAX_INFLIGHT`，不超过 64；不 present 的程序保持原来的上限。`latstat` 行有 `inflight_limit=`。属性 `debug.mesa.panvk.kbase.inflight.frames`，回退设 0（2.63 §10、§13、§14）。Eden《星之卡比》CPU 和 GPU 每帧耗时相近，1 帧时提交线程 39% 的时间阻塞在这里；2 帧站立 34.90 → 37.99 fps（+8.9%），3 帧 38.9（2.70 §49） |
| `PANVK_KBASE_FRAME_FENCE` | 1 | 上屏时另建一个带内核私有标志的 fence，系统的帧调度服务（SchedGenius）才接管游戏的 GPU / L3 / DDR 调频（2.56）。2026-12-11 加入并默认开。`0`：不带，系统不接管，LOR 拉通知栏时会掉进慢档。`2`：每个提交 fence 都带，会在 `perf_actuator` 里留脏条目，只作对照。 |
| `PANVK_KBASE_FRAME_FENCE_DONE` | 0 | 和 `FRAME_FENCE=1` 一起用：上屏时等待都已完成（或没有等待，游戏先在 CPU 上等过）也给这一帧一个带标志的 fence，从单独的 KCPU 队列立即触发，让系统帧调度能看到每一帧（exp200，2026-12-15 加入）。锁 GPU / DDR 的链里原厂和我们都不被接管（2.69 §90），所以还没在锁频条件下测；要测须不锁频，并先用 2.56 的 kprobe 查立即触发的 fence 会不会在 `queueBuffer` 登记前回调、留下脏条目。 |
| `PANVK_KBASE_WAIT_POLL` | 0 | 1：fence 等待者对提交自己的 sync file 先 `poll(fd, 0)`，未完成时直接 `poll()` 这些 fd 的 dup（最多 8 个，≤2 ms 一轮），不等事件线程转发。TOTK 三轮对照无差别；带它的回归 36 个 PASS（exp134）。在途数 16 时事件线程转发延迟 `hop_us` 74–96 µs，没有可省的空间（2.63 §6、§10） |
| `KBASE_CSF_TEST_LOST` | 0（exp253 加） | 只给测试用，要同时开 `PANVK_G2_DIAGNOSTICS`。n：第 n 次提交不交给 GPU，200 ms 后按 kbase 报告队列组出错处理；−n：同样，但不放行等它的 fence（exp252 以前的做法）。`vulkan_order <驱动> lost` 用它（2.69 §137） |
| `PANVK_G2_IND_FAU` | Android 0，其他 **1**（exp424 起） | 多条间接绘制的顶点着色器用到 `first_vertex` / `base_instance` 时，push uniform 只为真正执行的绘制各准备一份，不再按 `maxDrawCount` 准备（2.72 §14） |
| `PANVK_G2_FILL_CS` | Android 0，其他 **1**（exp427a 起） | 不超过 32 字节的 `vkCmdFillBuffer` 由命令流直接写，不再发一次计算（2.72 §14） |
| `PANVK_KBASE_GROUP_PRIORITY` | Android −1，其他 **3**（exp431a 起） | kbase 组优先级原值：0 高、1 中、2 低；−1 跟随 Vulkan；3 跟随 Vulkan，但自己建交换链、又没有要求优先级的程序用低（引擎是 zink 的除外）。kbase 对同优先级的组每 100 ms 轮换一次，游戏占满 GPU 时合成器最多等 130 ms（2.72 §14） |
| `PANVK_KBASE_QUEUE_PRIO` | 0（exp213 加） | 组内每个队列的优先级（1–15），每队列 4 位，从低位起是顶点 / tiler、片元、计算；0 = 全部为 1。原厂全部是 8。31 = 顶点优先，3871 = 顶点和计算优先；TOTK 锁频都没有变化（2.69 §118） |
| `PANVK_G2_TIB_SIZE` | **65536**（2.55 起） | 覆盖 tile buffer 大小。0 为不覆盖，默认 32 KiB（2.14）。代码 0 的分支未核对 |
| `PANVK_G2_WIDE_TILE` | 0 | v15 实验（2.72 §193）。设 1，仅对单采样、至少 3 个颜色附件、原有效 tile 为 1024 像素的 pass 尝试扩大到 2048 像素。原颜色分配须大于颜色半预算的 1/2 且不超过半预算，翻倍后 Z 占用须严格小于 Z 半预算。默认 64 KiB 下原颜色分配须大于 16 KiB 且不超过 32 KiB。960×540 多附件回放的 `FRAG_PTILES` 反而约翻倍，须结合耗时及 GPU 周期判断。 |
| `PANVK_KBASE_MEM_SET`、`PANVK_KBASE_MEM_CLR`、`PANVK_KBASE_FLUSH_MODE` | 0 | BO 内存标志、提交结束时的缓存刷新模式。合成测试中差别在 4% 以内 |
| `PANVK_G2_MEM_GROUP` | 10 | 普通读写 BO 的 memory group，0 关闭。2.1。LOR 里 12 没有收益（2.70 §7）。组号经内核映射到系统级缓存（SLC）的分区：1–9 为分区 4，10–18 为分区 5。组号除以 3 的余数决定策略：余 1 整帧最好，余 0 纹理等待少 13–20% 但整帧不快，余 2 接近不用 SLC。分区 5 好于分区 4，组 0 慢约 13%。默认 10 不变（2.72 §211 B，负结果） |
| `PANVK_G2_SSBO_ALIGN` | 0 | 覆盖 v15 的 `minStorageBufferOffsetAlignment`，可设 4、8、16；0 时 Linux 上引擎名为 vkd3d 的应用报 4，其他应用和 Android 报 16。只对 v15 生效，进编译缓存键。设 4 时，2、3、4 字的读写从任意字开始都正确，但 64 位原子在 4 mod 8 的地址上错误，所以默认只给 vkd3d 用（2.72 §211） |
| `PANVK_KBASE_FLUSH_ID` | **1**（exp281 起） | 提交时读 USER 寄存器页的 `LATEST_FLUSH`，放进 call 前那条 `FLUSH_CACHE2`，之后已经刷过就由 GPU 跳过（panthor 的做法）；映射失败时退回每次都刷。0：每次都刷。LOR 锁 979.2 MHz 每帧周期 0 和 1 没有差别（2.70 §7） |
| `PANVK_G2_IMPORT_GROUP` | 0 | dma-buf 导入（交换链、可导出内存）的 memory group。TOTK 里没测出收益（2.8） |
| `PANVK_G2_TILER_INITIAL_CHUNKS` / `PANVK_G2_TILER_MAX_CHUNKS` | 5 / 1024 | tiler heap 大小 |
| `PANVK_G2_EXPERIMENTAL` | 1 | 0 时关闭实验性特性 |
| `PANVK_G2_SHARED_SB` | 1 | VT→FRAG 用共享 scoreboard（SHARED_SB_INC/DEC）代替内存同步（2.3、2.5） |
| `PANVK_G2_PASS_NOSIG` | 3 | 位 0：FRAG 每个 pass 后不 signal；位 1（要求 SHARED_SB）：VT 每次 tiling 后不 signal；位 2（值 7）：不 signal 的队列也不再读同步对象地址（FRAG 每个 pass 少一条 load、一条加法和随之而来的等 LS；VT 每次 tiling 少一条 load、一条 move）。审计查出的死指令，exp104，未上机；合成探针里不带屏障的 pass 我们和原厂的 MCU 单价本来就持平（2964 对 2953 周期），预期收益很小 |
| `PANVK_G2_QUIET_SKIP` | 3 | 位 0：屏障里自上次 signal 后没有新工作的源队列不再 signal；位 1：管线屏障的跨队列等待推迟到等待方录新命令、自己 signal 前。LAZY_WAITS 打开时见 2.4 |
| `PANVK_G2_OWED_COMPUTE` | 0 | 需要 `PANVK_G2_QUIET_SKIP` 位 1、`LAZY_WAITS` 关。位 0：只有没录过工作的计算队列在等片元队列时，IRD 放宽照常进行，计算队列的等待记成欠账，到它要录命令、signal、命令缓冲结束等时机再结清；位 1：计算队列的只读缓存失效一起推后；位 2（值 4）**不安全**，只做反向对照。未上机（2.49） |
| `PANVK_G2_DISPATCH_NOSIG` | 1 | 应用的派发后不再 signal 计算队列的同步对象（屏障自己会排空再 signal） |
| `PANVK_G2_DISPATCH_PACK` | **0**（exp454a 起） | v15，3 同时开启两项。位 0 用 MOVE48 成对写入派发网格寄存器，高字超过 65535 时该对回退到两条 MOVE32。动态网格仅合并 X、Y 偏移的清零。位 1 在同一命令缓冲内为 TLS 和 WLS 均为 0 的计算派发复用独立的空存储描述符，非空描述符仍单独分配（2.72 §38） |
| `PANVK_G2_DISPATCH_PACK` 位 2 | 关（exp460a 起） | 4，单开 0 → 4，合用位 0、1 时 3 → 7。v15 连续直接派发只写变化的网格轴和 `WG_SIZE`，同步不变。首次完整写入。遇间接派发（未开位 4）、条件渲染、外层 CS 控制流、meta、poly、预编译内核或执行次级命令缓冲后，下一次直接派发重新写入（2.72 §46） |
| `PANVK_G2_DISPATCH_PACK` 位 3 | 关（exp462a 起） | 8，单开 0 → 8。v15 每个命令缓冲前 16 个需要 TLS 的计算派发，在录制结束时由 CPU 将全局 TLS 地址和大小写入各自的存储描述符，保留 WLS 字段。后续派发仍由 GPU 复制。TLS 分配档位不变（2.72 §48） |
| `PANVK_G2_DISPATCH_PACK` 位 4 | 关（exp464a 起） | 16，单开 0 → 16，与位 0–2 合用 7 → 23。v15 间接派发复用不变的偏移和 `WG_SIZE`，仍从参数缓冲读取三轴数量，转回直接派发时重写三轴。不读取工作组数量的间接派发可略过 push uniform 地址装载。间接派发改写 `num_work_groups` 后刷新 push uniform 的修复不依赖此位（2.72 §52） |
| `PANVK_G2_DISPATCH_PACK` 位 5 | 关（实验） | 32，单开 0 → 32。v15 直接和间接计算派发读取纹理或图像且有待执行的只读 L1 失效时（需 `INV_BY_STAGE` 和 `INV_LAZY` 位 1），照常发出失效命令，先设置计算状态和网格，间接派发还先发出三轴参数读取，再等待失效完成，之后才回写 `num_work_groups` 或启动计算。poly、meta、外层 CS 控制流、条件渲染或有未完成的 CS 写入时仍立即等待。两端实机校验通过，计时结果有分歧（2.72 §156） |
| `PANVK_G2_TASK_THREADS` | Android **4**，Linux 等其他平台 **3**（2.72 §183、§186） | v15 直接派发，沿 X 轴分组，排除 meta、poly 和使用 WLS/TLS 的程序。0 恢复原划分，1–4 见下，128/256 直接指定图像路径的线程预算。预算受寄存器容量限制，调整后完整任务数须至少为计算核心数的 4 倍。图像路径限读取图像的二维网格，网格 Y ≥2，工作组 X、Y 均 ≥2，两者 Z 均为 1。每任务最多 256 线程，仅在组数增加且不超过网格 X 时采用（2.72 §56、§106） |
| `PANVK_G2_TASK_THREADS=1` | 关（exp467e 起） | 在上述图像路径限制内自动选择 256 线程预算。要求 Valhall 统计中总指令数非零，纹理指令 ≥8 且占比 ≥10%，访存指令数不超过纹理指令数，`work_reg_count > 32`，无屏障和着色器时钟指令。不满足时沿用原划分（2.72 §57） |
| `PANVK_G2_TASK_THREADS=2` | 旧 Linux 默认值（exp500a 起） | 在上述图像路径限制内尝试 256 线程预算。仅限非内部、固定 8×8×1、无屏障和着色器时钟的计算程序。所有纹理操作均须为常量句柄的非数组二维 `txf`，最多 4 个句柄，每个最多 3 种 Y 坐标，总读取数 ≥16 且至少为各句柄行数之和的 3 倍。X、Y 各自沿第一个操作数回溯至对应的全局线程 ID 分量，最多经过 8 层整数加、左移、最小或最大值运算。第二个操作数须不发散，唯有整数加允许在两个 −8 至 8 的常量间条件选择。识别失败时沿用原划分（2.72 §106） |
| `PANVK_G2_TASK_THREADS=3` | 非 Android 默认 | 读取图像时同 2。其余仅在工作组为 64×1×1、网格 Y 和 Z 均为 1、X 至少为计算核心数的 8 倍且线程预算 ≥128 时，尝试把每任务 1 组改为 2 组。要求工作寄存器 ≤32，无屏障或着色器时钟指令，Valhall 统计中有 1–32 条指令、1–3 条访存指令，无循环和纹理指令。设 2 可单独关闭这项缓冲区优化（2.72 §183、§186） |
| `PANVK_G2_TASK_THREADS=4` | Android 默认（2.72 §186） | 仅启用模式 3 的一维缓冲区任务划分，读取图像的派发沿用模式 0。Android 设 0 可恢复旧默认。显式指定 2 或 3 时两端规则相同。 |
| `PANVK_G2_INDIRECT_REG_TASK` | **0**（exp469b 起） | 1 仅对 v15 使用 WLS 且工作寄存器数 >32 的间接计算派发生效，排除 meta、poly 和着色器时钟。沿用直接派发的寄存器约束估算每任务线程预算，将 X 轴每任务工作组数限制在 1 至原值之间。网格、内存分配与着色器不变。exp470a 起可用 `PANVK_G2_LIVE` 槽 6 做[同进程对照](BUILD_AND_TEST.md#同进程对照间接计算任务)（2.72 §60–61） |
| `PANVK_G2_INDIRECT_SKIP_EMPTY` | **0**（exp475a 起） | 1 仅对 v15 间接多绘制（`draw_count > 1`）生效，排除 poly、变换反馈和遮挡查询。GPU 读到 `INSTANCE_COUNT == 0` 时跳过 FAU 修补和 IDVS，仍递增 DrawID 并推进地址。可用 live 槽 7 对照（2.72 §69） |
| `PANVK_G2_FRAG_IMPLICIT_INV` | 0 | 1 时片元队列在屏障处不再显式失效只读缓存，依赖 RUN_FRAGMENT 自带的失效（2.3） |
| `PANVK_G2_FLUSH_DEDUP` | 0 | 1 时连续屏障之间没有新指令、也没有新的自等时，跳过已经做过的缓存刷新（2.3） |
| `PANVK_G2_LAZY_WAITS` | 0 | 1 时 VT 对 FRAG 的等待和计算队列的等待推迟到可能读到结果的 draw/dispatch 前再发（2.4） |
| `PANVK_G2_BARRIER_SKIP` | 0 | **不安全，只测量**。按位丢掉不涉及 HOST 的管线屏障里的部分内容：1 跨队列等待，2 片元自等，4 VT/计算自等，8 缓存刷新 |
| `PANVK_G2_SKIP_VS_HASH`、`PANVK_G2_SKIP_VS_HASH2` | 0 | **只测量**，画面会缺东西。丢掉顶点 shader 二进制哈希等于该值的 draw（`vs-<pid>.txt` 和 `0-<hash>.bin` 里的哈希，写成 `0x…`），用来给单个 shader 定价（2.69 §121） |
| `PANVK_G2_SKIP_CLASS` | 0 | **只测量**，画面会缺东西。按位丢掉某类 draw：1 没有片元 shader，2 顶点 shader 写内存，4 有片元 shader 且顶点不写内存，8 实例化，16 indirect，32 顶点 shader 用栈，64 扩展位置 FIFO（2.69 §123） |
| `PANVK_G2_TSD_PER_DRAW` | 0 | 1：顶点和片元 shader 都不用栈的 draw 指向大小为 0 的栈描述符。回归 36/0，TOTK 无收益（2.69 §124） |
| `PANVK_G2_VS_REGS_MIN` | 0 | **只测量**：顶点 shader 至少声明这么多寄存器（48 / 64）。64 时 TOTK 不变（2.69 §124） |
| `PANVK_G2_SKIP_VARY` | 0 | **只测量**：丢掉有片元 shader、每顶点 generic varying 不少于 N 字节的 draw（2.69 §125） |
| `PAN_G2_LINK_VARY` 位 1 | **开**（exp221） | v15：VS 和 FS 一起编译时用 `nir_opt_varyings` 删掉没用的和常量的 varying，再按分量打包（位 0 是旧的只删不打包）。tiler 迭代器 −10.5%，片元 +4.4%，`GPU_ACTIVE` +1.4%（2.69 §125） |
| `PANVK_G2_EARLY_VS` | **8192**（exp221） | N：顶点 shader 二进制不少于 N 字节、有片元 shader 的 draw，`VARY_SIZE` 至少报 96，硬件就不延迟它的 varying 着色；0 关。和 `PAN_G2_LINK_VARY` 位 1 一起：TOTK 每三角形 `GPU_ACTIVE` −2.0%，LOR −4.0%；TOTK 只开打包会慢 1.4%，收益几乎都来自这个开关（2.69 §126） |
| `PANVK_G2_BARRIER_SKIP_PAIRS` | 0 | **不安全，只测量**。第 i*3+j 位：子队列 i 不再等 j（0 VT、1 FRAG、2 计算）（2.4）。exp203 之前，IRD 延后片元信号的屏障里会连带删掉其他等片元队列的边（2.69 §97）。130（两条一起去）TOTK 每三角形 `GPU_ACTIVE` −10%，2 或 128 单去各 −1–2%（§98）；6（VT←FRAG 加 VT←COMPUTE）同样 −10%（§100）。exp227 之前单用 4 时 VT 仍有传递来的等计算队列（§132） |
| `PANVK_G2_FINISH_NOFLUSH` | **1**（exp209 起；exp203 加，原 0） | 1：kbase 上命令缓冲结束时不再做 L2/LSC clean（提交末尾已有 clean+invalidate）。TOTK 每帧 `CACHE_FLUSH_CYCLES` 240k → 176k，`GPU_ACTIVE` 不变（2.69 §98）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PANVK_G2_IDVS_STAGE` | 0（exp203） | `RUN_IDVS2.stage` 字段；原厂是 2（Vertex）。TOTK 无作用（2.69 §98） |
| `PANVK_G2_PROMO_REUSE` | **1**（exp209 起；exp203 加，原 0） | 1：push uniform 不脏、shader 和提升字的源都相同、中间没有依赖时，沿用上一个 draw 的 uniform 块，不再重拷提升字。TOTK `LSU_ACTIVE` −10%，`GPU_ACTIVE` 在噪声内；命中约 13%（2.69 §98、§99）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PANVK_G2_SBW_PARTIAL` | 0（exp203） | 位 0：共享 scoreboard 令牌只取到需要的那个，到上限时只取最老的；位 1：新令牌的 defer slot 并上同 entry 本命令缓冲里所有令牌的。位 1 = 1 时 TOTK 无作用（2.69 §98） |
| `PANVK_G2_BARRIER_SB` | **3**（2.62 起） | 屏障的跨队列等待走共享 scoreboard 令牌（entry 2–7），不再读写子队列 sync object。值是一个 entry 里最多留几个未取的令牌；0 关闭，回到 sync object。统计行 `sbwstat`（`left` 是 `SBW_LEAVE` 省掉的令牌）。见 2.62 |
| `PANVK_G2_SBW_LEAVE` | **1**（exp345 起） | 计算队列等片元的令牌已经有 `BARRIER_SB` 个没人取时，屏障不再给新令牌，也不再让计算队列把旧的全部等完；真要等的时候 `g2_sbw_wait()` 当场给一个。只在 `VT_TRACK` 位 11 开着时起作用。0：原来的做法。用例 `mrg-full`（2.70 §49） |
| `PANVK_G2_VT_ASYNC` | **13**（exp381 起；exp349–380 为 0） | 顶点队列在拷贝前后的等待，按位。位 0：屏障的目的阶段不含顶点队列时（拷贝、计算、片段），顶点队列不在屏障处排空自己，片段队列改为等它的信号；之后遇到写内存的顶点着色器才等。exp355 以前目的阶段含片段队列就不生效，而拷贝也算在片段队列上，所以对 Eden 的拷贝屏障没有作用。位 1 **不安全**，只做负对照：写内存的顶点着色器也不等。位 2（和位 0 一起开，即 5；要 `VT_TRACK` 位 1）：缓冲拷贝写的范围和前面绘制的顶点部分读的不重叠时，计算队列不等顶点队列，这个等待交给后面的片元队列。位 3（exp358 起，和位 0、`INV_LAZY` 位 0 一起开，即 `vt.async=13` 加 `inv.lazy=3`）：目的阶段含顶点阶段的屏障（全部 → 全部）也一样，对别的队列的等待照旧，只是不再等自己。计数在 `cftrack` 的 `vt_async`、`cv=`。卡比锁 1248 MHz 走动 54 → 60 fps（2.70 §51）。回退设 0 |
| `PANVK_G2_INV_LAZY` | **3**（exp381 起；exp356–380 为 0） | 屏障给顶点、计算队列做的只读缓存失效推迟，按位：1 顶点队列，2 计算队列。推迟到下一个着色器真的读纹理或图像的绘制、派发，每条命令缓冲开头算欠一次。要 `INV_BY_STAGE`（默认开）。计数 `cftrack inv=推迟/实际做`。`VT_ASYNC` 位 3 要它（2.70 §51）。回退设 0 |
| `PANVK_G2_END_DRAIN` | 0（exp346 起；2.62–exp345 相当于 1） | 主命令缓冲结束时，计算队列要不要等前面所有片元和顶点工作。只有写时间戳时才需要；2.62 改成令牌之后这个等待变成了每条都等。1：每条都等，只用来对比（2.70 §49） |
| `PANVK_G2_GS` | Linux 版 1，Android 版 0（exp417 起） | v15 上报告 `geometryShader`，用计算着色器模拟（`csf/panvk_poly_draw.h`）。开着时 scoreboard entry 0 用来限制计算队列领先 VT 多少次绘制。见 2.72 第 5 条 |
| `PANVK_G2_TESS` | Linux 版 1，Android 版 0（exp418 起） | v15 上报告 `tessellationShader`，TCS 和细分器用计算着色器跑，路径和 `PANVK_G2_GS` 共用。见 2.72 第 6 条 |
| `PANVK_G2_MSRTSS` | Linux 版 0，Android 版 1（exp420 起） | v15 上报告 `VK_EXT_multisampled_render_to_single_sampled`。驱动给每张带这个标志的图像多留 2×、4×、8×、16× 的副本，占 31 倍内存；zink 给几乎所有贴图都加这个标志。见 2.72 第 11 条 |
| `PANVK_G2_MARK` | 0 | 只用来查 GPU 卡死（exp421 起）。1：每个 dispatch 先等前面的跑完，把自己的编号和工作组数写进内存再运行；队列出错时在日志里打印卡住的那个和它前面的，共 24 个（着色器二进制哈希、大小、工作组），编译时打印哈希对应的 SPIR-V |
| `PANVK_G2_MARK_DIR` | — | 和 `PANVK_G2_MARK=1` 一起用（exp421b 起）：出错时把最近 24 个 dispatch 的 set 0 缓冲区各存前 1 MiB 到这个目录，文件名是 GPU 地址，日志里列出每个 dispatch 用了哪些 |
| `PANVK_G2_WLS_PAD` | Linux 版 1，Android 版 0（exp422 起） | v15 上给 4 KiB 以内的工作组共享内存每份多留一倍空位。有的游戏着色器会越过共享数组的末尾，紧挨着放时会改坏同时运行的别的工作组，见 2.72 第 12 条 |
| `PANVK_G2_WLS_BUDGET_MB` | **0**（exp455b 起） | v15，正值以 MiB 计。上次等待全部计算迭代器后累计的活跃 WLS 申请量达到阈值时，在下一次使用 WLS 的普通顶层计算派发前等待全部计算迭代器，允许复用存储块。meta 和嵌套派发不触发。实际用量可超过阈值，额外等待可能增加耗时（2.72 §39） |
| `PANVK_G2_XFB` | Linux 版 1，Android 版 0（exp423 起） | v15 上报告 `VK_EXT_transform_feedback`，用计算着色器做（`csf/panvk_poly_draw.h`）。vkd3d-proton 没有它就建不了 DX12 设备。见 2.72 第 13 条 |
| `PANVK_G2_ROBUST_IMAGE2` | Linux 版 1，Android 版 0（exp423 起） | v15 上报告 `robustImageAccess2`。vkd3d-proton 同样要求它。见 2.72 第 13 条 |
| `PANVK_G2_SKIP_CS` | — | 只用于排查：逗号分开的计算着色器二进制哈希，遇到就跳过这个 dispatch |
| `PANVK_G2_BARRIER_SB_MASK` | 0 | 探针：给每个令牌的 defer 掩码再并上这些 slot（掩码为 0 的立即模式 `SHARED_SB_INC` 固件判非法，2.62） |
| `PANVK_G2_BARRIER_SB_E7` | 7 | 探针：compute→FRAG 换用的 entry |
| `PANVK_G2_INV_BY_STAGE` | 1 | 屏障的只读缓存失效只放在跑目标阶段的子队列上（2.9、2.11）。exp328 起，源是片元队列写的东西时，片元队列自己也在作业做完后失效一次：作业载入附件会把旧像素读进纹理缓存，只在目标队列上失效不够。exp372 起只要目标阶段含顶点或计算就做，不看写明的读取方式（2.70 §49） |
| `PANVK_G2_HOST_BY_STAGE` | 0 | 没有作用：`normalize_dependency()` 先按屏障的阶段把 `MEMORY_READ` / `MEMORY_WRITE` 展开成具体访问，不含主机访问。2.69 §70 测不出差别也是这个原因（2.70 §49） |
| `PANVK_G2_IRD` | **59**（2.67 起；2.64 为 11；2.62–2.63 为 27） | 位 0：片元任务填 IRD 缓冲指针和 FLAGS_3；位 1：片元间屏障推迟排空，目标相同的 pass 才跳过；位 2（=7，含 0、1）不检查目标，**不安全**，vendor 行为；位 3（=11）目标不同且只有一个任务在途时用 IRD tile writeback wait 代替排空；位 4（=27）第一个屏障有等待者也放宽，信号挂在片元迭代器上异步发，**单用不安全**（丢掉读缓存失效，2.64 第 6 条）；位 5（=59，含位 4）失效保留、推迟到迭代器之后再发信号。设 0 关闭。放宽只保证附件按像素有序；exp328 起，片元着色器写内存的 pass 前面欠着屏障时照旧等片元迭代器空闲（2.70 §49）；exp367 起，前一个没等完的作业写过同一张签名表时不读旧签名，位 6（64）改成目标相同也等 tile 写回，对比用，位 7（128）照旧读签名，**会留下旧画面，只做负对照** |
| `PANVK_G2_UNUSED_ATT` | **3**（2.69 §46 起） | pass 结束时：位 0 没被改过的深度 / 模板不写回；位 1 另外没人测试就不跑深度预载；位 2 没有 draw 读写的颜色附件不预载不写回（带 CRC 表的跳过）；位 3 loadOp DONT_CARE 且没人读写的颜色附件不写回（2.64）；位 4 深度比较 ALWAYS/NEVER、模板两面 ALWAYS 不算读深度（2.69 §37，TOTK 没命中） |
| `PANVK_G2_UNUSED_ATT` 位 5 | 关（2.72 §145） | v15 实验位 32，默认 3 → 试验 35。单采样、深度与模板分平面且只使用其中一面时，跳过另一面的预载和写回。要求两面各自 LOAD 和 STORE 指向同一子资源，无 resolve、额外预载视图或强制写回。保留 pass 合并检查，排除挂起、恢复和 secondary，清除深度或模板时按两面都使用处理。 |
| `PANVK_G2_FBD_WRITE` | 0 | 位 0 颜色写使能挪到帧描述符；位 1 clean-tile 写使能挪到帧描述符；位 2 关 RT dithering。TOTK 上都无效果（2.64） |
| `PAN_G2_MEDIUMP` | 1 | 带 `RelaxedPrecision` 的 SPIR-V ALU 结果按 16 位算（spirv_to_nir 的 `mediump_16bit_alu`）：位 0 片元，位 1 其他阶段。原厂同样处理。TOTK 发射 −1%、`GPU_ACTIVE` −0.5%（2.69 §72–73） |
| `PAN_G2_UNROLL` | 0 | 片元 shader 里带采样的循环不展开：位 0 行程数不确定（有提前 break）的，位 1 全部；行程数 < 3 和为避免 scratch 必须展开的不动。TOTK 标题画面：412.8 MHz 无收益（2.69 §14）；238.74 MHz 按每个 quad 算的发射也没有差别（2.69 §80） |
| `PAN_G2_UNROLL` 位 8–15 | 关（exp474a 起） | v15 计算着色器保留采样循环的最小迭代次数，0 禁用。阈值 16、8、4 分别设为 4096、2048、1024。仅对次数精确且至少 3 次、达到阈值的循环标记不展开。保留显式提示和 NIR 强制展开要求，片元仍由低两位控制（2.72 §67） |
| `PAN_G2_AFBC_YTR` | **1**（2.69 起） | AFBC 图像不用 YUV 变换：位 0 R11G11B10F，位 1 其他浮点格式，位 2 全部。位 0：TOTK −1.7%，LOR 持平（2.69） |
| `PANVK_G2_AFBC_CRC` | **1**（2.69 §46 起） | 1 时 v15 的 AFBC 渲染目标也开 CRC（transaction elimination）。早期单开 TOTK 略慢；和 `CRC_INTERSECT`、`UNUSED_ATT=3` 一起 TOTK 约 −1%、LOR −2%（2.6、2.14、2.29、2.69）。exp361 以前清除色的签名会撞，换一种颜色清除时没画到的 tile 可能留着旧颜色（2.70 §49） |
| `PANVK_G2_CRC_BPP` | 4 | 建 CRC 表的像素字节数上限。8 时 RGBA16F 目标也有 CRC（AFBC 目标还要 `AFBC_CRC=1`）。合成测试持平原厂，LOR 整帧 +2.8%（2.28、2.29） |
| `PANVK_G2_CRC_ALIAS` | **1**（exp369 起） | 和别的图像或缓冲共用内存的图像不靠 CRC 省写回：后绑定的一开始就没有 CRC 表，先绑定的照常写和作废、只是不再读（exp370 起，已录好的命令缓冲也对）。0：旧做法，共用内存的 render target 会留下别人的画面（`vulkan_alias`，2.70 §49） |
| `PANVK_G2_AFBC_STORAGE` | **3**（exp409 起；之前是 0） | 带 storage 用途的颜色目标怎么压缩。Eden 等 yuzu 系模拟器给几乎所有颜色目标都加这个用途，驱动原来因此不用 AFBC。2：照样压缩，第一次写 storage 描述符时另分配一份不压缩的内存，把内容转过去，之后不再压缩（exp409 及以前在每张图像后面都预留这份内存）；只适合边录命令边写描述符的程序。3：只对引擎名是 `yuzu Emulator` 的程序按 2 做，并且记住被写过的尺寸和格式，之后同样的图像一开始就不压缩。0：不压缩。1：只用来估价，往压缩图像的 storage 写入会丢掉。只管 2D、单层、单 mip、单采样、不小于 128×128 的图像。它按线程认“谁写的描述符”，所以 2 生效时不建录制线程（`PANVK_G2_RECORD_THREAD` 设成什么都一样，日志里有 `panvk record: off, afbc.storage is on`）。卡比热机整机功耗 8.9 → 7.7 W（2.70 §54） |
| `PANVK_G2_CRC_INTERSECT` | **1**（2.69 §46 起） | 1 时 `force_clean_tile` 不再因为有 CRC 把 INTERSECT 改成 ALWAYS（去掉 `has_crc` 项）；只和 `PANVK_G2_AFBC_CRC=1`、`PANVK_G2_CRC_BPP=8` 一起开才有意义。2.69 起默认开。上机结果见 2.43 A |
| `PANVK_G2_ZS_EXP` | v15 Linux 1，Android 0（exp440a 起） | 位 0 允许写深度的片元着色器提前剔除，深度仍在着色后更新。要求深度不变或声明的保守深度方向与比较匹配，有深度附件、开深度测试和裁剪、单采样。深度边界测试、深度偏移、深度钳制、保守光栅化、遮挡查询、着色器全局写入、模板测试或深度测试失败时修改模板等情况均回退。位 1 强制提前剔除，**会出错**，仅用作负对照（2.72 §16–§18） |
| `PANVK_G2_ZS_PRELOAD` | **1**（2.55 起） | ZS 预载 frame shader 的模式：0 `PREPASS_ALWAYS`（默认），1 `PREPASS_INTERSECT`，2 `INTERSECT`（2.12）。开 HSR 时 2 会画错（2.69 §31） |
| `PANVK_G2_ZS_PRE_HSR` | 0 | 位 0：深度预载 DCD 设 HSR 可被剔除、late 更新、z_write_or_stencil（照原厂合成抓帧）；TOTK 开 HSR 时无变化（2.69 §32） |
| `PANVK_G2_SKIP_OPS` | 0 | **不安全，只测量**。位 0 丢掉 `vkCmdClearAttachments`，位 1 丢掉写 AFBC 的 `vkCmdCopyImage2`（2.12） |
| `PANVK_G2_FRAG_SKIP` | 0 | 只测量：W×10000+H，渲染区域为 W×H 的 pass 片元范围缩成一个 tile，输出错误（2.14） |
| `PANVK_G2_FS_REGS_MIN` | 0 | **只测量**：片元 SPD 声明的寄存器数至少为该值（只往上取整），同一个二进制按更低占用率跑（2.16） |
| `PANVK_G2_ALPHA_ONE` | **0**（2.72 §188） | 1 在 v15 单采样目标上按附件检查四分量浮点输出，要求单次写入且 alpha 可静态确定为 1。全通道写入，两路均为 ADD、目标因子均为 ONE_MINUS_SRC_ALPHA，RGB 源为 ONE 或 SRC_ALPHA，alpha 源为 ONE。RGBA8、BGRA8 UNORM 直接写，RGBA8 sRGB 保留硬件混合并把目标因子改为零。排除双源输出、读取颜色输出、逻辑操作、alpha-to-one 和旧式抖动。开启诊断时查 `alpha_one` 记录。 |
| `PANVK_G2_EMPTY_CLEAR` | **2**（2.67 起） | 位 0：只用于测量，零 draw、只清整张线性颜色图的 pass 不跑（之后的 LOAD 会读到旧内容）。位 1：只对 Android 交换链图（无 STORAGE / INPUT_ATTACHMENT 用途），清屏 pass 不跑，下一个覆盖整图的 LOAD + STORE pass 改成 CLEAR；遇到别的布局的图像屏障、别的用法、`ExecuteCommands`、`EndCommandBuffer` 时补发 `CmdClearColorImage`。位 2：只用于测试，不限交换链 |
| `PANVK_G2_ANB_CRC` | **1**（2.68 起） | 1：Android 交换链图像用单独的 BO 放 CRC 表，开 transaction elimination（带 STORAGE usage 的不开）；2：带 STORAGE 也开，只用于测量。LOR 上无收益（2.21） |
| `PANVK_G2_WSI_AFBC` | **1**（2.69 起；Linux 版 **0**，2.72） | 交换链（以及 Android 16 loader 用来定交换链 usage 的 `android_ahb_image_usage`）不再带 `MALI_GRALLOC_USAGE_NO_AFBC`，按 gralloc 报的布局导入（含 XRing gralloc 的 `0x0800000000000071`），不能用就拒绝。0 恢复 linear |
| `PANVK_G2_BLIT_LAYER_ZERO` | **0** | 1 让 v15 对单层二维彩色 blit 直接使用视图内第 0 层。只影响符合条件的区域，多层、3D 和 resolve 保持原路径。Android 对照耗时上升，仅供[实验](BUILD_AND_TEST.md#检查单层和多层-blit)（2.72 §121） |
| `MESA_VK_WSI_DEBUG=wayland` | 关 | 按 Wayland 交换链记录前 N 次提交（N 为图像数），之后每逢提交序号为 256 的倍数时记录。仅诊断，不启用线性交换链或显示缓冲申请。字段见[交帧检查](BUILD_AND_TEST.md#检查-droiddeck-线性显示缓冲)（2.72 §120） |
| `PANVK_G2_WL_LINEAR` | **0** | 1 允许 kbase v15 的 Wayland 交换链省去 PRIME 中转。仅当合成器公布 `droiddeck_ahb_v1`、主设备号为 0、仅提供 LINEAR 修饰符且格式为 RGBA8 或 BGRA8 的 UNORM / SRGB 时生效。保留原同步，其他情况沿用原设备判断（2.72 §119） |
| `PANVK_G2_DISPLAY_BUFFERS` | **0** | 1 在 Linux 非 Android 的 kbase v15 上向同 UID 的独立服务申请 AHardwareBuffer。限单独分配、仅导出 dma-buf 的线性 RGBA8 UNORM / SRGB 二维图，单平面、单层、单级、单采样、零偏移，用作颜色附件、存储图像或 WSI 传输目标。WSI 要求隐式同步时不用此路径。每图一个连接，随内存释放。拒绝、超时、回复异常、导入失败或不适用时走原分配路径。BGRA 不换通道（2.72 §119） |
| `PANVK_G2_TILED_BLOCKS` | 1 | 1：任何块尺寸的 2D 压缩纹理（ASTC 5×5 到 12×12 也算）都用 U 交错平铺；0：只有 4×4 块的平铺，其余是 LINEAR（exp300 之前的做法）。应用自己设了 `BLOCK_TEXEL_VIEW_COMPATIBLE` 的、3D 的仍然是 LINEAR。TOTK 里测不出差别（2.70 §43） |
| `PANVK_G2_BC_SYNC` | **1**（exp308 起） | **在 Mali-G2（v15）上不起作用**：v15 原生解码 BC1–BC7（`TEXTURE_FEATURES_0 = 0xc3ffff9e`，十个格式位全有），转码 `panvk_bc_emu` 只在 arch 6–7 启用。以下说的是 v6 / v7。BC4–BC7 模拟：拷贝进这种图像后，驱动要再跑一次转码（读平面 0，写隐藏的平面 1）。1：拷贝在计算队列上时，转码前只等计算队列自己，转码后不再加屏障（之后采样它的工作经应用自己的屏障等拷贝，屏障源阶段含拷贝，覆盖同一队列上的转码）；转码的派发说明读写的是这张图像，`VT_TRACK` 不再把它当成写了未知内存。0：转码前后各一道所有命令到所有命令的屏障（原来的做法）。拷贝走图形管线时仍是两道全屏障（2.70 §47） |
| `PANVK_G2_WSI_STORAGE` | 1 | 0：AHardwareBuffer 图像（Android 16 loader 建交换链时就查这个）拒绝 STORAGE 用途。LOR 会自己去掉 STORAGE 重试，改用片元呈现，交换链就能用 AFBC |
| `PANVK_G2_AFBC_RAWCOPY` | 0（exp282 起） | v15：同格式、同修饰符、16×16 稀疏 AFBC、64 位纹素的 `vkCmdCopyImage` 用计算 shader 按超级块原样搬表头和压缩数据。区域要 16 对齐（或到目标的边）。好压的内容快 3–5 倍，难压的慢约 8%；LOR 里约慢 2%（2.70 §5、§6） |
| `PANVK_G2_SETENV` | 空 | `名=值;名=值`，在应用建设备之前写进它的环境变量，已有的不覆盖。属性 `debug.mesa.panvk.g2.setenv` 最长 91 个字符；给不能带启动参数的应用（LOR 的 `LO_*`）用 |
| `PANVK_G2_VARY_NOFS` | 0 | 1：没有 FS 的 draw 报 `VARY_SIZE` 0。LOR 上 DVS 再翻倍，帧时间不变（2.22） |
| `PANVK_G2_ADPF` | 0 | 目标帧率。0 关。给提交和 present 的线程建 Android performance hint 会话，每次 present 上报帧间隔（2.20）。**默认待用户决定（0.6）** |
| `PANVK_G2_ADPF_THREADS` | 0 | 和 `PANVK_G2_ADPF` 一起用：每约 4 s 把本进程最忙的 k 个线程（最多 6）放进会话。LOR 979 MHz 锁频约 +19%，不锁频 19.7 → 36.5 fps（2.20） |
| `PANVK_G2_TRACE_AFTER_S` | 0 | 诊断日志在启动多少秒后才开始写逐条事件（`submitstat`/`recstat` 不受影响）。开诊断量帧率时一定要设大（如 100000），否则逐条事件让录制慢约三倍（卡比掉到 23 fps） |
| `PANVK_G2_TRACE_FILE` | — | 诊断日志路径；TOTK 要指向应用自己的外部目录并预先建好文件（见 `tools/work/chain-rec.sh`） |
| `PANVK_G2_LIVE` | 空 | 仅测量用，指定应用可读写的映射文件。64 个 int32，槽号从 0 开始，−1 沿用原值。槽 0 覆盖 `ZS_EXP`，槽 4 控制 `VT_TRACK` 位 14，槽 5 选择采集进程。槽 6、7 以 0/1 分别控制 `INDIRECT_REG_TASK`、`INDIRECT_SKIP_EMPTY`，只影响新录制的命令。exp478a 起，槽 8 仅在 `PANVK_G2_IDVS_EARLY=0` 时生效，`vkBeginCommandBuffer` 读取一次，0 用 Deferred，1 用 Early，整条命令缓冲保持该模式 |
| `PANVK_G2_TRACE_WINDOW` | 0 | 与 `PANVK_G2_DIAGNOSTICS=1`、`PANVK_G2_PASS_PROF=2` 或 `4`、`PANVK_G2_LIVE` 和预建的 `PANVK_G2_TRACE_FILE` 配合。槽 5 写目标 PID 记录连续事件及 present 边界，写 0 暂停，写负 PID 导出 GPU 时间戳，结束后恢复原值。exp439b 起逐事件日志阈值从 8 MiB 提至 64 MiB，仅此模式生效。用 [frame_capture.py](../analysis/frame_capture.py) 采集及离线核对（2.72 §17） |
| `PANVK_G2_DUMP_BIN` | 0 | 1：把加载的着色器写到 `Download/panvk-bin`，用 `tools/v15_bin_stats.py` 解码（2.2） |
| `PAN_G2_RESCHED` | 1 | 编译器的重新调度开关，进编译器 key（151c40e 修了 key 漏掉它的问题，见 2.18） |
| `PAN_G2_SSA_SLACK` | 2 | SSA 溢出的起始余量，进编译器 key。v15 上 `PAN_G2_SPILL` 非零时，分配失败自动按 4 一级加到最多 +28（2.69 §139），不超过寄存器上限的一半 |
| `PAN_G2_SPILL` | Android **785**，Linux **787**，其他 **771**（exp546a 起） | 进编译器 key。0 每个溢出值一个槽，分配失败就逐个溢出。非零时，互不冲突的 phi 来源和结果共用一个栈槽，不同时存活的溢出值共用内存，并在分配失败时加大 SSA 余量（exp257，监视堡 31 → 40.5 fps，2.69 §139）。位 1 让已分配成功但仍有溢出读写的高压力计算着色器另试一次余量 0。仅在总读写数和溢出代价都下降、各项读写数、寄存器档位、TLS、指令数和代码大小均不增加时采用（2.72 §19） |
| `PAN_G2_SPILL` 位 2 | 关（exp450b 起） | 4，先关位 4，Linux 771 → 775，Android 769 → 773。限 v15 非内部计算着色器，已分配 64 寄存器档位，原无 scratch 且溢出 1–256 字节。对入口块仅写一次、随后读取的直接标量 TLS 槽，按读取次数从多到少用全程序空闲的 `r48–r63` 保留值。按原始溢出代价选择变体，按优化后的读写数报告统计（2.72 §33） |
| `PAN_G2_SPILL` 位 3 | 关（exp451b 起） | 8，开位 2、关位 4，Linux 775 → 783，Android 773 → 781。v15 非内部计算着色器的普通 ALU 指令直接读取保留溢出值的高寄存器，省去读回 MOV，保留半字选择。要求同一基本块的后续 32 条指令内完整覆盖原目标寄存器，此前最多 8 个源操作数读取它（2.72 §34） |
| `PAN_G2_SPILL` 位 4 | Android、Linux 开，其他关（exp546a 起） | 16，单独关闭用 Android 769、Linux 771。优先于位 2、3，不做 ALU 直接读取。限 v15 非内部计算着色器、64 寄存器档、原无 scratch、溢出 1–256 字节。对直接且对齐的标量 TLS 槽，跨基本块和循环计算活跃区间。排除程序入口就需要已有值的槽和写过半字的寄存器。每个选中槽独占一个 `r48–r63` 中的寄存器，只要求在槽活跃期间及访问点无冲突（2.72 §42、§159） |
| `PAN_G2_SPILL` 位 5 | 关（exp461a 起） | 32，依赖位 2 或 4，Linux 787 → 819，Android 785 → 817。限 v15 非内部计算着色器，原无 scratch、TLS ≤ 256 字节。把部分溢出值保留在寄存器后，压紧剩余直接标量 TLS 槽，宽访问及与其重叠的槽不动。仅在按 16 字节对齐后容量下降时采用，保留变体选择规则（2.72 §47） |
| `PAN_G2_SPILL` 位 6 | 关（exp463b 起） | 64，Linux 787 → 851，Android 785 → 849。v15 计算着色器分配寄存器后，同块内连续地址的标量 TLS 读回与普通 ALU 交替且目标寄存器相同时，可合并为 2–4 字读取并改写 ALU 源。exp463c 起原目标可为奇数。宽读须以偶数寄存器开始，优先沿用符合条件的原起点，也可在已分配范围内另选连续空闲寄存器，不足则回退。不跨 16 字节边界，整组寄存器在末尾不再活跃，排除半字写入等情况（2.72 §50、§51） |
| `PAN_G2_SPILL` 位 7 | 关（exp473a 起） | 128，Linux 787 → 915，Android 785 → 913。v15 计算着色器发生寄存器溢出时，允许在使用处重新执行 S32/U32 到 F32 的转换。仅接受稳定的 FAU uniform 源，要求结果写入完整寄存器字，保留原源操作数和舍入方式（2.72 §66） |
| `PAN_G2_SPILL` 位 8 | 开（exp520a 起） | 256，单独关闭用 Android 529、Linux 531、其他 515。仅 v15 非内部片元程序。SSA 溢出选择时，已有栈副本且不能重算的值若下次使用距离 `0 < d < DIST_INFINITY − 128`，按 `d + 128` 排序，优先腾出其寄存器。部分程序 TLS 会增大（2.72 §127） |
| `PAN_G2_SPILL` 位 9 | 开（exp521a 起） | 512，单独关闭用 Android 273、Linux 275、其他 259。v15 非内部片元程序中，在循环头逐出本块定义、仍在入口寄存器集合且无栈槽的单分量 phi 时，若首次使用位置有限且严格晚于当前指令，且每个前驱只有一个后继，直接把 phi 目标改为内存。其余沿用原写回路径（2.72 §128） |
| `PAN_G2_SPILL` 位 10 | 关（2.72 §166） | 1024，Android 785 → 1809，Linux 787 → 1811。仅 v15 非内部、非混合片元程序，要求原无 scratch 且发生寄存器溢出。寄存器分配后，同一基本块内的两次直接 TLS 回读若偏移和起始寄存器相同，尝试在前一处按较大宽度读取一次。中间仅允许符合条件的 ALU 指令，不得改写目标寄存器或读取扩宽后新增的寄存器。 |
| `PAN_G2_SPILL_CHECK` | 未设 | 只在本机回放用：检查每次填充读到的栈槽里确实是要的那个值，打印 `SPILL_CHECK ok` / `SPILL_CHECK FAIL`（2.69 §139） |
| `PAN_G2_QUAD_CLPER` | Android **1**（exp257 起），其他 **7**（exp425d、exp430b 起） | v15：quad swap、常量通道的 quad broadcast、`shuffle_xor` 1–3 各用一条 `CLPER`，进编译器 key。位 1：所有 shuffle、归约和扫描用 `CLPER` 做，不再逐线程循环；位 2：计算着色器里每个线程都对同一地址做的原子操作合成每 warp 一次（2.72 §14）。0：各展开成一个循环（2.69 §139） |
| `PAN_G2_LATENCY` | Android 0（exp268 起有），其他 **96**（exp432a 起；exp429a–431b 是 32） | v15：让内存往返少串行几次，进编译器 key。位 0：读不等别的读，只等前面的写（所有阶段）；位 1：顶点输出的写不等内存访问，别人也不等它；位 2：顶点着色器在寄存器分配前按延迟重排；位 3：顶点着色器里的小 if 改成选择；位 4：顶点着色器的读不往下沉，并提前到地址已知的地方。位 8–15：位 2 最多占几个寄存器，0 表示 44。溢出时自动先去掉位 4、再去掉位 2 重编（2.69 §140）。LOR 设 1，锁 979.2 MHz 每帧周期没有变化（2.70 §7）。位 5（计算）、位 6（片元）：按延迟重排，让互不依赖的读取一起发出，只在不多溢出、不升寄存器档时采用；位 6 在 Tiny Glade 里每帧 GPU 时间 16.51 → 15.79 ms（2.72 §14） |
| `PAN_G2_LATENCY` 位 7 | 关（exp442a 起） | 128，Linux 试验值 224（默认 96）。同一基本块内，只有能证明当前直接 TLS 访问与槽内全部未完成的内存访问不重叠时，才省略该槽的内存等待。同槽范围取并集，跨块、地址未知或非 TLS 访问保留原有等待。屏障和寄存器依赖不变（2.72 §23） |
| `PAN_G2_LATENCY` 位 16 | 关（2.72 §116） | 65536，Linux 96 → 65632，Android 0 → 65536。保留低 16 位，位 16 单独计入编译缓存键。仅 v15 顶点阶段启用记分板时，在 `va_assign_slots` 分配槽号之后、`va_assign_scoreboard` 计算等待之前调整指令顺序，保留原槽号。将同块的 `LD_ATTR`、`LD_ATTR_IMM` 或 `LD_PKA_*` 连同最多两条相邻的地址加法提前，最多跨过 24 条独立 ALU。遇寄存器读写冲突、已有 flow、消息、分支、副作用或非固定 FAU 则停止。 |
| `PAN_G2_LATENCY` 位 17 | 关（2.72 §134） | 131072，Linux 96 → 131168，Android 0 → 131072，计入编译缓存键。仅 v15 非内部顶点程序，显式位 2 优先。基本块最多 4096 条指令，UBO 段的 96 / 128 位 `LD_PKA` 至少 2 条且多于其余 LOAD 和 ATTRIBUTE 之和。跳过含纹理、原子、屏障或调度屏障的块。先择寄存器压力低的顺序，再从首条就绪指令及其后 16 个原位置中选就绪指令。位 8–15 为 0 时目标 24 个寄存器，原峰值更高时保留原上限，溢出时沿用关闭调度重编的回退。 |
| `PAN_G2_LATENCY` 位 18 | 关（exp534a 起） | 262144，Android 0 → 262144，Linux 96 → 262240，计入编译缓存键。仅 v15 非内部统一 IDVS 顶点程序，要求布局已知且 `generic_size_B` 至少 96 字节。只将通用 varying 输出 STORE 的 ESTREAM 提示改为 ISTREAM，位置输出、NIR 访问属性和依赖不变。§138 临时原型已撤回，此位含义以 2.72 §142 为准。 |
| `PAN_G2_LATENCY` 位 19 | 关（2.72 §143） | 524288，Android 0 → 524288，Linux 96 → 524384，计入编译缓存键。仅 v15 非内部统一 IDVS 顶点程序，要求 `outputs_written == VARYING_BIT_POS`，且 `per_view_outputs`、`writes_memory`、`uses_memory_barrier` 均为零，`xfb_info` 为空。符合条件时将 `load_shader_output_pan` 固定为 `VA_SHADER_OUTPUT_POSITION_BIT`，其余沿用原统一 IDVS 路径。 |
| `PAN_G2_LATENCY` 位 21 | 关（exp541c，2.72 §149） | 2097152，Android 0 → 2097152，Linux 96 → 2097248，计入编译缓存键。仅 v15 非内部、非混合片元程序，要求启用立即数提升。寄存器分配后折叠同一基本块内只用一次的 32 位立即数。零移位 AND 的小掩码（小于 128）优先查 LUT，否则复用或追加 FAU 字，字索引须小于布局上限和 128，且通过 FAU 选页校验。仅当两版均无循环且至少一版发生折叠时，GCM 才额外接受实际指令更少、估算周期与访存和纹理开销不增、二进制不变大的候选，原资源限制不变。见[复现步骤](BUILD_AND_TEST.md#片元立即数折叠)。 |
| `PAN_G2_LATENCY` 位 22 | 关（2.72 §151） | 4194304，Android 0 → 4194304，Linux 96 → 4194400，计入编译缓存键。仅 v15 非内部、非混合的片元或计算程序。寄存器分配后，若同一基本块内两次纹理读取之间最多有 16 条符合条件的运算指令，尝试把前一次的结果改放到当前寄存器档内空闲、偶数起始的连续寄存器中。仅在数据依赖允许时将相关运算移到第二次读取之后，解除寄存器复用造成的等待。 |
| `PAN_G2_LATENCY` 位 23 | 关（exp548a，2.72 §162） | 8388608，Android 0 → 8388608，Linux 96 → 8388704，计入编译缓存键。仅 v15 非内部、非混合片元程序。寄存器分配后，尝试把同一基本块内相邻的零偏移 F32 双分量中心插值和隐式 LOD 二维采样融合为 `VAR_TEX_BUF_SINGLE`。要求坐标无需保留、句柄来自 FAU 第 0 页、F32 输出从 R 起连续。 |
| `PAN_G2_LATENCY` 位 24 | 关（2.72 §168–169） | 16777216，Android 0 → 16777216，Linux 96 → 16777312，计入编译缓存键。仅 v15 非内部计算程序，工作组大小固定且 X ≥ 8。排除控制流分歧的块。二维坐标各轴取对应的全局调用 ID，可加 uniform 偏移，最外层可用 uniform 掩码做按位与。寄存器分配后，若同一块内两条同坐标 `TEX_FETCH` 之间的 1–12 条白名单 ALU 指令用到首次读取结果，且寄存器依赖允许，将第二次读取提前到第一次之后，保持消息顺序。 |
| `PAN_G2_LATENCY` 位 25 | 关（2.72 §171–172） | 33554432，Android 0 → 33554432，Linux 96 → 33554528，计入编译缓存键。v15 非内部程序的 32 位标量加法中，若高位来自单次使用的左移 8、16、24 位或高半字插入，且能证明低位不会向高位进位，则用一条 `LSHIFT_OR.i32` 组合两个字段。 |
| `PAN_G2_LATENCY` 位 26 | 关（2.72 §171–172） | 67108864，Android 0 → 67108864，Linux 96 → 67108960，计入编译缓存键。仅 v15 非内部、非混合片元程序，需启用记分板。同一基本块连续的 F32 中心插值 `LD_VAR_BUF_IMM` 中，相邻指令使用不同等待槽且目标寄存器与当前序列不重叠时，将后续位置更新从 `STORE` 改为 `RETRIEVE`。仍分别读取各项 varying。 |
| `PAN_G2_LATENCY` 位 27 | 关（2.72 §173） | 134217728，Android 0 → 134217728，Linux 96 → 134217824，计入编译缓存键。仅 v15 非内部、非混合片元程序。寄存器分配前，仅检查入口块前 64 条指令中的首个 `DISCARD.f32`。若紧邻其前有至少 8 条连续的可重排纯算术或 `SPLIT.i32`，保留判定条件、`SPLIT` 和两者的依赖，将其余独立算术移到丢弃判定之后。两组内部顺序均不变。 |
| `PAN_G2_RA_STATS` | 未设 | 设置后打印 `RA_STATS`（寄存器需求 `demand=`、溢出和填充条数，2.16）、`PHI_STATS`（溢出 phi 的边怎么处理，2.69 §139）和 `RA_RETRY`（额外尝试是否采用，`keep=1` 表示采用，2.72 §19） |
| `PAN_G2_RA_TIGHT` | 0 | N：片元 shader 寄存器需求只比 32/48 多不到 N 个时封顶再编，溢出少量值换低一档，进编译器 key。LOR 上无收益（2.16） |
| `PAN_G2_FOLD_FRAG_W` | **1**（2.61 起） | 片元 shader 里 `(x * gl_FragCoord.w) * (1 / gl_FragCoord.w)` 折成 `x`，进编译器 key，只对 v15。0 关闭。见 2.61 |
| `PAN_G2_LUT3` | **1**（2.61 起） | 至多三个输入的按位表达式按真值表重建，进编译器 key，只对 v15。0 关闭。见 2.61 |
| `PAN_G2_KBITS` | 0 | 位 0：编译器里的已知低位常量折叠；位 1：移位常量按已知低位对齐，同一 vec4 行共用地址计算（2.69 第 29 条，游戏内持平）。位 0 原说明：（`compiler/pan_nir_g2_kbits.c`，进编译器 key）。TOTK 离线 157 个 shader 65 310 → 64 626 条（−1.05%）。游戏里组合中看不出单独效果，保持关（2.63 §4、§12） |
| `PAN_G2_UBO_SPEC` | 0 | 位 0 片元、位 1 其它阶段：句柄和偏移都是常量的 `load_ubo` 标成可推测，select 就能拍平包着它的分支；位 2 只标读了不止一处的字。进编译器 key，只对 v15。游戏里没有收益（2.62） |
| `PANVK_G2_EARLY_ZS` | **1**（exp570 起） | v15 提前深度测试。1 启用下行位 4 的条件判断，0 关闭。显式设置的 `PAN_G2_NO_ATEST` 优先。修改后完全退出游戏再启动。 |
| `PAN_G2_NO_ATEST` | **16**（exp570 起，关闭 `PANVK_G2_EARLY_ZS` 时为 0） | 显式设置时使用整个掩码，含 0，不叠加默认位。位 0 对无 discard 的片元程序省去 `ATEST`，位 1 对有 discard 的也省去，位 2 要求管线静态关闭 alpha-to-coverage，位 3 将 `ATEST` 提到最后一次 discard 之后（2.61）。位 4（16，2.72 §201）仅在 v15 管线静态单采样且静态关闭 alpha-to-coverage 时，尝试在最后一次 discard 或 demote 后提前发出 `ATEST` 和 `ZS_EMIT`。要求唯一的顶层 32 位标量深度写入，其顶层 SSA 来源在最后一次丢弃前已算出。位 5（32，实验，默认关）须与位 4 合用，设 `PAN_G2_NO_ATEST=48`。在相同管线和深度写入条件下，若片元程序无 discard 或 demote，且最终深度值由顶层非 PHI 指令算出，则在该指令后提前发出 `ATEST` 和 `ZS_EMIT`。回放与实游结果见 2.72 §207。两种提前深度测试均排除强制早测、额外覆盖或模板输出、读取附件或辅助调用状态、内存副作用、屏障、互锁及子组操作等情况。`debug.mesa.panvk.g2.diagnostics=1` 时 `bufwstat` 行有 `noatest=…/a2c…/late…`。 |
| `PAN_G2_ISEL` 位 17、18 | 位 17 开（默认含 131072），位 18 关 | 位 17（131072）：两条同种 `FMIN` / `FMAX` 合成三输入 min3 / max3；位 18 交换两个操作码，只用来验证映射。见 2.61 |
| `PAN_G2_UNIFORM_IF` | **8**（2.55 起） | N：条件 uniform、分支体至少 N 条指令的 if 不拍平，进编译器 key。LOR（DDR 锁频）每帧 GPU_ACTIVE −4.4%（2.26）；TOTK 的 `7a11f887` 因此留了 12 个同条件的小分支，单独跑慢 18%（2.60） |
| `PAN_G2_UNIFORM_SELECT` | 0 | N：只喂给 uniform 条件选择（`bcsel`）的计算，至少能省 N 条时移进分支；同一个 uniform 字上的几个选择合用一个整字测试，进编译器 key。对付 Xenos 纹理解码（每张贴图 4 个通道都算 gamma 再选）。设 4：LOR 50 个片元着色器的顶层 NIR −28%，溢出回填 1102 → 642；`fixtures/fsrun_usel.frag` 24 组常量逐像素一致，单独跑快 20–40%。游戏里锁 979.2 MHz 每帧周期反而多 2.8%（2.70 §7） |
| `PAN_G2_HOIST` | 0 | 位 0 片元、位 1 其它阶段：分支里重复的 uniform 值提到入口块再合并，进编译器 key。LOR 上无收益（2.15） |
| `PAN_G2_BDA_PUSH` | Linux **32453**，Android **5**，其他 **133**（2.72 §211 起 Linux 为 32453，§210 为 709，exp496a–exp570a 为 197，exp477b–exp495a 为 133，2.55–exp477a 均为 5） | push constant 指针常量预载进 FAU：位 0 片元、位 1 顶点、位 2 允许分支里的读取（只限无条件读取的首尾字节之间），位 3 去掉这个范围限制（只用于测量）。会写内存的 shader 不提升。LOR 锁 DDR 后 `=5` 是 −7.1%（2.28，范围规则之前测的）；旧值和分支外读取已修（2.37）。配套的屏障加宽只在建过 `SHADER_DEVICE_ADDRESS` buffer 的设备上生效（2.58）。位 10（1024）：robustness 开时 SSBO 访问只在同一结构元素内合并（2.72 §211）；位 11（2048）：非一致循环判断前先做拷贝传播；位 12（4096）：FAU 常量按使用次数精确排名；位 13（8192）：把 NOT 并入条件跳转；位 14（16384）：重新调度打平时取更短的程序（2.72 §211） |
| `PAN_G2_BDA_PUSH` 位 4 | 关（exp449a 起） | 16，Linux 32453 → 32469，Android 5 → 21。v15 的 `SHADDX.s64/u64` 可直接从同一 uniform 槽读取源 0 的完整 64 位基址。要求低、高字顺序正确，源 1 为 SSA，且通过 FAU 校验。开关已计入编译缓存键（2.72 §32） |
| `PAN_G2_BDA_PUSH` 位 5 | 关（exp452c 起） | 32，Linux 32453 → 32485，Android 5 → 37。独立于位 4。v15 计算着色器在 `va_optimize` 后复用支配当前指令的工作组共享内存（WLS）基址低字。最多跟踪 16 个基址，起始偏移须在基址所在块定义，后续至少复用 3 次。仅匹配非饱和 32 位加法，立即数差按模 2³² 计算，高字和访存指令偏移不变（2.72 §35） |
| `PAN_G2_BDA_PUSH` 位 6 | Linux 开，Android 和其他平台关（exp496a 起） | 64，Linux 仅关闭位 6 设 133，Android 仅打开位 6 设 69。v15 计算着色器中，若唯一共享变量是 32 位标量二维数组，且每个线程只读写自己的一行，将 `a[线程][元素]` 转为 `a[元素][线程]`。首维须等于固定工作组线程数，索引直接取 `gl_LocalInvocationIndex`。两维均至少为 2。排除显式布局或步长、别名、变量自带的常量或指针初始化、整行复制和指针转换。工作组整体清零仍在转置后执行。大小和对齐不变，开关计入编译缓存键（2.72 §70、§102） |
| `PAN_G2_BDA_PUSH` 位 7 | 非 Android 开，Android 关（exp477b 起） | 128，Android 5 → 133。仅 v15 计算着色器。FAU 空间不足时按常量使用次数降序确定预载阈值，能全部放下时跳过排序。Linux 仅关闭位 7 设 69，位 6 和 7 都关闭设 5，并确认 `PAN_G2_ISEL` 位 11 关闭。两项都计入编译缓存键（2.72 §72、§102） |
| `PAN_G2_BDA_PUSH` 位 8 | 关（2.72 §184、§187） | 256，Linux 32453 → 32709，Android 5 → 261。仅 v15 非内部、非 poly 计算着色器。在最终管线编译时，若未启用 `DISPATCH_BASE`，将 `load_base_workgroup_id` 折叠为零。共享预编译 NIR 保留原读取，开关已计入编译缓存键。 |
| `PAN_G2_BDA_PUSH` 位 9 | Linux 开，Android 和其他平台关（2.72 §210） | 512，Linux 关闭设 31941（§210 为 197），Android 5 → 517。仅 v15 计算着色器。工作组共享内存地址中小于 32 KiB 的常量放进访存指令的偏移，同一基本块内基址相同的访问共用 64 位地址。驱动多申请 32 KiB，保证共享内存块低 32 位不小于 0x8000。开关已计入编译缓存键 |
| `PANVK_G2_BDA_WIDEN_TRACK` | **1**（2.63 起，`ea91cc8`） | 屏障加宽只在源可能写到被预载 buffer 时做：设备记粘性标志 `g2_ubo_storage_seen`，transfer 按目标用途（`g2_xfer_dst`）判断，compute 和写内存的片元 shader 同理。`bufwstat` 行有 `ubobufs=`。属性 `debug.mesa.panvk.g2.bda.widen.track`，回退设 0（2.63 §2、§14） |
| `PANVK_G2_BDA_WIDEN_ALWAYS` | 0 | 1 = 屏障加宽对所有设备生效（2.58 之前的行为），只用于对照 |
| `PANVK_G2_SKIP_CLEAN_SITES` | 0（exp197 起，只用于测量，**不安全**） | 延后的 VT←FRAG（位 = 发出点：0 signal、1 builder、2 pass 开始、3 draw、4 命令缓冲结束）/ COMPUTE←FRAG（位 8 + 发出点）在被等片元工作没碰全局内存时取消。全开约 −2.6%（2.69 §87）。位 16（exp224）：VT 侧改看“前面的片元写过全局内存”，draw 只在顶点 shader 也碰全局内存时才等；位 17：signal 和命令缓冲结束处一律取消；位 18（exp226，要同时开位 16）：缓冲从不让 draw 等；位 19（exp229，单独开安全）：片元令牌不在屏障处发，真要等时才发；位 20（exp229，不安全）：顶点 shader 读贴图从不让 draw 等；位 21（exp230，不安全）：位 17 里只管 signal 的那一半。`SKIP_PAIRS=4` 加位 16–19 为 −8.6%（§132） |
| `PANVK_G2_BATCH_SPLIT` | 0 | v15 kbase 实验（exp562a，2.72 §190）。设 1，配合 `PANVK_G2_VT_TRACK` 位 6，限未启用 utrace 且一次提交至多 4 个命令缓冲。顶点/分块队列需等待同次提交中先前的片元或计算工作时，在当前命令缓冲首个非空 CALL 前保留中间各队列的 GPU 信号与等待，每个命中边界少一次 kbase 软件提交。 |
| `PANVK_G2_VT_TRACK` | Android **2274**，Linux **6370**，所有应用（exp312 起；exp301–311 为 226；更早默认 2，LOR 进程 162、TOTKDroid 进程 226 按包名取，2.70 §45、§49） | 按地址记录片元和计算队列写过、碰过的内存（`csf/panvk_g2_track.h`）。位 0：只计数，配合 `PANVK_G2_DIAGNOSTICS` 在 `vttrack` 里给出还得等的 draw 和原因，不改录制内容。位 1（exp234 起）：顶点队列把普通屏障的等待一直留到某个 draw 碰到了前面写过的内存、顶点着色器要读贴图，或命令缓冲结束时才发；要配合 `PANVK_G2_BARRIER_SB`；TOTK 238.74 MHz 下 +7.6% fps，LOR 不变。位 2、3（exp237 起）、4 只用来定价，会丢依赖：位 2 当作更早的命令缓冲什么都没写，位 3 丢掉命令缓冲结束时还留着的等待（§132；exp340、exp344 起两位也管计算队列），位 4（exp270 起）读贴图的顶点着色器不等。位 5（exp271 起，安全，要和位 1 一起开，即 34）：读贴图的顶点着色器只在贴图的内存被前面的工作写过时才等；不开时这种 draw 一律等。位 6（fffb487）：命令缓冲结尾不让顶点队列等片元和计算队列，提交时按地址比较前面没做完的写入，重叠才等；位 7：按设备地址读内存的顶点着色器只在可取地址的缓冲被写过时才等；位 8：每 5 秒打印等待次数和原因。值 226 在 chain390 里全部 0 错，LOR 比 162 +0.7%（噪声内）。LOR：162 比默认 2 每帧周期 −5.6%，收益全在位 7，34 没有变化（2.70 §11）。TOTKDroid：226 比 2 在监视堡锁频每帧周期 −5.8%，系统调频监视堡 +2.4%、卡卡利科村 +5.7% fps，收益是 tiler 和前面 pass 的片元重叠（2.70 §34、§35）。位 9（exp277–282 之间加的）只用来定价：顶点队列前不刷缓存，chain390 主机写入用例出错，不安全（2.70 §7）。位 10（exp298 起，要和位 6 一起开，如 1250）：命令缓冲在顶点队列等之前录的绘制记下读的缓冲区，提交时只有写过这些范围的工作才拦住它；chain390 全部 0 错、回归全过，TOTKDroid 里提交时的等待少一半，但帧率和每帧周期没有变化，默认不开（2.70 §39）。位 11（exp306 起，要和位 1 一起开，如 2274，默认不开）：计算队列上的缓冲拷贝（`vkCmdCopyBuffer`、`vkCmdUpdateBuffer`、`vkCmdCopyMemoryKHR`）先不发对片元队列的等待，只有写的范围碰到片元队列写过或碰过的内存、读的范围碰到它写过的内存时才发；这个等待在计算队列发信号时交给顶点队列。Eden 跑《星之卡比》每个 pass 之间都有一次 4 KB 拷贝，2274 站立 28.87 → 33.19 fps（2.70 §47）。TOTKDroid 上 2274 和 226 每 GHz 帧率持平（chain428），exp312 起默认开（2.70 §49）。位 12（4096，Linux 默认开）让计算派发和填充越过无关的片元及顶点工作。位 14（16384，实验，依赖位 1 和 BARRIER_SB）让计算之间只在可能冲突时等待。直接写且等待存储完成的填充之间无需等计算，着色器访问仍检查这些写入。`PANVK_G2_LIVE` 槽 4 取 0 关闭、1 只推迟无跨队列等待的屏障、2 全部符合条件的屏障。位 13 强行跳过依赖，**仅供负对照** |
| `PANVK_G2_EVENT_RESET` | **1**（exp365 起） | `vkCmdResetEvent2` 让三个队列先会合，由计算队列清掉事件，再一起往下走。0：每个队列各清各的，别的队列可能永远等下去（2.70 §49） |
| `PANVK_G2_EVENT_LAZY` | **5**（exp347 起；exp311–346 为 1） | 事件命令（`vkCmdSetEvent2`、`vkCmdResetEvent2`、`vkCmdWaitEvents2`）只改各子队列自己的同步字。1：只有事件源阶段范围里的子队列先发屏障推迟下来的等待（事件要在这些子队列之前的工作之后才置位），其他子队列和 `WaitEvents` 不发，继续推迟；这几条命令记在计算队列上的指令也不再算成写了未知内存（`VT_TRACK`）。0：所有子队列先发推迟的等待（原来的做法）。位 1（值 2）**不安全**，只做 vulkan_vtdep `VTDEP_EVENT=2` 的反向对照：源范围里的子队列也不发。位 2（值 4，和位 0 一起开，即 5）：源范围里的子队列如果推迟的等待是等同一范围里的另一个子队列，而且等的范围够大，就继续推迟——等事件的人本来也要等那个子队列；计数是 `cftrack` 的 `ev_kept`。Eden 的 `WaitForIdle` 是源、目的都为全部阶段的 SetEvent + WaitEvents，每帧约 70 次，位 2 之前每次都让三个子队列把推迟的等待全发出来（2.70 §49）。位 3（值 8，exp379 起）只用来估价：等事件时重复片元队列自己做过的缓存失效，即 exp372–378 的行为，慢约一成（2.70 §51） |
| `PANVK_G2_SPIN_DRAW_NS` | 0 | **只测量**（exp313 起）：每录一个 draw 空转 N ns，看录制线程的 CPU 时间对帧率有多大影响（2.70 §49） |
| `MESA_VK_META_TLS_CACHE` | **1**（exp315 起） | `vk_meta_lookup_object` 前面加每线程缓存（32 项，键最长 104 字节），命中时不拿全局 `cache_mtx`。panvk 录制时这样查混合着色器和帧着色器；《星之卡比》录制线程里这把锁占约 4%（2.70 §49）。0：每次都查共享表（原来的做法） |
| `PANVK_POOL_FLUSH_USED` | **1**（exp315 起） | `EndCommandBuffer` 刷 CPU 缓存时，命令缓冲 CS/描述符池的当前 BO 只刷用过的 `[0, transient_offset)`，不刷整块 64 KB；放弃录制就重置的池在重置时整块刷。0：每块 BO 都整块刷（原来的做法） |
| `PANVK_G2_PRICE_ATT` | 0 | **只测量，画面会错**（exp317 起）：给每个 pass 载入和写回附件的代价定价。位 0 颜色的 LOAD 当 DONT_CARE（不预载，pass 前也不加纹理缓存屏障），位 1 深度 / 模板同样，位 2 颜色不写回，位 3 深度 / 模板不写回，位 4 只作用于有 4 个以上颜色附件的 pass（卡比的 G-buffer pass）。15 是 pass 合并的收益上限（2.70 §49） |
| `PANVK_G2_IDVS_EARLY` | **2**（exp341 起；之前 0） | varying 在哪里着色。0：Deferred，片元队列处理到 draw 时才着色，要再读顶点着色器的缓冲和顶点、索引缓冲，就地改写这些内存的拷贝得等片元（`VT_TRACK` 位 11）。1（exp320 起）：Early，varying 和位置一起在顶点队列上着色，拷贝不用等。2：自动，应用频繁就地改写时整个应用切到 Early，否则 Deferred（exp344 的规则：64 条命令缓冲里有 16 次这样的等待就切，每 8192 条重新判断；exp339、exp341 按内存范围判断，效果差）。exp478a 起做[同进程对照](BUILD_AND_TEST.md#同进程对照间接计算任务)时，启动前设为 0，用 live 槽 8 切换硬件着色时机。两档都按 Deferred 跟踪依赖，保留拷贝等待。模式 1 和 2 不读取槽 8（2.72 §74）。6：反向对照，跟踪按 Early、硬件用 Deferred，**会出错，只给 `gates.sh` 用**。卡比锁频 Early 比 Deferred 快约 16%；k440 的“慢 2.6%”是系统调频下没开合并时量的，作废（2.70 §49） |
| `PANVK_G2_OQ_LAZY` | 1 | exp333 起。遮挡查询结束后先记下来，到复制或重置查询、设置或等待事件、执行 secondary、命令缓冲结束时一起标成可用，只清一次缓存；0 是原来的做法，每个带查询的 pass 之后各清一次再走链表（2.70 §49）。记录最多 32 段连续的查询，放满后剩下的照旧。**不安全**、只用来测试的值：2，作业之前就标可用（`oqtest.sh` 的反向对照）；5，不复制结果；9，复制时不等 |
| `PANVK_G2_PASS_MERGE` | **1**（exp337 起） | exp324 起，exp326 之前会读到旧像素，不要用（2.70 §49）。卡比每帧 GPU 周期少约两成，锁频 +5%；TOTK 几乎没有这样的 pass，不变。回退设 0。exp333 起带遮挡查询的 pass 也能合并（要 `PANVK_G2_OQ_LAZY`），之前在 Eden 里一次都不会发生。位 0：pass 结束时先把它的片元作业留住；下一个 pass 的附件、渲染区域、layout、storeOp 都相同、不清除、不解析，就接着用同一个 tiler 上下文和帧描述符，不写回再读入。中间只允许普通屏障和别的队列上的工作：谁真的要等这个作业（拷贝碰到它读写的内存、顶点着色器读它写的内存），或者要在片元队列上录别的，就在那一刻补发。接着画的 pass 里有写内存的着色器、读自己附件的内存、图元查询时，先补发再重开。一组最多 64 个 pass、26 万个顶点或索引。只对一级命令缓冲、非 SIMULTANEOUS_USE、单层、无 pNext 的 pass 生效。位 1（值 3）**不安全**，只做 vulkan_vtdep `mrg` 用例的反向对照：计算队列不等留住的作业 |
| `PANVK_G2_MERGE_MB` | 64（exp409 起） | 合并 pass 时，一组 pass 最多能往 tiler 堆（默认最多 1024 块 × 2 MB）里写多少 MB 才停：按每个顶点或索引 32 字节加 varying 的上限估算，超过就把片元作业发出去。最多 512；`PANVK_G2_TILER_MAX_CHUNKS` 调小时要跟着调小。0：原来的规则，256 Ki 个顶点或索引、64 个 pass，不管每个顶点写多少 |
| `PANVK_G2_MERGE_PASSES` | 256（exp409 起） | 一个片元作业最多合并多少个 pass；`PANVK_G2_MERGE_MB=0` 时固定 64 |
| `PANVK_G2_HOST_IMPORT` | **按应用**（exp240 起：`com.totkrecompandroid` 为 3，其他为 0；exp241 起还要求 v15 且内存不少于 7 GB；exp239 一律 0） | 位 0：提供 `VK_EXT_external_memory_host`（kbase 用户内存导入加 sticky 映射）。位 1：不提供 `VK_EXT_map_memory_placed`，否则 TOTKDroid 会优先走 placed map。没设这个开关且进程是 TOTKDroid 时，驱动还会设应用自己的 `LARECOMP_VK_HOST_IMPORT=1`，因为应用按设备名对所有 Mali-G2-Ultra 关掉了导入；用户已设的值不覆盖。设成 0 回到拷贝模式（§133） |
| `PANVK_G2_IMPORT_CLEAN` | 3（exp252 起） | 绘制就地读导入内存里的 uniform 时，驱动先把那段 CPU 缓存写回内存。位 0：动态 uniform，绑定描述符集时；位 1：其他 uniform，写描述符时（之后只改内容、不重写描述符的，不会再清）。没有导入内存时不起作用。针对 TOTK 切镜头后人物火光闪一帧；直接测试里旧值 2000 / 2000 降到 0，TOTK 转视角帧率差 0.3%（波动以内），2.69 §135 |
| `PANVK_G2_FRAMEGEN` | TOTKDroid 里 3（exp260 起），其他应用 0 | 驱动在 present 时补帧，对所有用这个驱动的应用有效。应用自己每秒能跑 70 帧以上（120 Hz 屏幕）时自动让开，日志里是 `by itself, not generating`。测游戏自己的帧率时要写明 0。0 = 关，不碰加载器；1 = 只接管并计数；2 = 把上一帧重复一遍（测试用）；3 = 用运动搜索生成中间帧；4 = 显示运动向量（测试用）；5 = 用 Lossless Scaling 的着色器（LSFG）生成中间帧，着色器从用户自己的 `Lossless.dll` 读，要用 `LSFG=1` 编译的驱动（exp284 起），没有 DLL 或驱动没编进去时退回 3（2.70 §17）。日志里每帧 GPU 时间后面括号里是四段：3 是金字塔、块匹配、平滑、混合；5 是拷入、本帧预处理、生成、拷出。要 120 Hz 左右的屏幕，刷新周期超过 12 ms 时不生成。系统对应用限帧时（小米的游戏加速对 LOR 限 60）自动暂停生成，日志里是 `the system holds queued frames back`。日志前缀 `panvk framegen`，每 5 秒一行。用 exp250 或更新的构建：更早的在录屏、截图时可能让 GPU 复位（2.69 §134） |
| `PANVK_G2_LSFG_FLOW` | 50 | 补帧模式 5 的运动搜索分辨率，占画面的百分比，25–100。3408×2272 上 50% 每生成一帧 4.1 ms、25% 约 3.3 ms（exp285，系统调频，2.70 §17）。属性 `debug.mesa.panvk.g2.lsfg.flow` |
| `PANVK_G2_LSFG_DLL` | 空 | 补帧模式 5 用的 `Lossless.dll` 路径。不设时依次找共享文件夹 `/storage/emulated/0/panvk/Lossless.dll`（exp287 起，游戏要有「所有文件访问」）、应用自己在共享存储上的目录（`/storage/emulated/0/Android/data/<包名>/files/Lossless.dll`）和驱动所在目录。DLL 是用户买的 Lossless Scaling 里的，不进仓库、不随驱动分发 |
| `PANVK_G2_LSFG_COPY` | 0 | 1 = 补帧模式 5 总是先把帧拷进 LSFG 自己的图像。默认只有 `R8G8B8A8_UNORM` 的交换链直接读原图（exp285 起），其他格式照样拷贝。只用于对照 |
| `PANVK_G2_HUD` | 0 | 性能浮层（exp289 起）。1 = 一行游戏帧率（补帧时 `FPS 游戏 > 屏幕`）；2 = 再加帧时间的平均和最长、补帧方式和生成一帧的 GPU 时间、刷新率和限帧。每 0.5 秒更新，真帧和生成帧上都画。只碰框的那一块，交换链格式要是 RGBA8、BGRA8 或 A2B10G10R10。不补帧时每帧多一次提交（TOTK 每帧 present 0.65 ms CPU）。锁 979.2 MHz、LSFG 下带和不带详细浮层是 27.11 / 27.30 fps（2.70 §23） |
| `PANVK_G2_HUD_POS` | 0 | 浮层位置：0 左上、1 右上、2 左下、3 右下。TOTKDroid 的右上角有它自己的帧率小字，左上角会被小米状态栏的网速显示盖住一部分 |
| `PANVK_G2_HUD_SIZE` | 2 | 浮层大小 1–4。一个字点的像素数 = 短边 × 大小 / 1000，3408×2272 上 2 对应 4 像素 |
| `PANVK_G2_FPS_LIMIT` | 0 | 限帧 10–240：应用每秒最多 present 这么多帧，只会让它更慢。exp290 起在 present 之前等到时间点，present 是等间隔的；exp289 在 present 之后等，配合补帧时约 40% 的帧间隔不均匀（2.70 §25）。和补帧一起用时屏幕帧率是它的两倍，例如 120 Hz 下限 30 就是均匀的 60 |
| `PANVK_G2_PACE` | 0 | 均匀显示（exp395 起，可选，默认关）：应用自己的帧等间隔上屏，不生成帧，也不让应用等。1 自动：驱动量出应用的帧率，只有一帧占两次以上刷新、帧率和屏幕对得上、而且真看到过短的帧时才介入，图像张数不够也不介入，不认应用；2 同样计算但只写日志；20–144 按这个帧率。做法是 present 时给窗口设最早上屏时间：来晚的帧把后面的都往后推一次刷新，从此有余量，没用上的几秒后收回。没有相位问题的启动里它没有好处，介入时上屏晚 5–19 ms，每秒少出约 0.1 帧，所以没有默认打开（exp405 及以前屏幕切回 60 Hz 时还会多丢一到几帧，exp406 起由下一行的开关避免换屏）；卡比和 LIVE A LIVE 里关着时有的启动不均匀的帧到 8%，打开后在 2% 左右。算法在 `panvk_g2_pace.h`，`tools/analysis/pacesim.c` 用同一份代码模拟；每 10 秒在日志里写一行 `panvk pace: …`（2.70 §51） |
| `PANVK_G2_HOLD_REFRESH` | 1 | 均匀显示打开时（`PANVK_G2_PACE` 不是 0 和 2），应用持续出帧而屏幕从快的刷新率降到慢的，就请窗口保持快的（exp406 起）。只在快的是慢的整数倍时才请求。HyperOS 在 3 秒没有输入后把 120 Hz 降到 60，每换一次丢两三次刷新；不换以后卡比里超过 30 ms 的间隔从每分钟 16 次降到 1 次（2.70 §51）。同时加了“有帧没按计划上屏就提前重查刷新率”，但不换屏以后这条路没有走到过，没有实测。0 不请求 |
| `PANVK_G2_REFRESH` | 120 | 补帧时向系统请求的刷新率，60–144。TOTKDroid 里请求 144 时系统仍给 120（2.70 §24），实际有用的是不超过 120 的值 |
| `PANVK_G2_ANISO` | 0 | 各向异性过滤的下限，2–16（exp289 起）。只加在三线性、带 mip 的采样器上：放大缩小都是线性、mip 线性、`maxLod` 大于 0、归一化坐标、不做比较、平均归约。应用自己要得更高时不动。第一次生效时日志有一行 `anisotropic filtering N` |
| `panvk.conf`（文件） | 没有 | `NAME=value` 行，`PANVK_` 和 `PAN_` 开头的按环境变量处理，建实例时读。读的顺序：共享文件夹的 `/storage/emulated/0/panvk/<包名>.conf`（exp287 起，游戏要有「所有文件访问」），同一文件夹的 `all.conf`（exp289 起，对所有游戏），最后是应用自己目录的 `/storage/emulated/0/Android/data/<包名>/files/panvk.conf`（exp284 起）。先读到的值生效；环境变量或 `debug.mesa.*` 属性已经有值的不覆盖。伴侣 APP「O3 驱动助手」（`tools/g2fg-app`） 写的是共享文件夹的两个文件。有「所有文件访问」的应用都能写这个文件夹，所以那里只认 `PANVK_G2_FRAMEGEN`、`PANVK_G2_LSFG_FLOW`、`PANVK_G2_HUD`、`PANVK_G2_HUD_POS`、`PANVK_G2_HUD_SIZE`、`PANVK_G2_FPS_LIMIT`、`PANVK_G2_REFRESH`、`PANVK_G2_ANISO`（exp289 起），exp570 起再加 `PANVK_G2_EARLY_ZS`。后者在配置文件中只接受 `0` 或 `1`。共享目录不接受 `PAN_G2_NO_ATEST`。不合要求的项记警告后跳过。驱动在同一文件夹写 `<包名>.status`（exp289 起）：驱动版本、读到和跳过的设置，补帧或浮层开着时每 5 秒加上帧率，APP 用它显示“上次运行”。exp570 起 `early_zs=0/1` 记录最终掩码的位 4，不能据此判断具体着色器是否命中 |
| `PANVK_G2_RECORD_THREAD` | 8（exp397 起，所有应用；以前 TOTKDroid 里 2，其他应用 0） | 把绘制、绑定这类录制命令先排进队列，再真正录制。1：同一线程里晚些执行（只用来查错）；2：交给单独的线程；8：自动（exp396 起）——录制命令的线程连续 1.5 秒占用一个核的 75% 以上才交出去，两边加起来连续 3 秒不到 60% 就收回（exp431b 起 Android 以外是 45% 和 30%），不看是哪个应用；加 4：在 logcat 里打印 `panvk record` 统计（每帧命令数、入队和执行的耗时）。加 16（exp404 起，和 8 一起用，即 24）：不转发、永远不介入，只用来量这套东西本身的代价。没介入时应用的 `vkCmd*` 只经一张全局表跳到驱动自己的函数（3 条指令），第一次介入时才换表；在卡比里和关掉分不出来（2.70 §51）。只包住主命令缓冲里热的那些入口，其他调用会先等队列排空。监视堡 41–43 → 47–48 fps（2.69 §140） |
| `PANVK_G2_SKIP_NOGLOBAL` | 0（exp196 起，只用于测量，**不安全**） | 位 0：上次延后 VT←FRAG 以来录的片元 shader 都没碰全局内存时，屏障处丢掉这条等待；位 1：COMPUTE←FRAG 同理。§86 的 −4.7% / −5.1% 受 drain bug 污染；exp203 重测：1、2 单开各 −0.5% / −1%，3 为 −4.2%，每三角形 `GPU_ACTIVE`（2.69 §99） |
| `PAN_G2_IDVS_STORE_POS` | **1**（exp209 起，原 0） | 1：顶点 shader 的内存写和结果没用到的原子操作只留在统一 IDVS shader 的位置副本里（进编译器缓存 key）。TOTK 顶点 shader 静态少 15–30%，运行时计数器不变（2.69 §104）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PAN_G2_UBO_PUSH` | **23**（exp209 起；2.69 起 7，之前 1） | 句柄和偏移都是常量的 32 位 `load_ubo` 改成 FAU 提升字，每个 draw 由命令流从绑定的 buffer 拷贝。位 0 片元、位 1 顶点、位 2 写内存的 shader 也做（UBO 对 shader 只读，同一 draw 里写同一块内存是数据竞争）。2.60 记的旧位 2 是另一个含义，已撤。位 4（16，exp206 引入，exp209 起默认开）由计算队列在屏障等待结束后、dispatch 前拷贝，见 2.69 §103、§108。位 5（32，exp210，默认不开）：存储缓冲写的边界检查所读的缓冲大小由 CPU 填进 FAU；`ITER_COMP_ACTIVE` −3.5%，`GPU_ACTIVE` 不变（2.69 §115） |
| `PAN_G2_UBO_PUSH` 位 6 | **关**（exp482a 起） | v15 顶点阶段以已预载的 UBO 字为索引，在命令流中一次读取 2–4 个连续 vec4。保留位 1，试验值 87，回退 23。每三角等待未见下降，普通和动态 UBO 的尾部取整有差异，见 2.72 §80 |
| `PAN_G2_UBO_PUSH` 位 7 | **关**（exp540b 起） | 128，保留位 0，试验值 151，回退 23。仅 v15 片元阶段，以已预载的 UBO 字为索引，命令流按 16 字节列距预载 2–4 列连续的 `vec3`，每列只读 3 个字。排除动态目标 UBO 和写内存的着色器。位 7 仅在命中时才按使用频次优先将立即数放进剩余 FAU 槽。见 [复现步骤](BUILD_AND_TEST.md#片元阶段按索引读取-ubo) 和 2.72 §148 |
| `PAN_G2_LINK_VARY` | 2（位 1，见上） | 位 3、位 4 只在 exp222、exp223 里有，已撤掉（2.69 §130）。位 0：VS 和 FS 一起编译时删掉 FS 不读的 VS 输出（进编译器缓存 key）。LOR 上帧时间不变（2.22） |
| `PAN_G2_GCM_VN` | Linux **62340**，Android **24580**，其他 **132**（exp545a 起） | 位 0 片元、位 1 其它阶段：`bi_optimize_late` 里的 `nir_opt_gcm` 打开值编号，兄弟块里相同的值合并到最近的公共支配块（进编译器缓存 key）。LOR 每帧 GPU_ACTIVE −8.3%，TOTK 未测（2.25） |
| `PAN_G2_GCM_VN` 位 3 | 关（exp453a 起） | 8，glibc 62340 → 62348，Android 24580 → 24588。v15 多基本块计算着色器在寄存器分配后复用不可变的 FAU 常量。仅当所有前驱的同一物理寄存器都持有相同值时，才跨块删除重复写入。遇回边放弃继承，寄存器被覆盖时清除其记录（2.72 §37） |
| `PAN_G2_GCM_VN` 位 4 | 关（exp456b 起） | 16，glibc 62340 → 62356，Android 24580 → 24596。v15 带分支的计算着色器试用 GCM 值编号合并重复加载。候选 NIR 更短、原版完成调度且无溢出写入或读回时，沿用原版参数为候选试分配一次。仅在候选也无溢出读写、最终静态指令减少、访存和纹理指令均不增且至少一项减少、估算周期、寄存器档位、TLS 和代码大小均不增时采用（2.72 §40） |
| `PAN_G2_GCM_VN` 位 5 | 关（exp458a 起） | 32，glibc 62340 → 62372，Android 24580 → 24612。合用位 3、4 时分别为 62364 → 62396、24604 → 24636。v15 计算着色器在寄存器分配后，向同一基本块内的 MOV 前后各查最多 32 条指令。若中间没有源或目标寄存器冲突，且源寄存器在下次读取前被整字覆盖，则让普通单字 ALU 运算直接写入目标，删除 MOV。排除 MMUL、消息和有副作用的指令（2.72 §43） |
| `PAN_G2_GCM_VN` 位 6 | 关（exp472a 起） | 64，glibc 62340 → 62404，Android 24580 → 24644。v15 计算着色器 C 后端遇到两个标量比较的逻辑与，先判断直接使用纹理结果的一侧，成立才执行另一侧独占的 `tg4` 和相关运算。限同块回查 96 条、移动 10–48 条，要求常量纹理句柄，排除稀疏或非均匀采样、导数组和内部着色器（2.72 §63） |
| `PAN_G2_GCM_VN` 位 7 | 非 Android 开，Android 关（exp503a 起） | 128，glibc 仅关闭位 7 设 62212。仅 v15 非内部计算程序，排除 Kraid、混合程序和控制屏障。位 1 强制值编号或位 4 已生成候选时优先沿用对应路径。入口函数恰有一个循环，确知迭代至少 4 次且循环内 ≥100 条 NIR ALU 时，另试关闭值编号、`max_gcm_loop_pressure=192` 的候选。循环内至少减少 8 条 ALU 且总 NIR 指令数不增才试编译。原版与候选均须分配成功且无溢出读写，候选静态指令、代码大小、估算周期、访存与纹理指令、寄存器档位及 TLS 均不得增加。开关计入编译缓存键（2.72 §109） |
| `PAN_G2_GCM_VN` 位 8 | Linux 开，其他关（exp505a 起） | 256，须同时开位 9，设 62084 关闭配对，61828 保留位 8 但不启用位 9，配对无效。仅简单单出口循环，计数器从 0 每次加 1，以无符号比较在 5–127 的奇数常量处退出。循环头至多 130 条，仅允许 phi、常量、ALU 和一次无附加访问限定的共享读取。识别 `i >> 1` 寻址和 `i & 1`，相邻两次共用读取，保留奇数尾项。排除禁止展开、写入及原子操作（2.72 §111） |
| `PAN_G2_GCM_VN` 位 9 | Linux 开，其他关（exp505a 起） | 512，设 61572 一并回退位 8、9。两位仅适用 v15 非内部计算，排除 Kraid、控制和内存屏障。外提要求确知至少迭代 4 次，无嵌套循环或单独的 continue 块。在循环头收集至多 64 个常量和标量 FP32 不变量，沿循环后仍使用的结果回查，连同依赖至少 4 条才移到循环前。非零高位单独计入缓存键（2.72 §111） |
| `PAN_G2_GCM_VN` 位 10 | 关（exp508a 起） | 1024，Linux 62340 → 63364，Android 24580 → 25604。仅 v15 非内部计算，排除 Kraid、控制和内存屏障。相同 SSA 条件的单块分支中，复用前一次等价显式 LOD 采样的通道，保留未命中时的回退值。要求纹理句柄常量，排除稀疏或非统一采样，检查支配关系。最多查 8 个条件用处、每处 192 条指令，遇跳转、循环或中间写入等即放弃该候选（2.72 §114） |
| `PAN_G2_GCM_VN` 位 11 | 关（exp511a 起） | 2048，Linux 62340 → 64388，Android 24580 → 26628。仅 v15 非 Kraid 计算程序。至少两个 32 位无符号标量比较共用同一基址和非恒定上限，首次比较支配后续，且每个加法结果仅用一次。若基址低 n 位已知为零，且常量偏移满足 0 < k < 2ⁿ，则将 `(base + k) < bound` 改为 `k < usub_sat(bound, base)`，共享饱和差值，逐字段比较仍保留。沿用 `gcm_hi` 缓存键（2.72 §117） |
| `PAN_G2_GCM_VN` 位 12 | Linux 开，其他关（exp517b 起） | 4096，Linux 设 58244 回退，Android 24580 → 28676。仅 v15 非内部、非 Kraid 计算程序。要求常量句柄，至少一个分支含多个块，同一父块有 4–16 对合格地址，每对在两个分支末块各有唯一对应写入，LEA、pack、mov 无额外用途。按各分支实际写入顺序，在写入前复制地址及至多五层简单整数坐标运算，同一分支共享坐标，保留原写入和精度（2.72 §123） |
| `PAN_G2_GCM_VN` 位 13 | Linux、Android 开（exp518a 起） | 8192，仅关闭此位用 Linux 54148、Android 16388。v15 非内部、非 Kraid 片元程序，识别 8–128 个 32 位标量相等条件组成的或树。要求合并结果仅供 phi 使用，至少 4 个输入路径已证明命中，唯一剩余路径只余一个条件未排除。命中处沿用原值，剩余路径仅检查最后一项（2.72 §125） |
| `PAN_G2_GCM_VN` 位 14 | Linux、Android 开（exp518a 起） | 16384，仅关闭此位用 Linux 45956、Android 8196。v15 非内部、非 Kraid 计算程序。紧接分支的前置块至少有 4 个用于条件判断的 32 位标量与、或运算时，将与、或、非、相等和不等运算延后到各用途的最近共同支配块。要求同一控制流父节点，且原块支配目标块（2.72 §125） |
| `PAN_G2_GCM_VN` 位 15 | Linux 开，其他关（exp545a 起） | 32768，Linux 设 29572 回退，Android 24580 → 57348。仅 v15 使用共享内存的非内部、非 Kraid 计算程序。if 两臂各为单块，只含常量、ALU 和无访问限定的共享读取。若两臂汇入同一 phi 的运算链各含一次共享读取，仅一对 32 位标量输入不同，且中间结果无外部用途，则在汇合处用 phi 选择该输入，再执行一次读取及对应运算。匹配至多 16 对指令、8 处差异输入引用。分支内有写入或屏障时跳过。计入 `gcm_hi` 缓存键（2.72 §158） |
| `PAN_G2_PRELOAD_DIRECT` | **1**（exp185 起，2.69 §63） | v15 片元 shader 直接用 r0–r4 里的输入，不在开头搬寄存器；blend shader 的寄存器约定一起变，进编译器 key。LOR 帧率不变（2.18、2.20） |
| `PAN_G2_FUSE_CSEL` | **1**（2.55 起） | 只用一次的比较并进 CSEL，进编译器 key。LOR 帧率不变（2.18、2.20） |
| `PAN_G2_REUSE_TEX_PAIR` | 0 | 在寄存器容量允许时复用同块 v15 片元纹理句柄的寄存器对，进编译器缓存 key。实机投影管线的静态指令数及像素校验见 2.36。 |
| `PAN_G2_ISEL` | Linux **12288255**，Android **3899647**（exp441a 起，2.72 §22。exp209–440b 为 3899647，exp192–208 为 655615，exp185–191 为 131327，2.55–exp184 为 255） | 位掩码，进编译器缓存 key，只对 v15。位 0–10 见 2.39 的表；位 11 = 所有阶段按常量使用次数确定 FAU 预载阈值（2.43 C），仅计算阶段另可用 `PAN_G2_BDA_PUSH` 位 7；位 12、13 = 分支前的等待（2.43 E）。位 8–10 在 exp80 上机，合成图 md5 一致（2.42 A）。常用值：255、2303（255 + 2048）、14591（2303 + 4096 + 8192） |
| `PAN_G2_FLOW_CHECK` | 0 | 只用于调试和回放。1 时 `va_g2_validate_flow()` 检查最终指令流里读或写消息可能仍在写入的寄存器（或内存、varying 隐藏寄存器）的指令，打印 `FLOW_CHECK_FAIL n` 和 `G2_HOIST blocks=n`（2.43 E）。2.72 §211 起还检查寄存器号越过声明数量，以及 r1 被覆盖 |
| `PAN_G2_PILOT` | 0 | 位 0 = 片元 shader：只依赖 FAU 字的整数/布尔表达式摘出来，每个 draw 在命令流里求值。需要 `PAN_G2_BDA_PUSH`，进编译器缓存 key，只对 v15。字按能删掉的指令数排名（2.43 D；2.42 D） |
| `PAN_G2_PILOT_CHECK` | 0 | N：改写 shader 之前用 N 组随机 FAU 字在 CPU 上比对 pilot 程序和 NIR 表达式，不一致就不改该 shader。只用于调试和回放（2.42 D） |
| `PAN_G2_IDVS_SPEC` | **1**（2.55 起） | 1 时顶点 shader 的三份统一 IDVS 拷贝各自专门化（常量替换遍历整个 if），进编译器缓存 key 的 flags 位 16。关着时二进制逐字节不变。LOR 上顶点侧变轻、整帧不变（2.40） |
| `PANVK_G2_CLEAR_MERGE` | 0 | pass 里第一个 draw 之前的整幅、全层 `vkCmdClearAttachments` 并进 pass 的 clear。TOTK 两轮每三角形 `GPU_ACTIVE` 33.39 / 32.18 → 32.94 / 32.79（在噪声内），默认不开（2.63 §8） |
| `PANVK_G2_PK` | 0 | 测量用：按原厂抓包的 pixel kill 模式设 draw 和颜色预载（位 0–3）。TOTK 线程数和 `GPU_ACTIVE` 不动（2.63 §8） |
| `PANVK_G2_FSREQ` | 0 | 位 0：颜色附件的片元没有输出时，该附件不再让 shader 成为必需；带颜色附件的 pass 里只清深度 / 模板的 `vkCmdClearAttachments` 不再起片元线程。平板验证没做完，默认关（2.63 §8） |
| `PAN_G2_ISEL` 位 16 | **开** | 65536。exp478b 起，v15 将只用一次的 32 位逻辑左移或右移合入后续的 AND、OR 或 XOR，移位结果可在任一侧。此前仅合并逻辑右移与 AND。排除算术右移、取反和多次使用的移位结果。见 [shift_logic.comp](../fixtures/shift_logic.comp)（2.72 §74） |
| `PAN_G2_ISEL` 位 20 | **开**（exp209 起；exp193 加） | v15 片元：同一块里坐标相同、纹理不同的两次取样（`tex` / `txb` / `txl`，narrow 句柄）合成一条 `TEX_DUAL`。`fixtures/fsrun_tx_dual{,2}` 开关前后输出逐字节相同，纹理指令减半；默认值下回放二进制和 HEAD 逐字节相同。TOTK 238.74 MHz 每 quad 发射 −0.55%，GPU 时间不变（2.69 §81）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PAN_G2_ISEL` 位 21 | **开**（exp209 起；exp208 加） | 2097152：寄存器分配之后，块内一条寄存器拷贝的目标已经是源的值时删掉（按拷贝链记等值类，遇到写和 `BLEND` 清掉）。针对几次取样共用坐标分量的 staging 拷贝。TOTK 语料回放（片元 + 2 个顶点 shader）67935 → 67807 条（−0.19%），13 个 shader 变少，没有变多；只比了指令数，未单独上机（2.69 §107）；exp209 起和其他几项一起作为默认，叠加每三角形 `GPU_ACTIVE` −1.9%（2.69 §108） |
| `PAN_G2_ISEL` 位 19 | **开**（exp192 起） | v15：log2 / exp2 用单条 `FLOG.f32` / `FEXPF.f32`，rcp(rsq(x)) 用 `FSQRT.f32`（按 `FRCP.f32` 打包再改 opcode2）。`fixtures/fsrun_logexp` 的输出和原厂逐字节相同；TOTK 238.74 MHz 每帧发射 −1.8%、`GPU_ACTIVE` −0.8%（2.69 §76–78） |
| `PAN_G2_ISEL` 位 22 | 关（exp211 加） | 4194304：v15 的分支不带 reconverge，和原厂一样。分支基准里没有变快，结果哈希相同（2.69 §116） |
| `PAN_G2_ISEL` 位 23 | Linux 开，Android 关（exp441a 起） | 8388608，依赖位 21。寄存器分配后，在同一基本块内跟踪 FAU uniform、查找表常量和以零为源的 `IADD_IMM_I32`。目标寄存器已有同一值时删除重复写入，跟踪寄存器拷贝，覆盖时更新记录，遇到 `BLEND` 全部清空。排除需要补丁的立即数（2.72 §22） |
| `PAN_G2_ISEL` 位 24 | 关（exp442a 起） | 16777216，Linux 试验值 29065471（默认 12288255）。寄存器分配后，将同一基本块内相邻的直接 TLS 读或写合并成宽访问。要求同为读或同为写、地址和物理寄存器均连续，且不跨 16 字节边界。exp463b 起还要求起始寄存器编号为偶数。可独立于 `PAN_G2_LATENCY` 位 7 使用（2.72 §23、§50） |
| `PAN_G2_ISEL` 位 25 | 关（exp443a 起） | 33554432，Android 3899647 → 37454079，Linux 2159771903 → 2193326335。v15 的 C 后端将顶点或计算着色器同一基本块内的两次同坐标采样合成 `TEX_DUAL`。要求常量窄句柄、非数组非阴影 2D 纹理、无偏移、LOD 为 0、32 位结果。每次只读一个通道，至少一次读 R，必要时交换句柄和结果。遇内存写入或屏障清空候选。片元仍由位 20 控制（2.72 §25、§164） |
| `PAN_G2_ISEL` 位 26 | 关（exp444a 起） | 67108864，Linux 试验值 79397119（默认 12288255）。v15 计算着色器分配寄存器和等待槽后，在同一基本块内向后检查最多 32 条连续纯算术指令，将无依赖的指令移到等待前。不跨消息、分支或下一次等待，保留原等待槽和依赖（2.72 §27） |
| `PAN_G2_ISEL` 位 27 | 关（exp445c） | 134217728，Linux 试验值 146505983（默认 12288255），Android 138117375（默认 3899647）。v15 计算着色器按矩形重排二维工作组。限固定 4×4、8×8 或 16×16 的单层工作组，NIR 至多 1024 条指令，至少 8 次二维纹理采样，使用全局调用 ID 且写图像。排除原子操作、缓冲区写入和读取工作组 ID 或索引的情况。间接派发、网格不匹配时掩码为 0，仍有坐标计算开销（2.72 §28） |
| `PAN_G2_ISEL` 位 28 | 关（exp446b 起） | 268435456，Linux 试验值 280723711，Android 272335103。v15 顶点和片元着色器在同一基本块内向后检查最多 32 条指令，把独立算术指令移到等待前，还可提前发出下一条独立的纹理、顶点属性或 UBO 读取。要求读取无内存排序约束且不使用当前等待的槽，排除硬件时钟。计算着色器见位 26、29、30（2.72 §29） |
| `PAN_G2_ISEL` 位 29 | 关（exp465a 起） | 536870912，含位 26 功能。对照位 26 单开和叠加位 29，Linux 79397119 → 616268031，Android 71008511 → 607879423。v15 计算着色器在同一基本块内向后检查最多 32 条指令，可把多条独立纹理或 UBO 读取移到等待前。遇寄存器冲突的读取、当前等待槽或下一次等待时停止，保留消息顺序、槽位和等待（2.72 §54） |
| `PAN_G2_ISEL` 位 30 | 关（exp467a 起） | 1073741824，含位 26 功能，优先于位 29。Linux 对照 79397119 → 1153138943。v15 计算着色器同一基本块内向后检查最多 32 条指令，可越过 TEX、UBO 读取和带等待的算术指令寻找独立算术。仅提前无等待的算术指令，保留读取与等待次序，检查所有槽尚未完成的寄存器写入（2.72 §56） |
| `PAN_G2_ISEL` 位 31 | exp481b 起 Linux **开**，Android 关 | v15 只让顶点阶段使用位 28 的等待调度，保留位 28 原有的顶点和片元行为。Linux 默认 2159771903，回退 12288255。Android 默认 3899647，试验值 2151383295。下述旧试验和前面各行用的是各自版本的默认值，复测单项时应在当前值上按位加减（2.72 §79） |
| `PAN_G2_EMPTY_IF` | **1**（exp185 起，2.69 §63） | GCM 值编号把 uniform if 各分支的相同计算合并后，分支变空的 if 直接删掉（2.69 §55） |
| `PAN_G2_FAU_SLOTS` | 64 | 64–128：FAU 槽上限。**128 在 TOTK 里 GPU 缺页，游戏里不要超过 64**（2.69 §59、§60） |
| `PAN_G2_CBUF_ADDR` | **2**（exp529a 起） | 折叠常量缓冲地址后再做 UBO 向量化。0 关，1 用于 v15 及以上的全部阶段，2 仅用于 v15 非内部顶点程序。模式 2、3 按函数筛选，至少一个基本块须有 2 次或更多动态偏移的 32 位单分量 UBO 读取，任一块超过 `BI_MAX_REGS`（64）次即跳过整个函数。上限仅为启发式。1–3 均处理无 `iadd` 的对齐零偏移，按函数复用低位分析表，保留 robust。3 沿用 2 的范围，将同一 32 位来源的高低半字乘积按匹配系数合并，并在偏移对齐、上限左移不溢出时折叠无符号限界前后的等量右移、左移。正常负载未见一致收益（exp566a，2.72 §197）。旧版回放 −4%，游戏无变化（2.69 §59、§60，2.72 §133、§136） |
| `PAN_G2_SELECT_LIMIT` | 0 | `nir_opt_peephole_select` 的上限，0 沿用 64。位 0–7 片元 shader，与 `UNIFORM_IF=8` 是同一件事（2.26、2.27）；位 8–15 顶点 / 计算 shader（exp212，2048 = 上限 8）。基准里分支体长或条件一致时快，短分支体且条件发散时慢约 4 倍（2.69 §116）。TOTK 里 2048 和 2056 都没有收益（§117） |
| `PAN_G2_TEX_INTERLEAVE` | 0 | 1：AFBC 采样描述符不设 texel interleave，读拍数不变（2.44） |
| `PANVK_G2_HIER_MASK` | 0 | 通用选择为 0 时写的 tiler hierarchy mask；原厂 TOTK 写 0xAC（172），设 172 无收益（2.69 §59、§60） |
| `PANVK_G2_VT_SPLIT` | 0 | 位 0：render pass 开始处 VT 只发等 COMPUTE 的等待，等 FRAG 的照 draw 规则延后。无收益（2.69 §70、§71） |
| `PANVK_G2_BDA_WIDEN_NEVER` | 0 | 只用于测量：屏障从不为 BDA / UBO 预载加宽（不安全）。见 2.62、2.69 §67 |
| `PANVK_G2_PASS_PROF` | 0（exp377 起） | 只用于测量，要和 `PANVK_G2_DIAGNOSTICS` 一起开：在每个渲染 pass 的 tiling 和片元作业前后写 GPU 时间戳，每 5 秒把新的（最多 24576 个，约 250 帧）写进诊断日志（`pprof` 行），用 `tools/analysis/pprof.py` 汇总。exp385 起还记 CPU 的时刻（`pprof cpu`：S 提交、R present、A 取图、W 睡过的等待），和 GPU 同一时钟，配 `tools/analysis/pprof_frames.py`、`lateframes.py`。不影响 pass 合并。合并过的 job，tiling 时间含中间的等待，是上限。exp424 起还记每个计算 dispatch（`pprofcs` 行，`tools/analysis/pprofcs.py`）；2 再加逐绘制的记录，3 再让每个绘制等前一个（会变慢）。4 配合 `PANVK_G2_TRACE_WINDOW=1` 在模式 2 基础上记录每次绘制通过测试的样本，未启用模式 3 的逐绘制等待。每个设备最多分配 65536 个 64 位计数器。只测主命令缓冲，跳过已启用 `PANVK_G2_FS_PROFILE`、有应用遮挡查询或待同步查询、使用 `poly.last` 的绘制。无法分配或超限也记 `sample=0`（未测）。见 [短窗口采样](BUILD_AND_TEST.md#同一场景保留连续帧) 和 2.72 §95 |
| `PANVK_G2_FS_PROFILE` | 0 | 片元样本采集：正值每录制 1024 个可采集 draw 检查秒数阈值，负值按录制 draw 数触发，结果在 `Download/panvk-fsprof/`（2.44、2.57） |
| `PANVK_G2_DUMP_FS_MIN`、`PANVK_G2_DUMP_FS_COUNT` | 14000、96 | 诊断模式下导出二进制不小于 MIN 字节的片元 shader NIR，最多 COUNT 个（2.42） |
| `BDAWRITE_PILOT` | — | `vulkan_bdawrite` 的环境变量，不是驱动属性。1 时片元 shader 做 13 种整数测试，和 `BDAWRITE_OUTSIDE` 互斥（2.42 E） |

代码中存在、文档没有记录用途的诊断开关（未核实，这里只列名字，不说明含义；`FLAGS0_XOR`、`RT_XOR0/1/2` 不要在平板上用）：`PANVK_G2_AFBC_DROP`、`PANVK_G2_FLAGS0_XOR`、`PANVK_G2_RT_XOR0/1/2`、`PANVK_G2_LOG_ALLOC`、`PANVK_G2_LSFG_BLANK`（LSFG 的测试用）、`PANVK_G2_LOG_MODS`（2.43 B 用它打印图像 modifier）、`PANVK_G2_LOG_RT`、`PANVK_G2_LOG_SHADERS`、`PANVK_G2_TRACE`、`PAN_G2_TD_DEBUG`。

