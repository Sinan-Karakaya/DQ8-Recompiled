#include "frame_interpolator.h"

#include "ThreadNaming.h"
#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_threaded_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <utility>

namespace dq8 {

namespace {

using namespace std::chrono_literals;

// Further apart, two frames do not belong together: the game was loading.
constexpr uint64_t kMostFields = 4u;
// A game that sends nothing for this long shows what it likes some other way.
constexpr int kIdleFields = 8;
// Of the drawing thread's pictures: one on the GPU, one on its way there.
constexpr size_t kUnderWay = 2u;
// The game's backend has three places for pictures, one of them on screen.
constexpr size_t kMostOwn = 2u;
// Frames the drawing thread may be behind, at some 4 MB each.
constexpr size_t kMostJobs = 8u;

double milliseconds(FrameTimeline::Span span) { return std::chrono::duration<double, std::milli>(span).count(); }

// DQ8_FRAME_RATE_STATS=1 says every two seconds how it goes, 2 also when each
// picture is shown and which moment of the game it is of.
int statistics() {
    static const int level = [] {
        const char *value = std::getenv("DQ8_FRAME_RATE_STATS");
        return value != nullptr ? std::atoi(value) : 0;
    }();
    return level;
}

} // namespace

FrameInterpolator::FrameInterpolator(PS2Runtime &runtime, gfx::SdlGpuBackend &window)
    : m_runtime(runtime), m_window(window) {}

FrameInterpolator::~FrameInterpolator() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        rest();
    }
    m_work.notify_all();
    m_unready.notify_all();
    // The drawing thread may be waiting for a place to put a picture.
    if (m_replicaBackend != nullptr)
        m_replicaBackend->CancelPreparedPresentations();
    if (m_drawing.joinable())
        m_drawing.join();
    if (m_watching.joinable())
        m_watching.join();
}

void FrameInterpolator::setRate(int rate) {
    m_wanted = rate;
    if (rate != FrameRate::kOriginal && !m_replica) {
        // It stays until the end: its last picture may be the one on screen.
        try {
            auto backend = std::make_unique<GSThreadedBackend>(m_window.createCompanion());
            m_replicaBackend = backend.get();
            m_replica = std::make_unique<FrameReplica>(std::move(backend));
            m_drawing = std::thread([this] { draw(); });
            m_watching = std::thread([this] { watch(); });
        } catch (const std::exception &error) {
            std::lock_guard lock(m_mutex);
            fail(error.what());
        }
    }
    updateRate();
}

// The display can change under the window, and so can how it is presented to
// and the resolution.
void FrameInterpolator::updateRate() {
    const double display = m_window.displayRefreshRate();
    double rate = m_wanted;
    if (m_wanted == FrameRate::kUnlimited)
        rate = FrameTimeline::kUnlimited;
    else if (m_wanted == FrameRate::kDisplay)
        rate = display > 0.0 ? display : 60.0;
    // More than the display shows would only queue up.
    const bool held = FrameRate::kHeldToDisplay || m_window.displayOptions().presentMode == SDL_GPU_PRESENTMODE_VSYNC;
    if (display > 0.0 && held)
        rate = std::min(rate, display);
    const uint32_t scale = m_window.activeResolutionScale();
    std::lock_guard lock(m_mutex);
    m_rate = rate;
    m_timeline.setRate(rate);
    if (std::exchange(m_scale, scale) != scale)
        m_timeline.startOver();
}

// ---------------------------------------------------------------------------
// The guest thread
// ---------------------------------------------------------------------------

