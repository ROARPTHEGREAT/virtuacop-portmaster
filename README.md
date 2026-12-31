<div align="center">

# Virtua Cop — PortMaster (ARM64)

![Tested on RG34XXSP](https://img.shields.io/badge/tested_on-RG34XXSP-8957e5?style=flat-square)
![Architecture](https://img.shields.io/badge/arch-aarch64-1f6feb?style=flat-square)
![BYOF](https://img.shields.io/badge/game_files-bring_your_own-d29922?style=flat-square)

<img src="port/virtuacop/cover.png" alt="Virtua Cop" width="320">

**Sega AM2's classic 1996 Windows PC light-gun shooter running on Anbernic RG34XXSP (Modified Stock OS) and other 64-bit ARM PortMaster handhelds.**

</div>

> [!IMPORTANT]
> **Bring Your Own Game Files (BYOF).** No copyrighted Virtua Cop assets, executables, sound effects, videos, or music tracks are included in this repository or release zip. You must provide your own copy of **Virtua Cop (1996 Windows PC)**.

## Features

- **Authentic 1996 PC Engine (`PPJDD.EXE`)** running at ~60 FPS in **`HIGH-16` (`640×480` 16-bit color)** via **Box64 + Wine 10 WoW64 + Westonpack + `cnc-ddraw` v7.1.0.0** (pure GDI borderless fullscreen — zero experimental GPU/Vulkan hacks needed).
- **Double-Buffered Native ARM64 Framebuffer Presenter (`fbpresent.aarch64`)** for fbdev-only devices (such as Anbernic RG34XXSP Modified Stock OS without `/dev/dri/card0`), with `MIT-SHM` + zero-allocation persistent `XGetSubImage` capture, hardware `FBIOPAN_DISPLAY` page flipping, and 4:3 centering (`640×480` on `720×480`) or optional full-screen stretch. Automatically uses native Weston DRM on muOS, Knulli, ROCKNIX, ArkOS, and AmberELEC.
- **Zero-Stutter Custom DirectSound Mixer (`dsound.dll`):** Custom lock-free 32-bit integer DirectSound mixer (`src_dsound/dsound.c`) replacing Wine's default `dsound.dll` to eliminate ALSA underrun stalls during rapid shooting.
- **Instant Single-Tap Reload:** Custom 32-bit `winmm.dll` applies a clean in-memory patch to bypass Sega's original 10-frame double-tap reload requirement while keeping `PPJDD.EXE` untouched on disk.
- **Full Redbook CD-DA Soundtrack + Intro Video:** Custom thread-safe `winmm.dll` streams all 18 ripped OGG music tracks (`Music/Track02.ogg`–`Track19.ogg`) through a 1.2-second ring buffer while forwarding non-CD MCI commands (`mciGetDriverData`/`mciSetDriverData`/`mciDriverYield`/`mciDriverNotify`) so `OPEN320.AVI` plays cleanly too.
- **Automatic Virtual CD-ROM Drive (`D:`)** inside Wine so the game's CD check succeeds with zero duplicated files, plus persistent `VCop.dat` high-score backups in `virtuacop/saves/`.

## Tested & Supported Devices

- **Tested:** Anbernic **RG34XXSP** (Allwinner H700, Modified Stock OS)
- **Should work on:** Anbernic H700 family (RG35XX Plus/H/SP, RG40XX H/V, RG28XX, RG CubeXX), TrimUI Smart Pro / Brick, RK3566 / RK3326 / A133P handhelds with 64-bit ARM (`aarch64`) PortMaster CFWs (muOS, Knulli, ROCKNIX, ArkOS, AmberELEC) and at least 1 GB+ RAM.

## Controls (RG34XXSP & Handhelds)

| Input | Action |
|---|---|
| **Left Stick / D-Pad / Right Stick** | Aim Crosshair & Navigate Menus |
| **A / R1** | Shoot / Confirm |
| **B / X / L1** | Reload (Instant Single-Tap!) / Back |
| **Y / R2 / L2 (Hold)** | Fast Aim (Speed Up) |
| **Start** | Start / Continue / Skip Intro |
| **Select** | Pause / Resume |
| **L3 / R3** | Fast Aim / Shoot |
| **Select + Start** | Quit Game Cleanly |

*(`F5`/`F6` PC config popups are intentionally unmapped from gameplay buttons so they cannot trap controls mid-stage.)*

## Installation

1. **Download `virtuacop.zip`** from the [latest release](https://github.com/ROARPTHEGREAT/virtuacop-portmaster/releases/latest) (includes Box64, Wine 10 WoW64, Westonpack `weston_pkg_0.2.squashfs`, `cnc-ddraw`, `fbpresent.aarch64`, and our custom `winmm.dll` + `dsound.dll`).
2. **Extract `virtuacop.zip`** into your handheld's ports folder:
   - **Anbernic Modified Stock OS:** `/mnt/mmc/Roms/PORTS/` (or `/mnt/sdcard/Roms/PORTS/` — copy `Imgs/Virtua Cop.png` into `Roms/PORTS/Imgs/` for box art)
   - **muOS / Knulli / ROCKNIX / ArkOS / AmberELEC:** `/roms/ports/` (or `/mnt/mmc/ports/` depending on CFW)
3. **Add your own Virtua Cop (1996 Windows PC) files** into `virtuacop/gamedata/`:
   - **Automatic helper (recommended):** Run [`tools/prepare_gamedata.py`](tools/prepare_gamedata.py) on your PC with your Virtua Cop PC `.nrg` image (or extracted CD folder) and `ffmpeg` + `7z` installed:
     ```bash
     python tools/prepare_gamedata.py --nrg "Virtua Cop 1.nrg" --out "path/to/virtuacop/gamedata"
     ```
     This copies all required game files, renames `NATIVE/DOC/MENUS_E.TXT` to `MENUS.TXT`, writes `VCOP.INI`, extracts & encodes all 18 Redbook CD-DA audio tracks into `Music/Track02.ogg`–`Track19.ogg`, and transcodes `OPEN320.AVI` from Intel Indeo 4.1 (`IV41`) to Wine-native MS Video 1 (`msvideo1`) so the intro plays without proprietary codecs.
   - **Manual copy:** Copy all files from your CD's `NATIVE/VCOP/*` and `COMMON/*.WAV` into `virtuacop/gamedata/`, copy `NATIVE/DOC/MENUS_E.TXT` as `virtuacop/gamedata/MENUS.TXT`, transcode `COMMON/OPEN320.AVI` to `msvideo1` RGB555 (`ffmpeg -i OPEN320.AVI -c:v msvideo1 -pix_fmt rgb555le -c:a copy OPEN320.AVI`), and place your 18 ripped CD audio tracks in `virtuacop/gamedata/Music/Track02.ogg` through `Track19.ogg`.
4. **Launch `Virtua Cop`** from your handheld's Ports menu!
   - The **first launch** creates a `1 GB` ext4 Wine prefix (`prefix.img`) and configures the virtual `D:` drive (~1–2 minutes once). Every launch after that boots in a few seconds.

## Configuration (`virtuacop/settings.conf`)

- `DDRAW_RENDERER="gdi"` — `cnc-ddraw` renderer (`gdi` recommended for Mali/fbdev, or `opengl`/`auto`)
- `FB_SCALE="fit"` — fbdev display scaling: `fit` (4:3 centered), `stretch` (fill 720×480), or `1:1`
- `FB_FPS="60"` — target frame rate on fbdev devices (`60` or `30`)
- `STRONGMEM="1"` — Box64 memory ordering (`1` safe default, `0` faster)
- `FAST_EMU="1"` — Box64 dynarec speedups (`1` enabled, `0` conservative)

## Building From Source

Requires [Zig 0.13.0](https://ziglang.org/) (for cross-compiling both `aarch64-linux-gnu.2.17` and `x86-windows-gnu` with zero external SDKs):

```bash
python tools/build_all.py --zig /path/to/zig
```

## Credits & Licenses

- **Virtua Cop** © SEGA Enterprises, Ltd. / AM2 (commercial game data not included; bring your own copy)
- **[Box64](https://github.com/ptitSeb/box64)** by ptitSeb (MIT License)
- **[Wine](https://www.winehq.org/)** (LGPL-2.1)
- **[cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw)** by FunkyFr3sh (MIT License)
- **ogg-winmm** (ISC License — extended in `src_winmm/` with non-CD MCI forwarding, 1.2s buffering, and instant single-tap reload)
- **[PortMaster](https://portmaster.games) & Westonpack** by the PortMaster team
- **Port & native helpers (`fbpresent.c`, `winmm.c`, `dsound.c`)** by [ROARPTHEGREAT](https://github.com/ROARPTHEGREAT) (MIT License)
