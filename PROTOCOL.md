# Philips Evnia Ambiglow — USB Protocol Reference

This project communicates directly with the internal **ENE Ambiglow microcontroller** (`VID 0x0CF2`) inside Philips Evnia monitors over the monitor's **USB upstream cable** using Windows' built-in **WinUSB** driver. No vendor DLLs (`EneEc.dll`, `DDCHelperLib.dll`), no Zadig driver swaps, and no background vendor apps are required.

---

## 1. USB Transport (WCID / WinUSB)

- **Interface 0:** Vendor-specific (`ff/ff/ff`), 0 endpoints, WCID descriptor (`MSFT100`, compatible ID `WINUSB`). Windows 10/11 automatically binds `winusb.sys`.
- **Interface 1:** HID (`0xFF72` vendor page on `34M2C8600`; standard HID `LampArray` `0x59` on newer models like `32M2N6901A`). Not required by this engine.

All register access uses **Endpoint 0 vendor control transfers** (max chunk `0x1000` / 4096 bytes):

| Operation | `bmRequestType` | `bRequest` | `wValue` | `wIndex` | `wLength` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Read** | `0xC0` | `0x81` | `(addr >> 16) & 0xFFFF` | `addr & 0xFFFF` | Byte count |
| **Write** | `0x40` | `0x80` | `(addr >> 16) & 0xFFFF` | `addr & 0xFFFF` | Byte count |

---

## 2. Register Map

| Address | Size | Purpose |
| :--- | :--- | :--- |
| `0x0023` | `1 B` | USB control ownership switch (`0x04` = USB active, `0x00` = monitor scaler control) |
| `0x4000` | `2 B` | Chip ID (e.g., `0x7730` on `34M2C8600` ENE `6K7732`) |
| `0xC450` | `3 × N B` | **Static-mode per-LED RGB buffer** (host-writable; preferred path on `34M2C8600`) |
| `0xE020 + z×0x10` | `16 B` each | Zone control blocks (`A=0xE020`, `B=0xE030`, `C=0xE040`, up to 8 zones) |
| `0xE0A0` | `2 + 2×Z B` | Zone table: big-endian `u16` zone count, followed by big-endian `u16` LED count per zone |
| `0xE100` | `3 × N B` | **Capture-mode per-LED buffer** (used on `32M2N6901A`, `49M2C8900`, etc.) |
| `0xE900` | `18 B` | Legacy 6-zone `Mode 0x0B` (`FollowVideo`) buffer: `[TL, TM, TR, BL, BM, BR]` RGB |
| `0xE980..0xE988` | `9 B` | Legacy per-channel static RGB triplets (`Ch0=0xE980`, `Ch1=0xE983`, `Ch2=0xE986`) |

### Control Block Bytes (`0xE020`, `0xE030`, `0xE040`, ...)
- **Byte 0:** App/capture control enable (`0x01` = capture mode, `0x00` = OSD mode)
- **Byte 1:** OSD effect selector (`0x00` = Off, `0x01` = Static, `0x02` = Rainbow, `0x0B` = Follow Video)
- **Byte 2:** Speed (`0x02` default)
- **Byte 3:** Hardware brightness (ignored under direct USB frame writes; brightness is scaled in RGB)
- **Byte 5:** Zone selector (`0x05` = AllZone)
- **Byte 15:** **Apply latch** — write `0x01` to commit the block; the MCU clears it back to `0x00` once applied.

---

## 3. Supported Transports

### A. Static Buffer Path (`static_c450` — default on `34M2C8600` `0x0CF2:0xA201`)
1. Set `0x0023 = 0x04`.
2. Write each zone control block (`0xE020`, `0xE030`, `0xE040`, ...) to Static mode (`byte 0=0x00, byte 1=0x01, byte 2=0x02, byte 3=0x00, byte 5=0x05, byte 9=0x00, byte 15=0x01`).
3. Stream `3 × N` bytes (`R, G, B`) directly to **`0xC450`**.

Why `0xC450` instead of `0xE100` on `34M2C8600`? As discovered by the `openrgb-evnia-ambiglow-plugin` project, the `34M2C8600` `0xE100` capture buffer shifts the blue channel by 1 LED slot and dims the last underside LED. `0xC450` has clean `RGB` alignment across all 46 LEDs at **~1.7 ms/frame**.

### B. Capture Buffer Path (`capture_e100` — default on `32M2N6901A` `0xB219`, `49M2C8900` `0xB201`)
1. Snapshot existing `0xE020..` blocks.
2. Write capture block (`01 00 02 04 00 05 00 00 00 02 FF 00 00 00 00 01`) to each zone control block.
3. Apply per-model `ColorOrder` (`RBG` on `32M2N6901A`, `RGB` on `49M2C8900`) and stream `3 × N` bytes to **`0xE100`**.

### C. Clean Release / Restore
Restore original `0xC450` bytes (if captured), then write back every saved control block with `byte 0 = 0x00` and `byte 15 = 0x01` (Apply latch), wait for Apply flags to clear, and restore `0x0023`.

---

## 4. Verified Physical LED Order — `34M2C8600` (`0x0CF2:0xA201`, 46 LEDs)

Zone table at `0xE0A0`: `00 03 | 00 0E 00 12 00 0E` → **14 + 18 + 14 = 46 LEDs**.

Verified from **viewer's front-facing perspective** via a 2D diagonal graduation sweep:

| Indices | Count | Physical Strip | Direction (viewer perspective) |
| :--- | :---: | :--- | :--- |
| `0 – 2` | 3 | Right edge (rear) | Bottom → Top |
| `3 – 6` | 4 | Top-right edge (rear) | Right corner → Centre |
| `7 – 10` | 4 | Top-left edge (rear) | Centre → Left corner |
| `11 – 13` | 3 | Left edge (rear) | Top → Bottom |
| `14 – 31` | 18 | Vertical centre spine (rear) | **Top → Bottom** |
| `32 – 45` | 14 | Bottom underside bar | Left → Right |

> **Brightness note:** On `34M2C8600`, the firmware applies a fixed internal scaling factor (~39%) to the diffused 18-LED vertical centre spine (`14–31`). `CenterGain=1.35` in `hdr_ambiglow.ini` balances it visually against the discrete perimeter LEDs.

---

## 5. Credits & Prior Art

- [grigosback/open-ambiglow](https://github.com/grigosback/open-ambiglow) — `0xC450` host-writable buffer discovery, EP0 control transfer format, and Evnia LED layout reference.
- [dejaeghered/openrgb-evnia-ambiglow-plugin](https://github.com/dejaeghered/openrgb-evnia-ambiglow-plugin) — Multi-model `0xE0A0` zone-table parsing, `32M2N6901A` `RBG` order, `34M2C8600` `0xE100` blue-shift finding, and clean snapshot/apply-flag restore flow.
- [tomasf/evnia](https://github.com/tomasf/evnia) — Original `49M2C8900` capture/release block and `0xE100` framebuffer documentation.
