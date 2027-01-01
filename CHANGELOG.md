# Changelog

All notable changes to **Evnia HDR Ambiglow** are documented here. Prior versions (`v1.0` – `v4.2`) were developed internally before the clean zero-DLL open-source `v5.0.0` release.

## [5.0.1] — 2027-01-01 (OLED Pixel Refresh Hotfix)
### Fixed
- **Eliminated mid-Pixel-Refresh rainbow lightshow on QD-OLED panels:** During a Philips OLED Pixel Refresh, the monitor blanks the panel while Windows keeps DisplayPort active and USB standby keeps the ENE MCU powered. Previously the daemon kept streaming frames, parked `Direct46` in Static Mode `0x01`, and fought the scaler back on.
- **Async VESA MCCS `VCP 0xD6` panel-power guard (`PanelPowerWatcher`):** Background `THREAD_PRIORITY_BELOW_NORMAL` watcher using built-in Windows `dxva2.dll` (zero external DLLs, zero 40 FPS stall, confirmation re-reads, and safe when OSD DDC/CI is disabled — never falsely blacks out non-DDC displays).
- **Valid `0x0` `hPhysicalMonitor` handle fix:** Handles Windows' 0-based `GetPhysicalMonitorsFromHMONITOR` index (`0x0` checked against `INVALID_HANDLE_VALUE` rather than `nullptr`).
- **True `0x00` `LEDOFF` sleep parking + active anti-rainbow clamp (`ParkLedsOffKeepOpen`):** Zeroes buffers and clamps channels to `LEDOFF` (keeping `CaptureE100` zeroed in capture mode on non-`A201` models) while keeping WinUSB open to immediately suppress ENE resets to `0x02` Rainbow mid-refresh or on post-refresh USB re-enumeration.
- **Zero-fight scaler shutdown check (`ProbeSyncWait`):** Checks `VCP 0xD6` before re-enabling LEDs whenever all 3 channels suddenly drop to `0x00`.

### Added
- `[Hardware]` INI options: `PanelPowerGuard=1` and `PanelPowerPollMs=5000`.
- CLI flag: `--no-power-guard`.
- Live telemetry field `Pwr=<ON|OFF|MUTE|N/A>` in `ambiglow_live.log`.

## [5.0.0] — 2027-01-01 (First Open-Source Release)
### Added
- **Native Windows x64 WinUSB transport (`src/winusb_ene.h`):** Communicates directly with the ENE Ambiglow MCU (`VID 0x0CF2`) using Windows' built-in `WINUSB.DLL` and `SETUPAPI.dll` — **zero third-party DLLs, zero Zadig, zero proprietary vendor dependencies**.
- **Full 46-LED individual direct control (`0xC450` Static Mode `0x01`):** Drives every LED across the curved rear perimeter (`0–13`), vertical centre spine (`14–31`), and bottom underside bar (`32–45`) at `~1.68 ms/frame` with zero blue-channel shift and zero last-LED dimming.
- **Video-verified `21:9` ultrawide mapping (`34M2C8600`):** Exact front-facing orientation verified with a slow 2D diagonal graduation sweep (`--test-46-grad`).
- **Multi-model Evnia support:** Auto-reads the hardware zone table at `0xE0A0`, supports both `static_c450` (`34M2C8600`) and `capture_e100` (`32M2N6901A`, `49M2C8900`, and other `0x0CF2` PIDs), and adds per-model/overridable `ColorOrder` (`RGB`, `RBG`, `GRB`, `GBR`, `BRG`, `BGR`).
- **Clean OSD snapshot & restore on exit:** Captures pre-existing `0xE020..` control blocks and `0xC450` static colors at startup and restores them cleanly (with the `APPLY=0x01` latch) on exit or `--restore`.
- **Strip-local tuning controls:** Added `CenterGain`, `BottomGain`, and `SpatialBlend` (blending strictly inside each physical strip) plus 3-tier per-LED HUD exclusion fallback.
- **GitHub-ready packaging:** One-click `build.bat`, relative helper scripts in `scripts\`, profile template and WoW `3440×1440` example, `PROTOCOL.md`, and MIT `LICENSE`.

### Changed
- Upgraded default build architecture from 32-bit `x86` to native 64-bit `x64`.
- Removed proprietary vendor DLL dependencies for distribution (`--legacy-7zone` / `Direct46=0` fallback remains available).

## [4.2] — Internal Milestone (Per-Game Profiles & Capture Analyzer)
### Added
- Foreground `.exe` per-game profile engine (`profiles\*.ini`, `500 ms` poll, `2 s` hot-reload, zero game hooks / anti-cheat safe).
- Zero-overhead precomputed `[Exclude]` static HUD/UI exclusion rectangles (baked out of sampling tap tables on profile load).
- Smoothstep dark toe and Schmitt-trigger channel hysteresis to eliminate idle UI pulsing.
- Standalone x64 `HdrCaptureAnalyzer.exe` for full-res FP16 HDR luminance analysis, static HUD heatmap overlays, and `--auto-profile` generation.

## [4.1] — Internal Milestone (Deep Standby & QD-OLED Pixel-Refresh Recovery)
### Added
- Subscribed to `GraphicsCaptureItem::Closed` and `GUID_CONSOLE_DISPLAY_STATE` with an active-input stale-frame watchdog for automatic post-sleep recovery.
- Added active display-path sleep parking (clean pitch-black OFF while the monitor sleeps, pixel-refreshes, or switches KVM inputs).

## [4.0] — Internal Milestone (Game-Safe Windowless Engine)
### Added
- Switched to native windowless `/SUBSYSTEM:WINDOWS` daemon with smart console/pipe attachment for CLI and test flags.
- Moved configuration to `hdr_ambiglow.ini` with dynamic monitor matching and rational refresh-rate subdivision (VRR/G-SYNC safe).
- Upgraded to double-buffered non-blocking WGC FP16 capture (`D3D11_MAP_FLAG_DO_NOT_WAIT`) and precomputed 64K FP16 lookup table.
- Added `WM_QUERYENDSESSION`/`WM_ENDSESSION` clean shutdown lights-out and coalesced pre-frame anti-rainbow guard.

## [1.0 – 3.0] — Early Prototypes
- Identified root cause of Philips Evnia HDR "Follow Video" white-lock (scaler video averager lacks PQ `ST.2084` / `BT.2020` decoding).
- Built initial HDR scRGB downscale sampler driving legacy 6-zone `Mode 0x0B` (`0xE900..0xE911`) plus vertical centre spine `Ch1` (`0xE983..0xE985`).
- Migrated from blocking DXGI Desktop Duplication to VRR-safe Windows.Graphics.Capture.
