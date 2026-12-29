// Shows more pictures than the game draws.
//
// What the game sends its graphics hardware also goes to a second set of it,
// which draws every frame again as of moments between that frame and the one
// before (src/gfx/inbetween). FrameTimeline says when each picture is due, the
// game's own as well. The game notices nothing: it is not slowed down, sped up
// or run more often, and its clocks, timers and music never depend on this.
//
// The second set starts as a copy of the game's own and then gets every frame,
// also those without pictures. Where that is not possible, as during a movie,
// it starts afresh afterwards.
#pragma once

#include "frame_rate.h"
#include "frame_replica.h"
#include "frame_timeline.h"
#include "gfx/inbetween/display_list.h"
#include "gfx/inbetween/display_list_blend.h"
#include "gfx/inbetween/guest_frame.h"
#include "ps2_runtime.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/precise_wait.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace dq8::gfx {
class SdlGpuBackend;
}

namespace dq8 {

class FrameInterpolator final : public gfx::GuestFrameSink, public PS2Runtime::PresentScheduler {
public:
    // `window` is the backend the runtime draws with. Neither may go before
    // this does. Belongs to the thread that opened the window.
    FrameInterpolator(PS2Runtime &runtime, gfx::SdlGpuBackend &window);
    ~FrameInterpolator() override;
    FrameInterpolator(const FrameInterpolator &) = delete;
    FrameInterpolator &operator=(const FrameInterpolator &) = delete;

    // Pictures a second, or one of FrameRate's names.
    void setRate(int rate);
    int rate() const { return m_wanted; }
    // How many pictures there were so far, given how many the game finished:
    // those shown, for as long as they came from here.
    uint64_t countPictures(uint64_t finished);

    // On the guest thread.
    void guestFrame(const std::shared_ptr<const gfx::GuestFrame> &frame) override;
    void guestFrameDrawn() override;
    // On the window's thread.
    bool present() override;

private:
    using Clock = FrameTimeline::Clock;
    using Time = FrameTimeline::Time;
    using Span = FrameTimeline::Span;

    // How a step goes, for the timeline to learn from.
    struct Progress {
        FrameTimeline::Step step;
        FrameTimeline::Outcome outcome;
        uint32_t unready = 0u;  // pictures the GPU still works on
        bool drawing = false;   // there may be more of them
    };
    struct Picture {
        Time due;
        double moment;  // of the game, in VBlanks
        GSPresentationTicket ticket;
        bool extra = false;  // drawn in between, not by the game
        Time started{}, finished{};
        std::shared_ptr<Progress> unready;  // null once the GPU is done
    };
    // What the game drew last, timed while there are no other pictures.
    struct Scene {
        FrameTimeline::Step step;
        Time started{};
        GSPresentationTicket ticket;  // null once the GPU is done
    };
    // One for every frame.
    struct Job {
        std::shared_ptr<const gfx::GuestFrame> before, frame;
        std::shared_ptr<Progress> progress;                    // null: no pictures
        std::unique_ptr<const GraphicsReplica::State> start;  // null: goes on from the last
        uint32_t generation = 0u;
    };

    void draw();
    // False if the frame was not drawn at all.
    bool drawStep(const Job &job);
    bool waitForTurn(const Job &job, Time due);
    void watch();

    // With the lock held.
    void add(Picture picture, const std::shared_ptr<Progress> &progress);
    void ready(Picture &picture, Time now);
    void drop(size_t index, Time now);
    void announce();
    void settle(Progress &progress, Time now);
    void rest();
    void stopFollowing();
    void fail(const char *what);

    void updateRate();
    void report(Time now);

    PS2Runtime &m_runtime;
    gfx::SdlGpuBackend &m_window;

    // Guards everything up to the threads. Nothing waits for the GPU, the
    // display or the game with it held.
    std::mutex m_mutex;
    std::condition_variable m_work;      // for the drawing thread: a job
    std::condition_variable m_progress;  // a picture is ready, or gone
    std::condition_variable m_unready;   // for the watcher: something to watch
    FrameTimeline m_timeline;
    double m_rate = 0.0;
    bool m_stopping = false, m_failed = false;
    bool m_live = false;  // pictures come from here rather than the runtime
    Time m_lastFrame{};
    std::shared_ptr<const gfx::GuestFrame> m_before;
    std::deque<Job> m_jobs;
    bool m_following = false;     // the drawing thread has got every frame since it started
    uint32_t m_generation = 0u;   // pictures begun before the last rest() are not wanted
    std::deque<Picture> m_queue;  // by due time
    bool m_showing = false;       // one is on its way to the window
    Scene m_scene;
    Time m_lastShown{}, m_lastReady{};
    Span m_cost{};          // how long a picture keeps the GPU from the next
    bool m_missed = false;  // one was ready, but the window was not

    struct Counts {
        uint32_t frames = 0u, own = 0u, extra = 0u, late = 0u, dropped = 0u, skipped = 0u, still = 0u, cuts = 0u,
                 starts = 0u;
    };
    Counts m_counts;

    // The window's thread only.
    PreciseWait m_wait;
    int m_wanted = FrameRate::kOriginal;
    uint32_t m_scale = 0u;
    Time m_nextRateCheck{}, m_nextReport{};
    uint64_t m_pictures = 0u, m_shown = 0u, m_countedShown = 0u, m_countedFinished = 0u;

    // The drawing thread only, once it runs.
    std::unique_ptr<FrameReplica> m_replica;
    GSRasterBackend *m_replicaBackend = nullptr;
    std::unique_ptr<gfx::DisplayList> m_beforeList;
    std::shared_ptr<const DmaChain> m_beforeChain;
    gfx::DisplayListBlend m_blend;

    std::thread m_drawing, m_watching;
};

} // namespace dq8
