# Mali-G2 驱动开发交接

接手先读本文件和根目录的 [AGENTS.md](../../AGENTS.md)、[driver/AGENTS.md](../../driver/AGENTS.md)。本文件只写当前状态、约束和下一步，**改写而不是追加**；实验过程和数字写进实验记录（见“文档放置”）。2026-12-23 精简过一次，精简前的全文在 [archive/HANDOFF-2026-12-23.md](archive/HANDOFF-2026-12-23.md)，更早的在同一目录。

Policy marker: biblioklept

## 1. 现状（2026-12-25）

XRing O3 的 Mali-G2-Ultra-NX（Valhall v15）上的 PanVK。只改驱动；伴侣 APP「G2 补帧」是用户同意的例外。

### 目标

| 目标 | 状态 |
| --- | --- |
| 持续优化性能，并覆盖大部分游戏（用户 2026-12-21） | 进行中，见第 2 节第 3 项 |
| 《星之卡比》系统调频下稳定 60 fps，看帧间隔不看平均值（2026-12-22） | **达到**：10 分钟 60.02 帧/s，紧接着热透后 20 分钟 59.97 帧/s、迟到 0.2%、最低的一分钟 59.80（exp414，2.70 §56）。更热时如果 CPU 上限降到 1804 MHz，仍会是 58–59 |
| TOTK 达到原厂的 150%–200%（2026-12-19） | 世界里早已超过；标题场景卡在应用给剧情定的 30 fps，用户决定保持。之后只和自己的上一版比（2026-12-20） |
| Android 上的 DX12 转译开销 | 已在 DroidDeck 对照 Wine/FEX 下的 Windows x64 与原生 ARM64。允许三批在途时，Wine 下两组 split 的 DX12 与窄 Vulkan 每批耗时差缩小。chain 随工作组数变化，DX12 游戏待测（2.72 §64、§68、§82） |
| DroidDeck 里 Tiny Glade Demo 默认画质、系统调频稳定 60 fps（2026-12-24） | **重视角未达到**。0.9.0 下 exp506a 三轮 51.93–53.04 fps，片元负载约翻倍的一轮 43.32 fps（2.72 §113）。已恢复 exp432a 和游戏设置，补帧关闭，不运行 root 调频脚本。 |
| LOR 1080p 120 fps | 测试条件下能到，约 40 s 后被小米过热限帧；没有收尾，见第 2 节第 1 项 |

### 平板上的驱动

| 应用 | 驱动 | 说明 |
| --- | --- | --- |
| Eden（`com.miHoYo.Yuanshen.nightly`） | **exp414，推荐** | 提交 `f58b54e`，库 `5b237798027e8806353346538d8d7794`，包 `panvk-mali-g2-exp414-f58b54e-c0c1a914.zip`。设置由 `edenfinal.sh <包>` 写：异步 GPU 模拟、异步呈现、顶点缓冲优化打开（用户原来都关着），`panvk.conf` 里 `PANVK_G2_PACE=1`，卡比单独一份 `speed_limit=200`。`sh edenfinal.sh undo` 回到用户原来的设置和 `test62` |
| TOTKDroid（`com.totkrecompandroid`） | exp295 | 换成 exp414 之前先跑一次 TOTK：合并 pass 的上限对所有应用都变了，没有在这里重测 |
| LOR（`io.github.freefrank.lostodyssey`） | 系统驱动 | 用户自己设的，**不要改回**，所以现在不能做 A/B。exp301 以后的版本没有在 LOR 里跑过。exp220 会让它崩 |

exp414 的验收见 2.70 §56；以前各包的 md5 在 2.70 各节。

### 和原厂比

| 条件（系统调频，除非另写） | 我们 | 原厂 | 出处 |
| --- | --- | --- | --- |
| TOTK 山洞，站着 / 一直转视角 | 60.00 / 60.00 fps（应用的上限） | 7.31 / 11.6 fps | 2.69 §133、§134 |
| 同上，去掉应用的帧率上限 | 104.4 / 110.9 fps | 9.10 / 12.6 fps | 2.69 §133、§134 |
| TOTK 户外：监视堡 / 卡卡利科村 / 海拉鲁平原 / 第一座空岛 | 同日 30.69 / 43.80 / 59.88 / 60.00；exp293 起前两处 49.58 / 46.45 | 2.24 / 3.06 / 3.27 / 4.57 fps | 2.69 §138、2.70 §35 |
| TOTK 标题，应用默认设置 | 30.20 fps（剧情锁 30） | 23.37 fps | 2.69 §133 |
| TOTK 山洞，关掉内存导入（两边都走拷贝） | 7.23 fps | 7.31 fps | 2.69 §133 |
| TOTK 标题，拷贝模式，GPU 锁 238.74 MHz | 19.95 fps（exp236） | 20.92 fps | 2.69 §132 |
| LOR，系统调频 | 58.83 fps（exp209） | 58.82 fps | 2.69 §113 |
| LOR，979.2 MHz，每三角形 `GPU_ACTIVE` | 比原厂少 2.9%（exp221） | — | 2.69 §129 |

