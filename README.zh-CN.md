# Mali-G2 PanVK 驱动

[English](README.md) · [更新记录](CHANGELOG.zh-CN.md) · [设置](docs/settings.zh-CN.md)

[![爱发电](https://img.shields.io/badge/%E7%88%B1%E5%8F%91%E7%94%B5-%E8%B5%9E%E5%8A%A9-946CE6)](https://ifdian.net/a/anothervaporauth)
[![Ko-fi](https://img.shields.io/badge/Ko--fi-%E8%B5%9E%E5%8A%A9-FF5E5B?logo=kofi&logoColor=white)](https://ko-fi.com/dotslash)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-%E8%B5%9E%E5%8A%A9-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/dotslash)

Arm Mali-G2-Ultra-NX（Valhall v15）的 Vulkan 驱动，用于原厂 Android 系统和 DroidDeck 的 Linux 环境。它是 Mesa 的 PanVK，直接用设备自带的内核驱动（kbase，`/dev/mali0`），不需要 root，也不替换系统驱动。

本项目基于 [JimVulkan/mali-panvk](https://github.com/JimVulkan/mali-panvk)（把 PanVK 移植到 kbase 的项目）和 [Mesa](https://gitlab.freedesktop.org/mesa/mesa)。Frayxel 2× 补帧来自 [shiquc](https://github.com/shiquc/Frayxel-Frame-Generation)。

## 要求

搭载玄戒 O3 的平板。玄戒 O1 见[下文](#玄戒-o1实验版)。

| | 要求 |
| --- | --- |
| CPU | Armv8.6-A，64 位 |
| Android | 12（API 31）及以上 |
| Linux 环境 | glibc 2.38 及以上 |

## 安装

在 [panvk.dotslash.pro](https://panvk.dotslash.pro) 或 [Releases](../../releases) 下载。打不开 GitHub 就用前一个。

**O3 驱动助手（可选）**

`O3-Driver-Assistant-0.13.apk`，中英双语：

- 检查新版本，把驱动下载到平板的「下载/PanVK」文件夹。
- 按 Android 游戏设置驱动选项，也能设置 DroidDeck 里的 Steam 游戏：性能浮层、补帧、限帧等。
- 有 root 时，让 DroidDeck 的 Steam 界面用 Vulkan 绘制，滑动更流畅。

**驱动**

| 应用 | ZIP | 步骤 |
| --- | --- | --- |
| DroidDeck 0.9.0 | `PanVK-Mali-G2-Preview8-Pair.zip` | 更多 → 组件 → 驱动 → 自由搭配 → 导入 .zip。 |
| 可自选 Vulkan 驱动的 Android 应用 | `PanVK-Mali-G2-Preview8-Android.zip` | 在应用的 GPU 驱动设置里导入并选中，重启应用。 |

在 DroidDeck 里，Linux 运行时驱动选 Preview 8，Android 显示驱动保持导入后的「自动」。再点一次「自动」可能会清空运行时驱动，并重新打开 Mali 桥接。关闭 Mali 桥接和 Venus，然后重启会话。

要换回去，在同一个地方选回原来的驱动，重启应用或会话。DroidDeck 还要恢复原来的 Mali 桥接和 Venus 设置。

某个游戏变慢时，可以试着关掉[提前深度测试](docs/settings.zh-CN.md)。

## 玄戒 O1（实验版）

尚未在实机上测试，试用前请先存好东西。

在 [XRing O1 Experimental 2](../../releases/tag/v0.1.0-o1-experimental.2) 下载，步骤和上面一样，DroidDeck 用 `PanVK-XRing-O1-Experimental2-Pair.zip`，其他 Android 应用用 `PanVK-XRing-O1-Experimental2-Android.zip`。

试过的话，请在 [Issues](../../issues) 告诉我们设备型号、用的应用或游戏、看到了什么，有日志请附上。

## 编译

在 Linux 或 WSL 上，用 Android NDK r29：

```sh
cd driver
./build.sh /path/to/android-ndk          # Android
./build-linux.sh /path/to/android-ndk    # Linux 和 DroidDeck，先跑 build.sh
```

ZIP 在 `driver/dist/`。需要的工具和选项见[编译驱动](driver/README.zh-CN.md)。

## 支持开发

驱动和 APP 都免费。如果帮到了你，可以在[爱发电](https://ifdian.net/a/anothervaporauth)、[Ko-fi](https://ko-fi.com/dotslash) 或 [Buy Me a Coffee](https://buymeacoffee.com/dotslash) 支持开发。

## 许可

MIT，见 [LICENSE](LICENSE)。部分文件用其他许可，列在 [THIRD_PARTY_NOTICES.md](driver/THIRD_PARTY_NOTICES.md)。

`driver/src/panfrost/vulkan/lsfg` 是 GPL-3.0-or-later，只在用 `LSFG=1` 编译时加入，这样编出来的驱动整体按 GPL-3.0-or-later 授权。

代码大量借助 AI 工具编写。本项目与 Arm、小米、Google、DroidDeck 和 Mesa 项目均无隶属关系。
