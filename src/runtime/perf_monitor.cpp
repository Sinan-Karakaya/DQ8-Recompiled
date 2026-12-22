#include "runtime/video_mode.h"
#include "perf_monitor.h"

#if defined(__linux__)

#include "ps2_runtime.h"
#include "runtime/gs/gs_frame_stats.h"
#include "runtime/ps2_geometry_stats.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dirent.h>
#include <link.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

namespace dq8::perf
{
namespace
{
using Clock = std::chrono::steady_clock;

double secondsBetween(Clock::time_point from, Clock::time_point to)
{
    return std::chrono::duration<double>(to - from).count();
}

// ---------------------------------------------------------------------------
// Sampling profiler. SIGPROF fires on whichever thread was using the CPU
// (setitimer, unlike a process CPU-time timer_create, does not funnel every
// signal to the main thread on older kernels). The handler records the pc, the
// link register and a few frame-pointer return addresses; addresses are
// symbolized offline against the unstripped binary, matched by build id.

constexpr uint32_t kMaxFrames = 6u;

struct Sample
{
    uintptr_t pc;
    uintptr_t lr;
    uintptr_t frames[kMaxFrames];
    uint32_t tid;
    uint32_t depth;
};

// The handler fills the active buffer while the monitor thread drains the
// other into a stack histogram, so memory stays flat however long the run.
struct SampleBuffer
{
    std::unique_ptr<Sample[]> samples;
    std::atomic<size_t> next{0u};
};

constexpr size_t kBufferSamples = 65536u;
SampleBuffer g_buffers[2];
std::atomic<int> g_activeBuffer{0};
std::atomic<bool> g_sampling{false};
std::atomic<uint64_t> g_dropped{0u};
pid_t g_pid = 0;

// process_vm_readv on our own pid fails with EFAULT on a bad address instead
// of raising SIGSEGV inside the signal handler.
bool readFrameRecord(uintptr_t address, uintptr_t (&out)[2])
{
    iovec local{out, sizeof(out)};
    iovec remote{reinterpret_cast<void *>(address), sizeof(out)};
    return syscall(SYS_process_vm_readv, g_pid, &local, 1ul, &remote, 1ul, 0ul) ==
           static_cast<long>(sizeof(out));
}

void onProfSignal(int, siginfo_t *, void *raw)
{
    if (!g_sampling.load(std::memory_order_relaxed))
        return;
    const int savedErrno = errno;
    SampleBuffer &buffer = g_buffers[g_activeBuffer.load(std::memory_order_acquire)];
    const size_t index = buffer.next.fetch_add(1u, std::memory_order_relaxed);
    if (index >= kBufferSamples)
    {
        g_dropped.fetch_add(1u, std::memory_order_relaxed);
        errno = savedErrno;
        return;
    }
    Sample &sample = buffer.samples[index];
    const auto *context = static_cast<const ucontext_t *>(raw);
    sample.depth = 0u;
    sample.tid = static_cast<uint32_t>(syscall(SYS_gettid));
#if defined(__aarch64__)
    sample.pc = context->uc_mcontext.pc;
    sample.lr = context->uc_mcontext.regs[30];
    // Clang keeps frame pointers in non-leaf functions on AArch64 Linux; x29
    // points at {caller's x29, return address}.
    uintptr_t fp = context->uc_mcontext.regs[29];
    const uintptr_t sp = context->uc_mcontext.sp;
    while (sample.depth < kMaxFrames && fp >= sp && fp - sp < (64u << 20) && (fp & 7u) == 0u)
    {
        uintptr_t record[2];
        if (!readFrameRecord(fp, record) || record[1] == 0u)
            break;
        sample.frames[sample.depth++] = record[1];
        if (record[0] <= fp)
            break;
        fp = record[0];
    }
#elif defined(__x86_64__)
    // x86-64 builds omit frame pointers, so only the sampled pc is known.
    sample.pc = static_cast<uintptr_t>(context->uc_mcontext.gregs[REG_RIP]);
    sample.lr = 0u;
#else
    (void)context;
    sample.pc = 0u;
    sample.lr = 0u;
#endif
    errno = savedErrno;
}

struct StackHash
{
    size_t operator()(const std::vector<uintptr_t> &key) const noexcept
    {
        uint64_t hash = 1469598103934665603ull;
        for (const uintptr_t value : key)
        {
            hash ^= static_cast<uint64_t>(value);
            hash *= 1099511628211ull;
        }
        return static_cast<size_t>(hash);
    }
};

// ---------------------------------------------------------------------------
// Shared state. g_stateMutex guards everything below it; the monitor thread
// and finish() are the only users.

struct Config
{
    std::string perfLogPath;
    std::string profilePath;
    double interval = 5.0;
    double exitAfter = 0.0;
    unsigned profileHz = 1000u;
    double vblankHz = 60.0;
    // The measured section: profiling starts once the guest reaches this
    // vsync, and the run ends at exitAtVsync. Counting guest vsyncs rather
    // than seconds makes every device measure the same stretch of the game.
    uint64_t measureFromVsync = 0u;
    uint64_t exitAtVsync = 0u;
    std::string stages;
};

// A named stretch of guest vsyncs to report on its own (DQ8_PERF_STAGES).
struct Stage
{
    enum State
    {
        Waiting,
        Running,
        Done
    };

