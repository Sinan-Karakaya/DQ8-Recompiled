// Decides which moments of the game to draw, and when each goes on screen.
//
// Right after a VBlank the game puts the scene it has finished on screen and
// describes the next one. The finished one is shown `delay` after that VBlank,
// and after it the moments on the way to the next. The game's own clock has no
// part in this: it goes on just the same however many pictures there are.
//
// Only arithmetic. The caller has the threads, the GPU and the clock.
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace dq8 {

class FrameTimeline {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Span = Clock::duration;

    // From one scene to the next.
    struct Step {
        Time vblank{};   // the one the game's frame followed
        Time begin{};    // when the scene finished by then is due on screen
        Span field{};    // from one VBlank to the next
        Span length{};   // the game time between the two scenes
        Span spacing{};  // from picture to picture; zero: only the scenes
        Time first{};    // when the first picture is due: `begin`, or up to
                         // `spacing` later on a beat that runs through all steps
        bool ownBeat = false;
        bool late = false;      // the game is behind its own clock
        bool trial = false;     // more pictures than there is known to be time for
        uint32_t attempt = 0u;  // the trial this or the step before it is, if any
        uint32_t fewer = 0u;    // how far below the rate they are
    };
    struct Moment {
        float t;  // from 0, the finished scene, to 1, the next one
        Time due;
    };
    // How a step went.
    struct Outcome {
        uint32_t drawn = 0u;   // pictures besides the finished scene
        Span need{};           // the least delay that would have had all ready in time
        bool trouble = false;  // no delay is a cure: there was no time to draw them all
    };

    // As many pictures as can be drawn.
    static constexpr double kUnlimited = 1e9;
    // Pictures a second; zero for the game's own and no more.
    void setRate(double rate);
    // What there was time for says nothing any more, as at a new resolution.
    void startOver();

    // The game sent a frame, `fields` VBlanks after the one before. With zero
    // there is none, or none that this one continues.
    Step step(Time vblank, Span field, uint32_t fields, Time now);
    // What to draw besides the finished scene itself, which is t = 0. A trial
    // ends with the first there is no time for.
    static std::vector<Moment> moments(const Step &step);

    // A step is over.
    void finished(const Step &step, Outcome outcome, Time now);
    // How long the GPU took for the scene of a step that has no other pictures.
    void measured(const Step &step, Span scene);
    // Steps that are under way will not be finished.
    void interrupted() { m_trial = {}; }

    Span delay() const { return m_delay; }
    // Pictures a second there are, fewer than the rate if there is no time for
    // them. Zero: only the game's own.
    double aim() const { return m_aim; }

private:
    bool unlimited() const { return m_rate >= kUnlimited; }
    Span spacing(uint32_t fewer, const Step &step) const;
    double pictures(uint32_t fewer, const Step &step) const;
    uint32_t nextUp(const Step &step) const;
    void tried(const Step &step, const Outcome &outcome, double busy, Time now);
    void settleForFewer(const Step &step, Time now);
    void learnDelay(Span need);
    void learnBusy(double busy);

    double m_rate = 0.0, m_aim = 0.0;
    Span m_field{};

    Span m_delay = std::chrono::milliseconds(4);
    std::array<Span, 60> m_needs{};
    size_t m_needCount = 0u, m_nextNeed = 0u;
    Span m_lastNeed{};

    // One time that is on the beat.
    Time m_beat{};
    Span m_beatSpacing{};

    // How far below the rate the pictures are: how many are left out for each
    // there is, or with no limit how many less than the most there can be. At
    // `m_fewest` only the game's own are left.
    uint32_t m_fewer = 0u, m_fewest = 0u;
    Time m_since{};  // without trouble

    // More pictures are tried in a single step first. How long they take says
    // little, as a GPU works on several at once, but what it leaves undone
    // holds up the step after. Each time it does, the next try waits longer.
    struct Trial {
        uint32_t steps = 0u;  // begun: the one with more pictures, the one after
        uint32_t fine = 0u;   // over, and as they should be
        uint32_t fewer = 0u;
        Span need{};
        double busy = 0.0;
    };
    Trial m_trial;
    uint32_t m_attempt = 0u;
    bool m_proven = true;
    Time m_retry{};
    Span m_patience{};
    double m_busy = 0.0;        // the part of a step it takes to draw them
    uint32_t m_busySteps = 0u;  // known from so many
    double m_scene = 0.0;       // what it is in the scene all this is known of

    float m_trouble = 0.0f;
    Time m_troubled{};      // when it began, and how much was needed then
    Span m_troubledNeed{};
    uint32_t m_drawnSince = 0u;
    uint32_t m_catchingUp = 0u;  // steps left without more pictures
};

} // namespace dq8
