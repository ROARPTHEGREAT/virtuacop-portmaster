# Virtua Cop (1996 PC) — PortMaster (ARM64)

Sega AM2's classic arcade light-gun shooter (**Virtua Cop**, 1996 Windows PC release `PPJDD.EXE`) packaged for **Anbernic RG34XXSP** (Modified Stock OS) and other 64-bit ARM (`aarch64`) PortMaster handhelds (muOS, Knulli, ROCKNIX, ArkOS, AmberELEC).

## Features

- **Authentic 1996 PC engine (`PPJDD.EXE`)** running via **Box64 + Wine 10 WoW64 + Westonpack**.
- **60 FPS Native ARM64 Framebuffer Presenter (`fbpresent.aarch64`)** for fbdev-only firmwares (such as Anbernic Modified Stock OS without `/dev/dri/card0`), with crisp 4:3 aspect centering (`640x480` on `720x480`) or optional full-screen stretch.
- **DirectDraw Compatibility (`cnc-ddraw` v7.1.0.0)** configured in GDI mode for rock-solid rendering on Mali-G31 without needing Vulkan/DXVK or llvmpipe.
- **Full Redbook CD-DA Soundtrack + Working Intro Video (`winmm.dll`)**: Custom thread-safe OGG CD-audio MCI proxy (`Music/Track02.ogg`–`Track19.ogg`) that forwards non-CD MCI commands cleanly so both background music and `OPEN320.AVI` work together.
- **Automatic Virtual CD-ROM Drive (`D:`)** inside Wine so the game's CD check passes with zero duplicated files.
- **Persistent High Scores & Settings** backed up in `virtuacop/saves/VCop.dat`.

## Controls

| Handheld Input | Action |
|---|---|
| **Left Stick / Right Stick / D-Pad** | Aim Crosshair / Menu Navigation |
| **A / R1** | Shoot / Confirm |
| **B / X / L1** | Reload / Back |
| **Y / R2 / L2 (Hold)** | Fast Aim / Speed Up |
| **Start** | Start / Continue / Skip Intro |
| **Select** | Pause / Resume |
| **L3 / R3** | Fast Aim / Shoot |
| **Select + Start** | Quit Game Cleanly |

## Configuration (`virtuacop/settings.conf`)

- `DDRAW_RENDERER="gdi"` — DirectDraw renderer (`gdi`, `opengl`, or `auto`)
- `FB_SCALE="fit"` — fbdev display scaling (`fit` = 4:3 centered, `stretch` = fill 720×480, `1:1` = native)
- `FB_FPS="60"` — Target frame rate on fbdev devices (`60` or `30`)
- `STRONGMEM="1"` — Box64 memory ordering (`1` safe default, `0` faster)
- `FAST_EMU="1"` — Box64 dynarec speedups (`1` enabled, `0` conservative)

## First Launch

On the very first launch, the port creates a `1 GB` ext4 Wine prefix (`prefix.img`) and configures the virtual `D:` CD-ROM drive (takes ~1–2 minutes once). Subsequent launches boot directly into the game.

## Credits & Licenses

- **Virtua Cop** © SEGA Enterprises, Ltd. / AM2 (commercial game data not distributed in source repositories)
- **Box64** (MIT License)
- **Wine** (LGPL-2.1)
- **cnc-ddraw** by FunkyFr3sh (MIT License)
- **ogg-winmm** (ISC/MIT, customized with non-CD MCI forwarding for `OPEN320.AVI`)
- **PortMaster / Westonpack** by the PortMaster team
