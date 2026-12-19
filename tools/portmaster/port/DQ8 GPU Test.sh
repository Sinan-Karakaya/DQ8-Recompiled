#!/bin/bash
# Dragon Quest VIII GPU renderer check. Finds out where the picture of the
# GPU renderer (dq8-gpu, SDL3 GPU on Vulkan) goes wrong on this device,
# without starting the game. Takes one to three minutes with a black screen
# and goes back to the menu by itself. Results go to
# ports/dq8/bench/gputest-<date-time>/:
#   log.txt         everything below, in order
#   vkprobe.txt     the Vulkan driver, its formats and layers
#   raster.txt      37 small drawings on the GPU compared with the software
#                   renderer, PASS or FAIL each
#   <scene>/<way>/  a few pictures of two recorded scenes (the prologue and
#                   the forest) (no game needed:
#                   the drawing commands were recorded on a PC) drawn by
#                   the software renderer ("sw") and by the GPU in a few ways
# Needs ports/dq8/gputest/ from the diagnosis package.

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

GAMEDIR="/$directory/ports/dq8"
TEST="$GAMEDIR/gputest"
cd "$TEST" || exit 1
OUT="$GAMEDIR/bench/gputest-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
exec > >(tee "$OUT/log.txt") 2>&1

echo "Package: $(head -n 1 "$TEST/VERSION" 2>/dev/null)"
echo "== system"
uname -a
cat /etc/os-release 2>/dev/null | head -n 3
ldd --version 2>&1 | head -n 1
ls -la /usr/lib/libstdc++.so* /usr/lib/libVK_IMG.so* /usr/lib/libgbm.so* 2>&1
free -m
chmod +x "$TEST"/dq8-* "$TEST"/vkprobe

# Run a step with a time limit, so a hung driver can't keep the screen black.
LIMIT=""
command -v timeout >/dev/null 2>&1 && LIMIT="timeout 240"

# Our manifest for the PowerVR driver, and SDL's offscreen video with the
# Vulkan display surface: the same setup the GPU benchmark uses on Knulli.
export VK_ICD_FILENAMES="$TEST/img_icd.json"
export SDL_VIDEO_DRIVER=offscreen SDL_OFFSCREEN_VULKAN_DISPLAY=1

echo "== vkprobe"
./vkprobe > "$OUT/vkprobe.txt" 2>&1
grep -E "^device|format features|^    [A-Z0-9_]+ +0x|instance layers|^OK|FAIL" "$OUT/vkprobe.txt"

echo "== raster tests"
$LIMIT ./dq8-sdlgpu-raster-tests --keep-going > "$OUT/raster.txt" 2>&1
echo "exit code $?"
grep -E "gfx|FAIL" "$OUT/raster.txt"

# Keeps two pictures of a replay, the middle one and the last one (the
# pictures are big); the software pictures are the reference.
keep_some() {
  local dir="$1"
  rm -f "$dir"/*.raw32
  local last
  last=$(ls "$dir" | grep -c '\.png$')
  for f in "$dir"/f-*.png; do
    [ -e "$f" ] || continue
    n=${f##*/f-}; n=${n%.png}
    if [ "$n" != "$last" ] && [ "$n" != $((last / 2)) ]; then rm -f "$f"; fi
  done
}

replay() {
  local scene="$1" way="$2" mode="$3"
  shift 3
  local dir="$OUT/$scene/$way"
  mkdir -p "$dir"
  echo "-- $scene, $way"
  local start end
  start=$(date +%s)
  env "$@" $LIMIT ./dq8-gs-trace-replay "traces/$scene.trace" "$mode" "$dir/f" > "$dir/replay.txt" 2>&1
  echo "exit code $?, $(( $(date +%s) - start )) s"
  tail -n 6 "$dir/replay.txt"
  keep_some "$dir"
}

# DQ8_GFX_TIMING: how long each call into the GPU driver took, so the
# report says where the GPU renderer's CPU time goes on this device.
export DQ8_GFX_TIMING=1 DQ8_GFX_TIMING_EVERY=100000
for SCENE in prologue forest8; do
  echo "== scene $SCENE"
  replay "$SCENE" sw sw
  replay "$SCENE" gpu sdlgpu
  grep "gfx-timing" "$OUT/$SCENE/gpu/replay.txt"
done
# The forest again with the old whole-picture copies, to compare.
replay forest8 gpu-whole-copies sdlgpu DQ8_GFX_FEEDBACK_WHOLE=1
grep "gfx-timing" "$OUT/forest8/gpu-whole-copies/replay.txt"

sync
echo "Done. Send the folder $OUT"
