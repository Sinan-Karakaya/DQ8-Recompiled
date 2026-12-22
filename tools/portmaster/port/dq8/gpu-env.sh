# Sourced by the launchers before they start dq8-gpu, the build with the GPU
# renderer (SDL3 GPU on Vulkan). Needs GAMEDIR, and DISPLAY_WIDTH/HEIGHT from
# PortMaster.
# Knulli has the PowerVR's Vulkan driver but no manifest for it: ours.
[ -f "$GAMEDIR/vk/img_icd.json" ] && export VK_ICD_FILENAMES="$GAMEDIR/vk/img_icd.json"
# The pipelines the game needs, made before it starts, and the driver's
# compiled code for them, kept from one run to the next.
mkdir -p "$GAMEDIR/gpu-pipelines"
export DQ8_GFX_PIPELINE_DIR="$GAMEDIR/gpu-pipelines"
# Knulli has no libgbm, so SDL's KMSDRM driver cannot start: use the
# offscreen driver, whose Vulkan surface our SDL3 patch puts on the
# screen through VK_KHR_display.
if ! ls /usr/lib/libgbm.so* /usr/lib/*/libgbm.so* >/dev/null 2>&1; then
  export SDL_VIDEO_DRIVER=offscreen SDL_OFFSCREEN_VULKAN_DISPLAY=1
  # The swapchain takes the window's size: make the (fullscreen) window
  # the screen's size, and wait for each frame before it goes to the
  # screen (the PowerVR showed frames half drawn).
  export SDL_OFFSCREEN_DISPLAY_MODE="${DISPLAY_WIDTH:-1280}x${DISPLAY_HEIGHT:-720}"
  export SDL_VULKAN_WAIT_BEFORE_PRESENT=1
fi
