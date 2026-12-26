# Changelog

## Unreleased

### Added

- Added an early depth test setting for eligible Mali-G2 v15 fragment shaders. It defaults to on and can be disabled with `PANVK_G2_EARLY_ZS=0`.
- Added global and per-game controls in the companion app, driver status reporting and instructions for setting the variable in DroidDeck Proton games.
- Documented installation and rollback for the Android and DroidDeck 0.9.0 matched-pair candidates for `0.1.0-preview.1`.

### Changed

- Renamed the companion app from G2 补帧 to O3 驱动助手 (0.6) and rebuilt its interface: a game list with one-tap launch, a settings page per game that saves each change at once, light and dark themes and an app icon. Root features and diagnostics are folded away. It installs over 0.5 and keeps existing settings.