    std::string name;
    uint64_t first = 0u, last = 0u;
    State state = Waiting;
    Clock::time_point start, lastFrame;
    uint64_t startVsync = 0u, startFrames = 0u, frames = 0u;
    double longestGap = 0.0;
};

struct Interval
{
    double end = 0.0;
    double seconds = 0.0;
    uint64_t vsyncs = 0u;
    uint64_t frames = 0u;
};

PS2Runtime *g_runtime = nullptr;
Config g_config;
Clock::time_point g_startTime;
std::atomic<bool> g_finished{false};
volatile sig_atomic_t g_stopSignal = 0;

// Frames shown so far, from DISPFB flips (monitor thread) plus draws into the
// displayed buffer (gs_frame_stats.h).
std::atomic<uint64_t> g_flips{0u};
uint64_t framesShown();

std::mutex g_stateMutex;
FILE *g_log = nullptr;
bool g_measuring = false;
Clock::time_point g_measureStart;
uint64_t g_measureStartVsync = 0u;
uint64_t g_measureStartFrames = 0u;
std::unordered_map<std::vector<uintptr_t>, uint64_t, StackHash> g_stacks;
uint64_t g_sampleCount = 0u;
std::map<uint32_t, std::string> g_threadNames;
std::vector<Interval> g_intervals;

void logLine(const char *format, ...)
{
    char line[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    std::fprintf(stderr, "%s\n", line);
    if (g_log)
    {
        std::fprintf(g_log, "%s\n", line);
        std::fflush(g_log);
    }
}

void drainBuffer(int which)
{
    SampleBuffer &buffer = g_buffers[which];
    const size_t count = std::min(buffer.next.load(std::memory_order_acquire), kBufferSamples);
    std::vector<uintptr_t> key;
    for (size_t i = 0; i < count; ++i)
    {
        const Sample &sample = buffer.samples[i];
        key.clear();
        key.push_back(sample.tid);
        key.push_back(sample.pc);
        key.push_back(sample.lr);
        for (uint32_t depth = 0; depth < std::min(sample.depth, kMaxFrames); ++depth)
            key.push_back(sample.frames[depth]);
        ++g_stacks[key];
    }
    g_sampleCount += count;
    buffer.next.store(0u, std::memory_order_release);
}

void collectSamples()
{
    const int old = g_activeBuffer.load(std::memory_order_relaxed);
    g_activeBuffer.store(1 - old, std::memory_order_release);
    // Let a handler that picked the old buffer just before the swap finish.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    drainBuffer(old);
}

// ---------------------------------------------------------------------------
// /proc and /sys readers.

std::string readFirstLine(const std::string &path)
{
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

struct ThreadStat
{
    std::string name;
    uint64_t ticks = 0u;
};

std::map<uint32_t, ThreadStat> readThreadStats()
{
    std::map<uint32_t, ThreadStat> result;
    DIR *dir = opendir("/proc/self/task");
    if (!dir)
        return result;
    while (const dirent *entry = readdir(dir))
    {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
            continue;
        const std::string line = readFirstLine(std::string("/proc/self/task/") + entry->d_name + "/stat");
        // The name sits in parentheses and may itself contain spaces.
        const size_t open = line.find('(');
        const size_t close = line.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close + 2u > line.size())
            continue;
        ThreadStat stat;
        stat.name = line.substr(open + 1u, close - open - 1u);
        // After the name: state ppid pgrp session tty_nr tpgid flags minflt
        // cminflt majflt cmajflt utime stime.
        unsigned long long utime = 0u;
        unsigned long long stime = 0u;
        if (std::sscanf(line.c_str() + close + 2u, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu",
                        &utime, &stime) != 2)
            continue;
        stat.ticks = utime + stime;
        result.emplace(static_cast<uint32_t>(std::strtoul(entry->d_name, nullptr, 10)), std::move(stat));
    }
    closedir(dir);
    return result;
}

struct SystemCpu
{
    uint64_t busy = 0u;
    uint64_t total = 0u;
};

SystemCpu readSystemCpu()
{
    SystemCpu result;
    unsigned long long values[8]{};
    const std::string line = readFirstLine("/proc/stat");
    if (std::sscanf(line.c_str(), "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &values[0], &values[1],
                    &values[2], &values[3], &values[4], &values[5], &values[6], &values[7]) >= 4)
    {
        for (const unsigned long long value : values)
            result.total += value;
        result.busy = result.total - values[3] - values[4]; // minus idle and iowait
    }
    return result;
}

std::string cpuFrequencies()
{
    std::string result;
    unsigned previous = 0u;
    const long cpus = sysconf(_SC_NPROCESSORS_CONF);
    for (long cpu = 0; cpu < cpus && cpu < 64; ++cpu)
    {
        const std::string value =
            readFirstLine("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpufreq/scaling_cur_freq");
        if (value.empty())
            continue;
        const unsigned mhz = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10) / 1000u);
        if (mhz == previous)
            continue;
        if (!result.empty())
            result += '/';
        result += std::to_string(mhz);
        previous = mhz;
    }
    return result.empty() ? std::string("?") : result;
}

double maxTemperature()
{
    double hottest = 0.0;
    for (int zone = 0; zone < 32; ++zone)
    {
        const std::string value = readFirstLine("/sys/class/thermal/thermal_zone" + std::to_string(zone) + "/temp");
        if (value.empty())
            continue;
        double celsius = std::strtod(value.c_str(), nullptr);
        if (celsius > 1000.0)
            celsius /= 1000.0; // most drivers report millidegrees
        hottest = std::max(hottest, celsius);
    }
    return hottest;
}

uint64_t residentBytes()
{
    unsigned long long size = 0u;
    unsigned long long resident = 0u;
    if (std::sscanf(readFirstLine("/proc/self/statm").c_str(), "%llu %llu", &size, &resident) != 2)
        return 0u;
    return resident * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
}

std::string mainBuildId()
{
    std::string result;
    dl_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *data) -> int {
            auto &out = *static_cast<std::string *>(data);
            for (int i = 0; i < info->dlpi_phnum; ++i)
            {
                const ElfW(Phdr) &header = info->dlpi_phdr[i];
                if (header.p_type != PT_NOTE)
                    continue;
                const char *cursor = reinterpret_cast<const char *>(info->dlpi_addr + header.p_vaddr);
                const char *end = cursor + header.p_memsz;
                while (cursor + sizeof(ElfW(Nhdr)) <= end)
                {
                    const auto *note = reinterpret_cast<const ElfW(Nhdr) *>(cursor);
                    const char *name = cursor + sizeof(ElfW(Nhdr));
                    const char *desc = name + ((note->n_namesz + 3u) & ~3u);
                    if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4u && std::memcmp(name, "GNU", 4u) == 0)
                    {
                        char hex[3];
                        for (uint32_t byte = 0; byte < note->n_descsz; ++byte)
                        {
                            std::snprintf(hex, sizeof(hex), "%02x", static_cast<unsigned char>(desc[byte]));
                            out += hex;
                        }
                        return 1;
                    }
                    cursor = desc + ((note->n_descsz + 3u) & ~3u);
                }
            }
            return 1; // the first object is the program itself; stop there
        },
        &result);
    return result;
}

