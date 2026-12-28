// The GS transfer engine: BITBLTBUF/TRXPOS/TRXREG/TRXDIR against local memory.
//
// Host->local, local->local and local->host all move logical pixels, not bytes,
// so every one of them is a swizzle-aware copy. None of that changes between a
// software and a hardware backend, which is why this lives outside both and is
// tested directly against GSCpuBackend.
//
// The two hooks let a caching backend take part: it hears of a rectangle
// before a transfer reads it and after one has written it, so a GPU-side copy
// of the region cannot go stale behind a transfer's back.
#pragma once

#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace dq8::gfx {

// A rectangle of a buffer in local memory, in that buffer's own pixels.
struct GsRect {
    uint32_t base = 0u, bufferWidth = 1u, psm = 0u;
    uint32_t x = 0u, y = 0u, width = 0u, height = 0u;
};

class GsTransferEngine {
public:
    using RectHook = std::function<void(const GsRect &)>;

    explicit GsTransferEngine(GsVram &vram);

    // Called with what a transfer is about to read; the backend must make
    // local memory current there.
    void setReadHook(RectHook hook) { m_beforeRead = std::move(hook); }
    // Called with exactly what a transfer has just written. A payload that
    // ends within a row makes up to three rectangles.
    void setWriteHook(RectHook hook) { m_afterWrite = std::move(hook); }

    void reset();

    // Local->local and local->host execute here, exactly as they do on the GS:
    // the direction field in TRXDIR is what starts them.
    void begin(const GSTransferCommand &command);
    void upload(const uint8_t *data, uint32_t sizeBytes);
    uint32_t consumeLocalToHost(uint8_t *dst, uint32_t maxBytes);

    GSTransferSnapshot snapshot() const { return m_state; }
    size_t pendingLocalToHostBytes() const {
        return m_localToHost.size() - m_localToHostReadPos;
    }

    // The whole of what a transfer writes, and reads.
    static GsRect destinationOf(const GSTransferCommand &command);
    static GsRect sourceOf(const GSTransferCommand &command);

private:
    void performLocalToLocal();
    void performLocalToHost();
    uint32_t uploadRows(const uint8_t *data, uint32_t sizeBytes);
    void reportWritten(uint32_t firstPixel, uint32_t endPixel) const;

    GsVram &m_vram;
    RectHook m_beforeRead;
    RectHook m_afterWrite;

    GSTransferCommand m_command{};
    GSTransferSnapshot m_state{};

    // A GIF IMAGE payload is a byte stream, so one packed pixel can straddle
    // two UploadImage calls. Those bytes wait here rather than being dropped.
    std::array<uint8_t, 4> m_partialPixel{};
    uint32_t m_partialPixelBytes = 0u;

    std::vector<uint8_t> m_localToHost;
    size_t m_localToHostReadPos = 0u;
};

} // namespace dq8::gfx