void FrameInterpolator::guestFrame(const std::shared_ptr<const gfx::GuestFrame> &frame) {
    const EeScheduler::VBlankTime vblank = m_runtime.eeScheduler().lastVBlank();
    const Time now = Clock::now();
    bool room = true, following = true;
    {
        std::lock_guard lock(m_mutex);
        // Movies come as pictures of their own.
        if (m_stopping || m_failed || m_rate <= 0.0 || vblank.field <= Span::zero() || frame->pictureBytes != 0u) {
            rest();
            stopFollowing();
            return;
        }
        room = std::count_if(m_queue.begin(), m_queue.end(), [](const Picture &p) { return !p.extra; }) <
               static_cast<std::ptrdiff_t>(kMostOwn);
        if (m_jobs.size() >= kMostJobs)
            stopFollowing();
        following = m_following;
    }
    // What came before the frame has put the finished scene on screen.
    GSPresentationTicket finished = room ? m_runtime.gs().prepareHostPresentation() : GSPresentationTicket{};
    std::unique_ptr<GraphicsReplica::State> start;
    if (!following && (finished || !room))
        start = std::make_unique<GraphicsReplica::State>(GraphicsReplica::stateOf(m_runtime));

    std::lock_guard lock(m_mutex);
    if (m_stopping || m_failed)
        return;
    if (room && !finished) {
        rest();
        stopFollowing();
        return;
    }
    // All this time was not enough for it.
    if (m_scene.ticket)
        m_timeline.measured(m_scene.step, now - m_scene.started);
    const uint64_t fields = m_before && frame->tick > m_before->tick ? frame->tick - m_before->tick : 0u;
    const auto progress = std::make_shared<Progress>();
    progress->step = m_timeline.step(vblank.due, vblank.field,
                                     fields <= kMostFields ? static_cast<uint32_t>(fields) : 0u, now);
    const FrameTimeline::Step &step = progress->step;
    m_scene = {step, {}, {}};
    // The game got faster, and what is left of the last step comes too late.
    for (size_t index = m_queue.size(); index-- > 0u;) {
        if (m_queue[index].due >= step.first)
            drop(index, now);
    }
    m_live = true;
    m_lastFrame = now;
    ++m_counts.frames;
    m_counts.late += step.late ? 1u : 0u;
    m_counts.starts += start ? 1u : 0u;
    // There is no time left for the pictures of steps that were not begun.
    for (Job &job : m_jobs) {
        if (const std::shared_ptr<Progress> missed = std::exchange(job.progress, nullptr)) {
            missed->outcome.trouble = true;
            missed->drawing = false;
            settle(*missed, now);
        }
    }
    progress->drawing = step.spacing > Span::zero();
    if (finished)
        add({step.first, static_cast<double>(frame->tick), std::move(finished)}, progress);
    m_jobs.push_back({m_before, frame, progress->drawing ? progress : nullptr, std::move(start), m_generation});
    m_following = true;
    m_work.notify_one();
    m_before = frame;
}

void FrameInterpolator::guestFrameDrawn() {
    {
        std::lock_guard lock(m_mutex);
        if (!m_live)
            return;
    }
    // Otherwise the GPU gets the end of the scene when the next one is sent.
    const Time now = Clock::now();
    GSPresentationTicket scene = m_runtime.gs().startHostWork();
    std::lock_guard lock(m_mutex);
    if (!m_live || m_scene.step.spacing > Span::zero())
        return;
    m_scene.started = now;
    m_scene.ticket = std::move(scene);
    m_unready.notify_one();
}

// ---------------------------------------------------------------------------
// The window's thread
// ---------------------------------------------------------------------------

bool FrameInterpolator::present() {
    const Time now = Clock::now();
    if (now >= m_nextRateCheck) {
        m_nextRateCheck = now + 500ms;
        updateRate();
    }
    const EeScheduler::VBlankTime vblank = m_runtime.eeScheduler().lastVBlank();

    std::unique_lock lock(m_mutex);
    report(now);
    if (m_live && (vblank.field <= Span::zero() || now - m_lastFrame > vblank.field * kIdleFields))
        rest();
    if (!m_live)
        return false;
    // Not for long: the window has events to see to.
    Time until = now + 2ms;
    const auto coming = std::find_if(m_queue.begin(), m_queue.end(), [&](const Picture &p) { return p.due > now; });
    if (coming != m_queue.end())
        until = std::min(until, coming->due);
    // How many there are up to the last one that is ready and due. The GPU may
    // finish one of the game's before one in between that comes first.
    size_t count = 0u;
    const auto any = [&] {
        const Time time = Clock::now();
        count = m_queue.size();
        while (count > 0u && (m_queue[count - 1u].unready || m_queue[count - 1u].due > time))
            --count;
        return count > 0u;
    };
    if (!m_wait.until(m_progress, lock, until, any))
        return true;
    // Those before it have missed their time. One of the game's own only stood
    // in for another of the same moment.
    for (; count > 1u; --count) {
        const Picture &front = m_queue.front();
        if (!front.unready && front.due == m_queue[1].due) {
            m_queue.pop_front();
            continue;
        }
        m_missed |= !front.unready && front.finished <= front.due;
        drop(0u, now);
    }
    const Picture picture = std::move(m_queue.front());
    m_queue.pop_front();
    if (picture.due <= m_lastShown) {
        announce();
        return true;
    }
    m_lastShown = picture.due;
    ++m_shown;
    ++(picture.extra ? m_counts.extra : m_counts.own);
    m_showing = true;
    lock.unlock();
    if (statistics() > 1)
        std::fprintf(stderr, "[frame-rate] %.3f ms: moment %.3f, due %.3f ms ago, %s\n",
                     milliseconds(Clock::now().time_since_epoch()), picture.moment,
                     milliseconds(Clock::now() - picture.due), picture.extra ? "extra" : "own");

    std::string error;
    if (!picture.extra) {
        m_runtime.gs().showHostPresentation(picture.ticket);
    } else {
        try {
            m_replica->gs().showHostPresentation(picture.ticket);
        } catch (const std::exception &thrown) {
            error = thrown.what();
        }
    }
    lock.lock();
    m_showing = false;
    announce();
    if (!error.empty())
        fail(error.c_str());
    return true;
}

