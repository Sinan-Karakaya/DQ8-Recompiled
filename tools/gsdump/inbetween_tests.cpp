// What a picture between two frames is made of: which parts of two display
// lists belong together, what of them is blended, and what is left alone.
#include "display_list_model.h"

#include "gfx/inbetween/display_list.h"
#include "gfx/inbetween/display_list_blend.h"
#include "gfx/inbetween/guest_frame.h"
#include "gfx/inbetween/scene_copy.h"

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace dq8::gfx;
using dq8::test::DisplayListModel;
using dq8::test::Draw;

namespace {

using Chain = std::shared_ptr<const DmaChain>;
using Point = std::array<float, 3>;

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}
bool near(float a, float b, float tolerance = 1e-3f) { return std::abs(a - b) <= tolerance; }
bool near(const Point &a, const Point &b) { return near(a[0], b[0]) && near(a[1], b[1]) && near(a[2], b[2]); }
std::string text(const Point &p) {
    return "(" + std::to_string(p[0]) + ", " + std::to_string(p[1]) + ", " + std::to_string(p[2]) + ")";
}
template <class T>
T load(const uint8_t *data) {
    T value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

// A standard generator returns 64-bit words on Linux and 32-bit ones elsewhere.
struct Random {
    std::mt19937 engine;
    explicit Random(uint32_t seed) : engine(seed) {}
    uint32_t operator()() { return static_cast<uint32_t>(engine()); }
};

constexpr uint32_t kMscnt = 0x17000000u, kMeshAt = 0xc000u; // relative to TOPS, unsigned

struct ChainWriter {
    std::shared_ptr<DmaChain> chain = std::make_shared<DmaChain>();

    // What follows lies at `source` in guest memory.
    ChainWriter &at(uint32_t source) {
        chain->pieces.push_back({static_cast<uint32_t>(chain->data.size()), source});
        return *this;
    }
    ChainWriter &word(uint32_t value) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
        chain->data.insert(chain->data.end(), bytes, bytes + sizeof(value));
        return *this;
    }
    template <class List>
    ChainWriter &floats(const List &values) {
        for (const float value : values)
            word(std::bit_cast<uint32_t>(value));
        return *this;
    }
    // UNPACK V4-32
    template <class List>
    ChainWriter &unpack(uint32_t address, const List &values) {
        word(kVifUnpackV4_32 << 24u | static_cast<uint32_t>(values.size() / 4u) << 16u | address);
        return floats(values);
    }
    // MPG
    ChainWriter &code(uint32_t address, uint32_t instructions, uint32_t value) {
        word(kVifMpg << 24u | instructions << 16u | address);
        for (uint32_t i = 0u; i < instructions * 2u; ++i)
            word(value << 16u | i);
        return *this;
    }
    ChainWriter &direct(const std::vector<uint32_t> &words) {
        word(kVifDirect << 24u | static_cast<uint32_t>(words.size() / 4u));
        for (const uint32_t value : words)
            word(value);
        return *this;
    }
};

std::array<float, 20> viewFrom(const Point &eye, float yaw) {
    const float c = std::cos(yaw), s = std::sin(yaw);
    std::array<float, 20> rows{c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1, eye[0], eye[1], eye[2], 0};
    for (int k = 0; k < 3; ++k)
        rows[12 + k] = -(eye[0] * rows[k] + eye[1] * rows[4 + k] + eye[2] * rows[8 + k]);
    return rows;
}

struct Object {
    uint32_t mesh; // guest address
    Point at;
    float yaw = 0.0f, size = 1.0f;

    std::array<float, 16> matrix() const {
        const float c = std::cos(yaw) * size, s = std::sin(yaw) * size;
        return {c, 0, -s, 0, 0, size, 0, 0, s, 0, c, 0, at[0], at[1], at[2], 1};
    }
};

// A frame as the game sends one: a view, then matrices written afresh into one
// of two buffers, each followed by a mesh that never moves.
struct Scene {
    Point eye{};
    float yaw = 0.0f;
    std::vector<Object> objects;

    DisplayList frame(uint32_t number) const {
        ChainWriter list;
        uint32_t fresh = 0x500000u + (number & 1u) * 0x80000u;
        list.at(fresh).unpack(0x18u, viewFrom(eye, yaw));
        for (const Object &object : objects) {
            list.at(fresh += 0x100u).unpack(0x3cu, object.matrix());
            std::array<float, 48> vertices;
            for (size_t i = 0u; i < vertices.size(); ++i)
                vertices[i] = static_cast<float>(object.mesh >> 8u) + static_cast<float>(i);
            list.at(object.mesh).unpack(kMeshAt, vertices).word(kMscnt);
        }
        return DisplayList(list.chain);
    }
};

// The newer list as of `t`, without what was put back into it.
std::vector<uint8_t> blended(DisplayListBlend &blend, const DisplayList &to, float t) {
    const std::vector<uint8_t> &merged = blend.at(t);
    std::vector<uint8_t> bytes;
    for (const DisplayListMerge::Stretch &stretch : blend.merged().newer()) {
        require(stretch.begin == bytes.size(), "the newer list is all there and in order");
        bytes.insert(bytes.end(), merged.begin() + stretch.at, merged.begin() + stretch.at + stretch.size);
    }
    require(bytes.size() == to.bytes().size(), "to its end");
    return bytes;
}

// Where each object of a frame ended up.
std::vector<Point> places(const DisplayList &list, const std::vector<uint8_t> &bytes) {
    std::vector<Point> found;
    for (const DisplayList::Item &item : list.items())
        if (item.command() == kVifUnpackV4_32 && item.immediate() == 0x3cu)
            found.push_back(load<Point>(bytes.data() + item.offset + 48u));
    return found;
}

void readsAChain() {
    ChainWriter list;
    list.at(0x1000u).word(0u).word(0x01000404u);               // NOP, STCYCL 4/4
    list.word(0x80000000u | kVifUnpackV4_32 << 24u | 2u << 16u | 0x20u); // with an interrupt
    for (uint32_t i = 0u; i < 8u; ++i)
        list.word(i);
    list.word(0x69u << 24u | 3u << 16u | 0x30u); // V3-16: 18 bytes, padded to 20
    for (uint32_t i = 0u; i < 5u; ++i)
        list.word(i);
    list.at(0x9000u).word(0x6fu << 24u | 3u << 16u | 0x30u).word(0u).word(0u); // V4-5: 6 bytes, padded
    list.word(kVifStmask << 24u).word(0u).word(kVifStrow << 24u).word(0u).word(0u).word(0u).word(0u);
    list.word(kVifMpg << 24u | 1u << 16u).word(0u).word(0u);
    list.word(0x01000401u).word(kVifUnpackV4_32 << 24u | 6u << 16u); // STCYCL 1/4: two of six are read
    for (uint32_t i = 0u; i < 8u; ++i)
        list.word(i);
    list.word(kVifDirect << 24u | 1u);
    list.word(0u); // cut short

    const DisplayList read(list.chain);
    const std::vector<uint32_t> sizes{32u, 20u, 8u, 4u, 16u, 8u, 32u};
    require(read.items().size() == sizes.size(), "every code with data is an item, and none that is cut short");
    for (size_t i = 0u; i < sizes.size(); ++i)
        require(read.items()[i].size == sizes[i], "item " + std::to_string(i) + " has the size the VIF reads");
    require(read.items()[0].code >> 31u == 0u, "the interrupt bit is no part of a code");
    require(read.items()[0].source == 0x100cu && read.items()[2].source == 0x9004u,
            "an item is where its data lies in guest memory");
    require(read.runs().size() == 2u && read.runs()[0].count == 2u && read.runs()[1].count == 5u,
            "a run is what one piece brought");
}

void cameraAndObjects() {
    Scene scene;
    scene.eye = {100.0f, 20.0f, -50.0f};
    scene.objects = {{0x800000u, {10.0f, 0.0f, 5.0f}, 0.2f, 2.0f}, {0x900000u, {-40.0f, 3.0f, 8.0f}}};
    const DisplayList first = scene.frame(0u);
    Scene next = scene;
    next.eye = {104.0f, 21.0f, -49.0f};
    next.yaw = 0.05f;
    next.objects[0].at = {17.0f, 0.0f, 6.0f};
    next.objects[0].yaw = 1.0f;
    const DisplayList second = next.frame(1u);

    DisplayListBlend blend;
    blend.build(first, second);
    require(!blend.cut() && !blend.still(), "a step of the camera is movement");
    require(blend.stats().lostRuns == 0u && blend.stats().matrices == 2u, "one view and one object changed");

    const auto half = blended(blend, second, 0.5f);
    const Point eye = load<Point>(half.data() + 4u + 64u);
    require(near(eye, {102.0f, 20.5f, -49.5f}), "the eye is halfway, not at " + text(eye));
    const auto rows = load<std::array<float, 20>>(half.data() + 4u);
    const auto wanted = viewFrom({102.0f, 20.5f, -49.5f}, 0.025f);
    for (size_t i = 0u; i < rows.size(); ++i)
        require(near(rows[i], wanted[i]), "the view halfway is that of a camera there, number " + std::to_string(i));

    const auto found = places(second, half);
    require(near(found[0], {13.5f, 0.0f, 5.5f}), "an object is halfway, not at " + text(found[0]));
    require(near(found[1], scene.objects[1].at), "one that stands still stays");
    const DisplayList::Item &model = second.items()[1];
    const auto matrix = load<std::array<float, 16>>(half.data() + model.offset);
    const auto turned = Object{0u, {13.5f, 0.0f, 5.5f}, 0.6f, 2.0f}.matrix();
    for (size_t i = 0u; i < matrix.size(); ++i)
        require(near(matrix[i], turned[i]), "a turning object keeps its size, number " + std::to_string(i));

    const auto start = blended(blend, second, 0.0f), end = blended(blend, second, 1.0f);
    require(near(places(second, start)[0], scene.objects[0].at), "at 0 it is where it was");
    require(near(places(second, end)[0], next.objects[0].at), "at 1 it is where it will be");
    for (size_t i = 0u; i < end.size(); i += 4u)
        require(near(load<float>(end.data() + i), load<float>(second.bytes().data() + i), 1e-3f) ||
                    load<uint32_t>(end.data() + i) == load<uint32_t>(second.bytes().data() + i),
                "at 1 everything is the newer frame's");

    // The same scene out of the other buffer.
    blend.build(second, next.frame(2u));
    require(blend.still() && !blend.cut(), "nothing moved");
}

