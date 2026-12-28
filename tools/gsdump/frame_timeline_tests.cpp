// When FrameTimeline has pictures drawn and shown: on an even beat that keeps
// to the game's own time, and as many as a machine of a given speed can draw.
#include "runtime/frame_rate.h"
#include "runtime/frame_timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace dq8;
using namespace std::chrono_literals;
using Span = FrameTimeline::Span;
using Time = FrameTimeline::Time;

namespace {

constexpr Span kField = 16667us;
const Time kStart = Time{} + 1000s;

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}
double ms(Span span) { return std::chrono::duration<double, std::milli>(span).count(); }
Span fromMs(double value) { return std::chrono::duration_cast<Span>(std::chrono::duration<double, std::milli>(value)); }
std::string text(double value) { return std::to_string(value); }

// Has the timeline find out that a GPU this fast can draw all it is asked for.
Time settle(FrameTimeline &timeline, uint32_t fields, Time vblank = kStart) {
    for (int frame = 0; frame < 40; ++frame, vblank += fields * kField) {
        const auto step = timeline.step(vblank, kField, fields, vblank);
        timeline.finished(step, {static_cast<uint32_t>(FrameTimeline::moments(step).size())}, vblank + 1ms);
    }
    return vblank;
}

// The rate the pictures of one frame of the game are asked for.
double picturesPerSecond(double rate, uint32_t fields) {
    FrameTimeline timeline;
    timeline.setRate(rate);
    const Time vblank = settle(timeline, fields);
    const auto step = timeline.step(vblank, kField, fields, vblank);
    return double(FrameTimeline::moments(step).size() + 1u) * 1000.0 / ms(step.length);
}

void wholePictures() {
    FrameTimeline timeline;
    timeline.setRate(60.0);
    const Time vblank = settle(timeline, 2u);
    const auto step = timeline.step(vblank, kField, 2u, vblank + 300us);
    const auto moments = FrameTimeline::moments(step);
    require(!step.late && step.begin == vblank + timeline.delay(), "a step begins a delay after its VBlank");
    require(moments.size() == 1u && std::abs(moments[0].t - 0.5f) < 1e-4f, "60 has one picture halfway");
    require(moments[0].due == step.begin + step.length / 2, "which is shown halfway as well");

    // A display is rarely exact.
    for (const double display : {59.94, 59.95, 60.0, 60.02})
        require(std::abs(picturesPerSecond(display, 2u) - 60.0) < 0.1, text(display) + " Hz is two pictures a frame");
    require(std::abs(picturesPerSecond(119.88, 2u) - 120.0) < 0.1, "119.88 Hz is four pictures a frame");
    require(std::abs(picturesPerSecond(120.0, 1u) - 120.0) < 0.1, "a game at 60 needs one more for 120");

    // Nothing to add.
    require(picturesPerSecond(0.0, 2u) < 31.0, "the original rate adds nothing");
    require(picturesPerSecond(30.0, 2u) < 31.0 && picturesPerSecond(24.0, 2u) < 31.0, "nor does one the game has");
    require(picturesPerSecond(60.0, 1u) < 61.0, "a game at 60 has 60 without help");
    const auto alone = timeline.step(kStart, kField, 0u, kStart);
    require(FrameTimeline::moments(alone).empty(), "a frame that continues nothing has nothing before it");
}

// 144 pictures a second do not divide a game's frame evenly.
void ownBeat() {
    for (const double rate : {144.0, 165.0, 75.0, 50.0}) {
        FrameTimeline timeline;
        timeline.setRate(rate);
        std::vector<double> due, game;
        Time vblank = settle(timeline, 2u);
        for (int frame = 0; frame < 300; ++frame, vblank += 2 * kField) {
            const auto step = timeline.step(vblank, kField, 2u, vblank);
            for (const auto &moment : FrameTimeline::moments(step)) {
                due.push_back(ms(moment.due - kStart));
                game.push_back(ms(vblank - kStart) + moment.t * ms(step.length));
            }
            // The frame's own picture, when no other stands for that moment.
            if (due.empty() || std::abs(due.back() - ms(step.first - kStart)) > 1e-3) {
                const auto at = std::lower_bound(due.begin(), due.end(), ms(step.first - kStart));
                if (at == due.end() || std::abs(*at - ms(step.first - kStart)) > 1e-3) {
                    game.insert(game.begin() + (at - due.begin()), ms(vblank - kStart));
                    due.insert(at, ms(step.first - kStart));
                }
            }
        }
        const std::string name = text(rate) + "/s: ";
        for (size_t i = 1u; i < due.size(); ++i) {
            require(std::abs(due[i] - due[i - 1u] - 1000.0 / rate) < 0.01,
                    name + "an uneven interval of " + text(due[i] - due[i - 1u]) + " ms");
            // A sixty-fourth of a frame is close enough to use the frame itself.
            require(std::abs((game[i] - game[i - 1u]) - (due[i] - due[i - 1u])) < 34.0 / 64.0 + 0.01,
                    name + "motion and time part by " + text(game[i] - game[i - 1u] - 1000.0 / rate) + " ms");
        }
        require(std::abs(double(due.size()) / 10.0 - rate) < 1.0, name + text(double(due.size()) / 10.0) + " shown");
    }
}

