# SDL GPU renderer

Implements the GS backend with SDL3 GPU. The game selects it with `--gs=sdlgpu`;
`--scale=N` controls internal resolution.

| File | Responsibility |
| --- | --- |
| `sdlgpu_backend` | Draw dispatch, pipelines, and render-pass management |
| `sdlgpu_device` | SDL device, window, and GPU resource lifetime |
| `sdlgpu_targets` | Render targets, page ownership, feedback, and readback |
| `sdlgpu_textures` | Texture decoding, caching, and invalidation |
| `sdlgpu_display` | Display composition, and how the picture is fitted into the window |
| `sdlgpu_window` | Display options and the overlay hook the in-game menu (`src/ui`) draws through |
| `sdlgpu_input` | Keyboard and gamepad input, with remappable bindings and controller selection |
| `shaders` | GS drawing, reinterpretation, 8-bit texture expansion, and display shaders |

See the [graphics guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Graphics)
for synchronization rules and limitations, and the
[testing guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Testing)
for the standalone renderer harness.

## 2D smoothing and video enhancement

Both are host-only and never change guest memory.

`smooth_2d` (F1 menu, "Smooth text and portraits") applies to paletted,
point-sampled SPRITE draws from the texture cache: `off`, `bicubic`, `sharp`
(steeper bicubic, the default), `mmpx` and `scalefx`. The first four run in
`gs_draw.frag`. ScaleFX also needs `sdlgpu_scalefx.cpp`, which runs passes 0-3
at texture resolution and redoes them only when the cache entry's serial
changes; `gs_draw.frag` applies the last pass. Partial texture updates compare
16x16 tile hashes so that identical re-uploads keep the serial.

`video_enhance` deblocks and upscales (FSR1 EASU + RCAS) frames that
`GsVideoDetector` recognises as video.
