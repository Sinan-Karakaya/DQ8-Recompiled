// The settings menu of the built-in (software renderer) window, made for a
// handheld: Select + Y opens it, or F1, and the pad alone drives it. The SDL
// GPU window has its own (src/ui).
#pragma once

class PS2Runtime;

namespace dq8 {

class GameConfig;

// Hands the runtime what dq8.conf says before it starts. A setting already in
// the environment wins, so a launcher can override the file.
void applyGameConfig(const GameConfig &config);

// Call before PS2Runtime::initialize(). `config` must outlive the runtime.
// `sound` is false when the game was started without it.
void installGameMenu(PS2Runtime &runtime, GameConfig &config, bool sound);

} // namespace dq8