void lateFrames() {
    FrameTimeline timeline;
    timeline.setRate(60.0);
    Time vblank = kStart;
    for (int frame = 0; frame < 2; ++frame, vblank += 2 * kField)
        timeline.finished(timeline.step(vblank, kField, 2u, vblank), {}, vblank + 1ms);
    const Time now = vblank + 12ms;
    const auto late = timeline.step(vblank, kField, 2u, now);
    require(late.late && late.begin == now + timeline.delay(), "a late frame is timed from when it came");
    require(!late.trial, "and is no time to try more");
    const auto fine = timeline.step(vblank, kField, 2u, vblank + 5ms);
    require(!fine.late && fine.trial, "a few milliseconds are not late");
}

void delayFollowsNeed() {
    FrameTimeline timeline;
    timeline.setRate(60.0);
    Time now = kStart;
    const auto frames = [&](int count, Span need) {
        for (int i = 0; i < count; ++i, now += 2 * kField)
            timeline.finished(timeline.step(now, kField, 2u, now), {1u, need}, now + 2 * kField);
    };
    frames(1, 12ms);
    require(timeline.delay() == 13ms, "a delay grows at once, by what was needed and a margin");
    frames(1, 3ms);
    require(timeline.delay() > 12ms && timeline.delay() <= 13ms, "and shrinks slowly");
    frames(400, 3ms);
    require(timeline.delay() == 4ms, "to what is needed now, not " + text(ms(timeline.delay())));
    frames(1, 20ms);
    require(timeline.delay() == 4ms, "one picture in sixty may be late");
    frames(4, 90ms);
    require(timeline.delay() == 33ms, "no more than a frame of the game");
}

// More pictures only ever come one step at a time.
void trials() {
    FrameTimeline timeline;
    timeline.setRate(120.0);
    Time now = kStart;
    const auto next = [&] {
        now += 2 * kField;
        return timeline.step(now, kField, 2u, now);
    };
    const auto pictures = [](const FrameTimeline::Step &step) { return FrameTimeline::moments(step).size() + 1u; };
    const auto over = [&](const FrameTimeline::Step &step, Span need) {
        const auto extra = static_cast<uint32_t>(pictures(step) - 1u);
        timeline.finished(step, {extra, need}, step.vblank + need + step.spacing * extra);
    };

    over(next(), 1ms);
    auto step = next();
    require(!step.trial, "it takes a few steps to know what is usual");
    over(step, 1ms);
    step = next();
    require(step.trial && pictures(step) == 2u, "120 begins with 60, which takes less work than 40 or 80");
    auto after = next();
    require(!after.trial && pictures(after) == 1u, "in one step, until it is known how that went");
    timeline.finished(step, {}, step.vblank + 2ms);
    step = next();
    require(step.trial, "where nothing moved there was nothing to learn");
    timeline.interrupted();
    step = next();
    require(step.trial, "nor from one that was broken off");
    after = next();
    over(step, 8ms);
    step = next();
    require(!step.trial && pictures(step) == 1u, "what it left undone shows in the step after it");
    over(after, 2ms);
    step = next();
    require(!step.trial && pictures(step) == 2u, "what did not hold that up is kept");
    over(step, 8ms);
    step = next();
    after = next();
    require(step.trial && pictures(step) == 4u && pictures(after) == 2u, "and more is tried");
    over(after, 9ms);
    over(step, 20ms);
    require(pictures(next()) == 4u, "which may take longer than there is, as pictures overlap");

    timeline.startOver();
    over(next(), 1ms);
    over(next(), 1ms);
    step = next();
    after = next();
    require(step.trial && pictures(step) == 2u, "another resolution begins like another rate");
    over(step, 8ms);
    over(after, 5ms);
    step = next();
    require(!step.trial && pictures(step) == 1u && timeline.aim() == 0.0, "what did hold up the next step is not kept");
    over(step, 1ms);
    require(!next().trial, "nor tried again at once");
}

