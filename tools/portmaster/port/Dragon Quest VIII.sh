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

# Settings: language=en|fr|es|de|it
LANGUAGE=en
[ -f "$GAMEDIR/dq8.conf" ] && LANGUAGE=$(sed -n 's/^language=//p' "$GAMEDIR/dq8.conf" | head -n 1)
# show_fps=1 in dq8.conf: frame rate and speed in the top-left corner.
SHOW_FPS=0
[ -f "$GAMEDIR/dq8.conf" ] && SHOW_FPS=$(sed -n 's/^show_fps=//p' "$GAMEDIR/dq8.conf" | head -n 1)
export DQ8_SHOW_FPS=${SHOW_FPS:-0}
# frameskip= in dq8.conf: 0 draws every frame, auto skips one frame at a
# time while the game runs behind, 1 or 2 always skip that many.
FRAMESKIP=0
[ -f "$GAMEDIR/dq8.conf" ] && FRAMESKIP=$(sed -n 's/^frameskip=//p' "$GAMEDIR/dq8.conf" | head -n 1)
[ -n "$FRAMESKIP" ] && [ "$FRAMESKIP" != "0" ] && export PS2X_FRAMESKIP="$FRAMESKIP"

ISO=$(ls "$GAMEDIR"/game/*.iso "$GAMEDIR"/game/*.ISO 2>/dev/null | head -n 1)
if [ -z "$ISO" ] || [ ! -f "$GAMEDIR/dq8" ]; then
  echo "Missing ports/dq8/dq8 or a disc image in ports/dq8/game/ (see README.md)."
  sleep 5
  exit 1
fi

# Copies over the network or from Windows can drop the executable bit.
chmod +x "$GAMEDIR/dq8"

# The runtime reads the disc image directly; only the few files the game
# opens by name are copied out, once.
if [ ! -f "$GAMEDIR/disc/SLES_539.74" ]; then
  "$GAMEDIR/dq8" --iso="$ISO" --extract-boot-files="$GAMEDIR/disc" || { sleep 5; exit 1; }
fi

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export LD_LIBRARY_PATH="$GAMEDIR/libs.${DEVICE_ARCH}:$LD_LIBRARY_PATH"
export PS2X_FULLSCREEN=1
# Draw on 2 threads next to the game's own (faster than 3 on the Smart Pro:
# the game thread keeps a core).
export DQ8_GS_THREADS=${DQ8_GS_THREADS:-2}

$GPTOKEYB "dq8" &
pm_platform_helper "$GAMEDIR/dq8"
./dq8 "$GAMEDIR/disc/SLES_539.74" --iso="$ISO" --cd-root="$GAMEDIR/disc" --language="$LANGUAGE"
pm_finish
