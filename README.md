# Evnia HDR Ambiglow

A standalone, zero-dependency, native **Windows x64** real-time **HDR per-LED Ambiglow engine** for Philips Evnia monitors—no Evnia Precision Center, no HyperHDR, no OpenRGB, no Zadig, and **zero third-party DLLs**.

Built specifically to fix two major flaws in Philips' stock firmware/software on monitors like the **Evnia 34M2C8600**:
1. **HDR "Follow Video" washes out to neutral white** because the scaler's internal averager does not decode PQ (`ST.2084`) / `BT.2020`.
2. **Stock "Follow Video" collapses the entire halo into coarse zones** instead of driving all **46 individually addressable LEDs** across the rear perimeter, vertical centre spine, and underside bar.

---

## Features

- **Full per-LED direct control (`~1.7 ms/frame`)** over Windows' built-in **WinUSB** driver (`winusb.dll` + `setupapi.dll`). Zero external or proprietary DLLs.
- **Native FP16 HDR capture** via **Windows.Graphics.Capture** (`R16G16B16A16Float` scRGB) with double-buffered `D3D11_MAP_FLAG_DO_NOT_WAIT` staging—**zero VRR/G-SYNC interference**, no swap-chain hijacking, and DXGI Desktop Duplication fallback.
- **VRR-safe rational refresh subdivision** (`160 Hz / 4 = 40 FPS`, `175 Hz / 5 = 35 FPS`, `144 Hz / 4 = 36 FPS`, `60 Hz / 2 = 30 FPS`).
- **Precomputed 64K FP16 LUT + highlight salience tracking** — tracks bright objects, spells, explosions, and headlights accurately in real time instead of muddying into flat grey averages.
- **Strip-local spatial cohesion (`SpatialBlend`)** + per-strip balance (`CenterGain`, `BottomGain`) — never bleeds colors across disconnected strips.
- **Per-game profiles (`profiles\*.ini`) with 2-second hot-reload** and **3-tier HUD/UI exclusion masking** — automatically avoids static minimaps, quest trackers, unit frames, and overlays with zero hot-loop overhead.
- **Included `HdrCaptureAnalyzer.exe`** — full-res FP16 HDR capture & static HUD heatmap analyzer with `--auto-profile` support to generate new game profiles automatically.
- **Windowless native daemon** (`/SUBSYSTEM:WINDOWS`) — ~34 MB RAM, <1% of 1 CPU core, no console box flash.
- **Bulletproof power & mode recovery** — monitors real panel power via async **VESA MCCS `VCP 0xD6`** (`dxva2.dll`, zero external DLLs) so LEDs clamp cleanly to `0x00` `LEDOFF` during **QD-OLED Pixel Refresh** / standby (with active anti-rainbow clamping if the MCU resets mid-refresh), parks OFF on PC shutdown (`WM_ENDSESSION`), recovers automatically on wake (`GUID_CONSOLE_DISPLAY_STATE` + `GraphicsCaptureItem::Closed` + stale-frame watchdog), guards against mode drift, and **restores your previous OSD Ambiglow mode & colors on exit**.
- **Multi-model Evnia support** — reads the zone table directly from `0xE0A0`, supports both `0xC450` (Static buffer) and `0xE100` (Capture buffer) transports, and handles per-model color byte order (`RGB`, `RBG`, etc.).

---

## Supported Monitors

| Monitor | USB ID | LEDs (Zones) | Transport (`auto`) | Color Order | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Evnia 34M2C8600** | `0CF2:A201` (ENE `6K7732`) | 46 (`14 + 18 + 14`) | `static_c450` | `RGB` | **Verified live on hardware** |
| **Evnia 32M2N6901A** | `0CF2:B219` | 34 (`18 + 16`) | `capture_e100` | `RBG` | Supported (from community specs; reports welcome) |
| **Evnia 49M2C8900** | `0CF2:B201` (ENE `KB7730`) | 44 (`24 + 20`) | `capture_e100` | `RGB` | Supported (from community specs; reports welcome) |
| Other Evnia (`0CF2:*`) | Auto-detected | Read from `0xE0A0` | `capture_e100` | Configurable | Experimental |

*(Monitors without a USB upstream port cannot be controlled over USB.)*

---

## Prerequisites

