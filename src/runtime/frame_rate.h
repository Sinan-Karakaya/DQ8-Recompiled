// The frame rate setting: pictures a second, or one of the names below.
#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>

namespace dq8 {

struct FrameRate {
    static constexpr int kOriginal = 0;    // as many as the game draws
    static constexpr int kDisplay = -1;    // as many as the display shows
    static constexpr int kUnlimited = -2;  // as many as can be drawn
    static constexpr int kMost = 1000;

    // macOS holds a window to its display even without VSYNC.
#if defined(__APPLE__)
    static constexpr bool kHeldToDisplay = true;
#else
    static constexpr bool kHeldToDisplay = false;
#endif
};

inline std::string frameRateName(int rate) {
    switch (rate) {
    case FrameRate::kOriginal: return "original";
    case FrameRate::kDisplay: return "display";
    case FrameRate::kUnlimited: return "unlimited";
    default: return std::to_string(rate);
    }
}

inline std::optional<int> parseFrameRate(std::string_view text) {
    for (const int rate : {FrameRate::kOriginal, FrameRate::kDisplay, FrameRate::kUnlimited})
        if (text == frameRateName(rate))
            return rate;
    int rate = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), rate);
    if (error != std::errc{} || end != text.data() + text.size() || rate < 1 || rate > FrameRate::kMost)
        return std::nullopt;
    return rate;
}

} // namespace dq8
