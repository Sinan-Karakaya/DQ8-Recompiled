#include "gfx/backends/sdlgpu/sdlgpu_workload.h"

#include <algorithm>

namespace dq8::gfx {

namespace {

using namespace std::chrono_literals;
using Milliseconds = std::chrono::duration<double, std::milli>;

// A picture waits for one or two portions, and each costs both sides some time.
constexpr Milliseconds kPortion = 700us;
constexpr uint32_t kFewestPasses = 8u;
// An Apple GPU takes in so many passes at a time, and then half a millisecond
// to come back for more of the same command buffer.
constexpr uint32_t kMostPasses = 60u;

// Enough that the GPU does not run out while a CPU puts the next list together.
constexpr SdlGpuWorkload::Span kGameRoom = 6ms;
constexpr SdlGpuWorkload::Span kExtraRoom = 4ms;
constexpr SdlGpuWorkload::Span kLeastRoom = 700us;
// A picture still not there so long after its time is waiting for the display.
constexpr SdlGpuWorkload::Span kPictureLate = 1ms;

} // namespace

uint32_t SdlGpuWorkload::portion() const {
    return static_cast<uint32_t>(
        std::clamp(kPortion.count() / m_each, double(kFewestPasses), double(kMostPasses)));
}

bool SdlGpuWorkload::hasRoom(uint32_t passes, SdlGpuWork work, Time picture, Time now) const {
    // One portion to work at and one to go on with, however long they take.
    if (m_portions.size() < 2u)
        return true;
    // One without passes counts too, or they would pile up while nothing is drawn.
    for (size_t index = 1u; index < m_portions.size(); ++index)
        passes += std::max(m_portions[index].passes, 1u);
    const Span most = work == SdlGpuWork::Game ? kGameRoom : kExtraRoom;
    const Span room = now > picture + kPictureLate ? most : std::clamp(picture - now, kLeastRoom, most);
    return Milliseconds(m_each * passes) <= room;
}

void SdlGpuWorkload::add(uint32_t passes, Time now) {
    m_portions.push_back({passes, now});
}

void SdlGpuWorkload::finish(Time now, bool seen) {
    const Portion oldest = m_portions.front();
    m_portions.pop_front();
    // Without having seen the one before it finish too, this is only the most
    // it can have taken.
    const bool exact = seen && m_finished != Time{};
    const double each = Milliseconds(now - std::max(oldest.added, m_finished)).count() / std::max(oldest.passes, 1u);
    if (oldest.passes != 0u && (exact || each < m_each))
        m_each += (each - m_each) / 8.0;
    m_finished = seen ? now : Time{};
}

} // namespace dq8::gfx
