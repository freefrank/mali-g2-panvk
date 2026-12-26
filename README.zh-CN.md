# Mali-G2 PanVK 驱动

[English](README.md) · [更新记录](CHANGELOG.md)

本项目将 Mesa 的 PanVK Vulkan 驱动移植到 Android 和 DroidDeck 的 Linux 运行环境，目标是通过改进驱动提升多款游戏的渲染效率。

## 首个预览版 · 0.1.0-preview.1

**准备中。** 两个本地候选包均使用提交 `887e32c` 的驱动代码，尚未打标签或发布。

本版供测试使用，PanVK 启动时会提示尚未通过 Vulkan 一致性认证。Android 默认关闭可选功能 `robustImageAccess2`，Linux 运行时为 DX12 转译开启该功能。试用时请保留能正常工作的旧驱动。

首测仅覆盖搭载 XRing O3 和 Mali-G2-Ultra-NX（Valhall v15）的小米平板。构建面向 Armv8.6-A、Android API 31 及以上和 kbase 内核驱动。DroidDeck 内的 Linux 组件要求 glibc 2.38 及以上。其他机型的兼容性和稳定 60 fps 尚未验证。

### 安装与回退

先记下当前驱动和设置，保留旧版 ZIP。驱动由应用单独加载，系统驱动保持不变。无需 root 或调整频率。

| 使用环境 | 本地候选包 | 安装方法 |
| --- | --- | --- |
| 支持自定义 Vulkan 驱动的 Android 应用 | `PanVK-Mali-G2-Preview1-Android.zip` | 在应用的 GPU 驱动设置中导入 ZIP，选中后重启应用。 |
| DroidDeck 0.9.0 | `PanVK-Mali-G2-Preview1-Pair.zip` | 在「更多 → 组件」选择「配对组合」，导入并选中含 Android 和 Linux 驱动的完整双包。最后在「配置」中关闭 Mali 桥接和 Venus，重启会话。 |

**回退**时，在 Android 应用内切回旧版或系统驱动。DroidDeck 可切回旧配对或 Auto，再恢复原来的 Mali 桥接和 Venus 设置。重启应用或会话后生效。

**可选设置。** G2 补帧 0.5 可全局或按 Android 游戏设置提前深度测试，符合条件的着色器默认开启。若遮挡较少的场景变慢，可关闭后重启游戏。DroidDeck 的 Proton 游戏需在 Steam 设置 → Games → Game environment → Custom 手动填写 `PANVK_G2_EARLY_ZS`，值为 `0` 或 `1`。伴侣 APP 可复制变量名。候选驱动未编入 LSFG，不含 `Lossless.dll`。详见[设置说明](tools/docs/BUILD_AND_TEST.md#伴侣-appg2-补帧)。

## 开发

接手先读[开发交接](tools/docs/HANDOFF.md)，了解当前状态、下一步和文档放置规则。构建和测试流程见 [BUILD_AND_TEST.md](tools/docs/BUILD_AND_TEST.md)，开关见 [KNOBS.md](tools/docs/KNOBS.md)。

**旧版测试记录。** 此前《王国之泪》（TOTKDroid）开放世界场景的帧率明显高于原厂驱动，《失落的奥德赛》大致持平或略好，Eden 的《星之卡比》在记录的测试条件下能稳定 60 fps，未与原厂驱动比较。这些数据均早于首个预览版，具体条件见[开发交接](tools/docs/HANDOFF.md)。

本目录是项目唯一的 Git 根目录，保留了旧驱动与工具仓库的历史，集中保存源码、诊断工具、测试证据、发布物和外部参考。

| 路径 | 内容 |
| --- | --- |
| `driver/` | Mesa/PanVK 驱动源码，原 `/root/mali-panvk` |
| `tools/` | G2 诊断、测试、捕获与发布物，原 `/root/mali-g2-backend` |
| `references/eden/` | Eden Optimized 相关只读源码摘录 |
| `references/eden-upstream/` | Eden 上游渲染器源码（不纳入 Git） |
| `references/malibridge/`、`references/totkdroid/` | 外部参考的克隆，不纳入 Git，来源见 [SOURCES.md](references/SOURCES.md) |
| `toolchain/` | 旧 PRoot 环境的 Meson、Android 依赖和编译工具，不纳入 Git，已于 2026-12-01 删除；重建方法见 [archive/BUILD_AND_TEST-PROOT.md](tools/docs/archive/BUILD_AND_TEST-PROOT.md#从零重建-proot-环境) |

开发环境是 Windows 工作树 + WSL2 构建 + adb / Resilio Sync 连平板（2026-12-07 起）。设备端脚本在 `tools/device/`，每次实验的测试链在 `tools/device/chains/`。

### 工作区约定

- 驱动构建输出只放在 `driver/build-*`（WSL clone 里）；`tools/wsl-build.sh` 的产物在 `tools/work/builds/`。
- 诊断工具构建输出只放在 `tools/build/`，临时日志和 trace 只放在 `tools/work/`。
- 发布驱动保存在 `tools/artifacts/`；只有交付给 Android 应用的 ZIP 才复制到公共 Download。

Policy marker: biblioklept
