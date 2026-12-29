#include "frame_timeline.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace dq8 {

namespace {

using namespace std::chrono_literals;
using Span = FrameTimeline::Span;

double seconds(Span span) { return std::chrono::duration<double>(span).count(); }
Span span(double seconds) { return std::chrono::duration_cast<Span>(std::chrono::duration<double>(seconds)); }

// Pictures are ready this much ahead of time in 95 of 100 steps.
constexpr Span kMargin = 1ms;
constexpr Span kLeastDelay = 1ms;
constexpr Span kMostDelay = 33ms;
// The last pictures that fit are not worth waiting that long for.
constexpr Span kMostUnlimitedDelay = 25ms;

// Displays are rarely exact: 59.94 Hz is still two pictures a frame.
constexpr double kSameBeat = 0.01;

constexpr double kGameRate = 30.0;
// In two fields, the game's usual step.
constexpr uint32_t kMostPictures = 32u;

// Trying is not worth it if more pictures would take that many times as long as
// there is. Up to there they may fit: a GPU works on several at once, and with
// little to do it saves power.
constexpr double kMayFit = 1.7;
// Steps to know what is usual from.
constexpr size_t kFewNeeds = 2u;
constexpr Span kFirstPatience = 1s;
constexpr Span kMostPatience = 30s;
constexpr Span kProven = 10s;
// A scene that takes this much less than the one all that was learned in is
// another scene, and what failed often there need not fail here.
constexpr double kLighter = 0.75;
constexpr Span kMostPatienceElsewhere = 4s;
// Steps to know what a scene takes from.
constexpr uint32_t kFewSteps = 8u;

// A bad step weighs as much as ten good ones.
constexpr float kTooMuch = 4.0f;
constexpr float kRecovery = 0.1f;
// Trouble that is back this soon was no hitch, nor is one that leaves the GPU
// ever further behind.
constexpr Span kHitch = 4s;
constexpr Span kFurtherBehind = 5ms;
constexpr uint32_t kMostCatchingUp = 15u;

} // namespace

void FrameTimeline::setRate(double rate) {
    if (rate == m_rate)
        return;
    m_rate = rate;
    startOver();
}

void FrameTimeline::startOver() {
    const double most = std::max(1.0, std::ceil(m_rate / kGameRate * (1.0 - kSameBeat)));
    m_fewer = m_fewest = (unlimited() ? kMostPictures : static_cast<uint32_t>(most)) - 1u;
    m_since = m_retry = {};
    m_needCount = m_nextNeed = 0u;
    m_trial = {};
    m_proven = true;
    m_patience = {};
    m_busy = m_scene = 0.0;
    m_busySteps = 0u;
    m_trouble = 0.0f;
    m_catchingUp = 0u;
}

Span FrameTimeline::spacing(uint32_t fewer, const Step &step) const {
    if (m_rate <= 0.0 || step.length <= Span::zero())
        return Span::zero();
    // Every n-th picture keeps the display's beat.
    const double spacing = unlimited() ? seconds(step.field) * 2.0 / (kMostPictures - fewer) : (fewer + 1.0) / m_rate;
    // No faster than the game's own pictures.
    return spacing > seconds(step.length) * (1.0 - kSameBeat) ? Span::zero() : span(spacing);
}

// How many there are to draw in a step, the scene included.
double FrameTimeline::pictures(uint32_t fewer, const Step &step) const {
    const Span spacing = this->spacing(fewer, step);
    if (spacing <= Span::zero())
        return 1.0;
    const double pictures = seconds(step.length) / seconds(spacing);
    const double whole = std::round(pictures);
    // Off the game's beat, the scene is hardly ever one of those shown.
    return std::abs(pictures - whole) <= whole * kSameBeat ? whole : pictures + 1.0;
}

// The least work there is above the present. 40 pictures a second take more of
// it than 60, which the game's own are half of.
uint32_t FrameTimeline::nextUp(const Step &step) const {
    uint32_t next = m_fewer;
    double least = 0.0;
    for (uint32_t fewer = m_fewer; fewer-- > 0u;) {
        const double count = pictures(fewer, step);
        if (count > 1.0 && (next == m_fewer || count <= least)) {
            next = fewer;
            least = count;
        }
    }
    return next;
}