// What was too much in one scene may not be in the next.
void lighterScenes() {
    FrameTimeline timeline;
    timeline.setRate(120.0);
    Time now = kStart;
    // Goes on for so many steps, or until more is tried.
    const auto goOn = [&](int steps, Span scene, Span need = 1ms) {
        for (;;) {
            now += 2 * kField;
            const auto step = timeline.step(now, kField, 2u, now);
            if (step.trial || steps-- == 0)
                return step;
            const bool alone = step.spacing <= Span::zero();
            if (alone)
                timeline.measured(step, scene);
            timeline.finished(step, {alone ? 0u : 1u, need}, now + scene);
        }
    };
    const auto fails = [&](const FrameTimeline::Step &step) {
        require(step.trial, "more is tried now and then");
        timeline.finished(step, {1u, 40ms, true}, now + 40ms);
    };
    fails(goOn(5, 20ms));
    fails(goOn(40, 20ms));
    require(!goOn(20, 20ms).trial, "what failed twice has to wait");
    goOn(1, 2ms);
    require(!goOn(5, 20ms).trial, "one light scene may be chance");
    auto step = goOn(10, 2ms);
    require(step.trial, "but not several");
    timeline.finished(step, {1u, 8ms}, now + 10ms);
    goOn(1, 2ms);
    require(goOn(0, 20ms).spacing > Span::zero(), "and then more fits");

    // Without the others there is always less to do.
    fails(goOn(40, 20ms));
    require(goOn(10, 1ms, 10ms).spacing <= Span::zero(), "a GPU that is behind gets to catch up");
    require(!goOn(1, 1ms).trial && !goOn(5, 20ms).trial, "which makes no lighter scene");

    for (int failures = 0; failures < 8; ++failures)
        fails(goOn(1000, 20ms));
    require(!goOn(400, 20ms).trial, "what failed many times has to wait for long");
    fails(goOn(20, 14ms));
    step = goOn(300, 14ms);
    require(step.trial, "but not what failed once in another scene");
    fails(step);
    fails(goOn(1000, 26ms));
    require(goOn(20, 16ms).trial, "nor what failed in a heavier one");
}

// The interpolator on a machine whose GPU has room for a picture every `cost`
// ms and whose drawing thread takes `cpu` ms to describe one. The game sends
// its frames whatever those are doing.
struct Machine {
    double cost;
    double cpu = 0.5;
    double hitch = 0.0;   // for how long something else has the GPU every five seconds
    double behind = 0.0;  // how late the game sends its frames
    bool still = false;   // nothing moves
    double lag = 0.0;     // for how long a picture and the next are both worked on
    double sway = 0.0;    // the part of `cost` that comes and goes every eight seconds

    struct Result {
        double aim = 0.0;     // at the end
        double shown = 0.0;   // pictures a second in the last minute
        uint32_t late = 0u;   // how many of the game's own were
        double latest = 0.0;  // and by how much at most
    };