// Objects come and go, and several share a mesh.
void rightCounterparts() {
    Scene scene;
    scene.objects = {{0x800000u, {0, 0, 0}}, {0x810000u, {50, 0, 0}}, {0x820000u, {100, 0, 0}}};
    Scene next;
    next.objects = {{0x800000u, {4, 0, 0}}, {0x830000u, {-20, 0, 0}}, {0x810000u, {54, 0, 0}},
                    {0x820000u, {104, 0, 0}}};
    DisplayListBlend blend;
    DisplayList from = scene.frame(0u), to = next.frame(1u);
    blend.build(from, to);
    auto found = places(to, blended(blend, to, 0.5f));
    require(near(found[0], {2, 0, 0}) && near(found[2], {52, 0, 0}) && near(found[3], {102, 0, 0}),
            "objects around a new one move on from where they were");
    require(near(found[1], {-20, 0, 0}), "a new object is just there");

    // Three of a row walk by; the first leaves the picture and another enters.
    scene.objects = {{0x800000u, {0, 0, 0}}, {0x800000u, {100, 0, 0}}, {0x800000u, {200, 0, 0}}};
    next.objects = {{0x800000u, {105, 0, 0}}, {0x800000u, {205, 0, 0}}, {0x800000u, {305, 0, 0}}};
    from = scene.frame(0u), to = next.frame(1u);
    blend.build(from, to);
    found = places(to, blended(blend, to, 0.5f));
    require(near(found[0], {102.5f, 0, 0}) && near(found[1], {202.5f, 0, 0}) && near(found[2], {305, 0, 0}),
            "each of a kind moves on from its own place: " + text(found[0]) + text(found[1]) + text(found[2]));
}

void jumpsAndCuts() {
    // Scenery that passes by and starts over, beside something that dashes.
    Scene scene;
    scene.objects = {{0x800000u, {0, 0, 0}}, {0x810000u, {0, 0, 0}}};
    DisplayListBlend blend;
    DisplayList last = scene.frame(0u);
    const auto move = [&](float scenery, float dasher, uint32_t number) {
        scene.objects[0].at[0] += scenery;
        scene.objects[1].at[0] += dasher;
        const DisplayList next = scene.frame(number);
        blend.build(last, next);
        const auto halfway = places(next, blended(blend, next, 0.5f));
        last = next;
        return std::array<bool, 2>{near(halfway[0][0], scene.objects[0].at[0] - scenery / 2.0f),
                                   near(halfway[1][0], scene.objects[1].at[0] - dasher / 2.0f)};
    };
    require(move(31.0f, 9.0f, 1u) == std::array{false, true}, "nobody starts at 31 a frame");
    require(move(31.0f, 20.0f, 2u) == std::array{true, true}, "but may go on at it");
    require(move(31.0f, 40.0f, 3u) == std::array{true, true}, "a dash gets faster from frame to frame");
    require(blend.stats().jumps == 0u, "none of which is a jump");
    require(move(-186.0f, 40.0f, 4u) == std::array{false, true}, "going back to start over is not movement");
    require(blend.stats().jumps == 1u, "but one jump");

    // Limbs may be anywhere; the body moved as little as the slowest of them.
    const auto body = [](float x, float hand, uint32_t source) {
        std::vector<float> bones;
        for (const float at : {x, hand}) {
            const auto rows = Object{0u, {at, 0, 0}}.matrix();
            bones.insert(bones.end(), rows.begin(), rows.end());
        }
        ChainWriter list;
        list.at(source).unpack(0x384u - 8u, bones);
        return DisplayList(list.chain);
    };
    const DisplayList stand = body(0, 10, 0x500000u), swing = body(2, 60, 0x580000u), away = body(90, 150, 0x500000u);
    blend.build(stand, swing);
    auto bytes = blended(blend, swing, 0.5f);
    require(near(load<float>(bytes.data() + 4u + 48u), 1.0f) && near(load<float>(bytes.data() + 4u + 112u), 35.0f),
            "a fast hand is no jump");
    blend.build(swing, away);
    require(blend.still(), "a body somewhere else is");

    Scene view;
    last = view.frame(0u);
    uint32_t number = 0u;
    const auto turn = [&](float degrees, float travel) {
        view.yaw += degrees / 57.29578f;
        view.eye[2] += travel;
        const DisplayList next = view.frame(++number);
        blend.build(last, next);
        last = next;
        return blend.cut();
    };
    require(!turn(2.0f, 4.0f) && !turn(2.0f, 4.0f), "a camera that follows is no cut");
    require(turn(21.2f, 33.6f), "one that is suddenly elsewhere is");
    require(!turn(2.0f, 4.0f), "after which it goes on");
    require(!turn(5.0f, 12.0f) && !turn(12.0f, 30.0f) && !turn(28.0f, 60.0f), "it may speed up");
    require(turn(31.0f, 0.0f), "but not turn right round in a frame");
}

// A GIF tag for packed data, and its registers.
void tag(std::vector<uint32_t> &words, uint32_t loops, std::initializer_list<uint32_t> registers) {
    uint32_t descriptors = 0u, shift = 0u;
    for (const uint32_t reg : registers) {
        descriptors |= reg << shift;
        shift += 4u;
    }
    words.insert(words.end(), {loops | 0x8000u, static_cast<uint32_t>(registers.size()) << 28u, descriptors, 0u});
}

struct Sprite {
    uint32_t x = 100u * 16u, y = 50u * 16u, z = 0xffffff00u;
    uint32_t alpha = 0x80u, u = 8u * 16u, v = 8u * 16u;
    uint32_t texture = 0x1000u, right = 511u, kick = 0u;
    uint32_t farU = 40u * 16u; // of the other corner
};

// Scissor and texture as addressed registers, then two corners.
DisplayList packet(const Sprite &sprite, uint32_t source) {
    std::vector<uint32_t> words;
    tag(words, 2u, {0xeu});
    words.insert(words.end(), {sprite.right << 16u, 447u << 16u, 0x40u, 0u});
    words.insert(words.end(), {sprite.texture, 0u, 0x06u, 0u});
    tag(words, 2u, {0x1u, 0x3u, 0x5u});
    for (const uint32_t across : {0u, 32u * 16u}) {
        words.insert(words.end(), {0x80u, 0x80u, 0x80u, sprite.alpha});
        words.insert(words.end(), {across != 0u ? sprite.farU : sprite.u, sprite.v + across, 0u, 0u});
        words.insert(words.end(), {sprite.x + across, sprite.y + across, sprite.z, sprite.kick});
    }
    ChainWriter list;
    list.at(source).direct(words);
    return DisplayList(list.chain);
}