- **TOTK：超过，而且差距很大。** 几乎全部来自 `VK_EXT_external_memory_host`：应用把 2144 MB 的客体堆直接导入 GPU，省掉渲染线程约 85% 的拷贝。原厂列出了这个扩展，但没有可用的内存类型，导入必定失败。只看 GPU 效率，拷贝模式锁低频时我们仍慢约 4.6%。这个倍数不能套到别的游戏上。
- **LOR：可以假定小幅超过，约 6%，是推算的。** exp209 持平，exp221 少 2.9%，exp241–248 不同天测的只比原厂少约 0.6%（2.69 chain348）；之后 `VT_TRACK=162` 比自己再少 5.6%（2.70 §11，画质设置不同，这几位已包含在现在的默认值里）。没有同日对照。107–120 fps 没有原厂的同条件数据，不能和原厂的 61 比：61 是小米的限帧，两边都卡在那里。
- **Eden：没有有效的速度对比。** 只在 Metal Dogs 上试过原厂，关掉限速时是黑屏（2.69 §136）；卡比没有用原厂跑过。

### 现在起作用的默认值

全部开关见 [KNOBS.md](KNOBS.md)，默认值以代码为准。

- 对所有应用：`PANVK_G2_VT_TRACK=2274`（exp312 起）、`PANVK_G2_RECORD_THREAD=8`（录制线程连续占一个核 75% 以上才分出去，Linux 版是 45%）、`PANVK_G2_MERGE_MB=64`、`PANVK_G2_HOLD_REFRESH=1`；`PANVK_G2_PACE` 留 0，由用户按应用用 `panvk.conf` 打开。
- 按引擎名：`PANVK_G2_AFBC_STORAGE=3` 只对 yuzu 系模拟器生效，压缩带 storage 用途的颜色目标，卡比整机少耗约 1.2 W；生效时不建录制线程（2.70 §54）。
- 按包名只剩 TOTKDroid 的两项：`PANVK_G2_HOST_IMPORT=3`（v15、内存不少于 7 GB，并替应用设 `LARECOMP_VK_HOST_IMPORT=1`；在应用的 Driver variables 里写 0 可关）和 `PANVK_G2_FRAMEGEN=3`（驱动补帧，其他应用是 0；应用自己能到 70 帧以上时让开；整机多耗约 1.7 W）。测 TOTK 自己的帧率要写明 `PANVK_G2_FRAMEGEN=0`。不再新增按包名的默认值。

### APP「G2 补帧」0.4（`tools/g2fg-app/`）

- 不用 root：导入用户自己的 `Lossless.dll`，给每个游戏和“所有游戏”设补帧、限帧、浮层、刷新率、各向异性。写进 `/storage/emulated/0/panvk/`，驱动在游戏里读；游戏要有「所有文件访问」（TOTKDroid、LOR 有，Eden 没有）。LSFG（模式 5）要带 `LSFG=1` 的构建（GPL）。
- 要 root（用户 2026-12-23 已在 KernelSU 里允许），都只在从 APP 点“启动游戏”时生效，默认关：
  - **放大核**（[2.71 §1](EXPERIMENTS-2.71.md)）：热机时把一个线程移到 `cpu8–9`，变慢或没变好就还回去。卡比偏长的帧少约 45%，整机多耗约 0.5 W；凉的时候不动。从 APP 启动 Eden 已走通。
  - **GPU 锁频**（2.70 §30、§31）：脚本测过，还没有在 APP 里带 root 试过。
- 构建和测试见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md)。

### 已知的画面和稳定问题

