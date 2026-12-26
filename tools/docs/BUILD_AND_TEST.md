# 构建与测试

当前环境（2026-12-07 起）：Windows 工作树 + WSL2 构建 + adb / Resilio Sync 连平板（2026-12-23 从 Syncthing 换过来）。旧的手机 PRoot 环境、2026-11 的迁移记录和各合成回归的早期说明在 [archive/BUILD_AND_TEST-PROOT.md](archive/BUILD_AND_TEST-PROOT.md)。开关的含义和默认值见 [KNOBS.md](KNOBS.md)。

Policy marker: biblioklept

## 环境

| 项 | 位置 |
| --- | --- |
| 工作树（编辑、提交） | Windows 上的仓库根目录，Git Bash 里跑 `tools/*.sh` |
| 构建用 clone | WSL2 `Ubuntu-26.04` 的 `/root/mali-g2-project`（`wsl-build.sh` 自动同步到工作树的提交再打补丁） |
| NDK | `/opt/android-ndk-r29`（WSL） |
| 编译依赖 | apt：`llvm-17-dev libclang-17-dev clang-17 libclc-17-dev libllvmspirvlib-17-dev spirv-tools-dev`、meson、ninja、glslang-tools、python3-mako / packaging / yaml / pycparser。构建时 PATH 只留 Linux 路径并把 `/usr/lib/llvm-17/bin` 放最前 |
| 平板 | XRing O3，Mali-G2-Ultra-NX（v15），内网 `192.168.78.247:5555` 已核对型号 `M367FC`（2.72 §52），另可用 adb `100.126.137.8:<端口>`（现在是 5555；无线调试端口在平板重启或断网后会变，在 30000–49999 里扫，再 `adb connect`） |
| 平板工作目录 | `/data/local/tmp/mali-g2/`：`drv/<名字>/` 驱动，`bin/` 测试程序，`sgtotk/cN/` 链结果，`lor-orig.so` LOR 驱动槽的备份 |
| 大文件传输 | Resilio Sync 文件夹 `mali-g2-sync`（PC 本地目录 ↔ 平板 `/storage/emulated/0/mali-g2-sync`，平板和 PC 是同一个身份）。QNAP 和两台 VPS 上也有节点，VPS 用只读密钥，只负责转发；中转节点都只走 TCP 并打开 BBR，平板多数时候从它们取，2026-12-23 从 QNAP 取测到 0.5–3.9 MB/s。平板上的“选择性同步”每次重新连接文件夹都会自己打开，要再关掉，不然只有占位文件；应用设成常驻（省电白名单、自启动、后台无限制）。这个文件夹会到 VPS 上，只放驱动包和自己的测试文件，着色器、ROM 和厂商二进制用完就移走。adb 直传只有约 40–300 KB/s，只用来传几 KB 的脚本 |

WSL 里的命令带 `$` 时写成脚本文件再用 `wsl -d Ubuntu-26.04 -u root -- bash <脚本>` 跑，不要内联在 `bash -c` 里（引号会被 Git Bash 改掉）。Git Bash 调 adb 时设 `MSYS_NO_PATHCONV=1`。

## 出驱动包

首个预览版仍是 GitHub 草稿。用 `c060c0b` 中的脚本重新封装 `887e32c` 的驱动，得到同一版本的两种 ZIP。每个应用只选一个。支持自定义 Vulkan 驱动的 Android 应用在驱动设置中导入 `PanVK-Mali-G2-Preview1-Android.zip`，选中后重启应用。要回退就切回旧版或系统驱动后重启。DroidDeck 只用下文的 Pair 包。

重新封装时，从同一提交的已测 Android 单包和 DroidDeck 双包生成预览版，输出到新的空路径。脚本核对包结构、两份 Android 库及声明文件的一致性、两端库的内嵌提交和 ICD 版本。只改元数据，保留原库与 NOTICE。预览编号写进独立配对标签。另核对两端构建选项、源代码状态和库哈希，嵌入的 Git 版本不能证明构建目录干净。生成后在目标端验证 `SHA256SUMS`。

```sh
python3 tools/prepare_preview.py "$ANDROID_ZIP" "$PAIR_ZIP" tools/artifacts/0.1.0-preview.1 --number 1
```

```sh
sh tools/wsl-build.sh <标签> --pkg
```

- 把 WSL clone 切到工作树的 HEAD，再打上 `git diff HEAD -- driver`，所以不用先提交。新建的文件要先 `git add -N`，否则不在 diff 里。`REV=<提交>` 构建某个提交本身。
- 产物在 `tools/work/builds/<标签>/`：`libvulkan_panfrost.so` 和 ZIP。标签必须是新的，否则应用不会换掉已装的驱动。实验构建按 `exp<N>` 递增编号。
- `driver/build.sh` 构建完会检查 NEEDED 里没有 `libc++.so`（有的话应用一创建设备就闪退）。
- exp531b 起，Android 和 Linux 构建脚本以绝对路径传入 `-fprofile-use=` 时，Meson 跟踪 `driver/android/pgo/driver.profdata`。用 `sha256sum driver/android/pgo/driver.profdata` 核对目标端 `compile_commands.json` 中的 `-DPANVK_G2_PROFILE_<完整摘要>`。同路径换内容应重编，仅更新时间戳或设 `PGO=off` 后再换数据不应因该文件重编。性能对照用相同配置和计数重建基线（2.72 §139）。
- 改了 `src/panfrost/compiler` 里的结构体以后，要先重编 host 的 `panfrost_compile`，再删掉 `libpan_shaders_v*` 重新生成。
- 补帧模式 5（LSFG）要 `BUILD_ENV="LSFG=1" sh tools/wsl-build.sh <标签> --pkg`（exp284 起）。它把 `driver/src/panfrost/vulkan/lsfg/`（GPL-3.0-or-later，来自 TOTKDroid / Eden / lsfg-vk）编进驱动，这样出的驱动整体按 GPL-3.0-or-later。不带 `LSFG=1` 的构建里没有这部分。`Lossless.dll` 是用户买的软件里的文件，它和从里面读出来的着色器都不能进仓库、不能发给外部服务。

## DroidDeck 整包

```sh
sh tools/wsl-build.sh <标签> --droiddeck
```

- 先编 Android 版，再用 [driver/build-linux.sh](../../driver/build-linux.sh) 编 glibc 版，产物里多出 `panvk-mali-g2-droiddeck-*.zip`（整包）和 `panvk-mali-g2-linux-*.zip`。只有整包能用：DroidDeck 要求两半都在，才打开非 Adreno 的那套设置。
- 第一次用之前在 WSL 里跑一次 `driver/linux/sysroot.sh`，它下载 Ubuntu 24.04 的 arm64 开发包。编出来的库要 glibc 2.38。
- 电脑上的检查：`tools/fakekbase/check.sh <libvulkan_panfrost.so>`，在 WSL 里跑，要 `qemu-user`、`glslangValidator` 和一份 arm64 的运行库。它能查出创建设备、编管线、录制、呈现的错误，也查几何着色器和细分着色器的各种绘制和三个队列之间的等待（死锁、剩下的令牌）；查不出像素错误，也查不出真内核会拒绝的请求。
- **DroidDeck 0.9.0 导入。** 先记下原驱动模式、显示与运行时驱动及桥接设置。在这台 XRing O3 平板上，「配对组合」默认列表只有「显示其他 GPU 的驱动」入口，找不到本地包。走「更多 → 组件 → 图形驱动 → 自由搭配 → 导入 .zip」，一次选中完整的 `PanVK-Mali-G2-Preview1-Pair.zip`。包内已有 Android 和 Linux 两个库，无需另装 Android ZIP。导入后已核对两个库的 SHA256，原 exp432a 包仍保留。
- **推荐设置。** 导入后 Android 显示驱动为「自动」（本机系统 Vulkan），Linux 运行时驱动为「Preview 1」，这是本机正常状态。不要再点一次显示驱动的「自动」。本机实测这样会把整个驱动模式改回自动，清空运行时选择，重新打开 Mali 桥接。最后确认运行时选择，保持 Mali 桥接和 Venus 关闭，重开会话。
- **可选双端同版。** 如需显示和运行时都使用 Preview 1，点「更换显示驱动」，选 `PanVK Mali-G2 Preview 1 (887e32c)`（「Android + Linux：同时设置运行时驱动」）。回上页确认显示和运行时两项均为 Preview 1，保持 Mali 桥接和 Venus 关闭，重开会话。
- **切回。** 在「自由搭配」中选择原驱动，核对显示和运行时两项，再恢复原驱动模式、Mali 桥接和 Venus 设置，重开会话。
- **旧版记录。** 0.8.0085 曾通过「配对组合」导入整包，最后关闭 Mali 桥接和 Venus。该版本的文件选择器读取同步目录需要「所有文件访问权限」。当时在会话目录 `files/logs/<会话>/graphics-report.txt` 中核对 `path: open driver pair (PanVK / RADV)` 和 `mali bridge setting` 为 `false`。
- 不装 DroidDeck 也能在真 GPU 上跑 Linux 库：平板的 `/data/local/tmp/mali-g2/lrt/` 里有一份 glibc 运行库和 `present`、`geometry` 两个检查程序，root 的 adb shell 里跑 `sh lrt/lx.sh <Linux 版 .so 的绝对路径> present`（脚本是 [lx.sh](../device/lx.sh)）。要重建的话：两个程序是 `check.sh` 编出来的（它的 `$BUILD`），`lib/` 是 `$ROOT` 里的 `ld-linux-aarch64.so.1` 和这两个程序、驱动依赖的库。
- 查 Steam 窗口的透明度：`wsl -d Ubuntu-26.04 -u root -- sh tools/xalpha-build.sh` 编出 `tools/build/bin/xalpha`，放进 `lrt/`，会话开着时在那里跑 `lib/ld-linux-aarch64.so.1 --library-path lib ./xalpha :0`（`:1` 是游戏）。它只读，只打印比例；depth 24 的窗口没有 alpha，显示 255 是正常的。
- 查 Guest 里的 GL：`wsl -d Ubuntu-26.04 -u root -- sh tools/glxalpha-build.sh` 编出 `tools/build/bin/glxalpha`，同样放进 `lrt/` 跑。`versions` 列出能建的 GL 版本，`loop <帧数> <宽> <高> [位掩码]` 反复分配并打印 `RssFile`，超过 1 GB 自己退出。
- 查 GPU 卡死：会话里加 `PANVK_G2_MARK=1` 和 `PANVK_G2_MARK_DIR=<游戏能写的目录>`，出错后 `mesa.log` 里有卡住的 dispatch 和它前面的，目录里有它们的缓冲区。每个 dispatch 都要等前面的跑完，会变慢，查完就去掉。
- 单独跑一个计算着色器（只用缓冲区的）并和原厂比：`wsl -d Ubuntu-26.04 -u root -- sh tools/csrun-build.sh` 编出 `tools/build/bin/vulkan_csrun`，放到平板 `/data/local/tmp/mali-g2/csrun/`，`./vulkan_csrun <驱动 .so> <工作组数> <随机数上限> <次数> <SPIR-V>...`，打印每个缓冲区的哈希和有几次结果不同。`CSRUN_LOAD=<目录>` 用 `<绑定号>.bin` 当输入，`CSRUN_DUMP=<目录>` 存结果。原厂库是 `/vendor/lib64/hw/vulkan.mali.so`，要 `LD_LIBRARY_PATH=/vendor/lib64/egl:/vendor/lib64/hw:/vendor/lib64`。**工作组数要给到 100 以上**：只给几个时，工作组互相影响的错误出不来。
- 给 DroidDeck 会话加环境变量：写 `/sdcard/Android/data/com.droiddeck.launcher/files/droiddeck-env`，每行一个 `KEY=VALUE`，属主和同目录的 `driver-setup.txt` 一样，权限 660。它在会话启动时读一次，对会话里所有进程有效，包括游戏；删掉文件再重启会话就还原。让 Steam overlay 透明的那几行见 2.72 第 10、11 条，**只能配 exp420 或更新的包**：配 exp419 会把内存占满。

### 检查 DroidDeck 线性显示缓冲

用 [display_probe.py](../analysis/display_probe.py) 和 [vulkan_display_probe.c](../vulkan_display_probe.c) 验证 0.9.0 的分配协议和驱动导入（2.72 §118）。从仓库根目录在 WSL 构建，按本机情况调整 sysroot。

```sh
/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/clang \
  --target=aarch64-linux-gnu --sysroot=/root/ddeck/sysroot -fuse-ld=lld \
  --rtlib=libgcc --unwindlib=libgcc -Idriver/include -Wall -Wextra -Werror \
  -O2 tools/vulkan_display_probe.c -o /tmp/display -ldl
```

将程序和 Python 文件经 Resilio 送到平板，核对摘要，放到 DroidDeck 的 `files` 下独立临时目录中，给程序执行权限。合成器已启动、零拷贝开启时，以应用用户在该目录运行。最后一个参数须指向待测 Linux 驱动，示例假定只装了一份。

```sh
X="$PWD/../linuxfs"
ld="$X/usr/lib/ld-linux-aarch64.so.1"
L="$X/usr/lib/aarch64-linux-gnu"
export PYTHONHOME="$X/usr" MESA_SHADER_CACHE_DISABLE=true
"$ld" --library-path "$L" "$X/usr/bin/python3" -B display_probe.py \
  ../.wayland-rt/droiddeck-display-buffers "$ld" --library-path "$L" \
  ./display ../linux_vulkan_drivers/*/libvulkan_panfrost.so
```

检查四种格式的分配状态。对 XB24、AB24 各取一个独立的 1280×720 线性缓冲，预期行距 5120 字节、零偏移、容量 3686400 字节。通过标准输入传入新分配的 dma-buf，核对导出前后设备号和 inode，GPU 清为不透明红色后通过原 fd 同步读回，逐像素比对。不提交到显示器。不要用已有画面的缓冲运行清色程序。

**Wayland 交帧（2.72 §119）。** 在 WSL 仓库根目录构建 [vulkan_display_wsi.c](../vulkan_display_wsi.c)，按上例同步程序及待测 Linux 库。探针在真实 Wayland 连接上创建无角色表面，不测上屏合成。

```sh
/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/clang \
  --target=aarch64-linux-gnu --sysroot="$PWD/driver/build-linux-sysroot" -fuse-ld=lld \
  --rtlib=libgcc --unwindlib=libgcc -Idriver/include -Wall -Wextra -Werror \
  -Wno-unused-parameter -O2 tools/vulkan_display_wsi.c -o /tmp/display-wsi -ldl -lwayland-client
```

在平板 `files` 下的独立临时目录以应用 UID 运行，沿用上例的 `ld` 和 `L`，`DRIVER` 指向待测库。最后一个参数指定预期连接数，`direct` 要求每张 RGBA 图像各有一个连接，`fallback` 要求没有连接。两种模式均要求 BGRA 无连接，销毁后 `left=0`。下面的预期适用于 §119 的 0.9.0 服务。

```sh
(
  set -e
  export XDG_RUNTIME_DIR="$(cd ../.wayland-rt && pwd -P)" WAYLAND_DISPLAY=wayland-0
  unset WSI_BENCH_ONLY
  for flags in 00 01 10 11
  do
    mode=fallback
    if [ "$flags" = 11 ]; then mode=direct; fi
    PANVK_G2_WL_LINEAR="${flags%?}" PANVK_G2_DISPLAY_BUFFERS="${flags#?}" \
      "$ld" --library-path "$L" ./display-wsi "$DRIVER" "$mode"
  done
)
```

逐格式检查 1280×720 MAILBOX 交换链，前 12 帧逐像素核对颜色和 alpha，随后 96 帧计时，含每帧 `vkQueueWaitIdle` 和 Wayland 往返。只计时时改用 `export WSI_BENCH_ONLY=1` 跳过读回，仍保留预热和连接数检查。WSI 要求隐式同步、服务缺失或拒绝分配时用 `fallback` 核对回退。

**核对实际交帧路径（2.72 §120）。** 仅在待测进程启动前设 `MESA_VK_WSI_DEBUG=wayland`，按 `wsi-wayland` 筛日志。按进程、表面和交换链分别核对创建后的前 N 次提交及序号为 256 倍数的提交，N 为交换链图像数。四格式探针在每链 4 张图、108 次提交时应有 16 行。日志抽样，不能用行数推算帧率。

`device` 是该 Wayland 显示端报告的主设备，`same` 是设备匹配结果，`dd` 表示公布了 `droiddeck_ahb_v1`。`native` 标记原生缓冲，`blit=0` 表示这条交换链没有 WSI 中转复制，`explicit` 与 `sync_file` 分别记录显式同步和 dma-buf 信号量状态。结合尺寸、格式、修饰符、行距和 `inode` 核对两端持有的 dma-buf。非原生缓冲或查询失败时 inode 为零。游戏到 Gamescope 与 Gamescope 到 DroidDeck 须分开检查，内层无中转不能证明外层直显。

### 检查单层和多层 blit

从仓库根目录构建 [vulkan_blit_layers.c](../vulkan_blit_layers.c)（2.72 §121）。`DRIVER` 指向与程序架构相同的 Vulkan 驱动库。用 llvmpipe 时同样传库路径。

```sh
cc -O2 -Idriver/include tools/vulkan_blit_layers.c -ldl -o blit_layers
./blit_layers "$DRIVER"
BIFROST_MESA_DEBUG=shaderdb,internal MESA_SHADER_CACHE_DISABLE=true ./blit_layers "$DRIVER"
./blit_layers "$DRIVER" 300
```

nearest 和 linear 各用一条 BGRA8 → RGBA8 命令混合单层、双层、再单层区域，覆盖非零起始层、翻转和缩放。每种过滤检查 5 层共 4608000 个像素，预期 `bad_pixels=0`。nearest 和未写区域须精确匹配，linear 的非零参考通道容差为 1 个 UNORM 单位。

省略迭代数或传 0 只核验输出。传 1–100000 时每种过滤再预热 8 次，随后仅测第一块 1280×720 单层区域。每次提交后执行 `vkQueueWaitIdle`，`submit_wait_us` 为平均耗时，首尾时间戳用 `CLOCK_MONOTONIC_RAW`。平板上按前节用 glibc 加载器运行 ARM64 版本。

对照同一份 v15 驱动时，用新目录保存结果。每个进程先记一行版本标签，再追加标准输出。例子按 ABBA 顺序运行一轮。

```sh
mkdir blit-run
for mode in 0 1 1 0; do
    echo "$mode" >>blit-run/pairs.log
    PANVK_G2_BLIT_LAYER_ZERO="$mode" ./blit_layers "$DRIVER" 300 >>blit-run/pairs.log || exit 1
done
python3 tools/analysis/blit_pairs.py blit-run 0 1 >blit-run/result.json
```

如同时运行 `counter_timeline`，把标准输出和标准错误分别保存为同目录的 `perf.bin` 和 `perf.log`。多段可依次命名为 `perf2.bin` 和 `perf2.log` 等。平板上直接用 [blit_pairs.py](../analysis/blit_pairs.py) 计算配对中位变化。比较 GPU 周期时只取两侧都完整覆盖的原始配对，拒绝丢样、重复覆盖和回读错误。计数器覆盖整机，核对 `windows` 里的 `jobs` 和 `iterations` 可发现额外绘制。

### DX12 和 Vulkan 对照

[measure.py](../translation/measure.py) 用于离屏计算和 UAV 同步。离屏图形对照单独运行下方 §189 的绘制程序。依次在仓库根目录用 WSL、Windows x64 开发人员命令提示符和 WSL 执行以下三行，共用输出目录。需要 glslangValidator、Windows SDK 的 fxc、MSVC 和已构建的 ARM64 vkd3d-proton。按实际路径设置 [build.sh](../translation/build.sh) 的 `VKD3D_SOURCE`、`VKD3D_BUILD`、`SYSROOT` 和 `VK_LIB_DIR`。

```text
bash tools/translation/build.sh tools/work/tg/dx453 headers
tools\translation\windows.cmd tools\work\tg\dx453
bash tools/translation/build.sh tools/work/tg/dx453 arm64
```

复现历史计算对照用 `quick462.zip`，与 `quick458.zip` 相比更新了四个基准程序和 `measure.py`，`tablet.sh` 和库不变。`quick447.zip` 只支持基础负载。将 `vk-arm64`、`dx-arm64`、`vk.exe`、`dx.exe`、`libvkd3d-proton-d3d12.so`、`libvkd3d-proton-d3d12core.so`、`measure.py` 和 [tablet.sh](../translation/tablet.sh) 放在包根目录，`vkd3d-proton/` 保留许可和版本信息，经 Resilio 的 `drv/` 传输。以普通 DroidDeck 用户解压到可执行、可写的目录，从该目录运行。两个 ARM64 程序要有执行权限。`DRIVER` 指向当前 Linux 驱动库的绝对路径，每次运行用新结果目录。

```sh
SAMPLES=7 sh tablet.sh "$DRIVER" result-arm64
# 复测共享内存时，只跑新增的两组
WORKLOAD=shared SAMPLES=7 sh tablet.sh "$DRIVER" result-shared
# 用新版脚本只读复算旧目录，原 summary.json 保持不变
python3 measure.py read result-arm64
```

ARM64 路径用原生 Vulkan 对照直接链接 vkd3d-proton 的 DX12。`tablet.sh` 默认传入 `--uav --workload both`，一次测 6 组。`WORKLOAD=basic` 只测旧包的 4 组。直接运行 `measure.py` 默认测 `basic`，`read` 自动识别新旧结果目录的负载和宽屏障记录。用仓库版 `python3 measure.py read result-arm64 --require-vkd3d` 核对后端。它要求目录中每份 DX12 日志都能识别出同一构建，将版本记入 `vkd3d_proton`。实测时加此参数会为 DX12 打开 info 日志。quick462 内旧脚本没有此选项，仍可用新版复算保留了 info 日志的旧结果。

**DroidDeck 下的 Windows x64 对照（2.72 §64）。** 以应用 UID 复用已安装的 Proton 和 FEX，在专用新目录初始化测试前缀，保留原游戏设置。下例 `FS` 是应用侧 `files/linuxfs` 的绝对路径，`P` 为已安装的 `addons/proot/*/libproot.so` 所在目录。先设 `W="$FS/tmp/q472"`，将 quick462 解到 `$W/win`，换入仓库版 `measure.py`，将同版 Linux 库和 ICD 解到 `$W/lib`。在应用侧的 `win` 目录另跑 `VKD3D_DEBUG=info SAMPLES=31 sh tablet.sh "$W/lib/libvulkan_panfrost.so" "$W/armab"`。

```sh
u=$(id -u)
mkdir -m 700 "$W/shm" "$W/runtime" "$W/proot-tmp"
export PROOT_LOADER="$P/libproot-loader.so" PROOT_TMP_DIR="$W/proot-tmp"
"$P/libproot.so" --kill-on-exit -i "$u:$u" -r "$FS" -w /tmp/q472 \
  -b /dev -b /proc -b /sys -b "$W/shm:/dev/shm" -b /dev/urandom:/dev/random \
  -b /proc/self/fd:/dev/fd /usr/bin/env -i HOME=/root USER=droiddeck LOGNAME=droiddeck \
  LANG=C.UTF-8 XDG_RUNTIME_DIR=/tmp/q472/runtime PATH=/usr/local/bin:/usr/bin:/bin /bin/sh
```

在同一来宾会话中运行下列命令。从 Ubuntu resolute arm64 包中仅取 `Xvfb`（`21.1.22-1ubuntu1.3`）和 `libunwind.so.8` 两个文件，直接放在 `/tmp/q472/`，只给 Xvfb 设置库路径。首次实测未启动 X 时已建好前缀但初始化命令超时，复测先启动 Xvfb。保留 DroidDeck 的 Vulkan 兼容层，否则 DXVK 可能因缺少 `fillModeNonSolid` 拒绝启动。指定原生 DXGI 和 D3D12 DLL，防止回退到 Wine 内置实现。

```sh
cd /tmp/q472
chmod 700 ./Xvfb
export DISPLAY=:472
LD_LIBRARY_PATH=/tmp/q472 ./Xvfb \
  :472 -nolisten tcp -screen 0 800x600x24 -noreset >xvfb.log 2>&1 &
xpid=$!
trap 'kill "$xpid" 2>/dev/null || true' EXIT
sleep 1
kill -0 "$xpid" || exit 1
ln -s '/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-19.9' proton11
export VK_DRIVER_FILES=/tmp/q472/lib/panfrost_icd.aarch64.json
export VK_ICD_FILENAMES="$VK_DRIVER_FILES"
# 复现 q472 的历史配置。测当前 Linux 默认值时改为 unset PAN_G2_GCM_VN。
export PAN_G2_GCM_VN=4
unset VK_LOADER_LAYERS_DISABLE
export WINEDLLOVERRIDES='dxgi,d3d12,d3d12core=n'
export PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 WINEDEBUG=-all DXVK_LOG_LEVEL=info
export VKD3D_DEBUG=info VKD3D_SHADER_CACHE_PATH=0 DXVK_STATE_CACHE=0
timeout 65 droiddeck-proton-run --prefix 97100472 --compatdata /tmp/q472/compat \
  --verb run /tmp/q472/win/vk.exe chain 1 128 1
export STEAM_COMPAT_CLIENT_INSTALL_PATH=/root/.local/share/Steam
export STEAM_COMPAT_DATA_PATH=/tmp/q472/compat STEAM_COMPAT_INSTALL_PATH=/tmp/q472/win
export SteamAppId=97100472 STEAM_COMPAT_APP_ID=97100472 SteamGameId=97100472
python3 win/measure.py wine wineab --prefix '/tmp/q472/proton11/proton runinprefix' \
  --uav --workload both --samples 31 --require-vkd3d
python3 win/measure.py read wineab --require-vkd3d
```

`droiddeck-proton-run` 只做初始化。保留两份结果目录后退出专用会话，停止临时 Xvfb，清理本次临时资源。

**离屏绘制对照（2.72 §189）。** 按本节开头的三条命令重建，将 `draw_vk.exe`、`draw_dx.exe`、`draw_vk-arm64` 和 `draw_dx-arm64` 放入临时目录的 `win/`，保留上面的 vkd3d-proton 库和初始化前缀用的 `vk.exe`。以 DroidDeck 应用 UID（本机 10328）运行，ARM64 文件需可执行。§189 沿用 §64 的临时 Xvfb 和独立前缀流程，改用 DroidDeck-Proton 11-19.10，使用新的临时路径、显示号和前缀，保留游戏配置。不要沿用历史的 `PAN_G2_GCM_VN=4`。

分别在应用侧（`abi=arm`，`FS` 指向 linuxfs）和已初始化的来宾会话（`abi=wine`）进入临时目录。将 `ICD` 设为该侧可读的清单绝对路径，两个清单指向同一份 Linux 驱动。每个用例固定负载，按 DX12 关、开，Vulkan 关、开的顺序启动独立进程，再反序运行。只切换 `PANVK_G2_ALPHA_ONE`，首次小图校验单独跑一轮。

```sh
set -e
unset PAN_G2_GCM_VN
export VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" PAN_G2_LATENCY=234881120
export MESA_SHADER_CACHE_DISABLE=1 VKD3D_DEBUG=info VKD3D_SHADER_CACHE_PATH=0 PANVK_G2_DIAGNOSTICS=0
if [ "$abi" = arm ]; then
  L="$FS/usr/lib/aarch64-linux-gnu"
  export VK_LOADER_LAYERS_DISABLE='~all~' TMPDIR="$PWD" HOME="$PWD"
fi
mkdir "$abi"
run_draw_case() (
  name=$1; shift
  mkdir "$abi/$name"
  order="dx0 dx1 vk0 vk1"
  if [ "$name" != check ]; then order="$order vk1 vk0 dx1 dx0"; fi
  i=0
  for key in $order; do
    api=${key%?}; export PANVK_G2_ALPHA_ONE=${key#??}
    out="$abi/$name/0-$((i / 4))-$key"
    if [ "$name" = check ]; then
      export PANVK_G2_DIAGNOSTICS=1 PANVK_G2_TRACE_FILE="$PWD/$out.trace"
      : > "$PANVK_G2_TRACE_FILE"
    fi
    if [ "$abi" = wine ]; then
      ./proton11/proton runinprefix "$PWD/win/draw_$api.exe" "$@" >"$out.txt" 2>"$out.log"
    else
      "$L/ld-linux-aarch64.so.1" --library-path "$PWD/win:$L" "$PWD/win/draw_$api-arm64" "$@" >"$out.txt" 2>"$out.log"
    fi
    i=$((i + 1))
  done
)
run_draw_case check over 69 35 3 2 5
run_draw_case layers over 1280 720 6 1 181
run_draw_case draws over 64 64 1 256 181
run_draw_case control off 1280 720 6 1 181
```

将 [draw_measure.py](../translation/draw_measure.py) 和 [measure.py](../translation/measure.py) 放在一起，可在平板上直接复算完整的正反序用例。例 `python3 -B draw_measure.py read wine/layers --require-vkd3d`。每个指标依次列出正序、反序的微秒值。`elapsed_mean` 是整轮墙钟除以批数，`record_submit`、`wait`、`gpu` 和 `batch` 取逐批中位数。小图只有正序，单独核对日志。

也可以让脚本直接启动两轮测试。沿用上面的环境和空闲的输出路径，在来宾中运行 `python3 -B draw_measure.py wine wine-auto --bin win --prefix "$PWD/proton11/proton runinprefix" --draw over 1280 720 6 1 181 --require-vkd3d`。应用侧把目标换成 `linux-arm64`，用 linuxfs 的 Python，前缀换成 `"$L/ld-linux-aarch64.so.1 --library-path $PWD/win:$L"`。仅在测试程序结束且校验通过后读取输出。

[参数](../translation/draw.h)依次为混合模式、宽、高、每次绘制的全屏三角形层数、每批绘制次数和测量批数。每批清空一个 RGBA8 目标，片元 alpha 恒为 1。`over` 用预乘混合，`off` 关闭混合作阴性对照。默认一批在途，预热 3 批。整轮计时后回读各槽最终图像，逐像素核对 RGBA 为 `(x & 255, y & 255, layers, 255)`。核对同一负载的 `verified pixels=… hash=…`、同一环境的 `adapter` 和 DX12 日志中的 vkd3d-proton 构建。只在小图校验的 `.trace` 中查 `alpha_one rt=`，正式计时关闭诊断。

标准输出的 `ns 序号 录制 提交 等待 GPU` 每批一行，序号从 0 开始。另有整轮进程 CPU 核时 `process_ns`、调用线程核时 `caller_ns` 和墙钟 `elapsed_ns`，时间均为纳秒。GPU 时间与 CPU 计时可能重叠，进程核时不含外部服务。离屏结果不含呈现，不能直接换算游戏帧率或把两条路径的全部差值归给转译层。

**离屏绘制的时间戳与等待诊断（2.72 §190）。** 在上述 `draw_measure.py` 运行命令或两端绘制程序的参数末尾加 `--no-timestamps`，另建目录对照关闭 GPU 时间戳查询的影响。输出头带 `timestamps=0`，每批 GPU 栏用 0 占位，汇总为 `null`。`read` 自动识别并拒绝混用两种模式，加 `--no-timestamps` 可强制检查已关闭。

在上述 `draw_measure.py` 启动命令末尾加 `--batch-split`，固定 `PANVK_G2_ALPHA_ONE=1`，正反序切换 `PANVK_G2_BATCH_SPLIT=0/1`。既不传该参数也不传 `--wide-tile` 时仍测透明度开关，提交合并和多附件分块实验均关闭。新目录的 `draw_mode.json` 保存对照和诊断模式，`read` 自动读取，旧结果按当时的环境手动补参数。

单独诊断 DX12 绘制时给脚本加 `--wait-diag`（直接运行客户端时设 `DX_BENCH_WAIT_DIAG=1`）。脚本逐批按序号核对标准错误的 `draw_wait` 与标准输出的 `ns`，`execute_ns + signal_ns` 对应提交，`wait_ns` 对应等待。正式计时关闭诊断。

**离屏绘制多批在途（2.72 §191）。** 在上述 `draw_measure.py` 启动命令末尾加 `--inflight 3`，可与 `--no-timestamps`、`--wait-diag` 合用。直接调用绘制程序用 `--inflight=3`。每个深度 N（1–4）另建目录。测量批数须至少为 N，预热 `max(3, N)` 批。每槽独立渲染，多批输出头带 `inflight=N`，按槽号从 0 起逐行检查 `verified pixels=… hash=… slot=…`，各槽哈希须一致。N 为 1 时沿用旧格式。`read` 自动识别深度，也可加 `--inflight 3` 核对。

预热和测量分别填充、排空。多批时前 N−1 批不等待，`fill_submit` 是这几批录制与提交的总耗时。随后每批提交后等待最早一槽，末批等待全部在途工作，`drain_wait` 仅计末批等待。`steady_mean` 是剔除填充和末批后录制、提交、等待之和的逐批均值，无剩余批次时为 `null`。比较整轮吞吐用包含填充和排空的 `elapsed_mean`。CPU 等待计入发起等待的批次，GPU 时间在槽完成后按原提交序号回填，不能将同一行的两者相加。

**六附件网格绘制（2.72 §195）。** 按本节开头的三条命令依次重新生成 `headers`、Windows x64 和 ARM64 程序，按 §189 同步四个绘制程序及新版 `draw_measure.py`。沿用各自的运行环境和独立结果目录。来宾侧示例为

```sh
python3 -B draw_measure.py wine wine-grid --bin win \
  --prefix "$PWD/proton11/proton runinprefix" --require-vkd3d \
  --targets 6 --grid --wide-tile --inflight 2 --draw over 960 540 3 1 211
```

应用侧改用 `linux-arm64 arm-grid` 和 §189 的 ARM64 加载器前缀。`--targets` 只接受 1（默认）或 6，每槽分别清空并回读各 RGBA8 附件。`--grid` 把每层改为固定 64×36 格，每格两个三角形。`--wide-tile` 仅供脚本做六附件对照，与 `--batch-split` 互斥，固定 `PANVK_G2_ALPHA_ONE=1`、`PANVK_G2_BATCH_SPLIT=0`，正反序切换 `PANVK_G2_WIDE_TILE=0/1`。直接运行绘制程序用 `over 960 540 3 1 211 --targets=6 --grid --inflight=2`，单独设置驱动环境变量。

各槽附件合计须满足 `宽 × 高 × 4 × 附件数 × 在途批数 ≤ 256 MiB`，每批顶点数不超过 16777216。双槽六附件应有 12 行 `verified`，按槽号和附件号排列。同一附件在各槽的哈希须一致，附件之间的参考颜色随编号变化。用 `read` 加 `--targets 6 --grid --wide-tile --inflight 2` 复核模式。Windows x64 经 Wine 和原生 ARM64 的 DX12、Vulkan 均已通过 317×201 双槽六附件逐像素整图检查。