    // From `start` seconds on.
    Result play(FrameTimeline &timeline, double seconds, double start = 0.0) const {
        struct Job {
            FrameTimeline::Step step;
            std::deque<FrameTimeline::Moment> moments;
            double delay = 0.0, need = 0.0, over = 0.0;
            uint32_t drawn = 0u;
            bool trouble = false;
        };
        const double length = ms(2 * kField), from = start * 1000.0, end = from + seconds * 1000.0;
        Result result;
        double vblank = from, nextHitch = from + 5000.0, gpuFree = 0.0, drawerFree = 0.0;
        double sceneSent = 0.0, sceneOver = 0.0;
        std::vector<double> shown, ready;
        std::vector<Job> done;
        std::optional<Job> waiting, drawing;
        std::optional<FrameTimeline::Step> scene;
        for (double now = from; now < end; now += 0.25) {
            const Time time = kStart + fromMs(now);
            const double cost = this->cost * (1.0 + sway * std::sin(now / 8000.0 * 6.2831853));
            for (size_t i = done.size(); i-- > 0u;) {
                if (done[i].over > now)
                    continue;
                const Job job = std::move(done[i]);
                done.erase(done.begin() + static_cast<std::ptrdiff_t>(i));
                timeline.finished(job.step, {job.drawn, fromMs(std::max(job.need, 0.0)), job.trouble}, time);
            }
            if (hitch > 0.0 && now >= nextHitch) {
                gpuFree = std::max(gpuFree, now) + hitch;
                nextHitch += 5000.0;
            }
            const bool next = now >= vblank + behind;
            if (scene && (next || now >= sceneOver)) {
                if (scene->spacing <= Span::zero())
                    timeline.measured(*scene, fromMs(now - sceneSent));
                scene.reset();
            }
            if (next) {
                if (waiting) {
                    waiting->trouble = true;
                    done.push_back(*std::exchange(waiting, std::nullopt));
                }
                // The finished scene is on screen once the GPU has done all it
                // had to, and then it gets the next one.
                Job job;
                job.delay = ms(timeline.delay());
                job.step = timeline.step(kStart + fromMs(vblank), kField, 2u, time);
                const double due = ms(job.step.first - kStart);
                job.over = std::max(gpuFree, now) + 0.25;
                job.need = job.over - (due - job.delay);
                gpuFree = job.over + cost;
                scene = job.step;
                sceneSent = now;
                sceneOver = gpuFree;
                shown.push_back(due);
                result.late += job.over > due ? 1u : 0u;
                result.latest = std::max(result.latest, job.over - due);
                if (!still) {
                    const auto moments = FrameTimeline::moments(job.step);
                    job.moments.assign(moments.begin(), moments.end());
                }
                if (job.moments.empty())
                    done.push_back(std::move(job));
                else
                    waiting = std::move(job);
                vblank += length;
            }
            if (drawerFree > now)
                continue;
            if (!drawing)
                drawing = std::exchange(waiting, std::nullopt);
            if (!drawing)
                continue;
            Job &job = *drawing;
            if (job.moments.empty()) {
                job.over = std::max(job.over, now);
                done.push_back(*std::exchange(drawing, std::nullopt));
                continue;
            }
            // Two at a time, and none that is due already.
            if (ready.size() >= 2u && ready[ready.size() - 2u] > now)
                continue;
            const double due = ms(job.moments.front().due - kStart);
            job.moments.pop_front();
            if (now >= due) {
                job.trouble = true;
                if (job.step.trial)
                    job.moments.clear();
                continue;
            }
            drawerFree = now + cpu;
            gpuFree = std::max(gpuFree, drawerFree) + cost;
            ready.push_back(gpuFree + lag);
            shown.push_back(due);
            ++job.drawn;
            job.need = std::max(job.need, ready.back() - (due - job.delay));
            job.over = ready.back();
        }
        result.aim = timeline.aim();
        std::sort(shown.begin(), shown.end());
        const double last = std::min(seconds, 60.0);
        double before = 0.0;
        for (const double due : shown) {
            // One for the same moment as another only stands in.
            result.shown += due - before > 0.01 && due >= end - last * 1000.0 ? 1.0 / last : 0.0;
            before = due;
        }
        return result;
    }
};

void asManyAsFit() {
    // One picture a frame is the game's own, so 33.3 ms hold `cost` that often.
    for (const double cost : {2.0, 3.0, 5.0, 8.0, 12.0, 16.0}) {
        FrameTimeline timeline;
        timeline.setRate(FrameTimeline::kUnlimited);
        const auto result = Machine{cost}.play(timeline, 120.0);
        const double most = std::floor(ms(2 * kField) / cost) * 30.0;
        const std::string name = "unlimited at " + text(cost) + " ms a picture: ";
        require(result.shown <= most + 1.0 && result.shown >= most - 31.0,
                name + text(result.shown) + "/s, not about " + text(most));
        require(result.late < 30u, name + std::to_string(result.late) + " of the game's own late");
    }
}

