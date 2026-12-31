#!/bin/bash
# Executed inside westonwrap's X11 display session.

# westonwrap replaces XDG_RUNTIME_DIR; preserve original sound server path for PipeWire/PulseAudio CFWs.
if [ -n "$REAL_XDG_RUNTIME_DIR" ]; then
  export PIPEWIRE_RUNTIME_DIR="$REAL_XDG_RUNTIME_DIR"
  [ -S "$REAL_XDG_RUNTIME_DIR/pulse/native" ] && export PULSE_SERVER="unix:$REAL_XDG_RUNTIME_DIR/pulse/native"
fi

helper=""
if [ "$FBCOPY" = "1" ]; then
  shot_arg=""
  [ "${FB_DEBUG_SHOT:-0}" = "1" ] && shot_arg="$PORTDIR/screen.bmp"
  LD_LIBRARY_PATH="$LD_LIBRARY_PATH:/tmp/weston/lib_aarch64" \
    "$PORTDIR/tools/fbpresent.aarch64" "${FB_FPS:-60}" "${FB_SCALE:-fit}" "$shot_arg" &
  helper=$!
fi

stop() {
  [ -n "$helper" ] && kill "$helper" 2>/dev/null
  "$BOX64" "$WINESERVER" -k 2>/dev/null
}
trap 'stop; exit 143' INT TERM

# Launch Virtua Cop 1 inside a 640x480 Wine virtual desktop with cnc-ddraw (GDI) + custom winmm OGG audio
"$BOX64" "$WINE" explorer /desktop=vcop,640x480 PPJDD.EXE &
game_pid=$!
wait "$game_pid"
rc=$?
echo "[virtuacop] game ended with code $rc"
stop
exit 0
