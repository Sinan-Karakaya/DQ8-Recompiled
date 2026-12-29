// What SdlGpuWorkload lets two pipelines hand over to one GPU: enough to keep
// it busy, little when the window is about to show a picture, and the game's
// drawing before any other. The GPU is a simulated one, so nothing here
// depends on the machine.
#include "gfx/backends/sdlgpu/sdlgpu_workload.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>

using namespace dq8::gfx;
using namespace std::chrono_literals;
using Span = SdlGpuWorkload::Span;
using Time = SdlGpuWorkload::Time;

namespace {

const Time kStart = Time{} + 1000s;
const Time kNoPicture{};

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}
double ms(Span span) { return std::chrono::duration<double, std::milli>(span).count(); }

// Has found out that a pass takes this long, and has nothing to do.
SdlGpuWorkload experienced(Span each) {
    SdlGpuWorkload load;
    Time now = kStart;
    for (int portion = 0; portion < 200; ++portion) {
        load.add(10u, now);
        now += 10 * each;
        load.finish(now, true);
    }
    return load;
}

void portions() {
    require(SdlGpuWorkload().portion() == 11u, "it starts out expecting a slow GPU");
    require(experienced(34us).portion() == 20u, "a portion takes 0.7 ms");
    require(experienced(5us).portion() == 60u, "but has no more than an Apple GPU takes in at a time");
    require(experienced(1ms).portion() == 8u, "nor so few that handing them over takes longer");
}

void learning() {
    SdlGpuWorkload load = experienced(34us);
    Time now = kStart + 100s;
    const auto pass = [&](uint32_t passes, Span time, bool seen) {
        load.add(passes, now);
        load.finish(now += time, seen);
    };
    for (int portion = 0; portion < 20; ++portion)
        pass(10u, 5ms, false);
    pass(10u, 5ms, true);
    require(load.portion() == 20u, "nobody looked, so it may have taken less");
    pass(0u, 5ms, true);
    pass(0u, 5ms, true);
    require(load.portion() == 20u, "nothing was drawn");
    for (int portion = 0; portion < 40; ++portion)
        pass(10u, 170us, false);
    require(load.portion() == 40u, "but it did not take more");
    for (int portion = 0; portion < 40; ++portion)
        pass(10u, 340us, true);
    require(load.portion() == 20u, "and what was seen is certain");

    // Two at once: the second only starts when the first is done.
    load = experienced(34us);
    for (int portion = 0; portion < 40; ++portion) {
        load.add(10u, now);
        load.add(10u, now);
        load.finish(now += 340us, true);
        load.finish(now += 340us, true);
    }
    require(load.portion() == 20u, "waiting is not drawing");
}

void room() {
    // The most passes it takes while five are drawn and five are waiting.
    SdlGpuWorkload load = experienced(100us);
    const auto most = [&](SdlGpuWork work, Time picture) {
        uint32_t passes = 0u;
        while (passes < 1000u && load.hasRoom(passes + 1u, work, picture, kStart))
            ++passes;
        return passes;
    };
    // 0.05 ms more or less, as the time of a pass is never quite exact.
    const auto close = [&](SdlGpuWork work, Time picture, Span expected) {
        const uint32_t passes = most(work, picture);
        return passes + 5u >= uint32_t((expected - 50us) / 100us) && passes + 5u <= uint32_t((expected + 50us) / 100us);
    };
    require(load.hasRoom(1000u, SdlGpuWork::Extra, kStart, kStart), "an idle GPU takes anything");
    load.add(5u, kStart);
    require(load.hasRoom(1000u, SdlGpuWork::Extra, kStart, kStart), "and something to go on with");
    load.add(5u, kStart);
    require(close(SdlGpuWork::Game, kNoPicture, 6ms), "the game may have 6 ms waiting");
    require(close(SdlGpuWork::Extra, kNoPicture, 4ms), "the rest 4 ms");
    for (const SdlGpuWork work : {SdlGpuWork::Game, SdlGpuWork::Extra}) {
        require(close(work, kStart + 2050us, 2050us), "as much as there is time before a picture");
        require(close(work, kStart + 100us, 700us), "and a portion at any time");
        require(close(work, kStart - 900us, 700us), "also when the picture is late");
    }
    require(close(SdlGpuWork::Game, kStart - 1100us, 6ms), "unless it is the display that it waits for");

    // A black screen: nothing to draw, only to be told when it is done.
    load = experienced(100us);
    uint32_t portions = 0u;
    for (; portions < 1000u && load.hasRoom(0u, SdlGpuWork::Game, kNoPicture, kStart); ++portions)
        load.add(0u, kStart);
    require(portions < 100u, "portions without passes pile up");
}

// Draws scenes in lists. The next list is only put together once the last one
// has been handed over, which is why a GPU can run out of work.
struct Pipeline {
    SdlGpuWork work;
    uint32_t passes;  // of a scene
    Span every{};     // how often there is one; as soon as possible if zero

    static constexpr uint32_t kList = 36u;
    static constexpr Span kDescribing = 900us;