void packets() {
    constexpr uint32_t kScissor = 4u + 16u, kColour = kScissor + 48u, kTexel = kColour + 16u, kVertex = kTexel + 16u;
    DisplayListBlend blend;
    const auto quarter = [&](const Sprite &from, const Sprite &to) {
        const DisplayList a = packet(from, 0x500000u), b = packet(to, 0x580000u);
        blend.build(a, b);
        return blended(blend, b, 0.25f);
    };
    const auto at = [](const std::vector<uint8_t> &bytes, uint32_t offset) {
        return load<uint32_t>(bytes.data() + offset);
    };

    Sprite from, to;
    to.x += 160u;
    to.y -= 80u;
    to.z = 0x100u;
    to.alpha = 0x40u;
    to.u += 32u;
    to.right = 471u;
    auto bytes = quarter(from, to);
    require(at(bytes, kVertex) == from.x + 40u && at(bytes, kVertex + 4u) == from.y - 20u, "a sprite moves");
    require(std::abs(double(at(bytes, kVertex + 8u)) - (0xffffff00u * 0.75 + 0x100u * 0.25)) < 2.0,
            "a depth uses all 32 bits");
    require(at(bytes, kColour + 12u) == 0x70u, "a colour fades");
    require(at(bytes, kTexel) == from.u + 8u, "a texture scrolls");
    require(at(bytes, kScissor) >> 16u == 501u, "a window opens");
    require(blend.stats().refusedItems == 0u, "all of it can be blended");

    to = from;
    to.x += 160u;
    to.u += 100u * 16u;
    to.farU += 100u * 16u;
    bytes = quarter(from, to);
    require(at(bytes, kVertex) == from.x + 40u && at(bytes, kTexel) == to.u, "another picture does not scroll in");
    to.x = from.x + 100u * 16u;
    bytes = quarter(from, to);
    require(at(bytes, kVertex) == from.x + 400u && at(bytes, kTexel) == from.u + 400u,
            "a piece of the screen is taken from where it is shown");
    to = from;
    to.y += 80u;
    to.farU += 60u * 16u;
    bytes = quarter(from, to);
    require(at(bytes, kVertex + 4u) == to.y && blend.stats().refusedItems == 1u,
            "a tile that wraps around is not stretched");

    to = from;
    to.x += 160u;
    to.texture = 0x2000u;
    require(at(quarter(from, to), kVertex) == to.x && blend.stats().refusedItems == 1u,
            "a sprite with another texture is another sprite");
    to = from;
    to.x += 160u;
    to.kick = 0x8000u;
    require(at(quarter(from, to), kVertex) == to.x, "so is one that draws at other vertices");
    to = from;
    to.x += 129u * 16u;
    require(at(quarter(from, to), kVertex) == to.x, "or that is somewhere else on the screen");
}

struct Box {
    uint32_t left, top, right, bottom;

    bool operator==(const Box &) const = default;
};

// A rectangle the way the game wipes one: in sprites 32 pixels wide, and one
// for the rest.
std::vector<uint32_t> strips(const Box &box, uint32_t primitive = 0x106u) {
    std::vector<uint32_t> words;
    const uint32_t sprites = (box.right - box.left + 31u) / 32u;
    tag(words, sprites * 2u + 2u, {0xeu});
    words.insert(words.end(), {primitive, 0u, 0x00u, 0u});
    for (uint32_t x = box.left; x < box.right; x += 32u) {
        words.insert(words.end(), {x * 16u | box.top << 20u, 0u, 0x05u, 0u});
        words.insert(words.end(), {std::min(x + 32u, box.right) * 16u | box.bottom << 20u, 0u, 0x05u, 0u});
    }
    words.insert(words.end(), {0u, 0u, 0x3fu, 0u});
    return words;
}
DisplayList wipe(const Box &box, uint32_t source, uint32_t primitive = 0x106u) {
    ChainWriter list;
    list.at(source).direct(strips(box, primitive));
    return DisplayList(list.chain);
}

// What the sprites of such a packet cover, if each begins where the last ended.
std::optional<Box> wiped(const std::vector<uint8_t> &bytes, size_t packet = 4u) {
    std::optional<Box> all;
    for (size_t at = packet + 32u; at + 48u <= bytes.size(); at += 32u) {
        const auto number = [&](size_t offset) { return uint32_t{load<uint16_t>(bytes.data() + at + offset)} / 16u; };
        const Box one{number(0u), number(2u), number(16u), number(18u)};
        if (all && (one.left != all->right || one.top != all->top || one.bottom != all->bottom))
            return std::nullopt;
        all = all ? Box{all->left, all->top, one.right, all->bottom} : one;
    }
    return all;
}

void wipes() {
    DisplayListBlend blend;
    const auto at = [&](float t, const Box &from, const Box &to, uint32_t primitive = 0x106u) {
        const DisplayList a = wipe(from, 0x500000u), b = wipe(to, 0x580000u, primitive);
        blend.build(a, b);
        return wiped(blended(blend, b, t));
    };
    const Box wide{100u, 40u, 180u, 200u}, narrow{120u, 60u, 140u, 240u}, away{400u, 40u, 480u, 200u};
    require(at(0.25f, wide, narrow) == Box{105u, 45u, 170u, 210u}, "fewer sprites cover the rectangle in between");
    require(at(0.25f, narrow, wide) == Box{115u, 55u, 150u, 230u}, "so do more of them");
    require(at(0.0f, wide, narrow) == wide && at(0.0f, narrow, wide) == narrow, "and all of it at the start");
    require(at(1.0f, wide, narrow) == narrow && at(1.0f, narrow, wide) == wide, "and at the end");
    require(at(0.25f, wide, away) == Box{175u, 40u, 255u, 200u}, "what is wiped goes as far as what is drawn there");
    require(blend.stats().refusedItems == 0u && blend.stats().lostRuns == 0u, "nothing of that is left alone");
    require(at(0.25f, narrow, wide, 0x146u) == wide, "but another kind of sprite is");

    // One between two characters, with packets behind it that never change.
    const auto swung = [](const Box &box, uint32_t source) {
        ChainWriter list;
        const auto fresh = [&](const DisplayList &one, uint32_t at) {
            list.at(at);
            for (const uint8_t *word = one.bytes().data(); word != one.bytes().data() + one.bytes().size(); word += 4)
                list.word(load<uint32_t>(word));
        };
        list.at(0x800000u).unpack(kMeshAt, std::array<float, 16>{}).word(kMscnt);
        fresh(wipe(box, 0u), source);
        fresh(packet({}, 0u), source + 0x100u);
        list.at(0x810000u).unpack(kMeshAt, std::array<float, 16>{}).word(kMscnt);
        return DisplayList(list.chain);
    };
    const DisplayList a = swung({200u, 60u, 300u, 170u}, 0x500000u), b = swung({160u, 146u, 260u, 230u}, 0x580000u);
    blend.build(a, b);
    require(blend.stats().lostRuns == 0u, "a sword that swings takes its rectangle along");
}

// The number of lights on an object, and in the last word its opacity.
void fades() {
    const auto look = [](uint32_t lights, float opacity, uint32_t source, uint32_t address = 0x51u) {
        ChainWriter list;
        list.at(source).unpack(address, std::array{std::bit_cast<float>(lights), 0.0f, 0.0f, opacity});
        return DisplayList(list.chain);
    };
    const DisplayList a = look(3u, 0.4f, 0x500000u), b = look(3u, 0.5f, 0x580000u), c = look(0u, 0.6f, 0x500000u);
    DisplayListBlend blend;
    blend.build(a, b);
    require(near(load<float>(blended(blend, b, 0.5f).data() + 16u), 0.45f), "what fades does so in every picture");
    require(blend.stats().refusedItems == 0u, "and that is all that changed");
    blend.build(b, c);
    const auto bytes = blended(blend, c, 0.5f);
    require(near(load<float>(bytes.data() + 16u), 0.55f) && load<uint32_t>(bytes.data() + 4u) == 0u,
            "there is nothing between two numbers of lights");
    require(blend.stats().refusedItems == 1u, "which is known");
    const DisplayList flash = look(0u, 0.8f, 0x500000u, 0x52u), glow = look(0u, 0.2f, 0x580000u, 0x52u);
    blend.build(flash, glow);
    require(near(load<float>(blended(blend, glow, 0.5f).data() + 16u), 0.5f), "an effect fades as well");
    for (const uint32_t vectors : {5u, 22u}) {
        ChainWriter dark, bright;
        dark.at(0x500000u).unpack(0x1eu, std::vector<float>(vectors * 4u, 1.0f));
        bright.at(0x580000u).unpack(0x1eu, std::vector<float>(vectors * 4u, 2.0f));
        const DisplayList x(dark.chain), y(bright.chain);
        blend.build(x, y);
        require(near(load<float>(blended(blend, y, 0.5f).data() + 4u), 1.5f), "and so do lights");
    }
}

// The pixels of an image follow in packets of their own, and may look like
// anything.
void images() {
    constexpr uint32_t kImage = 2u << 26u, kPixels = 5u;
    const auto upload = [](uint32_t pixel, uint32_t place, uint32_t source) {
        std::vector<uint32_t> pixels, sprite;
        tag(pixels, 5u, {0x5u});
        pixels.resize(kPixels * 4u, pixel);
        tag(sprite, 1u, {0x5u});
        sprite.insert(sprite.end(), {place, 0u, 0u, 0u});
        pixels.insert(pixels.end(), sprite.begin(), sprite.end());
        ChainWriter list;
        list.at(source).direct({kPixels | 0x8000u, kImage, 0u, 0u});
        list.at(source + 0x100u).direct(pixels);
        list.at(source + 0x200u).direct(sprite);
        return DisplayList(list.chain);
    };
    constexpr uint32_t kFirstPlace = 4u + 16u + 4u + kPixels * 16u + 16u, kSecondPlace = kFirstPlace + 16u + 4u + 16u;
    DisplayListBlend blend;
    const DisplayList a = upload(160u, 320u, 0x500000u), b = upload(160u, 480u, 0x580000u),
                      c = upload(176u, 640u, 0x500000u);
    require(a.items()[1].carried == kPixels * 16u && a.items()[2].carried == 0u && a.runs()[1].within &&
                !a.runs()[2].within,
            "it is known where an image ends");
    blend.build(a, b);
    auto bytes = blended(blend, b, 0.5f);
    require(load<uint32_t>(bytes.data() + kFirstPlace) == 400u && load<uint32_t>(bytes.data() + kSecondPlace) == 400u,
            "a packet behind an image is blended");
    blend.build(b, c);
    bytes = blended(blend, c, 0.5f);
    require(std::memcmp(bytes.data(), c.bytes().data(), kSecondPlace) == 0, "another image is not");
    require(load<uint32_t>(bytes.data() + kSecondPlace) == 560u, "whatever comes later");

    // DQ8 sends packets that want more than there is, and they end there.
    ChainWriter list;
    std::vector<uint32_t> words;
    tag(words, 14u, {0xeu});
    words.resize(4u * 4u);
    list.at(0x500000u).direct(words);
    list.at(0x501000u).direct(words);
    require(DisplayList(list.chain).items()[1].carried == 0u, "nothing but an image goes on");
}

