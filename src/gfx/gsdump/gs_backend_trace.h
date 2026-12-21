#pragma once

#include "runtime/gs/gs_backend.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>

namespace dq8::gfx {

// Local diagnostic format, tied to the GS struct ABI of the producing build.
enum class GsTraceOp : uint32_t { Submit, Transfer, Upload, Flush, TextureFlush,
    Sync, Present, Clear, Write, Read, Consume, Reset };
inline constexpr std::array<uint32_t, 6> kGsTraceHeader{
    0x47535452u, 1u, sizeof(GSPrimitiveBatch), sizeof(GSTransferCommand),
    sizeof(GSPresentationRequest), sizeof(GSContext)};
static_assert(std::is_trivially_copyable_v<GSPrimitiveBatch> &&
              std::is_trivially_copyable_v<GSTransferCommand> &&
              std::is_trivially_copyable_v<GSPresentationRequest> &&
              std::is_trivially_copyable_v<GSContext>);

class GsTraceBackend final : public GSRasterBackend {
public:
    GsTraceBackend(std::unique_ptr<GSRasterBackend> backend, std::string path,
                   uint32_t startFrame, uint32_t frames, std::string trigger = {},
                   bool manualOnly = false, double maxSeconds = 0.0,
                   uint64_t maxBytes = 0u)
        : m_backend(std::move(backend)), m_path(std::move(path)),
          m_start(startFrame), m_remaining(frames), m_framesPerCapture(frames),
          m_trigger(std::move(trigger)), m_manualOnly(manualOnly),
          m_maxSeconds(maxSeconds), m_maxBytes(maxBytes) {}
    ~GsTraceBackend() override { close(); }

    void requestCapture() noexcept {
        if (m_recording.load(std::memory_order_acquire))
            m_stopTrigger.store(true, std::memory_order_release);
        else
            m_manualTrigger.store(true, std::memory_order_release);
    }

