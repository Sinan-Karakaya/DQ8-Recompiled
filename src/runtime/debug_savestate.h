#pragma once

#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)

#include <cstdint>
#include <filesystem>
#include <string>

class PS2Runtime;

namespace dq8::debug
{
    bool saveDebugSavestate(PS2Runtime &runtime,
                            uint32_t entryPoint,
                            const std::filesystem::path &path,
                            std::string &errorOut);

    bool loadDebugSavestate(PS2Runtime &runtime,
                            uint32_t entryPoint,
                            const std::filesystem::path &path,
                            std::string &errorOut);
}

#endif // DQ8_ENABLE_DEBUG_SAVESTATES