std::vector<uint32_t> registers(std::initializer_list<std::pair<uint32_t, uint64_t>> values) {
    std::vector<uint32_t> words;
    tag(words, static_cast<uint32_t>(values.size()), {0xeu});
    for (const auto &[reg, value] : values)
        words.insert(words.end(), {static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32u), reg, 0u});
    return words;
}

constexpr uint32_t kSetup = kVifMscal << 24u, kMeshes = kSetup | 0x64u;

struct Actor {
    uint32_t mesh = 0u;
    Point at{};
    float lights = 0.0f;                           // how bright
    uint32_t program = 0u, set = 0u;               // which of them
    uint32_t parts = 1u;                           // that share one setup
    bool here = true;
    bool own = false;                              // brings its texture along
    float yaw = 0.0f;
    bool bone = false;                             // moves by one, not by its own matrix
    std::optional<Box> layer{};                    // so much of one is wiped, drawn in and copied
    uint32_t copies = 1u;                          // of the layer
    bool joins = false;                            // is drawn into the layer of the one before
};

// A scene the way DQ8 sends one. Programs and lights come only when they
// change; textures always, in sets that all go to the same place.
struct Stage {
    static constexpr uint32_t kTexture = 0x2a00u, kPalette = 0x3f7cu;
    static constexpr uint64_t kPicture = 0x80000u, kLayer = 0x80150u;

    std::vector<Actor> actors;
    Point eye{};
    uint32_t look = 0u;  // of the textures

    DisplayList frame(uint32_t number) const {
        ChainWriter list;
        uint32_t buffer = 0x500000u + (number & 1u) * 0x80000u, program = UINT32_MAX;
        float lights = -1.0f;
        const auto fresh = [&]() -> ChainWriter & { return list.at(buffer += 0x200u); };
        const auto upload = [&](uint32_t block, uint32_t image) {
            fresh().direct(registers({{0x50u, uint64_t{block} << 32u}, {0x51u, 0u}, {0x52u, 8u | 8ull << 32u}, {0x53u, 0u}}));
            fresh().direct({4u | 0x8000u, 2u << 26u, 0u, 0u});
            list.at(0x900000u + image * 0x100u).direct(std::vector<uint32_t>(16u, image));
        };
        const auto wipe = [&](const Box &box) {
            fresh().direct(registers({{0x4cu, kLayer}, {0x47u, 0x30002u}}));
            fresh().direct(strips(box));
            fresh().direct(registers({{0x4cu, kLayer}, {0x47u, 0x70000u}}));
            program = UINT32_MAX;
        };
        const auto copy = [&](const Box &box, uint32_t copies) {
            std::array<float, 20> corners{};
            corners[0] = static_cast<float>(box.left), corners[1] = static_cast<float>(box.top);
            corners[4] = static_cast<float>(box.right), corners[5] = static_cast<float>(box.bottom);
            fresh().direct(registers({{0x4cu, kPicture}, {0x47u, 0x3000du}}));
            list.at(0x770000u).code(dq8::test::kRectangleStart, 8u, 7u);
            for (; copies != 0u; --copies)
                fresh().unpack(0x8cu, corners).word(kSetup | dq8::test::kRectangleStart);
            fresh().direct(registers({{0x4cu, kPicture}, {0x47u, 0x70000u}}));
            program = UINT32_MAX;
        };
        fresh().word(kVifStcycl << 24u | 0x101u).unpack(0x18u, viewFrom(eye, 0.0f));
        for (uint32_t set = 0u; set < 3u; ++set) {
            upload(kTexture, look + set * 2u);
            upload(kPalette, look + set * 2u + 1u);
            const Actor *first = nullptr, *open = nullptr;  // of those in one layer
            for (const Actor &actor : actors) {
                if (!actor.joins)
                    first = &actor;
                if (!actor.here || actor.set != set)
                    continue;
                if (open && open != first) {
                    copy(*open->layer, open->copies);
                    open = nullptr;
                }
                if (actor.own)
                    upload(kTexture, 100u + actor.mesh);
                if (lights != actor.lights)
                    fresh().unpack(0x1eu, std::vector<float>(88u, lights = actor.lights));
                if (first->layer && !open)
                    wipe(*(open = first)->layer);
                fresh().unpack(0x3cu, Object{0u, actor.at, actor.yaw}.matrix()).word(kSetup);
                if (actor.bone)
                    fresh().unpack(0x380u, Object{0u, actor.at, actor.yaw}.matrix());
                fresh().unpack(0x51u, std::array{0.0f, 0.0f, 0.0f, 1.0f});
                if (program != actor.program) {
                    program = actor.program;
                    list.at(0x700000u + program * 0x1000u).code(0x64u, 8u, program);
                }
                fresh().direct(registers({{0x42u, 0x44u}, {0x47u, 0x5001bu + actor.program}}));
                for (uint32_t part = 0u; part < actor.parts; ++part) {
                    const uint32_t mesh = actor.mesh + part * 16u;
                    list.at(0x780000u + mesh * 0x100u).unpack(0x52u, std::vector<float>(12u, static_cast<float>(mesh)));
                    fresh().direct(registers({{0x06u, kTex0}})).word(kMeshes);
                    list.at(0x800000u + mesh * 0x1000u).unpack(kMeshAt, std::vector<float>(16u, static_cast<float>(mesh)))
                        .word(kMscnt);
                }
            }
            if (open)
                copy(*open->layer, open->copies);
        }
        return DisplayList(list.chain);
    }
    // Eight bits a pixel, with a palette.
    static constexpr uint64_t kTex0 = kTexture | 0x13ull << 20u | uint64_t{kPalette} << 37u | 1ull << 61u;
};

Point vector(const Draw &draw, uint32_t address) { return load<Point>(draw.setup->inputs.value[address].data()); }

// Which meshes are drawn, and where.
struct Sight {
    uint32_t mesh;
    float x;

    bool operator==(const Sight &) const = default;
};
std::vector<Sight> seen(const std::vector<Draw> &draws) {
    std::vector<Sight> all;
    for (const Draw &draw : draws)
        if (draw.start == dq8::test::kGoesOn)
            all.push_back({static_cast<uint32_t>(load<float>(draw.what.data() + 4)), vector(draw, 0x3fu)[0]});
    return all;
}
std::vector<Draw> drawn(const std::vector<uint8_t> &list) { return DisplayListModel(list).draws(); }

// What was put back is drawn as it was, and changes nothing for the others.
void requireFaithful(DisplayListBlend &blend, const DisplayList &from, const DisplayList &to, const std::string &when) {
    const auto origin = [](const std::vector<DisplayListMerge::Stretch> &stretches, uint32_t at) {
        for (const DisplayListMerge::Stretch &stretch : stretches)
            if (at >= stretch.at && at - stretch.at < stretch.size)
                return at - stretch.at + stretch.begin;
        return UINT32_MAX;
    };
    const auto compare = [&](const std::vector<Draw> &wanted, const std::vector<Draw> &there,
                             const std::vector<DisplayListMerge::Stretch> &stretches) {
        size_t found = 0u;
        for (const Draw &draw : there) {
            const uint32_t at = origin(stretches, draw.at);
            for (const Draw &one : wanted)
                if (one.at == at) {
                    require(difference(one, draw).empty(), when + ", there is another " + difference(one, draw));
                    ++found;
                }
        }
        return found;
    };
    const std::vector<Draw> newer = drawn(to.bytes());
    require(compare(newer, drawn(blend.at(1.0f)), blend.merged().newer()) == newer.size(),
            when + ", the newer list draws all it has");
    compare(drawn(from.bytes()), drawn(blend.at(0.0f)), blend.merged().older());
}

