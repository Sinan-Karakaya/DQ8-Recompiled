# SDL GPU renderer

Implements the GS backend with SDL3 GPU. The game selects it with `--gs=sdlgpu`;
`--scale=N` controls internal resolution.

| File | Responsibility |
| --- | --- |
| `sdlgpu_backend` | GS commands in, pictures out: transfers, readbacks, the window and its presentations; `createCompanion()` makes a second renderer on the same device |
| `sdlgpu_draws` | Turning primitives into draws, including draws that sample their own target |
| `sdlgpu_stream` | GPU work recorded as data in GS order, and encoded into command buffers |
| `sdlgpu_queue` | The one way of these to the GPU, for every renderer on the device |
| `sdlgpu_workload` | How much of them the GPU should have waiting |
| `sdlgpu_targets` | Render targets, and which of them or local memory has each page |
| `sdlgpu_textures` | Texture bindings, format expansion, and the cache of texture contents |
| `sdlgpu_device` | SDL device, shaders, and pipelines |
| `sdlgpu_stats` | What the renderer counts (`DQ8_GFX_STATS_EVERY=N` prints it every N presents) |
| `sdlgpu_display` | Display composition, and how the picture is fitted into the window |
| `sdlgpu_window` | Display options and the overlay hook the in-game menu (`src/ui`) draws through |
| `sdlgpu_input` | Keyboard and gamepad input, with remappable bindings and controller selection |
| `shaders` | GS drawing, reinterpretation, indexed-texture expansion, local copies, and display shaders |

What a frame costs at 1x is mostly the number of render and copy passes, not the
pixels in them. A change that adds passes, or makes the CPU wait for the GPU,
shows up in those counters before it shows up as a lower frame rate.

The companion draws the pictures in between the game's own; see
[`src/gfx/inbetween`](../../inbetween/README.md).

A GPU works in order, so a picture that is due in the window waits for all
drawing handed over before it. That is why drawing goes out in portions of about
0.7 ms, and why only so much of it may wait: 6 ms for the game's own scenes, 4 ms
for the companion's, and one portion when a picture is about to be shown. On a GPU
that has too much to do the game's scenes go first that way. The rules have no SDL
in them, and `tools/gsdump/gpu_workload_tests.cpp` plays them through on a
simulated GPU.

See the [graphics guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Graphics)
for synchronization rules and limitations, and the
[testing guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Testing)
for the standalone renderer harness.