void lessThanWanted() {
    FrameTimeline fine;
    fine.setRate(120.0);
    const auto easy = Machine{7.0}.play(fine, 60.0);
    require(easy.late == 0u && std::abs(easy.shown - 120.0) < 0.5, "120 fits at 7 ms a picture: " + text(easy.shown));

    // At 60, one that takes 25 ms can be all there is time for, or half of it.
    for (const auto &[cost, lag, most] : {std::tuple{12.5, 0.0, 60.0}, std::tuple{7.5, 10.0, 120.0}}) {
        for (const double rate : {120.0, FrameTimeline::kUnlimited}) {
            FrameTimeline timeline;
            timeline.setRate(rate);
            const auto result = Machine{cost, 0.5, 0.0, 0.0, false, lag}.play(timeline, 120.0);
            const std::string name = "one every " + text(cost) + " ms, " + text(lag) + " ms later: ";
            require(std::abs(result.shown - most) < 2.0, name + text(result.shown) + "/s, not " + text(most));
            require(result.late < 20u, name + std::to_string(result.late) + " of the game's own late");
        }
    }

    // The nearest there is time for.
    for (const auto &[rate, cost, most] : {std::tuple{120.0, 12.0, 60.0}, std::tuple{120.0, 16.0, 60.0},
                                          std::tuple{240.0, 8.0, 120.0}, std::tuple{144.0, 9.0, 72.0}}) {
        FrameTimeline timeline;
        timeline.setRate(rate);
        const auto result = Machine{cost}.play(timeline, 120.0);
        const std::string name = text(rate) + " at " + text(cost) + " ms a picture: ";
        require(std::abs(result.shown - most) < 2.0, name + text(result.shown) + "/s, not " + text(most));
        require(result.late < 20u, name + std::to_string(result.late) + " of the game's own late");
    }

    // With no time for any, trying must not cost the game its own pictures.
    for (const double cost : {17.5, 20.0, 25.0, 30.0}) {
        for (const double rate : {60.0, 120.0, 144.0, 240.0, FrameTimeline::kUnlimited}) {
            FrameTimeline timeline;
            timeline.setRate(rate);
            const auto result = Machine{cost}.play(timeline, 240.0);
            const std::string name = "at " + text(cost) + " ms a picture ";
            require(result.shown < 32.0 && result.shown > 29.9, name + "only the game's own fit: " + text(result.shown));
            // 30 ms a scene leave so little that it is tried only once.
            require(result.late < (cost < 30.0 ? 40u : 5u) && result.latest < ms(2 * kField),
                    name + std::to_string(result.late) + " of 7200 late, by up to " + text(result.latest) + " ms");
        }
    }
}

void changingLoad() {
    FrameTimeline timeline;
    timeline.setRate(120.0);
    Machine{8.0}.play(timeline, 20.0);
    const auto heavy = Machine{16.0}.play(timeline, 10.0, 20.0);
    require(std::abs(heavy.shown - 60.0) < 6.0 && heavy.late < 20u, "a heavier scene gets 60: " + text(heavy.shown));
    Machine{8.0}.play(timeline, 5.0, 30.0);
    const auto light = Machine{8.0}.play(timeline, 10.0, 35.0);
    require(std::abs(light.shown - 120.0) < 1.0, "and a lighter one 120 again: " + text(light.shown));

    Machine{25.0}.play(timeline, 60.0, 45.0);
    Machine{8.0}.play(timeline, 2.0, 105.0);
    const auto again = Machine{8.0}.play(timeline, 10.0, 107.0);
    require(std::abs(again.shown - 120.0) < 1.0, "as soon if there was time for none: " + text(again.shown));

    // Four pictures of 8.6 ms go well in one step, but not in every one.
    FrameTimeline nearly;
    nearly.setRate(120.0);
    const auto full = Machine{8.6}.play(nearly, 120.0);
    require(full.shown < 80.0, "more than there is time for is not kept: " + text(full.shown));
    Machine{5.0}.play(nearly, 2.0, 120.0);
    const auto easier = Machine{5.0}.play(nearly, 5.0, 122.0);
    require(std::abs(easier.shown - 120.0) < 1.0, "nor does it stand in the way later: " + text(easier.shown));

    // At another resolution or game speed nothing is known yet.
    FrameTimeline weak;
    weak.setRate(120.0);
    Machine{25.0}.play(weak, 45.0);
    const auto tries = [&](Span field) {
        Time vblank = kStart + 45s;
        for (int frame = 0; frame < 2; ++frame, vblank += 2 * field)
            weak.finished(weak.step(vblank, field, 2u, vblank), {}, vblank + 1ms);
        return weak.step(vblank, field, 2u, vblank).trial;
    };
    require(!tries(kField), "what failed often is not tried at once");
    require(tries(kField / 2), "but it is once the game runs faster");
    Machine{25.0}.play(weak, 45.0);
    require(!tries(kField), "not even after that");
    weak.startOver();
    require(tries(kField), "or the resolution has changed");

    // From many to few in one go.
    FrameTimeline many;
    many.setRate(FrameTimeline::kUnlimited);
    Machine{2.0}.play(many, 20.0);
    const auto few = Machine{10.0}.play(many, 5.0, 20.0);
    require(few.late < 10u && few.shown > 55.0, "480 to 90: " + std::to_string(few.late) + " late, " + text(few.shown));
    Machine{2.0}.play(many, 30.0, 25.0);
    Machine{25.0}.play(many, 1.0, 55.0);
    const auto none = Machine{25.0}.play(many, 5.0, 56.0);
    require(none.late < 10u, "480 to 30: " + std::to_string(none.late) + " still late after a second");
}

