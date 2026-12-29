#include "gfx/inbetween/scene_copy.h"

#include "gfx/gs/gs_state.h"
#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace dq8::gfx {

namespace {

constexpr uint32_t kWithAddress = 0xeu;  // in a GIFtag: A+D

constexpr uint32_t field(uint64_t value, uint32_t first, uint32_t count) {
    return static_cast<uint32_t>(value >> first) & ((1u << count) - 1u);
}

uint64_t load(const std::vector<uint8_t> &bytes, size_t at) {
    uint64_t value = 0u;
    std::memcpy(&value, bytes.data() + at, sizeof(value));
    return value;
}

// In sixteenths of a pixel or texel.
struct Point {
    uint32_t x, y;
    bool operator==(const Point &) const = default;
};

// The registers of a packet that copies one buffer to another with sprites.
class Copy {
public:
    explicit Copy(const GuestDisplay &display) {
        const GsPmodeState pmode = gsDecodePmode(display.pmode);
        m_circuits = {gsDecodeDisplay(display.dispfb1, display.display1, pmode.enableCircuit1),
                      gsDecodeDisplay(display.dispfb2, display.display2, pmode.enableCircuit2)};
    }

    void forget() { m_written = {}; }
    // False for anything a plain copy does not do.
    bool write(uint32_t address, uint64_t value) {
        m_written[address] = value;
        switch (address) {
        case GS_REG_PRIM:
            m_corner = 0u;
            return true;
        case GS_REG_XYZ2:
            m_corners[m_corner] = {{field(value, 0u, 16u), field(value, 16u, 16u)},
                                   {field(at(GS_REG_UV), 0u, 14u), field(at(GS_REG_UV), 16u, 14u)}};
            m_corner ^= 1u;
            return m_corner != 0u || sprite();
        case GS_REG_XYZF2:
        case GS_REG_XYZF3:
        case GS_REG_XYZ3:
        case GS_REG_TRXDIR:
        case GS_REG_HWREG:
            return false;
        default:
            return true;
        }
    }

    // Where the picture came from, if all of it is there.
    std::optional<uint32_t> source() const {
        const uint64_t target = at(GS_REG_FRAME_1), scissor = at(GS_REG_SCISSOR_1);
        const uint32_t width = field(scissor, 16u, 11u) + 1u, height = field(scissor, 48u, 11u) + 1u;
        if (m_pixels != uint64_t(width) * height || field(scissor, 0u, 11u) != 0u || field(scissor, 32u, 11u) != 0u)
            return std::nullopt;
        const bool visible = std::any_of(m_circuits.begin(), m_circuits.end(),
                                         [](const GsDisplaySetup &circuit) { return circuit.valid; });
        const bool same = std::all_of(m_circuits.begin(), m_circuits.end(), [&](const GsDisplaySetup &circuit) {
            return !circuit.valid || (circuit.fbp == field(target, 0u, 9u) && circuit.fbw == field(target, 16u, 6u) &&
                                      circuit.originX + circuit.width <= width &&
                                      circuit.originY + circuit.height <= height);
        });
        return visible && same ? std::optional(m_source) : std::nullopt;
    }

private:
    uint64_t at(uint32_t address) const { return m_written[address].value_or(0u); }
    bool is(uint32_t address, uint64_t mask, uint64_t value) const {
        return m_written[address] && (*m_written[address] & mask) == value;
    }

