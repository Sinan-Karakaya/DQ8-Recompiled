// What the game sends its graphics hardware for one frame.
//
// Every scene of DQ8 goes the same way, right after a VBlank: a small packet
// copies the scene drawn last into the display buffer, a few registers point
// the GS back at the drawing buffer, and one VIF1 chain draws the next scene.
#pragma once

#include "runtime/ps2_graphics_tap.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

struct GSRegisters;

namespace dq8::gfx {

// The registers that say which buffer is on screen.
struct GuestDisplay {
    uint64_t pmode = 0u, smode2 = 0u, dispfb1 = 0u, display1 = 0u, dispfb2 = 0u, display2 = 0u, bgcolor = 0u;

    bool operator==(const GuestDisplay &) const = default;
};
GuestDisplay readDisplay(const GSRegisters &registers);
void writeDisplay(const GuestDisplay &display, GSRegisters &registers);

struct GuestFrame {
    struct Event {
        enum class Kind : uint32_t { Packet, Register, Upload } kind = Kind::Packet;
        uint32_t address = 0u;             // Register
        std::array<uint64_t, 4> values{};  // Register: the first; Upload: the transfer's four
        std::vector<uint8_t> data;         // Packet, Upload
    };

    // What came between the chain before this one and this one. The last
    // packet, and all before it, still belong to the scene drawn last.
    std::vector<Event> show;
    std::vector<Event> prepare;
    std::shared_ptr<const DmaChain> chain;
    GuestDisplay display;
    uint64_t tick = 0u;  // of the VBlank before it
    // Pictures sent since the last chain, which is how movies come. They are
    // not kept.
    uint64_t pictureBytes = 0u;
};

// Told about every frame on the guest thread.
class GuestFrameSink {
public:
    virtual ~GuestFrameSink() = default;
    // Before the runtime runs the frame's chain, but after everything else.
    virtual void guestFrame(const std::shared_ptr<const GuestFrame> &frame) = 0;
    virtual void guestFrameDrawn() = 0;
};

// Gathers what passes by into frames.
class GuestFrameTap final : public GraphicsTap {
public:
    // Neither the registers nor the sinks may go before the tap does.
    GuestFrameTap(const GSRegisters &registers, std::vector<GuestFrameSink *> sinks)
        : m_registers(registers), m_sinks(std::move(sinks)) {}

    void vif1Chain(const std::shared_ptr<const DmaChain> &chain) override;
    void vif1ChainDone() override;
    void path3Packet(const uint8_t *data, uint32_t sizeBytes) override;
    void gsRegister(uint8_t address, uint64_t value) override;
    void imageUpload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir, const uint8_t *data,
                     uint32_t sizeBytes) override;

private:
    const GSRegisters &m_registers;
    std::vector<GuestFrameSink *> m_sinks;
    std::vector<GuestFrame::Event> m_events;
    uint64_t m_pictureBytes = 0u;
};

// One frame after another in a file, for looking at a scene without the game.
// `hardware` is what the graphics hardware held right before the chain, or
// empty; it means nothing here.
bool writeGuestFrame(std::FILE *file, const GuestFrame &frame, const std::vector<uint8_t> &hardware = {});
// Null at the end of the file, and where it stops making sense.
std::shared_ptr<GuestFrame> readGuestFrame(std::FILE *file, std::vector<uint8_t> *hardware = nullptr);

} // namespace dq8::gfx
