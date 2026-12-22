# Dragon Quest VIII on aarch64 handhelds (PortMaster)

The game draws on the CPU (software GS); the GPU only shows the finished
frame, through SDL2 and OpenGL ES 2. That runs on handhelds such as the TrimUI
Smart Pro with Knulli.

The binary is a translation of the game's own code, so it cannot be shipped:
everyone builds it from their own disc.

## Build (Linux or WSL2, x86-64)

1. Tools: `clang`, `lld`, `llvm`, `cmake`, `ninja-build`, `mmdebstrap`, `git`.
2. Sysroot (Ubuntu 22.04 arm64, glibc 2.35) with a static FFmpeg for movies:

       git clone --depth 1 --branch n7.1 https://github.com/FFmpeg/FFmpeg ~/ffmpeg-src
       tools/portmaster/mksysroot.sh ~/dq8-sysroot ~/ffmpeg-src

3. Recompile the game from your disc as for the PC build (`setup.py`), then:

       export DQ8_SYSROOT=~/dq8-sysroot
       cmake --preset linux-arm64-portmaster -DDQ8_GAME_VERSION=SLES_539.74 \
             -DDQ8_LINK_GENERATED=ON -DDQ8_LINK_OVERLAYS=ON
       cmake --build build/linux-arm64-portmaster

4. Package:

       tools/portmaster/package.sh build/linux-arm64-portmaster out es

## Install

Copy `out/ports/*` into the handheld's `ports` folder and your PAL disc image
into `ports/dq8/game/`. The first launch copies about 4 MB of small files out of
the image into `ports/dq8/disc/`; everything else is read from the image.
Saves go to `ports/dq8/disc/mc0/`. Select + Y (F1 on a keyboard) pauses the game and opens the settings: language, volume, frame rate counter, aspect ratio, scaling, frame skip, shadows, drawing threads and the geometry thread. They are kept in `ports/dq8/dq8.conf`, which can also be edited by hand:

| Key | Values |
| --- | --- |
| `language` | `en`, `fr`, `es`, `de`, `it` (at the next start) |
| `volume` | `0` to `100` in tens |
| `show_fps` | `1` shows the frame rate and speed in a corner |
| `aspect` | `auto` (the game's own Normal / Wide Screen option), `4:3`, `16:9`, `stretch` |
| `filter` | `smooth`, `sharp` |
| `integer_scale` | `1` shows whole multiples of the picture only |
| `frameskip` | `0` draws every frame; `auto` skips every other one while the game cannot keep up; `1` or `2` always skip that many. The game itself keeps its speed |
| `shadows` | `full`; `simple` leaves their edges hard; `off` is the fastest |
| `gs_threads` | `1` to `3` drawing threads (at the next start) |
| `geometry_thread` | `1` runs the 3D geometry on its own core (at the next start; experimental) |
| `renderer` | `cpu`; `gpu` starts `dq8-gpu` instead, when it is there (at the next start; experimental) |
| `gpu_scale` | resolution of the GPU renderer in percent: `100`, `75`, `50` (at the next start). Text and menus drawn over the 3D keep all their pixels |

`dq8-gpu` is the same program built with the SDL GPU renderer
(`DQ8_GFX_ENABLE_SDLGPU=ON` and SDL3), stripped and copied next to `dq8`. Its
own menu opens with Select + Y too, and its Display page goes back to `cpu`.

## Measuring speed

`DQ8 Benchmark` (in the same Ports list) boots without input, measures the
title-screen fly-over (guest vsyncs 1400 to 2300) and quits by itself. Results
land in `ports/dq8/bench/<date-time>/`: the `RESULT` line of `perf.log` is the
score (percent of full speed and frames per second), `device.txt` describes
the device, `shots/` shows what ran. To see where the time went, symbolize the
profile against the unstripped binary of the same build, or a symbol file
exported from it:

    python3 tools/perf/symbolize_profile.py --export-symbols \
        build/linux-arm64-portmaster/src/runtime/dq8 dq8.syms.gz
    python3 tools/perf/symbolize_profile.py profile.txt --symbols dq8.syms.gz

`ports/dq8/bench/env.sh` picks other scenes and settings. With
`DQ8_BENCH_THREADS="2:state=forest 2:gpu:state=battle"` each test starts right at
its scene, from a saved state, instead of playing its way there. A scene is two
files in `ports/dq8/bench/states/`, made once on a PC and copied:

- `forest.sav`, a state saved a little before the stretch to measure:

      dq8 SLES_539.74 --iso=game.iso --save-state-at=5750:forest.sav

  (`DQ8_PAD_SCRIPT="320 CROSS 6; 400 CROSS 6"` presses buttons for you, and
  `--load-state=FILE` goes on from an earlier state.) Nothing can be saved during
  a movie. The renderer and the machine do not matter.
- `forest.conf`, what to measure, in vsyncs since the console was turned on:

      FROM=5800
      TO=6000
      PRESSES="5850 CROSS 6"        # optional
      STAGES="mouse=5800-5900"      # optional, reported on their own

A state holds the game's memory: like the binary, never share it. An update of
the port can make old states useless; the test then says so, and they have to be
saved again.

The same instrumentation works on any Linux build through environment
variables (`src/runtime/perf_monitor.h`).