- TOTK 导入模式下，某个物体偶尔缺一帧：应用跳过还没载入完的着色器，用户可以在应用里开“等待着色器”。切镜头后人物火光闪一帧，exp252 已修（`PANVK_G2_IMPORT_CLEAN`）；导入内存里的顶点、索引、SSBO 仍由应用自己清缓存，没有专门测过（2.69 §135）。
- LIVE A LIVE 约三分之一的启动会偶尔整屏过曝，exp338 上也有，和录制线程无关。猜是 Eden 的 `Fast` 精度不把 GPU 写的纹理刷回客体内存，没有证实。
- Eden 切到后台再回来，点播放后常崩：栈在它自己拆交换链的代码里，没有我们的驱动，没有在原厂驱动上试过（2.71 §1）。
- 用户的 test37 在《宝可梦》里闪退过三次，最可能是 push set 超过 32 个描述符时越界写，exp304 起修了；旧闪退没有复现，不能说已确认修好。

## 2. 下一步

0. **APP 和驱动补帧（2.70 §16–§31）**，还没做：放大核长时间开着会不会让平板更早降频、卡比以外的游戏有没有收益；从 APP 带 root 锁 GPU 频率；LSFG 一次生成多帧（要改 present 和节奏）；生成帧直接写交换链图像（约省 0.6 ms，AFBC 有风险）；LSFG 和模式 3 的画质对比；补帧的延迟。浮层显示 GPU 占用要走 kbase 计数器接口，树里没有现成代码。厂商光流和系统插帧已评估，不做（§13、§18）。
1. **LOR 1080p 120 fps 的收尾（2.70 §10–§12）**。要用户先同意把 LOR 换回我们的驱动，槽里的库以 `lor-orig.so` 为准。
   - 画质：`frame_rate=120`、`vsync=0`、`bloom=0`、`antialiasing=0`、`shadow_resolution=1`、`anisotropic_filtering=4`、`ambient_occlusion=0`，16:9 窗口和 60% 缓冲（chain391 的 `wide=1 down=60`）。
   - `K=1` 的三项（`PANVK_G2_WSI_STORAGE=0`、`PANVK_G2_CRC_BPP=8`、经 `PANVK_G2_SETENV` 传 `LO_DEPTH_ONLY_KEEP_COLOR=1`）不再做成按包名的默认值；可以试写进 LOR 自己目录的 `panvk.conf`，没有试过。
   - 慢启动（整轮 70–90 fps）的原因没有查清，只在系统调频时出现。
   - 系统把 LOR 的 GPU 限在 979.2 MHz，因为它在游戏加速列表里。移出去也会去掉过热限帧，由用户决定，不要自己改。
2. **TOTK 户外的绝对帧率**。监视堡受 GPU 限制，系统调频的 DDR（约 5.5 GHz）下卡在 DDR 拥塞（2.70 §33、§44）：DDR 5472 → 9600 每帧 GPU 周期少 27%，读写流量不变。能做的是少写：每帧着色器写 6.8 M beat、渲染目标回写 4.9 M beat；写回的估价见 §53。顶点队列的等待、TLB、顶点占用率、纹理布局都看过，没有剩下的收益（§36–§43）。
3. **泛化到 TOTK 以外的游戏（主线）**。
   - **规则（用户定的）**：优化要对大部分游戏通用。要么对所有应用默认打开，要么由驱动自己量了再决定。改默认之前至少在卡比、《宝可梦 晶灿钻石》、LIVE A LIVE、Metal Dogs、TOTK 里看过。
   - **条件**：能加载我们驱动的只有 TOTKDroid、LOR 和 Eden。卡比 v1.0.0（`01004D300C5AE000`）加 60 帧金手指。看帧率用 `klong.sh` 加 `tools/analysis/klongsum.py`，不看 `averageFPS`。
   - **卡比热机时的限制**：板温 40 °C 左右 `cpu4–7` 被压到 1968 MHz，约 42.4 °C 以后可能到 1804 / 1497 MHz。迟到帧的关键路径是 Eden 的 `GPU` 线程（约 5 ms）、客体线程（约 4 ms）和我们的录制（约 3 ms，最大单项不到 4%）。小米的温控不绕过。
   - **没有测过的**：exp409 起 Eden 里不建录制线程，录制占到 75% 以上的重游戏会不会吃亏；压缩颜色目标在《宝可梦》、Metal Dogs、LIVE A LIVE 里只各比过一轮。
   - **候选**：用卡比在热机频率下和原厂各跑两轮，比迟到帧和功率，先截图确认原厂不是黑屏。
   - **验收**：改动攒几处再一次验收，`seq571.sh <标签> <包名>`（合成约 15 分钟、`gates` 约 30 分钟、游戏约 40 分钟）；只动显示路径的不用跑前两项。随机测试是找同步错误的主要工具，候选构建先过 `seq534.sh <标签>` 再进游戏。均匀显示的算法改动要过 `tools/analysis/pacecheck.c`。
   - **测完恢复 Eden**：`sh stopall.sh`，`sh edenback.sh`，清 `debug.mesa.*`，核对驱动 md5 和 `config.ini`。