1. **Windows 10 (1903+) or Windows 11 (x64)**
2. **Connect the monitor's USB upstream cable** (USB-B or USB-C) to your PC. DisplayPort/HDMI alone do not carry USB.
3. **No driver installation required.** Evnia Ambiglow MCUs are WCID devices that automatically bind Windows' built-in `winusb.sys` driver. **Do not run Zadig.**
4. **Leave the monitor's OSD Ambiglow enabled (not set to Off)** — `Static` is recommended. On some models (like `34M2C8600`), OSD `Off` cuts the physical 5V LED power rail MOSFET.
5. **Close Evnia Precision Center** (if installed) — only one program can hold the WinUSB handle at a time. (You can safely uninstall Precision Center if you don't need it for other settings.)
6. To build from source: **Visual Studio 2022** or **VS 2022 Build Tools** with *Desktop development with C++* (Windows 10/11 SDK).

---

## Quick Start

### 1. Download or Build
- **Pre-built (easiest):** Download `EvniaHdrAmbiglow-v5.0.1-win64.zip` from the [Releases](https://github.com/StopItGCC/EvniaHdrAmbiglow/releases) page and extract it anywhere (no external DLLs needed).
- **Build from source:** Run:
```bat
build.bat
```
This compiles both standalone native **x64** binaries with zero external DLL dependencies:
- `HdrAmbiglow.exe`
- `HdrCaptureAnalyzer.exe`

### 2. Test Your LEDs
```bat
scripts\Test_46LED_Graduation.bat
```
Or run directly:
```bat
HdrAmbiglow.exe --test-46
HdrAmbiglow.exe --test-46-grad
```

### 3. Run Live
- **Silent background daemon:** `scripts\Start_HDR_Ambiglow.bat` (or launch `HdrAmbiglow.exe` directly)
- **Live console telemetry:** `scripts\Start_HDR_Ambiglow_Debug.bat`
- **Stop & restore previous OSD mode/colors:** `scripts\Stop_and_Restore_Ambiglow.bat`
- **Run at Windows login:** `scripts\Install_Autostart.bat` (undo with `scripts\Uninstall_Autostart.bat`)

---

## Configuration (`hdr_ambiglow.ini`)

All defaults live in `hdr_ambiglow.ini` beside `HdrAmbiglow.exe`:

| Section / Key | Default | Description |
| :--- | :--- | :--- |
| `[Monitor] Match` | `Evnia,34M2C8600,PHL` | Substrings to match target display (falls back to primary) |
| `[Capture] Backend` | `wgc` | `wgc` (recommended, VRR/HDR safe) or `dxgi` |
| `[Capture] Fps` | `0` | `0` = auto integer divisor of monitor Hz in `[TargetMinFps..TargetMaxFps]` |
| `[Color] Brightness` | `1.00` | Global amplitude multiplier (`0.05..1.50`) |
| `[Color] Saturation` | `1.45` | Color saturation boost (`0.50..2.50`) |
| `[Color] Gamma` | `1.25` | Luminance curve gamma (`0.70..2.50`; lower lifts dark SDR-in-HDR games) |
| `[Color] BlackFloorNits` | `1.60` | Pixels below this luminance turn cleanly OFF |
| `[Color] Smooth` | `0.40` | Temporal decay smoothing (`0.05..1.00`; lower = calmer) |
| `[Color] Track` | `0.80` | Highlight/object tracking weight (`0.00..1.00`) |
| `[Hardware] UsbPid` | `0` | `0` = auto-detect `VID_0CF2`, or override e.g. `0xA201` |
| `[Hardware] TransportMode` | `auto` | `auto`, `static_c450`, `capture_e100`, or `legacy_7zone` |
| `[Hardware] ColorOrder` | `auto` | `auto`, `RGB`, `RBG`, `GRB`, `GBR`, `BRG`, or `BGR` |
| `[Hardware] Direct46` | `1` | `1` = full per-LED mode, `0` = legacy 7-zone `Mode 0x0B` fallback |
| `[Hardware] CenterGain` | `1.35` | Gain multiplier for vertical centre spine (balances firmware scaling) |
| `[Hardware] BottomGain` | `0.95` | Gain multiplier for bottom underside bar |
| `[Hardware] ApplyDeltaThreshold` | `4` | Minimum RGB delta before legacy `0x0B` applies an update |
| `[Hardware] PanelPowerGuard` | `1` | `1` = async `VCP 0xD6` OLED pixel-refresh / standby guard (`dxva2.dll`) |
| `[Hardware] PanelPowerPollMs` | `5000` | Panel power polling interval in ms (`1000..60000`; `2000` while parked) |
| `[Hardware] SpatialBlend` | `0.15` | Strip-local neighbor cohesion (`0.00..0.40`) |

---

## Per-Game Profiles & HUD Exclusion

Drop any `.ini` file into `profiles\` to automatically override color tuning, strip gains, and static HUD exclusion boxes whenever that game's `.exe` is in the foreground (polled every `500 ms` with zero hooks—anti-cheat safe; hot-reloads every `2 s`):

- Template: `profiles\_TEMPLATE.ini.example`
- Example: `profiles\examples\wow_3440x1440.ini` (copy into `profiles\wow.ini` to enable)

### Auto-Analyze a New Game
Launch your game and run:
```bat
HdrCaptureAnalyzer.exe --seconds 60 --outdir captures\mygame
```
Or automatically generate a calibrated profile (including static HUD `[Exclude]` boxes and a preview heatmap):
```bat
HdrCaptureAnalyzer.exe --auto-profile --exe MyGame.exe --profiles-dir profiles
```

---

## CLI Reference

```text
--console            Show live stats console window
--capture wgc|dxgi   Override capture backend
--fps N              Override refresh-rate subdivision (0 = auto)
--brightness F       Brightness multiplier (0.05..1.50)
--saturation F       Saturation boost (0.50..2.50)
--gamma F            Linear luminance gamma (0.70..2.50)
--smooth F           Temporal smoothing (0.05..1.00)
--track F            Highlight tracking strength (0.00..1.00)
--direct46           Enable full per-LED engine
--legacy-7zone       Fallback to legacy 7-zone Mode 0x0B engine
--center-gain F      Centre spine gain multiplier (0.20..2.50)
--bottom-gain F      Bottom bar gain multiplier (0.20..2.50)
--spatial-blend F    Strip-local neighbor blend (0.00..0.40)
--color-order ORD    Override byte order (RGB, RBG, GRB, GBR, BRG, BGR)
--no-center          Disable vertical centre spine
--no-bottom          Disable bottom underside bar
--no-osd-restore     Park LEDs black on exit instead of restoring OSD snapshot
--frames N           Run N frames and exit (smoke test)
--test-46            6-region ID + 60 FPS rainbow chase across all LEDs
--test-46-grad       18s slow 2D diagonal graduation sweep across all LEDs
--stop | --restore   Stop daemon / restore monitor OSD state
```

---

## Troubleshooting

- **LEDs stay dark even though `ambiglow_live.log` shows `Err=0`:**
  Check your monitor's OSD Ambiglow menu and make sure it isn't set to **Off** (pick **Static** or **Follow Video**). On models like `34M2C8600`, OSD Off cuts power to the LED 5V rail.
- **Cannot open USB device:**
  Confirm the USB upstream cable is plugged into your PC, verify **Evnia Precision Center** (`EvniaServe.exe`) is closed, and confirm no other Ambiglow/OpenRGB process is holding interface 0.
- **Swapped colors (e.g. green ↔ blue):**
  Set `ColorOrder=RBG` (or whichever permutation matches your panel) under `[Hardware]` in `hdr_ambiglow.ini`.
- **Want the old behavior back?**
  Run `scripts\Stop_and_Restore_Ambiglow.bat`.

---

## Credits

This project builds on community reverse-engineering of the Philips Evnia ENE USB protocol:
- **[grigosback/open-ambiglow](https://github.com/grigosback/open-ambiglow)** (`0xC450` buffer, EP0 transfer format, Evnia LED layouts)
- **[dejaeghered/openrgb-evnia-ambiglow-plugin](https://github.com/dejaeghered/openrgb-evnia-ambiglow-plugin)** (multi-model `0xE0A0` zone-table discovery, `32M2N6901A` `RBG` order, `34M2C8600` `0xE100` blue-shift finding, snapshot/apply-flag restore)
- **[tomasf/evnia](https://github.com/tomasf/evnia)** (original `49M2C8900` capture/release protocol)

See [PROTOCOL.md](PROTOCOL.md) for full register details and [CHANGELOG.md](CHANGELOG.md) for version history (`v1.0` → `v5.0.0`).

## Disclaimer & License

Not affiliated with, endorsed by, or redistributing any files from Philips, TP Vision, MMD, or ENE Technology.
Released under the **MIT License** — see [LICENSE](LICENSE).
