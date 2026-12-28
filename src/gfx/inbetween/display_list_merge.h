// The newer of two display lists, with what only the older one drew put back in.
//
// An object that leaves the screen is missing from the newer list, but was in
// sight when the older one was drawn, so a picture in between has to show it.
// What a list draws relies on all that came before it: programs and inputs in
// VU1 memory, GS registers, textures. What is put back finds them as the older
// list had them, and what follows finds them as the newer list left them.
#pragma once

#include "gfx/inbetween/display_list.h"

#include <array>
#include <cstdint>
#include <vector>

namespace dq8::gfx {

class DisplayListMerge {
public:
    static constexpr uint32_t kNone = UINT32_MAX;

    // Bytes of a list, and where they are now.
    struct Stretch {
        uint32_t at, begin, size;
    };

    // Which run is which.
    struct Pairing {
        std::vector<uint32_t> partner;  // for each run of `to` that of `from`, in the same order
        std::vector<uint8_t> blended;   // for each run of `to`: a blend goes from all its partner had
        std::vector<uint8_t> gone;      // for each run of `from`: `to` draws nothing for it

        // Calls `visit` with what lies between two runs that have partners:
        // [first, last) of `from` and [begin, end) of `to`.
        template <class Visit>
        void eachGap(Visit &&visit) const {
            const uint32_t runs = static_cast<uint32_t>(partner.size()), before = static_cast<uint32_t>(gone.size());
            uint32_t first = 0u, begin = 0u;
            for (uint32_t run = 0u; run <= runs; ++run) {
                if (run < runs && partner[run] == kNone)
                    continue;
                const uint32_t last = run < runs ? partner[run] : before;
                visit(first, last, begin, run);
                first = last + 1u;
                begin = run + 1u;
            }
        }
    };

    void build(const DisplayList &from, const DisplayList &to, const Pairing &pairing);

    std::vector<uint8_t> &bytes() { return m_bytes; }
    const std::vector<Stretch> &newer() const { return m_newer; }  // `to`, all of it and in order
    const std::vector<Stretch> &again() const { return m_again; }  // inputs of `to`, a second time
    const std::vector<Stretch> &older() const { return m_older; }  // what `from` gave

private:
    struct Place {
        uint32_t run = kNone, offset = 0u;
    };
    struct Upload {
        uint32_t run;          // that brings the pixels
        uint32_t first, last;  // blocks of GS memory
    };
    // What the hardware holds after some runs of a list, as places in the list.
    struct Side {
        const DisplayList *list = nullptr;
        std::array<Place, 1024u> inputs;    // VU1 memory, by 16 bytes
        std::array<Place, 2048u> program;   // by instruction
        std::array<Place, 128u> registers;  // of the GS
        std::vector<Upload> uploads;
        uint32_t cycle, setup, block;

        void start(const DisplayList &of);
        void take(uint32_t run);
    };

    bool draws(const DisplayList &list, uint32_t run) const;
    bool same(uint32_t fromRun, uint32_t toRun) const;
    void keep(uint32_t first, uint32_t last, uint32_t next, bool mixed);
    bool fits(uint32_t first, uint32_t last, uint32_t next, bool mixed);
    bool sameTexture(uint32_t block) const;
    bool differs(const Side &wanted, const Side &there, const Place &a, const Place &b, uint32_t size) const;
    void bring(const Side &wanted, const Side &there);
    void copy(const DisplayList &list, uint32_t begin, uint32_t size);
    void word(uint32_t value);

    const Pairing *m_pairing = nullptr;
    Side m_from, m_to;
    uint32_t m_copied = 0u;  // so much of `to`
    std::vector<uint8_t> m_bytes;
    std::vector<Stretch> m_newer, m_again, m_older;
    std::vector<uint64_t> m_textures;
};

} // namespace dq8::gfx