4. 应用升级后重新确认内存导入仍然自动打开（日志里要有 `guest heap imported … 2144 MB`）。0.5.3-beta 上实测过，0.5.8-beta 只看过代码。
5. **GPU 侧剩余差距**：同频下每三角形多 3.5%–4.5%（2.69 §132），主要在 tiler 迭代器和队列串行化，现在不影响实际帧率。已估价、不做的见第 4 节；逐项计数器对照见存档的交接和 2.69 §68、§74、§85。
6. 原厂 shader 二进制在 `tools/work/vsnap290`（本地、不进 git），用 `vshader.py` 看；小用例用 `BUFBENCH_DUMP` 加 `mbs.py` 直接对比。
7. **DroidDeck 0.9.0（2.72 §7–§113）**。平板上的显示驱动和运行时驱动都是 `panvk-mali-g2-droiddeck-exp432a-35b5e3d-912f0340.zip`（同步文件夹的 `drv/`，取代 exp416–exp423f），桥和 Venus 关着。步骤见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md#droiddeck-整包)。
   - `droiddeck-env` 常驻五行，备份在平板 `/data/local/tmp/mali-g2/env8`：四行让 Steam overlay 透明，**exp419 或更早的包不能配它**，会把整机内存占满；`DD_HANDOFF=` 没有就两秒退出，原因没查。
   - 仅 Tiny Glade Demo（2932580）在 DroidDeck 的游戏环境中保留 `force_vk_vendor=4098` 以跳过显卡提示（§75）。重开会话会自动写入来宾配置。测试时保留该项，对比旧样本须留意厂商号变化。原画质 `settings.ron` 未变，临时诊断驱动、GFXReconstruct 层和采集开关均未常驻。
   - exp475a 支持[同进程分别切换间接计算和空绘制](BUILD_AND_TEST.md#同进程对照间接计算任务)，两项默认关闭。固定视角用 `--fixed-view` 排除上屏与 GPU 作业量不符的轮次。计算依赖按整张图像跟踪，存储图像上限为 16。v15 的 Linux 版默认启用保守深度提前剔除、计算着色器溢出重试和块内重复常量写入消除，Android 版这三项仍默认关闭。合并交错的 TLS 读回、由 CPU 填写 TLS 描述符和复用网格寄存器等试验项默认关闭，见 [KNOBS.md](KNOBS.md)。
   - 只在 Linux 版默认打开的改动（GPU 组低一级优先级、录制线程门槛、间接绘制的 push uniform、按延迟重排、小 fill 等）见 [KNOBS.md](KNOBS.md)。
   - exp432a 验证过 Tiny Glade Demo（Vulkan，开场 60 fps 依赖抬频）和 ICEY 标题画面（D3D11，120 fps）。几何、细分和 DX12 游戏尚待验证。Bright Memory 要求光线追踪，无法用于这项测试。
   - 最新构建 `exp506a-b51d1bf-e3ea8279` 已通过 Resilio 同步到平板 `drv/` 并核对 SHA256，未改常驻。沿用 exp505a 的计算优化，提前录制顶点工作时复用缓冲区写入判断。4 / 24 个只读 SSBO 的 CPU 录制耗时配对中位数下降 1.51% / 1.31%（§112）。
   - exp505a（`4b9d23f`，Linux 库 `d9501803`）外提计算循环不变量并复用相邻迭代的共享读取。Linux 默认 `PAN_G2_GCM_VN=900`，设 132 回退，Android 仍为 4。全分辨率、拼接压力和半分辨率景深回放耗时配对中位数下降 14.24%、20.22%、21.47%，整帧对照未分离该项收益，跨游戏待测（§111）。
   - exp504a（`e28a9eb`）省去无收益的调度试编译后，平板 CPU6 编译 161 个计算程序的耗时配对中位下降 2.70%，机器码不变。`final_post-a` 的 GPU 调度试验未获稳定收益，已撤回（§110）。
   - exp503a（`82905fe`）起，v15 glibc 默认尝试外提长计算循环的不变量（`PAN_G2_GCM_VN` 位 7）。体积光和 BRDF LUT 连续派发耗时中位降幅 5.64% 和 22.51%，尚未验证整帧收益（§109）。
   - exp502a（`f272443`）起，v15 绘制时复用着色器的缓冲区写入判断，保留未知写入时的安全回退。CPU6 在 2668800 kHz 下录制 4 / 24 个只读 SSBO 用例，配对耗时中位数下降 1.35% / 2.85%，整帧收益未测（§108）。
   - exp500a（`34eb1a8`）起，v15 Linux 默认将横向重复取样的相邻工作组分到同一硬件任务（`PANVK_G2_TASK_THREADS=2`，设 0 回退，Android 仍为 0）。捕获的模糊滤波和合成横向滤波回放耗时分别下降 9.15% 和 9.44%，实际命中面窄，尚无整帧收益数据（§106）。
   - exp501a 扩大寄存器分配重试范围后，GI 候选追踪的溢出读写减少，耗时收益不稳定，已撤回（§107）。
   - exp497a（`fb4206b`）起，v15 计算程序未请求缓冲区保护时也做常量折叠和死代码消除，请求保护时 161 份机器码不变（§103）。
   - exp499a（`962e7b4`）减少编译调度开销。平板测试进程绑 CPU6 时编译 CPU 时间配对中位下降 1.45%，不限核时结果波动。机器码不变，未发布新包。GI 局部调度试验 24 对全部变慢，已撤回（§105）。
   - exp496a（`4180a55`）起，Linux v15 默认转置每线程独占的工作组共享数组行，保留按使用次数预载常量（`PAN_G2_BDA_PUSH=197`，Android 仍为 5）。三组景深独立回放 24 对均更快，耗时配对中位降幅 23.32%–35.05%，整帧对照未分离该项收益（§102、§104）。`PAN_G2_UNROLL` 仍默认关闭。ARM64 DX12 共享内存负载输出正确，split 的 GPU 时间上升，尚未确定原因（§72–73）。
   - exp481b（`71788fd`）已本地打包，未常驻。Linux v15 默认提前发出独立顶点读取，`PAN_G2_ISEL=2159771903`，用 12288255 可回退。Android 默认仍为 3899647。已保留 exp480a 合并绘制测量开关的改动。固定参数跨进程对照用 `live_frames.py steady`（§78–79）。
   - 保留 exp479b（`333f69a`）将单个使用者的无符号零扩展合入整数加法和乘法的优化，以及 exp478b 的移位和位运算合并，移位加法改乘法已撤掉。合成负载 GPU 活跃周期下降，游戏整帧未验证（§74、§77）。提前计算 varying 增加外存写入和位置等待，保留自动模式。
   - 采集 507 中 exp497a 两轮均为 54.42 fps，exp506a 三轮为 51.93–53.04 fps，另有一轮片元负载约翻倍。各轮热状态、CPU 上限和光照不同，未见稳定提速。一次 566.638 ms 的上屏空档伴随游戏层隐藏，期间 GPU 仍有工作（§113）。
   - exp494a（`2c60ac5`）起，计算派发遇未知写入时可提前结束扫描，主机函数测试中有效缓冲区和缓存图像路径有小幅回退，整帧对照未分离该项收益（§100）。
   - [逐帧追踪](BUILD_AND_TEST.md#同一场景保留连续帧)中，夜间草地第 5 个作业的树冠和地面在 193 对重编管线中均唯一匹配，分别占通过样本的 46.6% 和 44.2%。无法据此分摊第 5–7 个作业的纹理等待（§95–96）。
   - 保留 §84 的绘制资源检查合并、§81 的绘制检查和整数运算化简，以及 §82 的 CSF 事件线程优化。`PANVK_KBASE_MAX_INFLIGHT` 仍为 2。顶点索引 UBO 预载仅供实验，`PAN_G2_UBO_PUSH` 默认 23。普通与动态描述符尾部取整有差异（§80）。
   - [单个着色器配对测试](../analysis/fsrun_pair.py)优先用 `--sessions 4 --pairs 12` 检查跨进程复现和先后顺序偏差（§90、§101）。在平板用 [`--window-totals`](../analysis/fsrun_summary.py) 汇总完整窗口计数，经 Resilio 回传摘要包（§93）。
   - **下一步**先按 Wayland 缓冲尺寸、格式和图层可见性区分合成路径，再按 CPU 上限、GPU 频率和温度分组对比重视角帧率与长帧。核对其他游戏中共享读取配对的命中范围和收益。注意延长结果生存期可能增加寄存器压力，留意 TOTK fs-62 的 TLS。DroidDeck 可根据内容切至 50 Hz，量整帧时用 `--fixed-view --target-fps 60` 检查刷新周期（§76）。匹配光照和刷新率，核对片元 warp 数与间接派发组数。继续分析 [Wine 下队列执行与围栏唤醒](BUILD_AND_TEST.md#dx12-和-vulkan-对照)，再用 DX12 游戏验证。
   - exp464a Android 库已通过深度、寄存器溢出及图形、计算着色器输出检查（2.72 §53）。计算用例按 `top_compute_details` 选取实际派发尺寸，图形用例核对顶点和片元重排前后的画面，再比较同一重视角的帧间隔。保持默认画质、系统调频，不加载捕获层。已有 3 帧可在主机离屏回放，跨设备地址重映射后的画面一致性未验证。采集流程见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md)。
   - 找一个不要求光线追踪的 DX12 游戏和一个用到几何或细分着色器的 3D 游戏。先看 `graphics-report.txt` 确认没有走桥，出问题用 `PANVK_G2_XFB=0`、`PANVK_G2_TESS=0`、`PANVK_G2_GS=0` 逐个对照。
   - 线框、多 viewport、裁剪距离仍由 DroidDeck 的兼容层顶替。光线追踪没有。

## 3. 工作约束（用户明确要求）

- **只修驱动**，只管 Mali-G2-Ultra-NX（v15，XRing O3）。上游 `src/panfrost` 对 AI 的限制不适用于这个 fork。
- **随时 commit push** 到 `origin/main`。不 force-push，不重写已推送的历史，不向 Mesa / GitLab 提交或评论。提交说明用中文，带 `Generated-by: LLM` 和 `Policy-marker: biblioklept`，不带 `Co-Authored-By`。
- 用户说过“不需要询问我，你自己独立决定”：自己判断，在汇报里说明理由。先离线分析，少跑平板。
- 用户 2026-12-23：“多改程序，减少测试”。时间花在驱动代码上，先离线核对；每处改动在平板上只做几分钟的针对性检查，不做多轮 A/B；`gates.sh`、`seq488.sh`、`seq534.sh` 只在换推荐驱动时合起来跑一次。
- 平板平时只有我们在用（用户 2026-12-22），偶尔的触摸是误碰，重跑那一轮。用户在玩游戏或反馈整机卡时，不并行跑合成 GPU 测试。诊断默认关闭，排查完恢复。
- **不要卸载 LOR**（会丢存档），签名不同时也不要卸载。改 LOR 的 `settings.ini` 或驱动槽前先备份，结束还原。
- 不做可能让平板重启或卡死的事：`PANVK_KBASE_FLUSH_MODE=1` 不进游戏，`PAN_G2_FAU_SLOTS` 不超过 64，不用 `PANVK_G2_FLAGS0_XOR`、`PANVK_G2_RT_XOR0/1/2`。
- 文件走 Resilio Sync 的 `mali-g2-sync`（用户 2026-12-23 从 Syncthing 换过来），不走 adb。发按键的脚本先确认前台是目标应用。截图不同步，看之前裁掉右侧约 15%，看完删原图。
- 不打印 Resilio 的密钥、链接、二维码，也不打印 Syncthing API key。

测量方法和注意事项见 [BUILD_AND_TEST.md](BUILD_AND_TEST.md#测量注意事项)。

## 4. 不要重复做的实验

下面这些已经有结论，重做前先看对应的节。

- 238.74 MHz（2.69）：`PAN_G2_UBO_PUSH` 位 4 / 5（§103、§115）、`PAN_G2_ISEL` 位 22（分支基准，§116）、`PANVK_G2_VT_SPLIT`（§71）、`PANVK_G2_LAZY_WAITS`（§69，更慢）、`PANVK_G2_HOST_BY_STAGE`（§70）、`PANVK_G2_BDA_WIDEN_NEVER` 只测量（§67）、`PANVK_KBASE_INFLIGHT_FRAMES=2 / 4`（§64）、`PANVK_G2_HIER_MASK=172`、`PAN_G2_CBUF_ADDR`、`PAN_G2_FAU_SLOTS=128`（缺页，§60）、`PAN_G2_KBITS=3` 和 `PAN_G2_ISEL=262143`（§75）、LCRA 先放向量（§76）。
- 412.8 MHz 下测的编译器 A/B：GPU 没满载，结论不能用于 GPU 受限的情况（§74）。
- 深度预载 `PANVK_G2_ZS_PRELOAD` 的 1/2 模式（2.12）。“只预载有图元的 tile”是从计数器推出来的，不要再推一遍。
- LOR 上的编译器开关：`PAN_G2_HOIST`、`PAN_G2_PRELOAD_DIRECT`、`PAN_G2_FUSE_CSEL`（2.15、2.20、2.22）。计数器会变，帧率不变。这些都是 DDR 不锁时测的，小于 3% 的差别当时看不出来；`PAN_G2_UNIFORM_IF` 锁 DDR 重测后有 −4.4%（2.26）。
- 片元寄存器档位：全部 r64、`PAN_G2_RA_TIGHT`（2.16，平板 exp42）。
- push constant 常量预载 FAU（2.13）。
- 交换链的 CRC、交换链 AFBC、tile buffer 64 KiB、dma-buf group（2.8、2.14、2.20、2.21）。
- DVS 比例和 varying 大小：`EARLY_VS` 的门槛 2 / 4 / 8 / 16 KiB 已扫过（§126）；旧的 `LINK_VARY=1`、`VARY_NOFS`（2.22、§111）。
- LOR 上的 AFBC CRC（2.14）。
- 屏障缓存刷新的微调：`PANVK_G2_FRAG_IMPLICIT_INV`、`PANVK_G2_FLUSH_DEDUP`（2.3）。
- HSR 对 LOR（2.23）。HSR 对 TOTK 也已变慢（2.2）。
- 不锁频下的编译器开关 A/B。调频器会让结果跳 2–3 fps 档（2.20）。
- 在 Android 应用里调 kbase 组优先级和调度周期（第 3 节）。DroidDeck 里有用，已是 Linux 版默认（2.72 §14）。
- Tiny Glade（2.72 §14）：抬 CPU 最低频率、主线程绑 `cpu8–9`、锁 `gpufreq_top`、`PAN_G2_LATENCY=5`、给整个会话降组优先级（合成器也被降）、`PANVK_G2_MEM_GROUP=12`（差别在噪声里）。降分辨率换 120 帧也不行，减半只有 73。
- kbase 的电源参数 `idle_hysteresis_time`、`mcu_shader_pwroff_timeout`（2.26）：调大没有任何变化，“空闲掉电”不是原因，不用做 keep-alive。
- `PANVK_KBASE_FLUSH_MODE=1` 进游戏（2.26）：会卡死并触发 GPU 软复位。
- “同一构建的三种状态”（2.25、2.26）：就是 DDR 频率，不用再找驱动里的原因。
- `PANVK_G2_MEM_GROUP=0` 的游戏内对照，以及把 group 10 扩到 CPU-cached 池和增长堆（2.26）。
- “8 ms 空档”的来源（2.26）：LOR 每帧两次提交加在途数 1，不是驱动里哪一步慢。
- LOR 1080p 120（2.70）：AFBC 原样拷贝（游戏里慢约 2%）、`PANVK_G2_MEM_GROUP=12`、`PANVK_KBASE_FLUSH_ID=0` 对 1、`PAN_G2_LATENCY=1`、`PAN_G2_UNIFORM_SELECT=4`（慢 2.8%）、游戏加速档位 0 / 2（上限还是 979.2 MHz）、`PANVK_G2_VT_TRACK` 位 6–8（+0.7%，噪声内）。系统调频下的 fps 不能做几个百分点的 A/B。
- “静态指令数 3.6 / 3.7 倍”这种比值。它是静态指令的比值，不等于执行时间（见 [archive/HANDOFF-2026-12-14.md](archive/HANDOFF-2026-12-14.md) 的 0.5 节）。
- Eden 和卡比（2.70 §51、§54、§55）：ADPF 提示、在途三帧、录制线程绑 `cpu8–9`（应用没有权限让它升频）、多要交换链图像、请系统保持 60 Hz、FIFO、放宽合并 pass 的上限来省电、压低 GPU 上限来降温（走动时 GPU 负载约 91%）、查询结果复制挪到计算队列（上限约 2%）、Eden 的扩展动态状态（更慢）。
- TOTK 户外（2.70 §36–§43）：`PANVK_G2_EARLY_VS=0`、`VT_TRACK` 位 10、顶点着色器 16 寄存器档、客体堆的大页、ASTC 平铺（测不出差别）。`EXEC_STARVE_ICACHE` 不当方向：它随 DDR 摆动约 25%，`GPU_ACTIVE` 不动。
- 已估价、不做的 GPU 侧改动（2.69）：由 CPU 比较前后命令缓冲来省开头和结尾的等待（上限约 4 个百分点，§132，改动大）、if 摊平上限（§117）、带检查的访问（§115）、组内队列优先级（§118）、pilot（§119、§130）、每个 draw 单独的栈描述符（§124）、noperspective 的 W 读回（§130）。不要从静态差别出发挑编译器改动，先用运行时计数确认它在热路径上。

## 5. 还没解决的旧问题

- **2026-12-10 全库只读审计**（[AUDIT-2026-12-10.md](AUDIT-2026-12-10.md)，58 条）：2026-12-20 对照现在的代码过了一遍（2.69 §137）。默认路径上能出错的三条在 exp253 修了：空提交提前发信号、顶点 `gl_ViewIndex`、队列组出错后 sync file 不触发；脚本和回归用例的几条更早就修了。留着没修的：blend shader 的采样号寄存器（r29，只影响 MSAA 加 blend shader，修法会占所有片元 shader 一个寄存器）、同一进程两个设备时出错通知可能被另一个设备读走、tiler heap 用尽时 `SHARED_SB` 的行为（没有安全的测法）、内存不足和超时这类少见路径。
- 同步和图像的已知缺口（2.70 §49 起）：只由主机设置的事件 GPU 不等；render pass 里面的屏障经转手后，被提升成常量的 uniform 仍可能读早；一个缓冲盖住整块内存时别名图像丢掉 CRC；`vkGetCalibratedTimestamps` 的设备时间可能差一个固定值（只影响分析工具）。

LOR 时期的其他未决项（审计里没修的默认路径问题、没上平板的测试、记录冲突）原文在 [archive/HANDOFF-2026-12-14.md](archive/HANDOFF-2026-12-14.md) 的 0.5 节。

## 6. 文档放置

| 文件 | 内容 | 怎么写 |
| --- | --- | --- |
| 本文件 | 当前状态、下一步、约束、不要重复的实验 | 状态变了就改写；被替换的整版需要留底时复制到 `archive/HANDOFF-<日期>.md` |
| [EXPERIMENTS-2.01-2.51.md](EXPERIMENTS-2.01-2.51.md) | 2.1–2.51（2026-12-07 至 12-10，以 LOR 为主） | 已封存 |
| [EXPERIMENTS-2.52-2.68.md](EXPERIMENTS-2.52-2.68.md) | 2.52–2.68（12-11 至 12-13，转向 TOTK） | 已封存 |
| [EXPERIMENTS-2.69.md](EXPERIMENTS-2.69.md) | 2.69 §1–§140（12-13 至 12-20） | 已封存 |
| [EXPERIMENTS-2.70.md](EXPERIMENTS-2.70.md) | 2.70 §1–§56（12-20 至 12-23，LOR 1080p 120 fps、《星之卡比》稳 60） | 已封存 |
| [EXPERIMENTS-2.71.md](EXPERIMENTS-2.71.md) | 2.71 起（12-23 起，APP 的放大核功能、DroidDeck） | **新实验追加在这里**：同一节续编号（§1、§2…），换主题时开新节 2.73。超过约 1000 行另开 `EXPERIMENTS-2.<N>.md`，并更新本表 |
| [KNOBS.md](KNOBS.md) | 全部开关、默认值、各方向的测量结果 | 加开关、改默认时同步 |
| [BUILD_AND_TEST.md](BUILD_AND_TEST.md) | 构建、送到平板、链脚本、回归、离线分析、测量注意事项 | 流程变了就改 |
| [DATA_LAYOUT.md](DATA_LAYOUT.md) | 目录职责，哪些在 Git 里 | |
| [AUDIT-2026-12-10.md](AUDIT-2026-12-10.md) | 2026-12-10 全库只读审计 | 已封存 |
| [../device/README.md](../device/README.md) | 设备端脚本，链脚本在 `../device/chains/` | |
| [archive/](archive/) | 旧交接快照、PRoot 时期的构建文档、更早的状态 | 只作背景，链接保留归档时的写法 |

章节号（“2.63 §5”“2.69 §74”）是稳定编号，提交说明、脚本注释和开关表都引用它们，不要重新编号。`python tools/docs/check_links.py` 检查文档里的相对链接和锚点。
