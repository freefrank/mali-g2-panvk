# PanVK for Mali-G2

[简体中文](README.zh-CN.md) · [Changelog](CHANGELOG.md)

This project ports Mesa’s PanVK Vulkan driver to Android and the Linux runtime in DroidDeck. The goal is to improve rendering efficiency across games through changes to the driver.

## Preview 1 · 0.1.0-preview.1

**Unpublished GitHub draft.** Both ZIPs contain the same driver version (`887e32c`), packaged with the script from `c060c0b`.

This is an experimental build for testing. PanVK reports a non-conformant implementation. The default Android configuration leaves the optional `robustImageAccess2` feature off. The Linux runtime enables it for DX12 translation. Keep a known working driver available when testing.

Initial testing is limited to a Xiaomi tablet with XRing O3 and a Mali-G2-Ultra-NX GPU (Valhall v15). The builds target Armv8.6-A, Android API 31 or later and the kbase kernel driver. The Linux component in DroidDeck requires glibc 2.38 or later. Compatibility with other devices and a sustained 60 fps are unverified.

### Install and roll back

**Choose one ZIP for your app.** Save your current driver selection and settings and keep the previous ZIP available. The driver loads per app and leaves the system driver in place. No root access or clock changes are required.

| Target | ZIP | Installation |
| --- | --- | --- |
| Android app with custom Vulkan driver support | `PanVK-Mali-G2-Preview1-Android.zip` | Import the ZIP in the app’s GPU driver settings, select it and restart the app. |
| DroidDeck 0.9.0 | `PanVK-Mali-G2-Preview1-Pair.zip` | Go to More → Components → GPU drivers → **Mix and match** → Import .zip. Import the complete ZIP once. |

**DroidDeck on the tested XRing O3 tablet.** Keep the Android display driver on **Auto** (system Vulkan) and the Linux runtime on **Preview 1**. The Pair ZIP includes both libraries. Leave the display setting as imported. Selecting Auto again can clear the runtime selection and re-enable MaliBridge. Keep MaliBridge and Venus off and restart the session.

**Roll back** by selecting the previous driver or the system driver in the Android app. In DroidDeck, use **Mix and match** to reselect the previous drivers. Check both the display and runtime entries, then restore the previous driver mode and MaliBridge and Venus settings. Restart the app or session.

**Optional settings.** The companion app O3 驱动助手 (O3 Driver Assistant, formerly G2 补帧) controls early depth testing globally or per Android game. It defaults to on for eligible shaders. If a scene with little occlusion gets slower, turn it off and restart the game. For DroidDeck Proton games, set `PANVK_G2_EARLY_ZS` to `0` or `1` manually in Steam settings → Games → Game environment → Custom. The companion app can copy the variable name. These builds omit LSFG and do not include `Lossless.dll`. See the [settings guide](tools/docs/BUILD_AND_TEST.md#伴侣-appo3-驱动助手).

## Development

Read the [handoff](tools/docs/HANDOFF.md) first for current status, next steps and documentation conventions. See [Build and test](tools/docs/BUILD_AND_TEST.md) and [Driver options](tools/docs/KNOBS.md) for procedures and controls.

**Earlier builds.** In past tests, TOTKDroid ran *Tears of the Kingdom* much faster than the stock driver in the open world. *Lost Odyssey* was roughly on par or slightly faster. *Kirby* in Eden sustained 60 fps under the documented conditions, with no stock-driver comparison. These measurements predate Preview 1. See the [handoff](tools/docs/HANDOFF.md) for test conditions.

This workspace is the sole Git root. It preserves the histories of the former driver and tools repositories, along with diagnostics, test evidence, release artifacts and references.

| Path | Contents |
| --- | --- |
| `driver/` | Mesa/PanVK source, formerly `/root/mali-panvk` |
| `tools/` | G2 diagnostics, tests, captures and artifacts, formerly `/root/mali-g2-backend` |
| `references/eden/` | Read-only excerpts from Eden Optimized |
| `references/eden-upstream/` | Upstream Eden renderer source, untracked |
| `references/malibridge/`, `references/totkdroid/` | Untracked external clones. See [SOURCES.md](references/SOURCES.md). |
| `toolchain/` | Former PRoot Meson, Android dependencies and compilers, untracked and removed on 2026-12-01. See the [rebuild instructions](tools/docs/archive/BUILD_AND_TEST-PROOT.md#从零重建-proot-环境). |

Since 2026-12-07, development uses a Windows working tree, WSL2 builds, adb and Resilio Sync. Device scripts live in `tools/device/` and experiment sequences in `tools/device/chains/`.

### Workspace conventions

- Keep driver builds in `driver/build-*` in the WSL clone. `tools/wsl-build.sh` places its output in `tools/work/builds/`.
- Keep diagnostic builds in `tools/build/` and temporary logs and traces in `tools/work/`.
- Store release drivers in `tools/artifacts/`. Only copy ZIP files intended for Android apps to the public Download folder.

Policy marker: biblioklept
