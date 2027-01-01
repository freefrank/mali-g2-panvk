# 更新记录

[English](CHANGELOG.md)

## [0.1.0-preview.8](../../releases/tag/v0.1.0-preview.8) - 2027-01-01

- 着色器编译比上一版快一倍以上，换驱动后第一次运行更快就绪。
- 编译大型着色器时占用的内存更少。
- 游戏运行时驱动占用的内存更少。
- 驱动每帧占用的 CPU 更少。

## [0.1.0-preview.7](../../releases/tag/v0.1.0-preview.7) - 2026-12-31

- 修正关闭颜色写入的绘制会丢掉目标原有内容。
- 修正应用切换渲染目标后，深度和颜色输出出错。
- 换驱动后第一次运行，着色器编译快很多，更早到稳定帧率。
- 大型着色器占用的内存带宽更少。
- 计算任务不再等待不相干的渲染。

## [0.1.0-preview.6](../../releases/tag/v0.1.0-preview.6) - 2026-12-31

- 修正 Peanuts Native 里 Hades 启动时闪退。
- 修正部分使用逻辑混合（logicOp）的画面丢失先前内容。
- 驱动占用的内存更少。

## [0.1.0-preview.5](../../releases/tag/v0.1.0-preview.5) - 2026-12-30

- Android 应用新增补帧模式 Frayxel 2×，来自 [shiquc](https://github.com/shiquc/Frayxel-Frame-Generation)。
- 自带 Vulkan 加载器的应用（如 S2Arm）里也有性能浮层和补帧。
- S2Arm：默认打开几何着色器、曲面细分和 transform feedback。
- 修正同时编译很多大着色器时应用退出的问题。
- 超长着色器的编译时间减少约一半。
- 管线缓存更小，读取更快。
- 计算工作组最多支持 1024 个线程。

## O3 驱动助手 0.13 - 2026-12-30

- 补帧设置里可选 Frayxel 2×。
- 装了 DroidDeck 时，也下载其他 Android 应用用的 ZIP。

## [0.1.0-o1-experimental.2](../../releases/tag/v0.1.0-o1-experimental.2) - 2026-12-29

- 玄戒 O1：修正小米平板 7S Pro 上驱动启动失败。

## [0.1.0-preview.4](../../releases/tag/v0.1.0-preview.4) - 2026-12-28

- DroidDeck：Steam 里的游戏也有性能浮层和补帧。
- DroidDeck：驱动读取 O3 驱动助手的设置。

## O3 驱动助手 0.12 - 2026-12-28

- 新增 DroidDeck 设置页，用于 Steam 里启动的游戏。

## O3 驱动助手 0.11 - 2026-12-28

- 界面支持中文和英文，跟随系统语言。
- 精简界面文字。
- 加入支持开发的链接。

## O3 驱动助手 0.10 - 2026-12-28

- 驱动重新分成两个 ZIP：DroidDeck 用一个，其他 Android 应用用另一个。

## O3 驱动助手 0.9 - 2026-12-28

- 驱动只下载一个 ZIP。
- 有 root 时，一键让 DroidDeck 的 Steam 界面用 Vulkan 绘制。

## O3 驱动助手 0.8 - 2026-12-28

配套 APP 首次公开。

- 检查新版本，在 APP 里下载驱动。
- APP 可以在线更新。
- 按 Android 游戏设置驱动选项。

## [0.1.0-preview.3](../../releases/tag/v0.1.0-preview.3) - 2026-12-28

- DroidDeck：等别的程序画完时由 GPU 等待，不再占住 CPU。
- DroidDeck：合成器可以用高优先级的 GPU 队列。
- 修正 `vkCopyImageToImage` 在两张图布局不同时写错位置。

## [0.1.0-o1-experimental.1](../../releases/tag/v0.1.0-o1-experimental.1) - 2026-12-27

玄戒 O1（Immortalis-G925，Valhall v13）的实验包，尚未在实机上测试。

- Linux 端在 Valhall v13 上支持几何着色器和曲面细分。
- 按 v13 的内核驱动调整内存、队列和 tiler 堆的默认值。

## [0.1.0-preview.2](../../releases/tag/v0.1.0-preview.2) - 2026-12-27

- DroidDeck：Steam 界面滑动更流畅，合成画面的 GPU 工作现在排在界面绘制前面。
- DroidDeck：Direct3D 11 游戏更快。渲染 pass 之间重叠更多，多层 16 位深度图改为压缩存放，pass 里用不到的附件不再读取。
- 着色器编译更快。

## [0.1.0-preview.1](../../releases/tag/v0.1.0-preview.1) - 2026-12-27

首个公开版，用于 Mali-G2-Ultra-NX（Valhall v15）。

- 提供两种包：可自选 Vulkan 驱动的 Android 应用用的单包，DroidDeck 0.9.0 用的 Android/Linux 合包。
- 提前深度测试，默认打开，`PANVK_G2_EARLY_ZS=0` 关闭。
- Android 上有性能浮层、限帧和补帧，默认关闭；补帧在 TOTKDroid 里默认打开。