**拆分 DX12 计算提交与等待（2.72 §68）。** 按本节流程重建程序，用新版 `dx.exe`、`dx-arm64` 和 [measure.py](../translation/measure.py) 替换 quick462 中的同名文件，并在旁边放置 [wait_diag.py](../translation/wait_diag.py)。另建目录，§68 中将上述 `q472` 路径统一换成 `q474`。在应用侧运行 `tablet.sh` 前、来宾侧运行 `measure.py wine` 前分别设 `export DX_BENCH_WAIT_DIAG=1`。保留成对的 `.txt` 和 `.log`，在两个结果目录的上级运行 `python3 win/wait_diag.py armab wineab`。也可只传一个目录或一份 DX12 日志。

诊断默认关闭。`DX_BENCH_WAIT_DIAG=1` 不接受 `--inflight`，每批多读一次时钟，在标准错误中分别记录 `ExecuteCommandLists`、`Signal` 和 `SetEventOnCompletion(..., NULL)` 的调用耗时。脚本逐批核对前两项之和与原 `submit`、第三项与原 `wait` 是否吻合，按进程输出。读回校验后另对已完成的围栏预热 16 次、计时 4096 次，`completed_null_mean_us` 只反映无需阻塞的调用成本。

多批在途诊断用 `export DX_BENCH_WAIT_DIAG=2`，必须给 `measure.py` 加 `--inflight N`（直接调用基准程序用 `--inflight=N`，N 为 1–4）。测量阶段每次实际等待前查询一次 `GetCompletedValue`，即使已就绪仍调用原来的阻塞接口。上述 `wait_diag.py` 命令兼容两版日志。新版逐批核对 `query_ns + null_wait_ns` 等于标准输出的 `wait`。`wait_groups` 按无需等待（`no_wait`）、查询时已就绪（`ready`）和尚未就绪（`pending`）分组，末批排空单列为 `final_drain`。`pending` 仅表示查询时围栏未达到目标，后续等待还受调度和唤醒影响，不能当作纯 GPU 时间。

每批 128 次派发。`basic` 每次 1 或 256 个工作组。`shared` 固定 256 个工作组，每组的 64 个线程各写 9 个 32 位字，组内同步后从另一线程写入的行读取 4 个字，见 [tile.inc](../translation/tile.inc)。两种负载都逐字核对 CPU 参考值，再核对输出哈希和同一运行环境中的设备标识（Linux UUID、Windows 或 Wine LUID）。另查每组的 `*.log`、ARM64 的 `sha256.json` 和 DroidDeck 的 `graphics-report.txt`，确认实际 GPU、驱动、转译层版本及桥接路径。

Vulkan 两组均用 1.3 的 synchronization2。窄屏障仅同步计算阶段目标缓冲区的写入与后续读写。宽屏障同步计算、光栅化前和片元着色阶段的全局读写，参照 vkd3d-proton `16ff748` 在非光追图形及计算队列上处理缓冲区 UAV 的路径（`libs/vkd3d/command.c` 第 4596、6319、14259 行）。

- `chain` 连续更新同一范围，每次派发后加屏障。`measure.py --uav` 仍只给这组增加宽屏障对照（`chain-uav`）。
- `split` 写独立范围，仅在批末加一次屏障。重建 Vulkan 基准程序并更新 `measure.py` 后，加 `--split-uav` 可单独对照批末屏障范围（2.72 §182）。Vulkan 的 `split-uav` 与 `split` 仅这道屏障不同，派发次数、写入范围和顺序相同。DX12 仍用 `split`。

两个选项可独立使用或同时加上。默认顺序为窄 Vulkan、DX12、DX12、窄 Vulkan。启用对应的宽屏障对照后，顺序为窄 Vulkan、宽 Vulkan、DX12、DX12、宽 Vulkan、窄 Vulkan。`measure.py read` 按各组的 `*-1-uav.txt` 自动识别宽屏障记录，复算新旧目录均无需补传这两个选项。

每个进程先预热 3 批，默认再测 31 批。默认模式下两种 API 都在命令缓冲内安排 GPU 时间戳读回。摘要以微秒/批给出录制、提交、等待、GPU 和整批墙钟的中位数与 P95。`record_submit` 先逐批相加录制与提交时间，再统计中位数和 P95。CPU 核时、GPU 时间和墙钟有重叠，不能相加。

每批平均 CPU 核时分为全进程 `process_mean`、调用线程 `caller_mean` 和二者之差 `other_threads_mean`。差值涵盖同进程所有其他线程，不含外部服务。任一轮原始核时缺失或为 0 时，对应均值和相关差值为 `null`。若调用线程核时超过进程核时，其他线程核时也记为 `null`。旧日志仍可复算，缺少调用线程数据时无法拆分。

用 `dx_minus_vk` 比较 DX12 和窄 Vulkan，`uav_minus_vk` 比较屏障范围，`dx_minus_uav` 比较 DX12 和宽 Vulkan。后缀 `_median_us` 和 `_p95_us` 分别表示两种路径的中位数之差和 P95 之差。`_process_mean_us`、`_caller_mean_us` 和 `_other_threads_mean_us` 分别给出上述三项 CPU 核时之差。`_run_batch_medians_us` 按正序、逆序分别给出整批墙钟的中位数之差。两条 API 路径及驱动都会影响差值，无法单独归因于转译层，也不能推算游戏帧率。

**多批在途（2.72 §82、§160）。** 重建四个基准程序并更新 `measure.py`。在上述 Wine 会话和应用侧分别直接运行 `measure.py wine` 和 `measure.py linux-arm64`，保留各自的启动参数。后者传入 `--linuxfs` 和 `--driver` 的绝对路径。复测 §160 时，两端各用独立目录跑 `--inflight 1`、`--inflight 2`、`--inflight 3`，均加 `--uav --samples 127 --require-vkd3d`。单独调用基准程序用 `--inflight=N`，N 为 1–4，不能同时用 `--record-only` 或 `DX_BENCH_WAIT_DIAG=1`。

各档均关闭 GPU 时间戳查询，逐批提交并发出围栏信号，达到深度后等待最早一批。预热和测量分别排空。比较 `elapsed_mean`（整轮含末尾排空的平均 µs/批）、正逆序的 `run_elapsed_mean_us` 和 `dx_minus_vk_elapsed_mean_us`。`iteration` 计一次循环，`wait` 可能等的是较早的提交，不能当作当前批次的完成延迟。基准程序控制的是应用允许的在途批数，驱动另有 `PANVK_KBASE_MAX_INFLIGHT` 限制。

**PanVK 短进程等待统计（2.72 §181）。** 使用支持末段输出的 v15 kbase 驱动。在上述 `measure.py linux-arm64` 或 `measure.py wine` 命令中加 `--panvk-stats --require-vkd3d`，另用新目录。脚本为每次探测预建独立的 `.trace`，设置 `PANVK_G2_DIAGNOSTICS=1` 并用 `PANVK_G2_TRACE_FILE` 指向该文件。每份日志须来自单一进程，且恰有一段完整统计（`submitstat final`、`submitstat`、`latstat per_s`）。若已触发 5 秒周期报告，缩短单次探测后重测。保留同名的 `.txt`、`.log` 和 `.trace`，离线运行 `python3 tools/translation/measure.py read "$OUT" --panvk-stats --require-vkd3d`。性能对照另跑不带 `--panvk-stats` 的原命令。

`panvk_stats` 按探测文件名列出从首次提交到销毁最后一个 GPU 队列的统计，含预热和回读。`interval_ns` 为纳秒，`submissions` 和 `signalling` 分别为提交总数和带信号的提交数。各项使用原始次数及各自的平均耗时，次数为零时均值为 `null`。各组可能重叠，不要加总等待或统一除以 127 个计时批次。

- `waits / wait_ms` 为首次检查未就绪、进入等待后成功返回的次数和平均毫秒数。其中软件信号时间戳落在等待区间内的样本数为 `hops`，从发信号到等待线程确认完成的平均耗时为 `hop_us` 微秒。
- `evts / evt_us` 为事件线程回收带有效内核时间戳的 sync file 的样本数，以及从内核发信号到回收的平均微秒数。`pollhits` 统计等待线程自行观察到 sync file 就绪的次数。
- `csfwaits / csfwait_ms` 为等待 CSF 组提交完成而睡眠的次数和平均毫秒数。`inflight_limit` 为驱动的在途上限。

在仓库根目录复算六份原始日志。`measure.py read` 自动识别深度和宽屏障对照。[depth_report.py](../translation/depth_report.py) 按运行环境和工作量比较各档，核对同一 ABI 的设备、构建信息以及跨 ABI 的 vkd3d-proton 提交和输出哈希。仅有深度 1、3 且未加 `--uav` 的 exp529 报告也可单独汇总。不同驱动的报告分开运行。

```sh
dx=tools/work/tg/results547/dx
for name in wine1 wine2 wine3 armnew1 armnew2 armnew3; do
    python3 tools/translation/measure.py read "$dx/out/$name" --require-vkd3d > "$dx/$name-read.json" || exit 1
done
python3 tools/translation/depth_report.py "$dx"/*-read.json > "$dx/comparison.json"
```

在 `dx_minus_vk` 和 `dx_minus_uav` 中，正值表示 DX12 较慢。先看 `forward_us`、`reverse_us`，若 `same_direction=false`，两轮未给出同向差异。录制加提交和等待的中位差不能相加还原整轮均值差。整批差值包含驱动和同步开销，不能据此分离转译成本或推算游戏帧率。

**64 位基址检查（2.72 §32）。** 用 `glslangValidator -V --target-env vulkan1.1 tools/fixtures/shadd_base.comp -o shadd_base.spv` 编译。将生成的 SPIR-V、Android 版 `vulkan_csrun` 和 [shadd_base_check.sh](../device/shadd_base_check.sh) 放在 `quick449.zip` 根目录。普通用户解压到可写、可执行的目录，进入该目录，确认 `vulkan_csrun` 有执行权限。脚本拒绝 root，分别用 5 和 21 各跑 3 次并校验完整输出。

```sh
sh shadd_base_check.sh /绝对路径/Android驱动.so
# 显示 Both outputs match the reference 后，在 quick462 目录用同版 Linux 驱动对照
PAN_G2_BDA_PUSH=5 sh tablet.sh "$DRIVER" result-449-5
PAN_G2_BDA_PUSH=21 sh tablet.sh "$DRIVER" result-449-21
```

**单字运算直接写入目标寄存器（2.72 §43、§44）。** 用 quick462 和同一份 Linux 库（exp458a 起），固定 WLS 阈值 108 MiB。此模式只测 ARM64 的 shared 负载，`WORKLOAD` 留空或设为 `shared`。

```sh
DX_GCM_AB=1 SAMPLES=7 PANVK_G2_WLS_BUDGET_MB=108 sh tablet.sh "$DRIVER" result-mov
python3 measure.py read result-mov
```

quick462 复现历史对照，窄、宽 Vulkan 固定 `PAN_G2_GCM_VN=4`，DX12 依次用 4 和 36，再逆序各跑一次。chain 跑 8 个进程，split 省略宽 Vulkan 跑 6 个，合计 14 个。`read` 自动识别结果目录的 `dx-gcm-ab.json`。核对输出后，用 `dx36_minus_dx4` 查看 DX12 开关差值，用 `dx36_minus_vk` 对照窄 Vulkan。

**WLS 复用对照（2.72 §39）。** 用 quick462 和同一份 Linux 库（exp455b 起）先测 108 MiB，再测默认 0。其余开关保持默认。条件相同时可跳过第一条命令，复用 `result-mov` 中当时默认值 4 的结果作为 108 MiB 组，排除 `d3d12-36`。0 档在模拟的 shared split 中单进程仅大块申请就有 864 MiB。

```sh
WORKLOAD=shared SAMPLES=7 PANVK_G2_WLS_BUDGET_MB=108 sh tablet.sh "$DRIVER" result-wls108
WORKLOAD=shared SAMPLES=7 PANVK_G2_WLS_BUDGET_MB=0 sh tablet.sh "$DRIVER" result-wls0
```

**离线核对命令。** 在 WSL 中按上面的流程构建 ARM64 工具，准备 Linux ARM64 驱动和同架构的两个 vkd3d-proton 库。用 [record.py](../translation/record.py) 在 QEMU 和 fakekbase 下运行，每次指定新结果目录。以下命令录制每次派发 256 个工作组的共享内存负载，省略 `--groups 256` 默认 1 个，去掉 `--shared` 可录制基础负载。

```sh
QEMU=/root/gfxr438/qemu/root/usr/bin/qemu-aarch64 python3 -B tools/translation/record.py \
    /绝对路径/驱动.so 新结果目录 --bin tools/work/tg/dx453 --vkd3d /root/v3/dist \
    --groups 256 --allocations --shared
```

每种模式录制预热 3 批和检查 1 批。比较两份 `record.json` 的 `cases`，核对派发、屏障、`lazywait` 和新增的 `wls_wait` 计数。`--allocations` 使用稀疏核心掩码 `0x4770777`，其余设备属性仍由 fakekbase 模拟。`mem_alloc_bytes` 按请求字节数统计每个进程的 MEM_ALLOC 次数，不能当作实机驻留内存。该工具不提交基准队列，不生成 `measure.py` 的计时结果，计数相同也不能说明等待时间相同。


### DX12 整帧负载：MiniEngine

用于 Android 上 DX12 转译的整帧 A/B（2.72 §210）。文件在 [tools/translation/miniengine](../translation/miniengine/)。

1. 在 Git Bash 运行 `build.sh <空目录>`，得到 `pkg/`。需要 VS 2022 Build Tools 和 Windows SDK。
2. 平板上把 `pkg/` 放成 DroidDeck 来宾 `/tmp/q577/win`，驱动库和 ICD 清单放 `/tmp/q577/lib`（清单名 `new.json`），再放 `wine.sh`、`launch.sh` 和 `Xvfb`。启动路径要用 `/data/user/0/com.droiddeck.launcher/files`，用 `/data/data` 时 proot 找不到 `/usr/bin/env`。
3. 先占用平板，再以 DroidDeck 的 UID 从 `files` 目录运行，例如 `sh linuxfs/tmp/q577/launch.sh 10 8 a-1 b-1:PAN_G2_BDA_PUSH=197 b-2:PAN_G2_BDA_PUSH=197 a-2`。前两个数是计时秒数和预热秒数，其后每项是名字和逗号分隔的环境变量。
4. 用 `python summary.py <结果目录> a-1 a-2 b-1 b-2` 汇总，名字末尾的 `-1`、`-2` 会合并成一档。`raw_png.py` 把最后一帧转成 PNG。

逐 pass 计数器另设 `PANVK_G2_DIAGNOSTICS=1`、`PANVK_G2_PASS_PROF=1` 和预先建好的 `PANVK_G2_TRACE_FILE`，至少跑 9 秒，日志每 5 秒写一次。画面不是逐位确定的，核对正确性用上面的小用例，不比较整帧哈希。
### DroidDeck 里量游戏性能

- **换驱动不用重新导入**：把 Linux 版的 `.so` 和一个 `icd.json` 放进会话的 `linuxfs/tmp/exp/`，在 `droiddeck-env` 里写 `DD_VK_DRIVER=<icd.json 的路径>`，重启会话生效。量完删掉这一行和目录。
- **抬内存频率**：root 跑 [memclk.sh](../device/memclk.sh) `[DDR] [L3]`，会话在时不让 DDR 和 L3 降频，会话结束或 `memclk.sh stop` 后还原。`gpufreq_top` 显示的 238 MHz 只是标称值，不用管。
- **帧率只看上屏时刻**。用 `dumpsys SurfaceFlinger --latency` 取 `droiddeck_wayland_game` 那一层的实际上屏时间。旧流程每 2.6 秒取一次、只用前 2 秒的历史，改变轮询频率可能影响停顿。下面的同进程对照连续取历史，去重并检查重叠。两档保持同一采样频率，记录 `scaling_max_freq` 和温度，避免把系统限频当成驱动差异。
- **谁在等 GPU**：ftrace 开 `dma_fence_init` 和 `dma_fence_signaled`，时钟选 `mono`，和上屏时刻对起来看。游戏的作业按时完成、合成器的却要等几十毫秒，就是组优先级的问题（2.72 §14）。
- **一帧卡在 CPU 还是 GPU**（2.72 §212）。三项读数一起看：(1) 每帧 GPU 活跃周期除以 GPU 频率，得到 GPU 忙的时间，与帧间隔比较；(2) 锁住 GPU 频率再比帧率，频率变了而帧率不变，说明 GPU 不是限制；(3) ftrace 用独立 tracefs 实例，记录 `dma_fence_init`、`dma_fence_signaled` 和目标线程的 `sched_switch`，统计提交到 GPU 完成、GPU 完成到下一次提交各占多久，以及每帧内游戏线程运行的时间。三项读数要用同一段游戏画面。
- **逐 pass 时间**：`PANVK_G2_DIAGNOSTICS=1`、`PANVK_G2_PASS_PROF=1`、`PANVK_G2_TRACE_FILE=<文件>`，用 `pprofcs.py` 汇总。它要多花时间，量帧率时关掉。
- **逐 pass 计数器**：`counter_timeline <微秒> <毫秒> > out.bin`（[源码](../counter_timeline.c)，不用 root）和逐 pass 日志同时采，`python tools/analysis/cnttl.py out.bin <日志>` 对齐两个时钟，列出每个 pass 的读写量和核心占用。日志里计算 pass 可能只有一半的帧，按次数归一。 [cntpasses.py](../analysis/cntpasses.py) 参数相同，按每 100 个核心周期列出各 pass 的发射、等待、占用、纹理和访存计数，用来判断 pass 卡在哪里（2.72 §210）。采样时长一次不超过约 300 ms，`setup: Out of memory` 时缩短重试。
- **提前结束采样（2.72 §152）**。用应用 UID 在同一个 shell 中执行 `counter_timeline 1000 60000 >perf.bin 2>perf.log &`，随即用 `sampler=$!` 保存进程号。示例每 1 ms 采一次，最长约 60 秒，按工作量调整总时长以覆盖整轮。若要提前结束，在最后一个计时窗口后留出至少一个采样周期，再执行 `kill -TERM "$sampler"` 和 `wait "$sampler"`。新版采样器收到 SIGTERM 或 SIGINT 后会把已完成的样本写入标准输出，SIGKILL 无法导出。等进程退出后再解析。零样本或写出失败会返回非零。另查 `perf.log` 的 `lost` 是否为 0，并确认首尾样本覆盖所比较的窗口。
- **单个计算着色器计时**：`sh tools/csbench-build.sh` 编出 `vulkan_csbench`，用 **Android 版**的库，锁 GPU 频率，和原厂或另一个开关比。`CSB_CACHE=<目录>` 把每个着色器的 pipeline cache 写成 `<目录>/<名字>.cache`，再用 `python tools/analysis/mbs.py <文件>` 反汇编，可以逐条和原厂比较。要读上一次结果的着色器（前缀和、剔除、散布）用造的输入会跑死，不要放进去。
- **原子和子组的正确性**：`tools/shaders/atomic_slots.comp` 加 `tools/analysis/atomic_slots.py`，`tools/shaders/subgroup.comp`，都用 `vulkan_csrun` 跑，和原厂比。

### 同进程对照间接计算任务

exp470a 起，预建应用可读写的 `$LIVE`（64 个 int32 全填 −1）。备份游戏配置，Steam READY 后以应用 UID 在 `game-environment.json` 设置 `PANVK_G2_LIVE` 指向该文件，保持 `droiddeck-env` 不变。若测槽 8，启动游戏前还须在同一配置中设 `PANVK_G2_IDVS_EARLY=0`，默认自动模式会忽略槽 8。启动游戏后核对映射的驱动和 live 文件，固定镜头，保持系统调频，关闭补帧、抓帧层和诊断。

DroidDeck 0.9.0 中，Tiny Glade Demo 的“请检查显卡驱动程序”对应日志中的 `PrimaryUnsupported`。要免去每次确认，在“游戏环境”选 **Tiny Glade Demo（2932580）**，在“自定义变量”添加小写的 `force_vk_vendor`，值为十进制 `4098`，保存并重开会话。不要写入共享环境。PanVK 仍在 Mali 上运行，向该游戏报告 AMD 厂商号，可能影响按厂商选择的代码路径。删除该变量并重开会话即可还原。核对日志中有 `Attempting to create supported Vulkan device`，没有 `Running GPU selection screen`。测试对照组应使用相同的厂商号并注明（2.72 §75）。

使用原始 ARM 厂商号时，在 3408×2272 横屏、未滚动时点左侧蓝条（1432, 2084）“忽略并启动游戏”继续。`dev.skip_splash` 和 `dev.skip_welcome` 单独启用均未跳过提示。

1. 新建结果目录 `$RUN`。以 shell 用户从 `dumpsys SurfaceFlinger --list` 取带编号的完整图层名，运行 [`sh live_present.sh "$RUN/win" "$LAYER"`](../device/live_present.sh)，由脚本创建 `win`。脚本等到至少有一条有效上屏时间戳才写出 `0.sf`，每隔 0.1 秒重试，最多重试 24 次。超时或后续记录为空时立即退出。若图层已更换，重新取名并换新目录采样。
2. `0.sf` 出现后立即并行以应用 UID 运行 [`python3 live_frames.py sample "$RUN" "$LIVE" "$PID" "$COUNTER"`](../analysis/live_frames.py)。`$COUNTER` 指向 `counter_timeline`。默认切换槽 6 的间接计算任务，exp475a 起加 `--slot 7` 改测跳过零实例间接绘制。exp478a 起加 `--slot 8` 对照 varying 着色时机（0 为 Deferred，1 为 Early）。每次开始录制命令缓冲时读取一次，两档均按 Deferred 跟踪依赖。其余槽保持默认。所选槽按 `01101001` 切换，每段过渡 0.45 秒、计时 2 秒，结束恢复原值。`slot.json` 记录槽号，旧目录默认为 6。若两用户目录分开，汇总前将上屏记录放到 `$RUN/win`。
3. 两端采完后在平板或电脑运行 `python3 live_frames.py read "$RUN" --fixed-view`。除上屏历史重叠、顺序和计数器覆盖外，固定视角还按段检查每次上屏的计算和片元作业数。任一项的八段中位数至少为 1 且有段偏离该值超过 20%，整轮拒绝，防止把合成器刷新当成游戏帧。移动视角时省略此参数。按窗口内完整上屏间隔归一，分别取每档四段的中位数。测槽 8 时核对位置与 varying 的 warp 数、等待位置着色的周期、可见 DVS 图元数、DVS warp 数和指令缓存供给不足的周期，同时比较 tiler 活跃周期和外存读写量（2.72 §74）。正常退出后还原临时库和游戏配置。

**只读采样频率。** 在 `sample` 或 `steady` 命令末尾加 `--devfreq`，采样器在计时窗口内约每 100 ms 读取一次 `/sys/class/devfreq/` 下 `gpufreq_core`、`gpufreq_top` 和 `ddr_devfreq` 的 `cur_freq`，写入 `$RUN/devfreq.json`，不改调频设置。`read` 自动读取此文件，只统计各窗口第一次和最后一次实际上屏之间的记录。`runs[].devfreq_hz_counts` 按频率（Hz）列出采样次数，不可读的域留空。瞬时读数不能证明整个窗口持续运行在该频率。

**检查刷新率（2.72 §76）。** 验证 60 fps 时用 `python3 live_frames.py read "$RUN" --fixed-view --target-fps 60 >summary.json`。工具逐份读取 `win/*.sf` 首行的刷新周期，允许整纳秒取整误差。其余检查通过后，若任一份低于 60 Hz，仍写出完整摘要，再以状态码 1 退出。`refresh.min_hz` 给出最低刷新率，`period_ns_counts` 按周期统计份数，`below_target` 列出不达标的文件。省略 `--target-fps` 时不输出 `refresh`。通过此检查只说明采样时报告的刷新率足够，还须核对各段实际上屏间隔及长帧。比较两档性能时也要核对刷新率是否中途切换。

`refresh.cadence` 按 `mode` 汇总各计时窗口内部相邻两次上屏的间隔，排除过渡段，不跨窗口计算。每档 `fps` 为总间隔数除以这些间隔的总时长（秒），同时报告超过 20 ms 的比例 `over20_pct`、P99 `p99_ms` 和最大间隔 `max_ms`。仅当所有上屏记录报告同一刷新周期时，才输出 `refresh_intervals`，把每个间隔四舍五入到最近的整数个刷新周期后计数。

