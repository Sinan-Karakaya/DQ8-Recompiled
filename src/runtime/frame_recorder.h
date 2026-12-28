// DQ8_FRAME_RECORD=file keeps what the game sends its graphics hardware, for
// dq8-inbetween-check to draw again without the game.
// DQ8_FRAME_RECORD_TICKS=first:last,first:last says which VBlanks (default:
// all). A field frame is about 4 MB. The file is game data: never commit or
// share one.
#pragma once

#include "gfx/inbetween/guest_frame.h"
#include "runtime/ps2_graphics_replica.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

class PS2Runtime;

namespace dq8 {

class FrameRecorder final : public gfx::GuestFrameSink {
public:
    // Null unless asked for.
    static std::unique_ptr<FrameRecorder> fromEnvironment(PS2Runtime &runtime);
    ~FrameRecorder() override;

    void guestFrame(const std::shared_ptr<const gfx::GuestFrame> &frame) override;
    void guestFrameDrawn() override {}

private:
    struct Range {
        uint64_t first, last;
    };
    FrameRecorder(PS2Runtime &runtime, std::FILE *file, std::vector<Range> ranges)
        : m_runtime(runtime), m_file(file), m_ranges(std::move(ranges)) {}

    PS2Runtime &m_runtime;
    std::FILE *m_file;
    std::vector<Range> m_ranges;
    uint32_t m_frames = 0u;
    uint32_t m_untilHardware = 0u;
};

struct RecordedFrame {
    std::shared_ptr<const gfx::GuestFrame> frame;
    // What the game's own graphics hardware held right before the chain. The
    // first frame of a range has it, to go on from, and every 30th after that,
    // to compare with.
    std::optional<GraphicsReplica::State> hardware;
};
// Nothing at the end of the file, and where it stops making sense. A file is
// for the build that wrote it.
std::optional<RecordedFrame> readRecordedFrame(std::FILE *file);
bool writeRecordedFrame(std::FILE *file, const RecordedFrame &recorded);

} // namespace dq8
