// How much drawing the GPU should have waiting.
//
// A GPU works in order, also on the pictures for the window. One that is due
// would have to wait for whatever was handed over before it, up to a whole
// scene. So drawing goes in small portions with little of it waiting, and next
// to none when a picture is about to come. What the game itself draws may take
// more of that room than the rest, so it goes first when the GPU is busy.
//
// Only arithmetic: SdlGpuQueue has the GPU and the threads.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace dq8::gfx {

// Whose drawing it is: the game's, or that of pictures in between.
enum class SdlGpuWork : uint8_t { Game, Extra };

class SdlGpuWorkload {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Span = Clock::duration;

    // The most passes to put into a portion. How long they take is learned
    // from the last ones.
    uint32_t portion() const;

    // Whether so many passes more may go in. `picture`: when the window's next
    // one is due; none for a time long past.
    bool hasRoom(uint32_t passes, SdlGpuWork work, Time picture, Time now) const;
    void add(uint32_t passes, Time now);
    // The oldest portion is done: just now if this was `seen`, or before.
    void finish(Time now, bool seen);

private:
    struct Portion {
        uint32_t passes;
        Time added;
    };
    std::deque<Portion> m_portions;
    double m_each = 0.06;  // milliseconds a pass takes
    Time m_finished{};     // the last portion, if that was seen
};

} // namespace dq8::gfx
