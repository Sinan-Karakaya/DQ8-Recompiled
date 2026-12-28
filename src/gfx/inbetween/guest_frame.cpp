#include "gfx/inbetween/guest_frame.h"

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace dq8::gfx {

namespace {

// Larger than any packet that draws. A movie frame is two of nearly a
// megabyte each.
constexpr uint32_t kPictureBytes = 256u * 1024u;

constexpr uint32_t kFileMark = 0x46513844u;  // "D8QF"
constexpr uint32_t kFileVersion = 2u;
constexpr uint32_t kMostBytes = 64u * 1024u * 1024u;

template <class T>
bool put(std::FILE *file, const T *values, size_t count) {
    return std::fwrite(values, sizeof(T), count, file) == count;
}

template <class T>
bool get(std::FILE *file, T *values, size_t count) {
    return std::fread(values, sizeof(T), count, file) == count;
}

template <class T>
bool putList(std::FILE *file, const std::vector<T> &list) {
    const uint32_t count = static_cast<uint32_t>(list.size());
    return put(file, &count, 1u) && put(file, list.data(), list.size());
}

template <class T>
bool getList(std::FILE *file, std::vector<T> &list) {
    uint32_t count = 0u;
    if (!get(file, &count, 1u) || count > kMostBytes / sizeof(T))
        return false;
    list.resize(count);
    return get(file, list.data(), list.size());
}

bool putEvents(std::FILE *file, const std::vector<GuestFrame::Event> &events) {
    const uint32_t count = static_cast<uint32_t>(events.size());
    return put(file, &count, 1u) && std::all_of(events.begin(), events.end(), [&](const GuestFrame::Event &event) {
               return put(file, &event.kind, 1u) && put(file, &event.address, 1u) &&
                      put(file, event.values.data(), event.values.size()) && putList(file, event.data);
           });
}

bool getEvents(std::FILE *file, std::vector<GuestFrame::Event> &events) {
    uint32_t count = 0u;
    if (!get(file, &count, 1u) || count > 65536u)
        return false;
    events.resize(count);
    return std::all_of(events.begin(), events.end(), [&](GuestFrame::Event &event) {
        return get(file, &event.kind, 1u) && get(file, &event.address, 1u) &&
               get(file, event.values.data(), event.values.size()) && getList(file, event.data);
    });
}

} // namespace

GuestDisplay readDisplay(const GSRegisters &registers) {
    return {registers.pmode,   registers.smode2,   registers.dispfb1, registers.display1,
            registers.dispfb2, registers.display2, registers.bgcolor};
}

void writeDisplay(const GuestDisplay &display, GSRegisters &registers) {
    registers.pmode = display.pmode;
    registers.smode2 = display.smode2;
    registers.dispfb1 = display.dispfb1;
    registers.display1 = display.display1;
    registers.dispfb2 = display.dispfb2;
    registers.display2 = display.display2;
    registers.bgcolor = display.bgcolor;
}

void GuestFrameTap::vif1Chain(const std::shared_ptr<const DmaChain> &chain) {
    const auto frame = std::make_shared<GuestFrame>();
    // Everything after the last packet prepares this scene.
    size_t shown = m_events.size();
    while (shown != 0u && m_events[shown - 1u].kind == GuestFrame::Event::Kind::Register)
        --shown;
    const auto middle = m_events.begin() + static_cast<std::ptrdiff_t>(shown);
    frame->show.assign(std::make_move_iterator(m_events.begin()), std::make_move_iterator(middle));
    frame->prepare.assign(std::make_move_iterator(middle), std::make_move_iterator(m_events.end()));
    m_events.clear();
    frame->chain = chain;
    frame->display = readDisplay(m_registers);
    frame->tick = m_registers.vsyncTick.load(std::memory_order_relaxed);
    frame->pictureBytes = std::exchange(m_pictureBytes, 0u);
    for (GuestFrameSink *sink : m_sinks)
        sink->guestFrame(frame);
}

void GuestFrameTap::vif1ChainDone() {
    for (GuestFrameSink *sink : m_sinks)
        sink->guestFrameDrawn();
}

void GuestFrameTap::path3Packet(const uint8_t *data, uint32_t sizeBytes) {
    if (sizeBytes >= kPictureBytes) {
        m_pictureBytes += sizeBytes;
        return;
    }
    m_events.push_back({GuestFrame::Event::Kind::Packet, 0u, {}, {data, data + sizeBytes}});
}

void GuestFrameTap::gsRegister(uint8_t address, uint64_t value) {
    m_events.push_back({GuestFrame::Event::Kind::Register, address, {value}, {}});
}

void GuestFrameTap::imageUpload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir,
                                const uint8_t *data, uint32_t sizeBytes) {
    if (sizeBytes >= kPictureBytes) {
        m_pictureBytes += sizeBytes;
        return;
    }
    m_events.push_back({GuestFrame::Event::Kind::Upload, 0u, {bitbltbuf, trxpos, trxreg, trxdir},
                        {data, data + sizeBytes}});
}

bool writeGuestFrame(std::FILE *file, const GuestFrame &frame, const std::vector<uint8_t> &hardware) {
    const std::array<uint32_t, 2> header{kFileMark, kFileVersion};
    const std::array<uint64_t, 2> numbers{frame.tick, frame.pictureBytes};
    return put(file, header.data(), header.size()) && put(file, numbers.data(), numbers.size()) &&
           putList(file, hardware) && put(file, &frame.display, 1u) && putEvents(file, frame.show) &&
           putEvents(file, frame.prepare) && putList(file, frame.chain->pieces) && putList(file, frame.chain->data);
}

std::shared_ptr<GuestFrame> readGuestFrame(std::FILE *file, std::vector<uint8_t> *hardware) {
    std::array<uint32_t, 2> header{};
    std::array<uint64_t, 2> numbers{};
    std::vector<uint8_t> unwanted;
    const auto frame = std::make_shared<GuestFrame>();
    const auto chain = std::make_shared<DmaChain>();
    if (!get(file, header.data(), header.size()) || header != std::array{kFileMark, kFileVersion} ||
        !get(file, numbers.data(), numbers.size()) || !getList(file, hardware ? *hardware : unwanted) ||
        !get(file, &frame->display, 1u) || !getEvents(file, frame->show) || !getEvents(file, frame->prepare) ||
        !getList(file, chain->pieces) || !getList(file, chain->data))
        return nullptr;
    frame->tick = numbers[0];
    frame->pictureBytes = numbers[1];
    frame->chain = chain;
    return frame;
}

} // namespace dq8::gfx