std::string executablePath()
{
    char path[4096];
    const ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1u);
    return length > 0 ? std::string(path, static_cast<size_t>(length)) : std::string();
}

uint64_t readGuestRegister(const uint64_t &reg)
{
    // Written by the EE thread; a torn read only miscounts one frame.
    return *reinterpret_cast<const volatile uint64_t *>(&reg);
}

// ---------------------------------------------------------------------------
// Reports. Callers hold g_stateMutex.

void writeProfileLocked(double elapsed)
{
    const std::string temporary = g_config.profilePath + ".tmp";
    FILE *out = std::fopen(temporary.c_str(), "w");
    if (!out)
    {
        logLine("[perf] cannot write %s: %s", temporary.c_str(), std::strerror(errno));
        return;
    }
    std::fprintf(out, "# dq8 profile v1: symbolize with tools/perf/symbolize_profile.py\n");
    std::fprintf(out, "exe %s\n", executablePath().c_str());
    std::fprintf(out, "build-id %s\n", mainBuildId().c_str());
#if defined(__aarch64__)
    std::fprintf(out, "arch aarch64\n");
#elif defined(__x86_64__)
    std::fprintf(out, "arch x86_64\n");
#endif
    std::fprintf(out, "hz %u\n", g_config.profileHz);
    std::fprintf(out, "from-vsync %llu\n", static_cast<unsigned long long>(g_measureStartVsync));
    std::fprintf(out, "seconds %.1f\n", elapsed);
    std::fprintf(out, "samples %llu\n", static_cast<unsigned long long>(g_sampleCount));
    std::fprintf(out, "dropped %llu\n", static_cast<unsigned long long>(g_dropped.load()));
    for (const auto &[tid, name] : g_threadNames)
        std::fprintf(out, "thread %u %s\n", tid, name.c_str());
    {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        while (std::getline(maps, line))
        {
            // address perms offset dev inode path: keep executable mappings.
            const size_t perms = line.find(' ');
            if (perms != std::string::npos && perms + 3u < line.size() && line[perms + 3u] == 'x')
                std::fprintf(out, "map %s\n", line.c_str());
        }
    }
    for (const auto &[stack, count] : g_stacks)
    {
        std::fprintf(out, "stack %llu %u", static_cast<unsigned long long>(count), static_cast<unsigned>(stack[0]));
        for (size_t i = 1; i < stack.size(); ++i)
            std::fprintf(out, " %llx", static_cast<unsigned long long>(stack[i]));
        std::fputc('\n', out);
    }
    std::fclose(out);
    std::rename(temporary.c_str(), g_config.profilePath.c_str());
}

