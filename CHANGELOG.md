# Changelog

[简体中文](CHANGELOG.zh-CN.md)

## [0.1.0-preview.8](../../releases/tag/v0.1.0-preview.8) - 2027-01-01

- Shaders compile more than twice as fast, so the first run after changing the driver gets going sooner.
- Compiling large shaders takes less memory.
- The driver uses less memory while a game runs.
- The driver uses less CPU time per frame.

## [0.1.0-preview.7](../../releases/tag/v0.1.0-preview.7) - 2026-12-31

- Fixed render targets losing their contents when a draw has colour writes turned off.
- Fixed wrong depth and colour output after an app changes what it renders to.
- The first run after changing the driver compiles shaders much faster and reaches a steady frame rate sooner.
- Large shaders use less memory bandwidth.
- Compute work no longer waits for unrelated rendering.

## [0.1.0-preview.6](../../releases/tag/v0.1.0-preview.6) - 2026-12-31

- Fixed Hades closing at startup in Peanuts Native.
- Fixed drawing with logic operations (logicOp) losing what was drawn before.
- The driver uses less memory.

## [0.1.0-preview.5](../../releases/tag/v0.1.0-preview.5) - 2026-12-30

- New frame generation mode in Android apps: Frayxel 2×, by [shiquc](https://github.com/shiquc/Frayxel-Frame-Generation).
- The frame rate overlay and frame generation work in apps that bring their own Vulkan loader, such as S2Arm.
- S2Arm: geometry shaders, tessellation and transform feedback are on by default.
- Fixed apps closing when many large shaders compile at once.
- Very long shaders compile in about half the time.
- Pipeline caches are smaller and load faster.
- Compute workgroups can have up to 1024 invocations.

## O3 Driver Assistant 0.13 - 2026-12-30

- Frayxel 2× in the frame generation setting.
- With DroidDeck installed, downloads the ZIP for other Android apps as well.

## [0.1.0-o1-experimental.2](../../releases/tag/v0.1.0-o1-experimental.2) - 2026-12-29

- XRing O1: fixed the driver failing to start on the Xiaomi Pad 7S Pro.

## [0.1.0-preview.4](../../releases/tag/v0.1.0-preview.4) - 2026-12-28

- DroidDeck: the frame rate overlay and frame generation work in the games started in Steam.
- DroidDeck: the driver reads the settings of O3 Driver Assistant.

## O3 Driver Assistant 0.12 - 2026-12-28

- Settings for DroidDeck, for the games started in Steam.

## O3 Driver Assistant 0.11 - 2026-12-28

- The app is in English and Chinese, and follows the system language.
- Shorter text throughout.
- Links to support the project.

## O3 Driver Assistant 0.10 - 2026-12-28

- The driver is two ZIPs again: one for DroidDeck, one for other Android apps.

## O3 Driver Assistant 0.9 - 2026-12-28

- Downloads the driver as one ZIP.
- With root, one tap makes DroidDeck draw the Steam interface with Vulkan.

## O3 Driver Assistant 0.8 - 2026-12-28

First public version of the companion app.

- Checks for new versions and downloads the driver in the app.
- Updates itself.
- Sets driver options per Android game.

## [0.1.0-preview.3](../../releases/tag/v0.1.0-preview.3) - 2026-12-28

- DroidDeck: the GPU waits for other programs' frames instead of the CPU.
- DroidDeck: the compositor can use a high-priority GPU queue.
- `vkCopyImageToImage` no longer writes to the wrong place when the two images have different layouts.

## [0.1.0-o1-experimental.1](../../releases/tag/v0.1.0-o1-experimental.1) - 2026-12-27

Experimental build for XRing O1 (Immortalis-G925, Valhall v13), not yet tested on a real device.

- Geometry and tessellation shaders on Valhall v13, on the Linux side.
- Memory, queue and tiler heap defaults for the v13 kernel driver.

## [0.1.0-preview.2](../../releases/tag/v0.1.0-preview.2) - 2026-12-27

- DroidDeck: scrolling in the Steam interface is smoother. The compositor's GPU work now goes ahead of the interface's.
- DroidDeck: Direct3D 11 games run faster. Render passes overlap more, layered 16-bit depth images are compressed, and attachments a pass does not use are no longer read.
- Shaders compile faster.

## [0.1.0-preview.1](../../releases/tag/v0.1.0-preview.1) - 2026-12-27

First public release, for Mali-G2-Ultra-NX (Valhall v15).

- Android package for apps with a Vulkan driver picker, and an Android/Linux pair for DroidDeck 0.9.0.
- Early depth testing, on by default. `PANVK_G2_EARLY_ZS=0` turns it off.
- Frame rate overlay, frame rate limit and frame generation on Android, off by default except frame generation in TOTKDroid.
