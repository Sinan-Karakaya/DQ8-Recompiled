#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)

#include "debug_savestate.h"

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_savestate_stream.h"

#if defined(DQ8_LINK_OVERLAYS)
#include "overlay/overlay_manager.h"
#endif

#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace dq8::debug
{
    namespace
    {
        constexpr uint32_t kMagic = 0x53385144u; // "DQ8S"
        constexpr uint32_t kVersion = 1u;

        struct FileHeader
        {
            uint32_t magic = kMagic;
            uint32_t version = kVersion;
            uint64_t abiHash = 0;
            uint32_t overlayActiveId = 0;
            uint32_t overlayLoadCount = 0;
            uint32_t runtimePayloadBytes = 0;
        };

        uint64_t computeAbiHash(uint32_t entryPoint) noexcept
        {
            uint64_t h = 14695981039346656037ull;
            const auto mix = [&h](uint64_t v) {
                h ^= v;
                h *= 1099511628211ull;
            };
            mix(sizeof(R5900Context));
            mix(sizeof(GSRegisters));
            mix(PS2_RAM_SIZE);
            mix(entryPoint);
#if defined(DQ8_LINK_OVERLAYS)
            mix(1ull);
#else
            mix(0ull);
#endif
            return h;
        }
    }

    bool saveDebugSavestate(PS2Runtime &runtime,
                            uint32_t entryPoint,
                            const std::filesystem::path &path,
                            std::string &errorOut)
    {
        if (ps2_savestate::hasOpenMcFiles())
        {
            errorOut = "Cannot save state while a Memory Card file is open";
            return false;
        }

        bool ok = false;
        std::string innerError;
        const bool ran = runtime.eeScheduler().runAtSavestateCheckpoint([&]() -> bool {
            if (ps2_savestate::hasOpenMcFiles())
            {
                innerError = "Cannot save state while a Memory Card file is open";
                return false;
            }

            std::vector<uint8_t> runtimeBytes;
            runtime.saveRuntimeState(runtimeBytes);

            FileHeader header{};
            header.abiHash = computeAbiHash(entryPoint);
#if defined(DQ8_LINK_OVERLAYS)
            header.overlayActiveId = static_cast<uint32_t>(dq8::overlay::active());
            header.overlayLoadCount = dq8::overlay::loadCount();
#endif
            header.runtimePayloadBytes = static_cast<uint32_t>(runtimeBytes.size());

            std::error_code ec;
            if (path.has_parent_path())
            {
                std::filesystem::create_directories(path.parent_path(), ec);
            }
            const std::filesystem::path tmpPath = path.string() + ".tmp";
            {
                std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                if (!out)
                {
                    innerError = "Failed to open savestate file for writing: " + path.string();
                    return false;
                }
                out.write(reinterpret_cast<const char *>(&header), sizeof(header));
                out.write(reinterpret_cast<const char *>(runtimeBytes.data()),
                          static_cast<std::streamsize>(runtimeBytes.size()));
                out.flush();
                if (!out)
                {
                    innerError = "Failed writing savestate file: " + path.string();
                    return false;
                }
            }

            std::filesystem::rename(tmpPath, path, ec);
            if (ec)
            {
                std::filesystem::remove(path, ec);
                ec.clear();
                std::filesystem::rename(tmpPath, path, ec);
                if (ec)
                {
                    innerError = "Failed finalizing savestate file: " + ec.message();
                    return false;
                }
            }
            return true;
        });

        ok = ran;
        if (!ok)
        {
            errorOut = !innerError.empty() ? innerError : "Failed to reach savestate checkpoint";
        }
        return ok;
    }

    bool loadDebugSavestate(PS2Runtime &runtime,
                            uint32_t entryPoint,
                            const std::filesystem::path &path,
                            std::string &errorOut)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            errorOut = "Savestate file not found: " + path.string();
            return false;
        }

        FileHeader header{};
        in.read(reinterpret_cast<char *>(&header), sizeof(header));
        if (!in || header.magic != kMagic || header.version != kVersion)
        {
            errorOut = "Invalid or unsupported savestate header";
            return false;
        }
        if (header.abiHash != computeAbiHash(entryPoint))
        {
            errorOut = "Savestate ABI/build mismatch (recompile or entry changed)";
            return false;
        }

        std::vector<uint8_t> runtimeBytes(header.runtimePayloadBytes);
        if (header.runtimePayloadBytes > 0)
        {
            in.read(reinterpret_cast<char *>(runtimeBytes.data()),
                    static_cast<std::streamsize>(runtimeBytes.size()));
            if (!in)
            {
                errorOut = "Truncated savestate payload";
                return false;
            }
        }

        std::string innerError;
        const bool ran = runtime.eeScheduler().runAtSavestateCheckpoint([&]() -> bool {
            if (!runtime.loadRuntimeState(runtimeBytes))
            {
                innerError = "Failed to restore runtime state from savestate";
                return false;
            }
#if defined(DQ8_LINK_OVERLAYS)
            if (!dq8::overlay::restoreState(static_cast<dq8::overlay::Id>(header.overlayActiveId),
                                            header.overlayLoadCount,
                                            runtime.memory().getRDRAM()))
            {
                innerError = "Failed to restore overlay state from savestate";
                return false;
            }
#endif
            return true;
        });

        if (!ran)
        {
            errorOut = !innerError.empty() ? innerError : "Failed to load savestate at checkpoint";
            return false;
        }
        return true;
    }
}

#endif // DQ8_ENABLE_DEBUG_SAVESTATES
