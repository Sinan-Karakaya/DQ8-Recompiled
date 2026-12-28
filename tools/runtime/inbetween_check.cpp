// Checks in-between pictures against frames the game really drew.
//
//   dq8-inbetween-check <recording> [--ticks=first:last] [--out=prefix] [--at=0.5,0.25] [--scale=N] [--no-draw]
//                       [--fresh]
//
// The recording comes from DQ8_FRAME_RECORD. A blend at t=0 has to look like
// the frame before, and at t=1 like the frame itself, so both are drawn and
// compared with what an unchanged replay shows. --at draws more moments, which
// only a person can judge; --out writes all of them as PNG.
//
// The replay itself is compared with the game wherever the recording has a copy
// of the game's own graphics hardware: "game off".
//
// --fresh also draws every frame on hardware that has seen none before it. A
// difference there is something the game drew or sent earlier and still uses.
#include "frame_recorder.h"
#include "frame_replica.h"
#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "gfx/gsdump/gs_frame_image.h"
#include "gfx/inbetween/display_list.h"
#include "gfx/inbetween/display_list_blend.h"
#include "gfx/inbetween/guest_frame.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace dq8;
using namespace dq8::gfx;

namespace {

struct Options {
    std::string recording, out;
    uint64_t first = 0u, last = UINT64_MAX;
    std::vector<float> moments;
    uint32_t scale = 1u;
    bool draw = true, fresh = false;
};

FrameImage picture(FrameReplica &replica) {
    replica.gs().latchHostPresentationFrame();
    std::vector<uint8_t> pixels;
    uint32_t width = 0u, height = 0u;
    FrameImage image;
    if (replica.gs().copyLatchedHostPresentationFrame(pixels, width, height)) {
        image.resize(width, height);
        std::memcpy(image.rgba.data(), pixels.data(), std::min(image.rgba.size(), pixels.size()));
    }
    return image;
}

// Percent of the pixels with a channel more than 8 levels apart.
double different(const FrameImage &a, const FrameImage &b) {
    if (a.empty() || a.width != b.width || a.height != b.height)
        return 100.0;
    size_t count = 0u;
    for (size_t pixel = 0u; pixel < a.rgba.size(); pixel += 4u) {
        int most = 0;
        for (size_t channel = 0u; channel < 3u; ++channel)
            most = std::max(most, std::abs(int(a.rgba[pixel + channel]) - int(b.rgba[pixel + channel])));
        count += most > 8;
    }
    return 100.0 * double(count) / double(a.rgba.size() / 4u);
}

double milliseconds(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

bool parse(int argc, char **argv, Options &options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&](const char *name) -> std::optional<std::string> {
            const size_t length = std::strlen(name);
            return arg.compare(0u, length, name) == 0 ? std::optional(arg.substr(length)) : std::nullopt;
        };
        if (const auto ticks = value("--ticks=")) {
            char *end = nullptr;
            options.first = std::strtoull(ticks->c_str(), &end, 10);
            if (*end == ':')
                options.last = std::strtoull(end + 1, nullptr, 10);
        } else if (const auto out = value("--out=")) {
            options.out = *out;
        } else if (const auto at = value("--at=")) {
            for (const char *text = at->c_str(); *text != '\0';) {
                char *end = nullptr;
                options.moments.push_back(std::strtof(text, &end));
                text = *end == ',' ? end + 1 : at->c_str() + at->size();
            }
        } else if (const auto scale = value("--scale=")) {
            options.scale = static_cast<uint32_t>(std::strtoul(scale->c_str(), nullptr, 10));
        } else if (arg == "--no-draw") {
            options.draw = false;
        } else if (arg == "--fresh") {
            options.fresh = true;
        } else if (options.recording.empty() && arg.compare(0u, 2u, "--") != 0) {
            options.recording = arg;
        } else {
            return false;
        }
    }
    return !options.recording.empty();
}

} // namespace

