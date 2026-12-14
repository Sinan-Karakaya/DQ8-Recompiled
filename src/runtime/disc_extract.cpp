// --extract-boot-files: copies the small files the runtime opens by name
// (the boot ELF, SYSTEM.CNF, IOP modules, overlays, archive headers) out of a
// disc image. The large archives and movies stay in the image, which the
// runtime reads directly, so a handheld needs the image and a few megabytes.

#include "disc_extract.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace dq8
{
namespace
{
constexpr uint64_t kSectorSize = 2048;
// Every file the runtime opens by name is well under this; DATA*.DAT, read
// by sector, is far over it.
constexpr uint64_t kMaxExtractedBytes = 8ull << 20;

// Movies are found with sceCdSearchFile and streamed by sector, which the
// runtime serves from the image, so even the short ones stay there.
bool isMovie(const std::string &leaf)
{
    if (leaf.size() < 4)
    {
        return false;
    }
    std::string ext = leaf.substr(leaf.size() - 4);
    for (char &c : ext)
    {
        c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
    }
    return ext == ".MVI";
}

uint32_t readLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool readAt(std::ifstream &file, uint64_t offset, std::vector<uint8_t> &out, size_t count)
{
    out.assign(count, 0);
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    file.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(count));
    return file.gcount() == static_cast<std::streamsize>(count);
}

std::string isoLeafName(std::string name)
{
    const size_t semicolon = name.find(';');
    if (semicolon != std::string::npos)
    {
        name.erase(semicolon);
    }
    if (!name.empty() && name.back() == '.')
    {
        name.pop_back();
    }
    return name;
}
} // namespace

int extractBootFiles(const std::string &isoPath, const std::string &outDir)
{
    std::ifstream iso(isoPath, std::ios::binary);
    if (!iso.is_open())
    {
        std::fprintf(stderr, "[extract] cannot open %s\n", isoPath.c_str());
        return 1;
    }

    std::vector<uint8_t> pvd;
    if (!readAt(iso, 16 * kSectorSize, pvd, kSectorSize) || pvd[0] != 1 ||
        std::memcmp(pvd.data() + 1, "CD001", 5) != 0)
    {
        std::fprintf(stderr, "[extract] %s is not an ISO 9660 disc image\n", isoPath.c_str());
        return 1;
    }

    struct PendingDir
    {
        uint32_t lbn;
        uint32_t bytes;
        std::filesystem::path relative;
        uint32_t depth;
    };
    std::vector<PendingDir> pending{{readLe32(pvd.data() + 156 + 2), readLe32(pvd.data() + 156 + 10), {}, 0}};
    std::unordered_set<uint32_t> visited;
    std::vector<uint8_t> dir;
    std::vector<uint8_t> data;
    unsigned extracted = 0;

    while (!pending.empty())
    {
        const PendingDir current = pending.back();
        pending.pop_back();
        if (current.depth > 16 || current.bytes == 0 || current.bytes > (16u << 20) ||
            !visited.insert(current.lbn).second ||
            !readAt(iso, current.lbn * kSectorSize, dir, current.bytes))
        {
            continue;
        }

        size_t pos = 0;
        while (pos < dir.size())
        {
            const uint8_t length = dir[pos];
            if (length == 0)
            {
                pos = (pos / kSectorSize + 1) * kSectorSize;
                continue;
            }
            if (length < 34 || pos + length > dir.size())
            {
                break;
            }

            const uint8_t *record = dir.data() + pos;
            const uint32_t extent = readLe32(record + 2);
            const uint32_t dataLength = readLe32(record + 10);
            const bool isDir = (record[25] & 0x02) != 0;
            const uint8_t nameLength = record[32];
            pos += length;
            if (33u + nameLength > length || nameLength == 0 ||
                (nameLength == 1 && (record[33] == 0 || record[33] == 1)))
            {
                continue;
            }

            const std::string name(reinterpret_cast<const char *>(record + 33), nameLength);
            if (isDir)
            {
                pending.push_back({extent, dataLength, current.relative / name, current.depth + 1});
                continue;
            }
            const std::string leaf = isoLeafName(name);
            if (dataLength > kMaxExtractedBytes || isMovie(leaf))
            {
                continue;
            }

            const std::filesystem::path target = std::filesystem::path(outDir) / current.relative / leaf;
            std::error_code ec;
            std::filesystem::create_directories(target.parent_path(), ec);
            if (!readAt(iso, extent * kSectorSize, data, dataLength))
            {
                std::fprintf(stderr, "[extract] short read for %s\n", target.string().c_str());
                return 1;
            }
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            if (!out.good())
            {
                std::fprintf(stderr, "[extract] cannot write %s\n", target.string().c_str());
                return 1;
            }
            ++extracted;
        }
    }

    std::printf("[extract] %u files from %s into %s\n", extracted, isoPath.c_str(), outDir.c_str());
    return extracted > 0 ? 0 : 1;
}
} // namespace dq8
