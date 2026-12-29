// A small model of the hardware a display list goes to, for tests: VU1 memory
// and programs, GS registers and textures. Each draw records all it can depend
// on. It shares no code with what it is there to check.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dq8::test {

// Places nobody has written hold whatever an earlier frame left there, which
// no list may count on.
template <class Value, size_t Count>
struct Written {
    std::array<Value, Count> value{};
    std::array<bool, Count> known{};

    void put(size_t at, const Value &what) {
        value[at % Count] = what;
        known[at % Count] = true;
    }
};

struct Vu1Memory {
    Written<std::array<uint8_t, 16>, 1024> inputs;
    Written<uint64_t, 2048> program;
};

struct Draw {
    uint32_t start = 0u;         // the program's address, or one of the above
    std::vector<uint8_t> what;   // vertices since the last draw, or the packet
    std::shared_ptr<const Vu1Memory> memory, setup;  // now, and when the last setup ran
    Written<uint64_t, 128> registers;
    uint64_t texture = 0u, palette = 0u;  // which upload they came with
    uint32_t at = 0u;            // in the list
};

inline constexpr uint32_t kRectangleStart = 0x12cu, kPacketDraw = 0x10001u, kGoesOn = 0x10002u;

class DisplayListModel {
public:
    explicit DisplayListModel(const std::vector<uint8_t> &list) : m_list(list) { run(); }
    const std::vector<Draw> &draws() const { return m_draws; }

private:
    template <class T>
    T read(size_t at) const {
        T value{};
        std::memcpy(&value, m_list.data() + at, sizeof(value));
        return value;
    }

    static uint64_t hash(const uint8_t *data, size_t size, uint64_t seed) {
        uint64_t value = seed ^ 0xcbf29ce484222325ull;
        for (size_t i = 0u; i < size; ++i)
            value = (value ^ data[i]) * 0x100000001b3ull;
        return value | 1u;
    }

    void run() {
        uint32_t cycle = 0u, start = 0u;
        for (size_t at = 0u; at + 4u <= m_list.size();) {
            const uint32_t code = read<uint32_t>(at) & 0x7fffffffu, command = code >> 24u;
            const uint32_t number = (code >> 16u & 0xffu) != 0u ? code >> 16u & 0xffu : 256u;
            const uint32_t immediate = code & 0xffffu;
            at += 4u;
            size_t size = 0u;
            if (command == 0x01u) {
                cycle = immediate;
            } else if (command == 0x14u || command == 0x15u || command == 0x17u) {
                start = command == 0x17u ? kGoesOn : immediate;
                if (start == 0u)
                    m_setup = std::make_shared<Vu1Memory>(m_memory);
                else
                    draw(start, at - 4u);
            } else if (command == 0x4au) {
                size = number * 8u;
                for (uint32_t k = 0u; k < number && at + k * 8u + 8u <= m_list.size(); ++k)
                    m_memory.program.put(immediate + k, read<uint64_t>(at + k * 8u));
            } else if (command == 0x50u || command == 0x51u) {
                size = (immediate != 0u ? immediate : 65536u) * size_t{16u};
                direct(at, std::min(size, m_list.size() - at));
            } else if (command == 0x20u) {
                size = 4u;
            } else if (command == 0x30u || command == 0x31u) {
                size = 16u;
            } else if (command >= 0x60u) {
                size = unpack(at, command, number, immediate, cycle);
            }
            at += size;
        }
    }

    size_t unpack(size_t at, uint32_t command, uint32_t number, uint32_t immediate, uint32_t cycle) {
        static constexpr uint32_t kBits[16]{32, 16, 8, 0, 64, 32, 16, 0, 96, 48, 24, 0, 128, 64, 32, 16};
        const uint32_t cl = cycle & 0xffu, wl = cycle >> 8u;
        uint32_t vectors = 0u;  // that come with it; the rest are filled in
        for (uint32_t k = 0u; k < number; ++k)
            vectors += cl >= wl || k % wl < cl;
        const size_t size = (vectors * (kBits[command & 15u] / 8u) + 3u) / 4u * 4u;
        if ((immediate & 0x8000u) == 0u && (command & 15u) == 12u && vectors == number) {
            for (uint32_t k = 0u; k < number && at + k * 16u + 16u <= m_list.size(); ++k)
                m_memory.inputs.put(immediate + k, read<std::array<uint8_t, 16>>(at + k * 16u));
        } else {
            m_vertices.insert(m_vertices.end(), m_list.begin() + at - 4u,
                              m_list.begin() + std::min(at + size, m_list.size()));
        }
        return size;
    }

    void direct(size_t at, size_t size) {
        const size_t begin = at, end = at + size;
        const size_t pixels = std::min(m_wanted, size);
        m_wanted -= pixels;
        if (pixels != 0u)
            image(at, pixels);
        at += pixels;
        bool draws = false;
        while (at + 16u <= end) {
            const uint64_t low = read<uint64_t>(at), descriptors = read<uint64_t>(at + 8u);
            const uint32_t loops = low & 0x7fffu, format = low >> 58u & 3u, count = low >> 60u ? low >> 60u : 16u;
            at += 16u;
            if (format >= 2u) {
                const size_t there = std::min(size_t{loops} * 16u, end - at);
                m_wanted = size_t{loops} * 16u - there;
                if (there != 0u)
                    image(at, there);
                at += there;
                continue;
            }
            if (loops != 0u && (low >> 46u & 1u) != 0u)
                write(0u, low >> 47u & 0x7ffu);
            for (uint32_t k = 0u; k < loops * count && at + 16u <= end; ++k, at += 16u) {
                uint32_t reg = descriptors >> (k % count * 4u) & 15u;
                if (reg == 14u)
                    reg = m_list[at + 8u];
                draws |= reg == 4u || reg == 5u || reg == 12u || reg == 13u;
                write(reg, read<uint64_t>(at));
            }
        }
        if (draws) {
            m_vertices.assign(m_list.begin() + begin + pixels, m_list.begin() + end);
            draw(kPacketDraw, begin - 4u);
        }
    }

