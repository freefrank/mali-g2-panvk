# Changelog

## Unreleased

### Added

- Added an early depth test setting for eligible Mali-G2 v15 fragment shaders. It defaults to on and can be disabled with `PANVK_G2_EARLY_ZS=0`.
- Added global and per-game controls in the companion app, driver status reporting and instructions for setting the variable in DroidDeck Proton games.
- Documented installation and rollback for the Android and DroidDeck 0.9.0 matched-pair candidates for `0.1.0-preview.1`.

### Changed

- Renamed the companion app from G2 补帧 to O3 驱动助手 (0.7) and rebuilt its interface: a dark, compact game list with each game's settings and last frame rate, one-tap launch, and settings that save at once and show what is inherited. Wide screens show the list and the settings side by side, tall ones show one at a time, which also covers wide foldables. With root, a strip shows GPU clock, load and temperature. It installs over 0.5 and keeps existing settings.