void logMeasurementLocked()
{
    if (!g_measuring)
        return;
    const double seconds = secondsBetween(g_measureStart, Clock::now());
    const uint64_t vsync = g_runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
    const double vsyncRate = seconds > 0.0 ? static_cast<double>(vsync - g_measureStartVsync) / seconds : 0.0;
    const double frameRate = seconds > 0.0 ? static_cast<double>(framesShown() - g_measureStartFrames) / seconds : 0.0;
    logLine("[perf] RESULT: vsync %llu-%llu took %.1f s: %.2f vsync/s = %.1f%% of full speed, %.2f frames/s",
            static_cast<unsigned long long>(g_measureStartVsync), static_cast<unsigned long long>(vsync), seconds,
            vsyncRate, 100.0 * vsyncRate / g_config.vblankHz, frameRate);
}

void logSummaryLocked(double elapsed)
{
    logMeasurementLocked();
    if (g_intervals.empty())
        return;
    const auto rate = [](const std::vector<Interval> &intervals, size_t first) {
        double seconds = 0.0;
        uint64_t vsyncs = 0u;
        uint64_t frames = 0u;
        for (size_t i = first; i < intervals.size(); ++i)
        {
            seconds += intervals[i].seconds;
            vsyncs += intervals[i].vsyncs;
            frames += intervals[i].frames;
        }
        return std::make_pair(seconds > 0.0 ? vsyncs / seconds : 0.0, seconds > 0.0 ? frames / seconds : 0.0);
    };
    const auto whole = rate(g_intervals, 0u);
    const auto second = rate(g_intervals, g_intervals.size() / 2u);
    logLine("[perf] summary after %.0f s: whole run %.1f vsync/s (%.0f%% speed); second half %.1f vsync/s "
            "(%.0f%% speed)",
            elapsed, whole.first, 100.0 * whole.first / g_config.vblankHz, second.first,
            100.0 * second.first / g_config.vblankHz);
    if (whole.second > 0.0)
        logLine("[perf] frames shown: whole run %.1f/s, second half %.1f/s", whole.second, second.second);
}

