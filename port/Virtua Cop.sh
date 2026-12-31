#!/bin/bash

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
scriptdir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
elif [ -f "$scriptdir/PortMaster/control.txt" ]; then
  controlfolder="$scriptdir/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source "$controlfolder/control.txt"
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"

# Modified Stock OS keeps the port folder next to this script; other CFWs use /$directory/ports/
GAMEDIR="$scriptdir/virtuacop"
[ -d "$GAMEDIR/tools" ] || GAMEDIR="/${directory#/}/ports/virtuacop"
DATADIR="$GAMEDIR/gamedata"
SAVEDIR="$GAMEDIR/saves"
cd "$GAMEDIR" || exit 1
[ -f log.txt ] && mv -f log.txt log.prev.txt
exec > >(tee "$GAMEDIR/log.txt") 2>&1

# Defaults (overridable via settings.conf)
DDRAW_RENDERER="gdi"
FB_SCALE="fit"
FB_FPS="60"
STRONGMEM="1"
FAST_EMU="1"
WINE_LOG="-all"
[ -f "$GAMEDIR/settings.conf" ] && source "$GAMEDIR/settings.conf"

BOX64="$GAMEDIR/box64/box64"
MNT=/tmp/virtuacop
WINE="$MNT/wine/bin/wine"
WINESERVER="$MNT/wine/bin/wineserver"
weston_dir=/tmp/weston

export WINEPREFIX="$MNT/prefix/pfx"
export WINEDEBUG="$WINE_LOG"
export WINEDLLOVERRIDES="ddraw=n,b;winmm=n,b;dsound=n,b;mscoree,mshtml=;winemenubuilder.exe,winedbg.exe=d"
export BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 BOX64_DYNAREC_STRONGMEM="$STRONGMEM"
export BOX64_LD_LIBRARY_PATH="$GAMEDIR/box64/x64lib"
export REAL_XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR"

governor=""
govfile=/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor

unmount_all() {
  [ -n "$governor" ] && [ -f "$govfile" ] && echo "$governor" | $ESUDO tee "$govfile" >/dev/null 2>&1
  governor=""
  $ESUDO umount "$MNT/prefix" 2>/dev/null
  $ESUDO umount "$MNT/wine" 2>/dev/null
  if [[ "$PM_CAN_MOUNT" != "N" ]]; then
    $ESUDO umount "$weston_dir" 2>/dev/null
  fi
}

mount_runtime() {
  local img="$GAMEDIR/runtimes/$1.squashfs"
  [ -f "$img" ] || img="$controlfolder/libs/$1.squashfs"
  if [ ! -f "$img" ] && [ -f "$controlfolder/harbourmaster" ]; then
    pm_message "Downloading PortMaster runtime $1 (needs Wi-Fi)..."
    $ESUDO "$controlfolder/harbourmaster" --quiet --no-check runtime_check "$1.squashfs"
    img="$controlfolder/libs/$1.squashfs"
  fi
  [ -f "$img" ] || return 1
  $ESUDO mkdir -p "$2"
  $ESUDO mount "$img" "$2"
}

die() {
  echo "ERROR: $1"
  pm_message "$1"
  sleep 6
  unmount_all
  pm_finish
  exit 1
}

trap 'unmount_all; pm_finish; exit 143' INT TERM

mem_mb=$(awk '/^MemTotal/ {print int($2/1024)}' /proc/meminfo)
echo "Virtua Cop 1 PortMaster"
echo "CFW: $CFW_NAME  device: $DEVICE_NAME  cpu: $DEVICE_CPU  ram: ${mem_mb} MB"
echo "kernel: $(uname -r)  screen: ${DISPLAY_WIDTH}x${DISPLAY_HEIGHT}  sticks: $ANALOG_STICKS"

[ -f "$DATADIR/PPJDD.EXE" ] || die "Game files missing: gamedata/PPJDD.EXE not found."
[ -f "$BOX64" ] && [ -f "$GAMEDIR/wine.squashfs" ] || die "Runtime missing: box64 or wine.squashfs not found."

# ---- Display backend detection ----
# On fbdev-only handhelds (Anbernic RG34XXSP Modified Stock OS, no /dev/dri/card*),
# run headless Weston at 640x480 and present via native ARM64 fbpresent.aarch64.
# On DRM CFWs (muOS, Knulli, ROCKNIX, ArkOS, AmberELEC), run native Weston DRM.
if ls /dev/dri/card* >/dev/null 2>&1; then
  backend="drm gl"
  FBCOPY=0
  HEADLESS=0
else
  backend="headless noop"
  FBCOPY=1
  HEADLESS=1
