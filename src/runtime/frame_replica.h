// Draws gathered frames on graphics hardware of its own, which the guest does
// not know about.
#pragma once

#include "gfx/inbetween/guest_frame.h"
#include "gfx/inbetween/scene_copy.h"
#include "runtime/ps2_graphics_replica.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace dq8 {

// It has to get every frame, drawn or not: the font, for one, is sent once and
// used for hours. begin() comes first, then draw() as often as there are
// pictures to show, or skip().
class FrameReplica {
public:
    explicit FrameReplica(std::unique_ptr<GSRasterBackend> backend) : m_replica(std::move(backend)) {}

    // Goes on from the game's own hardware, as it was right before the chain of
    // the frame that comes next.
    void start(const GraphicsReplica::State &state) {
        m_replica.loadState(state);
        m_drawn = false;
    }

    // The game copies the scene drawn last to where it is shown, once a frame:
    // the new scene may use that copy.
    void begin(const gfx::GuestFrame &frame) {
        m_replica.setDrawing(m_drawn);
        play(frame.show);
        m_replica.setDrawing(true);
        m_drawn = false;
        m_source = gfx::copiedFrom(frame);
    }
    // Draws the scene: `chain` is the frame's own, or a changed copy of it.
    void draw(const gfx::GuestFrame &frame, const std::vector<uint8_t> &chain) {
        play(frame.prepare);
        m_replica.vif1(chain.data(), static_cast<uint32_t>(chain.size()));
        m_drawn = true;
    }
    // Only keeps what later frames may use.
    void skip(const gfx::GuestFrame &frame) {
        m_replica.setDrawing(false);
        draw(frame, frame.chain->data);
        m_replica.setDrawing(true);
        m_drawn = false;
    }
    // Puts the scene just drawn on screen.
    void show(const gfx::GuestFrame &frame) {
        if (!m_source)
            play(frame.show);
        gfx::writeDisplay(m_source ? gfx::shownFrom(*m_source, frame.display) : frame.display,
                          m_replica.displayRegisters());
        m_replica.displayRegisters().vsyncTick.store(frame.tick, std::memory_order_relaxed);
    }
    GS &gs() { return m_replica.gs(); }

private:
    void play(const std::vector<gfx::GuestFrame::Event> &events) {
        using Kind = gfx::GuestFrame::Event::Kind;
        for (const gfx::GuestFrame::Event &event : events) {
            const uint32_t size = static_cast<uint32_t>(event.data.size());
            const auto &values = event.values;
            if (event.kind == Kind::Packet)
                m_replica.path3(event.data.data(), size);
            else if (event.kind == Kind::Register)
                m_replica.gs().writeRegister(static_cast<uint8_t>(event.address), values[0]);
            else
                m_replica.gs().uploadImageNative(values[0], values[1], values[2], values[3], event.data.data(), size);
        }
    }

    GraphicsReplica m_replica;
    bool m_drawn = false;              // a scene the game has not copied yet
    std::optional<uint32_t> m_source;  // where scenes are drawn, if they can be shown from there
};

} // namespace dq8
