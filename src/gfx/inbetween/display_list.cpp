#include "gfx/inbetween/display_list.h"

#include "gfx/inbetween/gif_packet.h"

#include <algorithm>

namespace dq8::gfx {

namespace {

// The bytes an UNPACK reads. With fill cycles (WL > CL) that is fewer vectors
// than it writes.
uint32_t unpackBytes(uint32_t command, uint32_t vectors, uint32_t cycle) {
    const uint32_t components = ((command >> 2u) & 3u) + 1u, width = command & 3u;
    const uint32_t bits = width == 3u ? 16u : (32u >> width) * components;
    const uint32_t cl = (cycle & 0xffu) != 0u ? cycle & 0xffu : 1u;
    const uint32_t wl = ((cycle >> 8u) & 0xffu) != 0u ? (cycle >> 8u) & 0xffu : 1u;
    if (cl < wl) {
        const uint32_t rest = vectors % wl;
        vectors = vectors / wl * cl + (rest < cl ? rest : cl);
    }
    return (vectors * ((bits + 7u) / 8u) + 3u) & ~3u;
}

// How many pixels an image that begins with `data` still wants after it. Only
// images go on in the next DIRECT: DQ8 sends other packets that want more than
// there is, and the runtime begins those anew as well.
uint32_t restOfImage(const uint8_t *data, uint32_t size) {
    if (size < 16u)
        return 0u;
    const GifTag tag(data);
    return tag.image() && tag.bytes > size - 16u ? tag.bytes - (size - 16u) : 0u;
}

} // namespace

DisplayList::DisplayList(std::shared_ptr<const DmaChain> chain) : m_chain(std::move(chain)) {
    const std::vector<uint8_t> &bytes = m_chain->data;
    const std::vector<DmaChain::Piece> &pieces = m_chain->pieces;
    const uint32_t size = static_cast<uint32_t>(bytes.size());
    // About one item and one run for so many bytes in a field scene.
    m_items.reserve(size / 256u);
    m_runs.reserve(pieces.size() / 2u + 1u);

    size_t piece = 0u, runPiece = SIZE_MAX;
    uint32_t cycle = 0u, position = 0u, rest = 0u;
    uint32_t loose = 0u;  // from here on nothing belongs to the last run yet
    const auto toPieceOf = [&](uint32_t offset) {
        while (piece + 1u < pieces.size() && pieces[piece + 1u].offset <= offset)
            ++piece;
    };
    while (position + 4u <= size) {
        const uint32_t code = load<uint32_t>(bytes.data() + position) & 0x7fffffffu;
        const uint32_t command = code >> 24u;
        toPieceOf(position);
        const uint32_t begin = piece < pieces.size() ? pieces[piece].offset : position;
        position += 4u;

        Item item{code, position, 0u, 0u, 0u};
        if (command >= kVifUnpack)
            item.size = unpackBytes(command, item.vectors(), cycle);
        else if (command == kVifDirect || command == kVifDirectHl)
            item.size = (item.immediate() != 0u ? item.immediate() : 65536u) * 16u;
        else if (command == kVifMpg)
            item.size = item.vectors() * 8u;
        else if (command == kVifStrow || command == kVifStcol)
            item.size = 16u;
        else if (command == kVifStmask)
            item.size = 4u;
        else if (command == kVifStcycl)
            cycle = code & 0xffffu;
        else if (command == kVifMscal || command == kVifMscnt)
            loose = position;
        if (item.size == 0u) {
            m_end = position;
            continue;
        }
        if (item.size > size - position)
            break;

        toPieceOf(position);
        item.source = piece < pieces.size() ? pieces[piece].source + (position - pieces[piece].offset) : position;
        if (piece != runPiece) {
            runPiece = piece;
            m_runs.push_back({static_cast<uint32_t>(m_items.size()), 0u, 2166136261u, std::max(begin, loose),
                              rest != 0u});
        }
        if (command == kVifDirect || command == kVifDirectHl) {
            item.carried = std::min(rest, item.size);
            rest = item.carried == item.size
                       ? rest - item.carried
                       : restOfImage(bytes.data() + position + item.carried, item.size - item.carried);
        }
        Run &run = m_runs.back();
        ++run.count;
        run.shape = (run.shape ^ code) * 16777619u;
        run.shape ^= run.shape >> 15u;
        m_items.push_back(item);
        position += item.size;
        m_end = loose = position;
    }
}

} // namespace dq8::gfx
