#!/bin/bash
# Dragon Quest VIII GPU renderer check. Finds out where the picture of the
# GPU renderer (dq8-gpu, SDL3 GPU on Vulkan) goes wrong on this device,
# without starting the game. Takes one to three minutes with a black screen
# and goes back to the menu by itself. Results go to
# ports/dq8/bench/gputest-<date-time>/:
#   log.txt         everything below, in order
#   vkprobe.txt     the Vulkan driver, its formats and layers
#   raster-*.txt    37 small drawings on the GPU compared with the software
#                   renderer, PASS or FAIL each, per display shader
#   <scene>/<way>/  a few pictures of three recorded scenes (no game needed:
#                   the drawing commands were recorded on a PC) drawn by
#                   the software renderer ("sw") and by the GPU in a few ways
#   validation-*.txt  the same with Vulkan's validation layer, which names
#                   any call this driver should not get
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

# The final picture's composition is checked at start-up and has two real
# shaders ("safe", the default, and "original") plus "solid", one colour,
# which must fail its check: it shows whether the pass itself works.
for SHADER in safe original solid; do
  echo "== raster tests, $SHADER display shader"
  DQ8_GFX_DISPLAY_SHADER=$SHADER $LIMIT ./dq8-sdlgpu-raster-tests --keep-going > "$OUT/raster-$SHADER.txt" 2>&1
  echo "exit code $?"
  grep -E "gfx|FAIL" "$OUT/raster-$SHADER.txt"
done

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

for SCENE in prologue menu24 mouse48; do
  echo "== scene $SCENE"
  replay "$SCENE" sw sw
  # The GPU as the game uses it by default.
  replay "$SCENE" gpu sdlgpu
  # The final picture put together on the CPU instead of by the GPU.
  replay "$SCENE" gpu-cpu-compose sdlgpu DQ8_GFX_DISABLE_GPU_COMPOSE=1
done

# Vulkan's validation layer (Khronos, from Ubuntu 22.04's package), which
# reports calls that break the Vulkan rules. Slow, so only the small tests.
echo "== validation layer"
export VK_LAYER_PATH="$TEST/layers"
export LD_LIBRARY_PATH="$TEST/layers:$LD_LIBRARY_PATH"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LOADER_DEBUG=warn
$LIMIT ./vkprobe 2>&1 | grep -iE "layer|error|warn" | head -n 20
$LIMIT ./dq8-sdlgpu-raster-tests --keep-going 2>&1 | head -n 4000 > "$OUT/validation-raster.txt"
echo "raster with validation: $(grep -c 'Validation' "$OUT/validation-raster.txt") messages"
mkdir -p "$OUT/validation-prologue"
$LIMIT ./dq8-gs-trace-replay traces/prologue.trace sdlgpu "$OUT/validation-prologue/f" 2>&1 | head -n 4000 > "$OUT/validation-prologue.txt"
keep_some "$OUT/validation-prologue"
echo "prologue with validation: $(grep -c 'Validation' "$OUT/validation-prologue.txt") messages"
grep -m 5 "Validation" "$OUT/validation-raster.txt" "$OUT/validation-prologue.txt"

sync
echo "Done. Send the folder $OUT"