void finishLocked()
{
    if (g_finished.exchange(true))
        return;
    const double elapsed = secondsBetween(g_startTime, Clock::now());
    if (!g_config.profilePath.empty())
    {
        itimerval off{};
        setitimer(ITIMER_PROF, &off, nullptr);
        g_sampling.store(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        drainBuffer(0);
        drainBuffer(1);
        writeProfileLocked(elapsed);
        logLine("[perf] profile: %llu samples (%llu dropped) written to %s",
                static_cast<unsigned long long>(g_sampleCount),
                static_cast<unsigned long long>(g_dropped.load()), g_config.profilePath.c_str());
    }
    logSummaryLocked(elapsed);
    std::fflush(nullptr);
}

// ---------------------------------------------------------------------------
// Monitor thread.

void reportInterval(double span, uint64_t vsyncs, uint64_t frames, const std::map<uint32_t, ThreadStat> &before,
                    const std::map<uint32_t, ThreadStat> &after, const SystemCpu &systemBefore,
                    const SystemCpu &systemAfter)
{
    static const double clockTicks = static_cast<double>(sysconf(_SC_CLK_TCK));
    static const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    std::vector<std::pair<double, std::string>> usage;
    double processPercent = 0.0;
    for (const auto &[tid, stat] : after)
    {
        const auto previous = before.find(tid);
        const uint64_t start = previous == before.end() ? 0u : previous->second.ticks;
        const double percent = 100.0 * static_cast<double>(stat.ticks - start) / (clockTicks * span);
        processPercent += percent;
        if (percent >= 1.0)
            usage.emplace_back(percent, stat.name);
        g_threadNames[tid] = stat.name;
    }
    std::sort(usage.begin(), usage.end(), [](const auto &l, const auto &r) { return l.first > r.first; });
    std::string threads;
    for (size_t i = 0; i < usage.size() && i < 6u; ++i)
    {
        char item[96];
        std::snprintf(item, sizeof(item), "%s%s %.0f%%", i ? ", " : "", usage[i].second.c_str(), usage[i].first);
        threads += item;
    }
    const uint64_t totalDelta = systemAfter.total - systemBefore.total;
    const double systemPercent =
        totalDelta ? 100.0 * static_cast<double>(cpus) * static_cast<double>(systemAfter.busy - systemBefore.busy) /
                         static_cast<double>(totalDelta)
                   : 0.0;
    const double elapsed = secondsBetween(g_startTime, Clock::now());
    // Frames are only countable once the game has shown how it presents.
    static bool s_framesSeen = false;
    s_framesSeen = s_framesSeen || frames != 0u;
    char frameRate[32] = "";
    if (s_framesSeen)
        std::snprintf(frameRate, sizeof(frameRate), "  frames %5.1f/s", frames / span);
    logLine("[perf] %6.1fs  vsync %5.1f/s (%3.0f%% speed)%s  cpu: %s | process %.0f%%, system %.0f%%  "
            "%s MHz  %.0fC  rss %llu MB",
            elapsed, vsyncs / span, 100.0 * (vsyncs / span) / g_config.vblankHz, frameRate, threads.c_str(),
            processPercent, systemPercent, cpuFrequencies().c_str(), maxTemperature(),
            static_cast<unsigned long long>(residentBytes() >> 20));
    g_intervals.push_back(Interval{elapsed, span, vsyncs, frames});

    // The geometry thread, when it is on: whether it or the game is the slow
    // side ("queue full"), and how often the game had to wait for it.
    static Ps2GeometryStats s_geometry;
    const Ps2GeometryStats geometry = ps2GeometryStats();
    if (geometry.jobs > s_geometry.jobs)
    {
        const auto percent = [&](uint64_t now, uint64_t start) { return 100.0 * static_cast<double>(now - start) / (1e9 * span); };
        logLine("[perf]   geometry thread: %.0f lists/s, %.1f MB/s, busy %.0f%%; game waited %.0f%% (queue full), "
                "%.0f%% (%.1f waits/s for it to finish)",
                static_cast<double>(geometry.jobs - s_geometry.jobs) / span,
                static_cast<double>(geometry.bytes - s_geometry.bytes) / (1e6 * span),
                percent(geometry.busyNanos, s_geometry.busyNanos), percent(geometry.fullNanos, s_geometry.fullNanos),
                percent(geometry.drainNanos, s_geometry.drainNanos),
                static_cast<double>(geometry.drains - s_geometry.drains) / span);
    }
    s_geometry = geometry;
}

uint64_t framesShown()
{
    return g_flips.load(std::memory_order_relaxed) + gsDisplayFrameCount();
}

void startSampling()
{
    g_sampling.store(true);
    itimerval timer{};
    timer.it_interval.tv_usec = static_cast<suseconds_t>(1000000u / g_config.profileHz);
    timer.it_value = timer.it_interval;
    if (setitimer(ITIMER_PROF, &timer, nullptr) != 0)
        logLine("[perf] setitimer failed: %s", std::strerror(errno));
}

void beginMeasurementLocked(Clock::time_point now, uint64_t vsync)
{
    g_measuring = true;
    g_measureStart = now;
    g_measureStartVsync = vsync;
    g_measureStartFrames = framesShown();
    if (g_config.measureFromVsync != 0u)
        logLine("[perf] vsync %llu reached after %.1f s: measuring from here",
                static_cast<unsigned long long>(vsync), secondsBetween(g_startTime, now));
    if (!g_config.profilePath.empty())
        startSampling();
}

[[noreturn]] void finishAndExit(const char *why)
{
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        logLine("[perf] %s: writing reports and exiting", why);
        finishLocked();
    }
    ps2x::save::finish(); // a state may still be on its way to the disk
    std::fflush(nullptr);
    _exit(0);
}