void disturbances() {
    // Loading, or another program. A GPU that has hardly a moment to spare
    // needs one to catch up.
    for (const auto &[rate, cost, least] : {std::tuple{120.0, 7.0, 110.0}, std::tuple{120.0, 8.0, 115.0},
                                           std::tuple{60.0, 16.0, 57.0}}) {
        FrameTimeline timeline;
        timeline.setRate(rate);
        const auto result = Machine{cost, 0.5, 100.0}.play(timeline, 120.0);
        require(result.shown > least, text(rate) + " with a hitch now and then: " + text(result.shown) + "/s");
    }

    // With a load that comes and goes there are more while it is gone, but it is
    // no reason to try all the time.
    for (const auto &[cost, least] : {std::pair{16.0, 45.0}, std::pair{20.0, 38.0}, std::pair{25.0, 29.9}}) {
        FrameTimeline timeline;
        timeline.setRate(120.0);
        Machine machine{cost};
        machine.sway = 0.3;
        const auto result = machine.play(timeline, 240.0);
        require(result.shown > least && result.late < 45u,
                "about " + text(cost) + " ms a picture: " + text(result.shown) + "/s, " + std::to_string(result.late) +
                    " late");
    }

    // A still scene must not pass for a fast machine.
    FrameTimeline still;
    still.setRate(FrameTimeline::kUnlimited);
    Machine{8.0}.play(still, 20.0);
    Machine{8.0, 0.5, 0.0, 0.0, true}.play(still, 60.0, 20.0);
    const auto moving = Machine{8.0}.play(still, 5.0, 80.0);
    require(moving.late == 0u && std::abs(moving.shown - 120.0) < 2.0,
            "motion after a rest: " + std::to_string(moving.late) + " late, " + text(moving.shown));

    // A machine that cannot keep up with the game has nothing to spare.
    FrameTimeline behind;
    behind.setRate(120.0);
    Machine{5.0}.play(behind, 10.0);
    Machine{5.0, 0.5, 0.0, 12.0}.play(behind, 5.0, 10.0);
    require(behind.aim() == 0.0, "a late game is left alone, not at " + text(behind.aim()));
    Machine{5.0}.play(behind, 5.0, 15.0);
    require(std::abs(behind.aim() - 120.0) < 0.5, "until it has caught up: " + text(behind.aim()));
}

void rateNames() {
    for (const int rate : {FrameRate::kOriginal, FrameRate::kDisplay, FrameRate::kUnlimited, 1, 60, 1000})
        require(parseFrameRate(frameRateName(rate)) == rate, frameRateName(rate) + " is read back");
    for (const char *bad : {"", "0", "-1", "-2", "1001", "60fps", " 60", "fast", "99999999999"})
        require(!parseFrameRate(bad), std::string("'") + bad + "' is no frame rate");
}

} // namespace

int main() try {
    wholePictures();
    ownBeat();
    lateFrames();
    delayFollowsNeed();
    trials();
    lighterScenes();
    asManyAsFit();
    lessThanWanted();
    changingLoad();
    disturbances();
    rateNames();
    std::puts("PASS: frame timeline");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