FrameTimeline::Step FrameTimeline::step(Time vblank, Span field, uint32_t fields, Time now) {
    // The game runs faster or slower, which leaves another time to draw in.
    if (std::chrono::abs(field - std::exchange(m_field, field)) > field / 8)
        startOver();
    Step step;
    // A game that is behind gets to its VBlanks late, and what it sends then
    // cannot be shown on time anyway.
    step.late = now < vblank || now - vblank > field / 2;
    step.vblank = step.late ? now : vblank;
    step.field = field;
    step.length = field * fields;
    step.begin = step.first = step.vblank + m_delay;
    step.fewer = m_fewer;
    step.spacing = m_catchingUp != 0u ? Span::zero() : spacing(m_fewer, step);
    m_aim = step.spacing > Span::zero() ? 1.0 / seconds(step.spacing) : 0.0;
    if (m_busy < kLighter * m_scene) {
        m_scene = m_busy;
        m_retry = now;
        m_patience = std::min(m_patience, kMostPatienceElsewhere);
    }
    if (m_trial.steps == 1u) {
        ++m_trial.steps;
        step.attempt = m_attempt;
    } else if (m_trial.steps == 0u && m_needCount >= kFewNeeds && !step.late && m_trouble < 1.0f &&
               m_catchingUp == 0u && now >= m_retry) {
        const uint32_t next = nextUp(step);
        if (next != m_fewer && m_busy * pictures(next, step) <= kMayFit * pictures(m_fewer, step)) {
            step.fewer = next;
            step.spacing = spacing(next, step);
            step.trial = true;
            step.attempt = ++m_attempt;
            ++m_trial.steps;
        }
    }
    if (step.spacing <= Span::zero())
        return step;

    const double pictures = seconds(step.length) / seconds(step.spacing);
    const double whole = std::round(pictures);
    if (std::abs(pictures - whole) <= whole * kSameBeat) {
        step.spacing = step.length / static_cast<int64_t>(whole);
        return step;
    }
    // Starting over at every step would give a display on this beat a picture
    // too many now and then.
    step.ownBeat = true;
    if (step.spacing != m_beatSpacing || std::chrono::abs(step.begin - m_beat) > 1s) {
        m_beat = step.begin;
        m_beatSpacing = step.spacing;
    }
    m_beat += step.spacing * ((step.begin - m_beat) / step.spacing);
    if (m_beat < step.begin)
        m_beat += step.spacing;
    step.first = m_beat;
    return step;
}

std::vector<FrameTimeline::Moment> FrameTimeline::moments(const Step &step) {
    std::vector<Moment> moments;
    if (step.spacing <= Span::zero())
        return moments;
    // The next scene is due at the end of a step, or on the first beat after.
    const Time end = step.begin + step.length - (step.ownBeat ? Span::zero() : step.spacing / 2);
    for (Time due = step.first; due < end; due += step.spacing) {
        const float t = static_cast<float>(seconds(due - step.begin) / seconds(step.length));
        if (t > 1.0f / 64.0f)
            moments.push_back({t, due});
    }
    return moments;
}

void FrameTimeline::learnDelay(Span need) {
    m_needs[m_nextNeed] = need;
    m_nextNeed = (m_nextNeed + 1u) % m_needs.size();
    m_needCount = std::min(m_needCount + 1u, m_needs.size());
    auto sorted = m_needs;
    const auto place = sorted.begin() + static_cast<std::ptrdiff_t>((m_needCount * 95u + 99u) / 100u - 1u);
    std::nth_element(sorted.begin(), place, sorted.begin() + static_cast<std::ptrdiff_t>(m_needCount));
    const Span wanted = std::clamp(*place + kMargin, kLeastDelay, kMostDelay);
    // Late pictures show, a shrinking delay does not if it takes its time.
    m_delay = wanted >= m_delay ? wanted : std::max(wanted, m_delay - (m_delay - wanted) / 50 - 20us);
}

