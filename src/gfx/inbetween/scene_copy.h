// How the game puts a finished scene on screen.
//
// DQ8 draws every scene in one buffer and copies it to a second one, which is
// on screen. The next scene may still use that copy, so there has to be exactly
// one for each frame of the game, however many pictures are drawn. They are
// shown from the first buffer instead.
#pragma once

#include "gfx/inbetween/guest_frame.h"

#include <cstdint>
#include <optional>

namespace dq8::gfx {

// The buffer that was copied to the one on screen before `frame`, in DISPFB's
// pages. Nothing unless every visible pixel was copied as it is.
std::optional<uint32_t> copiedFrom(const GuestFrame &frame);

// The same part of another buffer on screen.
GuestDisplay shownFrom(uint32_t page, GuestDisplay display);

} // namespace dq8::gfx