    void Initialize(uint8_t *vram, uint32_t size) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->Initialize(vram, size); return; }
        std::lock_guard lock(m_mutex); m_backend->Initialize(vram, size);
    }
    void Reset() override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->Reset(); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::Reset); m_backend->Reset();
    }
    void Submit(const GSPrimitiveBatch &b) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->Submit(b); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::Submit, b); m_backend->Submit(b);
    }
    void SubmitMany(const GSPrimitiveBatch *const *batches, size_t count) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->SubmitMany(batches, count); return; }
        std::lock_guard lock(m_mutex);
        for (size_t i = 0; i < count; ++i)
            record(GsTraceOp::Submit, *batches[i]);
        m_backend->SubmitMany(batches, count);
    }
    void BeginTransfer(const GSTransferCommand &c) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->BeginTransfer(c); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::Transfer, c); m_backend->BeginTransfer(c);
    }
    void UploadImage(const uint8_t *data, uint32_t size) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->UploadImage(data, size); return; }
        std::lock_guard lock(m_mutex);
        recordBytes(GsTraceOp::Upload, data, size); m_backend->UploadImage(data, size);
    }
    void Flush() override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->Flush(); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::Flush); m_backend->Flush();
    }
    void TextureFlush() override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->TextureFlush(); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::TextureFlush); m_backend->TextureFlush();
    }
    void Sync(GSSyncReason r) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->Sync(r); return; }
        std::lock_guard lock(m_mutex); record(GsTraceOp::Sync, r); m_backend->Sync(r);
    }
    PresentationFrame Present(const GSPresentationRequest &request) override {
        if (m_recording.load(std::memory_order_acquire)) {
            std::lock_guard lock(m_mutex);
            record(GsTraceOp::Present, request);
        }
        auto frame = m_backend->Present(request);
        onFramePresented();
        return frame;
    }
    bool SupportsPreparedPresentation() const override { return m_backend->SupportsPreparedPresentation(); }
    bool QueuesPreparedPresentation() const override { return m_backend->QueuesPreparedPresentation(); }
    GSPresentationTicket PreparePresentation(const GSPresentationRequest &request) override {
        if (m_recording.load(std::memory_order_acquire)) {
            std::lock_guard lock(m_mutex);
            record(GsTraceOp::Present, request);
        }
        auto ticket = m_backend->PreparePresentation(request);
        onFramePresented();
        return ticket;
    }
    PresentationFrame DisplayPreparedPresentation(const GSPresentationTicket &ticket) override {
        return m_backend->DisplayPreparedPresentation(ticket);
    }
    void CancelPreparedPresentations() noexcept override {
        m_backend->CancelPreparedPresentations();
    }
    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override {
        if (!m_recording.load(std::memory_order_acquire)) return m_backend->ClearFramebuffer(context, rgba);
        std::lock_guard lock(m_mutex);
        record(GsTraceOp::Clear, context); write(&rgba, sizeof(rgba));
        return m_backend->ClearFramebuffer(context, rgba);
    }
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t size) override {
        if (!m_recording.load(std::memory_order_acquire)) return m_backend->ConsumeLocalToHostBytes(dst, size);
        std::lock_guard lock(m_mutex);
        record(GsTraceOp::Consume, size); return m_backend->ConsumeLocalToHostBytes(dst, size);
    }
    uint32_t ReadVram(uint32_t p, uint32_t b, uint32_t w, uint32_t x, uint32_t y) const override {
        if (!m_recording.load(std::memory_order_acquire)) return m_backend->ReadVram(p, b, w, x, y);
        std::lock_guard lock(m_mutex);
        record(GsTraceOp::Read, std::array<uint32_t, 5>{p, b, w, x, y});
        return m_backend->ReadVram(p, b, w, x, y);
    }
    void WriteVram(uint32_t p, uint32_t b, uint32_t w, uint32_t x, uint32_t y, uint32_t value) override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->WriteVram(p, b, w, x, y, value); return; }
        std::lock_guard lock(m_mutex);
        record(GsTraceOp::Write, std::array<uint32_t, 6>{p, b, w, x, y, value});
        m_backend->WriteVram(p, b, w, x, y, value);
    }
    void SnapshotVram(std::vector<uint8_t> &out) const override {
        if (!m_recording.load(std::memory_order_acquire)) { m_backend->SnapshotVram(out); return; }
        std::lock_guard lock(m_mutex);
        record(GsTraceOp::Flush); m_backend->SnapshotVram(out);
    }
    GSTransferSnapshot GetTransferSnapshot() const override {
        if (!m_recording.load(std::memory_order_acquire)) return m_backend->GetTransferSnapshot();
        std::lock_guard lock(m_mutex); return m_backend->GetTransferSnapshot();
    }

