// Draws a frame of DQ8 as of a moment between the frame before it and itself.
//
// The game sends its scene as one VIF1 chain a frame: meshes by reference, and
// matrices, lights and GS packets written afresh. Between two frames only the
// matrices and a few coordinates change, so putting blended ones into the
// newer chain and drawing it again gives the picture in between, with every
// effect the game applies to it.
#pragma once

#include "gfx/inbetween/display_list.h"
#include "gfx/inbetween/display_list_merge.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace dq8::gfx {

class DisplayListBlend {
public:
    struct Stats {
        uint32_t pairedRuns = 0u;
        uint32_t lostRuns = 0u;     // of the newer list, without a counterpart
        uint32_t kept = 0u;         // times something only the older list drew was put back
        uint32_t values = 0u;       // blended words
        uint32_t matrices = 0u;
        uint32_t refusedItems = 0u; // differ in something that cannot be blended
        uint32_t jumps = 0u;        // matrices that put their object elsewhere
        uint32_t largestGap = 0u;   // runs squared, the matcher's worst case
        float cameraTurn = 0.0f;    // degrees
        float cameraTravel = 0.0f;
    };

    // Finds what of `from` each part of `to` corresponds to. Neither is needed
    // afterwards. When `from` is the last call's `to`, how things moved before
    // tells what is fast from what was put somewhere else.
    void build(const DisplayList &from, const DisplayList &to);

    // The chain that draws the scene as of `t`, 0 for `from` and 1 for `to`. It
    // is good until the next call.
    const std::vector<uint8_t> &at(float t);

    // Nothing moved: every picture in between looks like `to`.
    bool still() const;
    // The camera jumped, so there is nothing in between.
    bool cut() const { return m_cut; }
    const Stats &stats() const { return m_stats; }
    const DisplayListMerge &merged() const { return m_merge; }

private:
    struct Word {
        uint32_t offset, from, to;
    };
    struct Matrix {
        uint32_t offset;
        std::array<float, 20> from, to;
    };
    // What a picture in between has to have written, and where.
    struct Values {
        std::vector<Word> floats;    // one float
        std::vector<Word> pairs;     // two 16-bit numbers: GS X and Y, U and V
        std::vector<Word> bytes;     // four 8-bit numbers: a colour
        std::vector<Word> depths;    // one 32-bit number
        std::vector<Matrix> views;   // rigid, with the eye behind it
        std::vector<Matrix> models;  // axes and a position

        void clear();
        size_t size() const;
    };
    // What a run without a fixed address is recognised by.
    struct Place {
        enum class Space : uint8_t { None, World, Screen } space = Space::None;
        std::array<float, 3> at{};
    };
    struct Token {
        uint64_t content = 0u;
        uint64_t strips = 0u; // the same for any rectangle that is wiped alike
        Place place{};
        bool mesh = false;
        bool lights = false;
        uint32_t object = 0u; // the address of a mesh of it that both lists have
        uint32_t model = 0u;  // the next run with a model matrix
    };
    struct Slot {
        uint32_t source = 0u;
        uint32_t inFrom = 0u, inTo = 0u; // how often it occurs
        uint32_t from = 0u, to = 0u;     // the last run there
    };
    // Whether a run's address is in both lists.
    enum class Fixed : uint8_t { No, Yes, MeshDrawnOnce };
    using Point = std::array<float, 3>;
    // Three axes and a position, before and after.
    struct Step {
        std::array<float, 16> from, to;
    };

    // What each run goes with, if anything.
    struct Objects {
        std::vector<uint32_t> models; // the run with the model matrix
        std::vector<uint32_t> layers; // the run that wipes the layer
        bool onlyLayer(uint32_t run) const {
            return models[run] == DisplayListMerge::kNone && layers[run] != DisplayListMerge::kNone;
        }
    };

    static void findObjects(const DisplayList &list, Objects &objects);
    bool sameModel(const DisplayList &from, const DisplayList &to, uint32_t fromModel, uint32_t toModel) const;
    bool sameObject(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun) const {
        return !m_from.onlyLayer(fromRun) && !m_to.onlyLayer(toRun) &&
               sameModel(from, to, m_from.models[fromRun], m_to.models[toRun]);
    }
    bool sameLayer(uint32_t fromRun, uint32_t toRun) const {
        return m_from.onlyLayer(fromRun) && m_to.onlyLayer(toRun) &&
               m_layers[m_to.layers[toRun]] == m_from.layers[fromRun];
    }
    float reach(uint32_t fromItem) const;
    Slot &slot(uint32_t source);
    void anchorSetup(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun);
    void findAnchors(const DisplayList &from, const DisplayList &to);
    void align(const DisplayList &from, const DisplayList &to, uint32_t from0, uint32_t from1, uint32_t to0,
               uint32_t to1, bool layers);
    void alignLayers(const DisplayList &from, const DisplayList &to);
    void pair(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun);
    bool blendRun(const DisplayList &from, const DisplayList &to, uint32_t fromRun, uint32_t toRun);
    // These say whether all that differs is blended.
    bool blendItem(const uint8_t *from, const uint8_t *to, const DisplayList::Item &item, float reach, Point &moved);
    bool blendPacket(const uint8_t *from, const uint8_t *to, const DisplayList::Item &item);
    bool blendStrips(const uint8_t *from, uint32_t fromSize, const uint8_t *to, const DisplayList::Item &item);
    bool blendView(const uint8_t *from, const uint8_t *to, uint32_t offset);
    bool blendFloat(const uint8_t *from, const uint8_t *to, uint32_t offset, float limit);
    void findGone(const DisplayList &from, const DisplayList &to);
    void moveOlder(const DisplayList &from, const DisplayList &to);
    template <class Value>
    void place(const std::vector<Value> &found, uint32_t size, std::vector<Value> &placed) const;

    static Place placeOf(const DisplayList &list, const DisplayList::Run &run);
    static uint64_t stripsIn(const DisplayList &list, const DisplayList::Run &run);
    static Token describe(const DisplayList &list, const DisplayList::Run &run);

    Values m_found;   // by their place in `to`
    Values m_placed;  // by that in the merged list
    DisplayListMerge m_merge;
    DisplayListMerge::Pairing m_pairing;
    Objects m_from, m_to;
    std::vector<uint32_t> m_layers;  // for each layer of `to`, by its wipe, that of `from`
    bool m_cut = false;
    Stats m_stats{};

    // Of the last `to`: how each item moved its object.
    std::shared_ptr<const DmaChain> m_last;
    std::vector<Point> m_moved, m_movedBefore;

    // Kept between calls for their memory.
    std::vector<Slot> m_slots;
    std::vector<Fixed> m_fixedFrom, m_fixedTo;
    struct Anchor {
        uint32_t from, to;
    };
    std::vector<Anchor> m_anchors;
    std::vector<uint32_t> m_chain, m_tails;
    std::vector<Token> m_tokensFrom, m_tokensTo;
    std::vector<int64_t> m_costs;
    std::vector<uint8_t> m_moves;
    std::vector<Step> m_steps;
};

} // namespace dq8::gfx