// The stretches DQ8_PERF_STAGES names, each reported when the guest leaves it.
std::vector<Stage> parseStages(const std::string &text)
{
    std::vector<Stage> stages;
    std::istringstream list(text);
    for (std::string item; std::getline(list, item, ',');)
    {
        const size_t equals = item.find('=');
        unsigned long long first = 0u, last = 0u;
        if (equals == std::string::npos ||
            std::sscanf(item.c_str() + equals + 1u, "%llu-%llu", &first, &last) != 2 || first >= last)
        {
            std::fprintf(stderr, "[perf] DQ8_PERF_STAGES: \"%s\" is not name=first-last\n", item.c_str());
            continue;
        }
        Stage stage;
        stage.name = item.substr(0u, equals);
        stage.first = first;
        stage.last = last;
        stages.push_back(std::move(stage));
    }
    return stages;
}

void updateStages(std::vector<Stage> &stages, Clock::time_point now, uint64_t vsync, uint64_t frames)
{
    for (Stage &stage : stages)
    {
        if (stage.state == Stage::Done || vsync < stage.first)
            continue;
        if (stage.state == Stage::Waiting)
        {
            stage.state = Stage::Running;
            stage.start = stage.lastFrame = now;
            stage.startVsync = vsync;
            stage.startFrames = stage.frames = frames;
        }
        // How long the same picture stayed on screen.
        if (frames != stage.frames || vsync >= stage.last)
        {
            const double gap = secondsBetween(stage.lastFrame, now);
            stage.longestGap = std::max(stage.longestGap, gap);
            stage.lastFrame = now;
            stage.frames = frames;
        }
        if (vsync < stage.last)
            continue;
        stage.state = Stage::Done;
        const double seconds = secondsBetween(stage.start, now);
        const double vsyncRate = seconds > 0.0 ? static_cast<double>(vsync - stage.startVsync) / seconds : 0.0;
        const double frameRate = seconds > 0.0 ? static_cast<double>(frames - stage.startFrames) / seconds : 0.0;
        std::lock_guard<std::mutex> lock(g_stateMutex);
        logLine("[perf] STAGE %s: vsync %llu-%llu took %.1f s: %.1f%% of full speed, %.2f frames/s, "
                "longest time without a new frame %.0f ms",
                stage.name.c_str(), static_cast<unsigned long long>(stage.startVsync),
                static_cast<unsigned long long>(vsync), seconds, 100.0 * vsyncRate / g_config.vblankHz, frameRate,
                1000.0 * stage.longestGap);
    }
}

