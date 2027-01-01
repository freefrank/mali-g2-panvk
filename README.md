# PanVK for Mali-G2

[简体中文](README.zh-CN.md) · [Changelog](CHANGELOG.md) · [Settings](docs/settings.md)

[![Ko-fi](https://img.shields.io/badge/Ko--fi-support-FF5E5B?logo=kofi&logoColor=white)](https://ko-fi.com/dotslash)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/dotslash)
[![Afdian](https://img.shields.io/badge/Afdian-support-946CE6)](https://ifdian.net/a/anothervaporauth)

A Vulkan driver for Arm Mali-G2-Ultra-NX (Valhall v15) on stock Android and on DroidDeck's Linux runtime. It is Mesa's PanVK running on the kernel driver the device already has (kbase, `/dev/mali0`), so it needs no root and leaves the system driver in place.

It is based on [JimVulkan/mali-panvk](https://github.com/JimVulkan/mali-panvk), the port of PanVK to kbase, and on [Mesa](https://gitlab.freedesktop.org/mesa/mesa). Frayxel 2× frame generation is by [shiquc](https://github.com/shiquc/Frayxel-Frame-Generation).

## Requirements

A tablet with XRing O3. For XRing O1, see [below](#xring-o1-experimental).

| | Requirement |
| --- | --- |
| CPU | Armv8.6-A, 64-bit |
| Android | 12 (API 31) or later |
| Linux runtime | glibc 2.38 or later |

## Install

Download from [panvk.dotslash.pro](https://panvk.dotslash.pro) or [Releases](../../releases). Use the first one if GitHub does not load.

**O3 Driver Assistant (optional)**

`O3-Driver-Assistant-0.13.apk`, in English and Chinese:

- Checks for new versions and downloads the driver to `Download/PanVK` on the tablet.
- Sets driver options per Android game and for the Steam games in DroidDeck: overlay, frame generation, frame rate limit and more.
- With root, makes DroidDeck draw the Steam interface with Vulkan for smoother scrolling.

**Driver**

| App | ZIP | Steps |
| --- | --- | --- |
| DroidDeck 0.9.0 | `PanVK-Mali-G2-Preview8-Pair.zip` | More → Components → Drivers → Mix and match → Import .zip. |
| Android app with a Vulkan driver picker | `PanVK-Mali-G2-Preview8-Android.zip` | Import it in the app's GPU driver settings, select it, restart the app. |

In DroidDeck, choose Preview 8 as the Linux runtime driver and leave the Android display driver as imported (Auto). Tapping Auto again can clear the runtime driver and turn MaliBridge back on. Keep MaliBridge and Venus off, then restart the session.

To go back, select your previous driver in the same place and restart the app or session. In DroidDeck, also restore your MaliBridge and Venus settings.

If a game gets slower, try turning [early depth testing](docs/settings.md) off.

## XRing O1 (experimental)

Not yet tested on a real device; save your work before you try it.

Download it from [XRing O1 Experimental 2](../../releases/tag/v0.1.0-o1-experimental.2). The steps are the same as above, with `PanVK-XRing-O1-Experimental2-Pair.zip` for DroidDeck and `PanVK-XRing-O1-Experimental2-Android.zip` for other Android apps.

If you try it, please tell us in an [issue](../../issues): your device, the app or game, what you saw, and a log if you have one.

## Build

On Linux or WSL, with Android NDK r29:

```sh
cd driver
./build.sh /path/to/android-ndk          # Android
./build-linux.sh /path/to/android-ndk    # Linux and DroidDeck, after build.sh
```

The ZIPs are in `driver/dist/`. See [Building the driver](driver/README.md) for the tools and options.

## Support

The driver and the app are free. If they help you, you can support the work on [Ko-fi](https://ko-fi.com/dotslash), [Buy Me a Coffee](https://buymeacoffee.com/dotslash) or [Afdian](https://ifdian.net/a/anothervaporauth).

## License

MIT, see [LICENSE](LICENSE). Some files are under other licenses, listed in [THIRD_PARTY_NOTICES.md](driver/THIRD_PARTY_NOTICES.md).

`driver/src/panfrost/vulkan/lsfg` is GPL-3.0-or-later and is built in only with `LSFG=1`. Such a driver is GPL-3.0-or-later as a whole.

The code was written with heavy use of AI tools. This project is not affiliated with Arm, Xiaomi, Google, DroidDeck or the Mesa project.