void departures() {
    Stage before, after;
    DisplayListBlend blend;
    const auto step = [&](const std::string &when) {
        const DisplayList from = before.frame(0u), to = after.frame(1u);
        blend.build(from, to);
        requireFaithful(blend, from, to, when);
        return seen(drawn(blend.at(0.5f)));
    };
    using Sights = std::vector<Sight>;
    const std::vector<Actor> three{{.mesh = 1u, .at = {0, 0, 0}},
                                   {.mesh = 2u, .at = {100, 0, 0}, .lights = 1.0f, .program = 1u},
                                   {.mesh = 3u, .at = {200, 0, 0}}};
    before.actors = after.actors = three;
    after.eye = {4, 0, 0};
    after.actors[2].at[0] = 202.0f;
    after.actors[1].here = false;
    require(step("when one leaves") == Sights{{1u, 0.0f}, {2u, 100.0f}, {3u, 201.0f}} && blend.stats().kept == 1u,
            "who leaves the screen stays until the step is over");
    for (const float t : {0.0f, 0.25f, 1.0f})
        for (const Draw &draw : drawn(blend.at(t)))
            require(near(vector(draw, 0x1cu)[0], 4.0f * t), "before the camera of that moment");

    after.actors[2].here = false;
    require(step("when two leave") == Sights{{1u, 0.0f}, {2u, 100.0f}, {3u, 200.0f}}, "and everyone who does");
    after.actors[0].here = false;
    require(step("when all leave").size() == 3u, "to the last");
    std::swap(before, after);
    require(step("when all come").size() == 3u && blend.stats().kept == 0u, "who comes is there");

    before.actors = after.actors = three;
    std::swap(after.actors[1], after.actors[2]);
    require(step("when two change turns") == Sights{{1u, 0.0f}, {3u, 200.0f}, {2u, 100.0f}},
            "one that is only drawn later is not drawn twice");
    after.actors = three;
    after.actors[1].mesh = 5u;
    after.actors[1].at[0] = 102.0f;
    require(step("with another mesh") == Sights{{1u, 0.0f}, {5u, 101.0f}, {3u, 200.0f}},
            "nor beside what takes its place, which goes on from there");
    after.actors[1].at[0] = -300.0f;
    require(step("when others come") == Sights{{1u, 0.0f}, {2u, 100.0f}, {5u, -300.0f}, {3u, 200.0f}},
            "but beside anything else");

    after.actors = three;
    after.actors[1].at[0] = 400.0f;
    require(step("when one jumps") == Sights{{1u, 0.0f}, {2u, 400.0f}, {3u, 200.0f}},
            "nobody is in two places at once");

    // Others of the same kind.
    after.actors = three;
    after.actors[1].here = false;
    after.actors.push_back({.mesh = 2u, .at = {400, 0, 0}});
    require(step("when another comes") == Sights{{1u, 0.0f}, {2u, 100.0f}, {3u, 200.0f}, {2u, 400.0f}},
            "one that is drawn at another time is another");
    for (Actor &actor : before.actors)
        actor.mesh = 7u;
    after.actors = before.actors;
    after.actors[1].here = false;
    require(step("in a row") == Sights{{7u, 0.0f}, {7u, 100.0f}, {7u, 200.0f}}, "each is told from the others");

    // A figure of four pieces, all set up alike, without any of them.
    before.actors = {{.mesh = 1u}, {.mesh = 2u}, {.mesh = 3u}, {.mesh = 4u}};
    for (uint32_t gone = 1u; gone < 16u; ++gone) {
        after.actors = before.actors;
        for (uint32_t piece = 0u; piece < 4u; ++piece)
            after.actors[piece].here = (gone >> piece & 1u) == 0u;
        require(step("without pieces") == Sights{{1u, 0.0f}, {2u, 0.0f}, {3u, 0.0f}, {4u, 0.0f}},
                "a figure stays whole, whatever leaves the screen first");
    }

    before.actors = after.actors = three;
    before.actors[1].parts = 3u;
    require(step("without details") == Sights{{1u, 0.0f}, {2u, 100.0f}, {18u, 100.0f}, {34u, 100.0f}, {3u, 200.0f}},
            "a part stays with the rest");
    after.actors[1].lights = 2.0f;
    require(step("in more light").size() == 5u, "also when that changes");
    after.actors[1].lights = std::numeric_limits<float>::infinity();
    require(step("in another light").size() == 3u, "unless it does so all at once");
    before.actors = after.actors = three;
    before.actors[0].lights = before.actors[2].lights = 3.0f;
    after.actors[0].lights = after.actors[2].lights = 5.0f;
    after.actors[1].here = false;
    step("while the light changes");
    for (const Draw &draw : drawn(blend.at(0.5f)))
        require(vector(draw, 0x1eu)[0] == (vector(draw, 0x3fu)[0] == 100.0f ? 1.0f : 4.0f),
                "it does so for everyone behind as well");

    // A fast one, whose mesh changes on the way to that of somebody else.
    Stage run{.actors = {{.mesh = 1u},
                         {.mesh = 2u, .at = {100, 0, 0}},
                         {.mesh = 5u, .at = {-300, 0, 0}, .set = 1u},
                         {.mesh = 2u, .at = {-500, 0, 0}, .set = 1u}}};
    const DisplayList first = run.frame(0u);
    run.actors[1].at[0] = 190.0f;
    const DisplayList second = run.frame(1u);
    run.actors[1] = {.mesh = 5u, .at = {280, 0, 0}};
    blend.build(first, second);
    blend.build(second, run.frame(2u));
    require(seen(drawn(blend.at(0.5f))) == Sights{{1u, 0.0f}, {5u, 280.0f}, {5u, -300.0f}, {2u, -500.0f}},
            "how fast it was tells that it is the same");

    before.actors = after.actors = three;
    after.actors[1].here = false;
    after.look = 10u;
    require(step("with other textures").size() == 2u, "nobody stays whose texture is gone");
    after.look = 0u;
    before.actors[1].own = true;
    require(step("with its own texture").size() == 2u, "or was only there for them");
}

// A piece of a figure that has left the screen goes on with the others, even
// when they turn. What is alone goes on as it did, and what stands stays.
void companions() {
    const auto stage = [](float figure, float yaw, float alone) {
        const Point beside{figure + 4.0f * std::cos(yaw), 0, -4.0f * std::sin(yaw)};
        return Stage{.actors = {{.mesh = 1u, .at = {8, 0, 3}},
                                {.mesh = 2u, .at = {figure, 0, 0}, .yaw = yaw},
                                {.mesh = 3u, .at = beside, .yaw = yaw},
                                {.mesh = 4u, .at = beside, .yaw = yaw, .bone = true},
                                {.mesh = 5u, .at = {alone, 0, 0}},
                                {.mesh = 6u, .at = {900, 0, 0}}}};
    };
    const Stage last = stage(14.0f, 0.5f, 520.0f);
    Stage left = last;
    for (const size_t gone : {0u, 2u, 3u, 4u})
        left.actors[gone].here = false;
    const DisplayList first = stage(0.0f, 0.0f, 500.0f).frame(0u), second = stage(6.0f, 0.0f, 510.0f).frame(1u);
    DisplayListBlend blend;
    blend.build(first, second);
    blend.build(second, left.frame(2u));
    requireFaithful(blend, second, left.frame(2u), "on the way");

    const std::vector<Draw> there = drawn(blend.at(1.0f));
    require(seen(there).size() == 6u, "nobody is left behind");
    size_t next = 0u;
    for (const Draw &draw : there) {
        if (draw.start != dq8::test::kGoesOn)
            continue;
        const Actor &actor = last.actors[next++];
        const std::array<float, 16> wanted = Object{0u, actor.at, actor.yaw}.matrix();
        for (const uint32_t row : {0u, 1u, 2u, 3u}) {
            const Point there = {wanted[row * 4u], wanted[row * 4u + 1u], wanted[row * 4u + 2u]};
            require(near(vector(draw, 0x3cu + row), there), "piece " + std::to_string(actor.mesh) + " is at " +
                                                                text(vector(draw, 0x3cu + row)) + ", not " + text(there));
            if (actor.bone)
                require(near(load<Point>(draw.memory->inputs.value[0x380u + row].data()), there), "and so are its bones");
        }
    }
    blend.build(second, left.frame(2u));
    require(seen(drawn(blend.at(0.5f)))[4] == Sight{5u, 510.0f}, "after a cut there is no telling how it moved");
}