void monitorLoop()
{
    std::vector<Stage> stages = parseStages(g_config.stages);
    GSRegisters &gs = g_runtime->memory().gs();
    const auto interval = std::chrono::duration<double>(g_config.interval);
    auto lastReport = Clock::now();
    auto lastProfileWrite = lastReport;
    uint64_t lastVsync = gs.vsyncTick.load(std::memory_order_relaxed);
    uint64_t lastFrames = framesShown();
    uint64_t lastDispfb1 = readGuestRegister(gs.dispfb1);
    uint64_t lastDispfb2 = readGuestRegister(gs.dispfb2);
    std::map<uint32_t, ThreadStat> lastThreads = readThreadStats();
    SystemCpu lastSystem = readSystemCpu();

    while (!g_finished.load())
    {
        // Short sleeps so a DISPFB flip is never missed: a game flips at most
        // once a vsync, every 16.7 ms.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (g_stopSignal)
            finishAndExit("stop signal");

        // A game shows a new frame either by flipping DISPFB or, like DQ8,
        // by composing it into a fixed display buffer (gs_frame_stats.h).
        const uint64_t dispfb1 = readGuestRegister(gs.dispfb1);
        const uint64_t dispfb2 = readGuestRegister(gs.dispfb2);
        if (dispfb1 != lastDispfb1 || dispfb2 != lastDispfb2)
        {
            g_flips.fetch_add(1u, std::memory_order_relaxed);
            lastDispfb1 = dispfb1;
            lastDispfb2 = dispfb2;
        }

        const auto now = Clock::now();
        const uint64_t currentVsync = gs.vsyncTick.load(std::memory_order_relaxed);
        if (!g_measuring && currentVsync >= g_config.measureFromVsync)
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            beginMeasurementLocked(now, currentVsync);
        }
        if (!stages.empty())
            updateStages(stages, now, currentVsync, framesShown());
        if (g_config.exitAtVsync != 0u && currentVsync >= g_config.exitAtVsync)
            finishAndExit("DQ8_EXIT_AT_VSYNC reached");
        if (g_config.exitAfter > 0.0 && secondsBetween(g_startTime, now) >= g_config.exitAfter)
            finishAndExit("DQ8_EXIT_AFTER reached");
        if (now - lastReport < interval)
            continue;

        const uint64_t vsync = gs.vsyncTick.load(std::memory_order_relaxed);
        const uint64_t shown = framesShown();
        const uint64_t frames = shown - lastFrames;
        std::map<uint32_t, ThreadStat> threads = readThreadStats();
        const SystemCpu system = readSystemCpu();
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_finished.load())
            break;
        reportInterval(secondsBetween(lastReport, now), vsync - lastVsync, frames, lastThreads, threads, lastSystem,
                       system);
        if (!g_config.profilePath.empty())
        {
            collectSamples();
            // Keep a recent copy on disk in case the run is killed outright.
            if (now - lastProfileWrite >= std::chrono::seconds(60))
            {
                writeProfileLocked(secondsBetween(g_startTime, now));
                lastProfileWrite = now;
            }
        }
        lastReport = now;
        lastVsync = vsync;
        lastFrames = shown;
        lastThreads = std::move(threads);
        lastSystem = system;
    }
}

