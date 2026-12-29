#include "gfx/inbetween/display_list_blend.h"

#include "gfx/inbetween/gif_packet.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace dq8::gfx {

namespace {

// Runs are lined up like two versions of a text: leaving one out costs 1, so
// anything recognisable is worth pairing.
constexpr float kRefused = 1e9f;
constexpr float kChanged = 0.25f;      // the same kind of data, somewhere unknown
constexpr float kOtherMesh = 0.9f;
constexpr float kOtherObject = 0.6f;   // what follows it is another mesh
// Neighbours of a kind may be this close. Taking one for the next as a row of
// them passes by has to cost more than leaving one out at each end.
constexpr float kNeighbour = 15.0f;
// A mesh that never moves has nothing to blend.
constexpr float kFixedLeftOut = 0.1f;
constexpr size_t kMostCells = size_t{1} << 22u;

// Further than this in one frame is another object. A person in DQ8 is about
// 15 units tall and runs 7 a frame.
constexpr float kFarthestInWorld = 200.0f;
constexpr float kFarthestOnScreen = 128.0f;  // GS pixels
// Cameras turn about 2 degrees and move 4 units a frame, and a cut can be as
// little as 21 degrees and 34 units. One that gets there by itself is faster
// each time, a cut comes out of nowhere.
constexpr float kLargestTurn = 30.0f;
constexpr float kSuddenTurn = 10.0f;
constexpr float kSuddenTravel = 15.0f;
constexpr float kSudden = 3.0f;
// So does an object put elsewhere: scenery that passes by at 31 units a frame
// goes back 186 to start over. A dash in battle makes up to 40.
constexpr float kSuddenMove = 25.0f;
// Whatever went further than this is not taken to do so again.
constexpr float kFarthestAlone = 50.0f;
// Two pieces of one figure are at most this far apart.
constexpr float kSameFigure = 15.0f;
// A texture coordinate that moves further has changed picture, not scrolled.
constexpr int kFarthestTexel = 8 * 16;
constexpr float kFarthestTexture = 0.06f;
// Water phases wrap around.
constexpr float kLargestPhase = 3.0f;

// Where DQ8's microcode wants its inputs, by address and length in VU1 memory.
constexpr uint32_t kLights = 0x01eu;
enum class VuBlock : uint8_t {
    Other,
    Floats,     // projection, lights and fog, colours, opacity
    Bones,      // a matrix each
    View,       // four rows and the eye
    Model,      // three axes and a position
    Phase,      // texture scroll and waves
    Rectangle,  // of an object layer: only its corners
};

VuBlock vuBlock(const DisplayList::Item &item) {
    const uint32_t address = item.immediate() & 0x3ffu, vectors = item.vectors();
    if (!item.inputs())
        return VuBlock::Other;
    switch (address) {
    case 0x000u: return vectors == 20u ? VuBlock::Floats : VuBlock::Other;
    case 0x018u: return vectors == 5u ? VuBlock::View : VuBlock::Other;
    case kLights: return vectors == 22u || vectors == 5u ? VuBlock::Floats : VuBlock::Other;
    case 0x02au: return vectors == 1u ? VuBlock::Floats : VuBlock::Other;
    case 0x03cu: return vectors == 4u ? VuBlock::Model : VuBlock::Other;
    // How many lights shine on an object, and its opacity. That of an effect.
    case 0x051u:
    case 0x052u: return vectors == 1u ? VuBlock::Floats : VuBlock::Other;
    case 0x08cu: return vectors == 5u ? VuBlock::Rectangle : VuBlock::Other;
    case 0x384u: return vectors == 1u ? VuBlock::Phase : VuBlock::Other;
    case 0x385u: return vectors == 2u ? VuBlock::Phase : VuBlock::Other;
    default:
        // Palettes end where the phases begin.
        return address + vectors == 0x384u && vectors % 4u == 0u ? VuBlock::Bones : VuBlock::Other;
    }
}

float asFloat(uint32_t word) { return std::bit_cast<float>(word); }

// Not an integer, a GIF tag or a denormal in a float's place.
bool plausible(uint32_t word) {
    const uint32_t exponent = (word >> 23u) & 0xffu;
    return (word << 1u) == 0u || (exponent > 60u && exponent < 190u);
}

float dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Three orthonormal rows: a camera, mirrored or not.
bool rigid(const float *rows) {
    constexpr float kTolerance = 0.01f;
    for (int i = 0; i < 3; ++i) {
        if (std::abs(dot(rows + i * 4, rows + i * 4) - 1.0f) > kTolerance ||
            std::abs(dot(rows + i * 4, rows + (i + 1) % 3 * 4)) > kTolerance)
            return false;
    }
    return true;
}

// The point a row-vector view matrix puts at the origin.
std::array<float, 3> eyeOf(const float *rows) {
    return {-dot(rows + 12, rows), -dot(rows + 12, rows + 4), -dot(rows + 12, rows + 8)};
}

float distance(const float *a, const float *b) {
    return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
}

float lengthOf(const std::array<float, 3> &step) {
    return std::abs(step[0]) + std::abs(step[1]) + std::abs(step[2]);
}

float mix(float a, float b, float t) { return a * (1.0f - t) + b * t; }

// Where `piece` is once what it sticks to has gone from `a` to `b`. All are
// three axes and a position.
std::array<float, 16> carriedAlong(const std::array<float, 16> &piece, const std::array<float, 16> &a,
                                   const std::array<float, 16> &b) {
    const auto cross = [&a](size_t i, size_t k) {
        const float *x = &a[i], *y = &a[k];
        return std::array<float, 3>{x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
    };
    const std::array<std::array<float, 3>, 3> across{cross(4u, 8u), cross(8u, 0u), cross(0u, 4u)};
    const float volume = dot(&a[0], across[0].data());
    // As much of each axis of `b` as the vector had of that of `a`.
    const auto turned = [&](const float *vector) {
        std::array<float, 3> result{};
        for (size_t axis = 0u; axis < 3u; ++axis) {
            const float much = dot(vector, across[axis].data()) / volume;
            for (size_t k = 0u; k < 3u; ++k)
                result[k] += much * b[axis * 4u + k];
        }
        return result;
    };
    std::array<float, 16> moved = piece;
    for (size_t axis = 0u; axis < 12u; axis += 4u) {
        const std::array<float, 3> now = turned(&piece[axis]);
        std::copy(now.begin(), now.end(), &moved[axis]);
    }
    const std::array<float, 3> beside{piece[12] - a[12], piece[13] - a[13], piece[14] - a[14]};
    const std::array<float, 3> now = turned(beside.data());
    for (size_t k = 0u; k < 3u; ++k)
        moved[12u + k] = b[12u + k] + now[k];
    return moved;
}

uint64_t hashOf(const uint8_t *data, uint32_t size, uint64_t hash) {
    uint32_t at = 0u;
    for (; at + 8u <= size; at += 8u) {
        hash = (hash ^ load<uint64_t>(data + at)) * 0xff51afd7ed558ccdull;
        hash ^= hash >> 32u;
    }
    if (at < size)
        hash = (hash ^ load<uint32_t>(data + at)) * 0xc4ceb9fe1a85ec53ull;
    return hash;
}

constexpr uint64_t kHashSeed = 0x9e3779b97f4a7c15ull;

// A rectangle the game cuts into sprites 32 pixels wide, and one for the rest.
// It wipes the surroundings of a character like that, so the number of them
// changes with the character's pose.
struct Strips {
    static constexpr int kWidth = 32 * 16;

    uint64_t kind = 0u;    // what else is in the packet; none: this is no such thing
    uint32_t first = 16u;  // where the corners begin
    uint32_t sprites = 0u;
    int left = 0, top = 0, right = 0, bottom = 0;

    Strips(const uint8_t *data, uint32_t size) {
        const GifTag tag(data);
        if (tag.format != 0u || tag.registers != 1u || tag.descriptor(0u) != kAddressData || tag.bytes + 16u != size)
            return;
        while (first < size && data[first + 8u] != kXyz2)
            first += 16u;
        const auto x = [&](uint32_t at) { return int{load<uint16_t>(data + at)}; };
        const auto y = [&](uint32_t at) { return int{load<uint16_t>(data + at + 2u)}; };
        uint32_t at = first;
        for (; at + 32u <= size && data[at + 8u] == kXyz2 && data[at + 24u] == kXyz2; at += 32u, ++sprites) {
            if (sprites == 0u)
                left = x(at), top = y(at), bottom = y(at + 16u);
            else if (x(at) != right || right != left + int(sprites) * kWidth || y(at) != top || y(at + 16u) != bottom)
                return;
            right = x(at + 16u);
            if (load<uint64_t>(data + at) >> 32u != load<uint64_t>(data + first) >> 32u ||
                load<uint64_t>(data + at + 16u) >> 32u != load<uint64_t>(data + first) >> 32u)
                return;
        }
        if (sprites == 0u || (at < size && data[at + 8u] == kXyz2))
            return;
        const uint64_t depth = load<uint64_t>(data + first) >> 32u;
        kind = hashOf(data + at, size - at, hashOf(data + 16u, first - 16u, kHashSeed ^ depth)) | 1u;
    }

    // Corner `index` when the rectangle is cut into `count`: sprites that are
    // too many have no width, and the last takes what is left.
    uint32_t corner(uint32_t index, uint32_t count) const {
        const int edge = left + int(index / 2u + index % 2u) * kWidth;
        const int x = index + 1u == count * 2u ? right : std::min(edge, right);
        return uint32_t(x) | uint32_t(index % 2u == 0u ? top : bottom) << 16u;
    }
};

} // namespace

void DisplayListBlend::Values::clear() {
    floats.clear();
    pairs.clear();
    bytes.clear();
    depths.clear();
    views.clear();
    models.clear();
}

size_t DisplayListBlend::Values::size() const {
    return floats.size() + pairs.size() + bytes.size() + depths.size() + views.size() + models.size();
}

bool DisplayListBlend::still() const { return m_found.size() == 0u; }

// ---------------------------------------------------------------------------
// Which run is which
// ---------------------------------------------------------------------------

// An object is a model matrix and all that comes up to its last mesh. Some are
// drawn into a layer: a part of that is wiped, the objects follow, and in the
// end it is copied to the picture.
void DisplayListBlend::findObjects(const DisplayList &list, Objects &objects) {
    constexpr uint32_t kNone = DisplayListMerge::kNone;
    const auto &runs = list.runs();
    auto &[models, layers] = objects;
    models.assign(runs.size(), kNone);
    layers.assign(runs.size(), kNone);
    uint32_t model = kNone, wipe = kNone, next = 0u;
    for (uint32_t run = 0u; run < runs.size(); ++run) {
        const DisplayList::Item &item = list.items()[runs[run].first];
        const VuBlock block = vuBlock(item);
        if (block == VuBlock::Model) {
            // Nothing is drawn between a wipe and the first object.
            uint32_t before = run;
            while (before > next && placeOf(list, runs[before - 1u]).space == Place::Space::None)
                --before;
            if (before > next && stripsIn(list, runs[before - 1u]) != 0u)
                wipe = before - 1u;
            else if (wipe != kNone && layers[wipe] != kNone)
                wipe = kNone;  // it has been copied
            model = next = run;
        } else if (item.mesh()) {
            for (; next <= run; ++next)
                models[next] = model;
        } else if (block == VuBlock::Rectangle && wipe != kNone && next > wipe + 1u && models[next - 1u] != kNone) {
            for (uint32_t part = run + 1u; part-- > wipe && layers[part] == kNone;)
                layers[part] = wipe;
        }
    }
}

// How far an object can have gone in this frame, from what it did in the last.
float DisplayListBlend::reach(uint32_t fromItem) const {
    return std::min(kFarthestInWorld, std::max(kSuddenMove, lengthOf(m_movedBefore[fromItem]) * kSudden));
}

// Many objects share a mesh or a material, so what a run brings does not tell
// whose it is.
bool DisplayListBlend::sameModel(const DisplayList &from, const DisplayList &to, uint32_t fromModel,
                                 uint32_t toModel) const {
    if (fromModel == DisplayListMerge::kNone || toModel == DisplayListMerge::kNone)
        return fromModel == toModel;
    const uint32_t x = from.runs()[fromModel].first, y = to.runs()[toModel].first;
    return distance(load<Point>(from.data(from.items()[x]) + 48).data(),
                    load<Point>(to.data(to.items()[y]) + 48).data()) <= reach(x);
}

DisplayListBlend::Slot &DisplayListBlend::slot(uint32_t source) {
    const size_t mask = m_slots.size() - 1u;
    size_t at = (source * 2654435761u >> 8u) & mask;
    while (m_slots[at].inFrom + m_slots[at].inTo != 0u && m_slots[at].source != source)
        at = (at + 1u) & mask;
    m_slots[at].source = source;
    return m_slots[at];
}

// The setup of a mesh goes with that mesh. Programs and lights that come in
// between are only there for the first object that needs them, which may be
// another one in each list.
void DisplayListBlend::anchorSetup(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun) {
    fromRun = m_from.models[fromRun];
    toRun = m_to.models[toRun];
    if (!from.runs()[fromRun].alike(to.runs()[toRun]))
        return;
    auto place = m_anchors.end();
    while (place != m_anchors.begin() && std::prev(place)->to >= toRun) {
        --place;
        if (place->to == toRun || place->from <= fromRun)
            place = m_anchors.erase(place);
    }
    m_anchors.insert(place, {fromRun, toRun});
}

// Runs whose address occurs once in each list, in the order both agree on.
// Everything else is somewhere between two of them.
void DisplayListBlend::findAnchors(const DisplayList &from, const DisplayList &to) {
    const auto &a = from.runs(), &b = to.runs();
    m_slots.assign(std::bit_ceil((a.size() + b.size() + 1u) * 2u), {});
    for (uint32_t run = 0u; run < a.size(); ++run) {
        Slot &found = slot(from.source(a[run]));
        ++found.inFrom;
        found.from = run;
    }
    for (uint32_t run = 0u; run < b.size(); ++run) {
        Slot &found = slot(to.source(b[run]));
        ++found.inTo;
        found.to = run;
    }
    const auto kind = [](const Slot &found, const DisplayList &list, const DisplayList::Run &run) {
        if (found.inFrom == 0u || found.inTo == 0u)
            return Fixed::No;
        const bool once = found.inFrom == 1u && found.inTo == 1u && list.items()[run.first].mesh();
        return once ? Fixed::MeshDrawnOnce : Fixed::Yes;
    };
    m_fixedFrom.resize(a.size());
    for (uint32_t run = 0u; run < a.size(); ++run)
        m_fixedFrom[run] = kind(slot(from.source(a[run])), from, a[run]);

    m_fixedTo.resize(b.size());
    m_anchors.clear();
    uint32_t object = DisplayListMerge::kNone;
    for (uint32_t run = 0u; run < b.size(); ++run) {
        const Slot &found = slot(to.source(b[run]));
        m_fixedTo[run] = kind(found, to, b[run]);
        if (found.inFrom == 1u && found.inTo == 1u && a[found.from].alike(b[run]) &&
            sameObject(from, to, found.from, run)) {
            if (m_fixedTo[run] == Fixed::MeshDrawnOnce && m_to.models[run] != object) {
                object = m_to.models[run];
                anchorSetup(from, to, found.from, run);
            }
            m_anchors.push_back({found.from, run});
        }
    }

    // The longest increasing subsequence by `from`: m_tails[n] ends the best
    // one of length n + 1, m_chain links each member to the one before it.
    m_tails.clear();
    m_chain.resize(m_anchors.size());
    for (uint32_t i = 0u; i < m_anchors.size(); ++i) {
        const auto before = [&](uint32_t tail, uint32_t value) { return m_anchors[tail].from < value; };
        const auto at = m_tails.empty() || before(m_tails.back(), m_anchors[i].from)
                            ? m_tails.end()
                            : std::lower_bound(m_tails.begin(), m_tails.end(), m_anchors[i].from, before);
        m_chain[i] = at == m_tails.begin() ? 0u : *(at - 1);
        if (at == m_tails.end())
            m_tails.push_back(i);
        else
            *at = i;
    }
    if (m_tails.size() == m_anchors.size())
        return;
    uint32_t last = m_tails.empty() ? 0u : m_tails.back();
    for (size_t place = m_tails.size(); place-- > 0u; last = m_chain[last])
        m_tails[place] = last;
    for (size_t place = 0u; place < m_tails.size(); ++place)
        m_anchors[place] = m_anchors[m_tails[place]];
    m_anchors.resize(m_tails.size());
}

void DisplayListBlend::build(const DisplayList &from, const DisplayList &to) {
    constexpr uint32_t kNone = DisplayListMerge::kNone;
    m_found.clear();
    m_pairing.partner.assign(to.runs().size(), kNone);
    m_pairing.blended.assign(to.runs().size(), 1u);
    m_pairing.gone.assign(from.runs().size(), 1u);
    m_layers.assign(to.runs().size(), kNone);
    const bool goesOn = from.chain() == m_last;
    const Stats before = goesOn ? m_stats : Stats{};
    m_stats = {};
    m_movedBefore.swap(m_moved);
    if (!goesOn)
        m_movedBefore.assign(from.items().size(), {});
    m_moved.assign(to.items().size(), {});
    m_last = to.chain();
    findObjects(from, m_from);
    findObjects(to, m_to);

    findAnchors(from, to);
    uint32_t nextFrom = 0u, nextTo = 0u;
    for (const Anchor &anchor : m_anchors) {
        align(from, to, nextFrom, anchor.from, nextTo, anchor.to, false);
        pair(from, to, anchor.from, anchor.to);
        nextFrom = anchor.from + 1u;
        nextTo = anchor.to + 1u;
    }
    align(from, to, nextFrom, static_cast<uint32_t>(from.runs().size()), nextTo,
          static_cast<uint32_t>(to.runs().size()), false);
    alignLayers(from, to);
    m_stats.lostRuns = static_cast<uint32_t>(std::count(m_pairing.partner.begin(), m_pairing.partner.end(), kNone));

    m_stats.matrices = static_cast<uint32_t>(m_found.views.size() + m_found.models.size());
    m_stats.values = static_cast<uint32_t>(m_found.size()) - m_stats.matrices;
    m_cut = m_stats.cameraTurn > kLargestTurn || m_stats.cameraTravel > kFarthestInWorld ||
            m_stats.cameraTurn > std::max(kSuddenTurn, before.cameraTurn * kSudden) ||
            m_stats.cameraTravel > std::max(kSuddenTravel, before.cameraTravel * kSudden);

    findGone(from, to);
    m_merge.build(from, to, m_pairing);
    m_stats.kept = static_cast<uint32_t>(m_merge.older().size());
    place(m_found.floats, 4u, m_placed.floats);
    place(m_found.pairs, 4u, m_placed.pairs);
    place(m_found.bytes, 4u, m_placed.bytes);
    place(m_found.depths, 4u, m_placed.depths);
    place(m_found.views, 80u, m_placed.views);
    place(m_found.models, 64u, m_placed.models);
    moveOlder(from, to);
}

// All layers are wiped and copied alike, so what was drawn there has to tell
// which one is which. That is known by now.
void DisplayListBlend::alignLayers(const DisplayList &from, const DisplayList &to) {
    constexpr uint32_t kNone = DisplayListMerge::kNone;
    struct Tie {
        uint32_t from, to, runs;
    };
    std::vector<Tie> ties;
    for (uint32_t run = 0u; run < to.runs().size(); ++run) {
        const uint32_t partner = m_pairing.partner[run], now = m_to.layers[run];
        const uint32_t before = partner != kNone ? m_from.layers[partner] : kNone;
        if (before == kNone || now == kNone)
            continue;
        if (ties.empty() || ties.back().from != before || ties.back().to != now)
            ties.push_back({before, now, 0u});
        ++ties.back().runs;
    }
    // One goes with one, or it might be wiped in one place and copied from
    // another.
    std::stable_sort(ties.begin(), ties.end(), [](const Tie &a, const Tie &b) { return a.runs > b.runs; });
    for (const Tie &tie : ties)
        if (m_layers[tie.to] == kNone && std::find(m_layers.begin(), m_layers.end(), tie.from) == m_layers.end())
            m_layers[tie.to] = tie.from;
    m_pairing.eachGap([&](uint32_t first, uint32_t last, uint32_t begin, uint32_t end) {
        while (first < last && !m_from.onlyLayer(first))
            ++first;
        while (first < last && !m_from.onlyLayer(last - 1u))
            --last;
        while (begin < end && !m_to.onlyLayer(begin))
            ++begin;
        while (begin < end && !m_to.onlyLayer(end - 1u))
            --end;
        align(from, to, first, last, begin, end, true);
    });
    // Whatever found no partner has to go along all the same. A layer ends with
    // a copy, and all of its copies are of one place.
    for (const Tie &tie : ties) {
        if (m_layers[tie.to] != tie.from)
            continue;
        if (m_pairing.partner[tie.to] == kNone)
            blendRun(from, to, tie.from, tie.to);
        uint32_t copy = tie.from;
        while (copy + 1u < from.runs().size() && m_from.layers[copy + 1u] == tie.from)
            ++copy;
        for (uint32_t run = tie.to; run < to.runs().size() && m_to.layers[run] == tie.to; ++run)
            if (m_pairing.partner[run] == kNone && from.runs()[copy].alike(to.runs()[run]))
                blendRun(from, to, copy, run);
    }
}

// What has no partner is gone, unless it only changed its turn (what comes near
// the camera is drawn later, to be seen through) or something else takes its
// place, such as a mesh for another distance.
void DisplayListBlend::findGone(const DisplayList &from, const DisplayList &to) {
    constexpr uint32_t kNone = DisplayListMerge::kNone;
    const auto &a = from.runs(), &b = to.runs();
    std::vector<uint8_t> &gone = m_pairing.gone;
    std::vector<std::pair<uint32_t, uint32_t>> fresh;  // meshes by address
    for (uint32_t run = 0u; run < b.size(); ++run) {
        if (m_pairing.partner[run] != kNone)
            gone[m_pairing.partner[run]] = 0u;
        else if (to.items()[b[run].first].mesh())
            fresh.emplace_back(to.source(b[run]), run);
    }
    std::sort(fresh.begin(), fresh.end());

    // Runs [first, last) of one model at a time.
    const auto eachObject = [](const std::vector<uint32_t> &models, uint32_t first, uint32_t last, const auto &visit) {
        while (first < last) {
            uint32_t end = first + 1u;
            while (end < last && models[end] == models[first])
                ++end;
            visit(first, end);
            first = end;
        }
    };
    m_pairing.eachGap([&](uint32_t first, uint32_t last, uint32_t begin, uint32_t end) {
        eachObject(m_from.models, first, last, [&](uint32_t object, uint32_t next) {
            bool there = false;
            for (uint32_t run = object; run < next && !there; ++run) {
                const auto range = std::equal_range(
                    fresh.begin(), fresh.end(), std::pair{from.source(a[run]), 0u},
                    [](const auto &x, const auto &y) { return x.first < y.first; });
                there = std::any_of(range.first, range.second, [&](const auto &other) {
                    return sameObject(from, to, run, other.second);
                });
            }
            if (m_from.models[object] != kNone)
                eachObject(m_to.models, begin, end, [&](uint32_t other, uint32_t stop) {
                    const auto mesh = [&](const DisplayList::Run &run) { return to.items()[run.first].mesh(); };
                    there |= sameObject(from, to, object, other) && std::any_of(b.begin() + other, b.begin() + stop, mesh);
                });
            if (there)
                std::fill(gone.begin() + object, gone.begin() + next, uint8_t{0u});
        });
    });
    // A layer is only wiped and copied again if all that was drawn there is
    // gone, and not while another one is in use: they share the memory.
    uint32_t here = 0u;  // where it would come back
    eachObject(m_from.layers, 0u, static_cast<uint32_t>(a.size()), [&](uint32_t layer, uint32_t next) {
        if (m_from.layers[layer] == kNone)
            return;
        for (uint32_t run = here; run < b.size(); ++run) {
            const uint32_t partner = m_pairing.partner[run];
            if (partner != kNone && partner > layer)
                break;
            here = partner != kNone ? run + 1u : here;
        }
        const bool inUse = here != 0u && here < b.size() && m_to.layers[here] != kNone &&
                           m_to.layers[here] == m_to.layers[here - 1u];
        bool there = false;
        for (uint32_t run = layer; run < next && !there; ++run)
            there = gone[run] == 0u && from.items()[a[run].first].mesh();
        for (uint32_t run = layer; run < next && (there || inUse); ++run)
            if (!there || m_from.onlyLayer(run))
                gone[run] = 0u;
    });
}

// A figure is drawn in pieces, each with a matrix of its own. One that was put
// back goes on with the piece next to it, or it would hang in the air. Without
// one it goes on as it did before, and what stood still stays.
void DisplayListBlend::moveOlder(const DisplayList &from, const DisplayList &to) {
    const auto places = [](const DisplayList::Item &item) {
        const VuBlock block = vuBlock(item);
        return block == VuBlock::Model || block == VuBlock::Bones;
    };
    // What the others do, without the scenery.
    bool searched = false;
    const auto findSteps = [&] {
        searched = true;
        m_steps.clear();
        for (uint32_t run = 0u; run < to.runs().size(); ++run) {
            if (m_pairing.partner[run] == DisplayListMerge::kNone)
                continue;
            const DisplayList::Run &a = from.runs()[m_pairing.partner[run]], &b = to.runs()[run];
            for (uint32_t i = 0u; i < b.count; ++i) {
                const DisplayList::Item &x = from.items()[a.first + i], &y = to.items()[b.first + i];
                if (!places(y) || (lengthOf(m_movedBefore[a.first + i]) == 0.0f &&
                                   std::memcmp(from.data(x), to.data(y), y.size) == 0))
                    continue;
                for (uint32_t at = 0u; at < y.size; at += 64u)
                    m_steps.push_back({load<std::array<float, 16>>(from.data(x) + at),
                                       load<std::array<float, 16>>(to.data(y) + at)});
            }
        }
    };
    const auto next = [&](const std::array<float, 16> &piece, const Point &before) {
        const Step *nearest = nullptr;
        float least = kSameFigure;
        for (const Step &step : m_steps) {
            float apart = distance(&step.from[12], &piece[12]);
            for (size_t axis = 0u; axis < 12u && apart < least; axis += 4u)
                apart += 0.1f * distance(&step.from[axis], &piece[axis]);
            if (apart < least) {
                least = apart;
                nearest = &step;
            }
        }
        std::array<float, 16> moved = piece;
        if (nearest)
            moved = carriedAlong(piece, nearest->from, nearest->to);
        else if (lengthOf(before) <= kFarthestAlone)
            for (size_t k = 0u; k < 3u; ++k)
                moved[12u + k] += before[k];
        const bool finite = std::all_of(moved.begin(), moved.end(), [](float value) { return std::isfinite(value); });
        return finite ? moved : piece;
    };

    for (const DisplayListMerge::Stretch &stretch : m_merge.older()) {
        auto run = std::lower_bound(from.runs().begin(), from.runs().end(), stretch.begin,
                                    [](const DisplayList::Run &other, uint32_t begin) { return other.begin < begin; });
        for (; run != from.runs().end() && run->begin - stretch.begin < stretch.size; ++run) {
            for (uint32_t i = run->first; i < run->first + run->count; ++i) {
                const DisplayList::Item &item = from.items()[i];
                if (!places(item) || lengthOf(m_movedBefore[i]) == 0.0f)
                    continue;
                if (!searched)
                    findSteps();
                for (uint32_t at = 0u; at < item.size; at += 64u) {
                    const auto piece = load<std::array<float, 16>>(from.data(item) + at);
                    const std::array<float, 16> moved = next(piece, m_movedBefore[i]);
                    Matrix model{item.offset + at + stretch.at - stretch.begin, {}, {}};
                    std::copy(piece.begin(), piece.end(), model.from.begin());
                    std::copy(moved.begin(), moved.end(), model.to.begin());
                    m_placed.models.push_back(model);
                }
            }
        }
    }
}

// Every value goes where its bytes went, and a second time if they did.
template <class Value>
void DisplayListBlend::place(const std::vector<Value> &found, uint32_t size, std::vector<Value> &placed) const {
    placed.clear();
    const auto put = [&](const Value &value, const DisplayListMerge::Stretch &stretch) {
        placed.push_back(value);
        placed.back().offset += stretch.at - stretch.begin;
    };
    // They were found nearly in order.
    const DisplayListMerge::Stretch *stretch = m_merge.newer().data();
    for (const Value &value : found) {
        while (value.offset < stretch->begin)
            --stretch;
        while (value.offset - stretch->begin >= stretch->size)
            ++stretch;
        put(value, *stretch);
    }
    for (const DisplayListMerge::Stretch &again : m_merge.again())
        for (const Value &value : found)
            if (value.offset >= again.begin && value.offset + size <= again.begin + again.size)
                put(value, again);
}

DisplayListBlend::Place DisplayListBlend::placeOf(const DisplayList &list, const DisplayList::Run &run) {
    for (uint32_t i = 0u; i < run.count; ++i) {
        const DisplayList::Item &item = list.items()[run.first + i];
        const uint8_t *data = list.data(item);
        const VuBlock block = vuBlock(item);
        if (block == VuBlock::Model || block == VuBlock::Bones)
            return {Place::Space::World, load<std::array<float, 3>>(data + 48)};
        if (!item.packet())
            continue;
        for (uint32_t at = item.carried; at + 16u <= item.size;) {
            const GifTag tag(data + at);
            at += 16u;
            if (tag.format == 0u && tag.bytes <= item.size - at) {
                // The first loop has every register, except for A+D.
                const uint32_t looks = std::min(tag.loops * tag.registers, 64u);
                for (uint32_t k = 0u; k < looks; ++k) {
                    const uint8_t *entry = data + at + k * 16u;
                    const uint32_t reg = tag.descriptor(k % tag.registers);
                    const bool whole = reg == kAddressData && isPosition(entry[8]);
                    if (whole || isPosition(reg))
                        return {Place::Space::Screen, {float(load<uint16_t>(entry)) / 16.0f,
                                                       float(load<uint16_t>(entry + (whole ? 2 : 4))) / 16.0f}};
                }
            }
            if (tag.bytes > item.size - at)
                break;
            at += tag.bytes;
        }
    }
    return {};
}

uint64_t DisplayListBlend::stripsIn(const DisplayList &list, const DisplayList::Run &run) {
    const DisplayList::Item &item = list.items()[run.first];
    return run.count == 1u && !run.within && item.packet() ? Strips(list.data(item), item.size).kind : 0u;
}

DisplayListBlend::Token DisplayListBlend::describe(const DisplayList &list, const DisplayList::Run &run) {
    Token token;
    token.place = placeOf(list, run);
    token.strips = stripsIn(list, run);
    token.content = kHashSeed;
    for (uint32_t i = 0u; i < run.count; ++i) {
        const DisplayList::Item &item = list.items()[run.first + i];
        token.mesh |= item.mesh();
        token.lights |= item.inputs() && item.immediate() == kLights;
        token.content = hashOf(list.data(item), item.size, token.content);
    }
    return token;
}

// Lines up runs [from0, from1) with [to0, to1), which have no common order
// of unique addresses to go by: instances of one mesh, and lone packets.
// Either what is there for a layer only, or all the others.
void DisplayListBlend::align(const DisplayList &from, const DisplayList &to, uint32_t from0, uint32_t from1,
                             uint32_t to0, uint32_t to1, bool layers) {
    const auto &a = from.runs(), &b = to.runs();
    const auto together = [&](uint32_t i, uint32_t j) { return layers ? sameLayer(i, j) : sameObject(from, to, i, j); };
    // Runs at both ends that are the same byte for byte pair up at no cost, and
    // there is always a best alignment that does so.
    const auto identical = [&](uint32_t i, uint32_t j) {
        const DisplayList::Run &x = a[i], &y = b[j];
        if (!x.alike(y) || m_fixedFrom[i] != m_fixedTo[j] ||
            (m_fixedTo[j] != Fixed::No && from.source(x) != to.source(y)) || !together(i, j))
            return false;
        for (uint32_t k = 0u; k < y.count; ++k) {
            const DisplayList::Item &p = from.items()[x.first + k], &q = to.items()[y.first + k];
            if (p.size != q.size || std::memcmp(from.data(p), to.data(q), q.size) != 0)
                return false;
        }
        return true;
    };
    const auto same = [&](uint32_t i, uint32_t j) {
        m_pairing.partner[j] = i;
        ++m_stats.pairedRuns;
    };
    for (; from0 < from1 && to0 < to1 && identical(from0, to0); ++from0, ++to0)
        same(from0, to0);
    for (; from0 < from1 && to0 < to1 && identical(from1 - 1u, to1 - 1u); --from1, --to1)
        same(from1 - 1u, to1 - 1u);
    const size_t rows = from1 - from0, columns = to1 - to0;
    m_stats.largestGap = std::max(m_stats.largestGap, static_cast<uint32_t>(rows * columns));
    if (rows == 0u || columns == 0u || rows * columns > kMostCells)
        return;

    // A run with a fixed address needs no description.
    const auto describeAll = [](const DisplayList &list, const std::vector<Fixed> &fixed, uint32_t first,
                                uint32_t last, std::vector<Token> &tokens) {
        tokens.assign(last - first, {});
        const uint32_t runs = static_cast<uint32_t>(list.runs().size());
        const auto item = [&](uint32_t run) -> const DisplayList::Item & {
            return list.items()[list.runs()[run].first];
        };
        const auto isModel = [&](uint32_t run) { return vuBlock(item(run)) == VuBlock::Model; };
        const auto isMesh = [&](uint32_t run) { return fixed[run] != Fixed::No && item(run).mesh(); };
        uint32_t next = last, nextModel = last;
        while (next < runs && !isMesh(next))
            ++next;
        while (nextModel < runs && !isModel(nextModel))
            ++nextModel;
        uint32_t mesh = next < runs ? list.source(list.runs()[next]) : 0u;
        uint32_t model = nextModel < runs ? nextModel : DisplayListMerge::kNone;
        for (uint32_t run = last; run-- > first;) {
            if (isMesh(run))
                mesh = list.source(list.runs()[run]);
            if (fixed[run] != Fixed::No)
                continue;
            Token &token = tokens[run - first];
            token = describe(list, list.runs()[run]);
            token.object = mesh;
            token.model = model;
            if (isModel(run))
                model = run;
        }
    };
    describeAll(from, m_fixedFrom, from0, from1, m_tokensFrom);
    describeAll(to, m_fixedTo, to0, to1, m_tokensTo);
    const auto leftOut = [](Fixed fixed) { return fixed != Fixed::No ? kFixedLeftOut : 1.0f; };
    const auto cost = [&](size_t row, size_t column) {
        const uint32_t i = from0 + static_cast<uint32_t>(row), j = to0 + static_cast<uint32_t>(column);
        const Token &x = m_tokensFrom[row], &y = m_tokensTo[column];
        const bool strips = y.strips != 0u && x.strips == y.strips;
        if ((!a[i].alike(b[j]) && !strips) || m_fixedFrom[i] != m_fixedTo[j])
            return kRefused;
        const bool fixed = m_fixedTo[j] != Fixed::No;
        if (fixed && from.source(a[i]) != to.source(b[j]))
            return kRefused;
        // Two matrices are compared by how far they are apart. A mesh drawn
        // once in each list, and at the same point, was put somewhere else.
        if ((layers || (y.place.space != Place::Space::World && m_fixedTo[j] != Fixed::MeshDrawnOnce)) &&
            !together(i, j))
            return kRefused;
        if (fixed || x.content == y.content)
            return 0.0f;
        if (y.mesh)
            return kOtherMesh;
        if (x.place.space != y.place.space)
            return kRefused;
        const float other = layers || x.object == y.object ? 0.0f : kOtherObject;
        if (y.place.space == Place::Space::None) {
            // Lights are there for the object behind them.
            return y.lights && !sameModel(from, to, x.model, y.model) ? kRefused : kChanged + other;
        }
        const float apart = distance(x.place.at.data(), y.place.at.data());
        if (y.place.space == Place::Space::Screen)
            return apart <= kFarthestOnScreen || strips
                       ? 0.05f + 1.4f * std::min(apart / kFarthestOnScreen, 1.0f) + other
                       : kRefused;
        return apart <= kFarthestInWorld ? 0.05f + 1.2f * std::min(apart / kNeighbour, 1.0f) +
                                               0.4f * apart / kFarthestInWorld + other
                                         : kRefused;
    };

    // One by one, if that is as good as any alignment that leaves something
    // out on both sides.
    if (rows == columns) {
        float total = 0.0f;
        for (size_t k = 0u; k < rows && total <= 2.0f; ++k)
            total += cost(k, k);
        if (total <= 2.0f) {
            for (uint32_t k = 0u; k < rows; ++k)
                pair(from, to, from0 + k, to0 + k);
            return;
        }
    }

    // m_costs[c]: the least cost of lining up the rows so far with the first c
    // columns. m_moves says how each cell was reached. In whole numbers what
    // costs the same stays the same, and the setup next to a mesh is taken.
    enum : uint8_t { Both, SkipFrom, SkipTo };
    const auto whole = [](float value) { return static_cast<int64_t>(value * 1024.0f + 0.5f); };
    m_costs.assign(columns + 1u, 0);
    m_moves.resize(rows * columns);
    for (size_t c = 0u; c < columns; ++c)
        m_costs[c + 1u] = m_costs[c] + whole(leftOut(m_fixedTo[to0 + c]));
    for (size_t r = 0u; r < rows; ++r) {
        const int64_t skipFrom = whole(leftOut(m_fixedFrom[from0 + r]));
        int64_t diagonal = m_costs[0];
        m_costs[0] += skipFrom;
        for (size_t c = 0u; c < columns; ++c) {
            const int64_t skipTo = whole(leftOut(m_fixedTo[to0 + c]));
            int64_t best = diagonal + whole(cost(r, c));
            uint8_t move = Both;
            if (m_costs[c + 1u] + skipFrom < best) {
                best = m_costs[c + 1u] + skipFrom;
                move = SkipFrom;
            }
            if (m_costs[c] + skipTo < best) {
                best = m_costs[c] + skipTo;
                move = SkipTo;
            }
            diagonal = m_costs[c + 1u];
            m_costs[c + 1u] = best;
            m_moves[r * columns + c] = move;
        }
    }
    size_t r = rows, c = columns;
    while (r != 0u && c != 0u) {
        const uint8_t move = m_moves[(r - 1u) * columns + c - 1u];
        if (move == Both)
            pair(from, to, from0 + static_cast<uint32_t>(r) - 1u, to0 + static_cast<uint32_t>(c) - 1u);
        r -= move != SkipTo;
        c -= move != SkipFrom;
    }
}

// ---------------------------------------------------------------------------
// What differs between two runs, and how it is blended
// ---------------------------------------------------------------------------

void DisplayListBlend::pair(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun) {
    ++m_stats.pairedRuns;
    m_pairing.partner[toRun] = blendRun(from, to, fromRun, toRun) ? fromRun : DisplayListMerge::kNone;
}

// Whether it is still the same thing.
bool DisplayListBlend::blendRun(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun) {
    bool same = true;
    const DisplayList::Run &a = from.runs()[fromRun], &b = to.runs()[toRun];
    for (uint32_t i = 0u; i < b.count; ++i) {
        const DisplayList::Item &x = from.items()[a.first + i], &y = to.items()[b.first + i];
        bool blended = true;
        if (x.size != y.size)
            blended = blendStrips(from.data(x), x.size, to.data(y), y);
        else if (std::memcmp(from.data(x), to.data(y), y.size) == 0)
            continue;
        else if (x.carried == y.carried && std::memcmp(from.data(x), to.data(y), y.carried) == 0)
            blended = blendItem(from.data(x), to.data(y), y, reach(a.first + i), m_moved[b.first + i]);
        else
            blended = false;  // another image
        if (!blended) {
            ++m_stats.refusedItems;
            m_pairing.blended[toRun] = 0u;
        }
        // One went and another came.
        same &= lengthOf(m_moved[b.first + i]) <= reach(a.first + i);
    }
    return same;
}

bool DisplayListBlend::blendFloat(const uint8_t *from, const uint8_t *to, uint32_t offset, float limit) {
    const uint32_t a = load<uint32_t>(from), b = load<uint32_t>(to);
    if (a == b)
        return true;
    if (!plausible(a) || !plausible(b) || !(std::abs(asFloat(a) - asFloat(b)) <= limit))
        return false;
    m_found.floats.push_back({offset, a, b});
    return true;
}

bool DisplayListBlend::blendItem(const uint8_t *from, const uint8_t *to, const DisplayList::Item &item, float reach,
                                 Point &moved) {
    if (item.packet())
        return blendPacket(from, to, item) || blendStrips(from, item.size, to, item);
    // Limbs swing, so what the whole body did is what its slowest bone did.
    const auto jumped = [&] {
        moved = {std::numeric_limits<float>::max()};
        for (uint32_t at = 48u; at < item.size; at += 64u) {
            const Point a = load<Point>(from + at), b = load<Point>(to + at);
            if (distance(a.data(), b.data()) < lengthOf(moved))
                moved = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        }
        const bool elsewhere = lengthOf(moved) > reach;
        m_stats.jumps += elsewhere ? 1u : 0u;
        return elsewhere;
    };
    const VuBlock block = vuBlock(item);
    const auto blendFloats = [&](float limit) {
        bool all = true;
        for (uint32_t at = 0u; at < item.size; at += 4u)
            all &= blendFloat(from + at, to + at, item.offset + at, limit);
        return all;
    };
    constexpr float kAnything = std::numeric_limits<float>::infinity();
    switch (block) {
    case VuBlock::Other:
        return false;
    case VuBlock::View:
        return blendView(from, to, item.offset) || blendFloats(kAnything);
    case VuBlock::Model: {
        if (jumped())
            return false;
        Matrix model{item.offset, {}, {}};
        std::memcpy(model.from.data(), from, 64u);
        std::memcpy(model.to.data(), to, 64u);
        m_found.models.push_back(model);
        return true;
    }
    case VuBlock::Rectangle:
        for (const uint32_t word : {0u, 1u, 4u, 5u})
            blendFloat(from + word * 4u, to + word * 4u, item.offset + word * 4u, kAnything);
        return std::memcmp(from + 8, to + 8, 8u) == 0 && std::memcmp(from + 24, to + 24, item.size - 24u) == 0;
    case VuBlock::Bones:
        return !jumped() && blendFloats(kAnything);
    case VuBlock::Floats:
        return blendFloats(kAnything);
    case VuBlock::Phase:
        return blendFloats(kLargestPhase);
    }
    return false;
}

bool DisplayListBlend::blendView(const uint8_t *from, const uint8_t *to, uint32_t offset) {
    Matrix view{offset, {}, {}};
    std::memcpy(view.from.data(), from, sizeof(view.from));
    std::memcpy(view.to.data(), to, sizeof(view.to));
    const float *a = view.from.data(), *b = view.to.data();
    if (!rigid(a) || !rigid(b))
        return false;
    const float cosine = (dot(a, b) + dot(a + 4, b + 4) + dot(a + 8, b + 8) - 1.0f) / 2.0f;
    const std::array<float, 3> eyeFrom = eyeOf(a), eyeTo = eyeOf(b);
    m_stats.cameraTurn = std::max(m_stats.cameraTurn, std::acos(std::clamp(cosine, -1.0f, 1.0f)) * 57.29578f);
    m_stats.cameraTravel = std::max(m_stats.cameraTravel, distance(eyeFrom.data(), eyeTo.data()));
    m_found.views.push_back(view);
    return true;
}

// Between two rectangles is a third, however many sprites each is made of. It
// has to go wherever what is drawn inside goes, or leftovers show beside that.
bool DisplayListBlend::blendStrips(const uint8_t *from, uint32_t fromSize, const uint8_t *to,
                                   const DisplayList::Item &item) {
    if (!item.packet())
        return false;
    const Strips a(from, fromSize), b(to, item.size);
    if (b.kind == 0u || a.kind != b.kind)
        return false;
    for (uint32_t index = 0u; index < b.sprites * 2u; ++index) {
        const uint32_t before = a.corner(index, b.sprites), now = b.corner(index, b.sprites);
        if (before != now)
            m_found.pairs.push_back({item.offset + b.first + index * 16u, before, now});
    }
    return true;
}

// Packets correspond only if nothing but coordinates and colours differs. A
// state change in between means another object, and the packet stays as it is.
bool DisplayListBlend::blendPacket(const uint8_t *from, const uint8_t *to, const DisplayList::Item &item) {
    std::vector<Word> &floats = m_found.floats, &pairs = m_found.pairs, &colours = m_found.bytes,
                      &depths = m_found.depths;
    const std::array<size_t, 4> before{floats.size(), pairs.size(), colours.size(), depths.size()};
    const auto refuse = [&] {
        floats.resize(before[0]);
        pairs.resize(before[1]);
        colours.resize(before[2]);
        depths.resize(before[3]);
        return false;
    };
    const auto word = [](const uint8_t *data) { return load<uint32_t>(data); };
    const auto differs = [&](uint32_t at, uint32_t bytes) { return std::memcmp(from + at, to + at, bytes) != 0; };

    // X and Y, or U and V: beside each other in A+D, a word each otherwise.
    const auto step = [](const uint8_t *a, const uint8_t *b, bool whole) {
        const uint32_t second = whole ? 2u : 4u;
        return std::array<int, 2>{load<uint16_t>(a) - load<uint16_t>(b),
                                  load<uint16_t>(a + second) - load<uint16_t>(b + second)};
    };
    struct {
        const uint8_t *from = nullptr, *to = nullptr;
        uint32_t offset = 0u;
        bool whole = false;
    } texel;                     // of the vertex that comes next
    std::array<int, 2> jump{};   // of the last texture coordinate
    bool alone = false;          // no neighbour has made the same one yet

    // Hot air shows the piece of the screen it covers, so its texture goes
    // where it goes. A sprite takes another picture with all its corners.
    // Corners that each jump their own way are a tile that wraps around.
    const auto moveTexel = [&](const std::array<int, 2> &moved) {
        const std::array<int, 2> by = step(texel.from, texel.to, texel.whole);
        const auto goesOn = [&](size_t axis) {
            return std::abs(by[axis]) <= kFarthestTexel || std::abs(by[axis] - moved[axis]) <= 1;
        };
        if (goesOn(0u) && goesOn(1u)) {
            if (alone)
                return false;
            jump = {};
            if (by[0] != 0 || by[1] != 0) {
                pairs.push_back({texel.offset, word(texel.from), word(texel.to)});
                if (!texel.whole)
                    pairs.push_back({texel.offset + 4u, word(texel.from + 4), word(texel.to + 4)});
            }
            return true;
        }
        const bool same = std::abs(by[0] - jump[0]) <= 1 && std::abs(by[1] - jump[1]) <= 1;
        if (!same && alone)
            return false;
        alone = !same;
        jump = by;
        return true;
    };

    for (uint32_t at = item.carried; at + 16u <= item.size;) {
        if (differs(at, 16u))
            return refuse();
        const GifTag tag(to + at);
        at += 16u;
        const uint32_t bytes = std::min(tag.bytes, item.size - at);
        if (tag.format != 0u) {
            if (differs(at, bytes))
                return refuse();
            at += bytes;
            continue;
        }
        for (uint32_t k = 0u; k < bytes / 16u; ++k) {
            const uint32_t entry = at + k * 16u;
            uint32_t reg = tag.descriptor(k % tag.registers);
            const uint8_t *a = from + entry, *b = to + entry;
            const uint32_t offset = item.offset + entry;
            // A+D has the register's own 64 bits; the others a word per field.
            const bool whole = reg == kAddressData;
            if (whole) {
                if (word(a + 8) != word(b + 8))
                    return refuse();
                reg = b[8];
            }
            if (reg == kUv) {
                texel = {a, b, offset, whole};
                continue;
            }
            if (isPosition(reg)) {
                const std::array<int, 2> moved = step(a, b, whole);
                if (std::abs(moved[0]) + std::abs(moved[1]) > kFarthestOnScreen * 16.0f ||
                    (texel.to && !moveTexel(moved)))
                    return refuse();
                texel = {};
            }
            if (!differs(entry, 16u))
                continue;
            if (isPosition(reg)) {
                const uint32_t z = whole ? 4u : 8u;
                pairs.push_back({offset, word(a), word(b)});
                if (!whole) {
                    pairs.push_back({offset + 4u, word(a + 4), word(b + 4)});
                    // Fog in bits 4 to 11, and above it whether the vertex draws.
                    if (((word(a + 12) ^ word(b + 12)) & ~0xfffu) != 0u)
                        return refuse();
                    if (word(a + 12) != word(b + 12))
                        depths.push_back({offset + 12u, word(a + 12), word(b + 12)});
                }
                // In XYZF2 the fog shares the register's upper word with Z.
                const bool fogWithDepth = whole && (reg == kXyzf2 || reg == kXyzf3);
                if (word(a + z) != word(b + z)) {
                    if (fogWithDepth && a[7] != b[7])
                        return refuse();
                    depths.push_back({offset + z, word(a + z), word(b + z)});
                }
            } else if (reg == kSt) {
                // Compared as the texture sees them; Q comes with the packed form.
                const float qa = whole ? 1.0f : asFloat(word(a + 8)), qb = whole ? 1.0f : asFloat(word(b + 8));
                const float ds = asFloat(word(a)) / qa - asFloat(word(b)) / qb;
                const float dt = asFloat(word(a + 4)) / qa - asFloat(word(b + 4)) / qb;
                if (!(std::abs(ds) <= kFarthestTexture && std::abs(dt) <= kFarthestTexture))
                    return refuse();
                for (uint32_t field = 0u; field < (whole ? 8u : 12u); field += 4u)
                    blendFloat(a + field, b + field, offset + field, std::numeric_limits<float>::infinity());
            } else if (reg == kRgbaq) {
                colours.push_back({offset, word(a), word(b)});
                if (whole)
                    blendFloat(a + 4, b + 4, offset + 4u, std::numeric_limits<float>::infinity());
                else
                    for (uint32_t field = 4u; field < 16u; field += 4u)
                        colours.push_back({offset + field, word(a + field), word(b + field)});
            } else if (reg == kScissor1 || reg == kScissor2) {
                // Windows open and close by it: left and right, top and bottom.
                for (uint32_t field = 0u; field < 8u; field += 2u) {
                    if (std::abs(load<uint16_t>(a + field) - load<uint16_t>(b + field)) > kFarthestOnScreen)
                        return refuse();
                }
                pairs.push_back({offset, word(a), word(b)});
                pairs.push_back({offset + 4u, word(a + 4), word(b + 4)});
            } else {
                return refuse();
            }
        }
        at += bytes;
    }
    return !alone || refuse();
}

// ---------------------------------------------------------------------------
// The picture at t
// ---------------------------------------------------------------------------

const std::vector<uint8_t> &DisplayListBlend::at(float t) {
    std::vector<uint8_t> &bytes = m_merge.bytes();
    const auto put = [&](uint32_t offset, uint32_t value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    const auto step = [t](uint32_t a, uint32_t b) {
        return static_cast<uint32_t>(std::lround(mix(float(a), float(b), t)));
    };
    for (const Word &value : m_placed.floats)
        put(value.offset, std::bit_cast<uint32_t>(mix(asFloat(value.from), asFloat(value.to), t)));
    for (const Word &value : m_placed.pairs)
        put(value.offset, step(value.from & 0xffffu, value.to & 0xffffu) |
                              step(value.from >> 16u, value.to >> 16u) << 16u);
    for (const Word &value : m_placed.bytes) {
        uint32_t colour = 0u;
        for (uint32_t shift = 0u; shift < 32u; shift += 8u)
            colour |= step((value.from >> shift) & 0xffu, (value.to >> shift) & 0xffu) << shift;
        put(value.offset, colour);
    }
    for (const Word &value : m_placed.depths)
        put(value.offset, static_cast<uint32_t>(std::llround(double(value.from) * (1.0 - double(t)) +
                                                             double(value.to) * double(t))));

    // An object turns about its own position. Halfway between two directions
    // is shorter than either, so each axis gets its length back.
    for (const Matrix &model : m_placed.models) {
        std::array<float, 16> rows;
        for (size_t i = 0u; i < rows.size(); ++i)
            rows[i] = mix(model.from[i], model.to[i], t);
        for (size_t row = 0u; row < 12u; row += 4u) {
            const float length = std::sqrt(dot(&rows[row], &rows[row]));
            const float wanted = mix(std::sqrt(dot(&model.from[row], &model.from[row])),
                                     std::sqrt(dot(&model.to[row], &model.to[row])), t);
            // Turned right round: there is no telling which way it went.
            if (length <= wanted * 0.2f)
                std::copy_n(&model.to[row], 3u, &rows[row]);
            else
                for (size_t k = 0u; k < 3u; ++k)
                    rows[row + k] *= wanted / length;
        }
        std::memcpy(bytes.data() + model.offset, rows.data(), sizeof(rows));
    }

    // A camera moves and turns about its eye, which its fourth row hides.
    for (const Matrix &view : m_placed.views) {
        std::array<float, 20> rows;
        for (size_t i = 0u; i < rows.size(); ++i)
            rows[i] = mix(view.from[i], view.to[i], t);
        float *x = &rows[0], *y = &rows[4], *z = &rows[8];
        const auto normalise = [](float *row) {
            const float length = std::sqrt(dot(row, row));
            for (int k = 0; k < 3; ++k)
                row[k] /= length;
        };
        normalise(x);
        const float along = dot(x, y);
        for (int k = 0; k < 3; ++k)
            y[k] -= along * x[k];
        normalise(y);
        const float cross[3]{x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
        const float side = dot(cross, z) < 0.0f ? -1.0f : 1.0f;
        for (int k = 0; k < 3; ++k)
            z[k] = cross[k] * side;
        const std::array<float, 3> a = eyeOf(view.from.data()), b = eyeOf(view.to.data());
        const float eye[3]{mix(a[0], b[0], t), mix(a[1], b[1], t), mix(a[2], b[2], t)};
        for (int k = 0; k < 3; ++k)
            rows[12 + k] = -(eye[0] * x[k] + eye[1] * y[k] + eye[2] * z[k]);
        std::memcpy(bytes.data() + view.offset, rows.data(), sizeof(rows));
    }
    return bytes;
}

} // namespace dq8::gfx