// A character is drawn into a layer: a rectangle of that is wiped before, and
// copied to the picture after, more than once for an outline. Some are drawn
// together. Whoever goes, all of this has to stay together.
void layers() {
    DisplayListBlend blend;
    const auto edges = [](const Box &box) {
        return std::array{static_cast<float>(box.left), static_cast<float>(box.top), static_cast<float>(box.right),
                          static_cast<float>(box.bottom)};
    };
    // `parting`: nobody comes while others go, so there is room for everyone.
    const auto check = [&](const Stage &before, const Stage &after, const std::string &when, bool parting) {
        const DisplayList from = before.frame(0u), to = after.frame(1u);
        blend.build(from, to);
        requireFaithful(blend, from, to, when);
        const auto figureOf = [&](size_t who) {
            while (before.actors[who].joins)
                --who;
            return who;
        };
        struct Figure {
            bool then = false, now = false;
            std::vector<size_t> all;
        };
        std::map<size_t, Figure> figures;
        for (size_t i = 0u; i < before.actors.size(); ++i) {
            const bool then = before.actors[i].here, now = after.actors[i].here;
            if (!before.actors[figureOf(i)].layer || (!then && !now))
                continue;
            Figure &figure = figures[figureOf(i)];
            figure.then |= then;
            figure.now |= now;
            figure.all.push_back(i);
        }
        for (const float t : {0.0f, 0.3f, 0.9f, 1.0f}) {
            std::optional<Box> clean;
            std::vector<size_t> inside;
            std::map<size_t, uint32_t> copies;
            bool open = false;
            for (const Draw &draw : drawn(blend.at(t))) {
                if (draw.start == dq8::test::kPacketDraw) {
                    clean = wiped(draw.what, 0u);
                    inside.clear();
                    open = true;
                } else if (draw.start == dq8::test::kGoesOn) {
                    const uint32_t mesh = static_cast<uint32_t>(load<float>(draw.what.data() + 4)) % 16u;
                    size_t who = 0u;
                    while (before.actors[who].mesh != mesh || !near(before.actors[who].at, vector(draw, 0x3fu)))
                        ++who;
                    if (!open) {
                        clean.reset();
                        inside.clear();
                    }
                    if (inside.empty() || inside.back() != who)
                        inside.push_back(who);
                } else if (draw.start == dq8::test::kRectangleStart) {
                    open = false;
                    const std::string at = when + " at " + std::to_string(t);
                    const Point begin = load<Point>(draw.memory->inputs.value[0x8cu].data()),
                                end = load<Point>(draw.memory->inputs.value[0x8du].data());
                    const std::array copied{begin[0], begin[1], end[0], end[1]};
                    for (size_t edge = 0u; edge < 4u; ++edge)
                        require(clean && near(edges(*clean)[edge], copied[edge], 1.0f), at + ", only what was wiped is copied");
                    if (!parting)
                        continue;
                    const size_t first = figureOf(inside.at(0u));
                    const Figure &figure = figures.at(first);
                    ++copies[first];
                    const std::string whose = at + ", the layer of " + std::to_string(first);
                    require(inside == figure.all, whose + " has everyone who belongs there");
                    const auto x = edges(*(figure.then ? before : after).actors[first].layer),
                               y = edges(*(figure.now ? after : before).actors[first].layer);
                    for (size_t edge = 0u; edge < 4u; ++edge)
                        require(near(copied[edge], x[edge] * (1.0f - t) + y[edge] * t, 0.1f), whose + " is copied where it belongs");
                }
            }
            if (!parting)
                continue;
            require(copies.size() == figures.size(), when + ", everyone is copied");
            for (const auto &[first, count] : copies)
                require(count == (figures.at(first).now ? after : before).actors[first].copies,
                        when + ", " + std::to_string(first) + " is copied as often as it was");
        }
    };

    // The rectangle of the second comes closer to where that of the first was.
    Stage before{.actors = {{.mesh = 1u, .layer = Box{324u, 0u, 512u, 448u}},
                            {.mesh = 2u, .layer = Box{239u, 0u, 512u, 176u}}}};
    Stage after = before;
    after.actors[0].here = false;
    after.actors[1].layer = Box{450u, 0u, 512u, 116u};
    check(before, after, "when a figure leaves", true);

    // Three figures of two pieces each, all different or all alike.
    Random random(3u);
    for (int round = 0; round < 2000; ++round) {
        const std::string when = "in round " + std::to_string(round);
        const bool parting = round < 1000;
        const uint32_t kinds = random(), dark = random();
        before.actors.clear();
        for (uint32_t i = 0u; i < 6u; ++i) {
            Actor actor{.mesh = round % 2 == 0 ? i : i % 2u, .at = {static_cast<float>(i / 2u) * 100.0f, 0, 0}};
            actor.lights = static_cast<float>(dark >> i / 2u & 1u);
            actor.program = kinds >> actor.mesh & 1u;
            actor.parts = 1u + (kinds >> (actor.mesh + 8u) & 1u);
            actor.bone = (kinds >> (actor.mesh + 16u) & 1u) != 0u;
            if (random() % 4u != 0u) {
                const uint32_t left = random() % 400u, top = random() % 300u, width = 20u + random() % 100u;
                actor.layer = Box{left, top, left + width, top + 20u + random() % 100u};
                actor.copies = 1u + random() % 3u;
            }
            actor.joins = i != 0u && random() % 3u == 0u;
            before.actors.push_back(actor);
        }
        after = before;
        for (Actor &actor : after.actors) {
            const uint32_t x = random() % 60u, y = random() % 60u;
            if (actor.layer)
                actor.layer = Box{actor.layer->left + x, actor.layer->top + y, actor.layer->right + x, actor.layer->bottom + y};
            if (random() % 3u == 0u)
                actor.copies = 1u + random() % 3u;
            actor.here = random() % 3u != 0u;
        }
        for (Actor &actor : before.actors)
            actor.here = parting || random() % 3u != 0u;
        check(before, after, when, parting);
        check(after, before, when + " backwards", parting);
    }
}

// A list of pieces that each have their own address, so the same letter in two
// lists is the same thing.
DisplayList spelled(std::string_view pieces) {
    constexpr uint32_t kOneByOne = kVifStcycl << 24u | 0x101u, kFilling = kVifStcycl << 24u | 0x401u;
    ChainWriter list;
    for (const char piece : pieces) {
        const uint32_t source = 0x800000u + static_cast<uint32_t>(piece) * 0x1000u;
        const std::vector<float> values(88u, static_cast<float>(piece));
        const std::span value(values);
        const auto mesh = [&]() -> ChainWriter & {
            return list.at(source + 0x800u).unpack(kMeshAt, value.first(16u)).word(kMscnt);
        };
        const auto upload = [&](uint32_t block) {
            std::vector<uint32_t> words = registers({{0x50u, uint64_t{block} << 32u}, {0x53u, 0u}});
            words.insert(words.end(), {1u | 0x8000u, 2u << 26u, 0u, 0u});
            words.resize(words.size() + 4u, static_cast<uint32_t>(piece));
            list.direct(words);
        };
        list.at(source);
        switch (piece) {
        // Setups of objects, a hundred units apart.
        case '1': case '2': case '3': case '4':
            list.word(kOneByOne).unpack(0x3cu, Object{0u, {value[0] * 100.0f, 0, 0}}.matrix()).word(kSetup);
            break;
        // One next to the second, but nothing about it is alike.
        case '5':
            list.word(kOneByOne).unpack(0x3cu, Object{0u, {'2' * 100.0f + 20.0f, 0, 0}}.matrix())
                .unpack(0x2au, value.first(8u)).word(kSetup).word(kMeshes);
            list.at(source + 0x800u).unpack(kMeshAt, value.first(32u)).word(kMscnt);
            break;
        // Parts of the last one; the last three without a start, without a
        // packet, and with data filled in from then on.
        case 'a': case 'b': case 'c': case 'd':
            list.direct(registers({{0x06u, Stage::kTex0}})).word(kMeshes);
            mesh();
            break;
        case 'e': mesh(); break;
        case 'f':
            list.unpack(0x52u, value.first(4u)).word(kMeshes);
            mesh();
            break;
        case 'g':
            list.direct(registers({{0x06u, Stage::kTex0}})).word(kMeshes);
            mesh().word(kFilling);
            break;
        case 'r': list.unpack(0x8cu, value.first(20u)).word(kSetup | 0x12cu); break;
        case 'p': list.direct(registers({{0x00u, 6u}, {0x05u, 0u}, {0x05u, 0x100010u}})); break;
        case 's': case 'S':
            list.direct(registers({{0x00u, uint64_t(piece)}, {0x01u, uint64_t(piece)}, {0x08u, uint64_t(piece)},
                                   {0x14u, uint64_t(piece)}, {0x42u, uint64_t(piece)}, {0x4cu, uint64_t(piece)}}));
            break;
        case 'P': case 'Q': list.code(0x64u, 8u, static_cast<uint32_t>(piece)); break;
        case 'L': case 'N': list.unpack(0x1eu, value); break;
        case 'M': list.unpack(0x1eu, value.first(20u)); break;
        case 'K': list.unpack(0x3bu, value.first(20u)); break;
        case 'I': list.unpack(0x2au, value.first(8u)); break;
        case 'J': list.word(kOneByOne).unpack(0x2au, value.first(8u)); break;
        case 'V': list.unpack(0x2cu, value.first(8u)); break;
        case 'F': list.direct(registers({{0x4cu, Stage::kLayer}})); break;  // where the next one goes, too
        case 'T': case 't': upload(Stage::kTexture); break;
        case 'U': case 'u': upload(Stage::kPalette); break;
        case 'w': list.direct(registers({{0x53u, 0u}})); break;
        case 'm': list.direct(registers({{0x53u, 2u}})); break;
        case 'x': list.direct({1u | 0x8000u, 2u << 26u, 0u, 0u}); break;
        case 'y': list.direct({1u, 2u, 3u, 4u}); break;
        case 'n': list.word(kVifStmask << 24u).word(0u); break;
        case 'o': list.unpack(0x2au, value.first(4u)).word(kSetup | 0x700u); break;
        default: throw std::runtime_error("no such piece");
        }
    }
    return DisplayList(list.chain);
}