uint64_t FrameInterpolator::countPictures(uint64_t finished) {
    std::lock_guard lock(m_mutex);
    m_pictures += m_live ? m_shown - m_countedShown : finished - m_countedFinished;
    m_countedShown = m_shown;
    m_countedFinished = finished;
    return m_pictures;
}

void FrameInterpolator::report(Time now) {
    if (statistics() < 1 || now < m_nextReport)
        return;
    const double seconds = std::chrono::duration<double>(now - m_nextReport + 2s).count();
    if (m_nextReport != Time{})
        std::fprintf(stderr,
                     "[frame-rate] %.1f/s shown: %.1f own, %.1f extra | %u frames, %u late, %u still, %u cuts, "
                     "%u starts | %u dropped, %u skipped | aim %.0f/s, delay %.2f ms, %.2f ms a picture%s\n",
                     (m_counts.own + m_counts.extra) / seconds, m_counts.own / seconds, m_counts.extra / seconds,
                     m_counts.frames, m_counts.late, m_counts.still, m_counts.cuts, m_counts.starts,
                     m_counts.dropped, m_counts.skipped, m_timeline.aim(), milliseconds(m_timeline.delay()),
                     milliseconds(m_cost), m_live ? "" : ", at rest");
    m_counts = {};
    m_nextReport = now + 2s;
}

// ---------------------------------------------------------------------------
// The drawing thread
// ---------------------------------------------------------------------------

void FrameInterpolator::draw() {
    ThreadNaming::SetCurrentThreadName("Inbetween");
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_work.wait(lock, [&] { return m_stopping || !m_jobs.empty(); });
        if (m_stopping)
            return;
        const Job job = std::move(m_jobs.front());
        m_jobs.pop_front();
        lock.unlock();
        std::string error;
        try {
            if (job.start)
                m_replica->start(*job.start);
            m_replica->begin(*job.frame);
            if (!job.progress || !drawStep(job))
                m_replica->skip(*job.frame);
        } catch (const std::exception &thrown) {
            error = thrown.what();
        }
        lock.lock();
        if (!error.empty()) {
            if (!m_stopping)
                fail(error.c_str());
            return;
        }
        if (job.progress) {
            job.progress->drawing = false;
            settle(*job.progress, Clock::now());
        }
    }
}

bool FrameInterpolator::drawStep(const Job &job) {
    if (!m_beforeList || m_beforeChain != job.before->chain)
        m_beforeList = std::make_unique<gfx::DisplayList>(job.before->chain);
    auto list = std::make_unique<gfx::DisplayList>(job.frame->chain);
    m_blend.build(*m_beforeList, *list);
    m_beforeList = std::move(list);
    m_beforeChain = job.frame->chain;
    // Nothing lies between two shots, or between two equal pictures. After a
    // cut the next step still needs the new shot, not the one before it.
    if (m_blend.cut() || m_blend.still()) {
        if (m_blend.cut())
            m_replica->draw(*job.frame, job.frame->chain->data);
        std::lock_guard lock(m_mutex);
        ++(m_blend.cut() ? m_counts.cuts : m_counts.still);
        return m_blend.cut();
    }
    const FrameTimeline::Step &step = job.progress->step;
    bool drawn = false;
    for (const FrameTimeline::Moment &moment : FrameTimeline::moments(step)) {
        if (!waitForTurn(job, moment.due)) {
            std::lock_guard lock(m_mutex);
            if (m_stopping || job.generation != m_generation)
                break;
            ++m_counts.skipped;
            job.progress->outcome.trouble = true;
            if (step.trial)
                break;
            continue;
        }
        const double fields = static_cast<double>(job.frame->tick - job.before->tick);
        Picture picture{moment.due, static_cast<double>(job.frame->tick) + moment.t * fields, {}, true, Clock::now()};
        m_replica->draw(*job.frame, m_blend.at(moment.t));
        m_replica->show(*job.frame);
        drawn = true;
        picture.ticket = m_replica->gs().prepareHostPresentation();
        std::lock_guard lock(m_mutex);
        if (job.generation == m_generation && picture.ticket)
            add(std::move(picture), job.progress);
    }
    return drawn;
}