fi
echo "backend: $backend  fbpresent: $FBCOPY  ddraw_renderer: $DDRAW_RENDERER  scale: $FB_SCALE @ ${FB_FPS}fps"

# ---- Prepare gamedata configs & saves ----
mkdir -p "$SAVEDIR"
if [ -f "$SAVEDIR/VCop.dat" ] && [ ! -f "$DATADIR/VCop.dat" ]; then
  cp "$SAVEDIR/VCop.dat" "$DATADIR/VCop.dat"
elif [ ! -f "$DATADIR/VCop.dat" ] && [ -f "$GAMEDIR/tools/VCop.default.dat" ]; then
  cp "$GAMEDIR/tools/VCop.default.dat" "$DATADIR/VCop.dat"
fi

# Ensure VCOP.INI is set for FULL English mode
if [ ! -s "$DATADIR/VCOP.INI" ]; then
  printf '[Language]\r\nCountry=ENGLISH\r\n\r\n[Install]\r\nMode=FULL\r\n' > "$DATADIR/VCOP.INI"
fi

# Sync tuned cnc-ddraw config with requested renderer
if [ -f "$GAMEDIR/tools/ddraw.ini" ]; then
  sed "s/^renderer=.*/renderer=${DDRAW_RENDERER}/" "$GAMEDIR/tools/ddraw.ini" > "$DATADIR/ddraw.ini"
fi

# ---- Mount Wine & ext4 prefix ----
unmount_all
$ESUDO mkdir -p "$MNT/wine" "$MNT/prefix" "$MNT/lib" "$MNT/cdrom/NATIVE"
chmod +x "$BOX64" "$GAMEDIR/tools/play.sh" "$GAMEDIR/tools/fbpresent.aarch64" 2>/dev/null

if [ ! -f "$GAMEDIR/prefix.img" ]; then
  pm_message "Creating Wine prefix (first run only)..."
  truncate -s 1G "$GAMEDIR/prefix.img" && mkfs.ext4 -m 0 -q -F "$GAMEDIR/prefix.img" || {
    rm -f "$GAMEDIR/prefix.img"
    die "Could not create prefix.img (1 GB free space needed)."
  }
fi

$ESUDO mount -o ro,loop "$GAMEDIR/wine.squashfs" "$MNT/wine" || die "Could not mount wine.squashfs."
$ESUDO mount -o loop "$GAMEDIR/prefix.img" "$MNT/prefix" || die "Could not mount prefix.img."
$ESUDO mkdir -p "$WINEPREFIX"

if [ ! -f "$WINEPREFIX/.vcop_ready" ]; then
  pm_message "Initializing Wine prefix (first run only, ~1-2 minutes)..."
  $ESUDO env WINEPREFIX="$WINEPREFIX" WINEDEBUG="$WINEDEBUG" WINEDLLOVERRIDES="$WINEDLLOVERRIDES" \
    BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 BOX64_DYNAREC_STRONGMEM="$STRONGMEM" \
    BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" "$BOX64" "$WINE" wineboot -i
  # Let gptokeyb supply mouse & keyboard; disable Wine raw gamepad polling
  for v in DisableHidraw DisableInput; do
    $ESUDO env WINEPREFIX="$WINEPREFIX" WINEDEBUG="$WINEDEBUG" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 \
      BOX64_DYNAREC_STRONGMEM="$STRONGMEM" BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
      "$BOX64" "$WINE" reg add 'HKLM\System\CurrentControlSet\Services\WineBus' /v "$v" /t REG_DWORD /d 1 /f
  done
  # Register D: as DRIVE_CDROM so PPJDD.EXE CD-ROM check succeeds
  $ESUDO env WINEPREFIX="$WINEPREFIX" WINEDEBUG="$WINEDEBUG" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 \
    BOX64_DYNAREC_STRONGMEM="$STRONGMEM" BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
    "$BOX64" "$WINE" reg add 'HKLM\Software\Wine\Drives' /v 'd:' /t REG_SZ /d 'cdrom' /f
  $ESUDO env WINEPREFIX="$WINEPREFIX" WINEDEBUG="$WINEDEBUG" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 \
    BOX64_DYNAREC_STRONGMEM="$STRONGMEM" BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
    "$BOX64" "$WINE" reg add 'HKCU\Software\Wine\Drives' /v 'd:' /t REG_SZ /d 'cdrom' /f
  $ESUDO env WINEPREFIX="$WINEPREFIX" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
    "$BOX64" "$WINESERVER" -w
  if ! grep -q '"DisableInput"=dword:00000001' "$WINEPREFIX/system.reg"; then
    unmount_all
    rm -f "$GAMEDIR/prefix.img"
    die "Wine initialization failed, see log.txt."
  fi
  $ESUDO touch "$WINEPREFIX/.vcop_ready"