    Time started = kStart;
    Time described = kStart + kDescribing;
    uint32_t left = 0u, list = 0u;
    uint32_t drawn = 0u;       // passes
    Span longest{};            // from the start of a scene until the GPU was done with it
};

struct Outcome {
    Span latest{};      // how long a picture waited for what went before it
    double idle = 0.0;  // the share of time
};

// `pictures`: how often the window shows one.
Outcome simulate(Span each, std::vector<Pipeline *> pipelines, Span pictures) {
    constexpr Span kTick = 10us, kSettled = 1s, kLength = 4s;
    SdlGpuWorkload load;
    std::deque<Time> running;  // when each will be done
    Time done = kStart, watched{}, picture = kStart + pictures;
    Outcome outcome;
    for (Pipeline *pipeline : pipelines) {
        pipeline->left = pipeline->passes;
        pipeline->list = std::min(Pipeline::kList, pipeline->left);
    }
    const auto draw = [&](Span time, Time now) {
        outcome.idle += now > done && now > kStart + kSettled ? ms(now - done) : 0.0;
        done = std::max(done, now) + time;
    };
    for (Time now = kStart; now < kStart + kLength; now += kTick) {
        if (now >= picture) {
            if (now > kStart + kSettled)
                outcome.latest = std::max(outcome.latest, done - now);
            draw(50us, now);
            picture += pictures;
        }
        for (Pipeline *pipeline : pipelines) {
            while (now >= pipeline->described) {
                const uint32_t passes = std::min(load.portion(), pipeline->list);
                if (!load.hasRoom(passes, pipeline->work, picture, now)) {
                    if (running.front() > now) {
                        watched = running.front();
                        break;
                    }
                    load.finish(now, watched == running.front());
                    running.pop_front();
                    continue;
                }
                draw(passes * each, now);
                running.push_back(done);
                load.add(passes, now);
                pipeline->drawn += passes;
                pipeline->left -= passes;
                if ((pipeline->list -= passes) != 0u)
                    continue;
                pipeline->described = now + Pipeline::kDescribing;
                if (pipeline->left == 0u) {
                    if (now > kStart + kSettled)
                        pipeline->longest = std::max(pipeline->longest, done - pipeline->started);
                    pipeline->started = std::max(now, pipeline->started + pipeline->every);
                    pipeline->described = pipeline->started + Pipeline::kDescribing;
                    pipeline->left = pipeline->passes;
                }
                pipeline->list = std::min(Pipeline::kList, pipeline->left);
            }
        }
    }
    outcome.idle /= ms(kLength - kSettled);
    return outcome;
}

void picturesOnTime() {
    // A GPU that is busy for two thirds of the time, then a slower one that
    // the game's own scenes alone are too much for.
    Pipeline game{SdlGpuWork::Game, 200u, 33333us}, extra{SdlGpuWork::Extra, 200u, 33333us};
    const Outcome usual = simulate(50us, {&extra, &game}, 16667us);
    require(usual.latest < 1300us, "a picture waited for " + std::to_string(ms(usual.latest)) + " ms");
    require(game.longest < 15ms && extra.longest < 23ms,
            "scenes took " + std::to_string(ms(game.longest)) + " and " + std::to_string(ms(extra.longest)) + " ms");
    Pipeline heavy{SdlGpuWork::Game, 300u, 33333us};
    const Outcome slow = simulate(200us, {&heavy}, 60ms);
    require(slow.latest < 2800us, "on a slow GPU a picture waited for " + std::to_string(ms(slow.latest)) + " ms");
}

void neverIdle() {
    for (const Span each : {30us, 50us, 100us}) {
        Pipeline game{SdlGpuWork::Game, 200u}, extra{SdlGpuWork::Extra, 200u};
        const double alone = simulate(each, {&game}, 8333us).idle;
        const double both = simulate(each, {&extra, &game}, 8333us).idle;
        require(alone < 0.04 && both < 0.04, "a GPU with enough to do was idle for " + std::to_string(alone * 100.0) +
                                                 " and " + std::to_string(both * 100.0) + " % of the time");
    }
}

void gameFirst() {
    // The scene alone keeps the GPU busy for 20 of 33 ms.
    Pipeline alone{SdlGpuWork::Game, 200u, 33333us};
    simulate(100us, {&alone}, 16667us);
    Pipeline game{SdlGpuWork::Game, 200u, 33333us}, extra{SdlGpuWork::Extra, 200u};
    simulate(100us, {&extra, &game}, 16667us);
    require(game.longest < alone.longest + 10ms, "with others the game's scenes took " + std::to_string(ms(game.longest)) +
                                                    " ms, alone " + std::to_string(ms(alone.longest)));
    require(extra.drawn > game.drawn / 2u, "the rest gets what is left: " + std::to_string(extra.drawn) + " passes, " +
                                               std::to_string(game.drawn) + " for the game");
}

} // namespace

int main() try {
    portions();
    learning();
    room();
    picturesOnTime();
    neverIdle();
    gameFirst();
    std::puts("PASS: GPU workload");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