    // One texel to a pixel, with no filter, test or blending on the way.
    bool sprite() {
        constexpr uint64_t kAttributes = 0x3f0u, kTexturedByTexel = 0x110u;
        constexpr uint64_t kTests = 0x64001u, kDepthAlways = 0x20000u;
        constexpr uint64_t kFilters = 0x1e0u;
        constexpr uint32_t kPageBlocks = 32u;
        const uint32_t attributes = field(at(GS_REG_PRMODECONT), 0u, 1u) != 0u ? GS_REG_PRIM : GS_REG_PRMODE;
        if (!m_written[GS_REG_PRMODECONT] || !m_written[GS_REG_XYOFFSET_1] || !m_written[GS_REG_UV] ||
            !is(GS_REG_PRIM, 7u, GS_PRIM_SPRITE) || !is(attributes, kAttributes, kTexturedByTexel) ||
            !is(GS_REG_TEST_1, kTests, kDepthAlways) || !is(GS_REG_TEX1_1, kFilters, 0u) || !is(GS_REG_DTHE, 1u, 0u))
            return false;

        const auto colour = [](uint32_t format) { return format == GS_PSM_CT32 || format == GS_PSM_CT24; };
        const uint64_t target = at(GS_REG_FRAME_1), texture = at(GS_REG_TEX0_1);
        const uint32_t base = field(texture, 0u, 14u);
        if (!colour(field(target, 24u, 6u)) || target >> 32u != 0u || !colour(field(texture, 20u, 6u)) ||
            field(texture, 35u, 2u) != kTexDecal || field(texture, 14u, 6u) != field(target, 16u, 6u) ||
            base % kPageBlocks != 0u || (m_pixels != 0u && base / kPageBlocks != m_source))
            return false;

        const uint64_t offset = at(GS_REG_XYOFFSET_1);
        const Point origin{field(offset, 0u, 16u), field(offset, 32u, 16u)};
        for (const Corner &corner : m_corners) {
            if (Point{corner.pixel.x - origin.x, corner.pixel.y - origin.y} != corner.texel ||
                (corner.texel.x | corner.texel.y) % 16u != 0u)
                return false;
        }
        const Point &first = m_corners[0].texel, &last = m_corners[1].texel;
        if (last.x < first.x || last.y < first.y)
            return false;
        m_source = base / kPageBlocks;
        m_pixels += uint64_t((last.x - first.x) / 16u) * ((last.y - first.y) / 16u);
        return true;
    }

    struct Corner {
        Point pixel, texel;
    };
    // What was not written may be anything.
    std::array<std::optional<uint64_t>, 128> m_written{};
    std::array<GsDisplaySetup, 2> m_circuits{};
    std::array<Corner, 2> m_corners{};
    uint32_t m_corner = 0u, m_source = 0u;
    uint64_t m_pixels = 0u;
};

} // namespace

std::optional<uint32_t> copiedFrom(const GuestFrame &frame) {
    using Kind = GuestFrame::Event::Kind;
    if (frame.show.empty() || frame.show.back().kind != Kind::Packet)
        return std::nullopt;
    Copy copy(frame.display);
    for (size_t index = 0u; index + 1u < frame.show.size(); ++index) {
        const GuestFrame::Event &event = frame.show[index];
        if (event.kind != Kind::Register)
            copy.forget();
        else if (!copy.write(event.address & 0x7fu, event.values[0]))
            return std::nullopt;
    }
    const std::vector<uint8_t> &packet = frame.show.back().data;
    size_t at = 0u;
    while (at + 16u <= packet.size()) {
        const uint64_t tag = load(packet, at), descriptors = load(packet, at + 8u);
        const size_t bytes = size_t(field(tag, 0u, 15u)) * 16u;
        const uint32_t preset = field(tag, 46u, 1u), format = field(tag, 58u, 2u), registers = field(tag, 60u, 4u);
        at += 16u;
        // Nothing but registers, each with its address.
        if (preset != 0u || format != GIF_FMT_PACKED || registers != 1u || (descriptors & 15u) != kWithAddress ||
            bytes > packet.size() - at)
            return std::nullopt;
        for (const size_t end = at + bytes; at != end; at += 16u) {
            if (!copy.write(packet[at + 8u] & 0x7fu, load(packet, at)))
                return std::nullopt;
        }
    }
    return copy.source();
}

GuestDisplay shownFrom(uint32_t page, GuestDisplay display) {
    for (uint64_t *dispfb : {&display.dispfb1, &display.dispfb2})
        *dispfb = (*dispfb & ~uint64_t(0x1ffu)) | page;
    return display;
}

} // namespace dq8::gfx
