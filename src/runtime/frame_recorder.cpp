#include "frame_recorder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>

namespace dq8 {

namespace {

constexpr uint32_t kFramesPerHardware = 30u;

static_assert(std::is_trivially_copyable_v<PS2Memory::Vif1State> && std::is_trivially_copyable_v<VU1State> &&
              std::is_trivially_copyable_v<GSCommandState>);

template <class State, class Visit>
void forEachPart(State &state, const Visit &visit) {
    visit(&state.vif1, sizeof(state.vif1));
    visit(&state.vu1, sizeof(state.vu1));
    visit(&state.gs.commands, sizeof(state.gs.commands));
    visit(state.gs.localMemory.data(), state.gs.localMemory.size());
}

} // namespace

std::unique_ptr<FrameRecorder> FrameRecorder::fromEnvironment(PS2Runtime &runtime) {
    const char *path = std::getenv("DQ8_FRAME_RECORD");
    if (path == nullptr || *path == '\0')
        return nullptr;
    std::vector<Range> ranges;
    if (const char *ticks = std::getenv("DQ8_FRAME_RECORD_TICKS")) {
        for (const char *at = ticks; *at != '\0';) {
            char *end = nullptr;
            Range range{std::strtoull(at, &end, 10), UINT64_MAX};
            if (*end == ':')
                range.last = std::strtoull(end + 1, &end, 10);
            if (end == at || (*end != ',' && *end != '\0')) {
                std::fprintf(stderr, "[frames] DQ8_FRAME_RECORD_TICKS: expected first:last,first:last\n");
                return nullptr;
            }
            ranges.push_back(range);
            at = *end == ',' ? end + 1 : end;
        }
    } else {
        ranges.push_back({0u, UINT64_MAX});
    }
    std::FILE *file = std::fopen(path, "wb");
    if (file == nullptr) {
        std::fprintf(stderr, "[frames] could not write %s\n", path);
        return nullptr;
    }
    return std::unique_ptr<FrameRecorder>(new FrameRecorder(runtime, file, std::move(ranges)));
}

FrameRecorder::~FrameRecorder() {
    std::fclose(m_file);
    std::fprintf(stderr, "[frames] %u recorded\n", m_frames);
}

void FrameRecorder::guestFrame(const std::shared_ptr<const gfx::GuestFrame> &frame) {
    if (std::none_of(m_ranges.begin(), m_ranges.end(),
                     [&](const Range &range) { return frame->tick >= range.first && frame->tick <= range.last; })) {
        m_untilHardware = 0u;
        return;
    }
    RecordedFrame recorded{frame, std::nullopt};
    if (m_untilHardware == 0u)
        recorded.hardware = GraphicsReplica::stateOf(m_runtime);
    m_untilHardware = (m_untilHardware + 1u) % kFramesPerHardware;
    if (writeRecordedFrame(m_file, recorded)) {
        ++m_frames;
        return;
    }
    std::fprintf(stderr, "[frames] could not write the frame at %llu; stopping\n",
                 static_cast<unsigned long long>(frame->tick));
    m_ranges.clear();
}

bool writeRecordedFrame(std::FILE *file, const RecordedFrame &recorded) {
    std::vector<uint8_t> bytes;
    if (recorded.hardware) {
        forEachPart(*recorded.hardware, [&](const void *data, size_t size) {
            const auto *from = static_cast<const uint8_t *>(data);
            bytes.insert(bytes.end(), from, from + size);
        });
    }
    return gfx::writeGuestFrame(file, *recorded.frame, bytes);
}

std::optional<RecordedFrame> readRecordedFrame(std::FILE *file) {
    std::vector<uint8_t> bytes;
    RecordedFrame recorded{gfx::readGuestFrame(file, &bytes), std::nullopt};
    if (!recorded.frame)
        return std::nullopt;
    if (bytes.empty())
        return recorded;
    GraphicsReplica::State &state = recorded.hardware.emplace();
    state.gs.localMemory.resize(PS2_GS_VRAM_SIZE);
    size_t wanted = 0u, at = 0u;
    forEachPart(state, [&](const void *, size_t size) { wanted += size; });
    if (bytes.size() != wanted)
        return std::nullopt;
    forEachPart(state, [&](void *data, size_t size) {
        std::memcpy(data, bytes.data() + at, size);
        at += size;
    });
    return recorded;
}

} // namespace dq8