std::string envString(const char *name)
{
    const char *value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

double envNumber(const char *name, double fallback)
{
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    const double parsed = std::strtod(value, nullptr);
    return parsed > 0.0 ? parsed : fallback;
}

void logSystemInfo()
{
    const std::string governor = readFirstLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    const std::string minFreq = readFirstLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq");
    const std::string maxFreq = readFirstLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq");
    logLine("[perf] %ld cpus online, governor %s, %lu-%lu MHz, build %s", sysconf(_SC_NPROCESSORS_ONLN),
            governor.empty() ? "?" : governor.c_str(), std::strtoul(minFreq.c_str(), nullptr, 10) / 1000ul,
            std::strtoul(maxFreq.c_str(), nullptr, 10) / 1000ul, mainBuildId().c_str());
}
} // namespace

void start(PS2Runtime &runtime)
{
    Config config;
    config.perfLogPath = envString("DQ8_PERF_LOG");
    config.profilePath = envString("DQ8_PROFILE");
    config.interval = envNumber("DQ8_PERF_INTERVAL", 5.0);
    config.exitAfter = envNumber("DQ8_EXIT_AFTER", 0.0);
    config.profileHz = static_cast<unsigned>(std::clamp(envNumber("DQ8_PROFILE_HZ", 1000.0), 10.0, 10000.0));
    config.vblankHz = envNumber("PS2X_VBLANK_HZ", ps2x::videoFieldRate().pal ? 50.0 : 60.0);
    config.measureFromVsync = static_cast<uint64_t>(envNumber("DQ8_MEASURE_FROM_VSYNC", 0.0));
    config.exitAtVsync = static_cast<uint64_t>(envNumber("DQ8_EXIT_AT_VSYNC", 0.0));
    config.stages = envString("DQ8_PERF_STAGES");
    if (config.perfLogPath.empty() && config.profilePath.empty() && config.exitAfter <= 0.0 &&
        config.exitAtVsync == 0u)
        return;

    g_runtime = &runtime;
    g_config = config;
    g_pid = getpid();
    g_startTime = Clock::now();
    if (!config.perfLogPath.empty())
    {
        g_log = std::fopen(config.perfLogPath.c_str(), "w");
        if (!g_log)
            std::fprintf(stderr, "[perf] cannot write %s: %s\n", config.perfLogPath.c_str(), std::strerror(errno));
    }
    logSystemInfo();

    // A benchmark killed from outside still leaves its reports behind.
    struct sigaction stop{};
    stop.sa_handler = [](int) { g_stopSignal = 1; };
    sigemptyset(&stop.sa_mask);
    sigaction(SIGTERM, &stop, nullptr);
    sigaction(SIGINT, &stop, nullptr);

    if (!config.profilePath.empty())
    {
        for (SampleBuffer &buffer : g_buffers)
            buffer.samples = std::make_unique<Sample[]>(kBufferSamples);
        struct sigaction prof{};
        prof.sa_sigaction = &onProfSignal;
        prof.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&prof.sa_mask);
        sigaction(SIGPROF, &prof, nullptr);
    }

    logLine("[perf] monitor on: log %s, profile %s, interval %.1f s, measure from vsync %llu, exit at vsync %llu "
            "or after %.0f s",
            config.perfLogPath.empty() ? "-" : config.perfLogPath.c_str(),
            config.profilePath.empty() ? "-" : config.profilePath.c_str(), config.interval,
            static_cast<unsigned long long>(config.measureFromVsync),
            static_cast<unsigned long long>(config.exitAtVsync), config.exitAfter);
    std::thread(monitorLoop).detach();
}

void finish()
{
    if (!g_runtime)
        return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    finishLocked();
}
} // namespace dq8::perf

#else // !__linux__

namespace dq8::perf
{
void start(PS2Runtime &) {}
void finish() {}
} // namespace dq8::perf

#endif
