#pragma once

#include <string>

class PS2Runtime;

namespace dq8 {

enum class ShadowMode {
    Full,   // as the game draws them
    Simple, // without the blur of their edges
    Off,
};

// "full", "simple" or "off", as in dq8.conf; anything else is Full.
ShadowMode shadowModeOf(const std::string &value);

// Lets setShadowMode() change the game's real-time shadows. Install after
// loadELF(). False when the disc's shadow code is not known.
bool installShadowOption(PS2Runtime &runtime);
bool shadowOptionKnown();
// Any thread; the game follows from its next picture on.
void setShadowMode(ShadowMode mode);

} // namespace dq8
