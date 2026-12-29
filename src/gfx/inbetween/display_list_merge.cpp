#include "gfx/inbetween/display_list_merge.h"

#include "gfx/inbetween/gif_packet.h"

#include <algorithm>

namespace dq8::gfx {

namespace {

// Where DQ8 starts its microcode. An object's setup works out what its meshes
// need, and a rectangle needs none of that.
constexpr uint32_t kSetup = 0x000u, kMeshes = 0x064u, kRectangle = 0x12cu;
// The setup reads no inputs from here on. Meshes and rectangles read theirs
// when they are drawn.
constexpr size_t kSetupInputs = 0x043u;

// GS registers that stay as they were written. The others are part of a
// vertex or start something. A tag can bring PRIM too, but what draws always
// brings its own.
constexpr bool lasts(uint32_t reg) {
    return reg <= kRgbaq || (reg >= kTex0 && reg <= kClampOther) ||
           (reg >= kTex1 && reg < kBitbltbuf && reg != kTexflush);
}

} // namespace

void DisplayListMerge::Side::start(const DisplayList &of) {
    list = &of;
    inputs.fill({});
    program.fill({});
    registers.fill({});
    uploads.clear();
    cycle = 0u;
    setup = kNone;
    block = 0u;
}

void DisplayListMerge::Side::take(uint32_t run) {
    list->visit(run, [&](uint32_t code, const DisplayList::Item *item) {
        const uint32_t command = code >> 24u, address = code & 0xffffu;
        if (command == kVifStcycl) {
            cycle = address;
        } else if (command == kVifMscal && address == kSetup) {
            setup = run;
        } else if (item && item->inputs()) {
            for (uint32_t k = 0u; k < item->vectors(); ++k)
                inputs[(address + k) % inputs.size()] = {run, item->offset + k * 16u};
        } else if (item && command == kVifMpg) {
            for (uint32_t k = 0u; k < item->vectors(); ++k)
                program[(address + k) % program.size()] = {run, item->offset + k * 8u};
        } else if (item && item->packet()) {
            const uint8_t *data = list->data(*item);
            if (item->carried != 0u && !uploads.empty() && uploads.back().run == kNone)
                uploads.back().run = run;
            readPackets(
                data, item->carried, item->size,
                [&](uint32_t reg, uint32_t at) {
                    if (lasts(reg))
                        registers[reg] = {run, item->offset + at};
                    else if (reg == kBitbltbuf)
                        block = load<uint32_t>(data + at + 4u) & 0x3fffu;
                },
                [&](const GifTag &tag, uint32_t here) {
                    if (tag.image() && tag.bytes != 0u)
                        uploads.push_back({here != 0u ? run : kNone, block, block + (tag.bytes + 255u) / 256u});
                });
        }
    });
}

void DisplayListMerge::build(const DisplayList &from, const DisplayList &to, const Pairing &pairing) {
    m_pairing = &pairing;
    m_bytes.clear();
    m_newer.clear();
    m_again.clear();
    m_older.clear();
    m_copied = 0u;

    // Most frames send all that the one before them did.
    const uint32_t before = static_cast<uint32_t>(from.runs().size());
    const auto mesh = [&](uint32_t run) { return pairing.gone[run] && from.items()[from.runs()[run].first].mesh(); };
    bool any = false;
    for (uint32_t run = 0u; run < before && !any; ++run)
        any = mesh(run);
    if (any) {
        m_from.start(from);
        m_to.start(to);
        uint32_t taken = 0u;
        pairing.eachGap([&](uint32_t first, uint32_t last, uint32_t next, uint32_t end) {
            while (first < last) {
                uint32_t stop = first;
                bool meshes = false;
                for (; stop < last && pairing.gone[stop]; ++stop)
                    meshes |= mesh(stop);
                if (meshes) {
                    for (; taken < next; ++taken)
                        m_to.take(taken);
                    // Lights or programs alone are there for what comes later.
                    uint32_t fresh = next;
                    while (fresh < end && !draws(to, fresh))
                        ++fresh;
                    keep(first, stop, next, fresh < end);
                    first = stop;
                }
                for (stop = std::min(stop + 1u, last); first < stop; ++first)
                    m_from.take(first);
            }
            if (last < before)
                m_from.take(last);
        });
    }
    const uint32_t size = static_cast<uint32_t>(to.bytes().size());
    m_newer.push_back({static_cast<uint32_t>(m_bytes.size()), m_copied, size - m_copied});
    copy(to, m_copied, size - m_copied);
}

bool DisplayListMerge::same(uint32_t fromRun, uint32_t toRun) const {
    return m_pairing->partner[toRun] == fromRun && m_pairing->blended[toRun];
}

bool DisplayListMerge::draws(const DisplayList &list, uint32_t run) const {
    bool found = false;
    list.visit(run, [&](uint32_t code, const DisplayList::Item *item) {
        const uint32_t command = code >> 24u;
        found |= command == kVifMscnt || (command == kVifMscal && (code & 0xffffu) == kRectangle);
        if (item && item->packet())
            readPackets(
                list.data(*item), item->carried, item->size,
                [&](uint32_t reg, uint32_t) { found |= isPosition(reg); }, [](const GifTag &, uint32_t) {});
    });
    return found;
}

// Runs [first, last) of the older list are gone; run `next` of the newer one is
// what comes in their place. `mixed`: something new is drawn there.
void DisplayListMerge::keep(uint32_t first, uint32_t last, uint32_t next, bool mixed) {
    const DisplayList &from = *m_from.list, &to = *m_to.list;
    // The end may only have been there for what came after it.
    uint32_t stop = last;
    while (stop > first && !draws(from, stop - 1u))
        --stop;
    if (stop > first && fits(first, stop, next, mixed)) {
        const uint32_t here = next < to.runs().size() ? to.runs()[next].begin
                                                      : (next > 0u ? to.end(next - 1u) : 0u);
        m_newer.push_back({static_cast<uint32_t>(m_bytes.size()), m_copied, here - m_copied});
        copy(to, m_copied, here - m_copied);
        m_copied = here;

        bring(m_from, m_to);
        const uint32_t begin = from.runs()[first].begin, size = from.end(stop - 1u) - begin;
        m_older.push_back({static_cast<uint32_t>(m_bytes.size()), begin, size});
        copy(from, begin, size);
        for (; first < stop; ++first)
            m_from.take(first);
        bring(m_to, m_from);
    }
    for (; first < last; ++first)
        m_from.take(first);
}

// Whether runs [first, last) of the older list draw the same in front of run
// `next` of the newer one, and leave nothing behind that cannot be put right.
bool DisplayListMerge::fits(uint32_t first, uint32_t last, uint32_t next, bool mixed) {
    const DisplayList &from = *m_from.list, &to = *m_to.list;
    const uint32_t runs = static_cast<uint32_t>(to.runs().size());
    bool good = next == runs || !to.runs()[next].within;
    bool started = false, borrows = false, setup = false, flat = false;
    m_blocks.clear();
    const auto drawsInto = [&](uint64_t frame) { m_blocks.push_back(static_cast<uint32_t>(frame & 0x1ffu) * 32u); };
    for (const uint32_t reg : {kFrame, kFrameOther})
        if (m_from.registers[reg].run != kNone)
            drawsInto(load<uint64_t>(from.bytes().data() + m_from.registers[reg].offset));
    for (uint32_t run = first; run < last && good; ++run) {
        from.visit(run, [&](uint32_t code, const DisplayList::Item *item) {
            const uint32_t command = code >> 24u, address = code & 0xffffu;
            switch (command) {
            case kVifNop:
            case kVifStcycl:
            case kVifOffset:
            case kVifBase:
            case kVifFlushe:
            case kVifFlush:
            case kVifFlusha:
            case kVifMpg:
                return;
            case kVifMscal:
                good &= address == kSetup || address == kMeshes || address == kRectangle;
                borrows |= !setup && address == kMeshes;
                setup |= address == kSetup;
                flat |= address == kRectangle;
                started = true;
                return;
            case kVifMscnt:
                good &= started;
                return;
            case kVifDirect:
            case kVifDirectHl:
                readPackets(
                    from.data(*item), item->carried, item->size,
                    [&](uint32_t reg, uint32_t at) {
                        // A character is drawn on a copy of what is behind it.
                        good &= reg < kTrxdir || (reg == kTrxdir && (from.data(*item)[at] & 3u) == kWithinMemory);
                        flat |= isPosition(reg);
                        const uint64_t value = load<uint64_t>(from.data(*item) + at);
                        if (reg == kTex0 || reg == kTex0Other)
                            for (const uint32_t place : {0u, 37u})  // the texture, its palette
                                m_blocks.push_back(static_cast<uint32_t>(value >> place & 0x3fffu));
                        else if (reg == kFrame || reg == kFrameOther)
                            drawsInto(value);
                    },
                    [&](const GifTag &, uint32_t) { good = false; });
                return;
            default:
                good &= item != nullptr && (item->mesh() || item->inputs());
            }
        });
    }
    // Beside something new, only an object of its own is sure to be no older
    // version of that.
    if (!good || (mixed && (flat || borrows)))
        return false;

    // A part of an object goes with the setup before it, and with what that
    // had worked into its results.
    if (borrows) {
        if (m_from.setup == kNone || m_to.setup == kNone || m_pairing->partner[m_to.setup] != m_from.setup)
            return false;
        for (size_t at = 0u; at < kSetupInputs; ++at)
            if (m_from.inputs[at].run <= m_from.setup &&
                differs(m_from, m_to, m_from.inputs[at], m_to.inputs[at], 16u))
                return false;
    }
    // Its textures have to be there. A layer lies where textures were, so it
    // must not be drawn over newer ones either.
    if (!std::all_of(m_blocks.begin(), m_blocks.end(), [&](uint32_t block) { return sameTexture(block); }))
        return false;

    // What comes next must not count on the last start.
    for (uint32_t run = next; run < runs; ++run) {
        uint32_t start = kNone;
        to.visit(run, [&](uint32_t code, const DisplayList::Item *) {
            const uint32_t command = code >> 24u;
            if (start == kNone && (command == kVifMscnt || (command == kVifMscal && (code & 0xffffu) != kRectangle)))
                start = code;
        });
        if (start != kNone)
            return start >> 24u == kVifMscal && (!setup || (start & 0xffffu) == kSetup);
    }
    return true;
}

// Whether a texture that begins at `block` is the same on both sides. Textures
// come in sets that all go to the same place, one after the other.
bool DisplayListMerge::sameTexture(uint32_t block) const {
    const auto covers = [&](const Upload &upload) { return upload.first <= block && block < upload.last; };
    auto a = m_from.uploads.rbegin();
    auto b = m_to.uploads.rbegin();
    for (; a != m_from.uploads.rend() && b != m_to.uploads.rend(); ++a, ++b) {
        if (a->run == kNone || b->run == kNone || !same(a->run, b->run) || a->first != b->first)
            break;
        if (covers(*a))
            return true;
    }
    // Drawn, or there for good.
    return std::none_of(a, m_from.uploads.rend(), covers) && std::none_of(b, m_to.uploads.rend(), covers);
}

// Whether `wanted` has something at `a` that is not at `b` as well. Partners
// are the same thing, only at different moments.
bool DisplayListMerge::differs(const Side &wanted, const Side &there, const Place &a, const Place &b,
                               uint32_t size) const {
    if (a.run == kNone)
        return false;
    if (b.run == kNone)
        return true;
    const bool forward = &wanted == &m_to;
    if (same(forward ? b.run : a.run, forward ? a.run : b.run))
        return false;
    return std::memcmp(wanted.list->bytes().data() + a.offset, there.list->bytes().data() + b.offset, size) != 0;
}

// Sends what the hardware holds on one side, wherever it is not the same.
void DisplayListMerge::bring(const Side &wanted, const Side &there) {
    uint32_t cycle = there.cycle;
    const auto send = [&](const auto &places, const auto &others, uint32_t size, uint32_t command) {
        const uint32_t count = static_cast<uint32_t>(places.size());
        const auto wants = [&](uint32_t at) { return differs(wanted, there, places[at], others[at], size); };
        for (uint32_t at = 0u; at < count; ++at) {
            if (!wants(at))
                continue;
            uint32_t length = 1u;
            while (length < 256u && at + length < count &&
                   places[at + length].offset == places[at].offset + length * size && wants(at + length))
                ++length;
            if (command == kVifUnpackV4_32 && cycle != 0x101u)
                word(kVifStcycl << 24u | (cycle = 0x101u));
            word(command << 24u | (length & 0xffu) << 16u | at);
            if (&wanted == &m_to && command == kVifUnpackV4_32)
                m_again.push_back({static_cast<uint32_t>(m_bytes.size()), places[at].offset, length * size});
            copy(*wanted.list, places[at].offset, length * size);
            at += length - 1u;
        }
    };
    send(wanted.inputs, there.inputs, 16u, kVifUnpackV4_32);
    send(wanted.program, there.program, 8u, kVifMpg);
    if (cycle != wanted.cycle && wanted.cycle != 0u)
        word(kVifStcycl << 24u | wanted.cycle);

    std::array<uint32_t, 128u> registers;
    uint32_t count = 0u;
    for (uint32_t reg = 0u; reg < registers.size(); ++reg)
        if (differs(wanted, there, wanted.registers[reg], there.registers[reg], 8u))
            registers[count++] = reg;
    if (count == 0u)
        return;
    word(kVifDirect << 24u | (count + 1u));
    for (const uint32_t value : {count | 0x8000u, 1u << 28u, kAddressData, 0u})
        word(value);
    for (uint32_t i = 0u; i < count; ++i) {
        copy(*wanted.list, wanted.registers[registers[i]].offset, 8u);
        word(registers[i]);
        word(0u);
    }
}

void DisplayListMerge::copy(const DisplayList &list, uint32_t begin, uint32_t size) {
    const auto first = list.bytes().begin() + begin;
    m_bytes.insert(m_bytes.end(), first, first + size);
}

void DisplayListMerge::word(uint32_t value) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
    m_bytes.insert(m_bytes.end(), bytes, bytes + sizeof(value));
}

} // namespace dq8::gfx