int main(int argc, char **argv) {
    using Clock = std::chrono::steady_clock;
    Options options;
    if (!parse(argc, argv, options)) {
        std::fprintf(stderr, "usage: dq8-inbetween-check <recording> [--ticks=first:last] [--out=prefix] "
                             "[--at=0.5,0.25] [--scale=N] [--no-draw] [--fresh]\n");
        return 2;
    }
    std::unique_ptr<std::FILE, int (*)(std::FILE *)> file(std::fopen(options.recording.c_str(), "rb"), &std::fclose);
    if (!file) {
        std::fprintf(stderr, "could not open %s\n", options.recording.c_str());
        return 1;
    }

    // One sees every frame as it was, the other only blended ones. Both are
    // companions, as in the game.
    std::unique_ptr<SdlGpuBackend> device;
    std::unique_ptr<FrameReplica> real, blended;
    if (options.draw) {
        std::string error;
        device = createSdlGpuBackend(error);
        if (!device) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        device->setResolutionScale(options.scale);
        real = std::make_unique<FrameReplica>(device->createCompanion());
        blended = std::make_unique<FrameReplica>(device->createCompanion());
    }

    std::shared_ptr<const GuestFrame> previousFrame;
    std::unique_ptr<DisplayList> previousList;
    FrameImage previousPicture;
    DisplayListBlend blend;
    const auto write = [&](const FrameImage &image, uint64_t tick, const char *name) {
        std::string error;
        if (!options.out.empty() &&
            !writePng(options.out + "-" + std::to_string(tick) + "-" + name + ".png", image, error))
            std::fprintf(stderr, "%s\n", error.c_str());
    };

    double worstBefore = 0.0, worstAt = 0.0, worstFresh = 0.0, worstGame = 0.0;
    while (const std::optional<RecordedFrame> recorded = readRecordedFrame(file.get())) {
        const std::shared_ptr<const GuestFrame> &frame = recorded->frame;
        const bool wanted = frame->tick >= options.first && frame->tick <= options.last;
        const bool follows = previousFrame && frame->tick > previousFrame->tick &&
                             frame->tick - previousFrame->tick <= 8u;
        double gameOff = -1.0;
        if (real && recorded->hardware) {
            if (!follows) {
                real->start(*recorded->hardware);
                blended->start(*recorded->hardware);
            } else if (wanted && !previousPicture.empty()) {
                // The game has the scene before this one on screen now.
                FrameReplica game(device->createCompanion());
                game.start(*recorded->hardware);
                game.show(*frame);
                const FrameImage theirs = picture(game);
                gameOff = different(previousPicture, theirs);
                worstGame = std::max(worstGame, gameOff);
                if (gameOff != 0.0)
                    write(theirs, previousFrame->tick, "game");
            }
        }
        if (real) {
            real->begin(*frame);
            blended->begin(*frame);
        }
        if (!wanted) {
            if (real) {
                real->skip(*frame);
                blended->skip(*frame);
            }
            previousFrame = frame;
            previousList.reset();
            previousPicture = {};
            continue;
        }
        const auto start = Clock::now();
        auto list = std::make_unique<DisplayList>(frame->chain);
        const auto parsed = Clock::now();
        FrameImage now;
        if (real) {
            real->draw(*frame, frame->chain->data);
            real->show(*frame);
            now = picture(*real);
        }
        std::printf("%llu", static_cast<unsigned long long>(frame->tick));
        if (!follows || !previousList) {
            std::printf(": %zu bytes, %zu items in %zu runs, %zu+%zu events, %llu picture bytes",
                        frame->chain->data.size(), list->items().size(), list->runs().size(), frame->show.size(),
                        frame->prepare.size(), static_cast<unsigned long long>(frame->pictureBytes));
            // Later frames may need what this one leaves behind.
            if (blended)
                blended->draw(*frame, frame->chain->data);
        } else {
            const auto matching = Clock::now();
            blend.build(*previousList, *list);
            const auto matched = Clock::now();
            const DisplayListBlend::Stats &stats = blend.stats();
            std::printf(" +%llu: %zu KB, runs %u paired %u lost %u kept, gap %u, values %u matrices %u refused %u "
                        "jumps %u, camera %.1f deg %.1f%s%s | parse %.2f match %.2f ms",
                        static_cast<unsigned long long>(frame->tick - previousFrame->tick),
                        frame->chain->data.size() / 1024u, stats.pairedRuns, stats.lostRuns, stats.kept,
                        stats.largestGap, stats.values, stats.matrices, stats.refusedItems, stats.jumps,
                        stats.cameraTurn, stats.cameraTravel,
                        blend.cut() ? " CUT" : "", blend.still() ? " still" : "", milliseconds(start, parsed),
                        milliseconds(matching, matched));
            if (blended) {
                const auto at = [&](float t) {
                    blended->draw(*frame, blend.at(t));
                    blended->show(*frame);
                    return picture(*blended);
                };
                const FrameImage before = at(0.0f);
                for (const float t : options.moments)
                    write(at(t), frame->tick, std::to_string(int(t * 100.0f)).c_str());
                const FrameImage after = at(1.0f);
                const double moved = different(previousPicture, now);
                const double atStart = different(before, previousPicture), atEnd = different(after, now);
                std::printf(" | moved %.2f%%, t=0 off %.2f%%, t=1 off %.2f%%", moved, atStart, atEnd);
                if (!blend.cut())
                    worstBefore = std::max(worstBefore, atStart);
                worstAt = std::max(worstAt, atEnd);
                write(previousPicture, frame->tick, "before");
                write(before, frame->tick, "0");
                write(now, frame->tick, "after");
            }
        }
        if (gameOff >= 0.0)
            std::printf(" | game off %.2f%%", gameOff);
        if (real && options.fresh) {
            FrameReplica fresh(device->createCompanion());
            fresh.begin(*frame);
            fresh.draw(*frame, frame->chain->data);
            fresh.show(*frame);
            const FrameImage alone = picture(fresh);
            const double off = different(alone, now);
            worstFresh = std::max(worstFresh, off);
            std::printf(" | fresh off %.2f%%", off);
            if (off != 0.0) {
                write(alone, frame->tick, "fresh");
                write(now, frame->tick, "after");
            }
        }
        std::printf("\n");
        previousFrame = frame;
        previousList = std::move(list);
        previousPicture = std::move(now);
    }
    if (real)
        std::printf("worst: t=0 off %.2f%%, t=1 off %.2f%%, game off %.2f%%, fresh off %.2f%%\n", worstBefore,
                    worstAt, worstGame, worstFresh);
    return 0;
}
