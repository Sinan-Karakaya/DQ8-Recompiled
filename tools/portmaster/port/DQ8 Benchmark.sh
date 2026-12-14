#!/bin/bash
# Dragon Quest VIII speed test. Boots the game with no input, lets the
# title-screen fly-over (real-time 3D field) play, measures it and quits on its
# own after a few minutes. Results go to ports/dq8/bench/<date-time>/:
#   perf.log     speed every 10 s; the RESULT line is the score
#   profile.txt  where the CPU time went (read it with
#                tools/perf/symbolize_profile.py and the unstripped binary)
#   device.txt   CPU, clocks, memory and graphics drivers of this device
#   shots/       a screenshot every 300 guest frames, to check what ran
# Your saves are not touched: it runs on a copy of your memory card.

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source $controlfolder/control.txt
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR="/$directory/ports/dq8"
cd "$GAMEDIR" || exit 1
OUT="$GAMEDIR/bench/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/shots"
exec > >(tee "$OUT/log.txt") 2>&1

ISO=$(ls "$GAMEDIR"/game/*.iso "$GAMEDIR"/game/*.ISO 2>/dev/null | head -n 1)
if [ -z "$ISO" ] || [ ! -f "$GAMEDIR/dq8" ]; then
  echo "Missing ports/dq8/dq8 or a disc image in ports/dq8/game/ (see README.md)."
  sleep 5
  exit 1
fi
chmod +x "$GAMEDIR/dq8"
if [ ! -f "$GAMEDIR/disc/SLES_539.74" ]; then
  "$GAMEDIR/dq8" --iso="$ISO" --extract-boot-files="$GAMEDIR/disc" || { sleep 5; exit 1; }
fi

# What this device is, for comparing runs across devices and firmware.
{
  echo "== date";    date
  echo "== kernel";  uname -a
  echo "== system";  cat /etc/os-release /usr/share/batocera/batocera.version 2>/dev/null
  echo "== portmaster"; echo "CFW_NAME=$CFW_NAME DEVICE_NAME=$DEVICE_NAME DEVICE_ARCH=$DEVICE_ARCH" \
                          "DISPLAY=${DISPLAY_WIDTH}x${DISPLAY_HEIGHT} ESUDO=$ESUDO"
  echo "== cpu";     cat /proc/cpuinfo
  echo "== cpufreq"
  for p in /sys/devices/system/cpu/cpufreq/policy*; do
    echo "$p: governor=$(cat $p/scaling_governor 2>/dev/null) cur=$(cat $p/scaling_cur_freq 2>/dev/null)" \
         "min=$(cat $p/scaling_min_freq 2>/dev/null) max=$(cat $p/scaling_max_freq 2>/dev/null)" \
         "available=$(cat $p/scaling_available_governors 2>/dev/null)"
  done
  echo "== memory";  free -m; head -n 5 /proc/meminfo
  echo "== thermal"
  for z in /sys/class/thermal/thermal_zone*; do echo "$z $(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)"; done
  echo "== display and gpu devices"; ls -la /dev/dri /dev/fb* /dev/pvr* /dev/mali* /dev/galcore 2>&1
  echo "== vulkan"
  ls -la /usr/lib/libvulkan* /usr/lib64/libvulkan* /usr/lib/aarch64-linux-gnu/libvulkan* 2>&1
  ls -la /usr/share/vulkan/icd.d /etc/vulkan/icd.d /usr/lib/vulkan 2>&1
  cat /usr/share/vulkan/icd.d/*.json /etc/vulkan/icd.d/*.json 2>/dev/null
  echo "== gl and sdl"
  ls -la /usr/lib/libGLES* /usr/lib/libEGL* /usr/lib/libSDL2* /usr/lib/libSDL3* /usr/lib/libgbm* \
         /usr/lib/libpvr* /usr/lib/libsrv* /usr/lib/libmali* 2>&1
  echo "== kernel config hints"
  (zcat /proc/config.gz 2>/dev/null | grep -E "^CONFIG_HZ=|CROSS_MEMORY_ATTACH|^CONFIG_PREEMPT") || echo "no /proc/config.gz"
  echo "== busiest processes"; top -b -n 1 2>/dev/null | head -n 20
} > "$OUT/device.txt" 2>&1

# A fresh copy of your memory card every run: its system settings skip the
# first-boot questions. With no card yet, answer them (screen size, then sound)
# with scripted presses, timed in guest frames like everything else here.
rm -rf "$GAMEDIR/bench/mc0"
mkdir -p "$GAMEDIR/bench/mc0"
if [ -n "$(ls -A "$GAMEDIR/disc/mc0" 2>/dev/null)" ]; then
  cp -r "$GAMEDIR/disc/mc0/." "$GAMEDIR/bench/mc0/"
else
  export DQ8_PAD_SCRIPT="400 CROSS 6; 460 CROSS 6; 520 CROSS 6"
fi

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export LD_LIBRARY_PATH="$GAMEDIR/libs.${DEVICE_ARCH}:$LD_LIBRARY_PATH"
export PS2X_FULLSCREEN=1
export DQ8_SKIP_MOVIES=1
export DQ8_PERF_LOG="$OUT/perf.log" DQ8_PERF_INTERVAL=10
export DQ8_PROFILE="$OUT/profile.txt"
# Measure guest vsyncs 1400-2300: the middle of the fly-over, whichever way the
# boot went. The wall-clock cap only matters on a device too slow to get there
# in 15 minutes.
export DQ8_MEASURE_FROM_VSYNC=1400 DQ8_EXIT_AT_VSYNC=2300 DQ8_EXIT_AFTER=900
export DQ8_GFX_SCREENSHOT_DIR="$OUT/shots" DQ8_GFX_SCREENSHOT_EVERY=300

echo "Benchmark running; it quits by itself. Results: $OUT"
$GPTOKEYB "dq8" &
pm_platform_helper "$GAMEDIR/dq8"
./dq8 "$GAMEDIR/disc/SLES_539.74" --iso="$ISO" --cd-root="$GAMEDIR/disc" --mc-root="$GAMEDIR/bench/mc0" --language=en
echo "dq8 exit code $?"
grep "RESULT" "$OUT/perf.log"
sync
pm_finish
