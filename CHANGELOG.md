# Changelog

## v1.1.0

- Added custom lock-free, pure-integer 32-bit `dsound.dll` (`src_dsound/dsound.c`) enabled via `WINEDLLOVERRIDES` (`dsound=n,b`), eliminating ALSA underrun stalls and main-thread lock contention during rapid-fire shooting.
- Upgraded `fbpresent.aarch64` (`src_pm/fbpresent.c`) with `MIT-SHM` support and a zero-allocation persistent `XGetSubImage` fallback (eliminating 60/sec 1.23 MB `mmap`/`munmap` page-fault storms on kernel 4.9 devices).
- Disabled redundant `cnc-ddraw` frame limiting (`maxfps=0`) and unused DirectInput hooking (`no_dinput_hook=true`), and silenced default Wine error log spam (`WINE_LOG="-all"`).

## v1.0.0

- Initial PortMaster release of **Virtua Cop (1996 Windows PC)** for Anbernic RG34XXSP (Modified Stock OS) and other 64-bit ARM (`aarch64`) handhelds.
- Box64 + Wine 10 WoW64 + Westonpack + `cnc-ddraw` v7.1.0.0 (borderless GDI mode) running locked ~60 FPS in `HIGH-16` (`640x480` 16-bit color).
- Native ARM64 `fbpresent.aarch64` (`GLIBC_2.17`) double-buffered `FBIOPAN_DISPLAY` presenter for fbdev-only firmwares, plus automatic Weston DRM mode on muOS, Knulli, ROCKNIX, ArkOS, and AmberELEC.
- Custom 32-bit `winmm.dll` proxy with 1.2s OGG CD-audio ring buffer (`Music/Track02.ogg`–`Track19.ogg`), full non-CD MCI forwarding (`mciGetDriverData`/`mciSetDriverData`/`mciDriverYield`/`mciDriverNotify`) for `OPEN320.AVI`, and dynamic in-memory instant single-tap reload patch (leaving `PPJDD.EXE` untouched on disk).
- Ergonomic RG34XXSP controls (`virtuacop.gptk` + `virtuacop_nosticks.gptk`) with instant single-tap reload, dedicated Fast Aim button, and no accidental F5/F6 config menu traps.
- Automatic virtual Wine `D:` CD-ROM drive and persistent `VCop.dat` save backup.
