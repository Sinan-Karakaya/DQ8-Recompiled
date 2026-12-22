#!/bin/bash
# Dragon Quest VIII (PS2, PAL SLES-53974), statically recompiled.
# Needs your own disc image in ports/dq8/game/ and a dq8 binary you built
# from it (tools/portmaster/README.md).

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
> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

# Settings (language, volume, picture, speed) live in dq8.conf and are changed
# in the game: Select + Y opens the menu. Two drawing threads unless it says
# otherwise: faster than 3 on the Smart Pro, where the game thread keeps a core.
[ -f "$GAMEDIR/dq8.conf" ] || echo "language=en" > "$GAMEDIR/dq8.conf"
grep -q '^gs_threads=' "$GAMEDIR/dq8.conf" || printf '\ngs_threads=2\n' >> "$GAMEDIR/dq8.conf"

ISO=$(ls "$GAMEDIR"/game/*.iso "$GAMEDIR"/game/*.ISO 2>/dev/null | head -n 1)
if [ -z "$ISO" ] || [ ! -f "$GAMEDIR/dq8" ]; then
  echo "Missing ports/dq8/dq8 or a disc image in ports/dq8/game/ (see README.md)."
  sleep 5
  exit 1
fi

# Copies over the network or from Windows can drop the executable bit.
chmod +x "$GAMEDIR/dq8"
[ -f "$GAMEDIR/dq8-gpu" ] && chmod +x "$GAMEDIR/dq8-gpu" && export DQ8_GPU_BUILD=1

# The runtime reads the disc image directly; only the few files the game
# opens by name are copied out, once.
if [ ! -f "$GAMEDIR/disc/SLES_539.74" ]; then
  "$GAMEDIR/dq8" --iso="$ISO" --extract-boot-files="$GAMEDIR/disc" || { sleep 5; exit 1; }
fi

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export LD_LIBRARY_PATH="$GAMEDIR/libs.${DEVICE_ARCH}:$LD_LIBRARY_PATH"
export PS2X_FULLSCREEN=1

ARGS=("$GAMEDIR/disc/SLES_539.74" --iso="$ISO" --cd-root="$GAMEDIR/disc" --config="$GAMEDIR/dq8.conf")

# renderer=gpu in dq8.conf (the menu's "Draw with") starts the build with the
# GPU renderer instead. If it cannot start, back to the processor for good.
RENDERER=cpu
[ -n "$DQ8_GPU_BUILD" ] && grep -q '^renderer=gpu' "$GAMEDIR/dq8.conf" && RENDERER=gpu
if [ "$RENDERER" = gpu ]; then
  $GPTOKEYB "dq8-gpu" &
  pm_platform_helper "$GAMEDIR/dq8-gpu"
  START=$SECONDS
  (. "$GAMEDIR/gpu-env.sh"; exec ./dq8-gpu "${ARGS[@]}" --gs=sdlgpu)
  STATUS=$?
  # 130, 137 and 143 are the player quitting through PortMaster's hotkey.
  case "$STATUS" in 0|130|137|143) STATUS="" ;; esac
  if [ -n "$STATUS" ] && [ $((SECONDS - START)) -lt 30 ]; then
    echo "The GPU renderer stopped at once (exit code $STATUS); drawing with the processor."
    sed -i 's/^renderer=gpu.*/renderer=cpu/' "$GAMEDIR/dq8.conf"
    RENDERER=cpu
  fi
fi
if [ "$RENDERER" = cpu ]; then
  $GPTOKEYB "dq8" &
  pm_platform_helper "$GAMEDIR/dq8"
  ./dq8 "${ARGS[@]}"
fi
pm_finish