指定 `--target-fps` 还会按 `mode` 输出 `refresh.layer_timing`（2.72 §118）。[AOSP FrameTracker](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/main/services/surfaceflinger/FrameTracker.cpp#169) 的第二、三列分别为实际上屏和图层就绪时间，后者不能代表游戏渲染结束。只配对同窗相邻上屏记录，两端就绪时间须有效且递增，缺失或冲突时不跨行补对。`ready_pairs` 为有效对数，`present_over20`、`present_over20_with_ready`、`both_over20` 分别统计上屏间隔超过 20 ms、其中可配对、其中就绪间隔也超过 20 ms 的数量。

`ready_to_present_ms` 是就绪到上屏的延时中位数，`long_gap_delay_change_ms` 是各可配对长间隔后帧延时减前帧延时的中位数，无数据时为 `null`。`gpu_cycles_per_present` 和 `gpu_cycles_per_second` 用整机 GPU 活跃周期总量分别除以窗内上屏间隔总数、各窗上屏跨度之和（秒）。`gpu_cycles_per_second_at_target` 用每次上屏周期数乘目标帧率，估算工作量不变时的需求。

指定 `--target-fps` 时，`refresh.longest_intervals` 与 `runs` 逐项对应，给出各窗最长上屏间隔的 `start_ns`、`end_ns`、`duration_ms` 和 `samples`。以采样中点严格落在间隔内为准，累加 `gpu_cycles`、`compute_jobs` 和 `fragment_jobs`，包括后台 GPU 工作。无采样时这三项为 `null`。遇长空档可对照 Wayland 图层显隐和缓冲尺寸、格式。去掉 `--fixed-view` 重算仅供诊断，不能计入通过固定视角检查的轮次（2.72 §113）。

### 固定编译参数跨进程对照

每档重启游戏，核对渲染进程的驱动映射和环境变量。保持画质和镜头一致，每轮新建 `$RUN`，无需 `PANVK_G2_LIVE`。按上节以 shell 用户运行 `sh live_present.sh "$RUN/win" "$LAYER"`。出现 `0.sf` 后立即以应用 UID 并行运行 `python3 live_frames.py steady "$RUN" "$PID" "$COUNTER"`。需要对照 GPU 和内存频率时在命令末尾加 `--devfreq`。采样器核对进程启动时间，八段均保持同一配置。

两种采样方式默认都汇总每帧 `GPU_ITER_ACTIVE`（`gpu_iter_active_per_frame`）、短读取次数（`ls_read_short_per_frame`），以及 LSC 读取、外存读取和写入的传输计数（`lsc_read_beats_per_frame`、`lsc_external_read_beats_per_frame`、`lsc_write_beats_per_frame`）。还会统计每帧计算 warp（`compute_warps_per_frame`）、纹理输入（`tex_input_flits_per_frame`）、纹理获取停顿（`tex_tfch_stalled_per_frame`）和 L2 外存读地址通道停顿（`l2_ar_stalled_per_frame`）。这些字段可从旧记录复算，无需开启频率采样。

两端结束后将上屏记录放到该轮的 `$RUN/win`，运行 `python3 live_frames.py read "$RUN" --fixed-view --target-fps 60 >"$RUN/summary.json"`。`medians[0]` 汇总八段。每三角形的位置等待须先在 `runs` 各段计算 `position_wait_per_frame / triangles_per_present`，再取中位数。三角形数为零时该指标无定义。

核对片元工作量时看每次上屏的片元 warp 数（`fragment_warps_per_frame`）、光栅化及早期深度或模板测试剔除的四像素组数（`raster_quads_per_frame`、`early_zs_killed_quads_per_frame`）、插值等待周期（`vary_stalled_per_frame`）和 32 位、16 位插值槽数（`vary_slots_32_per_frame`、`vary_slots_16_per_frame`）。在 `runs` 各段计算 `fragment_per_frame / fragment_warps_per_frame`，再取中位数（2.72 §83）。分母为零时该段比值无定义。这个比值用于按工作量比较片元活跃周期，无法给出单个 warp 的执行时间。

保留 `perf.bin` 和配套记录的旧目录可直接用 `python3 live_frames.py read "$RUN"` 离线复算。`runs` 给出每段的部分覆盖四像素组占比 `partial_quads_pct` 和每千个核心活跃周期的插值等待计数 `vary_per_kcycle`。`counter_ratios` 按 `mode` 汇总，先合计各段原始计数，再分别以光栅化四像素组总数和核心活跃周期总数为分母。早期深度与模板剔除率 `early_kill_per_raster_pct` 以光栅化四像素组数为分母，晚期剔除率 `late_kill_per_test_pct` 以晚期测试次数为分母，两项不能相加。分母为零时对应值为 `null`。

`--fixed-view` 只检查单轮内的作业数稳定性。跨轮还要核对 `triangles_per_present`、`visible_primitives_per_present`、计算和片元作业数、片元 warp 数以及 `refresh.period_ns_counts`。昼夜、几何或片元负载明显不同，或中途切换刷新率时，不宜直接比较帧率。

### 同一场景保留连续帧

先留一段无抓帧层的上屏间隔，记录驱动版本、开关、画质和视角。用下面的短窗口定位热点。需要离线查 Vulkan 调用、着色器或资源时，再给诊断会话加 GFXReconstruct。两种采集都增加开销，不能拿它们的帧率当性能成绩。保持系统调频，不运行调频脚本。

1. **驱动窗口。** 在应用能写的目录准备一个新的空日志，指定 `PANVK_G2_TRACE_FILE` 和同目录的 `PANVK_G2_LIVE`（驱动可创建）。启动时设 `PANVK_G2_DIAGNOSTICS=1`、`PANVK_G2_PASS_PROF=2`、`PANVK_G2_TRACE_WINDOW=1`。若需逐绘制统计通过测试的样本，将 `PANVK_G2_PASS_PROF` 改为 4，保持 `PANVK_G2_FS_PROFILE=0`，使用短窗口（2.72 §95）。要分析计算依赖需启用 `VT_TRACK` 的跟踪功能。确认 PID 对应实际加载该库的进程。示例中的路径用 Android 端看到的绝对路径。先把仓库内的 `tools/analysis/frame_capture.py` 原样放进 Resilio 的 `drv/`，工具会核对平板端脚本 SHA256。

   ```sh
   python tools/analysis/frame_capture.py take tools/work/snapshot --serial "$SERIAL" \
       --pid "$GAME_PID" --live "$EXP/live" --trace "$EXP/events" --ms 480 \
       --label "build,scene,options" --screenshot
   # 需要原始数据时复用同一段，整包经 Resilio 返回
   python tools/analysis/frame_capture.py report tools/work/snapshot --serial "$SERIAL" --archive
   ```

   [frame_capture.py](../analysis/frame_capture.py) 适用于本项目已具备切换 UID 能力的 adbd。只在应用 UID 下写槽 5、运行 `counter_timeline` 和 DroidDeck 的 glibc Python，采样后恢复原槽值。可选截图由 shell UID 在采样后写入 Resilio 的 `shots/`。文件走 Resilio，ADB 只发命令和读取元数据、摘要。平板解析时只依赖 Python 标准库，电脑保存 `meta.json` 和 `summary.json`。摘要包括各阶段时间中位数、计算着色器按区间平均的前八名、计数器总量和缺失检查。按 `top_compute_mean_ms` 查看着色器时间戳跨度的并集，按 `top_solo_mean_ms` 查看只有一次计算派发且没有其他已记录作业重叠的时长。后者先在整个窗口排除重叠，再按主机区间和着色器归类，连同一着色器的并行派发也排除。两者都可能包含等待。若有记录缺失，独占时长可能偏高。计数器总量覆盖整个采样窗口，不能直接除以完整区间数。

   `stalls_by_sample_activity` 按计算、片元、tiler 活跃计数中哪些非零，把每个样本只归入一种组合，汇总样本数和 TEX、LSC 等待事件。三项都为零时归入 `none`。样本可能覆盖作业交叠或切换，不能把等待归给单个作业。

   `top_compute_details` 列出计算跨度前 8 名。每个着色器的 `shapes` 按派发次数保留最常见的 3 种组合，包括组内尺寸 `local`、从寄存器读回的工作组数 `grid`、是否间接派发和是否预编译。用 `shape_variants` 查看组合总数。按相邻 present 区间统计该着色器跨度并集的中位数、P95 和最大值。区间缺少任一计算时间戳时从时长统计中排除，记录完整但未派发该着色器时计 0。先核对 `timed_intervals` 和 `excluded_intervals`。P95 取升序第 ⌈0.95 × N⌉ 项，有效区间少于 20 个时等于最大值。

   仅当完整区间内出现 `wls_wait` 事件时，板端和离线摘要才含 `wls_waits`。`intervals` 是含事件的区间数，`count` 是事件总数，`max_per_interval` 是单区间最多次数，`max_active_bytes` 是触发时累计 WLS 申请字节数的最大值。不能据此推算等待时长或常驻内存。

   `profile` 中的计数器统计把计算、片元、tiling 的时间戳覆盖情况与同一时刻的硬件活动计数对照。要求 1 GHz 时间戳，计算和至少一项图形活动的相关系数都达到 0.7。缺记录或时钟不匹配时查看 `skipped`。每个计数器样本两端各留 25 微秒，所有与这段时间重叠的作业都必须完整覆盖它。`solo_compute` 只收期间恰有一次计算派发、没有其他已记录作业的样本。`ext_GBps` 按每个外存读写 beat 32 字节估算，包含其他 GPU 活动。

   `profile.fragment_groups` 还要求片元活动相关系数达到 0.7。只收同一完整 present 区间内的片元作业，排除计算或 tiler 重叠。每个样本只计一次。按同时活跃的作业组合汇总，每项含区间内从 1 开始的作业序号 `position`、绘制数 `draws` 和片元程序哈希集合 `shaders`。旧日志没有片元标识时 `shaders` 为 `null`。新日志中，某个作业的片元记录数和绘制数对不上时，排除涉及该作业的样本。用 `job_slots[position-1]` 到 `frames.json` 的 `fragment_draws` 查对应槽内各次绘制的顶点和片元哈希、片元字节数、寄存器档、TLS、静态指令数及纹理操作数。程序列表只能缩小排查范围，无法把组内等待分摊到单个着色器。

   两类统计各按累计采样时长最多列出 8 项，每项至少 8 个样本且核心活跃计数非零。`ms` 是采样时长，`lsc_per_kcycle` 和 `tex_per_kcycle` 分别是每千个 EXEC_CORE_ACTIVE 周期的 EXEC_MSG_STALLED_LSC 和 EXEC_MSG_STALLED_TEX 计数，不能当百分比。主机用 `python tools/analysis/frame_capture.py read events.log --counters counters.bin` 复查，两个文件均可用 gzip 压缩。

   `profile.fragment_groups` 的以下指标先合计组内有效样本的计数，再求比值（2.72 §174）。三个百分比的分母为零时返回 `null`。光栅化四像素组（quad）和晚期深度模板测试的计数单位不同，不能把这些比例相加或当作着色器的片元丢弃率。

   | 字段 | 统计口径 |
   | --- | --- |
   | `vary_per_kcycle` | 每千个 `EXEC_CORE_ACTIVE` 周期的 `EXEC_MSG_STALLED_VARY` 计数 |
   | `raster_quads` | 光栅化 quad 总数 `FRAG_QUADS_RAST` |
   | `partial_quads_pct` | 部分覆盖的 quad 占比，`FRAG_PARTIAL_QUADS_RAST / FRAG_QUADS_RAST` |
   | `early_kill_per_raster_pct` | 早期剔除的 quad 占比，`FRAG_QUADS_EZS_KILL / FRAG_QUADS_RAST` |
   | `late_kill_per_test_pct` | 晚期测试的剔除比例，`FRAG_LZS_KILL / FRAG_LZS_TEST` |

   `profile.fragment_passes`（2.72 §206）跨作业位置，按附件布局 `layout`、片元程序哈希集合 `shaders` 和查询状态 `queries` 合并，按单个片元作业独占 GPU 的累计时长列出前 12 组。每个作业中，所有绘制的 `sample_id` 均非零为 `all`，均有标记且全为 0 为 `none`，均无标记为 `untagged`，其余为 `mixed`。查询会改变绘制状态，开关两档的时长要分开比较。独占时段排除与其他已记录作业重叠的部分，仍可能含等待，不能当作可节省时间。`mean_ms` 用累计独占时长除以全部完整 present 区间数，`ms_per_job` 则除以该组全部命中作业数 `jobs`。`intervals` 仅表示命中过该组的区间数。

   `isolated` 还要求计数器对齐通过、片元活动相关系数至少为 0.7，样本两端各扩 25 微秒后仍只由一个片元作业完整覆盖，且硬件片元活动非零、计算和 tiler 活动均为零。同组至少 8 个合格样本才列出采样时长 `ms`、光栅化 quad、早期剔除、晚期测试及剔除计数。Android 实测 16 个完整窗口，平板汇总与主机复算一致。

   平板摘要和上述 `read --counters` 还提供 `profile.exclusive_fragment_groups`（2.72 §170）。它沿用 `fragment_groups` 的分组方式，按 GPU 时间戳统计只有该组片元作业活跃的时段，排除与计算、tiler、其他 present 区间或无法归组的作业重叠的部分。按累计时长保留前 8 组，时长可能含等待。`intervals` 是该组出现独占时段的完整 present 区间数，`mean_ms` 用累计时长除以**全部完整区间数**，未出现该组的区间也计入分母。此项不要求 1 GHz，计数器对齐失败导致的 `skipped` 不影响它。若任一完整区间的 `missing_gpu` 非零，或整份日志没有符合条件的时段，则省略此项。

   `PANVK_G2_PASS_PROF=4` 时，`frames.json` 的每条 `fragment_draws` 记录增加 `sample_id` 和 `passed_samples`，前者对应日志中的 `sample=` 和 `coverage` 编号。编号 0 表示未分配计数器。未分配、缺少回读或片元起止时间戳无效时，`passed_samples` 为 `null`。只有 `passed_samples=0` 才表示实测零个通过样本。编号按录制分配，重复提交同一命令缓冲会累加到同一计数器。

   `summary.json` 的 `fragment_coverage` 排除绘制数不匹配的区间，按作业序号和片元哈希列出平均通过样本最多的 16 组。先核对 `measured_draws`、`unavailable_draws`、`missing_draws`、`untagged_draws`。某组在一个区间内缺任一绘制的计数，就对该组排除整个区间，未出现该组的完整区间计零。查看每组的 `measured_intervals` 和 `mean_passed_samples`。该诊断会改变绘制状态，不能用于测帧率或按样本比例分配 GPU 耗时。

   在装有 `libxxhash.so.0` 的 WSL 中，从仓库根目录执行 `python3 tools/analysis/frame_programs.py tools/work/tg/night491/raw/frames.json "$(cat tools/work/tg/exp491a.dir)/batch"`，缓存目录中每个 `.bin` 对应一条以文件名标识的顶点和片元配对管线（2.72 §96）。[脚本](../analysis/frame_programs.py)把按顶点哈希找到的候选与按片元哈希及机器码长度找到的候选取交集，无片元程序时仅匹配顶点哈希，不依赖绘制顺序，结果可能不唯一。

   保留平板上的原始 trace 和 `meta.json` 所列的计数器文件。断线后用 `report` 重新解析同一段，工具按已记录的起止字节读取，允许日志继续增长。加 `--archive` 才将压缩包写入 `shots/`，取回后比对 `archive_sha256`。包内含逐帧的 `frames.json`、`events.log`、`counters.bin`、摘要和元数据。可用 `python tools/analysis/frame_capture.py read events.log` 离线查看。确认不再复用之后可清理对应的临时计数器和压缩包。

   分组范围是相邻的主机 present，异步录制可能跨提交。只统计有两端边界的区间，先查摘要的 `missing_gpu`、`missing_deps`、`draw_mismatches` 和计数器丢样。时长按 GPU 时间戳频率换算，同组取区间并集。`compute_by_hash_ms` 是各着色器的独立跨度，彼此可重叠。解压原始文件可继续用 `cnttl.py`、`pprofcs.py` 等工具。单进程单设备一份日志，避免环形槽复用和多进程时间戳混淆。

2. **Vulkan 连续帧。** 在有驱动 sysroot 的 WSL 中分别运行 `sh tools/gfxr/build.sh layer` 和 `sh tools/gfxr/build.sh host`。固定 [GFXReconstruct SDK 1.4.370.0](https://github.com/LunarG/gfxreconstruct/tree/vulkan-sdk-1.4.370.0)。将 `~/gfxr438/build/layer/` 中的 ARM64 glibc 层 `libVkLayer_gfxreconstruct.so` 和 `VkLayer_gfxreconstruct.json` 一起通过 Resilio 送到应用可读目录。以下变量只加到临时诊断环境，路径替换成进程可见的绝对路径。

   ```ini
   VK_ADD_LAYER_PATH=/path/to/gfxr
   VK_LOADER_LAYERS_ENABLE=VK_LAYER_LUNARG_gfxreconstruct
   GFXRECON_CAPTURE_PROCESS_NAME=<目标进程名>
   GFXRECON_CAPTURE_FRAMES=1600-1602
   GFXRECON_CAPTURE_FILE=/path/to/sample.gfxr
   GFXRECON_CAPTURE_COMPRESSION_TYPE=LZ4
   GFXRECON_MEMORY_TRACKING_MODE=unassisted
   GFXRECON_LOG_FILE=/path/to/gfxr.log
   ```

   从 1 开始选取进入目标场景后的 2–3 帧。Wine 下核对进程的 argv[0]，本版按正斜杠取末段，再截到首个空格。先从进程映射确认抓帧层和驱动。不要让短窗口与初始快照写盘重叠。文件关闭后先执行 `python tools/analysis/gfxr_index.py sample.gfxr` 核对块边界、状态快照和各帧调用数，通常先在平板运行索引。需要完整参数时才通过 Resilio 传回原件并比对 SHA256。完整文件可用 `~/gfxr438/build-host/tools/info/gfxrecon-info` 和同目录树的 `convert/gfxrecon-convert --format jsonl` 解码。索引只读头部，不能证明资源正确或可以重放。检查抓帧层日志，尤其留意设备地址捕获与重放能力。结束后恢复启动环境。包含游戏资源的原始捕获、截图和私有配置不入库。

   **只取初始快照（2.72 §59）。** 用 [gfxr_snapshot.py](../analysis/gfxr_snapshot.py) 按捕获中的资源 ID 取首个完整状态快照的缓冲区和颜色图 mip 0，不需重放。下例仅适用于该捕获，`snapshot` 必须是新目录。LZ4 压缩文件需要 `liblz4.so.1`。平板可先只回传含大小和 SHA256 的 JSON，原始数据保留在本地。快照不含后续派发前发生的写入。

   ```sh
   python3 gfxr_snapshot.py tg-439b-1600-1602.gfxr snapshot \
     --buffers 273 13184 13185 13186 --images 514 13098 13164 13169 13182 13190 > hash.json
   ```

   首次离屏回放可在 WSL 中指定软件渲染器，避免占用平板。例子适用于该主机的 Mesa 安装，输出目录预先建好。

   ```sh
   VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json LP_NUM_THREADS=3 \
       ~/gfxr438/build-host/tools/replay/gfxrecon-replay --remove-unsupported \
       --swapchain offscreen --memory-translation rebind --screenshot-all \
       --screenshot-format png --screenshot-dir "$OUT" "$CAPTURE"
   ```

   看日志中是否出现 `FATAL`，核对完成的帧数与截图，工具报错也可能退出码为 0。兼容模式会移除不支持的扩展、重绑内存，可能重映射地址。可用于逐帧检查调用和画面，不能代替 Mali 上的正确性和性能验收。

   **平板无窗口回放。** 在 WSL 仓库根目录用 `sh tools/gfxr/build.sh replay` 交叉构建 ARM64 glibc 版。经 Resilio 同步 `~/gfxr438/build-replay/stage/bin/gfxrecon-replay`，核对 SHA256 后放入应用可执行目录。停用抓帧层，以普通 DroidDeck 应用 UID 在该目录运行。`FS` 指向 linuxfs，`ICD` 和 `CAPTURE` 分别指向应用可读的驱动清单和捕获文件，均用绝对路径。

   ```sh
   VK_DRIVER_FILES="$ICD" "$FS/usr/lib/ld-linux-aarch64.so.1" \
     --library-path "$FS/usr/lib/aarch64-linux-gnu" "$PWD/gfxrecon-replay" \
     --swapchain offscreen --memory-translation rebind --omit-pipeline-cache-data "$CAPTURE"
   ```

   实测已回放 3 帧。这份捕获必须用 `rebind` 重绑内存。核对日志中的完成帧数和错误，工具报告的 FPS 不能当作游戏帧率。

   **分开统计帧与恢复工作（2.72 §203）。** 只循环一个以 present 结尾的帧。先启动 `counter_timeline`，用 650 µs 采样，确保覆盖整个回放。以上命令前加 `G2_REPLAY_TIMING=1`，在捕获文件名之前加 `--loop-frame 2 --loop-count 12`，保存标准输出和错误到 `replay.log`。使用项目构建的回放器，计时模式在呈现和状态恢复各自等到设备空闲后记录单调原始时钟，加 2 ms 空档。首轮包含初始化，末轮不恢复，因此得到 11 个帧区间和 11 个恢复区间。两类区间都不能用来推算实机 FPS。

   ```sh
   python3 tools/analysis/gfxr_loop.py replay.log counters.bin --loops 12 > split.json
   ```

   平板解析时把 `gfxr_loop.py` 和 `fsrun_summary.py` 放在一起。核对采样器零丢样、日志无设备丢失，并与原场景的计算作业、三角形、warp 数交叉检查。仅对照 `frame`，`restore` 为回放器额外工作。不要用循环通知间隔代替帧边界。

   **从捕获单独重放计算派发（2.72 §55）。** 先查调用索引，再向 GFXReconstruct 指定提交、命令缓冲和派发。下面仅适用于 `tg-439b-1600-1602.gfxr` 首帧的 `_gi_eval_screen_radiance`。将 `CAPTURE` 指向原捕获，在 WSL 空目录运行。

   ```sh
   mkdir dr
   cat >run.json <<'EOF'
   {"SchemaVersion":"1.0","DumpingOptions":{"DumpBeforeCommand":true,"DumpAllDescriptors":true,"DumpRawImages":true},"QueueSubmits":[{"Index":197402,"CommandBuffers":[{"Index":192919,"Dispatch":[196843]}]}]}
   EOF
   VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json LP_NUM_THREADS=3 \
     ~/gfxr438/build-host/tools/replay/gfxrecon-replay --remove-unsupported \
     --swapchain offscreen --memory-translation rebind --dump-resources run.json \
     --dump-resources-dir "$PWD/dr" "$CAPTURE"
   ```

   用 [gfxr_fsrun.py](../analysis/gfxr_fsrun.py) 从 `dr/*_dr.json` 生成独立的输入目录。脚本支持二维直接派发、已解析工作组数的间接派发、UBO、SSBO、只读取 mip 0 的二维采样图和独立存储图。默认按解析出的网格直接派发。采样图和 UBO 取派发前的 `file`，UBO 已经切片。每张存储图从 `beforeFile` 初始化，第一张的派发后内容保存为 `reference.bin`，其余按集合与绑定编号保存为 `reference-s<S>b<N>.bin`。另行核对 SPIR-V 的视图映射、常量和设备地址，脚本不会重建它们。不能用帧初快照直接替代派发前输入。

   将 `REPO`、`FSRUN`、`SPV` 分别设为仓库、主机 [vulkan_fsrun](../vulkan_fsrun.c) 和原始模块的绝对路径。示例的 `FSRUN_GROUPS` 为 80×46，输出为 1920×368。`FSRUN_TEX_SIZE_s<S>b<N>` 和 `FSRUN_TEX_FILE_s<S>b<N>` 指定单张图的尺寸和紧排 mip 0 原始数据。按捕获启用 `robustBufferAccess`，独立的 `FSRUN_ROBUST_IMAGE` 默认关闭。

   `FSRUN_ROBUST_IMAGE=1` 要求 Vulkan 1.3 和 `robustImageAccess`。此时回放工具还会根据片元或计算主模块的 `OpCapability` 声明，按需请求 `runtimeDescriptorArray` 和 `shaderDemoteToHelperInvocation`。不扫描另传的顶点模块（2.72 §166）。

   ```sh
   python3 "$REPO/tools/analysis/gfxr_fsrun.py" dr/*_dr.json 196843 case
   cd case
   . ./env.sh
   export FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=0 MESA_SHADER_CACHE_DISABLE=true
   FSRUN_DUMP=actual "$FSRUN" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so "$SPV" "$TARGET_W" "$TARGET_H" 1
   cmp actual reference.bin
   ```

   多张存储图可以分别指定尺寸和回读目标。例如改用同一提交的派发 `196863` 和对应的 `_gi_blur_screen_radiance` 模块，重新导出到空目录并按上面的步骤生成输入。此时默认回读 `s0b14`（1920×368），再在同一输入目录运行下面的命令核对 `s0b15`（640×368）。它是只读的存储图，数据应保持原样。切换目标不改变派发网格。

   ```sh
   FSRUN_OUTPUT=s0b15 FSRUN_DUMP=second "$FSRUN" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so "$SPV" "$TARGET_W" "$TARGET_H" 1
   cmp second reference-s0b15.bin
   ```

   **GI 重投影（2.72 §168）。** 在新目录沿用 `post439b` 首帧的提交 197402 和命令缓冲 192919，将 `run.json` 的派发改为 196853，重新导出到空的 `dr`。设 `SPV` 为该派发的原始模块，`DRIVER` 为 llvmpipe 或待测驱动的绝对路径。每个对照档使用不同的 `tag`。

   ```sh
   python3 "$REPO/tools/analysis/gfxr_fsrun.py" dr/*_dr.json 196853 case
   cp "$SPV" case/reproject.spv
   python3 "$REPO/tools/fixtures/fsrun_reproject.py" case isolated
   cd isolated
   spirv-val variant.spv
   . ./env.sh
   FSRUN_OUTPUT=s0b15 FSRUN_DUMP="$tag-15.bin" "$FSRUN" "$DRIVER" variant.spv 1920 368 1
   FSRUN_OUTPUT=s0b16 FSRUN_DUMP="$tag-16.bin" "$FSRUN" "$DRIVER" variant.spv 640 368 1
   ```

   [生成脚本](../fixtures/fsrun_reproject.py) 保留 `allow_non_determinism=1`，仅将两处邻居读取改到派发前原图的独立副本，避免与原地写入竞争。`env.sh` 已设 `FSRUN_NEAREST_s0b2=1 FSRUN_ROBUST=1 FSRUN_ROBUST_IMAGE=1`。用 `cmp` 分别核对同一驱动开关前后的两份输出。原始派发存在读写竞争，不能以其回读作为逐字节参考，也不能用变体耗时推算原帧性能。

   **独立回放全屏绘制（2.72 §110）。** 先确认原绘制是单实例、无索引、完整覆盖目标的三角形，不依赖顶点资源、插值输入、混合或深度测试，只写一个颜色目标。核对采样器、视图、常量和 SPIR-V，导出文件无法证明这些条件。以下沿用 §55 的捕获，`VSPV`、`FSPV` 分别指向原顶点和片元模块所在目录，路径均为绝对路径。在新的 WSL 目录准备 `run.json`。

   ```json
   {"SchemaVersion":"1.0","DumpingOptions":{"DumpBeforeCommand":true,"DumpAllDescriptors":true,"DumpAllImageSubresources":true,"DumpRawImages":true},"QueueSubmits":[{"Index":197402,"CommandBuffers":[{"Index":192919,"Draw":[197096],"RenderPasses":[[197086,197097]]}]}]}
   ```

   用 §55 的 `gfxrecon-replay` 命令导出到新建的 `dr`。确认 `s0b15` 的 SSBO 只读且 `s0b14` 只取 mip 0 后，再传入对应选项。保留全部图像子资源以拼齐 3D 纹理切片。

   ```sh
   python3 -B "$REPO/tools/analysis/gfxr_fsrun.py" dr/sample_dr.json 197096 post \
     --draw --read-only-ssbo s0b15 --mip-zero s0b14
   (
     set -e
     cd post
     . ./env.sh
     export FSRUN_VS="$VSPV/final_post-a.spv" FSRUN_VS_ENTRY=vs_main
     export FSRUN_ROBUST=1 FSRUN_ANISO_s0b0=16 FSRUN_PASSES=1
     FSRUN_DUMP=actual "$FSRUN" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so \
       "$FSPV/final_post-a.spv" "$TARGET_W" "$TARGET_H" 1 "$TARGET_FORMAT"
     cmp actual reference.bin
   )
   ```

   `env.sh` 给出 1280×720、格式 43 和 `FSRUN_SAMPLES=4`。单采样对照在加载后改为 1。多采样颜色在计时外的回读命令中解析。重复计时只在测试进程设 `FSRUN_ORDERED=1 PANVK_G2_PASS_MERGE=0`，用 `FSRUN_PASSES` 指定遍数，避免相邻 pass 合并。分别核对同一 GPU 上新旧输出，再比较耗时和每遍计数。

   **体积光与深度图（2.72 §109）。** 沿用 §55 的捕获、提交 197402 和命令缓冲 192919，改为派发 196970，重新导出到空的 `dr` 目录，`SPV` 指向原体积光模块。确认该模块始终读取数组第 0 层后才用 `--first-layer` 复制首层。两个 `--depth` 只提取 D32 深度面，`s0b8` 用线性、小于等于比较和不透明白色边界。

   ```sh
   python3 "$REPO/tools/analysis/gfxr_fsrun.py" dr/*_dr.json 196970 vol \
     --depth s0b10 --depth s0b12 --first-layer s0b10
   (
     set -e
     cd vol
     . ./env.sh
     export FSRUN_SHADOW_s0b8=1 FSRUN_ROBUST=1 FSRUN_PASSES=1
     FSRUN_DUMP=actual "$FSRUN" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so "$SPV" "$TARGET_W" "$TARGET_H" 1
     cmp actual reference.bin
   )
   ```

   平板计时用同一输入和原模块，设 `FSRUN_PASSES=55`、帧数 1。每个窗口重新初始化存储图，窗口内后续派发会读取前一次输出。核对原帧时只派发一次。

   **回读 SSBO（2.72 §62）。** 例如 `python3 "$REPO/tools/analysis/gfxr_fsrun.py" dr/*_dr.json 193058 case --buffer-output s0b9`。加载生成的 `env.sh` 后照上例运行。`FSRUN_OUTPUT=s0b9` 选择由文件初始化的 SSBO，派发后参考为 `reference.bin`，另设 `FSRUN_OUTPUT=s0b16` 可核对 `reference-s0b16.bin`。此模式拒绝别名缓冲区和混合存储图输出。若原采样图也带 STORAGE 用途，按绑定补 `FSRUN_TEX_STORAGE_b<N>=1`。

   脚本给前后内容有变化的 SSBO 自动设置重置。若原遮罩全零，换输入后要手动给计数器设 `FSRUN_RESET_s0b9=1`，在相邻提交之间恢复文件内容。`FSRUN_PASSES` 为正整数，默认 1。每批多次计算派发时，相邻派发间有写到读写的屏障，批内不重置。先核对累计写入不会越界，计时时区分每批提交加等待和每次派发计数。

   **景深和 TAA 分开导出（2.72 §58）。** 保留提交 197402、命令缓冲 192919，每次只在 `Dispatch` 数组填一个索引，分别运行 `--dump-resources` 到独立空目录，再分别生成输入。合并导出时 TAA 的 `s0b9` 曾误用景深的缓冲区切片。脚本拒绝跨派发共用的缓冲区文件，默认存储图输出模式还拒绝执行前后内容不同的 SSBO。`FSRUN_SSBO_s<S>b<N>` 指定初始数据，描述符范围为文件长度。按捕获核对独立采样器，非比较采样器可用 `FSRUN_NEAREST_s<S>b<N>=1` 选择最近邻。

   - 景深 `197058` 用 `_dof_fullres.cs.hlsl_cs_main_6f1dd5dd8a66e104.spv`。核对 `s0b9` 偏移 137264、长度 64 字节。加载 `env.sh` 后再执行 `export FSRUN_NEAREST_s0b2=1`。网格 1220×1，回读 `s0b15`。要测间接命令，保留 `FSRUN_GROUPS=1220x1` 并加 `FSRUN_INDIRECT=1`。主机将 X、Y、1 写入参数缓冲区，实际发出 `vkCmdDispatchIndirect`。未指定网格时会拒绝运行。此方式不恢复上游 GPU 生成参数的依赖。
   - TAA `197075` 用 `_taa.cs.hlsl_cs_main_0.spv`。核对 `s0b9` 偏移 137328、长度 60 字节。用独立环境加载 `env.sh`，网格 160×92。默认回读 `s0b13`，另设 `FSRUN_OUTPUT=s0b14` 核对 `reference-s0b14.bin`。
   - 同一命令缓冲的 GI `196823` 和景深 LOD1 `197048`（2.72 §66）也分开导出。加载各自的 `env.sh`，设 `FSRUN_NEAREST_s0b2=1 FSRUN_ROBUST=1`。GI 网格 80×46，分别回读 `s0b30` 和 `s0b31`。LOD1 网格 12845×1，回读 `s0b15`，测间接任务时加 `FSRUN_INDIRECT=1`。
   - **分支内图像写入（2.72 §123）。** 上述 GI 输入固定 `FSRUN_ROBUST=1`，同一 Linux 库用 `PAN_G2_GCM_VN=58244` 和 62340 只切换位 12（§123 原对照为 900 / 4996）。最近邻设 `FSRUN_NEAREST_s0b2=1`，线性取消该变量。每档先单次派发并分别核对两份回读，再按 §101 以 `--sessions 6 --pairs 24` 计时，每窗 51 次派发。用 `--window-totals` 复算，任一窗出现片元或分块活动时另行排除整对。主机 [check_dispatch.py](../analysis/check_dispatch.py) 包含 [13 项地址与坐标回归](../analysis/check_store_lea.c)。

   上述比较只验证同一主机软件驱动的单次派发和整帧回放。另行计时时关闭诊断和输出导出，设 `FSRUN_WINDOW=1` 记录提交循环的 `CLOCK_MONOTONIC_RAW` 起止纳秒，排除初始化和读回。按同一时钟下的采样中点筛选计数器，再除以窗口内的派发次数。

   在平板用 [fsrun_summary.py](../analysis/fsrun_summary.py) 汇总，只需 Python 标准库。将每行 `FSRUN_WINDOW` 前加用例名和档位（如 `blur 0 FSRUN_WINDOW …`），单用例可只加档位。保留随后原样的 `FSRUN_RESULT` 行。下例跳过日志开头一次完整预热运行，没有预热时去掉 `--skip 1`。

   ```sh
   python3 fsrun_summary.py measure.log cycles.bin --skip 1 > medians.json
   ```

   脚本检查窗口配对与先后、计数器时间连续性和覆盖范围、同用例输出哈希。按用例和档位汇总，`submit_us` 为各进程提交加等待中位数的中位数，`per_dispatch` 先将窗口内各项原始计数之和除以 `frames × passes`，再跨进程取中位数。先回传摘要，原始日志和计数器文件留作复算。

   `per_dispatch` 还列出乘加和转换指令计数（`EXEC_INSTR_FMA`、`EXEC_INSTR_CVT`）、指令缓存供给不足（`EXEC_STARVE_ICACHE`）和访存消息等待（`EXEC_MSG_STALLED_LSC`）。这些计数用于对照同一负载，不能直接换算成毫秒。

   加 `--paired-baseline 0` 时，同一用例按时间顺序每两次配成一对，基线和实验档可正反交替，不同用例可选不同实验档。只在计数器尾部未覆盖时剔除整对，仍核对输出哈希、采样连续性及同用例的 `frames`、`passes`。`pairs` 列出剔除对数 `dropped_pairs`、逐对提交加等待差 `delta_us`（实验档减基线）及差值的中位数 `median_delta_us`。

   如果计数器提前结束，导致某个 `case@N` 完全没有可用配对，默认报错。用原始日志复算时，可在 `--paired-baseline 0` 后加 `--allow-empty-sessions`（2.72 §159）。同一用例的其他编号会话须至少保留一对，且各会话的实验档、输出哈希、帧数和 pass 数必须一致。先看 `dropped_sessions` 中的会话名、剔除对数和原因。缺失会话仍列在 `pairs` 中，两个中位数均为 `null`，不参与汇总。

3. **把计算派发与离线编译结果对上。** 从抓帧的 `vkCreateDevice` 调用查 `VkDeviceCreateInfo.pEnabledFeatures.robustBufferAccess`，或沿 `pNext` 查 `VkPhysicalDeviceFeatures2.features.robustBufferAccess`。按实际启用值设置 [vulkan_csbench](../vulkan_csbench.c) 的 `CSB_ROBUST`。Tiny Glade 为 1。用 `CSB_STATS=1` 通过 `VK_KHR_pipeline_executable_properties` 读取最终管线统计。这两个选项默认都关。 `CSB_R=0` 时也支持 vkd3d-proton 的无限长描述符数组，可直接编译它导出的 SPIR-V。

   在 WSL 中将 `LIB`、`CSBENCH` 和 `SPV_DIR` 分别设为 Linux arm64 驱动库、同架构的 `vulkan_csbench` 和计算着色器目录的绝对路径。下面对照 2.72 §26 的首末两组。每个进程把标准输出和错误合并到独立的 `*.txt`，两组各用一个新目录。基线的开关要能复现采集时的机器码。exp477b 起 Linux 版默认按使用次数选择 v15 计算着色器的 FAU 常量。复测旧版时固定 `PAN_G2_BDA_PUSH=5`。单独测位 7 时对照 5 和 133，保持 `PAN_G2_ISEL` 位 11 关闭，否则两档都会按次数选择（2.72 §72）。

   ```sh
   mkdir before_dir after_dir
   export CSB_R=0 CSB_STATS=1 CSB_ROBUST=1 MESA_SHADER_CACHE_DISABLE=true PANVK_G2_MARK=1
   PAN_G2_BDA_PUSH=5 PAN_G2_ISEL=3899647 PAN_G2_SPILL=1 PAN_G2_LATENCY=96 \
       sh tools/fakekbase/run.sh "$LIB" "$CSBENCH" "$LIB" "$SPV_DIR"/*.spv >before_dir/part1.txt 2>&1
   PAN_G2_BDA_PUSH=5 PAN_G2_ISEL=62619903 PAN_G2_SPILL=3 PAN_G2_LATENCY=224 \
       sh tools/fakekbase/run.sh "$LIB" "$CSBENCH" "$LIB" "$SPV_DIR"/*.spv >after_dir/part1.txt 2>&1
   python tools/analysis/csbench_window.py events.log.gz before_dir after_dir
   ```

   [csbench_window.py](../analysis/csbench_window.py) 要求两组成功编译的样本名和源码标记一致。用基线机器码的 32 位哈希和字节数匹配单进程窗口中的 `pprofcs`。先看有效派发数 `dispatches`、有候选的 `matched` 和单一候选的 `unique`。只有单一候选才列出前后统计。候选唯一只限于这批样本。基线跨度之和 `baseline_span_sum_ms` 含作业重叠和等待，不能推算新版帧率。

   **复核一维缓冲区任务划分（2.72 §185–187）。** 在 Linux 或 WSL 按 [fakekbase](../fakekbase/run.sh) 配置 QEMU、SYSROOT 和 CLANG。`CORPUS/spv/` 放原始 SPIR-V，`CORPUS/197/` 和 `CORPUS/453/` 分别放上述格式的 shaderdb 日志（`*.txt`）。`--push` 第一档的 `PAN_G2_BDA_PUSH` 必须匹配旧日志。脚本固定 `CSB_ROBUST=1`，只录制，不提交。

   ```sh
   python3 -B tools/analysis/check_dispatch_tasks.py events.log.gz "$CORPUS" "$LIB" "$CSBENCH" \
     --push 197 453 >tasks.json
   ```

   [脚本](../analysis/check_dispatch_tasks.py) 按 MC16 筛选直接派发，要求工作组 64×1×1、网格 X ≥128 且 Y、Z 为 1、TLS 和 WLS 均为零。用同哈希、工作组和网格的直接 `pprofcs` 记录确定机器码字节数，再按哈希和字节数唯一匹配首档 shaderdb。逐档核对源码标记，以 `PANVK_G2_TASK_THREADS=2/3` 重录，检查每任务工作组数是否从 1 变为 2。缺失或歧义计入 `unmatched`。`changed_pct_of_direct_lower_bound` 以全部 CPU 直接派发记录为分母，仅表示已确认命中比例的下限，不外推到未知项、间接派发或 GPU 耗时。

4. **只录制计算派发，核对图像依赖（2.72 §45）。** 沿用上一步的路径，使用支持 `CSB_RECORD_ONLY=1` 的 `vulkan_csbench`。该模式优先于 `CSB_R=0`，每个着色器录制 `CSB_N+1` 次派发，不提交、不计时。同一绑定的定长数组元素共用一份资源。下例手动开启 `VT_TRACK` 位 14，预先创建独立日志，检查 `cdep` 的读写范围。

   ```sh
   trace=$(mktemp)
   CSB_RECORD_ONLY=1 CSB_N=1 CSB_ROBUST=1 PANVK_G2_VT_TRACK=22754 \
       PANVK_G2_DIAGNOSTICS=1 PANVK_G2_TRACE=1 PANVK_G2_PASS_PROF=1 PANVK_G2_TRACE_FILE="$trace" \
       sh tools/fakekbase/run.sh "$LIB" "$CSBENCH" "$LIB" \
       "$SPV_DIR"/_generate_hzb*.spv "$SPV_DIR"/_generate_mips*.spv
   grep ' cdep ' "$trace"
   ```

   没有抓帧文件时，运行 `sh tools/fakekbase/check_storage_images.sh "$LIB"`。脚本用 `glslangValidator` 生成 12、13、14、16、17 项的动态索引数组，检查前四组能列出读写范围，最后一组保留未知读取和已知写入。仅录制模式下，所有绑定合计超过 48 个描述符会跳过该样本。

## 伴侣 APP（O3 驱动助手）

0.5 及以前叫「G2 补帧」。包名 `io.github.freefrank.g2fg`、签名、prefs 名、脚本状态文件都没改，可以覆盖安装。

只有一个 `MainActivity`，按窗口宽大于高分两种布局：横版左列表右设置，竖版一次显示一个。平板和小米 18 Fold 的内外屏比例相近，都用这两种，不按机型或 dp 分支；折叠、旋转后重新排版，选中的游戏不变。`GamePane.java` 和 `MorePane.java` 是右边的内容，`Ui.java` 是行、分组、按钮等控件，`Skin.java` 是自己画的开关、分段选择、曲线和图标取色。数字字体是 Barlow Condensed（SIL OFL，许可在 `assets/BarlowCondensed-OFL.txt`）。静置时不要有持续动画，有 root 时每 2.5 秒只更新一次数字。

```sh
MSYS_NO_PATHCONV=1 wsl -e bash /mnt/c/Users/freefrank/ownCloud/Git/mali-g2-project/tools/g2fg-app/build.sh
```

- 用默认 WSL 发行版里的 Android SDK（`~/Android/Sdk`，取最新的 build-tools 和 platform），不走 Gradle：aapt2、javac、d8、zipalign、apksigner。产物 `tools/work/g2fg/o3-driver-assistant.apk`，签名钥匙 `tools/work/g2fg/g2fg.jks` 第一次构建时生成，只在本地；钥匙换了要先卸载旧的 APP。
- 不用 root（exp287 起）。APP 要「所有文件访问」（APP 里有按钮跳到系统设置），把用户导入的 `Lossless.dll`、每个游戏的 `<包名>.conf` 和对所有游戏的 `all.conf` 写进 `/storage/emulated/0/panvk/`，驱动在游戏进程里直接读。游戏自己也要有「所有文件访问」才读得到（TOTKDroid、LOR 有，Eden 没有），没有时 APP 在那一行提示并给出设置按钮。
- APP 0.7 的页面：列表里「所有游戏」固定在最前，每行是图标、名字、已设的项、上次帧率和启动按钮。有 root 时列表上方有一条 GPU 频率、负载、板温。设置页一项一行，改动立即写文件。灰色是继承来的值，橙色是这一层单独设的，点旁边的箭头还原，等于删掉这一行；两层都没设时是驱动默认值。「⋮」里的「恢复默认」清掉这个 APP 写的项，文件里别人写的行保留。补帧关着时不显示刷新率，浮层关着时不显示位置和大小，已经设过值的项总是显示。
- 「诊断信息」（游戏设置里，默认收起）显示驱动写回的 `<包名>.status`：上次运行的帧率、驱动版本、读到和没用的设置。「高级」（默认收起）是放大核和 GPU 锁频。右上角「更多」里是 `Lossless.dll`、DroidDeck 说明、root 状态和「全部放开」。锁频或放大核在工作时列表上方也有「放开」。
- APP 0.3：可选的 GPU 锁频和 GPU 负载显示，要 root（在 KernelSU 管理器里允许「O3 驱动助手」，用户自己决定）。APP 把 `assets/gpulock.sh` 复制到自己的目录，用 `su -c` 运行。锁只在从 APP 点“启动”时开，游戏退出后放开，状态在 `/data/local/tmp/g2fg-gpulock.state`。手动测脚本：`su -c sh gpulock.sh status`（`start <包名> <频率>`、`stop`、`check`，用法见脚本开头）。过热分支和按 Home 用 [gpulocktest.sh](../device/gpulocktest.sh) 测：它把脚本复制一份，板温改读一个文件。APP 被冻结、强停的最坏情况用 [gpulockcg.sh](../device/gpulockcg.sh)。锁开着时 chain405 不跑。
- APP 0.4：可选的放大核，同样要 root，也只在从 APP 点“启动”时开。脚本 `assets/bigcore.sh`，状态在 `/data/local/tmp/g2fg-bigcore.state`，每次移动和归还写进 `g2fg-bigcore.log`。只看不动：`su -c sh bigcore.sh watch <包名>`，打印各忙线程的占用、排队和它会选谁。改了脚本要跑 [bigcoretest.sh](../device/bigcoretest.sh)（停止、被杀后 `check`、回桌面再回来、强停游戏，都要还原）；比较不同线程用 [kuclamp.sh](../device/eden/kuclamp.sh)，长一点的开关对照用 `klong.sh` 的 `BIG="3 4 7 8"`（这几分钟开）。
- APP 0.5 增加「提前深度测试」，需要 exp570 或更新的驱动，无需 root。「所有游戏」和单个游戏的设置页都有这一项。部分遮挡场景可减少渲染开销，无遮挡时可能稍慢。保存后完全退出游戏再启动，在「诊断信息」核对 `<包名>.status` 的 `early_zs=0/1`。若与预期不符，先检查是否显式设置了 `PAN_G2_NO_ATEST`，包括 0。该掩码优先于 `PANVK_G2_EARLY_ZS`。
- DroidDeck 0.9.0 的 Proton 游戏需在 DroidDeck 手动设置。APP「更多」里的「Proton 游戏怎么设置」仅提供说明和「复制变量名」，共享 `.conf` 不会写入 Proton 环境。在 Steam 设置 → Games → Game environment 选择全部 Proton 游戏或单个游戏，添加变量并选 Custom。名称填 `PANVK_G2_EARLY_ZS`，值填 `0`（关）或 `1`（开），保存后完全退出并重启游戏。要恢复继承，对该变量选 Restore inherited settings。Remove 会显式取消该变量。
- exp287 起驱动读取共享文件夹，exp289 起允许 8 项，exp570 起增加第 9 项 `PANVK_G2_EARLY_ZS`，只接受 `0` 或 `1`。完整名单见 [KNOBS.md](KNOBS.md) 的 `panvk.conf` 行。LSFG 还需带 LSFG 的构建。
- 在平板上用 `uiautomator dump` 找按钮坐标再 `input tap`。选项的 `content-desc` 是“选项：值”，例如“限帧：60”，还原箭头是“还原 限帧”。看折叠屏尺寸用 `am start --windowingMode 5` 加 `am task resize` 开窗口，不要改 `wm size`。系统文件选择器会把 Eden 的文件入口进程拉起来，跑链之前用 `am kill com.miHoYo.Yuanshen.nightly` 结束它（链脚本看到它会当作有人在玩）。

## 送到平板

```sh
sh tools/st-send.sh <标签> [名字]
```

`st-send.sh` 把 ZIP 放进 `mali-g2-sync/drv/`，等 Resilio Sync 传到、平板上的 md5 对上，再解到 `/data/local/tmp/mali-g2/drv/<名字>/`，最后打印两边 `libvulkan_panfrost.so` 的 md5。PC 的 `.sync/IgnoreList` 里排除了 Syncthing 留下的 `.stfolder`、`.stversions`、`.stignore`。Resilio 的密钥、链接和二维码不要打印，也不要写进文档。

装进 LOR：先把驱动槽里的库备份成 `lor-orig.so`，再 `cat` 新库进去；链脚本开头会核对备份和槽里的库一致，结束时还原。

## 平板上的测试链

链脚本在 [../device/chains/](../device/chains/)，每次实验一个 `chainN.sh`，复制上一个改。依赖的设备端脚本（`totkab2.sh`、`pinfreq.sh`、`regress.sh` 等）在 [../device/](../device/README.md)，要先推到 `/data/local/tmp/mali-g2/`。

```sh
adb push tools/device/chains/chainN.sh /data/local/tmp/cN.sh
adb shell 'su -c "cp /data/local/tmp/cN.sh /data/local/tmp/mali-g2/chainN.sh; cd /data/local/tmp/mali-g2; nohup sh chainN.sh <驱动名> > chainN.log 2>&1 &"'
```

链脚本的固定结构：

- 开头检查：没有别的链、没有游戏和 `vulkan_unatt` 在跑、驱动存在、LOR 槽和 `lor-orig.so` 一致。
- `trap restore EXIT`：还原属性、GPU / DDR 频率和 LOR 驱动槽，打印 `props`、`ddr`、`dmesg` 和 `CHAINN_DONE`。
- 先跑 `regress.sh`（当前 36 例），带上要测的开关；再逐轮跑游戏。TOTK 用 `totkab2.sh <hz> <标签>:<驱动>[:<属性>=<值>...]`，每轮 60 s 预热、5 次计数器采样、一张截图。
- 每轮之后查 dmesg（只算链开始后的行，含 `CS FATAL`），有新错误就停。

从 PC 用一条 `adb shell` 命令启动链时，命令行里不要同时出现 `totkab`、`totkbench`、`lorbench`（例如顺手 `cp totkab2.sh`）：链开头的 `pgrep -f` 会匹配到这条命令本身，报 “another chain is running” 后退出。

提前停链：直接 TERM 链脚本时，它要等前台的子进程（`totkab2.sh`、`pinfreq.sh`）结束才会执行 `restore`。先列出它的子进程（`ps -A -o PID,PPID,ARGS`），TERM 子进程，再看日志末尾的 `CHAINN_DONE`、`props` 为空、频率恢复、游戏已退出。不要用 `pkill -f chainN.sh`：它也会匹配发命令的那个 shell。

共享文件夹设置的 TOTK 链用 [chain405.sh](../device/chains/chain405.sh)：每轮按 O3 驱动助手的写法写 `com.totkrecompandroid.conf`（链结束放回原来的），跑 `totkworld.sh`，打印驱动的日志行、SurfaceFlinger 的帧率和 present 间隔直方图、`<包名>.status`。`RUNS="<标签> <hz|gov> <截图秒数,…|-> <NAME=value;…> [驱动]|…"` 换成别的轮，`REC=<标签>:<秒>` 从那一秒录 3 秒半尺寸的屏，截图和录屏放在 `sgtotk/cN/shots/`，看完删掉。`LOCK=<标签>:<频率>` 让那一轮用 APP 的 `gpulock.sh` 锁 GPU 频率（脚本要先放到链脚本旁边）。[chain406.sh](../device/chains/chain406.sh)、[chain407.sh](../device/chains/chain407.sh)、[chain408.sh](../device/chains/chain408.sh) 是用法的例子。`all.conf` 存在或 APP 的锁开着时它不跑。

结果：先 `su` 把 `sgtotk/cN` 复制到 `/data/local/tmp/` 下的临时目录并 `chmod`，再 `adb pull`（计数器 JSON 很小），用完删掉临时目录；截图要裁掉右侧约 15% 再看，原图看完删掉。

### TOTKDroid 监视堡实测

2.72 §126 用 0.5.3-beta、系统调频。应用退出后，由应用 UID（本机 10252）为每轮新建 `files/bench519/{new,old}`，沿用应用的 SELinux 类别，分别放入 `libvulkan_panfrost.so` 和仅含 `frame_rate = unlocked` 的 `test.ini`。每轮从相同的 `save-out-base` 独立复制存档，保持默认 Mali 动态画质。脚本指定 `LARECOMP_UNLOCKED_FPS=60`、`PANVK_G2_FRAMEGEN=0`，不改常驻库。

shell（UID 2000）在全新的 `/data/local/tmp/mali-g2/stage519` 依次执行 `sh world519.sh new`、`sh world519.sh old`。[脚本](../device/world519.sh)自建对应子目录，按 PID 监视内存，约第 70 秒起采 SurfaceFlinger 的游戏 BLAST 层，约第 95 秒起用相对阶段目录的 `../bin/counter_timeline` 每 5 ms 采 50 秒。可在本轮子目录新建 `stop` 提前结束。

换轮次可用第二参数 `bench` 加三位数字（默认 `bench519`）。例如在新的 `stage523` 目录执行 `sh world519.sh old bench523`、`sh world519.sh new bench523`，事先按上文准备 `files/bench523/{old,new}`，汇总路径也改为 `stage523`。提前停止和采样器失败均返回非零状态，退出时清理采样进程。

**同库对照（2.72 §192）。** 在 `files/bench563/{old,new}` 放入同一份驱动，在新的 `stage563` 目录依次运行 `sh world519.sh old bench563 --batch-split` 和 `sh world519.sh new bench563 --batch-split`。第三参数让两轮都用 `PANVK_G2_VT_TRACK=2530`（Android 默认 2274 加位 8），只切换 `PANVK_G2_BATCH_SPLIT`，old 为 0、new 为 1。

脚本将本次启动的进程号写入 `$tag/pid`。每轮由 shell 读取并把数值传给应用 UID（本机 10252），由后者执行 `logcat -d --pid="$pid" -v threadtime -v monotonic | grep -E 'vt.track=|g2 carry:'`。将结果保存为本轮的 `carry.txt`，在下文的 `world_summary.py` 命令加 `--carry "/data/local/tmp/mali-g2/stage563/$tag/carry.txt"`，目录也换成对应轮次。汇总器按 PID 和单个报告线程核对日志，只计完全落在稳态内的相邻报告，间隔超出 4.9–5.2 秒时拒绝计算速率。`split` 是每个约 5 秒报告期内仍需软件拆分的次数。按单调时间对齐下文的匹配窗口，结合帧率和耗时判断收益，不能只看拆分次数。

**多附件分块对照（2.72 §193）。** 在 `files/bench564/{old,new}` 放同一份驱动，在新建的 `stage564` 中分别执行 `sh world519.sh new bench564 --wide-tile` 和 `sh world519.sh old bench564 --wide-tile`。两轮固定 `PANVK_G2_VT_TRACK=2530`，只切换 `PANVK_G2_WIDE_TILE`（new 为 1、old 为 0）。第三参数与 `--batch-split` 互斥。按下文汇总游戏窗口，路径改为 `stage564`，无需 `--carry`。

应用 UID 从本轮 `game.log` 仅提取以 `[vk] t=`、`[matrix-scale]`、`[gpu-submissions]`、`[present-waits]` 开头的行，交给 shell 存为对应子目录的 `game`。平板上将 [world_summary.py](../analysis/world_summary.py) 与 `fsrun_summary.py` 放在一起，在有写权限的工作目录对每轮运行 `python3 -B world_summary.py "/data/local/tmp/mali-g2/stage519/$tag" --windows "$tag.windows" > "$tag.json"`（`tag=new` 或 `old`）。经 Resilio 只回传摘要和窗口，核对后清理本轮平板临时目录。

取 GPU 采样起点后第 4–46 秒内完整的约 2 秒游戏窗，按单调时间戳近似对齐。每窗按样本中点合计 512 项计数，按游戏帧数归一。游戏帧率取帧号差除以时长，上屏帧率取去重后的实际显示间隔，`over25_ms` 和 `over50_ms` 是间隔个数。提交和等待日志按结束帧选窗、按帧数加权，覆盖帧数另列。`clocks_100_140` 保留脚本第 100–140 秒的频率及温度均值。

从 2.72 §130 起，保留 `begin`（采样器启动前）和 `up`（每行 `clocks` 之后）的 uptime。汇总器以首条 GPU 记录为时间基准，用 uptime 差值近似对齐，在窗口文件的 `clocks` 中输出采样数、GPU 频率及利用率、DDR 频率、CPU8 上限和 CPU PLL 温度。旧数据两文件都缺时跳过逐窗频率。摘要 `workload` 按落在稳态范围内的 `[vk]` 结束帧选段，以相邻帧号差累计覆盖帧数，给出每帧绘制、派发、上传量等均值。比较驱动前先核对负载和频率范围。

在仓库根目录用 [world_compare.py](../analysis/world_compare.py) 比较带 `clocks` 的窗口（2.72 §132）。

```sh
python3 tools/analysis/world_compare.py tools/work/tg/results523/old.windows tools/work/tg/results525/new.windows
```

窗口均值允许的最大差为 CPU8 上限 100 MHz、GPU 32 MHz、DDR 400 MHz、CPU PLL 温度 2 ℃。三角形和片元线程数分别按游戏帧数归一，两侧之差均不得超过较大值的 2%。按时间顺序配对，不交叉、不复用，先最大化对数，再最小化各差值除以相应容差后的总和。筛选不使用帧率或耗时。`pairs` 为从 0 开始的窗口索引，报告上屏帧率差和各项每帧计数变化百分比的配对中位数。`median_per_unit_pct` 还会按片元线程、三角形、位置 warp 分别归一。若任一对缺少有效分母，该项输出 `null`。无匹配时只列筛选结果。

**单轮分窗趋势（2.72 §137）。** 用 `python3 tools/analysis/world_trends.py tools/work/tg/results523/new.windows tools/work/tg/results525/new.windows` 分别分析每轮至少 4 个连续窗口。对上屏 fps 和超过 25 ms 的间隔占比，分别给出各指标的 Pearson 相关系数、相邻窗差分相关和控制每帧三角形数的偏相关。无法计算时为 `null`。

`world_summary.py` 在每窗 `display.incoming_gap_ns` 记录上一窗末帧到本窗首帧的间隔，首窗为 `null`。趋势脚本把该间隔计入后一窗的间隔数和长帧占比，保留原来的窗内 fps。旧文件缺此字段时 `includes_crossings=false`，分窗合计不含跨界间隔，整轮统计仍用原摘要。

### Eden（Switch 模拟器）

- 脚本在 [../device/eden/](../device/eden/)，链的写法见 [chain424.sh](../device/chains/chain424.sh)。Eden 没有「所有文件访问」，驱动开关只能用属性。
- 换驱动：`edeninst.sh <包> <名字>` 只改现用配置里的 `driver_path` 一行；第一次运行时把用户当前的配置和驱动槽备份到 `eden-before`，所以旧备份要先挪走。链开头另存一份现用的 `config.ini`，结束时整份写回，再用 `edenback.sh` 还原驱动槽，核对库的 md5。不要用旧备份覆盖用户的配置。
- 限速开关是 `config.ini` 的 `use_speed_limit` 和 `use_speed_limit\default` 两行。Eden 的按键只认用户 GameSir 手柄的 vid/pid，用 `edenpad.sh start` 建同样的虚拟手柄。`edenplay.sh`、链里的 `touched.sh` 发现 60 秒内有人碰过屏幕就停。
- 2026-12-24 用户要求清空间，平板 `SwitchDroid/rom/` 里的四个测试游戏（卡比、LIVE A LIVE、Metal Dogs、《宝可梦》）已删，存档还在；电脑 `D:\Switch\Roms` 有原件，要跑游戏测试先重新传。
- ROM 只用 Resilio Sync 传：复制进 PC 的 `mali-g2-sync/rom/`，等平板上出现完整文件（不再是 `*.!sync`）并核对 md5，再在平板上移到 `/storage/emulated/0/SwitchDroid/rom/`。VPS 节点的 IgnoreList 排除了 `rom/`，ROM 只经过 PC、QNAP 和平板。平板不在家里的局域网时走 Tailscale，约 0.5–1 MB/s，连接会断，会自己续传。
- 金手指放 `Android/data/com.miHoYo.Yuanshen.nightly/files/load/<TitleID>/<名字>/cheats/<build ID 前 16 位>.txt`，同一文件里的段会一起加载（按目录开关，没有逐段开关），只放要用的那段。build ID 和版本的对应查 switch-cheats-db 的 `versions/<TitleID>.json`。
- 《星之卡比 探索发现》（60 帧金手指）：[krun.sh](../device/eden/krun.sh) `<标签> [属性=值...]` 用现装的驱动跑一轮：启动后 45 s 按“继续”，25 s 后站 12 s、四个方向各走 3 s，打印 `averageFPS` 和 GPU 频率，截图放 `sgtotk/krun/`。[kdiag2.sh](../device/eden/kdiag2.sh) 同样进场，开诊断站 30 s，统计行（`recstat`、`irdstat`、`bufwstat`）写进 Eden 外部目录下的文件，再复制到 `sgtotk/krun/<标签>-ev.log`；不设 `trace.file` 时统计走 UDP，收不到。几个驱动比较时同一次里 ABCCBA 轮流跑，每次换驱动用 `edeninst.sh`。[kprof.sh](../device/eden/kprof.sh) `<标签> [线程数] [属性=值...]` 同样进场，量 4 s 内每个线程的 CPU 占比（`<标签>-threads.txt`），再对最忙的几个线程同时跑 6 s `simpleperf`，按库和符号的报告与样本放 `sgtotk/krun/`。
- 卡比比几个设置：[k462.sh](../device/eden/k462.sh) `<标签> <包> <名字> <设置>...`（设置是逗号分开的 `属性=值`，不带 `debug.mesa.panvk.` 前缀；默认锁 1593.6 MHz，`GOV=1` 用系统调频，`ROUNDS` 是轮数），每轮把设置轮流跑一遍，带计数器；用 `tools/analysis/kfront.py`、`kcnt.py` 读每帧的作业、tile 和周期。GPU 侧的改动只有锁频时能从帧率看出来。
- 卡比比几个驱动：[kb.sh](../device/chains/kb.sh) `<名字> <标签>[:<属性=值>,...]...`，每轮把各驱动和设置轮流跑一遍，换驱动时自动安装并核对 md5；默认锁 1593.6 MHz、三轮，`GOV=1` 用系统调频，`WAIT=<文件>:<标记>` 等别的链跑完再开始。每次打印 `averageFPS`（第一个是站立）、GPU 和三组 CPU 核的频率、站立时的帧间隔分布（`frames 16ms=…`；看稳不稳 60 用它，不用平均帧率）。`cfg.<键>=<值>` 临时改 Eden `config.ini` 的一行，跑完还原；中途被杀时原配置留在 `eden/config.kb`，下次运行先用它还原。
- 卡比能不能长时间稳住 60：[klong.sh](../device/eden/klong.sh) `<名字> <分钟> [属性=值 | cfg.键=值]...`，用现装的驱动和系统调频，每分钟打印帧率、帧间隔分布、频率、温度；`CAP4=1968000` 在双数分钟把 `cpu4–7` 的上限压到这个值（只压低，结束时还给系统），看热机限频的代价；`ROUTE=1` 沿关卡往前走，每分钟截一张图。输出按屏幕刷新率分开（走动 120 Hz、站立 60 Hz），另有最忙的几个线程各占多少核、均匀显示和录制线程的日志汇总。别的游戏用 `ROM=<文件> SAVE=<标题 id> FIRST="<进游戏的按键>" LOOP="<反复做的按键>"`，跑完还原存档。
- 别的游戏会不会闪退：[esoak.sh](../device/eden/esoak.sh) `<名字> <ROM> <标题 id> <分钟> "<进游戏的按键>" "<反复做的按键>" [属性=值 | cfg.键=值]...`，进程没了就停下并打印崩溃记录；跑完把这个游戏的存档还原。
- 帧为什么长：[wprobe.sh](../device/eden/wprobe.sh) `<名字>`，用现装的驱动和设置跑卡比约 3 分钟（其中 90 秒推杆），记下 SurfaceFlinger 的每一帧和每一步推杆的时刻；`python tools/analysis/latsteps.py -v <名字>` 给出不均匀的比例，和每个长帧落在哪一步的第几秒。
- TOTK 每个 pass 的 GPU 时间：[totkpass.sh](../device/totkpass.sh) `<名字> <驱动标签> [存档点]`，锁频跑一轮，`python tools/analysis/pprof.py` 汇总。载入游戏时 CPU 花在哪：[kload.sh](../device/eden/kload.sh) `<名字>`，换一个没跑过的驱动构建就是冷缓存，`tools/cpuprof_calls.py` 汇总（还没有用过）。 分块和片元一帧里怎么错开、谁在空等，用 `python tools/analysis/passline.py <同一个日志> <帧率>`。
- 看真实帧率不要用 `averageFPS`：它把 16.67 ms 的帧记成 16 ms，稳定 60 会显示成 62.5。用 `python tools/analysis/klongsum.py` 读 `klong.sh` 的输出，给出每分钟真正显示了多少帧、迟到的占比和各处频率。走动时手柄输入会把屏幕切到 120 Hz，迟到帧显示成 25 ms 加 8 ms；站立时是 33 ms。
- 长跑要看 CPU 上限：卡比玩两三分钟后，系统会把 `cpu4–7` 的上限从 2668 MHz 压到 1968 MHz，迟到帧随之变多。[capwatch.sh](../device/eden/capwatch.sh) `<文件> <标记>` 在旁边记下各组核的频率和上限。要在短测里得到同样的条件，用 [ecfg.sh](../device/eden/ecfg.sh)：`CAP=1968000 sh ecfg.sh [键=值]... -- <命令>`，命令跑完放开自己的上限、还原配置。只往低调。`scaling_max_freq` 写进去的是和温控并列的一份，读出来的是较小的那个，所以结束时写 `cpuinfo_max_freq`，不要写回读到的值（那会把热机时的上限一直留着，2.70 §51）；温控自己的记录在 `/data/vendor/thermal/thermal.dump`。`klong.sh` 每分钟还打印整机功耗（充电口供电加电池放电）和 Eden 垂直同步的实际频率：改 `speed_limit` 后看它是不是真的变了，Eden 存盘时会把等于默认值的项标成 `default=true`，只改数值不起作用。`CAP8=2044800` 同时限 `cpu8–9`，这两个值就是平板热了以后的上限。
- 热机条件下比较设置，每组 2 分钟：[seq529.sh](../device/chains/seq529.sh) `<标签>` 比均匀显示开和关（`ORDER="b1 a1 b2 a2"` 选组和顺序）；[seq530.sh](../device/chains/seq530.sh) `<标签>` 比 Eden 自己的几个性能设置，先备份着色器缓存，跑完放回；[seq527.sh](../device/chains/seq527.sh) 比异步呈现；[seq528.sh](../device/chains/seq528.sh) `<标签> <旧标签> <分钟>` 给换了 PGO 数据的构建做短检查加长跑。TOTK 里比录制线程的几种模式：[seq531.sh](../device/chains/seq531.sh) `<标签>`。
- 均匀显示的算法先在电脑上试：`tools/analysis/pacesim.c` 直接用驱动的 `panvk_g2_pace.h`，输入一列 present 时刻（毫秒），打印不介入和介入时各有多少帧迟到、延迟多少，8 种起始相位里有几种会介入、退出过几次；第三个参数是 GPU 抖动（毫秒，默认 5）。 改过算法还要跑 `tools/analysis/pacecheck.c`（编译命令在文件头）：随机换节奏、换屏、停顿，要求的上屏时间不能超过上限，也不能倒退，两项都要是 0。
- 每分钟一行、几轮一起算平均：`python tools/analysis/klongmin.py <文件>...`，只算走动时 120 Hz 那一段，按标签最后一个字母分组。热机条件下比较两种设置用 [seq549.sh](../device/chains/seq549.sh) `<标签>`（`ORDER="f b f b"`，`MORE="cfg.键=值"`）。
- 改过 Eden 的 `speed_limit` 之后确认游戏没有变快：`PER=1 sh kspeed.sh <标签> 100 200`（[kspeed.sh](../device/eden/kspeed.sh)），比较每 4 秒的出帧数和同样按键之后的截图。
- 测量时不要在平板上跑 `logcat`、`dumpsys`、`top`，读结果文件每分钟一次就够；`klong.sh` 标出 “a system trace is running” 的分钟不要算。
- 能不能长时间稳住 60、要不要改默认：[seq536.sh](../device/chains/seq536.sh) `<标签>`，系统调频，每轮之前都停 4 分钟降温，再连续跑 10 分钟，默认按均匀显示开 / 关 / 关 / 开四轮（`ORDER=`、`MIN=`），约 1 小时。结果用 `klongsum.py` 读 `sgtotk/long536*.txt`。
- 均匀显示、录制线程在卡比以外的影响：[seq533.sh](../device/chains/seq533.sh) `<标签>` 在《宝可梦》、LIVE A LIVE、Metal Dogs 里比均匀显示开和关（`GAMES=` 选游戏）；[seq532.sh](../device/chains/seq532.sh) `<标签>` 在限频的卡比里比录制线程自动和关。两组相差不到 0.5 帧时要换个 `ORDER` 再跑一遍，第一次和最后一次的条件和中间不一样。
- 迟到的帧在等什么：[seq535.sh](../device/chains/seq535.sh) `<标签>` 录下调度跟踪和每个 pass 的时间，`python tools/analysis/lateframes.py <目录>/d535x1` 给出关键路径。跟踪每份约 10 MB，用 Resilio Sync 取，不要走 adb。
- 一帧为什么迟到：`SCHED=4 STEPS="<按键>" sh kdiag2.sh <名字> g2.pass.prof=1 ...` 同时记通道时间、CPU 提交和 present 的时刻、内核调度，取回后用 `python tools/analysis/lateframes.py <目录>/<名字> [个数]` 列出每个迟到帧的关键路径，`pprof_frames.py` 只看 GPU 部分。诊断日志每 5 秒写一次，写的那一帧本身超过 30 ms，不算。
- 串几个测试时，自己等完前一条链之后要 `unset WAIT`，否则 `kb.sh` 会继承它再等一遍。全部停掉用 [stopall.sh](../device/eden/stopall.sh)：结束测试脚本和 Eden，清属性，还原频率、配置行和 `test62`。
- 查 GPU 空档：[kgap.sh](../device/eden/kgap.sh) 只收 `gapstat`；[ksched.sh](../device/eden/ksched.sh) 同时记内核调度，用 `python tools/analysis/gapsched.py <目录>/<名字> [线程] [个数]` 看每个空档里谁在跑。两个都已经设了 `trace.after.s=100000`。每个线程每帧跑多久、等 CPU 多久、被谁叫醒：`python tools/analysis/threadwait.py <名字>-sched.txt.gz [帧率] [线程数]`。
- TOTK 链里要多张截图时给 `chain386.sh` 设 `SHOTS1="60 80 ..."`（每轮在这些秒数截图）和 `SMALL=6`（先缩小再存）。天气会变，单张截图的明暗差别要多跑几次再下结论。
- 平板走 Tailscale 中继时 adb 会断，长链用 `nohup sh <链> > sgtotk/<名>.txt 2>&1 &` 在平板上后台跑，再读输出文件；断开不影响链本身（2.70 §47）。

## 回归和单项测试

- `tools/device/regress.sh <标签>...`：合成回归（MSAA 的清屏、采样、解析，3 种格式 × 2–16 采样 × 单层 / 数组；`vulkan_tiles` 的颜色、深度、模板；默认 36 例，`REGRESS_SUITES="msaa tiles depthrb"` 再加 8 例深度 / 模板读回，这 8 例每例约 40 秒），`vendor` 表示原厂驱动，结果在 `Download/panvk-regress/<标签>.txt`。每个新驱动先过这一步。改到压缩纹理布局或拷贝时再跑 `tools/device/astccheck.sh <标签>`：BC1 / BC3 / BC7 和 ASTC 4×4 到 12×12 的上传、分段上传、图像拷贝、mip 2 / 第 2 层，两种尺寸共 120 例，最后打印每种 ASTC 选中的 modifier（2.70 §43）。
- 改了默认屏障、合并或查询之后的整套验收：[gates.sh](../device/chains/gates.sh) `<标签>`，约 35 分钟。先跑遮挡查询（[oqtest.sh](../device/chains/oqtest.sh)，`tools/oq-build.sh` 编出 `vulkan_oq`），再跑 `vulkan_vtdep` 全部用例（合并 0 / 1 × 事件 0 / 2 × 两种绑定 × cut 0 / 1 / 2，加 8 进程同时跑）、`skip6` 和 `early6` 两个负对照（`early6` 里 `dvs` 用例必须出错）、强制 `IDVS_EARLY=1` 的 `vulkan_vtdep` 和回归、合并开和关各一遍回归。要看到 `wrong=0` 和 `dmesg 0`；`NEXT=<脚本>` 指定通过后接着跑什么。单看卡比的计数用 [kd1.sh](../device/eden/kd1.sh)，约 2 分钟，属性名不带 `debug.mesa.panvk.` 前缀。
- 只改了跨队列等待时，先跑 [vq.sh](../device/chains/vq.sh) `<标签> [属性=值]...`，约 8 分钟：`vulkan_vtdep` 的四种事件方式（0 / 2 / 5 / 6）、合并开和关、push 绑定、Eden 在拷贝前后用的屏障（`VTDEP_COPYBAR=1`）、强制提前着色、8 个进程同时跑。最后是五组负对照（见脚本末尾），指定的用例必须出错，没出错也算进 `bad`。看到 `bad=0 dmesg 0` 再上游戏，收尾仍要跑 `gates.sh`。
- 合并通道后几何数据特别多的情况：`vulkan_bigtiler <驱动.so> [轮数] [MB]`（`tools/bigtiler-build.sh`），108 个用例，结尾 `BIGTILER_RESULT bad=0`。改了通道合并、tiler heap 或顶点提前着色之后跑。
- 顶点输入和绘制之间的状态变化：`vulkan_vinput <驱动.so> [程序数=200] [种子=1] [每个程序的绘制数=400]`（`tools/vinput-build.sh`），随机程序，顶点着色器把读到的属性（location 0–31）、push 常量、push 描述符、动态偏移的缓冲算成一个散列画成一个像素，CPU 算出应有的值来比；每次绘制前只改一部分状态，偶尔插入驱动自己的清屏和拷贝。结尾 `VINPUT_RESULT programs=<n> bad=0`。改了描述符表、顶点缓冲、push 常量或 meta 的保存还原之后跑。
- **零实例间接绘制（2.72 §69）。** 用新版 `VINPUT_EMPTY=1 vulkan_vinput "$DRIVER" 6 475 96` 循环检查索引与非索引三条绘制中首条、中间、末条或全部为空的情况。至少需要 8 次绘制。分别取消设置 `VINPUT_COUNT` 和设为 1，交叉对照 `PANVK_G2_IND_FAU`、`PANVK_G2_INDIRECT_SKIP_EMPTY` 各 0/1。每组应为 `programs=6 bad=0`。`VINPUT_EMPTY` 和 `VINPUT_COUNT` 即使取 0 也会启用。
- **间接实例重复提交（2.72 §140）。** 先取消 `VINPUT_COUNT`、`VINPUT_EMPTY` 和 `VINPUT_RESUBMIT`。用 `PANVK_G2_RECORD_THREAD=0 VINPUT_REBIND_STRIDES=1 vulkan_vinput "$DRIVER" 8 1 160` 验证单次提交，再依次累加 `VINPUT_RESUBMIT=1`、`VINPUT_COUNT=1`、`VINPUT_EMPTY=1` 各跑一次。对于实例数非零且允许修改的间接绘制，首次提交前将 `firstInstance` 从 0 改为 1，等队列空闲后恢复为 0，重提同一命令缓冲并与 CPU 参考逐像素核对。三组均应为 `programs=8 bad=0`，检查 `nonempty_first_instance_1_to_0` 非零。恢复单次提交须取消 `VINPUT_RESUBMIT`，设为 0 仍会启用。
- **大索引和负顶点偏移（2.72 §141）。** 默认录制策略下，清除上述测试变量，先跑 `vulkan_vinput "$DRIVER" 48 701 400`，再加 `VINPUT_LARGE_INDEX=1` 重跑。直接索引绘制的 `firstIndex` 加 65536、索引值加 17，`vertexOffset=-17` 抵消索引值变化。组合回归用 `VINPUT_LARGE_INDEX=1 VINPUT_RESUBMIT=1 VINPUT_COUNT=1 vulkan_vinput "$DRIVER" 32 749 192`，均应 `bad=0`。取消变量才可关闭大索引。
- **图形着色器等待重排短测（2.72 §29）**。用普通用户将 `quick446.zip` 解压到可写且允许执行文件的目录，进入该目录，确认 `vulkan_vinput` 和 `vulkan_fsrun` 有执行权限。运行 `sh gfx_wait_check.sh <Android驱动绝对路径>`，无需 root。[脚本](../device/gfx_wait_check.sh) 对照 `PAN_G2_ISEL` 3899647 和 272335103。两组都应得到 `VINPUT_RESULT programs=4 bad=0`，随后看到 `dual matched` 和 `shadow matched`。若顶点测试失败，保留原结果，再用 `VINPUT_REBIND_STRIDES=1 sh gfx_wait_check.sh <Android驱动绝对路径>` 隔离动态步长状态复用。此时仅在启用动态步长的绘制前重绑全部顶点缓冲，随机输入与 CPU 参考不变。默认不设置该变量，设为 0 也会触发重绑。
- 几何着色器和细分着色器：`vulkan_gstess <驱动.so> <输出文件> [用例]`（`tools/gstess-build.sh`），我们的 Android 库要带 `PANVK_G2_GS=1 PANVK_G2_TESS=1`；再对原厂跑一次，`vulkan_gstess cmp <a> <b>` 逐像素比。预期只有 `count` 用例不同，那是原厂和它自己的 `multi` 不一致（2.72 §7）。
- Transform feedback 用 `tools/xfb-build.sh` 构建。测试我们的 Android 库时运行 `PANVK_G2_XFB=1 PANVK_G2_ROBUST_IMAGE2=1 PANVK_G2_GS=1 PANVK_G2_TESS=1 vulkan_xfb <驱动.so> <输出文件>`。[测试程序](../vulkan_xfb.c) 创建设备时同时请求几何和曲面细分着色器，漏掉后两个开关会使 `vkCreateDevice` 返回 `VK_ERROR_FEATURE_NOT_PRESENT`（−8）。§200 与上版对照 220/220 项一致。对原厂另跑一次 `vulkan_xfb <驱动.so> <输出文件>`，用 `vulkan_xfb cmp <原厂> <我们的>` 比较。预期 `bad=12/220`，都是原厂不合规范（2.72 第 13 条）。
- 图像越界：`vulkan_imgrobust <驱动.so>`（`tools/imgrobust-build.sh`），开关同上，预期 224 组全过。
- 逐采样着色：`vulkan_sampleid <驱动.so> [输出文件]`（`tools/sampleid-build.sh`），预期 `SID_RESULT bad=0/24`，不用和原厂比。
- 平板的 toybox：`gunzip -f` 覆盖旧文件时不截断，旧文件更大就会留下尾巴，md5 对不上，先 `rm` 再解压；`grep` 里的 `\|` 不可靠，用 `grep -E`。
- 图层渲染（`gl_Layer`、`gl_ViewportIndex`）：`vulkan_layer <驱动.so> [用例数=50] [种子=1]`（`tools/vulkan_layer-build.sh`），实例化绘制各进一层，2D 数组和 3D 图像都有，CPU 算出每层每个像素；原厂 0 错，exp303 到 exp397 几乎全错（2.70 §52）。
- 新构建进游戏之前：[seq526.sh](../device/chains/seq526.sh) `<标签>`（约 25 分钟），依次跑 `vulkan_vinput`、`vq.sh`、`fzn.sh`，`BAD=<已知会错的标签>` 先证明 `vulkan_vinput` 抓得到。`fzn.sh` 的对照里 `BARRIER_SKIP=8` 和 `IDVS_EARLY=6` 用这批种子几乎从来不出错，不代表漏检。
- 换推荐驱动前的一次验收：[seq571.sh](../device/chains/seq571.sh) `<标签> <Eden 里的包名>`。合成测试约 15 分钟（`SYN=0` 跳过），`gates.sh` 约 30 分钟（`GATES=0` 跳过），再装进 Eden，《宝可梦》、LIVE A LIVE、Metal Dogs 压缩开和关各两分钟（`GAMES` 选），最后卡比 `KMIN`（默认 10）分钟；结果在 `sgtotk/seq571.txt`。
- 最终构建的合成测试加长跑：[seq534.sh](../device/chains/seq534.sh) `<标签>`。先跑 `vulkan_layer`、`vulkan_bigtiler`、`vulkan_alias`、`vulkan_afbcsto`（`PANVK_G2_AFBC_STORAGE` 0、2、3 要 0 错，1 是负对照，必须出错）和整个 `seq526.sh`；再打开 Eden 的异步 GPU 模拟，跑宝可梦 exp303（旧闪退的对照）12 分钟、待测构建 25 分钟、Metal Dogs 12 分钟，数日志里超过 32 个描述符的 push set。`SYN=0`、`SOAK=0` 跳过其中一半。
- 某个设置省不省电：[pwrab.sh](../device/chains/pwrab.sh) `<名字> <组>...`，每组设置（逗号分隔，`-` 表示不加）在热机的 CPU 上限下跑卡比站立加走动各 3 分钟，打印帧率、迟到帧、GPU 频率、充电器加电池的功率。头尾放同一组，看机器变热的影响。
- 录制线程的 CPU：[seq523.sh](../device/chains/seq523.sh) `<旧> <新>` 在限频下站立比较各线程占用（A B B A），并给新构建记调用栈；[seq524.sh](../device/chains/seq524.sh) 先跑 `fzn.sh`，全对才比较。调用栈用 `python3 tools/cpuprof_calls.py <calls.txt.gz> --so <没 strip 的驱动>`（在 WSL 里）按 Vulkan 命令统计。改过的函数没有 PGO 计数，会按普通优化编译，和带计数的旧构建比会吃亏，重采计数后再下结论。
- 共用内存：`vulkan_alias <驱动.so>`（`tools/alias-build.sh`），几张图像不加 `VK_IMAGE_CREATE_ALIAS_BIT` 轮流用一块内存，绑定图像会不会改坏那块内存，以及画完或录完命令缓冲之后别的图像才绑到同一块内存。共六项，几秒钟，`gates.sh` 里有。
- 带 storage 用途的压缩目标：`vulkan_afbcsto <驱动.so> [种子]`（`tools/afbcsto-build.sh`），每一步对这样的图像和禁止压缩的图像各做一遍，读回来必须一样。开关要一起扫：`PANVK_G2_AFBC_STORAGE=0` 应为 0；`=1` 必须有错，证明图像真的压缩了；`=2`、`=3` 应为 0，`PANVK_G2_RECORD_THREAD` 设成 1、2 也一样（exp409 起），日志里要有 `no longer compressed`，其中也要有 `(in a render pass)` 的。`=3` 会记住转换过的尺寸和格式，每种只转换一次，所以查转换要用 `=2`。
- 随机同步测试 `vulkan_syncfuzz <驱动.so> <起始种子> <程序数> [每个程序的条目数]`（`tools/syncfuzz-build.sh`）：随机程序加一个按 Vulkan 规范写的模型，出错的程序自动缩短并打印，`SYNCFUZZ_SAVE=<目录>` 存成 `<种子>.prog`，把种子写成 `@<文件>` 就反复重跑它。`SYNCFUZZ_SECONDARY`、`SYNCFUZZ_RESET`、`SYNCFUZZ_REPEAT`、`SYNCFUZZ_DEPTH` 分别加上 secondary 命令缓冲、GPU 重置事件、重复使用旧值、深度附件（D24S8、D32F，写入、按相等测试、清除、采样、拷贝）连同纯深度 pass 和两个颜色目标，`SYNCFUZZ_AREA` 让一部分 pass 只渲染一小块（`fzn.sh` 的 `more` 几档开前三个，`depth` 几档开深度；exp364 及更早的驱动不要开 `RESET`，会 GPU 重置）。其他开关见源码开头。改了屏障、等待、合并、清除或地址追踪之后都要跑：[fzn.sh](../device/chains/fzn.sh)（`T=<标签> S=<起始种子> N=<每种设置的程序数> sh fzn.sh`，输出 `sgtotk/fz/<标签>.txt`，约每秒 30 个程序，`N=3000` 约 35 分钟）跑 19 种设置，全部要 `bad=0`；后面是负对照，应当出错的有哪些见 2.70 §49。换一个没用过的起始种子才有新程序。只跑一批用 [fz.sh](../device/chains/fz.sh)，它把正在试的开关都固定住，不受属性影响。原厂驱动可以直接跑（`/vendor/lib64/hw/vulkan.mali.so`），用来判断是模型错还是驱动错；但加了 `SYNCFUZZ_SECONDARY=3` 时原厂自己 600 个程序也错 9 个（屏障链经过没有工作的阶段，例如 CS→VS 再 VS→ALL），这时原厂出错不能说明模型错。它测不出漏掉的缓存失效，`vulkan_vtdep` 仍要跑。
- 屏障和地址追踪（`PANVK_G2_VT_TRACK`、`BARRIER_*`）：[chain390.sh](../device/chains/chain390.sh) `<标签> "<值>..."` 跑 `vulkan_vtdep`（`tools/vtdep-build.sh`），每个值单跑一次、8 个进程同时跑一次；`<值>/1`、`<值>/2` 把每帧切成更多命令缓冲。全部要 0 错，负对照 `skip6` 必须出错。`VTDEP_PUSH=1` 改用 push 描述符绑定（Eden 的绑法）。`VTDEP_EVENT=5` / `6` 用源和目的都是全部阶段的 SetEvent + WaitEvents 代替屏障（Eden `WaitForIdle` 的做法，新旧两种接口）。`mrg-full` 先用六组不相干的拷贝和 pass 把令牌占满，再改写前一个 pass 还在读的内存。编译要在装了 NDK 的 WSL 发行版 `Ubuntu-26.04` 里跑；编完 `tools/vtdep_spv.h` 只是重新生成，不用提交。写入方有计算、片元、拷贝、经图像的拷贝和 `vkCmdFillBuffer`（fill 只配读第 8 个字的读取方）（2.70 §47、§48）。
- **限制每帧的命令缓冲数（2.72 §190）**。用下文的 `VTDEP` 和 `DRIVER` 路径运行 `VTDEP_MAX_CBS=4 PANVK_G2_BATCH_SPLIT=1 "$VTDEP" "$DRIVER" 2 3000 1`，末位 1 将同帧命令缓冲一次提交。上限可取 1–66，默认 66。改用 5 检查超过四个缓冲时的回退，两档都与开关为 0 对照，要求 `VTDEP_RESULT bad=0`。另开 `PANVK_G2_DIAGNOSTICS=1` 查 `batch_split cb=` 命中记录。
- **计算写图后的直接和间接采样（2.72 §156）**。将 `VTDEP` 和 `DRIVER` 分别设为同平台的 [vulkan_vtdep](../vulkan_vtdep.c) 可执行文件和驱动库路径。`VTDEP_ONLY=75` 单跑 `mrg-cinv`，每帧 32 步，每步直接派发两次写图，每次写完都采样。`VTDEP_CINV_INDIRECT=0` 直接派发采样，`1` 从参数缓冲区间接派发，`2` 在间接派发时每隔一步把第二次采样的 X、Y 或 Z 工作组数设为零，结果应保留第一次采样的值。不设该变量时直接派发采样，不输出逐帧计时。

  ```sh
  for mode in 0 1 2; do
    VTDEP_ONLY=75 VTDEP_CINV_INDIRECT="$mode" "$VTDEP" "$DRIVER" 3 20000 0 || exit 1
  done
  ```

  三帧校验每档应有 `mrg-cinv bad=0/96` 和 `VTDEP_RESULT bad=0`。宿主三档均为零错，故意改错间接参数偏移的负对照检出 48/96 步错误。

  `VTDEP_CINV` 行的 `submit_wait_us` 用 `CLOCK_MONOTONIC_RAW` 从本帧首次 `vkQueueSubmit` 前计到 `vkWaitForFences` 返回，含绘制和回读拷贝，不含命令录制和 CPU 校验。`samples=64` 是录入的采样命令数，模式 2 只有 48 次非空。测性能时增加帧数，固定迭代数和命令缓冲切分方式，按相同模式和频率比较帧耗时中位数。

- 提交顺序和 multiview：`vulkan_order <驱动> [order|view|all|lost] [次数]`（`tools/order-build.sh`），结尾要是 `ORDER_RESULT PASS`。改动提交、fence 或顶点输入寄存器后跑；`lost` 要带 `PANVK_G2_DIAGNOSTICS=1 KBASE_CSF_TEST_LOST=20`（2.69 §137）。
- 屏障和写回相关的开关：在 8 个进程的负载下跑 `vulkan_unatt` 各模式，单跑回归看不出问题。
- **分平面深度和模板（2.72 §145）**。在仓库根目录用 `sh tools/zs-build.sh` 生成 `tools/build/bin/vulkan_zs`。设备端运行 `./vulkan_zs "$DRIVER" -1 -1 -1 2`，默认 64×48，遍历 4 种布局、8 种比较、29 组 flags，各跑两次。新增 192（关闭深度测试，通过时递增模板）和 194（另加 discard）。实机 `PANVK_G2_PASS_MERGE=0/1` 与 `PANVK_G2_UNUSED_ATT=3/35` 四种组合各 1856 例零错误。

  ```sh
  ZS_TIMING=1 PANVK_G2_PASS_MERGE=0 PANVK_G2_UNUSED_ATT=35 ./vulkan_zs "$DRIVER" 0 1 192 16
  ```

  对照组用 `PANVK_G2_UNUSED_ATT=3`，另将 192 分别换成 1（深度只读）、0（深度可写）、64（深度与模板都用）、4224（只做模板 EQUAL，保留原值）。4096 表示模板等于初始值 0x20 时通过，不能与 4、8、64 组合。计时模式要求指定单一布局、比较和 flags，因 SSBO 着色器行距固定为 64 像素，flags 不能含 256。在 1280×736 下用第二个 pass 前后的 `BOTTOM_OF_PIPE` 时间戳输出 `ZS_TIME` 的 `gpu_us`，仍逐像素核对。追踪中 `endpass` 的 `zsusemask` 表示使用情况，`zsskipstore`、`zsskipload` 分别表示拟跳过的写回和预载（深度 2、模板 4）。合并等后续处理会影响实际发出的命令，单看候选掩码不能确认已跳过。

  §146 单测录制开销时关闭录制线程，每种 flags 跑 56 轮。每轮只测调用线程录制 2048 次 `vkCmdDraw` 的 CPU 时间（`ZS_RECORD thread_ns`），不提交、不回读。绘制数范围 1–65536，须指定单一布局、比较和 flags，不能带查询位 32，也不能与计时或重复 pass 模式混用。

  ```sh
  for flags in 1 4224 64; do
    PANVK_G2_RECORD_THREAD=0 ZS_RECORD_DRAWS=2048 ./vulkan_zs "$DRIVER" 0 1 "$flags" 56
  done
  ```

  验证合并时在上面的 `ZS_TIMING=1` 命令中加入 `ZS_REPEAT_PASS=1` 或 `2`，保持 `PANVK_G2_UNUSED_ATT=35`，分别测 `PANVK_G2_PASS_MERGE=0` 和 `1`。时间戳隔开准备段，覆盖两个 LOAD pass。模式 1 用 flags 1 或 4224，第二遍沿用绑定。模式 2 只接受 4224，先只读深度，再切管线只读模板。两端实测关合并时有两条 `unused_applied`，开合并时有一条。合并后模式 1 跳过未使用的一面，模式 2 两面都要预载。`unused_applied` 在重写描述符后记录，不能据此推算物理带宽。
- **写深度后 demote 与精细导数（2.72 §201）。** 在仓库根目录运行 `ZS_DERIV=1 sh tools/zs-build.sh`，另生成 `tools/build/bin/vulkan_zs_deriv`。此变体要求 Vulkan 1.3 和 `shaderDemoteToHelperInvocation`。[片元程序](../fixtures/zs.frag) 在写出深度后按条件执行 demote，再检查相邻调用参与的 `dFdxFine`、`dFdyFine`。Android 上分别关闭和开启 `PAN_G2_NO_ATEST` 位 4，固定单采样、关闭 alpha-to-coverage。将 `DRIVER` 设为待测驱动库，在设备端运行

  ```sh
  for mode in 0 16; do
    for flags in 34 102 42 290 -1; do
      PAN_G2_LATENCY=0 PAN_G2_NO_ATEST="$mode" ./vulkan_zs_deriv "$DRIVER" -1 -1 "$flags" 2
    done
  done
  ```

  前两个 `-1` 遍历深度布局和比较方式。34 同时启用丢弃与遮挡查询，102 和 42 加入不同的模板更新，290 在丢弃前执行 SSBO 原子写，检查有副作用时保留原路径。flags 为 `-1` 时跑内置组合。核对 `ZS_FEATURES` 中的 `demote=1 deriv=1 samples=1 a2c=0`，单独检查 `ZS_SKIP` 记录。
- 单个 shader：`vulkan_fsrun <驱动> <spv> <宽> <高> <帧数> [格式]`，`FSRUN_PASSES`、`FSRUN_DUMP` 等见源码开头。数值检查的例子：`fixtures/fsrun_logexp.frag` 加 `fsrun_logexp.py`。原厂驱动不要跑用到 set 1 资源的 TOTK shader（GPU 缺页）。

  **反向深度与局部清除（2.72 §201）。** 单采样图形回放设 `FSRUN_DEPTH=1` 启用 D32 深度测试和写入。默认清到 1 并用 `LESS_OR_EQUAL`，加 `FSRUN_DEPTH_REVERSE=1` 改为清到 0 并用 `GREATER_OR_EQUAL`。设 `FSRUN_DSCLEAR=1` 或 `2` 时颜色初始为零，视口深度固定为 0.5，分别在绘制前或绘制后仅清除左侧全高矩形的深度。仅在这两种模式下可用 `FSRUN_DSCLEAR_WIDTH` 指定宽度（1 到图宽，默认图宽整除 2），用 `FSRUN_DSCLEAR_DEPTH` 指定有限深度值（0 到 1，默认 0.25）。

  [整图检查](../analysis/check_fsrun_mesh.py) 用 32×16 双实例绘制验证两种顺序。例如 `FSRUN_DEPTH=1 FSRUN_DEPTH_REVERSE=1 FSRUN_DSCLEAR=1 FSRUN_DSCLEAR_WIDTH=28 FSRUN_DSCLEAR_DEPTH=0.75` 时左侧 28 列保持零，换成 `FSRUN_DSCLEAR=2` 时已写入的颜色不变。
- **复用进程做配对测试（2.72 §90）**。在 POSIX 环境用 [fsrun_pair.py](../analysis/fsrun_pair.py) 分别启动 `old.so` 和 `new.so`。先启动 `counter_timeline`，让 `perf.bin` 覆盖所有计时窗口，采样结束后再汇总。片元示例用 §88 的 `p3-15.spv`。

  ```sh
  export FSRUN_ROBUST=1 FSRUN_TEX_SIZE=256x256 FSRUN_PASSES=4
  python3 fsrun_pair.py --case p3-15 --pairs 10 -- /absolute/vulkan_fsrun '/path/{mode}.so' p3-15.spv 1024 768 140 >out.log
  python3 fsrun_summary.py out.log perf.bin --graphics --paired-baseline old
  ```

  脚本自动设 `FSRUN_STREAM=1`，每侧默认预热一轮。每轮复用程序与管线，重新提交初始化、工作和回读命令。对需恢复初值的文件型 SSBO 设 `FSRUN_RESET_s<S>b<N>=1`，如 `FSRUN_RESET_s0b9=1`。需要加载器时用包装脚本以 `exec` 启动测试程序，保留标准输入输出。默认等待响应 90 秒，超时退出。每对交替先后顺序，换序前插入另一进程的一轮，避免同进程连跑。预热和插入轮均校验哈希，排除在汇总外。检查 `dropped_pairs` 和 `by_first`，按先跑的版本比较配对差（new 减 old）。计算负载省略 `--graphics`。

  **跨进程复测（2.72 §101）**。将上例的 `--pairs 10` 换成 `--sessions 4 --pairs 12`，总共 12 对，分 4 组，每组 3 对。`--sessions N` 默认 1，最多等于总对数。各组均分，余数由靠前的组各多测一对。每组重建并预热两个进程，组间反转启动顺序和首对先测的版本。多组时用 `用例名@1`、`用例名@2` 等分别汇总，所有组的输出哈希必须一致。先比较各组的变化方向，再看全部配对的中位数。

  **多附件回读（2.72 §125、§128）**。图形回放用 `FSRUN_RT` 选择计算哈希和导出数据的颜色附件，默认 0，数字索引为 0–7 且小于实际附件数。单采样可设 `FSRUN_RT=all`，按附件顺序无填充拼接后计算哈希并导出。各附件起始偏移须同时按 4 字节和自身 texel 大小对齐，否则拒绝。MSAA 仍逐张指定数字索引，计时外解析所选附件。`python3 fsrun_summary.py out.log perf.bin --targets 2 --paired-baseline old --paired-metrics` 要求各窗口恰有两个颜色附件，按 pass 汇总。`--targets` 可取 1–8，单用 `--graphics` 仍要求一个附件。计算回放取消 `FSRUN_RT`，不传上述图形参数。

  **颜色写掩码回归。** `FSRUN_WRITE_MASK` 仅用于图形管线，默认每个颜色附件为 15。显式指定时，按附件顺序各给一个 0–15 的十进制数，逗号分隔，R/G/B/A 对应的掩码值分别为 1/2/4/8。不同附件使用不同掩码要求 `independentBlend`。本例关闭混合、逻辑操作和 alpha-to-one。用 `FSRUN_CCLEAR=1` 初始化未写入的通道，并保留左半屏清屏值。

  在空目录编译[分层顶点程序](../fixtures/fsrun_colormask.vert)和[片元程序](../fixtures/fsrun_colormask.frag)。每个平台使用同一批 SPIR-V，设 `FSRUN` 为支持写掩码的回放程序，`DRIVER` 为对应驱动库，`tag` 依次用 `old`、`new`、`lvp`（主机 llvmpipe）。

  ```sh
  glslangValidator -V "$REPO/tools/fixtures/fsrun_colormask.vert" -o vert.spv
  glslangValidator -V -DLAYERS=1 "$REPO/tools/fixtures/fsrun_colormask.frag" -o frag.spv
  glslangValidator -V -DLAYERS=1 -DMRT=1 "$REPO/tools/fixtures/fsrun_colormask.frag" -o mrt.spv
  (
    set -e
    export FSRUN_VS=vert.spv FSRUN_VERTICES=18 FSRUN_CCLEAR=1
    FSRUN_WRITE_MASK=1 FSRUN_DUMP="$tag-r" "$FSRUN" "$DRIVER" frag.spv 160 81 1 100
    for m in 3 1; do
      FSRUN_WRITE_MASK=$m FSRUN_DUMP="$tag-rg$m" "$FSRUN" "$DRIVER" frag.spv 160 81 1 83
    done
    FSRUN_RT=all FSRUN_WRITE_MASK=1,3,5 FSRUN_DUMP="$tag-mrt" "$FSRUN" "$DRIVER" mrt.spv 160 81 1 100 83 37
  )
  ```

  格式 100 的掩码 1 和格式 83 的掩码 3 覆盖全部实际通道。格式 83 改用 1 时，G 须保留清屏值。多附件的第三张仅写 R、B。将三套完整回读放在同一目录，执行 `(set -e; for i in r rg3 rg1 mrt; do cmp "old-$i" "new-$i"; cmp "lvp-$i" "new-$i"; done)`，逐字节核对整图。

  **小三角形与多附件分块（2.72 §193）。** 在空目录编译[网格顶点程序](../fixtures/fsrun_grid.vert)和[片元程序](../fixtures/fsrun_grid.frag)。[网格生成函数](../fixtures/fsrun_grid.glsl)按顶点序号逐层铺满画面，每格两个三角形，顶点数为 `6 × GRID_X × GRID_Y × 层数`。示例用三层、深度测试和 6 个 RGBA8 附件。同步两份 SPIR-V 后，设 `FSRUN` 和 `DRIVER` 为对应平台的回放程序和同一份驱动。

  ```sh
  glslangValidator -V -DGRID_X=64 -DGRID_Y=36 "$REPO/tools/fixtures/fsrun_grid.vert" -o grid.vert.spv
  glslangValidator -V -DTARGETS=6 "$REPO/tools/fixtures/fsrun_grid.frag" -o grid.frag.spv
  (
    set -e
    export FSRUN_VS=grid.vert.spv FSRUN_VERTICES=41472 FSRUN_DEPTH=1
    for mode in 0 1; do
      PANVK_G2_WIDE_TILE="$mode" FSRUN_RT=all FSRUN_DUMP="grid-$mode.bin" \
        "$FSRUN" "$DRIVER" grid.frag.spv 317 201 1 37 37 37 37 37 37
    done
    cmp grid-0.bin grid-1.bin
  )
  ```

  计时保留相同的顶点、附件和深度设置，去掉 `FSRUN_DUMP` 和 `FSRUN_RT`，宽、高、帧数改为 `960 540 22`。用 `fsrun_pair.py` 交错两档，固定 6 个附件用 `fsrun_summary.py --targets 6`。一轮混合多种附件数可用 `--targets mixed`，同一用例跨模式、预热和各个 `@N` 会话须保持相同附件数。对比同频窗口的提交耗时、`GPU_ACTIVE` 和 `FRAG_PTILES`，不能按有效 tile 大小推算物理块数。

  `TARGETS` 可取 1、3、6、8，格式参数个数须与之相同。片元编译加 `-DCUTOUT` 可按层丢弃部分像素，回放配合 `FSRUN_BLEND=over` 让附件初始值为零。4× MSAA 用 `FSRUN_SAMPLES=4`，取消 `FSRUN_DEPTH`，按数字索引逐个设置 `FSRUN_RT` 回读，不能用 `all`。单附件和多采样用于验证开关未命中的路径。

  **常量 alpha 混合回归（2.72 §188）。** `FSRUN_BLEND` 默认不设，关闭混合。图形回放可选 `over`（预乘）、`straight`（非预乘）或 `add`（相加），所有颜色附件都须支持混合。在空目录编译[分层顶点程序](../fixtures/fsrun_colormask.vert)和[片元程序](../fixtures/fsrun_alpha_one.frag)，同步后为每个平台准备独立目录。设 `FSRUN` 和 `DRIVER` 为对应的回放程序和驱动库。

  ```sh
  glslangValidator -V "$REPO/tools/fixtures/fsrun_colormask.vert" -o layers.spv
  for variant in ONE HALF DYNAMIC MRT; do
    glslangValidator -V -D"$variant"=1 "$REPO/tools/fixtures/fsrun_alpha_one.frag" -o "$variant.spv"
  done
  (
    set -e
    export FSRUN_VS=layers.spv FSRUN_VERTICES=18 FSRUN_DRAWS=1 FSRUN_CCLEAR=1
    export PANVK_G2_DIAGNOSTICS=1 MESA_SHADER_CACHE_DISABLE=true
    for spec in ONE-over-37-15 ONE-over-44-15 ONE-straight-37-15 ONE-straight-44-15 \
                ONE-over-43-15 ONE-straight-43-15 ONE-over-37-7 ONE-over-43-7 ONE-add-37-15 \
                HALF-over-37-15 DYNAMIC-over-43-15 DYNAMIC-straight-37-15 MRT-over-37,43-15,15; do
      IFS=-; set -- $spec; unset IFS
      shader=$1; export FSRUN_BLEND=$2 FSRUN_WRITE_MASK=$4 FSRUN_RT=0
      if [ "$shader" = MRT ]; then export FSRUN_RT=all; fi
      IFS=,; set -- $3; unset IFS
      for samples in 1 4; do
        if [ "$shader" = MRT ] && [ "$samples" = 4 ]; then continue; fi
        tag=$spec-$samples
        for mode in 0 1; do
          export PANVK_G2_TRACE_FILE="$PWD/$tag-$mode.log"
          : > "$PANVK_G2_TRACE_FILE"
          PANVK_G2_ALPHA_ONE=$mode FSRUN_SAMPLES=$samples FSRUN_DUMP="$tag-$mode.raw" \
            "$FSRUN" "$DRIVER" "$shader.spv" 256 256 1 "$@"
        done
        cmp "$tag-0.raw" "$tag-1.raw"
      done
    done
  )
  ```

  每次绘制六层。查 `alpha_one` 日志，只有单采样、常量 1、全掩码、`over` 或 `straight` 且格式为 37、44 或 43 的附件可命中。格式 43 为 sRGB，须保留固定功能混合的舍入。这个 MRT 用例中只有第一个附件命中，第二个使用动态 alpha。两端共 50 对整图逐字节一致，命中 14 次。另用 96322 原片元程序配合自制顶点程序的 14 对回读也一致。

  另用[舍入边界程序](../fixtures/fsrun_alpha_edge.frag)检查线性与 sRGB 的半个量化步长附近以及超出 [0,1] 的颜色。编译为 `edge.spv`，使用默认全屏三角形，256×256、单采样、一次绘制。分别在格式 37 和 43 上用 `over` 和 `straight` 各比一次开关前后的原始回读。

  **按用例汇总配对变化（2.72 §115）**。平板运行 `python3 fsrun_summary.py out.log perf.bin --paired-baseline old --paired-metrics >brief.json`，可加 `--window-totals`。将 `old` 换成日志中的基线名。工具按用例合并 `case@N` 各组保留的配对，要求实验档、帧数、pass 数和输出哈希一致。`paired_metrics[].metrics` 对 `submit_us` 和各具名计数分别剔除基线为零的对，报告有效对数 `pairs`、下降对数 `lower`、逐对百分比变化的中位数 `median_pct` 及按先测版本分组的中位数 `by_first`。

  2.72 §142 起另报外存写入量及停顿、LSC 读写、DVS 和 varying 计数。图形回放加 `--graphics --paired-metrics` 及 `--paired-baseline old`，可看 `position_wait_per_warp`（位置等待 / 位置 warp）和 `tiler_cycles_per_triangle`（分块活跃周期 / 三角形）。任一侧分母为零时跳过该对的相应比值。

  计算回放用 `--paired-baseline old --paired-metrics`，不加 `--graphics`。§185 新增 `tasks_per_job`（`ITER_COMP_TASK_COMPLETED / ITER_COMP_JOB_COMPLETED`）和 `compute_cycles_per_warp`（`ITER_COMP_ACTIVE / COMPUTE_WARPS`）。每侧先按窗口总量求比值，再计算配对变化。任一侧分母为零或基线比值为零时跳过该指标。

  计算回放另报双方 `ITER_FRAG_ACTIVE=0` 的 `no_fragment_pairs`。仅当部分配对符合时，才另列 `no_fragment_metrics`。全部符合直接看 `metrics`，零对则缺少无片元对照。`--graphics` 不做该筛选。计算测试前可在静态页面先测空闲活动，无片元活动和下述频率匹配两项分别统计，不自动取交集。

  **按窗口平均频率筛选（2.72 §143）。** `python3 fsrun_summary.py out.log perf.bin --graphics --paired-baseline old --paired-metrics --clocks clocks.json >brief.json`。计算回放去掉 `--graphics`。频率文件是非空 JSON 数组，每条为 `[start_ns, core, top, ddr, end_ns]`，五项均为非负整数。读数起止取与回放相同的 `CLOCK_MONOTONIC_RAW` 纳秒时间戳，按开始时间严格递增，各次读取不得重叠。

  从本次采样开始到下次采样开始沿用本次读数，按与窗口重叠的时长加权，首尾裁到窗口边界。须覆盖整窗且至少有 4 段，采样起点间隔 ≤5 ms、单次读取 ≤0.8 ms，三项频率均非零。配对双方 GPU core、top 和 DDR 的均值差各不超过该项较高均值的 5% 才入选，不能据此认定全程同频。`paired_metrics[].clock_matched` 另列入选对数 `pairs`、采样不完整对数 `incomplete`、超差对数 `outside_band` 和入选对的 `metrics`。原有全量配对统计保留。

  **小幅变化的复核（2.72 §152）**。[fsrun_summary.py](../analysis/fsrun_summary.py) 按采样区间中点把整段计数归入窗口，首尾跨界的样本会引入误差。保持每帧工作量和采样周期不变，两档同步增加每个窗口的帧数，让每窗覆盖更多采样区间。带 `--paired-metrics --clocks` 时，`clock_matched` 允许三路均频各差 5%，`clock_steady` 只保留两窗内核心、顶层和 DDR 各自稳定且两侧读数相同的配对。分别报告入选对数和两种先后顺序的结果。采样之间仍可能短暂变频。同频样本不足时，不能仅凭 5% 筛选结果认定提速。

  **优先回传窗口摘要（2.72 §93）**。在平板执行 `python3 fsrun_summary.py out.log perf.bin --graphics --paired-baseline old --window-totals >brief.json`，计算负载去掉 `--graphics`。将各批 JSON 打成压缩包经 Resilio 回传。按开始时间排列的 `windows` 只保留有效窗口，`counters` 去掉每条采样记录开头的两个时间戳，按 `Mali G2.xml` 的四个硬件块依次存放 512 项计数总和。各项除以同窗口的 `dispatches`（帧数 × 每帧 pass 数）即可换算为每次派发或每个 pass 的值。保留平板上的 `perf.bin`，需要分析窗口内变化时再取原始流。
- **同条件显式纹理采样复用（2.72 §86）**。在仓库根目录依次令 `i` 为 0 至 5，执行 `glslangValidator -V -DCASE="$i" tools/fixtures/fsrun_guarded_lod.frag -o "$i.spv"`。将六个模块、Linux 版 `vulkan_fsrun` 和两版驱动 `old.so`、`new.so` 放进平板同一空目录。以应用 UID 进入该目录，设好 glibc 加载器 `$ld` 和库目录 `$L`。CASE 0 可复用，1–5 分别改变回退值、条件、坐标、通道和纹理。

  ```sh
  set -e
  export MESA_SHADER_CACHE_DISABLE=true FSRUN_ROBUST=1 FSRUN_TEX_MODE_b1=1
  for i in 0 1 2 3 4 5; do
    for m in old new; do
      FSRUN_DUMP="$i-$m.raw" "$ld" --library-path "$L" "$PWD/vulkan_fsrun" "$PWD/$m.so" "$i.spv" 128 64 1
    done
    cmp "$i-old.raw" "$i-new.raw"
  done
  ```

  计时只跑 `0.spv 1024 768 160`，设 `FSRUN_WINDOW=1 FSRUN_PASSES=4 FSRUN_TEX_SIZE=256x256`，新旧交错配成 6 对。每行 `FSRUN_WINDOW` 前加 `guard old` 或 `guard new`，保留对应的 `FSRUN_RESULT`。用 `python3 fsrun_summary.py runs.log perf.bin --graphics --paired-baseline old` 汇总同期 `counter_timeline` 计数。每帧的提交加等待时间和每个 pass 的计数分开看。
- **纹理读取与寄存器压力（2.72 §88）**。在仓库根目录执行 `glslangValidator -V -DSTRIDE=3 -DLIVE=15 -DSECOND=3 -DCHANNELS=wxyz tools/fixtures/fsrun_tex_pressure.frag -o p3-15.spv`。文件名 `pA-B` 对应上述四个宏取值 `A B 3 wxyz`，`qA-B-C` 取 `A B C wxyz`，`wA-B-C` 取 `A B C xyzx`。按此生成 `p1-14 p3-15 p9-15 q1-13-7 q3-14-5 q5-12-2 w3-12-1`。沿用上面的比图命令，把循环列表换成这七个名称，取消 `FSRUN_TEX_MODE_b1`，设 `FSRUN_TEX_SIZE=256x256`。只对 `p3-15 q3-14-5 w3-12-1` 分别测 `640 384 80`（3 个 pass）和 `1024 768 140`（4 个 pass），各交错 6 对，汇总时将 `guard` 换成对应名称。
- **辅助片元的纹理读取（2.72 §94）**。在仓库根目录用 `glslangValidator -V tools/fixtures/fsrun_helpers.vert -o grid.spv` 编译网格，再用 `glslangValidator -V tools/fixtures/fsrun_helpers.frag -o fetch.spv` 编译片元。片元默认 fetch，加 `-DGATHER` 切换到 gather。两种操作分别测试默认、`-DDERIVATIVE`、`-DIMPLICIT_LOD`，各存为不同文件。默认只有第一次读取参与导数，后两种让四次读取均参与导数或隐式 LOD。

  设 `FSRUN_ROBUST=1 FSRUN_TEX_SIZE=256x256 FSRUN_VS=grid.spv FSRUN_VERTICES=196608`，渲染 512×256。去掉 `FSRUN_VS` 和 `FSRUN_VERTICES` 即为全屏三角形对照。测分散读取时给默认 fetch 和 gather 各加 `-DSCATTER`，设 `FSRUN_TEX_SIZE=1024x1024`，目标用 1024×512 或 1536×768。先以 1 帧回读比图，再设 `FSRUN_PASSES=4` 按 §90、§93 配对汇总。

  与 llvmpipe 逐字节对照时，给 6 个非 SCATTER 网格用例提供同一份 256×256、逐行紧排的 RGBA16F 纹理。像素 `(x,y)` 取 `(x/256, y/256, ((x*y+17)%256)/256, ((x^y)%128)/128)`，其中 `^` 为按位异或，除法用浮点。两侧均设 `FSRUN_NEAREST_s0b0=1 FSRUN_TEX_FILE_s0b0=dyadic.bin`。
- **绘制录制计时（2.72 §78）**。用片元 SPIR-V，关闭驱动录制线程。`FSRUN_RECORD=1` 只计每个 pass 的 `vkCmdDraw` 循环消耗的调用线程 CPU 时间，录完即退出，不提交这些绘制。平板 glibc 示例中，`$ld` 和 `$L` 分别是加载器和库目录。

  ```sh
  PANVK_G2_RECORD_THREAD=0 MESA_SHADER_CACHE_DISABLE=true FSRUN_ROBUST=1 \
    FSRUN_RECORD=1 FSRUN_PASSES=96 FSRUN_DRAWS=2048 \
    FSRUN_RECORD_KHZ=/sys/devices/system/cpu/cpufreq/policy4/scaling_cur_freq \
    taskset 40 "$ld" --library-path "$L" "$FSRUN" "$DRIVER" "$SPV" 32 16 1
  ```

  本机 `taskset 40` 绑到 CPU6，对应 `policy4`。换设备需核对核心和频率文件。`FSRUN_RECORD_KHZ` 可省略，此时两个频率字段均为 0。新旧版交错运行，每次跳过前 16 个 pass，按 `thread_ns / draws` 比较每次绘制的纳秒数。采频时只保留 `start_khz` 和 `end_khz` 相等的样本，按频率分组，端点相同仍可能在循环内变频。

  每个负载单独保存标准输出，每次调用前向日志写一行 `old` 或 `new`，相邻两次各用一个版本。开启采频时用 `python3 tools/analysis/fsrun_record.py coord.log --passes 96 --skip 16` 复算。每档列出两个版本的中位数和相邻进程的配对变化。配对统计要求双方在该档各有至少 4 个样本，可用 `--min-samples` 调整。

  **逐次重绑描述符集（2.72 §180）。** `FSRUN_REBIND=1` 在每次绘制前交替绑定两套描述符，首套用原 UBO，另一套仅翻转副本首字节的最低位。跨 pass 延续顺序。仅支持恰有一个非动态 UBO 描述符的图形绘制，不能设 `FSRUN_SET`、`FSRUN_UBO_RANGE` 或其逐绑定覆盖，也不能只编译。未设或设为 0 时沿用原绑定方式。

  在空目录编译[同一份 GLSL](../fixtures/fsrun_rebind.glsl) 的三个模块。同步后在新 shell 中先回读，不指定 UBO 文件，使用默认全零输入。

  ```sh
  src="$REPO/tools/fixtures/fsrun_rebind.glsl"
  glslangValidator -V -S frag "$src" -o frag.spv
  glslangValidator -V -S vert -DVERT=1 "$src" -o vert.spv
  glslangValidator -V -S frag -DSHARED=1 "$src" -o shared.spv
  (
    set -e
    export FSRUN_REBIND=1 FSRUN_ORDERED=1 FSRUN_DRAWS=3
    for m in frag shared; do
      if [ "$m" = shared ]; then export FSRUN_VS=vert.spv FSRUN_VS_SHARED=1; fi
      for p in 1 2; do
        FSRUN_PASSES=$p FSRUN_DUMP="$m-$p.raw" "$FSRUN" "$DRIVER" "$m.spv" 8 8 1 37
      done
    done
  )
  ```

  两种管线的整图都应在绘制总数为奇数时全红、偶数时全绿。共享布局用顶点和片元阶段分别控制红、绿通道。按上例计时时去掉 `FSRUN_DUMP`，保留对应的顶点设置，开启 `FSRUN_RECORD=1`。此时 `thread_ns / draws` 包括每次 `vkCmdBindDescriptorSets` 和 `vkCmdDraw`，关闭重绑时仍只计绘制循环。

  **只读 SSBO 的录制开销（2.72 §108）。** 在仓库根目录设定输出目录 `DIR`，运行 `python3 tools/fixtures/fsrun_draw_reads.py "$DIR"`。脚本用 `glslangValidator` 和 `spirv-val` 生成并验证 0、4、24 个只读缓冲区的三对顶点和片元程序。将 6 个 `.spv` 放到平板同一目录，令 `DIR` 指向该目录，`OLD` 和 `NEW` 指向两版 glibc 驱动库，在新日志目录运行。

  ```sh
  export PANVK_G2_RECORD_THREAD=0 MESA_SHADER_CACHE_DISABLE=true FSRUN_ROBUST=1
  export FSRUN_RECORD=1 FSRUN_VS_SHARED=1 FSRUN_PASSES=80 FSRUN_DRAWS=1536
  export FSRUN_RECORD_KHZ=/sys/devices/system/cpu/cpufreq/policy4/scaling_cur_freq
  for n in 0 4 24; do
    export FSRUN_VS="$DIR/r$n.vert.spv"
    for m in old new new old new old old new new old old new old new new old; do
      case "$m" in old) driver=$OLD ;; new) driver=$NEW ;; esac
      echo "$m" >>"r$n.log"
      taskset 40 "$ld" --library-path "$L" "$FSRUN" "$driver" "$DIR/r$n.frag.spv" 32 16 1 >>"r$n.log"
    done
  done
  ```

  分别用 `python3 tools/analysis/fsrun_record.py "r$n.log" --passes 80 --skip 16` 汇总三份日志。
- 缓冲越界：`vulkan_robust <驱动> [范围字节] [dynamic 0|1]`，`miss` 和 `spill` 必须是 0；`tools/device/robust.sh` 跑各种组合。改动边界检查或缓冲访问后跑。编译用 `tools/robust-build.sh`（同时编 `vulkan_bufbench`）。
- 缓冲访问和分支的耗时：`su -c sh bufbench.sh <标签[:环境变量=值...]>... vendor`，锁 979.2 MHz，退出时还原频率。`hash` 在不同驱动和设置间必须相同。全部跑完要几分钟，用 `setsid nohup` 放后台，不要让 adb 的超时打断它。`BUFBENCH_DUMP=<目录>` 只把每个用例的 pipeline cache 写到那里。
- 厂商驱动的硬件光流：`vulkan_optflow <驱动> [宽 高 r8|rgba8 网格 档位 [次数 [dx dy]]]`（`tools/optflow-build.sh`，自动找 WSL 里的 NDK），驱动用 `/vendor/lib64/hw/vulkan.mali.so`，要 `LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64`。默认填好 `costFormat`（厂商驱动不填就返回 -3，`OF_FILL=none` 复现）；档位用 2（MEDIUM），1 是 -3。默认的次数是同一对图连续算多次取平均，要单次耗时就把次数设成 1。其他开关见源码开头（2.70 §14）。
- 图像拷贝：`vulkan_copybench <驱动> <源宽> <源高> <目标宽> <目标高> [次数 [帧数]]`，`COPYBENCH_PATTERN=0/1/2`（噪声、平滑渐变、单色），`COPYBENCH_VERIFY=1` 读回核对（`bad_rows=` 必须是 0）。AFBC 布局假设的核对：`vulkan_afbcraw <驱动> <源宽> <源高> <目标宽> <目标高> <拷贝宽> <拷贝高> [sx sy dx dy]`，`bad=0`（2.70 §6）。
- **图像计算复制边界（2.72 §122）**。从仓库根目录运行 `cc -O2 -Wall -Wextra -Werror -Idriver/include tools/vulkan_copy_bounds.c -ldl -o copy_bounds`，执行 `PANVK_G2_AFBC_STORAGE=0 ./copy_bounds "$DRIVER"`。使用对应架构的 Linux ICD 或 Android HAL。源和目标各选 linear / optimal，四种组合均须报告 `bytes=1691264 bad_bytes=0`。覆盖多层错位、非整工作组范围、行距、未写区域及哨兵。
- **按布局计时**。分别设 `COPYBENCH_LAYOUT=linear` 和 `tiled`，两档均使用 STORAGE，后者为 optimal。省略变量保留原路径。另设 `COPYBENCH_FORMAT=41 COPYBENCH_VERIFY=1 PANVK_G2_AFBC_STORAGE=0`，Android 用 `vulkan_copybench "$DRIVER" 1280 720 1277 717 40 75`，glibc 用 `vulkan_copybench "$DRIVER" 512 256 512 256 56 80`。检查 `bad_rows=0`。`per_copy_us` 是各帧 GPU 时间戳差除以复制次数后取中位数。指定布局时另报 `COPYWINDOW` 的 `start_raw_ns` 和 `end_raw_ns`，用 `CLOCK_MONOTONIC_RAW` 对齐计数器，排除末尾校验回读。按计算作业数归一，检查前台动画和片元作业干扰。

### 整数颜色附件回读

遇到参考图不一致时可加 `TESEQ_DIAG=1`，标准错误中会显示首个错误像素的坐标和字节、错误区域及边缘计数。检查窄边清屏可用格式 37，宽度取 65 至 80，高度固定 64，再交换宽高。另测 321×257，确认第 6 至 8 步正确。

2.72 §153 起，[vulkan_teseq](../vulkan_teseq.c) 支持格式 101（`R32G32_UINT`）。Android 版可用 [fsrun-build.sh](../fsrun-build.sh) 构建。设 `TESEQ` 和 `DRIVER` 为同平台的测试程序和驱动库路径，每档单独启动进程。宽高均须至少为 32。

```sh
for mode in 5 13; do
  PAN_G2_AFBC_R32="$mode" PANVK_G2_LOG_MODS=1 TESEQ_FETCH=1 \
    "$TESEQ" "$DRIVER" 1280 736 101 || exit 1
done
```

默认跑两轮，每轮 18 步，覆盖清除、LOAD 后局部改写、无绘制和连续多遍渲染。每步将图像复制到缓冲区，另用[计算着色器](../fixtures/teseq_fetch.comp) 对[整数图案](../fixtures/teseq_uint.frag) 执行 `texelFetch`，两路分别与 CPU 参考逐字节比较。检查每步 `bad=0`、`fetch_bad=0`，末尾 `TESEQ_SELF`、`TESEQ_REF`、`TESEQ_FETCH` 均为 `ok`。格式 101 默认开启额外采样，设 `TESEQ_FETCH=0` 可单独排查复制路径。用 PanVK 日志中 `panvk-mod: fmt 101` 的修饰符核实两档实际布局，宿主 llvmpipe 只能验证测试流程和参考值。

## 离线分析

### 片元全屏回放（2.72 §147）

在空目录中准备本地捕获的 `clearing_tree_canopy-a.spv` 和 `clearing_tree_trunk-a.spv`，分别命名为 `canopy.fs` 和 `trunk.fs`。设 `REPO`、`FSRUN`、`DRIVER` 为仓库、[vulkan_fsrun](../vulkan_fsrun.c) 和驱动库的绝对路径。[生成脚本](../fixtures/fsrun_surface.py) 用 glslangValidator 和 spirv-val 编译、验证两套[顶点输出](../fixtures/fsrun_surface.vert)。把生成的文件与两个片元模块放在同一工作目录。

```sh
python3 "$REPO/tools/fixtures/fsrun_surface.py"
for i in canopy trunk; do
  FSRUN_VERTEX_COMPONENTS=4,4 FSRUN_VERTEX_FILE=args.bin FSRUN_VS="$i.vert.spv" \
  FSRUN_ROBUST=1 FSRUN_CCLEAR=1 FSRUN_TEX_SIZE=256x256 \
  FSRUN_UBO_s1b0=frame.bin FSRUN_UBO_s0b9=zero.bin FSRUN_DUMP="$PWD/$i.raw" \
  "$FSRUN" "$DRIVER" "$i.fs" 256 256 1 101
done
```

每档单独保存并比较完整 R32G32_UINT 回读（524288 字节），检查不同像素值的数量，排除仅清屏。计时去掉 `FSRUN_DUMP`、`FSRUN_CCLEAR`，设 `FSRUN_PASSES=4`，末四个参数改为 `1024 512 10 101`。顶点属性、纹理和常量均为合成输入，耗时只用于同一片元模块的对照。

**树冠花朵采样（2.72 §165）。** 只跑 `canopy`。生成脚本保留原 `args.bin`，另生成 `args-bloom.bin`，将第二个标量 `vars.y` 从 0.72 改为 1.0。位置 8 的 `flat` 输出 `uint(vars.y)` 从 0 变为 1，激活 `flowers_depth` 和 `flowers_color` 采样分支。位置 10 的 `scale` 也随之改变，因此不要跨输入比较耗时。

设 `FSRUN_VERTEX_FILE=args-bloom.bin`，Linux 用 `base=2159771903`，Android 用 `base=3899647`。固定输入和纹理尺寸，仅切换 `PAN_G2_ISEL=$base` 和 `PAN_G2_ISEL=$((base & ~1048576))`（关位 20）。依次用 `109x67`、`256x256`、`1531x873` 纹理，保留 `FSRUN_CCLEAR=1`，设 `FSRUN_ORDERED=1 PANVK_G2_PASS_MERGE=0 MESA_SHADER_CACHE_DISABLE=true`。先设 `FSRUN_PASSES=1`，用 `256 256 2 101` 分档回读并用 `cmp` 核对。计时去掉 `FSRUN_DUMP`，设 `FSRUN_PASSES=6`，用 `1024 512 22 101` 配对。

### 片元阶段按索引读取 UBO

exp540b（2.72 §148）用同一份 v15 驱动对照 `PAN_G2_UBO_PUSH=23`（默认）和 `151`（加位 7）。在空目录中将 `REPO`、`FSRUN`、`DRIVER` 设为仓库、[vulkan_fsrun](../vulkan_fsrun.c) 和驱动库的绝对路径。[fsrun_indexed.py](../fixtures/fsrun_indexed.py) 生成数据、索引和 `ref/` 下的 8×8 RGBA32F 参考图。[片元着色器](../fixtures/fsrun_indexed.frag) 按索引取四列 `vec3`，每列间隔 16 字节。

```sh
python3 "$REPO/tools/fixtures/fsrun_indexed.py"
glslangValidator -V "$REPO/tools/fixtures/fsrun_indexed.frag" -o index.spv
fs_indexed() (
  set -e
  index=$1 bound=$2 dyn=$3
  unset FSRUN_DYN_UBO
  if [ "$dyn" != 0 ]; then export FSRUN_DYN_UBO="$dyn"; fi
  prefix="$index-$bound-$dyn"
  for mode in 23 151; do
    PAN_G2_UBO_PUSH="$mode" FSRUN_ROBUST=1 FSRUN_UBO_RANGE_s0b0="$bound" \
      FSRUN_UBO_s0b0=data.bin FSRUN_UBO_s0b1="idx$index.bin" \
      FSRUN_DUMP="$prefix-$mode.raw" "$FSRUN" "$DRIVER" index.spv 8 8 1 109
  done
  cmp "$prefix-23.raw" "$prefix-151.raw"
  cmp "$prefix-23.raw" "ref/$index-$bound.raw"
)
fs_indexed 1 156 0 && fs_indexed 1 156 256
```

三个参数依次是索引、数据 UBO 的范围（字节）和动态偏移。传 0 时使用普通 UBO，传 256 时使用动态 UBO，位 7 跳过动态目标。完整范围用 240，依次传索引 0、1、2。索引 1 时，范围 96、144 分别排除整个矩阵和最后一列，148、152、156 分别覆盖末列的 1、2、3 个分量。

先比较两档回读，再核对 CPU 参考。若 148、152 字节的结果与各自参考不符，另与 `ref/1-156.raw` 比较。范围向上取整到 16 字节边界后会读到完整末列，应分别记录两档是否一致、是否发生取整。仅两档相同不能算作精确匹配 CPU 参考。

索引 53687091、107374182 配合范围 240，仅用于诊断第 0、1 列的 32 位字节偏移回绕，参考图按回绕计算。

### 回放驱动差分传输

当平板仍有上次的测试库时，可用 [fsrun_delta.py](../analysis/fsrun_delta.py) 只同步变化的内容。电脑上保留该基准库的逐字节副本。Android 和 Linux 分别生成差分，使用不同文件名。

```sh
# 电脑
python3 tools/analysis/fsrun_delta.py make base.so trial.so trial.delta
# Resilio Sync 同步脚本和差分后，在平板的临时回放目录执行
python3 fsrun_delta.py apply base.so trial.delta restored.so
```

两条命令都打印新库的 SHA-256。还原时校验基准库和新库，全部通过后才用临时文件替换输出。输出路径须与两个输入不同。基准不一致时先同步与电脑相同的基准或直接同步新库。只操作回放目录，保留常驻驱动。

### 片元立即数折叠

exp541c（2.72 §149）在同库上切换 `PAN_G2_LATENCY` 位 21。设 `FSRUN` 和 `DRIVER` 为 [vulkan_fsrun](../vulkan_fsrun.c) 和驱动库的绝对路径，`platform` 为 `android` 或 `linux`。在空目录准备以下本地输入，游戏文件不入库。

- 从 `tools/work/lorspv/` 取 `present.spv`、`ramp.ubo`、`fxaa-s.push`、`up-s.push`。
- 从 `tools/work/lor-if104/sgtotk/spv/` 取 `4-6dc68f4b.spv`、`4-f9802975.spv`、`4-2fd8430f.spv`。另需原回放的 `ubo-patf.bin` 和 `fsrun_vary16.vert.spv`。本机 WSL 的 `/root/v541.0IkIpp/sendb/` 留有输入副本，`up-s.push` 在同级 `send/` 下。

```sh
run_fs() (
  set -eu
  export FSRUN_ROBUST=1 MESA_SHADER_CACHE_DISABLE=true FSRUN_RT=all
  unset FSRUN_CCLEAR FSRUN_VS FSRUN_PUSH FSRUN_VS_SHARED
  case "$1" in
    fxaa|up)
      export FSRUN_TEX_SIZE=480x320 FSRUN_TEX_FORMAT_b0=37 FSRUN_TEX_FORMAT_b2=37
      export FSRUN_TEX_FORMAT_b4=37 FSRUN_UBO_b3=ramp.ubo FSRUN_PUSH="$1-s.push"
      spv=present.spv fmt=37 w=480 h=320
      if [ "$1" = up ]; then w=852 h=568; fi ;;
    *)
      export FSRUN_TEX_SIZE=256x256 FSRUN_VS=fsrun_vary16.vert.spv FSRUN_VS_SHARED=1
      for b in 0 1 3 4 6 7 9 11 13 17 18 19 20 21 22; do
        export "FSRUN_UBO_b$b=ubo-patf.bin"
      done
      spv="4-$1.spv" fmt=97 w=256 h=256 ;;
  esac
  base=0
  if [ "$platform" = linux ]; then base=96; fi
  for mode in 0 1; do
    PAN_G2_LATENCY=$((base + mode * 2097152)) FSRUN_DUMP="$platform-$1-$mode.raw" \
      "$FSRUN" "$DRIVER" "$spv" "$w" "$h" 2 "$fmt"
  done
  cmp "$platform-$1-0.raw" "$platform-$1-1.raw"
)
for i in fxaa up 6dc68f4b f9802975 2fd8430f; do run_fs "$i" || exit 1; done
```

计时去掉 `FSRUN_DUMP`，每窗口 20 帧，用 `fsrun_pair.py` 交错两档。exp541b 每例 6 个会话、24 对，每帧 FXAA 18 遍、升采样 6 遍、TOTK 各 36 遍。exp541c 只复测机器码变化的 LOR，8 个会话、32 对，分别 30、10 遍。合成输入只用于同一模块的对照。

### 顶点阶段按索引读取 UBO

exp482a 起分别设置 `PAN_G2_UBO_PUSH=23`（默认）和 `PAN_G2_UBO_PUSH=87`（开启位 6）运行下列对照。两档都用同一个驱动文件。

在空目录中将 `REPO`、`FSRUN`、`DRIVER` 分别设为仓库、[vulkan_fsrun](../vulkan_fsrun.c) 和驱动库的绝对路径。[fsrun_affine.py](../fixtures/fsrun_affine.py) 在当前目录生成两个 UBO 的输入和 `ref/` 下的 CPU 参考图。`FSRUN_VS_SHARED=1` 让顶点着色器使用片元模块反射出的描述符布局，因此编译片元模块时保留未使用的 UBO 声明。

```sh
python3 "$REPO/tools/fixtures/fsrun_affine.py"
glslangValidator -V "$REPO/tools/fixtures/fsrun_affine.vert" -o vert.spv
glslangValidator -V "$REPO/tools/fixtures/fsrun_affine.frag" -o frag.spv
FSRUN_VS=vert.spv FSRUN_VS_SHARED=1 FSRUN_ROBUST=1 \
  FSRUN_UBO_s0b0=data.bin FSRUN_UBO_s0b1=idx1.bin \
  FSRUN_VERTICES=3072 FSRUN_DUMP=result.bin \
  "$FSRUN" "$DRIVER" frag.spv 8 8 1 109
cmp result.bin ref/1-0.raw
```

加 `FSRUN_DYN_UBO=256` 对照动态偏移。用 `FSRUN_UBO_RANGE_s0b0=1424` 或 `1432` 单独限制数据缓冲区，分别与 `ref/1-1424.raw`、`ref/1-1432.raw` 比较。1432 字节只覆盖第三个向量的前两个分量。平板部分路径会把范围向上取整到 16 字节边界，读到整个向量。该差异须按普通和动态 UBO 分开记录，与参考不符的用例不能计为通过。

计时时去掉 `FSRUN_DUMP`，设置 `FSRUN_WINDOW=1` 并增加帧数。按上文格式给窗口日志加档位后，运行 `python3 "$REPO/tools/analysis/fsrun_summary.py" measure.log cycles.bin --graphics`。此模式只接受单个颜色目标，`per_pass` 将窗口计数除以 `frames × passes` 后跨进程取中位数。

### 计算派发网格和存储描述符

在 WSL 仓库根目录用已构建 PanVK v15 的主机 Mesa 目录运行 [check_dispatch.py](../analysis/check_dispatch.py)。脚本先运行 [check_draw_params.c](../analysis/check_draw_params.c)。除解码 2401 组直接绘制参数的 MOVE 外，还用 1372 组边界值检查索引缓冲地址、长度和 varying 大小，确认非索引绘制只写 varying 大小。另有 256 组正反例核对 v15 顶点着色器无输入属性时的采样器复用条件、描述符范围和脏标记。两项新增检查覆盖默认路径，无需开关（2.72 §196）。脚本再核对 [颜色与深度附件的读取范围](../analysis/check_attachment_reads.c)，覆盖恢复渲染、稀疏和未绑定图像，以及描述符不明时的保守处理。[check_promo_copy.c](../analysis/check_promo_copy.c) 用 104 份复制用例核对顶点和片元阶段各自的常量缓存，比较复用来源和直接解析生成的命令流，模拟执行并检查 FAU 写入、动态偏移、越界补零、写入世代和索引访问的 UBO 来源变化（2.72 §135）。随后跑 [BIR 调度](../analysis/check_wait_reads.c)、[TLS 访问合并](../analysis/check_spill_runs.c)和 [uniform 转换重算](../analysis/check_uniform_remat.c)的正反例，再按 `PANVK_G2_DISPATCH_PACK` 0–31 共 32 档解码实际 CSF 指令并核对寄存器，模拟底层分配以检查描述符复用及超限回退。对录制结束时由 CPU 填写的 0–16 项逐字节比对完整描述符，包含 WLS 字段。另按 3 种 `PANVK_G2_VT_TRACK` 设置和 7 种 WLS 阈值检查 WAIT 掩码与依赖。可省略 `--events` 和路径，只跑内置用例。附加日志须为未压缩的派发记录。

单独运行 `check_draw_params [draws.txt]` 可在内置边界用例后复核捕获参数。文件每行四个十进制整数 `count instanceCount firstIndex vertexOffset`，非索引绘制的第三项为 0、末项填 `firstVertex`。该文件参数只传给独立程序，`check_dispatch.py --events` 仍读取派发记录。

```sh
python3 -B tools/analysis/check_dispatch.py /root/mali-g2-project/driver/build-host --events tools/work/tg/post439b/events.log
```

**计算派发基址（2.72 §184）。** 在仓库根目录编译[回归程序](../analysis/check_dispatch_base.c)和[计算着色器](../analysis/check_dispatch_base.comp)。`OUT` 指向输出目录，`DRIVER` 指向同架构、支持 Vulkan 1.4 和 `maintenance5` 的 Linux ICD。

```sh
mkdir -p "$OUT"
glslangValidator -V tools/analysis/check_dispatch_base.comp --vn dispatch_base_spv -o "$OUT/dispatch_base_spv.h"
cc -O2 -Idriver/include -I"$OUT" tools/analysis/check_dispatch_base.c -ldl -o "$OUT/check_dispatch_base"
for mask in 197 453; do
  PAN_G2_BDA_PUSH=$mask "$OUT/check_dispatch_base" "$DRIVER" || exit 1
  PAN_G2_BDA_PUSH=$mask "$OUT/check_dispatch_base" "$DRIVER" --base-first || exit 1
done
```

每轮用同一份 SPIR-V 和同一个管线缓存创建四条管线，先用普通 `flags`，再用 `flags2`，各自交替关闭和开启 `DISPATCH_BASE`。`--base-first` 反转开关顺序。严格序列让间接派发紧跟 `vkCmdDispatchBase`，逐字核对工作组 ID、全局线程 ID 和工作组数，成功时输出 `DISPATCH_BASE_PASS`。

另加 `--direct-before-indirect` 会在间接派发前插入普通直接派发，仅用于诊断。llvmpipe 26.0.8 在严格序列中可能读到上次的非零基址，不能用诊断序列替代严格检查。MC16 上 197、453 两档、两种管线顺序和两种间接派发前序均通过，§187 复核后位 8 仍默认关闭，常驻驱动未换。

**字节字段打包与中心插值（2.72 §171–172）。** 上述 `check_dispatch.py` 分别关闭和开启位 26，运行 [19 项 BIR 正反例](../analysis/check_center_varying.c)，检查位置更新和最终等待，成功时两次输出 `v15 center varying waits passed`。在空目录生成[合成顶点](../fixtures/fsrun_fields.vert)和[片元程序](../fixtures/fsrun_fields.frag)，并为[草地](../fixtures/fsrun_grass.py)和[地面](../fixtures/fsrun_floor.py)准备全屏顶点和合成资源。后两组需另从本地捕获复制原始片元模块。

```sh
mkdir fields
glslangValidator -V "$REPO/tools/fixtures/fsrun_fields.vert" -o fields/vert.spv
glslangValidator -V "$REPO/tools/fixtures/fsrun_fields.frag" -o fields/frag.spv
python3 "$REPO/tools/fixtures/fsrun_grass.py" grass
python3 "$REPO/tools/fixtures/fsrun_floor.py" floor
src="$REPO/tools/work/tg/fspv"
cp "$src/grass-a.spv" "$src/grass_lod1-a.spv" grass/
cp "$src/terrain_editing_floor-a.spv" floor/
```

**双层草地网格（2.72 §194）。** `fsrun_grass.py` 加 `--grid X Y` 生成带深度测试的两层网格。已验证 `python3 "$REPO/tools/fixtures/fsrun_grass.py" grass64 --grid 64 36` 和 `python3 "$REPO/tools/fixtures/fsrun_grass.py" grass160 --grid 160 90`。把与 `grass/` 相同的两个片元模块分别复制到新目录。各目录用新 shell 执行 `. ./env.sh`，网格的 `FSRUN_DEPTH=1` 和 `FSRUN_VERTICES=12 × X × Y` 已自动写入，切回全屏时也不要沿用上次的顶点数。`cut0.bin`、`cut50.bin`、`cut90.bin` 按右半屏每格的局部 y 坐标设定目标丢弃率 0%、50%、90%，实际比例受像素采样和深度测试影响。

同步后分别在新 shell 中进入各目录。Android 设 `base=0`，Linux 设 `base=96`。`FSRUN` 和 `DRIVER` 指向回放程序和驱动库。每套输入分别指定 `spv` 和唯一的 `tag`，默认 `w=256 h=144`。

- `fields` 设 `export FSRUN_VS=vert.spv` 和 `spv=frag.spv`，再用 `w=317 h=201` 复查。第一通道打包四个字节，第二通道故意让低位产生进位。
- `grass` 先 `. ./env.sh`，对 `grass-a.spv`、`grass_lod1-a.spv` 各用 `FSRUN_VERTEX_FILE=cut0.bin`、`cut50.bin`、`cut90.bin`，分别搭配 `FSRUN_UBO_s1b0=frame0.bin` 和 `frame4.bin`。保留 `FSRUN_CCLEAR=1`，左半屏清空，剔除比例针对右半屏。
- `floor` 先 `. ./env.sh`，用 `terrain_editing_floor-a.spv`，将 `FSRUN_UBO_s0b9` 的 `stone.bin`、`dirt.bin` 与 `FSRUN_UBO_s1b0` 的 `frame0.bin`、`frame4.bin` 两两组合。

```sh
(
  set -e
  export FSRUN_PASSES=1 FSRUN_ORDERED=1 PANVK_G2_PASS_MERGE=0 MESA_SHADER_CACHE_DISABLE=true
  export PAN_G2_FLOW_CHECK=1 PAN_G2_SPILL_CHECK=1
  for bits in 0 33554432 67108864 100663296; do
    PAN_G2_LATENCY=$((base | bits)) FSRUN_DUMP="$base-$tag-$bits.raw" \
      "$FSRUN" "$DRIVER" "$spv" "$w" "$h" 1 101
    cmp "$base-$tag-0.raw" "$base-$tag-$bits.raw"
  done
)
```

只在同一平台、模块、尺寸和输入下比较四档。逐字节核对全部 R32G32_UINT 像素，检查日志无 `FLOW_CHECK_FAIL` 或 `SPILL_CHECK_FAIL`。这些回放不复现原场景的间接绘制和深度测试。

**片元丢弃判定前的算术调度（2.72 §173）。** `check_dispatch.py` 的 [11 项 BIR 正反例](../analysis/check_early_discard.c) 检查 7/8 条连续指令、入口块第 64/65 条指令的边界，以及判定依赖、向量拆分和消息阻隔，成功时输出 `v15 early discard dependencies passed`。

沿用 §172 的草地输入，保留 `FSRUN_CCLEAR=1`。分别导出 `FSRUN_DRAWS=1` 和 `FSRUN_DRAWS=6`，将绘制次数加入 `tag`，上例的 `bits` 改为 `0 134217728 100663296 234881024`。Linux 单开位 27 对照 96 / 134217824，已开位 25、26 时对照 100663392 / 234881120。每个剔除阈值均与同模块、同主题、同绘制次数的基线逐像素比较，特别检查右半屏剔除边界和左半屏清屏区域。

计时去掉 `FSRUN_DUMP` 和两项检查，按绘制次数分开配对。Linux 高剔除率下同时核对 `EXEC_INSTR_FMA`、`EXEC_MSG_STALLED_VARY` 和提交耗时。六次重复绘制用于观察同一输入下的过度绘制，不能推算游戏帧率。

**同坐标纹理读取调度（2.72 §168–169）。** 上述 `check_dispatch.py` 包含 [17 项 BIR 正反例](../analysis/check_fetch_pair.c)，检查指令间距、跨块移动、坐标、句柄及结果寄存器冲突，成功时输出 `v15 fetch pair hazards passed`。在空目录运行 `python3 "$REPO/tools/fixtures/fsrun_fetch_pair.py"`，[脚本](../fixtures/fsrun_fetch_pair.py) 用 `glslangValidator` 和 `spirv-val` 生成并验证五个模块。同步后在新 shell 中进入该目录，Android 设 `base=0`，Linux 设 `base=96`，`FSRUN` 和 `DRIVER` 分别指向回放程序和驱动库。

```sh
(
  set -e
  export FSRUN_TEX_SIZE=512x512 FSRUN_TEX_FORMAT_b3=97 FSRUN_OUTPUT=s0b3
  export MESA_SHADER_CACHE_DISABLE=true PAN_G2_FLOW_CHECK=1 PAN_G2_SPILL_CHECK=1
  for n in linear4 linear7 scatter4 scatter7 dependent; do
    for k in 1 3; do
      for bit in 0 16777216; do
        PAN_G2_LATENCY=$((base | bit)) FSRUN_PASSES=$k FSRUN_DUMP="$base-$n-$k-$bit.raw" \
          "$FSRUN" "$DRIVER" "$n.spv" 512 512 1
      done
      cmp "$base-$n-$k-0.raw" "$base-$n-$k-16777216.raw"
    done
  done
)
```

另按平台和开关分别导出机器码。§169 的两套 QEMU 配置中，仅 `linear4` 和 `linear7` 改码。`scatter4`、`scatter7` 混合 X、Y 坐标，`dependent` 的第二次读取依赖第一次结果，三者和两项实际 GI 回放均保持原码。早期未筛选坐标的版本在分散读取时有回退，复测时须保留这两项反例。

**片元 TLS 回读复用（2.72 §166）。** 上述 `check_dispatch.py` 包含 [30 项 BIR 正反例](../analysis/check_tls_fills.c)，检查指令顺序、回读宽度及重复运行的结果，成功时输出 `v15 TLS fill reuse passed`。仅切换 `PAN_G2_SPILL` 位 10，Android 用 `base=785`，Linux 用 `base=787`。

在仓库根目录运行 `python3 tools/fixtures/fsrun_canopy_light.py "$DIR"`，按[脚本](../fixtures/fsrun_canopy_light.py)头部的 SHA256 核对本地 `deferred_canopy_light_sun_sky-a.spv`。同步后进入生成目录，将 `SPV` 和 `DRIVER` 设为模块和驱动的绝对路径。每个平台分别回读有灯和无灯两套输入。

```sh
(
  set -e
  . ./env.sh
  export FSRUN_RT=all FSRUN_PASSES=1 FSRUN_ORDERED=1 PANVK_G2_PASS_MERGE=0
  export MESA_SHADER_CACHE_DISABLE=true PAN_G2_FLOW_CHECK=1 PAN_G2_SPILL_CHECK=1
  for lights in lights unlit; do
    for bit in 0 1024; do
      PAN_G2_SPILL=$((base | bit)) FSRUN_SSBO_b22="$lights.bin" FSRUN_DUMP="$base-$lights-$bit.raw" \
        vulkan_fsrun "$DRIVER" "$SPV" 256 144 1 97 97
    done
    cmp "$base-$lights-0.raw" "$base-$lights-1024.raw"
  done
  if cmp -s "$base-lights-0.raw" "$base-unlit-0.raw"; then exit 1; fi
)
```

每份回读包含两张 RGBA16F 附件，共 589824 字节。检查第一张的 RGB 随灯光变化，第二张全零。同一输入开关前后须逐字节一致。

**多渲染目标回归（2.72 §167）。** [check_mrt.c](../analysis/check_mrt.c) 在寄存器压力调度和延迟调度后检查 2、5 个目标的颜色写入顺序，保留两条独立读取提前执行的机会。另用空目录生成[冰面输入](../fixtures/fsrun_ice.py)，需 `glslangValidator`、`spirv-val` 和单独提供的 `ice_plane-a.spv`（SHA256 `39c7a56aa01c3dc4fdac53f02a2682236d903636de0e44be8371acc979f8a362`）。将生成目录同步到设备，在新 shell 中执行回放，避免继承光照样本的纹理绑定。

~~~sh
# 主机，当前目录为空
python3 "$REPO/tools/fixtures/fsrun_ice.py"
# 设备，进入同步后的目录，提供驱动、回放工具和片元模块的绝对路径
(
  set -e
  . ./env.sh
  export FSRUN_ORDERED=1 FSRUN_PASSES=1 PANVK_G2_PASS_MERGE=0 MESA_SHADER_CACHE_DISABLE=true
  for lat in 0 32 64 96; do
    PAN_G2_LATENCY=$lat FSRUN_DUMP="ice-$lat.raw" "$FSRUN" "$DRIVER" "$ICE_SPV" 128 72 1 97 100 98 98 100
    cmp ice-0.raw "ice-$lat.raw"
  done
)
~~~

每份 221184 字节，依次为 RGBA16F、R32F、R32U、R32U、R32F。必须比较全部五个附件，单看第一个会漏掉 §167 的覆盖。这里只检查颜色，绑定 20 的原子计数和 21 的像素列表未回读。128×72 单采样时，8 MiB 列表每进程最多允许累计 910 次绘制，流式回放计入预热和顺序平衡用的绘制。

**分支汇合后读取共享内存（2.72 §158）。** 上述 [check_dispatch.py](../analysis/check_dispatch.py) 包含 [9 项 NIR 回归](../analysis/check_shared_select.c)，成功时输出 `shared select: 9 cases passed`。普通索引、同一值兼作固定输入、索引重复使用这三例应合并读取。分支内有写入或屏障、结果另有用途、基址不同、易失读取或存在第二对不同输入时，保留原有两次读取。变换前后均检查 NIR 和 SSA 支配关系。

在仓库根目录运行 `python3 tools/fixtures/fsrun_shared_select.py "$DIR"`。[生成脚本](../fixtures/fsrun_shared_select.py) 用 `glslangValidator` 编译[计算着色器](../fixtures/fsrun_shared_select.comp)，用 `spirv-val` 检查三个变体，并生成对应的 64×32 R32F 参考图。`select` 按线程选择索引，`write` 还会写入共享内存并在屏障后读取邻居的值，`alias` 在两臂中共用一个固定输入。同步后进入生成目录，用同一 Linux 驱动对照关闭位 15 与默认值。Android 改用 24580 和 57348。

```sh
(
  set -e
  export FSRUN_TEX_FORMAT_b0=100 FSRUN_ROBUST=1 FSRUN_PASSES=1
  for c in select write alias
  do
    for vn in 29572 62340
    do
      PAN_G2_GCM_VN="$vn" FSRUN_DUMP="$c-$vn.raw" vulkan_fsrun "$DRIVER" "$c.spv" 64 32 1
      cmp "$c-$vn.raw" "$c.bin"
    done
  done
)
```

三例只核对输出。复测 §158 的 Linux 长窗口时，另用景深首帧、拼接压力和半分辨率输入，各在独立环境加载对应的 `env.sh`。首帧加 `FSRUN_NEAREST_s0b2=1`。拼接压力用例须先用 `FSRUN_SSBO_s0b19=grid.bin` 绑定拼接后的图块列表，再把 `FSRUN_GROUPS` 从 `3648x1` 改为 `6984x1`。首帧、拼接压力、半分辨率分别为 1220、6984、912 组，`FSRUN_PASSES` 分别为 216、54、330。开启 `FSRUN_INDIRECT=1 FSRUN_ROBUST=1`，去掉 `FSRUN_DUMP`，每窗 1 帧。按 §101 用 `--pairs 16 --sessions 4` 交替测量，汇总加 `--paired-baseline base --window-totals --paired-metrics --clocks freq/timeline.json`。拼接压力用例的结果不能推算整帧收益。

**成组分支条件（2.72 §125）。** 主机 [check_dispatch.py](../analysis/check_dispatch.py) 包含 [17 项 NIR 回归](../analysis/check_case_masks.c)。当前仅关片元位 13 用 Linux 54148、Android 16388，仅关计算位 14 用 Linux 45956、Android 8196。与默认 62340 / 24580 分别对照。两位同时关闭用 37764 / 4。§125 计时的试验库曾用位 13 同时切换两项，不能沿用到终版。

在仓库根目录执行 `python3 tools/fixtures/fsrun_case_masks.py "$DIR"`。同步后进入生成目录，Linux 用下例核对 80 项条件的计算结果，Android 将两档换成 8196 和 24580。计时去掉 `FSRUN_DUMP`，改为 11 帧，每帧 48 次派发。

```sh
(
  set -e
  unset FSRUN_RT
  export FSRUN_GROUPS=64x1 FSRUN_ROBUST=1 FSRUN_PASSES=1
  export FSRUN_OUTPUT=s0b0 FSRUN_SSBO_s0b0=init.bin
  for vn in 45956 62340
  do
    PAN_G2_GCM_VN="$vn" FSRUN_DUMP=actual vulkan_fsrun "$DRIVER" masks.spv 4096 1 1
    cmp actual expected.bin
  done
)
```

贴花回放用 `FSRUN_VS=vary16.spv FSRUN_CCLEAR=1` 和同组 `FSRUN_UBO_b1`、`FSRUN_UBO_b3`、`FSRUN_UBO_b4`，分别设 `FSRUN_RT=0` 和 1，运行 `vulkan_fsrun "$DRIVER" real.spv 192 192 1 97 97`，再换 `decal2.spv`。每次另设独立的 `FSRUN_DUMP` 文件。计时仅用 `real.spv`，7 帧、`FSRUN_PASSES=5`，每组常量用 `--pairs 10 --sessions 2`，按双附件汇总。原始输入绑定见本地 `tools/work/tg/results518/worker.sh`。

**循环入口 phi 回放（2.72 §128）。** 用 `python3 tools/fixtures/fsrun_header_phi.py "$DIR"` 生成四档 UBO。`SPV` 指向本地捕获的 `4-150da408.spv`，按[脚本](../fixtures/fsrun_header_phi.py)头部 SHA256 核对。进入 `$DIR`，用 `n=0`、`1`、`4`、`8` 分别运行。仅切换 `PAN_G2_SPILL` 位 9 时，`mask` 为 Android 273 / 785 或 Linux 275 / 787。复现 §128 时用 Android 257 / 769 或 Linux 259 / 771。

```sh
FSRUN_UBO_b1=coeff.bin FSRUN_UBO_b3=params.bin FSRUN_UBO_b4="entries$n.bin" \
FSRUN_UBO_b18=scale.bin PAN_G2_SPILL="$mask" FSRUN_RT=all FSRUN_DUMP="$mask-$n.bin" \
vulkan_fsrun "$DRIVER" "$SPV" 64 64 1 97 97 97 97 97 97 97 97
```

每次导出 8 × 32768 字节，按档逐字节比对。计时只用 1 / 4 / 8，去掉 `FSRUN_DUMP` 和 `FSRUN_RT`，改用 8 帧、`FSRUN_PASSES=3`，每档 `--pairs 12 --sessions 2`，汇总加 `--targets 8 --paired-baseline old --window-totals`。

**SSBO 写入边界（2.72 §117）。** `FSRUN_SSBO_RANGE_s<S>b<N>` 按字节限定单个文件型 SSBO 描述符的可见前缀，须为正数且不超过文件长度和设备的 `maxStorageBufferRange`。默认用文件全长，重置与回读始终覆盖整个文件。将 [着色器](../fixtures/fsrun_store_bounds.comp) 和 [核验脚本](../fixtures/fsrun_store_bounds.py) 放在同一工作目录，编译后可把脚本与 SPIR-V 一起同步到测试端。下例用 Linux 库 `DRIVER` 核对 22 种范围的有效写入与越界哨兵。对照当前 Linux 默认值与开启位 11，复现 §117 原值则用 900 / 2948。

```sh
(
  set -e
  glslangValidator -V --target-env vulkan1.1 fsrun_store_bounds.comp -o bounds.spv
  sizes="4 8 12 16 20 24 28 32 36 40 44 48 52 56 60 64 68 84 124 128 132 4194304"
  python3 fsrun_store_bounds.py prepare $sizes
  export MESA_SHADER_CACHE_DISABLE=true FSRUN_PASSES=2
  for n in $sizes
  do
    . "./bounds-$n.env"
    for vn in 62340 64388
    do
      PAN_G2_GCM_VN="$vn" FSRUN_DUMP=actual vulkan_fsrun "$DRIVER" bounds.spv 1 1 2
      python3 fsrun_store_bounds.py check "$n" actual
    done
  done
)
```

夹具要求范围为 4 字节的整数倍，自动启用 `FSRUN_ROBUST=1`。单独计时 4 MiB 用例时加载 `bounds-4194304.env`，去掉 `FSRUN_DUMP`，设 `FSRUN_RESET_s0b0=0`。此用例每次写入均不依赖旧值。

**交错顶点属性（2.72 §116、§133）。** 图形回放指定 `FSRUN_VS`，成对设置 `FSRUN_VERTEX_FILE` 和 `FSRUN_VERTEX_COMPONENTS`。文件按顶点紧密交错存放 32 位属性，从 location 0 起依次列出分量数，最多 16 项，逗号分隔且不加空格。`1`–`4` 表示 float32，`u1`–`u4` 表示 uint32，可混排。长度须恰好等于顶点数 × 分量数之和 × 4 字节，`FSRUN_VERTICES` 默认 3。例中 VS 接收 vec3、vec2、vec4，每个顶点 36 字节。

```sh
FSRUN_VS=mesh.vert.spv FSRUN_VERTICES=196608 FSRUN_VERTEX_FILE=mesh.bin \
  FSRUN_VERTEX_COMPONENTS=3,2,4 vulkan_fsrun "$DRIVER" mesh.frag.spv 128 128 1 37
```

§116 的 canopy / trunk 分别用 `3,3,3,3,3,3,1` / `3,3,3,3,1`，另设 `FSRUN_VS_ENTRY=vs_main FSRUN_VS_SHARED=1 FSRUN_ROBUST=1`。合成输入与资源绑定见本地 `tools/work/tg/bench510/{make.py,worker.sh}`。先校验完整输出，再用 `FSRUN_PASSES=2`、每窗 6 帧、`--sessions 4 --pairs 20` 对照 `PAN_G2_LATENCY=96` 和 65632。

**监视堡顶点变换（2.72 §131）。** `TOP_VS` 指向本地 `c375/panvk-spv/0-04ac1e7f.spv`，SHA256 见[输入脚本](../fixtures/fsrun_position.py)。以下从仓库根目录运行，片元程序将 `gl_FragCoord.z` 写入红色通道。为每个驱动指定独立的 `DUMP`，逐字节核对完整输出。

```sh
python3 tools/fixtures/fsrun_position.py "$DIR"
glslangValidator -V tools/fixtures/fsrun_position.frag -o "$DIR/top.frag.spv"
FSRUN_VS="$TOP_VS" FSRUN_VS_ENTRY=main FSRUN_VS_SHARED=1 FSRUN_ROBUST=1 \
  FSRUN_VERTEX_FILE="$DIR/top.bin" FSRUN_VERTEX_COMPONENTS=4 FSRUN_VERTICES=196608 \
  FSRUN_UBO_s0b4="$DIR/b4.bin" FSRUN_UBO_s0b7="$DIR/b7.bin" FSRUN_DUMP="$DUMP" \
  vulkan_fsrun "$DRIVER" "$DIR/top.frag.spv" 128 128 1 37
```

§131 的 top、canopy、trunk 计时均去掉 `FSRUN_DUMP`，使用 `FSRUN_PASSES=3`、每窗 8 帧。两版寄存器改动均已撤回。

**原始索引、顶点步幅与实例回放（2.72 §198）。** [vulkan_fsrun](../vulkan_fsrun.c) 使用自定义 `FSRUN_VS` 时，`FSRUN_INSTANCES` 指定每次绘制的实例数，默认 1。配合 `FSRUN_VERTEX_FILE` 和 `FSRUN_VERTEX_COMPONENTS`，可设 `FSRUN_VERTEX_STRIDE` 指定每顶点字节数，须为 4 的倍数并覆盖全部属性，允许尾部填充。`FSRUN_VERTICES` 填文件中的顶点数，文件长度须等于顶点数乘以步幅。

`FSRUN_INDEX16` 和 `FSRUN_INDEX32` 二选一，分别指向小端 16 位或 32 位无符号索引的原始二进制文件。文件须非空，每三个索引组成一个三角形，每个索引须小于 `FSRUN_VERTICES` 且不超过设备上限。绘制索引数由文件长度推导。两者都不设时仍按 `FSRUN_VERTICES` 顺序绘制。

主机安装 `glslangValidator` 后，从仓库根目录运行[整图检查](../analysis/check_fsrun_mesh.py)，`FSRUN` 指向主机版回放程序。脚本在临时目录编译[双实例顶点程序](../fixtures/fsrun_mesh.vert)，逐字节核对 32×16 的 RGBA8 输出，覆盖非索引、16 位索引、64 字节步幅和超过 65535 的 32 位索引，并检查无效输入会被拒绝。以下命令已在 llvmpipe 通过，输出 `Mesh draw checks passed`。

```sh
python3 tools/analysis/check_fsrun_mesh.py "$FSRUN" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so
```

**顶点缓冲跟踪（2.72 §199–200）。** [check_dispatch.py](../analysis/check_dispatch.py) 在直接绘制参数检查后运行 [check_used_vb.c](../analysis/check_used_vb.c)，核对顶点属性到缓冲绑定的映射、实际跟踪的读取范围、缺失绑定及特殊管线的保守回退，以及顶点输入变化后的描述符失效。v15 缓存顶点着色器读取的属性和使用的缓冲绑定掩码。检查覆盖更换顶点着色器或动态输入布局后刷新缓存、位置 31 的实例属性在步幅变为零后不再随基实例变化，以及仅更换顶点缓冲时仍跟踪新地址。

**带 varying 的顶点回放（2.72 §144）。** 在 top 的深度检查之外，uv 读取位置 0 的纹理坐标，lit 还读取位置 1、3、4 的输出。`VS_DIR` 指向本地顶点 SPIR-V 目录，哈希见输入脚本。按平台分别设置 `DIR`，基线 `mask` 取 Android 0、Linux 96。逐项比较开关前后的完整回读。仅复现历史提交 `000e248` 时可用 1048576 / 1048672 对照，该试验已撤回。

```sh
python3 tools/fixtures/fsrun_position.py "$DIR" --varying
glslangValidator -V --target-env vulkan1.1 tools/fixtures/fsrun_position_vary.frag -o "$DIR/uv.frag.spv"
glslangValidator -V --target-env vulkan1.1 -DLIT tools/fixtures/fsrun_position_vary.frag -o "$DIR/lit.frag.spv"
for name in uv lit; do
  case "$name" in
    uv) VS="$VS_DIR/0-0cc6fc7e.spv" ;;
    lit) VS="$VS_DIR/0-10882cc5.spv" ;;
  esac
  PAN_G2_LATENCY="$mask" FSRUN_VS="$VS" FSRUN_VS_ENTRY=main FSRUN_VS_SHARED=1 \
    FSRUN_ROBUST=1 FSRUN_CCLEAR=1 FSRUN_VERTEX_FILE="$DIR/vary.bin" \
    FSRUN_VERTEX_COMPONENTS=4,4,1,1,1,1,1,1,2 FSRUN_VERTICES=196608 \
    FSRUN_UBO_s0b4="$DIR/b4.bin" FSRUN_UBO_s0b7="$DIR/b7.bin" \
    FSRUN_DUMP="$DIR/$name-$mask.bin" vulkan_fsrun "$DRIVER" "$DIR/$name.frag.spv" 128 128 2 37
done
```

**顶点与计算双纹理采样（2.72 §164）。** 用 `glslangValidator -V` 编译[顶点网格](../fixtures/tx_grid.vert)（`-DCASE=0` 至 `3`，输出 `vs0.spv` 至 `vs3.spv`）和[片元程序](../fixtures/tx_grid.frag)（`grid.spv`，保留四个采样器声明）。[计算程序](../fixtures/fsrun_tx_scalar.comp) 分别不加宏或加 `-DTEST_RED`、`-DTEST_MASK`、`-DTEST_BARRIER`，输出 `csDEF.spv`、`csRED.spv`、`csMASK.spv`、`csBARRIER.spv`，依次检查通道次序、首通道读 R、不同分量掩码和跨屏障采样。

同步到平板后，Android 设 `base=3899647`，Linux 设 `base=2159771903`。各平台分别跑三轮，先用 `FSRUN_TEX_SIZE=109x67` 线性过滤，再给绑定 0–3 分别加 `FSRUN_NEAREST_bN=1`，最后取消最近邻过滤并改用 `1531x873`。每轮导出 `FSRUN_TEX_SIZE` 和对应过滤设置，指定独立的输出目录 `DIR`。

```sh
(
  set -e
  export FSRUN_TEX_FORMAT_b0=37 FSRUN_TEX_FORMAT_b1=37 FSRUN_TEX_FORMAT_b2=37 FSRUN_TEX_FORMAT_b3=37 FSRUN_TEX_FORMAT_b4=97
  export PANVK_G2_MARK=1 MESA_SHADER_CACHE_DISABLE=true FSRUN_PASSES=1 PANVK_G2_PASS_MERGE=0
  export PAN_G2_FLOW_CHECK=1 PAN_G2_SPILL_CHECK=1
  for n in vs0 vs1 vs2 vs3 csDEF csRED csMASK csBARRIER; do (
    src=$n
    case "$n" in vs*) src=grid; export FSRUN_ORDERED=1 FSRUN_VS="$n.spv" FSRUN_VS_SHARED=1 FSRUN_VERTICES=49152;; esac
    for bit in 0 33554432; do
      PAN_G2_ISEL=$((base | bit)) FSRUN_DUMP="$DIR/$n-$bit.raw" \
        vulkan_fsrun "$DRIVER" "$src.spv" 256 128 2 97
    done
    cmp "$DIR/$n-0.raw" "$DIR/$n-33554432.raw"
  ); done
)
```

核对日志无 `FLOW_CHECK_FAIL` 或 `SPILL_CHECK_FAIL`。另用 QEMU 比较 Linux 顶点机器码。位 25 开启后，采样结果同时用于位置和颜色的 VS0 纹理指令由 8 条减至 4 条，仅用于颜色的 VS1 由 4 条减至 2 条。VS2 改变坐标，VS3 使用偏移和非零 LOD，两者机器码应保持不变。

**插值与纹理采样融合（2.72 §162）。** 从仓库根目录编译[透视顶点程序](../fixtures/var_tex.vert)和 [9 组片元用例](../fixtures/var_tex.frag)，将输出目录同步到平板。每个平台使用单独的空目录。

```sh
glslangValidator -V tools/fixtures/var_tex.vert -o "$DIR/perspective.spv"
for i in 0 1 2 3 4 5 6 7 8; do
  glslangValidator -V -DCASE="$i" tools/fixtures/var_tex.frag -o "$DIR/case$i.spv"
done
```

在平板的对应目录执行。Linux 设 `base=96`，Android 设 `base=0`。每档各跑两帧，逐字节比较最后一帧。

```sh
(
  set -e
  export FSRUN_VS=perspective.spv FSRUN_TEX_FORMAT_b0=37 FSRUN_TEX_SIZE=109x67
  export FSRUN_ORDERED=1 FSRUN_PASSES=1 PANVK_G2_PASS_MERGE=0 MESA_SHADER_CACHE_DISABLE=true
  for i in 0 1 2 3 4 5 6 7 8; do
    for bit in 0 8388608; do
      PAN_G2_LATENCY=$((base | bit)) FSRUN_DUMP="case$i-$bit.raw" \
        vulkan_fsrun "$DRIVER" "case$i.spv" 127 73 2 37
    done
    cmp "case$i-0.raw" "case$i-8388608.raw"
  done
)
```

另按档位分开导出片元机器码核对。§162 的 QEMU 编译中，开启位 23 后，0–3 生成 `VAR_TEX_BUF_SINGLE`，4–8 的机器码保持不变。4–6 分别复用坐标、读取不连续分量和指定 LOD 偏差，7、8 的两路坐标均合并为一次更宽的 varying 读取。

**宽 varying 写入（2.72 §142）。** 从仓库根目录运行，`N` 依次取 2、3、4、5、6、8、10，每项 16 字节。顶点和片元程序用同一档位。终版 `mask` 对照 Android 0 / 262144、Linux 96 / 262240，按平台、档位和模式分别指定 `DUMP`。

```sh
python3 tools/fixtures/fsrun_position.py "$DIR"
for stage in vert frag; do
  glslangValidator -V --target-env vulkan1.1 -DSLOTS="$N" "tools/fixtures/fsrun_wide.$stage" -o "$DIR/wide.$stage.spv"
done
PAN_G2_LATENCY="$mask" FSRUN_VS="$DIR/wide.vert.spv" FSRUN_VS_SHARED=1 FSRUN_ROBUST=1 \
  FSRUN_VERTEX_COMPONENTS=4 FSRUN_VERTICES=196608 FSRUN_VERTEX_FILE="$DIR/top.bin" \
  FSRUN_DUMP="$DUMP" vulkan_fsrun "$DRIVER" "$DIR/wide.frag.spv" 128 128 1 37
```

核对两档完整回读后，取消 `FSRUN_DUMP`，设 `FSRUN_PASSES=4`，每窗 7 帧，`--sessions 3 --pairs 12`。终版从 `N=6` 起才可能改变提示，§142 计时用的原型未设宽度门槛。

**混合顶点属性（2.72 §133、§197）。** 从仓库根目录生成合成顶点和 UBO，`VS` 分别指向本地 `c375/panvk-spv/0-39245cd5.spv`（四骨）和 `0-c6d2c1aa.spv`（单骨），SHA256 见[脚本](../fixtures/fsrun_skin.py)。每顶点 12 个浮点分量和 4 个无符号骨骼索引，共 64 字节。每个驱动、程序和模式分别指定 `DUMP`。

```sh
python3 tools/fixtures/fsrun_skin.py "$DIR"
glslangValidator -V tools/fixtures/fsrun_skin.frag -o "$DIR/skin.frag.spv"
PAN_G2_CBUF_ADDR="$mode" FSRUN_VS="$VS" FSRUN_VS_ENTRY=main FSRUN_VS_SHARED=1 \
  FSRUN_ROBUST=1 FSRUN_CCLEAR=1 FSRUN_VERTICES=196608 FSRUN_VERTEX_FILE="$DIR/mesh.bin" \
  FSRUN_VERTEX_COMPONENTS=4,1,1,1,4,1,u4 FSRUN_UBO_s0b4="$DIR/b4.bin" \
  FSRUN_UBO_s0b5="$DIR/b5.bin" FSRUN_UBO_s0b7="$DIR/b7.bin" FSRUN_DUMP="$DUMP" \
  vulkan_fsrun "$DRIVER" "$DIR/skin.frag.spv" 128 128 1 37
```

§133 用 `mode=0` 和 `2` 对照。exp529a 起两端默认 2，回退用 0，§129 旧库只用 0 和 1。与 llvmpipe 逐字节核对 65536 字节输出，再去掉 `FSRUN_DUMP` 计时。

§197（exp566a）用 `mode=2` 和 `3` 对照。[地址测试](../analysis/check_cbuf_addr.c)已通过 216 项检查。执行 `python3 tools/fixtures/fsrun_skin.py "$DIR" --edges`，正常输入沿用 `mesh.bin` 和 `b5.bin`，边界输入将两者分别换成 `edge.bin` 和 `edge5.bin`，保持 `FSRUN_ROBUST=1`。两组输入、单骨和四骨、Linux 和 Android 两端、两种模式共 16 幅输出，均与 llvmpipe 逐字节一致。

正常输入和视口外输入分别以 `--pairs 32 --sessions 8` 交错计时，每窗 8 帧，设 `FSRUN_PASSES=4`。视口外输入用 `clip.bin` 配原 `b5.bin`，将全部顶点移出视口，仅用于区分开销来源。正常输入未见一致收益，默认仍为 2。

**派发录制与追踪回归（2.72 §116）。** CPU 计时用本地 `tools/work/tg/repeat510/repeat.py` 和专用 `repeatcpu`，仅录制命令，三进程轮换先后顺序，分别测 `FSRUN_INDIRECT=0` 和 1。验证追踪时另用正常提交的回放，按 `repeat510/itest.sh` 对直接派发、间接派发、动态渲染各跑两次。关闭时取消 `MESA_GPU_TRACES` 和 `MESA_GPU_TRACEFILE`，开启时设 `MESA_GPU_TRACES=print_csv`，用 `MESA_GPU_TRACEFILE` 指定各自的 CSV 绝对路径。核对开关两档的输出哈希，跨版本比较去掉时间戳后的 dispatch / render 事件载荷及各自出现次数。

**计算纹理跨通道复用（2.72 §114）。** [check_dispatch.py](../analysis/check_dispatch.py) 已包含 [13 项 NIR 检查](../analysis/check_guarded_channels.c)。在仓库根目录执行 `python3 tools/fixtures/fsrun_guarded_channels.py "$DIR"`，同步输出目录后，从该目录按下例对照 Linux 默认值和位 10。仅 `channels` 应复用采样，其余用例分别改变坐标、条件、纹理句柄或插入写入。 复现 §114 原值用 900 / 1924。

```sh
(
  set -e
  . ./env.sh
  export MESA_SHADER_CACHE_DISABLE=true FSRUN_PASSES=1
  for c in channels coord condition handle write
  do
    for vn in 62340 63364
    do
      PAN_G2_GCM_VN="$vn" FSRUN_DUMP="$c-$vn.raw" vulkan_fsrun "$DRIVER" "$c.spv" 32 32 1
      cmp "$c-$vn.raw" "$c.bin"
    done
  done
)
```

**共享读取与循环外提（2.72 §111）。** 在仓库根目录执行 `python3 tools/fixtures/fsrun_shared_loop.py "$DIR"`，生成 6 份 SPIR-V、输入与 CPU 参考。同步后将 `DIR` 指向平板上的目录，`DRIVER` 用 glibc 库绝对路径。对照关闭位 8、9 与当前 Linux 默认值，保留位 12–15。

```sh
(
  set -e
  cd "$DIR"
  . ./env.sh
  export FSRUN_INDIRECT=1 FSRUN_PASSES=1 MESA_SHADER_CACHE_DISABLE=true
  unset PAN_G2_GCM_VN
  for c in odd live even dynamic barrier write
  do
    PAN_G2_GCM_VN=61572 FSRUN_DUMP="$c-61572.raw" vulkan_fsrun "$DRIVER" "$c.spv" 32 64 1
    FSRUN_DUMP="$c-default.raw" vulkan_fsrun "$DRIVER" "$c.spv" 32 64 1
    cmp "$c-61572.raw" "$c.bin"
    cmp "$c-default.raw" "$c.bin"
  done
)
```

保留外提、只关闭配对用 62084。§111 原对照为 132 / 644 / 900。计时去掉 `FSRUN_DUMP`，对 `live` 和 `odd` 分别设 `FSRUN_PASSES=280`，按 §101 用 `--pairs 12 --sessions 4`。逐组检查先测顺序和耗时分布。

**计算循环不变量（2.72 §109）。** 在仓库根目录指定新目录 `DIR`，执行 `python3 tools/fixtures/fsrun_loop_alu.py "$DIR" --steps 8` 生成并验证 30 个固定 8 次迭代的用例。将输出放入平板目录并将 `DIR` 指向该目录，`DRIVER` 指向 glibc 库。下例只切换位 7，先比对两档的单次输出。§109 原对照为 4 / 132。

```sh
(
  set -e
  export FSRUN_GROUPS=1024x1 FSRUN_ROBUST=1 FSRUN_PASSES=1 MESA_SHADER_CACHE_DISABLE=true
  export FSRUN_OUTPUT=s0b0 FSRUN_SSBO_s0b0="$DIR/zero.bin" FSRUN_UBO_s0b1="$DIR/params8.bin"
  unset PAN_G2_GCM_VN
  for i in iter0-20 iter5-20; do
    PAN_G2_GCM_VN=62212 FSRUN_DUMP="$i-old.bin" vulkan_fsrun "$DRIVER" "$DIR/$i.comp.spv" 256 256 1
    FSRUN_DUMP="$i-new.bin" vulkan_fsrun "$DRIVER" "$DIR/$i.comp.spv" 256 256 1
    cmp "$i-old.bin" "$i-new.bin"
  done
)
```

计时改用 `FSRUN_PASSES=380`，去掉 `FSRUN_DUMP`，按 §101 分 4 组交错 12 对。动态循环另用空目录生成，省略 `--steps`，分别换用 `params0.bin` 和 `params1.bin` 核对跳过循环和执行一次的结果。

**方向滤波（2.72 §106）。** 在仓库根目录编译 [fsrun_directional_filter.comp](../fixtures/fsrun_directional_filter.comp)，默认 32 个抽头。横向、纵向、斜向分别用 `STEP/YSTEP` 为 `1/0`、`0/1`、`9/2`。下例用 §55 捕获的 `im14`，可换成同样紧排的 640×368 RGBA16F 纹理。

```sh
glslangValidator -V -DSTEP=1 -DYSTEP=0 tools/fixtures/fsrun_directional_filter.comp -o hori.spv
export FSRUN_GROUPS=80x46 FSRUN_PASSES=6 FSRUN_ROBUST=1 FSRUN_OUTPUT=s0b1
export FSRUN_TEX_FORMAT_b0=97 FSRUN_TEX_FORMAT_b1=97 FSRUN_TEX_FILE_b0=im14
export MESA_SHADER_CACHE_DISABLE=true
PANVK_G2_TASK_THREADS=0 vulkan_fsrun "$DRIVER" hori.spv 640 368 38
unset PANVK_G2_TASK_THREADS
vulkan_fsrun "$DRIVER" hori.spv 640 368 38
```

先比较两次输出哈希，计时按 §101 用 `fsrun_pair.py --modes 0 default --sessions 4 --pairs 12` 交错，包装脚本在 `default` 档取消设置 `PANVK_G2_TASK_THREADS`。每次提交 6 次有序派发，按每次派发比较计数器。

**共享数组转置（2.72 §70）。** 上面的主机检查含 [8 个 NIR 正反例](../analysis/check_wls_transpose.c)。另用 [wls_transpose.comp](../fixtures/wls_transpose.comp) 交叉测试 `LENGTH` 3/9 和 `CROSS_LANE` 0/1。复现 §70 时，每个模块用 `PAN_G2_BDA_PUSH` 5/69 各跑一次，逐字节比较完整输出和 llvmpipe 参考。保留 exp477b 起的 Linux 默认位 7 时，循环和 `cmp` 中的两档改为 133/197。只有 `CROSS_LANE=0` 允许转置。下例为 9 个元素的私有行。

```sh
glslangValidator -V -DLENGTH=9 -DCROSS_LANE=0 tools/fixtures/wls_transpose.comp -o wls.spv
spirv-val wls.spv
python3 -c 'from pathlib import Path; Path("zero.bin").write_bytes(bytes(32*24*16))'
for mode in 5 69; do
  PAN_G2_BDA_PUSH="$mode" FSRUN_OUTPUT=s0b0 FSRUN_SSBO_s0b0=zero.bin \
    FSRUN_DUMP="wls-$mode.bin" vulkan_fsrun "$DRIVER" wls.spv 32 24 3
done
cmp wls-5.bin wls-69.bin
```

**间接派发与工作组共享内存（2.72 §65）。** 在仓库根目录编译 [indirect_wls.comp](../fixtures/indirect_wls.comp)，下例为 4 行、72 字。其余 `ROWS/WORDS` 组合为 6/72、8/72、12/72、4/40、8/40、8/8。输出宽 1024、高为 `32 × ROWS`。用不同的 `FSRUN_DUMP` 文件比较 `PANVK_G2_INDIRECT_REG_TASK` 0/1，另去掉 `FSRUN_INDIRECT` 核对直接派发。

```sh
glslangValidator -V -DROWS=4 -DWORDS=72 tools/fixtures/indirect_wls.comp -o w4-72.spv
FSRUN_GROUPS=128x32 FSRUN_ROBUST=1 FSRUN_INDIRECT=1 FSRUN_TEX_FORMAT_b0=109 \
  PANVK_G2_INDIRECT_REG_TASK=1 FSRUN_DUMP=w4-72.1 vulkan_fsrun "$DRIVER" w4-72.spv 1024 128 1
```

**计算纹理读取调度（2.72 §54）。** 普通用户将 `drv/quick465.zip` 解压到可写、可执行的目录，进入该目录，确认 `vulkan_fsrun` 有执行权限，运行 `sh wait_tex_check.sh /绝对路径/Android驱动.so`。[脚本](../device/wait_tex_check.sh) 对 [wait_tex.comp](../fixtures/wait_tex.comp) 的 128×128 和 512×512 输出按默认、位 26、位 26 加 29 正反序逐字节比对。应显示 `128 matched` 和 `512 matched`。此检查只比较三档输出。

**有条件执行纹理聚集（2.72 §63）。** 在仓库根目录用 `glslangValidator -V tools/fixtures/guard_gather.comp -o guard.spv` 编译[正例](../fixtures/guard_gather.comp)，再加 `-DSHARED_GATHER` 编为 `shared.spv`。设 `FSRUN_ROBUST=1`，以普通用户运行 `vulkan_fsrun "$DRIVER" "$SPV" 256 256 1`。固定 Linux 库，`$SPV` 依次取上述两个文件，每个文件分别设 `PAN_G2_GCM_VN=62340` 和 `62404`（§63 原对照为 4 / 68），用不同 `FSRUN_DUMP` 文件逐字节比较同一模块两档输出。检查 NIR，正例开启后 `tg4` 应移入分支，反例还要在分支外读取采样值，两档应一致。

**移位与位运算合并（2.72 §74）。** 在仓库根目录编译 [shift_logic.comp](../fixtures/shift_logic.comp)，用 [shift_logic.py](../analysis/shift_logic.py) 生成 CPU 参考。覆盖 0–31 位动态移位、左右操作数、移位结果复用、算术右移和取反。用 Resilio 将 `shift.spv`、`ref.bin`、`zero.bin` 送到平板，在同一目录以普通用户运行下半段。`DRIVER` 指向 Linux 驱动库，保持 `PAN_G2_ISEL` 位 16 默认开启。每个线程写 12 个 32 位字，4096 个线程的输出应与参考逐字节一致。

```sh
glslangValidator -V --target-env vulkan1.1 tools/fixtures/shift_logic.comp -o shift.spv
spirv-val --target-env vulkan1.1 shift.spv
python3 tools/analysis/shift_logic.py ref.bin
dd if=/dev/zero of=zero.bin bs=196608 count=1

# 平板
FSRUN_GROUPS=64x1 FSRUN_SSBO_s0b0=zero.bin FSRUN_OUTPUT=s0b0 \
  FSRUN_ROBUST=1 FSRUN_DUMP=shift.bin vulkan_fsrun "$DRIVER" shift.spv 4096 1 3
cmp ref.bin shift.bin
```

**整数移位加法与零扩展（2.72 §77）。** [word_math.comp](../fixtures/word_math.comp) 覆盖常量和动态移位、重复使用的结果、8 位和 16 位无符号数参与的加法与乘法，以及有符号对照。在仓库根目录生成模块和 [CPU 参考](../analysis/word_math.py)，用 Resilio 将 `math.spv`、`math-ref.bin`、`math-zero.bin` 送到平板。在同一目录以普通用户运行下半段，`DRIVER` 分别指向基线和待测 Linux 库。每次都要与参考逐字节比较，4096 个线程各写 32 个 32 位字，共 524288 字节。

```sh
glslangValidator -V --target-env vulkan1.1 tools/fixtures/word_math.comp -o math.spv
spirv-val --target-env vulkan1.1 math.spv
python3 -B tools/analysis/word_math.py math-ref.bin
dd if=/dev/zero of=math-zero.bin bs=524288 count=1

# 平板
FSRUN_GROUPS=64x1 FSRUN_SSBO_s0b0=math-zero.bin FSRUN_OUTPUT=s0b0 \
  FSRUN_ROBUST=1 FSRUN_DUMP=math.bin vulkan_fsrun "$DRIVER" math.spv 4096 1 3
cmp math-ref.bin math.bin
```

另用 [word_mix.comp](../fixtures/word_mix.comp) 分离运算和大量输出写入的开销。上面编译和校验的文件改为 `word_mix.comp` 和 `mix.spv`，生成参考时加 `--mix`，零缓冲大小改成 32768 字节。网格不变，每个线程在寄存器内循环 64 次后写两个字。先比输出，再用 `FSRUN_WINDOW=1` 记录多次提交，分别比较每次派发的计数和每次提交的等待时间。

**固定次数的采样循环（2.72 §67）。** 在仓库根目录编译 [sampling_loop.comp](../fixtures/sampling_loop.comp)。`TRIPS` 依次取 2、4、8、16、17、32，分别测阈值 4、4、8、16、16、16。另在 16 次时分别加 `-DFORCE_UNROLL`、`-DKEEP_LOOP`，用阈值 4 验证显式提示。各模块用 `spirv-val` 检查。比较 llvmpipe 与 Mali 前，两端使用同一份小端 RGBA16F 原始纹理（SHA256 前缀 `440550e9`）。`PAN_G2_UNROLL` 取阈值乘 256，另设 0 对照默认路径，每次换用独立的输出文件。

```sh
glslangValidator -V -DTRIPS=16 tools/fixtures/sampling_loop.comp -o l16.spv
python3 - <<'PY'
import struct
from pathlib import Path
block = b''.join(struct.pack('<H', 0x3000 + (i*419 + j*971) % 3072)
                 for i in range(1024) for j in range(4))
Path('fixed.bin').write_bytes(block * 256)
PY
FSRUN_GROUPS=64x64 FSRUN_TEX_FORMAT_b1=109 FSRUN_ROBUST=1 FSRUN_TEX_FILE_b0=fixed.bin \
  PAN_G2_UNROLL=4096 FSRUN_DUMP=l16.4096 vulkan_fsrun "$DRIVER" l16.spv 512 512 1
```

实机以普通用户运行。`ANDROID_DRIVER` 和 `DRIVER` 分别指向同版 Android 和 Linux 驱动库的绝对路径。在 `compute464b` 目录用位 3 跑一轮八组检查，网格用例自行切换 0、4、3、7、16、23。重视角分别比较 0/8 和 0/16。下例复现 §52 的 `quick462` 对照，固定 WLS 阈值 108 MiB，先测 7 再测 3。该基准只做直接派发，着色器无需 TLS，不能检验位 3、4。其余开关恢复默认，两个结果目录都要是新目录。

```sh
PANVK_G2_DISPATCH_PACK=8 sh compute_checks.sh "$ANDROID_DRIVER"
# 切换到 quick462 解压目录
SAMPLES=61 PANVK_G2_WLS_BUDGET_MB=108 PANVK_G2_DISPATCH_PACK=7 sh tablet.sh "$DRIVER" full7
SAMPLES=61 PANVK_G2_WLS_BUDGET_MB=108 PANVK_G2_DISPATCH_PACK=3 sh tablet.sh "$DRIVER" full3
```

<a id="四组计算着色器检查"></a>
<a id="五组计算着色器检查"></a>
<a id="六组计算着色器检查"></a>
<a id="七组计算着色器检查"></a>

### 八组计算着色器检查

优先用 Resilio 的 `drv/compute464b.zip`，共 15 个 SPIR-V。[spill_compact](../device/spill_compact_check.sh) 用 `PAN_G2_SPILL` 17 和 49 各启动一次，每次把直线用例 `62.spv` 和分支用例 `75.spv` 一起跑 3 遍。另以 `PAN_G2_SPILL=65` 启动一次，跑 3 遍减法用例 `84.spv`。三种用例都核对完整输出哈希。使用 464b 版脚本，临时目录设在当前可写目录下，避免 DroidDeck 无权写入系统临时目录。脚本退出时清理临时输出，另行导出减法用例后，可用 `python3 tools/analysis/spill_pressure.py --groups 8 --reloads 84.spv.out` 核对 CPU 参考值。

[grid_reuse](../device/grid_reuse_check.sh) 在同一管线和同一输出位置连续执行直接、间接、间接、直接派发，检查工作组数量是否刷新。每档跑 3 遍，确认 `0=5cf0af6e differ=0` 并核对整块 4 MiB 输出。用 `python tools/analysis/grid_reuse.py` 生成 CPU 参考摘要，附加 `grid_reuse.spv.out` 路径可定位首个不符字节。

[spill_loop](../shaders/spill_loop.comp) 测 `PAN_G2_SPILL` 1、5、17，手动导出后用 `python tools/analysis/spill_pressure.py --groups 8 dump/spill_loop.spv.out` 核对。[branch_load](../shaders/branch_load.comp) 在 Android 测 `PAN_G2_GCM_VN` 24580 和 24596（Linux 仅切换位 4 用 62340 / 62356，原 Android 对照为 4 / 20），用 `python tools/analysis/branch_load.py` 生成 CPU 参考摘要。重建时在 WSL 仓库根目录执行以下命令。

```sh
sh tools/csrun-build.sh
mkdir -p tools/work/tg
sh tools/compute-checks-build.sh tools/work/tg/compute464b.zip
```

按上一节跑过八组检查后无需重跑。单独运行时，普通用户解压到可写、可执行的目录，进入该目录，确认 `vulkan_csrun` 有执行权限，运行 `sh compute_checks.sh /绝对路径/Android驱动.so`。[脚本](../device/compute_checks.sh) 拒绝 root，先验证 `SHA256SUMS`，再打印驱动哈希和每项的 PASS 或 FAIL。单项失败仍跑完其余项目，最后返回非零。详细日志留在当前目录，路径见首行 `log=`。

### 跨基本块常量复用

运行 `glslangValidator -V --target-env vulkan1.1 tools/shaders/incoming_const.comp -o incoming_const.spv`。将生成的 SPIR-V、Android 版 `vulkan_csrun` 和 [incoming_const_check.sh](../device/incoming_const_check.sh) 放在 `quick453a.zip` 根目录。用 `python tools/analysis/incoming_const.py` 复核 4 MiB 输出的参考摘要。

普通用户解压到可写、可执行的目录，进入该目录，确认 `vulkan_csrun` 有执行权限，运行 `sh incoming_const_check.sh /绝对路径/Android驱动.so`。脚本拒绝 root，清除 `CSRUN_ROBUST`，用 §37 的历史配置 `PAN_G2_GCM_VN` 4 和 12 各跑 3 次。手动只对照当前 Android 位 3 用 24580 / 24588。成功时显示 `Both outputs match the reference`（2.72 §37）。DX12 对照使用另一份包 `quick462.zip`。

### 工作组共享内存基址

优先用 `compute464b.zip` 中的 [wls_base_check.sh](../device/wls_base_check.sh)。单独重建时，在仓库根目录运行 `glslangValidator -V --target-env vulkan1.1 tools/shaders/wls_base.comp -o wls_base.spv`。将生成的 SPIR-V、Android 版 `vulkan_csrun` 和脚本放在同一目录。用 `python tools/analysis/wls_base.py` 复核完整输出的参考摘要。

普通用户解压到可写、可执行的目录，进入该目录，确认 `vulkan_csrun` 有执行权限，运行 `sh wls_base_check.sh /绝对路径/Android驱动.so`。脚本拒绝 root，按历史配置 `PAN_G2_BDA_PUSH` / `PAN_G2_GCM_VN` 的 5/4、37/4、5/36 各跑 3 次，成功时显示 `All three outputs match the reference`。当前 Android 仅切换位 5 用 24580 / 24612。旧版 quick452 只测前两组（2.72 §35）。

**常量偏移（2.72 §210）。** 编译 [wls_offset.comp](../shaders/wls_offset.comp)，Linux 库依次设 `PAN_G2_BDA_PUSH` 197 和 709，用 `CSRUN_ROBUST=1 CSRUN_DUMP=<目录> vulkan_csrun "$DRIVER" 32 0 3 wls_offset.spv` 各跑一次。两份输出的 SHA-256 须等于 `python tools/analysis/wls_offset.py` 打印的摘要。Android 对照 5 和 517。

### 计算着色器的寄存器压力

**用空闲寄存器保留和读取溢出值（2.72 §33、§34）。** `quick451.zip` 取代 `quick450.zip`。在仓库根目录编译两组用例。将普通分支的三个 SPIR-V、Android 版 `vulkan_csrun` 和 [spill_keep_check.sh](../device/spill_keep_check.sh) 放在包根目录，半字用例保留在 `half/`。

```sh
mkdir -p half
for n in 64 80 96; do
    glslangValidator -V -DSPILL_BRANCH=1 -DWORDS="$n" tools/shaders/spill_pressure.comp -o "$n.spv"
    glslangValidator -V -DSPILL_HALF=1 -DWORDS="$n" tools/shaders/spill_pressure.comp -o "half/$n.spv"
done
```

普通用户解压到可写、可执行的目录，进入该目录，确认 `vulkan_csrun` 有执行权限，运行 `sh spill_keep_check.sh /绝对路径/Android驱动.so --half`。脚本拒绝 root，以 `PAN_G2_SPILL` 1、5、13、17 各跑每种用例 3 次。校验哈希与重复结果，成功时显示 `All configurations match the reference`。省略 `--half` 时仅测 1、5 的普通分支。手动导出时分目录保存两组结果，给下方 CPU 检查命令分别加 `--branch` 和 `--half`。复现早期 Linux 重场景对照用 3、7、15、19、51。

**跨基本块保留溢出值（2.72 §159）。** exp546a 起 Android 和 Linux 默认开启 `PAN_G2_SPILL` 位 4。仅切换此位，Android 对照 769 / 785，Linux 对照 771 / 787。先在同一平台逐字节核对两档输出，再去掉导出选项交替计时。位 4 优先于位 2、3，单测后两位时先回退到 769 或 771。位 2 和位 4 均跳过内部计算程序。

单测交错 TLS 读回合并（2.72 §50、§51），在同一重视角只切换 `PAN_G2_SPILL`，Linux 用 787/851，Android 用 785/849。复现早期对照用 Linux 3/67、Android 1/65。compute464b 中的减法用例只测 65 的输出，quick462 不覆盖此项。离线用 [tls_verify.py](../analysis/tls_verify.py) 的 `expanded_accesses` 按字比较读写方向和地址顺序，再用 `check_widths` 和 `check_waits` 检查两份机器码。合并会改变目标寄存器，默认的双文件比较还要求寄存器相同。

单测溢出槽压紧时，固定其他开关，Linux 对比 `PAN_G2_SPILL` 787/819，Android 对比 785/817。复现早期对照用 Linux 19/51、Android 17/49。运行 `python tools/analysis/tls_verify.py base.bin candidate.bin --compacted-size BYTES`，用候选着色器每线程的 TLS 字节数替换 `BYTES`（可为 0）。此模式只允许直接标量 TLS 偏移变化，检查槽映射、边界和等待。

在 v15 上对比同一管线的四种编译设置。Linux 版分别用 `PAN_G2_ISEL=12288255` 和 `29065471`，与 `PAN_G2_LATENCY=96` 和 `224` 交叉。保留最终选用的代码。用 `python tools/analysis/tls_verify.py base.bin candidate.bin` 比较 `PANVK_G2_DUMP_BIN` 的两份文件，`replay_nir` 的无头二进制加 `--raw`。不传路径会运行正反例。工具比较直接 TLS 地址、每个字对应的物理寄存器和先后次序，检查宽访问的偶数起始寄存器、16 字节边界与入口可达路径上的等待。查看 `unknown` 和 `reachable` 判断解码及路径覆盖。多入口、间接地址和分歧执行仍要用设备检查。溢出统计在寄存器分配时计算，后续合并的实际消息数看最终机器码。

用 `python tools/analysis/tls_verify.py --scan-reverse base.bin` 筛选反序寄存器对（2.72 §159）。只传一份机器码，`replay_nir` 输出加 `--raw`。`reverse_tls_candidates` 列出 8 字节对齐的直接 TLS 槽，要求恰有一对标量写、至少一对标量读，每对指令相邻，低地址对应奇数寄存器，高地址对应前一个偶数寄存器。遇到未知指令或不足一字的直接 TLS 访问时跳过整个程序。候选仅说明指令形状匹配，仍须另查间接别名、寄存器冲突和改写前后的输出。

用 [spill_pressure.comp](../shaders/spill_pressure.comp) 跨工作组屏障保留一组中间值。必须展开循环，未展开时主要测到动态数组寻址。以下示例用主机 Vulkan 库建立参考值，`CSRUN` 指向编好的 [vulkan_csrun](../vulkan_csrun.c)，`DRIVER` 指向 ICD 的共享库。

```sh
out=tools/work/spill-pressure
mkdir -p "$out/dump"
for n in 60 62 63 64 65 66 67 68 70 72 73 80 84; do
    glslangValidator -V --target-env vulkan1.1 -DWORDS="$n" tools/shaders/spill_pressure.comp -o "$out/raw.spv"
    spirv-opt --target-env=vulkan1.1 -O --loop-unroll -O "$out/raw.spv" -o "$out/$n.spv"
    spirv-val --target-env vulkan1.1 "$out/$n.spv"
done
CSRUN_DUMP="$out/dump" "$CSRUN" "$DRIVER" 8 65536 2 "$out"/[0-9]*.spv
python tools/analysis/spill_pressure.py --groups 8 "$out"/dump/[0-9]*.spv.out
```

核对 `differ=0` 和 CPU 对照的输出数。在 Mali 上分别用 `PAN_G2_SPILL=1` 和 `3` 对照。每次用新的输出目录，输入文件保留数字文件名。只做离线编译时，用 `CSB_R=0`、`PAN_G2_RA_STATS=1`、`PAN_G2_SPILL_CHECK=1`、`PAN_G2_FLOW_CHECK=1`、`PANVK_G2_MARK=1`、`MESA_SHADER_CACHE_DISABLE=true` 配合 [vulkan_csbench](../vulkan_csbench.c) 和 [fakekbase](../fakekbase/run.sh)。`RA_RETRY` 记录候选选择，`panvk mark: compiled` 记录最终二进制。shaderdb 可能报告多个候选，最后一条未必被采用。离线编译不验证 GPU 输出。 `CSB_R=0` 只建管线，跳过每个绑定的资源初始化和描述符集分配，支持一维常量长度的描述符数组。实际执行时仍跳过这类数组。 `CSB_R=0` 也支持 SPIR-V `OpTypeSampledImage` 的 1D、2D、3D、Cube 组合图像采样器及其一维定长数组，纯录制和实际派发模式仍跳过这类程序（2.72 §124）。

- 每帧计数器：在仓库根目录跑 `python tools/analysis/perframe.py '<正则>' 标签=tools/work/lor-if104/sgtotk/cN/b1@<fps> ...`。GPU 占比：`tools/analysis/busy.py`。热度加权的指令构成：`tools/analysis/unitsrc.py`、`movsrc.py`（输入是 `PANVK_G2_FS_PROFILE` 加 `DUMP_BIN` 的结果）。
- LOR 每帧 GPU 周期：`python tools/analysis/lorcpf.py <cnt.json>...`（chain391 计数器模式的结果），`--ratio a.json b.json` 列出每帧变化超过 3% 的计数器（2.70 §3）。改了游戏设置时每帧 tile 数或三角形数可能变，行末标 `TILES!=TRIS` 时两种都不可靠，要用那一轮 `.log` 里游戏自己的 `frame=` 计数核对（2.70 §9）。
- 主机回放：WSL clone 里 `ninja -C driver/build-host && python3 tools/build_helpers.py`（先把改动同步过去），然后 `tools/build/bin/replay_nir <nir> /root/o.bin`。`BIFROST_MESA_DEBUG=shaderdb` 打统计行（静态计数以它为准），`=shaders` 打 IR 和反汇编；编译器开关用环境变量（`PAN_G2_ISEL=...`）。TOTK 语料在 `tools/work/lor-if104/sgtotk/nir`（155 个片元、2 个顶点），SPIR-V 在 `sgtotk/spv`。`MALI_G2_REPLAY_MEDIUMP=1` 把 32 位浮点 ALU 都改成 16 位，用来查编码。
- **旧 NIR 回放**。提交 `247e65c` 加入 `clper_pan`，排在它后面的 intrinsic 编号都加了 1。对已知采用前一版编号的样本（当前 WSL 的 `/root/corpus` 三组），用 `python3 tools/build_helpers.py --pre-clper` 额外生成 `tools/build/bin/replay_nir_pre_clper`，把这个工具作为第二个参数传给 `ctdump.sh`，或在 `cttry.sh` 标签前加 `--pre-clper`。新版样本用普通的 `replay_nir`。两种文件头相同，按采集版本分开存放。输出目录要用新路径，`ctdump.sh` 会清空该目录。无样本或有回放失败会返回非零状态，先查 `times.txt` 第二列的退出码。
- 编译耗时（2.70 §46）：在 WSL 里 `bash tools/ctdump.sh <输出目录> <replay 二进制>` 把 `/root/corpus/<组>/*.nir` 全部编一遍，留下每个二进制、统计行和每个的毫秒数；改了编译器后 `bash /mnt/c/.../tools/cttry.sh <标签> <改过的文件>...` 把文件拷进 WSL 的 clone、重编、再编一遍语料，和 `/root/ct-base` 逐字节比，列出最慢的几个前后对比。单个着色器的热点：`MALI_G2_REPLAY_PROF=<文件> replay_nir <nir>` 每毫秒 CPU 时间采一次调用栈，`python3 tools/ctprof.py <文件>` 汇总。平板上的建管线时间用 `vulkan_fsrun` 加 `FSRUN_COMPILE_ONLY=1`、`MESA_SHADER_CACHE_DISABLE=true`（chain425），采样见 chain426。平板的 `date +%N` 不补零，计时用 `/proc/uptime`。WSL 的 apt 里有个包装到一半，装不了 perf，主机上用上面的采样。
- 主机上查内存错误：另配一个 `driver/build-asan`（和 `build-host` 同样的选项加 `-Db_sanitize=address -Db_lundef=false`），`python3 tools/build_helpers.py --mesa-build build-asan`，运行时设 `ASAN_OPTIONS=detect_leaks=0`。`build_helpers.py` 会覆盖 `tools/build/bin/replay_nir`，先把普通版备份出来。
- 渲染线程的 CPU 采样：`simpleperf record -t <线程> -e cpu-clock`，再 `report-sample`，用 `tools/cpuprof_syms.py` 对到没 strip 的驱动（写法见 `chain378.sh` 的 `sp`）。
- 构建偶尔报 `panfrost_compile … list_validate` 断言（只见于 v7 的内置 shader）：重跑即可，原因未知（2.69 §139）。
- 从平板取二进制文件用 `adb exec-out 'su -c "cat ..."' > 文件`；`adb shell cat` 走终端，会把 `\n` 改成 `\r\n`。
- v15 二进制反汇编：`python tools/v15_disasm.py <文件或目录> [最少字数]`。
- 统计溢出：`python tools/spillscan.py <panvk-bin 目录> [个数]`，列出 `LOAD` / `STORE` 最多的二进制。
- 按 pass 比较 GPU 时间：应用加 `LARECOMP_GPUPROF_AT=<帧>`，再 `python tools/totk_passes.py -n 30 vendor=<日志> ours=<日志>`。
- TOTK 户外存档：`python tools/totk_savepos.py`（用法见文件头），只改副本，应用用 `LARECOMP_SAVE_DIR=<目录>` 读。chain372 是完整的例子。
- 原厂对同一个 shader 编出的机器码：用 `BUFBENCH_DUMP` 取原厂的 pipeline cache，再跑 `python tools/analysis/mbs.py <cache.bin>`；我们的 cache 也能读。游戏里的原厂 shader 用 `tools/analysis/vshader.py`（数据在 `tools/work/vsnap290`）。
- 锁频下每三角形 `GPU_ACTIVE` 差距的拆分：`tools/analysis/gapsplit.py`；单次 `counter_percore` 抓取按某个计数器归一：`cnt1.py`；片元 shader 里属性单元消息的粗略排名：`attrsrc.py <prof 目录>`（静态条数 × 线程数，循环只算一次，没走的分支也算）。
- 只依赖 uniform 却逐线程执行的指令：`python tools/analysis/uniops.py <panvk-bin 目录>`（下界）。原厂 VT 环里每个 pass 的计算任务：`vtcompute.py`（要本地的 `tools/work/vsnap290`）。按顶点数加权：`vsweight.py <prof 目录>`（chain295）。
- 每队列 GPU 时间线（u_trace，exp202 起 kbase 可用，2.69 §95–96）：游戏里设 `debug.mesa.gpu.traces=print_csv`、`debug.mesa.gpu.tracefile=/data/user/0/<包名>/files/ut-%p.csv`、`debug.mesa.panvk.utrace.clone.mem.size=67108864`（流程见 `tools/device/chains/chain273.sh`）。render 结束事件 flags 第 28–29 位、barrier 结束事件 `sync_wait` 第 4–5 位是子队列号。链里用 awk 截 10 s 的区间文件，本地 `python tools/analysis/utrace_overlap.py <label>-iv.txt <fps>`。开追踪 fps 约低 14%、`GPU_ACTIVE` 每三角形约 +8%，只和同样开追踪的轮比。

- 画面闪烁：平板上 `screenrecord --size 1704x1136 --bit-rate 40000000`，取回后 `python tools/flicker.py <录像> [截图目录] [条数]`，列出只在一帧里变了的块和整屏亮度突变，并存前后各两帧的小图。火焰、镜头切换、刚出现的文字也会被标出，要自己看图判断（2.69 §135）。
  - `python tools/flips.py <录像> ...`：只数“一大片只变了一帧”的次数，适合比较很多段录像。
  - `python -I tools/stillflip.py <录像> ...`：只在镜头基本不动时找“只变了一帧”的小块，误报很少，同时报告判断了多少帧；镜头移动的部分要自己看。
  - `python -I tools/cutflip.py <录像> ...`：TOTK 第一段过场切镜头后人物火光闪一帧的专用检测（录法见 `tools/device/chains/chain367.sh`），会核对录到的是不是那次切镜头。
- TOTKDroid 自带的诊断（经启动环境变量传入，见 `tools/device/chains/chain354.sh`、`chain356.sh`）：`LARECOMP_GPUPROF_AT=<帧>` 逐 pass 计时（每个 pass 之间等 GPU 跑空，只能比同一个 pass，不能相加当整帧），用 `python tools/totk_gpuprof.py 名字=<日志> ...` 汇总；`LARECOMP_DEBUG_FRAME=<帧>` 加 `LARECOMP_DEBUG_RT=<序号>` 把每个 pass 的渲染目标存成 PNG；`LARECOMP_SAVE_MSL=1` 存 GLSL；`LARECOMP_VK_NO_PIPELINE_CACHE=1`、`LARECOMP_VK_NO_SPIRV_CACHE=1` 模拟第一次运行，不用删缓存文件。
  - 查某个 uniform 的值：`LARECOMP_LOG_FS_CB=<片元着色器哈希>:<0 顶点/1 片元>:<cb 号>:<起始行>:<行数>` 正常速度下每帧记一行（`[fscb]`，是 CPU 看到的内容，GPU 读到的可能更旧）；`LARECOMP_DUMP_CBUF_FS=<哈希>` 在调试帧里把这些绘制的 uniform 全打出来。哈希在 `LARECOMP_DEBUG_FRAME` 的绘制列表里。
  - `LARECOMP_DEBUG_DIR=<目录>` 改调试图片的位置（要应用能写：root 建好目录再 `chown` 给应用），`LARECOMP_DEBUG_FRAMES=<帧数>` 连续多帧，`LARECOMP_DEBUG_NO_PASSES=1` 只要绘制列表不要图片。
  - 录像和应用帧号对不上时，用相机矩阵定位切镜头：日志里的 `[vk] t=` 行不是录像结束的时刻，按它倒推会错几百帧。

## 属性名

环境变量名转小写、`_` 换成 `.`、加 `debug.mesa.` 前缀：`PAN_G2_ISEL` → `debug.mesa.pan.g2.isel`，`PANVK_G2_HSR` → `debug.mesa.panvk.g2.hsr`。设置用 `adb shell su -c 'setprop ...'`，空字符串表示恢复默认。

## 测量注意事项

这些是踩过的坑。每次 A/B 之前先过一遍。

- **GPU 受限时测编译器。** TOTK 的 A/B 锁 GPU 238.74 MHz、DDR 2750（链脚本里的 `pinfreq.sh` 每秒重设一次）。412.8 MHz 时 GPU 只忙 65–69%，发射少了也看不出时间变化，那时“编译器改动不省时间”的结论不适用（2.69 §74）。
- **看每帧 `GPU_ACTIVE`，fps 为辅。** 同一驱动单轮 fps 能差 0.5–1 fps；`perframe.py` 的每帧计数器重复性在 2% 以内。
- **dmesg 只保留约 13 分钟。** 链脚本每轮之后就查，判据包括 `CS FATAL`。
- **用户在玩游戏时不跑合成测试。** 开始前先 `pidof io.github.freefrank.lostodyssey com.totkrecompandroid`。
- **平板空间紧。** 实验结束删掉不用的 `drv/exp*`、截图和 trace。

- **同一天、同一位置先测基线，轮换 A/B 顺序。** 轮次先后会带来 1–2 fps 的偏差，先跑的那一轮偏快（2.14、2.13）。判断收益时以每帧计数器为主，帧率为辅（2.14）。
- **先预热，再看 skipped 和 building。** pipeline 和 shader 缓存一换驱动就作废。没有预热的轮次会跳过 draw，帧率虚高（2.4）。TOTK 日志每 2 s 的 `[vk] t=` 行里 `skipped` 必须是 0（`chain-exp3.sh` 统计）。LOR 日志里 `building=` 必须是 0（2.13、2.20）。
- **换驱动库会让 LOR 管线缓存失效。** exp42 和 exp55 不能交错跑，要分块，每块先预热。只改编译器 key 的构建（PD、FC）可以交错（2.20）。
- **锁 GPU 频率，并注意 CPU 调频。** 不锁频时，单轮帧率主要取决于 GPU 和 CPU 簇（policy4）的调频状态。LOR 分快、慢两种状态，A/B 要按状态分组（2.20）。`gpufreq_usage` 那一行不动，只说明 GPU 没下电，不是原因（2.20）。锁定用 `gpufreq_core` 的 979.2 MHz。`gpufreq_top` 的 sysfs 标称值不能直接当频率用（2.14）。
- **锁 DDR 频率。** `LOR_DDR=1 sh lorbench.sh …` 在这一轮里把 `ddr_devfreq` 的 `min_freq` 抬到最高档，结束后恢复。不锁时 DDR 在 4200–9600 MHz 之间跳，我们和原厂的每帧 GPU 时间都跟着变 13–16%，比大多数开关的效果大（2.26）。链脚本被 `kill -9` 时不会恢复，要手工写回 836000000。
- **LOR 120 fps 的 A/B 看锁频下的每帧周期。** 用 chain391 的计数器模式、频率写 `979200000`（同时锁 top 和 DDR 9600），再用 `lorcpf.py`：同一设置两轮差 1% 以内，被限到 60 fps 的采样也能用。`win=1` 的帧率同一设置在 103–114 之间跳，只用来最后确认。系统调频时同样的工作每帧周期在 8.6–10.5 M 之间换档，不要拿系统调频的轮做 A/B（2.70 §3）。`win=1` 的轮还要看 `-win.txt` 逐秒的 `ddr=` 和帧率：整轮只有 70–90 fps 的是慢启动（有的伴随 DDR 在 4200–9600 之间来回跳，原因没有核实），不能和正常的轮比（2.70 §10）。同一条链里重复的轮，文件名后面加 `-r2`、`-r3`。从 exp283 起 LOR 进程里 `VT_TRACK` 默认就是 162，和 exp282 及更早的轮比时要对齐这个开关（2.70 §11 就是因为一边带一边不带而误判）。
- **对原厂按帧比，不按 quad 比。** 原厂的 HSR prepass 多光栅化约 15% 的 quad，片元线程数却相同；按 `FRAG_QUADS_RAST` 归一会把差距放大。同一驱动不同轮之间可以除以 quad 数（2.69 §85）。
- **新加的诊断统计行要以 `recstat` 等已放行的前缀开头。** `PANVK_G2_TRACE_AFTER_S` 生效时，trace 文件只收固定前缀的统计行（`panvk_g2_trace.c`），别的行在采样窗口前就被丢了（2.69 §85）。
- **计数器按每帧或每三角形归一。** 每帧 GPU_ACTIVE 和 ITER_FRAG_ACTIVE 的重复性在 2% 以内（2.14）。不同场景之间要先归一（2.12、2.17）。
- **后台 GPU 负载。** 平板空闲时 Wallpaper Engine（`io.wallpaperengine.weclient`）一直在用 GPU。计数器要覆盖整个采样窗口，并减去空闲基线。壁纸被遮住时停止，Settings 在前台空抓 GPU_ACTIVE 约 200 万（2.13）。LOR 全屏时不受影响（2.13）。
- **后台负载会抬高锁频 TOTK 的 fps。** GPU 锁频时 TOTK 的 GPU 只忙约 75%，fps 不只由 GPU 决定（§91）。有一轮从 18.5 跳到 21.7，当时 Google Play 在后台更新；推断是 CPU 频率被抬高，没有证实。只比较 `GPU_ACTIVE MHz` 相近的轮。看 `gapsplit.py` 的 `GPU_ACTIVE MHz`，明显偏离同组的轮作废，用 logcat 查当时的后台活动（2.69 §118）。
- **顶点侧的对比工具。** `vulkan_vscompile` 把同一份顶点 SPIR-V 在两个驱动上只编译、不提交，取出 pipeline cache 里的机器码，`python tools/analysis/vscompare.py <标签>` 汇总（§128）。`tools/vcost-build.sh`（在 WSL 里跑，输出 `tools/build/vcost`）生成 `tiles_vcost` 的各个变体和 `tiles_nopersp`，上机见 chain309、chain310（§130）。`vulkan_tiles` 的 `MALI_G2_TILES_VERTICES=n` 设第一个 draw 的顶点数，`MALI_G2_TILES_PASS_INSTANCE=1` 让 `gl_InstanceIndex` 按 pass 递增；一次最多 1000 帧。
- **合成测试的限制。** `vulkan_tiles` 的 tiles.frag 适合做 pass 耗时对照，不能用来判断 shader 质量（2.16）。`tilescnt.sh` 每秒的片元线程只有满屏的约 3%，写回也可能被 CRC 跳过（2.16）。抓计数器要让负载覆盖整个窗口（2.13）。
- **LOR 的 Mesa 磁盘缓存只有 256M。** 应用自己设的上限，已经满了。一条链里交替三组以上编译开关会互相挤掉缓存，每一轮都在后台重编（`building>0`）。每帧 GPU_ACTIVE 不受影响，帧率和 CPU 侧的观察不可信。一条链最多两组设置，或者每组先预热到 `building=0`（2.27）。
- **无人值守时游戏可能起不来。** LOR 在启动时崩过一次，`lorbench` 的按键发到了前台的别的应用上。脚本现在连续 8 次查不到游戏进程就停（2.27）。新写的设备脚本只要发按键，都要先确认前台是目标应用。
- **单 shader 计时用斜率。** `vulkan_fsrun` 每次提交有 0.1–1 ms 的固定开销，用两个 pass 数之间的差算每个 pass 的时间；输入是合成的，带分支的 shader 在游戏内容下会更便宜（2.27）。
- **LOR 的纹理特化缓存。** 2.11 之前，文档中所有 LOR 测量里，大部分 draw 跑的都是通用 shader，纹理 info 没有特化。2.11 之后的数字要先确认 `building=0`（2.11）。
- **补帧和限帧的均匀程度看 SurfaceFlinger 的 present 间隔直方图。** `dumpsys SurfaceFlinger --timestats` 里游戏那一层的 `present2present histogram`（chain405 打出非零的档）。fps 和录屏都看不出间隔是否均匀：录屏的时间戳不是屏幕的时间（2.70 §24、§25）。
- **TOTK 的场景。** 2.2 和 2.4 对基准场景的描述不一致（见 0.5）。比较时要写清楚用的是哪个画面。
- **TOTK 显存。** 必须用 `tools/device/totkbench.sh`，它带显存看门狗（2.1）。
- **工具的坑。** toybox grep 不认 `\|`，过滤要用 `grep -E` 或分两条管道（2.20）。`.gitattributes` 让 `*.sh` 和 `*.py` 保持 LF。Windows 端不要用会把换行改成 CRLF 的编辑器保存设备脚本（[旧环境说明](archive/BUILD_AND_TEST-PROOT.md#63-待适配迁移后先做)）。
- **设备连接。** 平板的无线调试端口断网后会变。用端口扫描（30000–49999）找（2.1）。2.20 时端口为 34275，2026-12-11 起为 34765，2026-12-13 平板重启后为 34779，2026-12-15 为 39027，现在是 5555。`st-send.sh` 自动用 `adb devices` 里已连上的平板（`ADB_SERIAL` 可覆盖），换端口后只需 `adb connect`。
- **内存。** 2.14 的 CPU 采样时整机可用内存只有约 470 MB，swap 用了 5.3 GB。这种状态下的数字要注意。