// Pictures the GPU has no time for yet only keep the game's own waiting.
bool FrameInterpolator::waitForTurn(const Job &job, Time due) {
    std::unique_lock lock(m_mutex);
    const auto wanted = [&] { return !m_stopping && job.generation == m_generation; };
    const bool turn = m_progress.wait_until(lock, due, [&] {
        return !wanted() || std::count_if(m_queue.begin(), m_queue.end(), [](const Picture &picture) {
                                return picture.extra && picture.unready;
                            }) < static_cast<std::ptrdiff_t>(kUnderWay);
    });
    return turn && wanted() && Clock::now() < due;
}

// ---------------------------------------------------------------------------
// Both
// ---------------------------------------------------------------------------

// Notes when the GPU is done with each picture. The window's thread cannot: it
// waits for the display for as long as a whole refresh.
void FrameInterpolator::watch() {
    ThreadNaming::SetCurrentThreadName("PictureWatch");
    std::unique_lock lock(m_mutex);
    while (!m_stopping) {
        bool waiting = false;
        const Time now = Clock::now();
        for (Picture &picture : m_queue) {
            if (!picture.unready)
                continue;
            if (picture.ticket->ready())
                ready(picture, now);
            else
                waiting = true;
        }
        if (m_scene.ticket && m_scene.ticket->ready()) {
            m_timeline.measured(m_scene.step, now - m_scene.started);
            m_scene.ticket.reset();
        }
        waiting |= m_scene.ticket != nullptr;
        if (waiting)
            m_unready.wait_for(lock, 500us);
        else
            m_unready.wait(lock);
    }
}

void FrameInterpolator::add(Picture picture, const std::shared_ptr<Progress> &progress) {
    picture.unready = progress;
    ++progress->unready;
    progress->outcome.drawn += picture.extra ? 1u : 0u;
    // After one of the game's own for the same moment, which only stands in.
    const auto place = std::upper_bound(m_queue.begin(), m_queue.end(), picture.due,
                                        [](Time due, const Picture &other) { return due < other.due; });
    m_queue.insert(place, std::move(picture));
    announce();
    m_unready.notify_one();
    m_progress.notify_all();
}

void FrameInterpolator::ready(Picture &picture, Time now) {
    const std::shared_ptr<Progress> progress = std::exchange(picture.unready, nullptr);
    const FrameTimeline::Step &step = progress->step;
    const Time aim = picture.due - (step.begin - step.vblank);
    picture.finished = now;
    progress->outcome.need = std::max(progress->outcome.need, now - aim);
    if (picture.extra) {
        m_cost += (now - std::max(picture.started, m_lastReady) - m_cost) / 8;
        m_lastReady = now;
    }
    --progress->unready;
    settle(*progress, now);
    announce();
    m_progress.notify_all();
}

void FrameInterpolator::drop(size_t index, Time now) {
    const auto place = m_queue.begin() + static_cast<std::ptrdiff_t>(index);
    // Had it been ready by now, it would still have come too late.
    if (place->unready)
        ready(*place, now);
    m_queue.erase(place);
    announce();
    ++m_counts.dropped;
}

// The GPU is to have little left to do when the next picture comes, and until
// that is on its way to the window.
void FrameInterpolator::announce() {
    if (!m_showing)
        m_window.expectPicture(!m_queue.empty() && !m_queue.front().unready ? m_queue.front().due : Time{});
}

void FrameInterpolator::settle(Progress &progress, Time now) {
    if (progress.unready != 0u || progress.drawing)
        return;
    // More than the window can show is no better than more than can be drawn.
    progress.outcome.trouble |= std::exchange(m_missed, false);
    m_timeline.finished(progress.step, progress.outcome, now);
}

// Leaves the window to the runtime.
void FrameInterpolator::rest() {
    m_live = false;
    m_before.reset();
    m_scene = {};
    for (Job &job : m_jobs)
        job.progress.reset();
    m_queue.clear();
    announce();
    m_timeline.interrupted();
    ++m_generation;
    m_progress.notify_all();
}

// The drawing thread misses a frame, so the next one it gets has to come with
// a copy of the game's own graphics hardware.
void FrameInterpolator::stopFollowing() {
    m_following = false;
    m_jobs.clear();
    m_timeline.interrupted();
}

void FrameInterpolator::fail(const char *what) {
    std::fprintf(stderr, "[frame-rate] back to the game's own frames: %s\n", what);
    m_failed = true;
    rest();
    stopFollowing();
}

} // namespace dq8