private:
    void onFramePresented() {
        const bool active = m_recording.load(std::memory_order_acquire);
        if (!active && !m_manualTrigger.load(std::memory_order_relaxed) && m_manualOnly) {
            ++m_frame;
            return;
        }
        std::lock_guard lock(m_mutex);
        if (m_file) {
            ++m_capturedFrames;
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - m_captureStart).count();
            const bool stopByManual = m_stopTrigger.exchange(false, std::memory_order_acq_rel);
            const bool stopByFrames = m_maxSeconds <= 0.0 && --m_remaining == 0u;
            const bool stopByTime = m_maxSeconds > 0.0 && elapsed >= m_maxSeconds;
            const bool stopByBytes = m_maxBytes > 0u && m_bytesWritten >= m_maxBytes;
            if (stopByManual || stopByFrames || stopByTime || stopByBytes) {
                const uint32_t frames = m_capturedFrames;
                const double mib = static_cast<double>(m_bytesWritten) / (1024.0 * 1024.0);
                const char *reason = stopByManual ? "manual" : stopByBytes ? "size-cap" : stopByTime ? "time-cap" : "frames";
                close();
                if (m_manualOnly) {
                    m_started = false;
                    m_remaining = m_framesPerCapture;
                }
                std::fprintf(stderr, "[gs-trace] finished %s (%u frames, %.1f MiB, %.2fs, %s)\n",
                             m_path.c_str(), frames, mib, elapsed, reason);
                std::fflush(stderr);
            }
        }
        ++m_frame;
        if (shouldStart()) {
            m_started = true;
            m_stopTrigger.store(false, std::memory_order_relaxed);
            std::vector<uint8_t> vram;
            m_backend->SnapshotVram(vram);
            m_file = std::fopen(m_path.c_str(), "wb");
            if (m_file) {
                std::setvbuf(m_file, nullptr, _IOFBF, 4u * 1024u * 1024u);
                m_bytesWritten = 0u;
                m_capturedFrames = 0u;
                m_captureStart = std::chrono::steady_clock::now();
                write(kGsTraceHeader.data(), sizeof(kGsTraceHeader));
                const uint32_t size = static_cast<uint32_t>(vram.size());
                write(&size, sizeof(size));
                write(vram.data(), vram.size());
                m_recording.store(true, std::memory_order_release);
                if (m_maxSeconds > 0.0) {
                    std::fprintf(stderr, "[gs-trace] starting at frame %u: %s (max %.0fs / %.0f MiB, F8 to stop)\n",
                                 m_frame, m_path.c_str(), m_maxSeconds,
                                 static_cast<double>(m_maxBytes) / (1024.0 * 1024.0));
                } else {
                    std::fprintf(stderr, "[gs-trace] starting at frame %u: %s\n", m_frame, m_path.c_str());
                }
                std::fflush(stderr);
            } else std::fprintf(stderr, "[gs-trace] cannot open %s\n", m_path.c_str());
        }
    }
    bool shouldStart() {
        if (m_started || (m_maxSeconds <= 0.0 && m_remaining == 0u)) return false;
        if (m_manualTrigger.exchange(false, std::memory_order_acq_rel)) return true;
        if (m_manualOnly) return false;
        if (m_trigger.empty()) return m_frame == m_start;
        const auto now = std::chrono::steady_clock::now();
        if (now < m_nextTriggerCheck) return false;
        m_nextTriggerCheck = now + std::chrono::milliseconds(250);
        std::error_code error;
        return std::filesystem::exists(m_trigger, error);
    }
    void close() const {
        m_recording.store(false, std::memory_order_release);
        if (m_file) std::fclose(m_file);
        m_file = nullptr;
    }
    void write(const void *data, size_t size) const {
        if (m_file) {
            if (std::fwrite(data, 1u, size, m_file) != size) {
                std::fprintf(stderr, "[gs-trace] write failed: %s\n", m_path.c_str());
                close();
            } else {
                m_bytesWritten += size;
            }
        }
    }
    void recordBytes(GsTraceOp op, const void *data, uint32_t size) const {
        if (!m_file) return;
        write(&op, sizeof(op)); write(&size, sizeof(size)); write(data, size);
    }
    template <class T> void record(GsTraceOp op, const T &value) const {
        recordBytes(op, &value, sizeof(value));
    }
    void record(GsTraceOp op) const { recordBytes(op, nullptr, 0u); }
    std::unique_ptr<GSRasterBackend> m_backend;
    std::string m_path;
    uint32_t m_start, m_remaining, m_framesPerCapture = 0, m_frame = 0;
    uint32_t m_capturedFrames = 0;
    double m_maxSeconds = 0.0;
    uint64_t m_maxBytes = 0u;
    mutable uint64_t m_bytesWritten = 0u;
    std::string m_trigger;
    bool m_started = false;
    bool m_manualOnly = false;
    std::atomic<bool> m_manualTrigger{false};
    std::atomic<bool> m_stopTrigger{false};
    mutable std::atomic<bool> m_recording{false};
    std::chrono::steady_clock::time_point m_captureStart{};
    std::chrono::steady_clock::time_point m_nextTriggerCheck{};
    mutable FILE *m_file = nullptr;
    mutable std::mutex m_mutex;
};
} // namespace dq8::gfx
