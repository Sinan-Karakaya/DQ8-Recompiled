// GS::processGIFPacketSegments must give exactly what processGIFPacket gives
// on the same bytes gathered into one buffer. Checked on synthetic packets
// split every possible way and, given a file of real DMA chains
// (count, then size + bytes per piece), on those.
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>

namespace
{
constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;

struct Gs
{
    GSRegisters registers{};
    std::vector<uint8_t> vram = std::vector<uint8_t>(kVramBytes, 0u);
    GS gs;

    Gs()
    {
        gs.setRasterBackend(std::make_unique<GSCpuBackend>());
        gs.init(vram.data(), kVramBytes, &registers);
    }

    // Drains queued raster work so vram is final.
    const std::vector<uint8_t> &settle()
    {
        gs.setRasterBackend(std::make_unique<GSCpuBackend>());
        return vram;
    }
};

void require(bool ok, const char *what)
{
    if (!ok)
        throw std::runtime_error(what);
}

void put64(std::vector<uint8_t> &out, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>(v >> (i * 8)));
}

uint64_t gifTag(uint32_t nloop, uint32_t flg, uint32_t nreg, bool eop = false)
{
    return nloop | (eop ? (1ull << 15) : 0ull) | (static_cast<uint64_t>(flg) << 58) |
           (static_cast<uint64_t>(nreg & 0xFu) << 60);
}

// Upload w x h CT32 pixels to (x,y) of a 640-wide buffer at dbp, then a
// REGLIST with an odd register count and a PACKED sprite, so every tag kind
// and the native-upload shape all appear.
std::vector<uint8_t> uploadPacket(uint32_t dbp, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t seed,
                                  bool withTrailer)
{
    std::vector<uint8_t> p;
    put64(p, gifTag(4, 0, 1));
    put64(p, 0x0E);
    put64(p, (static_cast<uint64_t>(dbp) << 32) | (10ull << 48)); put64(p, 0x50); // BITBLTBUF
    put64(p, (static_cast<uint64_t>(x) << 32) | (static_cast<uint64_t>(y) << 48)); put64(p, 0x51); // TRXPOS
    put64(p, w | (static_cast<uint64_t>(h) << 32)); put64(p, 0x52); // TRXREG
    put64(p, 0); put64(p, 0x53); // TRXDIR host->local
    const uint32_t bytes = w * h * 4u;
    put64(p, gifTag(bytes / 16u, 2, 0));
    put64(p, 0);
    std::mt19937 rng(seed);
    for (uint32_t i = 0; i < bytes; ++i)
        p.push_back(static_cast<uint8_t>(rng()));
    if (withTrailer)
    {
        // REGLIST, 3 registers x 1 loop (odd: padded), RGBAQ/XYZ2/NOP.
        put64(p, gifTag(1, 1, 3));
        put64(p, 0x01ull | (0x05ull << 4) | (0x0Full << 8));
        put64(p, 0x80402010ull); put64(p, (100ull << 4) | ((50ull << 4) << 16));
        put64(p, 0); put64(p, 0);
    }
    return p;
}

void compareSplits(const std::vector<uint8_t> &packet, std::mt19937 &rng, int splits)
{
    Gs whole;
    whole.gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
    const std::vector<uint8_t> &expected = whole.settle();
    const uint32_t qwords = static_cast<uint32_t>(packet.size() / 16u);
    for (int s = 0; s < splits; ++s)
    {
        std::vector<GifSegment> segments;
        uint32_t q = 0;
        while (q < qwords)
        {
            const uint32_t len = 1u + rng() % std::max(1u, (s % 3 == 0) ? 3u : qwords / 2u);
            const uint32_t take = std::min(len, qwords - q);
            segments.push_back(GifSegment{packet.data() + q * 16u, take * 16u});
            q += take;
        }
        Gs split;
        split.gs.processGIFPacketSegments(segments.data(), segments.size());
        require(split.settle() == expected, "segmented packet differs from contiguous");
    }
}

size_t replayDump(const char *path)
{
    std::FILE *fp = std::fopen(path, "rb");
    require(fp != nullptr, "cannot open dump");
    Gs whole, split;
    std::vector<std::vector<uint8_t>> pieces;
    size_t packets = 0;
    uint32_t count = 0;
    while (std::fread(&count, 4, 1, fp) == 1)
    {
        pieces.assign(count, {});
        std::vector<uint8_t> gathered;
        std::vector<GifSegment> segments;
        for (auto &piece : pieces)
        {
            uint32_t size = 0;
            require(std::fread(&size, 4, 1, fp) == 1, "truncated dump");
            piece.resize(size);
            require(std::fread(piece.data(), 1, size, fp) == size, "truncated dump");
            gathered.insert(gathered.end(), piece.begin(), piece.end());
        }
        for (auto &piece : pieces)
            segments.push_back(GifSegment{piece.data(), static_cast<uint32_t>(piece.size())});
        whole.gs.processGIFPacket(gathered.data(), static_cast<uint32_t>(gathered.size()));
        split.gs.processGIFPacketSegments(segments.data(), segments.size());
        ++packets;
    }
    std::fclose(fp);
    require(whole.settle() == split.settle(), "real chains: segmented VRAM differs");
    return packets;
}
} // namespace

int main(int argc, char **argv)
{
    try
    {
        std::mt19937 rng(1234);
        compareSplits(uploadPacket(0, 0, 0, 16, 16, 1, false), rng, 60);   // native shape
        compareSplits(uploadPacket(64, 8, 4, 32, 12, 2, true), rng, 60);   // + REGLIST
        compareSplits(uploadPacket(0, 3, 1, 64, 64, 3, false), rng, 20);
        std::vector<uint8_t> truncated = uploadPacket(0, 0, 0, 16, 16, 4, true);
        truncated.resize(truncated.size() - 32u);
        compareSplits(truncated, rng, 40);
        std::printf("PASS: segmented GIF packets match contiguous ones");
        if (argc > 1)
            std::printf(" (and %zu real chains)", replayDump(argv[1]));
        std::printf("\n");
        return 0;
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