void whatCanStay() {
    DisplayListBlend blend;
    const auto kept = [&](std::string_view before, std::string_view after) {
        const DisplayList from = spelled(before), to = spelled(after);
        blend.build(from, to);
        requireFaithful(blend, from, to, std::string(before) + " and " + std::string(after));
        return blend.stats().kept == 1u;
    };
    require(kept("1a2b3c", "1a3c") && !kept("1a3c", "1a2b3c"), "what is gone stays");
    require(kept("s1aS2b3c", "s1a3c") && kept("S1a2b3c", "s1a3c"), "whatever state it leaves or counts on");
    require(kept("P1aQ2b3c", "P1a3c") && kept("Q1a2b3c", "P1a3c"), "and whatever program");
    require(kept("1aN2b3c", "L1a3c") && kept("I1a2b3c", "1a3c") && kept("LM1a2b3c", "N1a3c") &&
                kept("VI1a2b3c", "1a3c"),
            "or inputs");
    require(kept("1a2gJI3c", "1aI3c") && kept("I1g2b3c", "1g3c") && kept("1agI3c", "1aI3c"), "however those come in");
    require(kept("1a2bx3c", "1a3c"), "what came for the next one does not matter");

    require(kept("1a2mb3c", "1a3c") && !kept("1a2wb3c", "1a3c") && !kept("1a2xyb3c", "1a3c"),
            "it may copy what is on the screen, but bring nothing");
    require(!kept("1a2nb3c", "1a3c") && !kept("1a2ob3c", "1a3c"), "nor do anything unknown");
    require(kept("TU1a2b3c", "TU1a3c") && !kept("TU1a2b3c", "tU1a3c") && !kept("UT1a2b3c", "uT1a3c"),
            "its texture and palette have to be there");
    require(kept("T1aF2f3c", "T1a3c") && !kept("T1aF2f3c", "t1a3c") && kept("TF1a2f3c", "TF1a3c") &&
                !kept("TF1a2f3c", "tF1a3c"),
            "and it does not draw over a newer one");
    require(kept("1axy2f3c", "1axy3c") && !kept("1ax2fy3c", "1axy3c"), "it does not come between an image and its pixels");

    require(kept("1ab3c", "1a3c") && kept("1abc", "1ac"), "a part goes with the setup before it");
    require(!kept("1ae3c", "1a3c"), "but not with the start of another");
    require(!kept("1aKdb3c", "2aKd3c"), "nor with another setup, whatever became of its inputs");
    require(!kept("1a2bc", "1ac"), "and no setup comes between another and its parts");
    require(kept("1a2rb3c", "1a3c") && kept("1a2pb3c", "1a3c") && kept("1a2b3c", "1a4d3c"),
            "what lies flat on the screen stays, and so does an object beside a new one");
    require(!kept("1a2rb3c", "1a4d3c") && !kept("1a2pb3c", "1a4d3c") && !kept("1ab3c", "1a4d3c") &&
                !kept("1a2b3c", "1a53c"),
            "but nothing that the new one may stand for");

    const auto light = [&](std::string_view before, std::string_view after) {
        kept(before, after);
        return vector(drawn(blend.at(0.5f)).back(), 0x1eu)[0];
    };
    require(light("LP1a", "NP1a") == ('L' + 'N') / 2.0f, "lights change");
    require(light("LP1a", "NP2b") == 'N', "but do not go on to somebody else");
}

// Whoever comes and goes, in between everyone is drawn once.
void comingsAndGoings() {
    Random random(5u);
    const auto one = [&](uint32_t in) { return random() % in == 0u; };
    DisplayListBlend blend;
    uint32_t kept = 0u;
    for (int round = 0; round < 400; ++round) {
        // Who goes just when their like comes may have jumped, and a part that
        // does may be the other's.
        const bool arrivals = round % 2 == 0;
        Stage before;
        for (uint32_t i = 0u; i < 9u; ++i)
            before.actors.push_back({.mesh = arrivals ? i : random() % 4u, .at = {i * 100.0f, 0, 0},
                                     .lights = random() % 3u * 1.0f, .program = random() % 2u, .set = i / 3u,
                                     .parts = 1u + random() % 3u, .here = !one(3u)});
        Stage after = before;
        after.eye[0] = 3.0f;
        for (Actor &actor : after.actors) {
            if (one(3u))
                actor.here = arrivals && !actor.here;
            else if (!arrivals && one(3u))
                actor.parts = 1u;
            actor.at[1] = static_cast<float>(random() % 5u);
        }
        if (arrivals) {
            const uint32_t turn = random() % 3u * 3u;
            after.actors[turn].at = before.actors[turn].at;
            after.actors[turn + 1u].at = before.actors[turn + 1u].at;
            std::swap(after.actors[turn], after.actors[turn + 1u]);
        }
        // Some are on the move already.
        Stage earlier = before;
        for (Actor &actor : earlier.actors)
            actor.at[1] = static_cast<float>(random() % 3u);
        const DisplayList first = earlier.frame(1u), from = before.frame(0u), to = after.frame(1u);
        blend.build(first, from);
        blend.build(from, to);
        const std::string when = "in round " + std::to_string(round);
        requireFaithful(blend, from, to, when);
        const std::vector<Draw> start = drawn(blend.at(0.0f));
        for (const Draw &wanted : drawn(from.bytes()))
            if (wanted.start == dq8::test::kGoesOn)
                require(std::count_if(start.begin(), start.end(),
                                      [&](const Draw &draw) { return difference(wanted, draw).empty(); }) == 1,
                        when + ", everyone who was there is");
        kept += blend.stats().kept;
    }
    require(kept > 400u, "enough of them did go");
}

// Inputs the microcode takes for something other than a place or a colour.
void leftAlone() {
    for (const auto &[address, vectors] : {std::pair{0x4cu, 4u}, {0x52u, 3u}, {0x56u, 3u}, {0x62u, 2u},
                                           {kMeshAt, 4u}}) {
        const std::vector<float> a(vectors * 4u, 1.0f), b(vectors * 4u, 2.0f);
        ChainWriter from, to;
        from.at(0x500000u).unpack(address, a);
        to.at(0x580000u).unpack(address, b);
        const DisplayList x(from.chain), y(to.chain);
        DisplayListBlend blend;
        blend.build(x, y);
        require(blend.still(), "inputs at " + std::to_string(address) + " are not blended");
    }
    // Water that wraps around does not flow back.
    const auto phase = [](float value, uint32_t source) {
        ChainWriter list;
        list.at(source).unpack(0x384u, std::array{value, 0.5f, 0.0f, 1.0f});
        return DisplayList(list.chain);
    };
    const DisplayList a = phase(6.0f, 0x500000u), b = phase(6.2f, 0x580000u), c = phase(0.1f, 0x500000u);
    DisplayListBlend blend;
    blend.build(a, b);
    require(near(load<float>(blended(blend, b, 0.5f).data() + 4u), 6.1f), "a phase goes on");
    blend.build(b, c);
    require(blend.still(), "and starts over at once");
}

// Whatever the game may send, only what was found is written.
void nonsense() {
    Random random(8u);
    Scene scene;
    for (uint32_t i = 0u; i < 6u; ++i)
        scene.objects.push_back({0x800000u + (i % 4u) * 0x1000u, {float(i) * 30.0f, 0.0f, 0.0f}});
    Stage stage;
    for (uint32_t i = 0u; i < 5u; ++i)
        stage.actors.push_back({.mesh = i, .at = {i * 10.0f, 0, 0}, .set = i / 2u, .parts = 2u, .bone = i % 2u != 0u});
    const auto good = [&](int kind, uint32_t side) {
        switch (kind) {
        case 0:
            scene.objects[random() % 6u].at[2] += 1.0f;
            return scene.frame(side);
        case 1: return packet({.x = 1600u + side, .alpha = random() % 256u}, side * 64u);
        case 2: return wipe({100u, 100u, 140u + random() % 100u, 200u}, side * 64u);
        default:
            stage.actors[random() % 5u].here = random() % 2u == 0u;
            for (Actor &actor : stage.actors)
                actor.at[2] += 1.0f;
            return stage.frame(side);
        }
    };
    for (int round = 0; round < 6000; ++round) {
        std::array<std::shared_ptr<DmaChain>, 3> chains;
        for (uint32_t side = 0u; side < 3u; ++side)
            chains[side] = std::make_shared<DmaChain>(*good(round % 4, side).chain());
        for (uint32_t flips = random() % (round % 4 < 3 ? 9u : 30u); flips != 0u; --flips) {
            auto &data = chains[random() % 3u]->data;
            data[random() % data.size()] = static_cast<uint8_t>(random());
        }
        if (random() % 4u == 0u)
            chains[random() % 3u]->data.resize(random() % 200u);
        const DisplayList first(chains[0]), from(chains[1]), to(chains[2]);
        DisplayListBlend blend;
        blend.build(first, from);
        blend.build(from, to);
        const std::vector<uint8_t> bytes = blended(blend, to, 0.5f);
        require(bytes.size() == to.bytes().size(), "a chain keeps its length");
        size_t at = 0u;
        for (const DisplayList::Item &item : to.items()) {
            require(std::memcmp(bytes.data() + at, to.bytes().data() + at, item.offset - at) == 0, "and its codes");
            at = item.offset + item.size;
        }
        require(std::memcmp(bytes.data() + at, to.bytes().data() + at, bytes.size() - at) == 0, "and its end");
    }
}

