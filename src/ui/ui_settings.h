// Everything the in-game menu lets the player change, and its settings file.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <cstdint>
#include <string>

namespace dq8::ui {

// The game's real-time shadows; Simple leaves their edges hard.
enum class Shadows : uint8_t { Full, Simple, Off };
enum class Corner : uint8_t { TopLeft, TopRight, BottomLeft, BottomRight };

struct Settings {
    // Window
    bool fullscreen = false;
    int windowWidth = 0; // points; 0 picks a size from the display
    int windowHeight = 0;

    // Picture
    // The game drops the line blend; the renderer's default keeps it for the tools.
    gfx::SdlGpuDisplayOptions display{.removeLineBlend = true};
    uint32_t resolutionPercent = 100u; // of the PS2's own; 50, 75, 100, 200 ... 800
    Shadows shadows = Shadows::Full;

    // Sound
    int volume = 100; // percent
    bool muted = false;
    bool muteInBackground = false;

    // Controls
    gfx::PadConfig pad = gfx::PadConfig::defaults();
    bool backStartOpensMenu = true;

    // Interface
    int uiScale = 100; // percent, on top of the display's own scale
    bool showFps = false;
    Corner fpsCorner = Corner::TopRight;
    bool notifications = true;
    bool pauseInMenu = true;
    bool pauseInBackground = false;
    bool hideIdleCursor = true;

    // Game
    float fastForwardSpeed = 2.0f; // 0 runs unpaced
};

std::string serializeSettings(const Settings &settings);
// Unknown or malformed entries keep their current value in `settings`.
void parseSettings(const std::string &text, Settings &settings);

// DQ8_SETTINGS_FILE, or settings.ini in SDL's per-user preferences folder.
std::string defaultSettingsPath();
// A missing file leaves the defaults; returns false only when it cannot be read.
bool loadSettings(const std::string &path, Settings &settings);
bool saveSettings(const std::string &path, const Settings &settings);

// "full", "simple" or "off", as in settings.ini and dq8.conf.
const char *shadowsName(Shadows shadows);
void parseShadows(const std::string &name, Shadows &shadows);

} // namespace dq8::ui