fi

# Set Wine virtual desktop background to pure black (eliminates sky-blue boot flash)
if [ ! -f "$WINEPREFIX/.vcop_bg_black" ]; then
  $ESUDO env WINEPREFIX="$WINEPREFIX" WINEDEBUG="-all" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 \
    BOX64_DYNAREC_STRONGMEM="$STRONGMEM" BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
    "$BOX64" "$WINE" reg add 'HKCU\Control Panel\Colors' /v 'Background' /t REG_SZ /d '0 0 0' /f >/dev/null 2>&1
  $ESUDO env WINEPREFIX="$WINEPREFIX" BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" \
    "$BOX64" "$WINESERVER" -w >/dev/null 2>&1
  $ESUDO touch "$WINEPREFIX/.vcop_bg_black"
fi

# Virtual CD-ROM drive D: pointing to gamedata (zero extra SD space)
$ESUDO ln -sfn "$DATADIR" "$MNT/cdrom/NATIVE/VCOP"
$ESUDO ln -sfn "$DATADIR" "$MNT/cdrom/COMMON"
$ESUDO mkdir -p "$WINEPREFIX/dosdevices"
$ESUDO ln -sfn "$MNT/cdrom" "$WINEPREFIX/dosdevices/d:"

# ---- Mount Westonpack runtime ----
mount_runtime weston_pkg_0.2 "$weston_dir" || die "Could not load PortMaster runtime weston_pkg_0.2."
for f in "$GAMEDIR"/libs.aarch64/*.so*; do
  [ -f "$f" ] && $ESUDO ln -sf "$f" "$MNT/lib/"
done

# ---- Performance & Box64 tuning ----
speed_env=()
if [ "$FAST_EMU" = "1" ]; then
  speed_env=(BOX64_DYNAREC_BIGBLOCK=3 BOX64_DYNAREC_CALLRET=1 BOX64_DYNAREC_FORWARD=1024 BOX64_DYNAREC_WEAKBARRIER=2)
fi

if [ -f "$govfile" ]; then
  governor=$(cat "$govfile")
  echo performance | $ESUDO tee "$govfile" >/dev/null 2>&1
  echo "cpu governor: $governor -> $(cat "$govfile")"
fi

# ---- Launch gptokeyb + Weston + Virtua Cop ----
gptk="$GAMEDIR/virtuacop.gptk"
[ "${ANALOG_STICKS:-2}" = "0" ] && gptk="$GAMEDIR/virtuacop_nosticks.gptk"
# Dismiss Stock OS static loading splash via PortMaster dialog + platform helper
pm_message "Starting Virtua Cop..."
# Match process name launched by tools/play.sh (must NOT appear on westonwrap cmdline)
$GPTOKEYB "PPJDD.EXE" -c "$gptk" &
pm_platform_helper "$BOX64"

cd "$DATADIR" || die "Could not enter gamedata directory."

size_env=()
[ "$HEADLESS" = "1" ] && size_env=(WESTON_HEADLESS_WIDTH=640 WESTON_HEADLESS_HEIGHT=480)

$ESUDO env WESTON_KIOSK_NO_RESIZE=1 CRUSTY_BLOCK_INPUT=1 \
  LD_LIBRARY_PATH="$MNT/lib:$LD_LIBRARY_PATH" WRAPPED_LIBRARY_PATH="$MNT/lib" \
  "${size_env[@]}" \
  WINEPREFIX="$WINEPREFIX" WINEDEBUG="$WINEDEBUG" WINEDLLOVERRIDES="$WINEDLLOVERRIDES" \
  BOX64_LOG=0 BOX64_NOBANNER=1 BOX64_AVX=0 BOX64_DYNAREC_STRONGMEM="$STRONGMEM" \
  BOX64_LD_LIBRARY_PATH="$BOX64_LD_LIBRARY_PATH" "${speed_env[@]}" \
  BOX64="$BOX64" WINE="$WINE" WINESERVER="$WINESERVER" \
  FBCOPY="$FBCOPY" FB_FPS="$FB_FPS" FB_SCALE="$FB_SCALE" \
  PORTDIR="$GAMEDIR" REAL_XDG_RUNTIME_DIR="$REAL_XDG_RUNTIME_DIR" \
  "$weston_dir/westonwrap.sh" $backend kiosk system \
  "$GAMEDIR/tools/play.sh"

# ---- Shutdown & save backup ----
"$BOX64" "$WINESERVER" -k 2>/dev/null
if [ -f "$DATADIR/VCop.dat" ]; then
  cp -f "$DATADIR/VCop.dat" "$SAVEDIR/VCop.dat" 2>/dev/null
fi

cd "$GAMEDIR"
unmount_all
pm_finish