    void write(uint32_t reg, uint64_t value) {
        if (reg >= 0x50u && reg <= 0x52u)
            m_transfer[reg - 0x50u] = value;
        // Vertices, and registers that only start something.
        if ((reg >= 2u && reg <= 5u) || (reg >= 10u && reg <= 15u) || reg == 0x3fu || reg >= 0x50u)
            return;
        m_registers.put(reg, value);
        if (reg == 6u && (value >> 61u & 7u) != 0u)
            m_palette = blockAt(value >> 37u & 0x3fffu);
    }

    void image(size_t at, size_t size) {
        const uint64_t what = hash(m_list.data() + at, size, m_transfer[1] ^ m_transfer[2]);
        const uint32_t first = m_transfer[0] >> 32u & 0x3fffu;
        for (uint32_t block = first; block < first + (size + 255u) / 256u; ++block)
            m_blocks[block] = what;
    }

    uint64_t blockAt(uint64_t block) const {
        const auto found = m_blocks.find(static_cast<uint32_t>(block));
        return found != m_blocks.end() ? found->second : 0u;
    }

    void draw(uint32_t start, size_t at) {
        Draw draw{start, {}, std::make_shared<Vu1Memory>(m_memory), m_setup, m_registers,
                  blockAt(m_registers.value[6] & 0x3fffu), m_palette, static_cast<uint32_t>(at)};
        draw.what.swap(m_vertices);
        m_vertices.clear();
        m_draws.push_back(std::move(draw));
    }

    const std::vector<uint8_t> &m_list;
    std::vector<Draw> m_draws;
    Vu1Memory m_memory;
    std::shared_ptr<const Vu1Memory> m_setup = std::make_shared<Vu1Memory>();
    Written<uint64_t, 128> m_registers;
    std::array<uint64_t, 3> m_transfer{};
    std::map<uint32_t, uint64_t> m_blocks;
    std::vector<uint8_t> m_vertices;
    uint64_t m_palette = 0u;
    size_t m_wanted = 0u;  // pixels of the image that has begun
};

// The same, or as near as a blend gets to where it starts and ends.
inline bool close(uint64_t a, uint64_t b) { return a == b; }
inline bool close(const std::array<uint8_t, 16> &a, const std::array<uint8_t, 16> &b) {
    std::array<float, 4> x, y;
    std::memcpy(x.data(), a.data(), 16u);
    std::memcpy(y.data(), b.data(), 16u);
    for (size_t k = 0u; k < 4u; ++k) {
        const bool whole = std::fpclassify(x[k]) == FP_SUBNORMAL || std::fpclassify(y[k]) == FP_SUBNORMAL;
        if (std::memcmp(&x[k], &y[k], 4u) != 0 &&
            (whole || !(std::abs(x[k] - y[k]) <= 1e-3f * std::max({1.0f, std::abs(x[k]), std::abs(y[k])}))))
            return false;
    }
    return true;
}

// What `there` lacks of all that `wanted` can depend on; nothing if both draw
// the same.
inline std::string difference(const Draw &wanted, const Draw &there) {
    std::string text;
    const auto compare = [&](const char *name, const auto &a, const auto &b, size_t end = SIZE_MAX) {
        for (size_t at = 0u; at < std::min(end, a.value.size()); ++at)
            if (a.known[at] && (!b.known[at] || !close(a.value[at], b.value[at]))) {
                char place[16];
                std::snprintf(place, sizeof(place), " %zx, ", at);
                text += name;
                text += place;
                break;
            }
    };
    if (wanted.start != there.start || wanted.what != there.what)
        text += "another draw, ";
    compare("register", wanted.registers, there.registers);
    if (wanted.start != kPacketDraw) {
        compare("input", wanted.memory->inputs, there.memory->inputs);
        compare("program", wanted.memory->program, there.memory->program);
        // The code for meshes begins at 0x64, and an object sends what is above
        // 0x40 after its setup. A rectangle needs no setup.
        if (wanted.start != kRectangleStart) {
            compare("input of the setup", wanted.setup->inputs, there.setup->inputs, 0x40u);
            compare("program of the setup", wanted.setup->program, there.setup->program, 0x64u);
        }
    } else if ((wanted.registers.value[0] & 0x10u) == 0u) {
        return text;  // without a texture
    }
    const uint32_t format = wanted.registers.value[6] >> 20u & 0x3fu;
    const bool indexed = format == 0x13u || format == 0x14u || format == 0x1bu || format == 0x24u || format == 0x2cu;
    if (wanted.texture != there.texture)
        text += "texture, ";
    if (indexed && wanted.palette != there.palette)
        text += "palette, ";
    return text;
}

} // namespace dq8::test