struct Kept final : GuestFrameSink {
    std::vector<std::shared_ptr<const GuestFrame>> frames;
    uint32_t drawn = 0u;
    void guestFrame(const std::shared_ptr<const GuestFrame> &frame) override { frames.push_back(frame); }
    void guestFrameDrawn() override { ++drawn; }
};

void framesOnTheirWay() {
    GSRegisters registers{};
    registers.dispfb1 = 0x9070u;
    registers.vsyncTick = 1234u;
    Kept kept;
    GuestFrameTap tap(registers, {&kept});
    const std::vector<uint8_t> copy(2192u, 7u), picture(974928u, 9u), palette(1024u, 5u);
    tap.gsRegister(0x40u, 1u);
    tap.path3Packet(copy.data(), 2192u);
    tap.gsRegister(0x4cu, 2u);
    tap.imageUpload(1u, 2u, 3u, 4u, palette.data(), 1024u);
    tap.gsRegister(0x4cu, 3u);
    tap.gsRegister(0x4du, 4u);
    tap.path3Packet(picture.data(), 974928u);
    ChainWriter list;
    list.at(0x500000u).unpack(0x18u, viewFrom({1, 2, 3}, 0.5f));
    tap.vif1Chain(list.chain);
    tap.vif1ChainDone();
    tap.vif1Chain(list.chain);

    require(kept.frames.size() == 2u && kept.drawn == 1u, "every chain is a frame");
    const GuestFrame &frame = *kept.frames[0];
    require(frame.show.size() == 4u && frame.prepare.size() == 2u && frame.prepare[1].address == 0x4du,
            "registers after the last packet belong to the coming scene");
    require(frame.show[1].data == copy && frame.show[3].values == std::array<uint64_t, 4>{1u, 2u, 3u, 4u},
            "packets and uploads are kept");
    require(frame.pictureBytes == 974928u && frame.tick == 1234u && frame.display.dispfb1 == 0x9070u,
            "a movie's pictures are only counted");
    require(kept.frames[1]->show.empty() && kept.frames[1]->pictureBytes == 0u, "the next frame starts empty");

    std::FILE *file = std::tmpfile();
    require(file != nullptr, "there is room for a temporary file");
    require(writeGuestFrame(file, frame, palette) && writeGuestFrame(file, *kept.frames[1]), "frames are written");
    const long length = std::ftell(file);
    std::rewind(file);
    std::vector<uint8_t> hardware, none(1u);
    const auto back = readGuestFrame(file, &hardware), second = readGuestFrame(file, &none);
    require(back && second && !readGuestFrame(file), "and as many read back");
    require(hardware == palette && none.empty(), "with what was put beside them");
    require(back->tick == frame.tick && back->pictureBytes == frame.pictureBytes && back->display == frame.display &&
                back->show.size() == 4u && back->show[1].data == copy && back->show[3].data == palette &&
                back->prepare[1].address == 0x4du && back->prepare[1].values[0] == 4u &&
                back->chain->data == list.chain->data && back->chain->pieces.size() == 1u &&
                back->chain->pieces[0].source == 0x500000u,
            "the same");
    std::fseek(file, 0, SEEK_SET);
    std::fputc('?', file);
    std::fseek(file, 0, SEEK_SET);
    require(!readGuestFrame(file), "another kind of file is none");
    std::fseek(file, length - 1, SEEK_SET);
    require(!readGuestFrame(file), "nor is the end of one");
    std::fclose(file);
}

// How the game puts a finished scene on screen: a few registers, then a packet
// with a sprite for every 16 columns.
struct Shown {
    using Kind = GuestFrame::Event::Kind;
    std::map<uint32_t, uint64_t> before{
        {0x4cu, 0x1080070u}, {0x18u, 0x720000007000u}, {0x40u, 0x1bf000001ff0000u}, {0x1au, 0u}, {0x45u, 0u}};
    std::map<uint32_t, uint64_t> inside{{0x42u, 0x8000000064u}, {0x47u, 0x20002u}, {0x06u, 0xe64020000u},
                                        {0x14u, 0x201u},        {0x1bu, 0x110u},   {0x00u, 6u}};
    uint32_t sprites = 32u, kick = 0x05u;
    uint32_t texels = 0u;  // from where they would be, in sixteenths
    GuestDisplay display{0x7f23u, 1u, 0x80000009070u, 0x1be1ff00000002u, 0x9070u, 0x1bf1ff00000002u, 0u};

    GuestFrame frame() const {
        GuestFrame frame;
        frame.display = display;
        for (const auto &[address, value] : before)
            frame.show.push_back({Kind::Register, address, {value}, {}});
        std::vector<uint64_t> words;
        const auto write = [&](uint32_t address, uint64_t value) { words.insert(words.end(), {value, address}); };
        for (const auto &[address, value] : inside)
            write(address, value);
        for (uint32_t corner = 0u; corner < sprites * 2u; ++corner) {
            const uint32_t x = (corner + 1u) / 2u * 256u, y = corner % 2u * 448u * 16u;
            write(0x03u, (x + texels) | y << 16u);
            write(kick, (x + 0x7000u) | uint64_t(y + 0x7200u) << 16u);
        }
        words.insert(words.begin(), {words.size() / 2u | 0x8000u | 1ull << 60u, 0xeu});
        GuestFrame::Event packet;
        packet.data.resize(words.size() * sizeof(uint64_t));
        std::memcpy(packet.data.data(), words.data(), packet.data.size());
        frame.show.push_back(packet);
        return frame;
    }
    std::optional<uint32_t> from() const { return copiedFrom(frame()); }
};

void scenesOnScreen() {
    const Shown game;
    require(game.from() == 0u, "the game copies the first buffer");
    Shown other = game;
    other.inside[0x06u] |= 0x800u;
    require(other.from() == 64u, "or another one");

    const auto refused = [&](const std::string &what, const auto &change) {
        Shown shown = game;
        change(shown);
        require(!shown.from(), "not a plain copy: " + what);
    };
    refused("blended", [](Shown &s) { s.inside[0x1bu] |= 0x40u; });
    refused("filtered", [](Shown &s) { s.inside[0x14u] |= 0x20u; });
    refused("with an alpha test", [](Shown &s) { s.inside[0x47u] |= 1u; });
    refused("with a depth test", [](Shown &s) { s.inside[0x47u] = 0x50002u; });
    refused("multiplied by a colour", [](Shown &s) { s.inside[0x06u] &= ~0x800000000ull; });
    refused("from a buffer of another width", [](Shown &s) { s.inside[0x06u] ^= 0x4000u; });
    refused("from within a page", [](Shown &s) { s.inside[0x06u] |= 1u; });
    refused("triangles", [](Shown &s) { s.inside[0x00u] = 3u; });
    refused("fogged", [](Shown &s) { s.inside[0x1bu] |= 0x20u; });
    refused("dithered", [](Shown &s) { s.before[0x45u] = 1u; });
    refused("with bits masked", [](Shown &s) { s.before[0x4cu] |= 0xff00000000u; });
    refused("into a buffer that is not on screen", [](Shown &s) { s.before[0x4cu] ^= 0x10u; });
    refused("of half a pixel aside", [](Shown &s) { s.texels = 8u; });
    refused("of a pixel aside", [](Shown &s) { s.texels = 16u; });
    refused("of a part", [](Shown &s) { s.sprites = 31u; });
    refused("less than there is on screen", [](Shown &s) { s.display.display2 = 0x1c01ff00000002u; });
    refused("with an origin nobody knows", [](Shown &s) { s.before.erase(0x18u); });
    refused("not drawn at all", [](Shown &s) { s.kick = 0x0du; });
    refused("with nothing on screen", [](Shown &s) { s.display.pmode = 0u; });

    // As at the start of a battle, when the game takes the picture back first.
    GuestFrame frame = game.frame();
    const GuestFrame::Event earlier{Shown::Kind::Packet, 0u, {}, std::vector<uint8_t>(80u)};
    frame.show.insert(frame.show.begin(), earlier);
    require(copiedFrom(frame) == 0u, "a packet before it does not matter");
    std::swap(frame.show[0], frame.show[frame.show.size() - 2u]);
    require(!copiedFrom(frame), "but it may have changed any register");
    frame.show = {earlier};
    require(!copiedFrom(frame), "a packet that draws nothing copies nothing");
    frame.show.clear();
    require(!copiedFrom(frame), "nor does no packet");

    const GuestDisplay moved = shownFrom(3u, game.display);
    require(moved.dispfb1 == 0x80000009003u && moved.dispfb2 == 0x9003u && moved.display1 == game.display.display1 &&
                moved.pmode == game.display.pmode,
            "only the buffer changes");
}

} // namespace

int main() try {
    readsAChain();
    cameraAndObjects();
    rightCounterparts();
    jumpsAndCuts();
    packets();
    wipes();
    fades();
    images();
    departures();
    companions();
    layers();
    whatCanStay();
    comingsAndGoings();
    leftAlone();
    nonsense();
    framesOnTheirWay();
    scenesOnScreen();
    std::puts("PASS: in-between frames");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