void FrameTimeline::tried(const Step &step, const Outcome &outcome, double busy, Time now) {
    if (outcome.trouble || (!step.trial && outcome.need > m_lastNeed + 2 * kMargin)) {
        m_patience = std::clamp(m_patience * 2, kFirstPatience, kMostPatience);
        m_retry = now + m_patience;
        m_scene = m_busy;
        m_trial = {};
        m_catchingUp = kMostCatchingUp;
        return;
    }
    if (step.trial) {
        m_trial.fewer = step.fewer;
        m_trial.need = outcome.need;
        m_trial.busy = busy;
    }
    // On a GPU that works on both at once, either can be over first.
    if (++m_trial.fine < 2u)
        return;
    m_fewer = m_trial.fewer;
    m_since = now;
    m_proven = false;
    m_busy = m_trial.busy;
    m_busySteps = 1u;
    m_needCount = m_nextNeed = 0u;
    learnDelay(m_trial.need);
    m_trial = {};
}

void FrameTimeline::settleForFewer(const Step &step, Time now) {
    // The GPU has not rested since the trouble began, so this is all it can do.
    const double fit = m_drawnSince * seconds(step.length) / std::max(seconds(now - m_troubled), 1e-3);
    const double before = pictures(m_fewer, step);
    double count = before;
    while (m_fewer < m_fewest && (count >= before || count > fit))
        count = pictures(++m_fewer, step);
    // What went well for long is worth another try soon.
    m_patience = m_proven ? kFirstPatience : std::clamp(m_patience * 2, kFirstPatience, kMostPatience);
    m_retry = now + m_patience;
    m_proven = true;
    // What so many needed says little about fewer.
    m_busy = m_scene = 0.0;
    m_busySteps = 0u;
    m_needCount = m_nextNeed = 0u;
}

void FrameTimeline::learnBusy(double busy) {
    // The first steps may still have to wait for what was too much.
    const bool early = m_busySteps < 2u * kFewSteps;
    m_busySteps += early ? 1u : 0u;
    m_busy += (busy - m_busy) / std::min(m_busySteps, kFewSteps);
    if (early && m_busySteps == 2u * kFewSteps)
        m_scene = m_busy;
}

void FrameTimeline::measured(const Step &step, Span scene) {
    // Not where the others are only left out for the GPU to catch up.
    if (step.length > Span::zero() && spacing(m_fewer, step) <= Span::zero())
        learnBusy(seconds(scene) / seconds(step.length));
}

void FrameTimeline::finished(const Step &step, Outcome outcome, Time now) {
    const bool ofTrial = m_trial.steps != 0u && step.attempt == m_attempt;
    // Nothing came before, nothing moved or the scene changed.
    if (step.length <= Span::zero() || (step.spacing > Span::zero() && outcome.drawn == 0u && !outcome.trouble)) {
        if (ofTrial)
            m_trial = {};
        return;
    }
    const double busy = seconds(now - step.vblank) / seconds(step.length);
    // A game that is late with nothing drawn in between is no reason to try.
    outcome.trouble |= step.late || outcome.need > (unlimited() ? kMostUnlimitedDelay : kMostDelay);
    if (ofTrial)
        tried(step, outcome, busy, now);
    // Neither step of a trial is like the usual ones.
    if (step.attempt != 0u || step.fewer != m_fewer)
        return;
    if (m_catchingUp != 0u && step.spacing <= Span::zero()) {
        m_catchingUp = outcome.need <= step.length / 5 ? 0u : m_catchingUp - 1u;
        return;
    }

    learnDelay(outcome.need);
    m_lastNeed = outcome.need;
    if (outcome.trouble && m_trouble < 1.0f) {
        m_troubled = now;
        m_troubledNeed = outcome.need;
        m_drawnSince = 0u;
    } else {
        m_drawnSince += 1u + outcome.drawn;
    }
    m_trouble = outcome.trouble ? std::min(m_trouble + 1.0f, kTooMuch) : std::max(0.0f, m_trouble - kRecovery);
    if (step.spacing <= Span::zero())
        return;
    if (!outcome.trouble)
        learnBusy(busy);
    if (m_trouble >= kTooMuch) {
        // After a hitch the GPU catches up, and goes on as before.
        if (now - m_since < kHitch || outcome.need > m_troubledNeed + kFurtherBehind)
            settleForFewer(step, now);
        m_since = now;
        m_trouble = 0.0f;
        m_catchingUp = kMostCatchingUp;
    } else if (!m_proven && now - m_since > kProven) {
        m_proven = true;
        m_patience = {};
    }
}

} // namespace dq8
