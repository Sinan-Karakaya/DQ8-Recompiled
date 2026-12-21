// DQ8_LINK_GENERATED enables the game launcher. Without it, the executable
// reports its version so the project can build without a game dump.

#include <cstdio>

#ifndef DQ8_VERSION
#define DQ8_VERSION "0.0.0-dev"
#endif

#if defined(DQ8_LINK_GENERATED)

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>

#include "ps2_runtime.h"
#include "ps2_recompiled_functions.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_native_iop.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "screen_size.h"
#include "fast_softfloat.h"
#include "../../tools/runtime/render_cadence.h"
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
#include "debug_savestate.h"
#endif

#if defined(DQ8_HAS_SDLGPU)
#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "gfx/gsdump/gs_backend_trace.h"
#include "ui/ui_overlay.h"
#include "../../tools/runtime/gs_fan_probe.h"
#include "runtime/ps2_pad_host.h"
#include <SDL3/SDL_filesystem.h>

#include <utility>

namespace
{
    // Publish input after presenting when SDL owns the window.
    bool pumpSdlGpuPresenter(void *userData)
    {
        auto *backend = static_cast<dq8::gfx::SdlGpuBackend *>(userData);
        if (!backend->pumpEvents())
        {
            return false;
        }
        uint32_t held = 0u;
        uint32_t pressed = 0u;
        uint32_t sticks = 0u;
        backend->hostPadState(held, pressed, sticks);
        ps2PadPublishHostState(held, pressed, sticks);
        return true;
    }

    // The size the player left the window at, or 4:3 at most of the desktop.
    std::pair<uint32_t, uint32_t> initialWindowSize(const dq8::ui::Settings &settings)
    {
        if (settings.windowWidth >= 320 && settings.windowHeight >= 240)
        {
            return {static_cast<uint32_t>(settings.windowWidth), static_cast<uint32_t>(settings.windowHeight)};
        }
        SDL_Rect usable{0, 0, 1280, 960};
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
        const uint32_t height = static_cast<uint32_t>(std::max(448.0f, usable.h * 0.8f));
        return {height * 4u / 3u, height};
    }

    std::unique_ptr<dq8::ui::Overlay> createMenu(PS2Runtime &runtime, dq8::gfx::SdlGpuBackend &backend,
                                                 dq8::ui::Settings settings, const std::string &settingsPath,
                                                 bool sound
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
                                                 , bool savestatesEnabled, uint32_t entryPoint,
                                                 const std::filesystem::path &savestatePath,
                                                 std::shared_ptr<dq8::gfx::GsTraceBackend *> traceSlot
#endif
                                                 )
    {
        dq8::ui::HostServices host;
        host.version = DQ8_VERSION;
        // --mute keeps the game silent whatever the menu's volume says.
        host.setVolume = [sound](float volume) { ps2_native_iop::setVolume(sound ? volume : 0.0f); };
        // The sound driver runs in step with the audio device, so stopping
        // the device stops the IOP along with the EE's clock.
        host.setPaused = [&runtime](bool paused) {
            runtime.eeScheduler().setHostPaused(paused);
            ps2_native_iop::setPaused(paused);
        };
        host.setSpeed = [&runtime](double speed) { runtime.eeScheduler().setHostSpeed(speed); };
        host.completedRenders = [] {
            return dq8::diagnostics::RenderCadenceProbe::instance().publishedCompletedRoutines();
        };
        host.guestFrame = [] { return ps2PadCurrentGuestFrame(); };
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
        if (savestatesEnabled)
        {
            host.saveState = [&runtime, entryPoint, savestatePath](std::string &error) {
                return dq8::debug::saveDebugSavestate(runtime, entryPoint, savestatePath, error);
            };
            host.loadState = [&runtime, entryPoint, savestatePath](std::string &error) {
                return dq8::debug::loadDebugSavestate(runtime, entryPoint, savestatePath, error);
            };
        }
        if (traceSlot)
        {
            host.captureTrace = [traceSlot]() {
                if (*traceSlot)
                    (*traceSlot)->requestCapture();
            };
        }
#endif
        auto menu = std::make_unique<dq8::ui::Overlay>(backend, std::move(settings), settingsPath, std::move(host));
        std::string error;
        if (!menu->initialize(backend.window(), backend.windowTextureFormat(), error))
        {
            std::fprintf(stderr, "[dq8] in-game menu unavailable: %s\n", error.c_str());
            return nullptr;
        }
        menu->applySettings();
        backend.setOverlay(menu.get());
        return menu;
    }
}
#endif

#if defined(DQ8_LINK_OVERLAYS)
#include "overlay/overlay_manager.h"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <limits.h>
#include <unistd.h>
#endif

namespace
{
    // Redirect the retail no-op wrappers to the surviving guest printf.
    // This matches the PCSX2 trace patch and preserves guest formatting.
    constexpr uint32_t kDebugPrintfWrapper = 0x00146E20u;
    constexpr uint32_t kBattleLogWrapper = 0x00321620u;

    // The ELF header points at a scratchpad-address table at 0x00100008.
    // Start at the first executable instruction, crt0_start, instead.
    constexpr uint32_t kDefaultEntryPoint = 0x0010008Cu;
    constexpr const char *kElfFileName = "SLUS_212.07";
    constexpr const char *kDefaultLaunchIniName = "dq8.ini";

    std::string trimWhitespace(const std::string &text)
    {
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return {};
        return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1u);
    }

    std::string stripQuotes(std::string text)
    {
        if (text.size() >= 2u && text.front() == '"' && text.back() == '"')
            return text.substr(1u, text.size() - 2u);
        return text;
    }

    std::string iniSanitize(const std::string &text)
    {
        std::string out;
        out.reserve(text.size());
        for (const char c : text)
            if (c != '\r' && c != '\n')
                out += c;
        return out;
    }

    std::filesystem::path utf8Path(const std::string &path)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
    }

    std::string pathUtf8(const std::filesystem::path &path)
    {
        const std::u8string u8 = path.u8string();
        return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
    }

    std::string toLowerAscii(std::string text)
    {
        for (char &c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }

    void parseBoolFlag(const std::string &text, bool &out)
    {
        const std::string lower = toLowerAscii(text);
        if (lower == "1" || lower == "true" || lower == "yes" || lower == "on")
            out = true;
        else if (lower == "0" || lower == "false" || lower == "no" || lower == "off")
            out = false;
    }

    std::filesystem::path executableDirectory(const char *argv0)
    {
        std::error_code ec;
#ifdef _WIN32
        std::wstring buffer(32768u, L'\0');
        const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len > 0u && len < buffer.size())
        {
            buffer.resize(len);
            return std::filesystem::path(buffer).parent_path();
        }
#elif defined(__APPLE__)
        uint32_t size = 0u;
        _NSGetExecutablePath(nullptr, &size);
        if (size > 0u)
        {
            std::string buffer(size, '\0');
            if (_NSGetExecutablePath(buffer.data(), &size) == 0)
            {
                const std::filesystem::path resolved = std::filesystem::weakly_canonical(utf8Path(buffer.c_str()), ec);
                if (!ec && !resolved.empty())
                    return resolved.parent_path();
            }
        }
#elif defined(__linux__)
        const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (!ec && !exe.empty())
            return exe.parent_path();
#endif
        if (argv0 && *argv0)
        {
            const std::filesystem::path candidate = utf8Path(argv0);
            if (candidate.has_parent_path())
            {
                const std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
                return (!ec && resolved.has_parent_path()) ? resolved.parent_path() : candidate.parent_path();
            }
        }
        return {};
    }

    std::filesystem::path defaultLauncherIniPath()
    {
#ifdef _WIN32
        if (const wchar_t *appData = _wgetenv(L"APPDATA"); appData && *appData)
            return std::filesystem::path(appData) / L"DQ8Recomp" / L"Launcher" / L"launcher.ini";
#elif defined(__APPLE__)
        if (const char *home = std::getenv("HOME"); home && *home)
            return utf8Path(home) / "Library" / "Application Support" / "DQ8Recomp" / "Launcher" / "launcher.ini";
#else
        if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
            return utf8Path(xdg) / "DQ8Recomp" / "Launcher" / "launcher.ini";
        if (const char *home = std::getenv("HOME"); home && *home)
            return utf8Path(home) / ".local" / "share" / "DQ8Recomp" / "Launcher" / "launcher.ini";
#endif
#if defined(DQ8_HAS_SDLGPU)
        if (char *folder = SDL_GetPrefPath("DQ8Recomp", "Launcher"))
        {
            std::filesystem::path path = utf8Path(folder) / "launcher.ini";
            SDL_free(folder);
            return path;
        }
#endif
        return {};
    }

    struct LauncherIniData
    {
        std::string disc;
        std::string workspace;
    };

    LauncherIniData loadLauncherIni()
    {
        LauncherIniData out;
        const std::filesystem::path path = defaultLauncherIniPath();
        if (path.empty())
            return out;
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return out;
        for (std::string line; std::getline(file, line);)
        {
            const std::string trimmed = trimWhitespace(line);
            if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' || trimmed[0] == '[')
                continue;
            const auto eq = trimmed.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = toLowerAscii(trimWhitespace(trimmed.substr(0, eq)));
            const std::string value = stripQuotes(trimWhitespace(trimmed.substr(eq + 1u)));
            if (key == "disc")
                out.disc = value;
            else if (key == "workspace")
                out.workspace = value;
        }
        return out;
    }

    std::string findFirstIsoInFolder(const std::filesystem::path &folder)
    {
        if (folder.empty())
            return {};
        std::error_code ec;
        if (!std::filesystem::is_directory(folder, ec))
            return {};
        std::string fallbackIso;
        for (const auto &entry : std::filesystem::directory_iterator(folder, ec))
        {
            if (ec || !entry.is_regular_file(ec))
                continue;
            const std::string ext = toLowerAscii(pathUtf8(entry.path().extension()));
            if (ext != ".iso")
                continue;
            const std::string nameLower = toLowerAscii(pathUtf8(entry.path().filename()));
            const std::string full = pathUtf8(entry.path());
            if (nameLower.find("dragon quest") != std::string::npos || nameLower.find("slus") != std::string::npos)
                return full;
            if (fallbackIso.empty())
                fallbackIso = full;
        }
        return fallbackIso;
    }

    std::string discoverDefaultElf(const std::filesystem::path &exeDir, const LauncherIniData &launcher)
    {
        std::error_code ec;
        auto tryCandidate = [&](const std::filesystem::path &p) -> std::string {
            if (!p.empty() && std::filesystem::is_regular_file(p, ec))
            {
                const std::filesystem::path resolved = std::filesystem::weakly_canonical(p, ec);
                return pathUtf8((!ec && !resolved.empty()) ? resolved : p);
            }
            return {};
        };

        if (!launcher.workspace.empty())
        {
            const std::filesystem::path ws = utf8Path(launcher.workspace);
            if (auto found = tryCandidate(ws / "Extracted_Usa" / kElfFileName); !found.empty())
                return found;
            if (auto found = tryCandidate(ws / kElfFileName); !found.empty())
                return found;
        }
        if (!exeDir.empty())
        {
            for (const std::filesystem::path &cand : {
                     exeDir / kElfFileName,
                     exeDir / "Extracted_Usa" / kElfFileName,
                     exeDir / ".." / ".." / ".." / "Extracted_Usa" / kElfFileName,
                     exeDir / ".." / ".." / ".." / ".." / "Extracted_Usa" / kElfFileName,
                 })
            {
                if (auto found = tryCandidate(cand); !found.empty())
                    return found;
            }
        }
        return {};
    }

    std::string discoverDefaultIso(const std::filesystem::path &exeDir, const LauncherIniData &launcher)
    {
        std::error_code ec;
        if (!launcher.disc.empty() && std::filesystem::is_regular_file(utf8Path(launcher.disc), ec))
            return launcher.disc;
        if (!launcher.workspace.empty())
        {
            if (auto found = findFirstIsoInFolder(utf8Path(launcher.workspace)); !found.empty())
                return found;
        }
        if (!exeDir.empty())
        {
            if (auto found = findFirstIsoInFolder(exeDir); !found.empty())
                return found;
        }
        return launcher.disc;
    }

    struct LaunchConfig
    {
        std::string elfPath;
        std::string isoPath;
        std::string cdRoot;
        uint32_t entryPoint = kDefaultEntryPoint;
        bool tracePrintf = false;
        bool sound = true;
#if defined(DQ8_HAS_SDLGPU)
        std::string rasterBackend = "sdlgpu";
#else
        std::string rasterBackend = "sw";
#endif
        uint32_t resolutionScale = 0u; // 0: the menu's saved setting

        bool hasElf = false;
        bool hasIso = false;
        bool hasCdRoot = false;
        bool hasEntry = false;
        bool hasTracePrintf = false;
        bool hasMute = false;
        bool hasGs = false;
        bool hasScale = false;
    };

    std::string resolveConfigPathValue(const std::filesystem::path &exeDir, const std::string &raw)
    {
        if (raw.empty() || exeDir.empty())
            return raw;
        const std::filesystem::path p = utf8Path(raw);
        if (p.is_absolute())
            return raw;
        std::error_code ec;
        const std::filesystem::path joined = exeDir / p;
        if (std::filesystem::exists(joined, ec))
        {
            const std::filesystem::path resolved = std::filesystem::weakly_canonical(joined, ec);
            return pathUtf8((!ec && !resolved.empty()) ? resolved : joined);
        }
        return raw;
    }

    bool loadLaunchConfig(const std::filesystem::path &path, const std::filesystem::path &exeDir, LaunchConfig &cfg)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return false;
        std::string section;
        for (std::string line; std::getline(file, line);)
        {
            const std::string trimmed = trimWhitespace(line);
            if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
                continue;
            if (trimmed.front() == '[' && trimmed.back() == ']')
            {
                section = toLowerAscii(trimWhitespace(trimmed.substr(1u, trimmed.size() - 2u)));
                continue;
            }
            if (!section.empty() && section != "launch")
                continue;
            const auto eq = trimmed.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = toLowerAscii(trimWhitespace(trimmed.substr(0, eq)));
            const std::string value = stripQuotes(trimWhitespace(trimmed.substr(eq + 1u)));
            if (key == "elf")
            {
                cfg.elfPath = resolveConfigPathValue(exeDir, value);
                cfg.hasElf = true;
            }
            else if (key == "iso")
            {
                cfg.isoPath = resolveConfigPathValue(exeDir, value);
                cfg.hasIso = true;
            }
            else if (key == "cd_root" || key == "cdroot")
            {
                cfg.cdRoot = resolveConfigPathValue(exeDir, value);
                cfg.hasCdRoot = true;
            }
            else if (key == "gs" || key == "backend")
            {
                if (!value.empty())
                {
                    cfg.rasterBackend = toLowerAscii(value);
                    cfg.hasGs = true;
                }
            }
            else if (key == "scale")
            {
                char *end = nullptr;
                const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
                if (end != value.c_str() && *end == '\0')
                {
                    cfg.resolutionScale = static_cast<uint32_t>(parsed);
                    cfg.hasScale = true;
                }
            }
            else if (key == "entry")
            {
                char *end = nullptr;
                const unsigned long parsed = std::strtoul(value.c_str(), &end, 0);
                if (end != value.c_str() && *end == '\0')
                {
                    cfg.entryPoint = static_cast<uint32_t>(parsed);
                    cfg.hasEntry = true;
                }
            }
            else if (key == "mute")
            {
                bool muted = !cfg.sound;
                parseBoolFlag(value, muted);
                cfg.sound = !muted;
                cfg.hasMute = true;
            }
            else if (key == "trace_printf")
            {
                parseBoolFlag(value, cfg.tracePrintf);
                cfg.hasTracePrintf = true;
            }
        }
        return true;
    }

    bool saveLaunchConfig(const std::filesystem::path &path, const LaunchConfig &cfg)
    {
        std::error_code ec;
        if (const auto parent = path.parent_path(); !parent.empty())
            std::filesystem::create_directories(parent, ec);

        std::ostringstream out;
        char entryHex[16];
        std::snprintf(entryHex, sizeof(entryHex), "0x%08X", cfg.entryPoint);
        out << "; DQ8Recomp launch configuration\n"
            << "; Loaded automatically when dq8 runs without an ELF path argument.\n"
            << "; Command-line arguments (--iso=..., --gs=..., etc.) still override these values.\n\n"
            << "[launch]\n"
            << "; Path to the extracted SLUS_212.07 executable\n"
            << "elf = " << iniSanitize(cfg.elfPath) << "\n"
            << "; Path to the PS2 disc image (.iso) used for HD6 archives\n"
            << "iso = " << iniSanitize(cfg.isoPath) << "\n"
            << "; Optional cdrom0: override directory (empty = ELF directory)\n"
            << "cd_root = " << iniSanitize(cfg.cdRoot) << "\n"
            << "; Graphics backend: sdlgpu or sw\n"
            << "gs = " << iniSanitize(cfg.rasterBackend) << "\n"
            << "; Internal resolution scale for sdlgpu (0 = use in-game F1 menu setting, 1..8 = override)\n"
            << "scale = " << cfg.resolutionScale << "\n"
            << "; Entry point PC address\n"
            << "entry = " << entryHex << "\n"
            << "; Audio mute (0 = enabled, 1 = muted)\n"
            << "mute = " << (cfg.sound ? 0 : 1) << "\n"
            << "; Restore retail debug logging (0 = off, 1 = on)\n"
            << "trace_printf = " << (cfg.tracePrintf ? 1 : 0) << "\n";

        std::filesystem::path tmp = path;
        tmp += ".tmp";
        {
            std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
            if (!file)
                return false;
            file << out.str();
            if (!file.flush())
                return false;
        }
        std::filesystem::rename(tmp, path, ec);
        if (!ec)
            return true;
        std::filesystem::remove(tmp, ec);
        return false;
    }
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    struct ScopedTimerPeriod {
        bool active = (timeBeginPeriod(1u) == TIMERR_NOERROR);
        ~ScopedTimerPeriod() {
            if (active)
                timeEndPeriod(1u);
        }
    } timerPeriod;
#endif
    LaunchConfig cli;
    cli.rasterBackend = "sw";
    std::string configFileArg;
    bool hasConfigArg = false;
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    bool savestatesEnabled = true;
    bool loadStateOnStart = false;
    bool hasCustomStatePath = false;
    std::filesystem::path savestatePath;
    auto traceSlot = std::make_shared<dq8::gfx::GsTraceBackend *>(nullptr);
#endif

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg.rfind("--entry=", 0) == 0)
        {
            cli.entryPoint = static_cast<uint32_t>(std::strtoul(arg.c_str() + 8, nullptr, 0));
            cli.hasEntry = true;
        }
        else if (arg == "--trace-printf")
        {
            cli.tracePrintf = true;
            cli.hasTracePrintf = true;
        }
        else if (arg == "--mute")
        {
            cli.sound = false;
            cli.hasMute = true;
        }
        else if (arg.rfind("--gs=", 0) == 0)
        {
            cli.rasterBackend = arg.substr(5);
            cli.hasGs = true;
        }
        else if (arg.rfind("--scale=", 0) == 0)
        {
            cli.resolutionScale = static_cast<uint32_t>(std::strtoul(arg.c_str() + 8, nullptr, 10));
            cli.hasScale = true;
        }
        else if (arg.rfind("--iso=", 0) == 0)
        {
            cli.isoPath = arg.substr(6);
            cli.hasIso = true;
        }
        else if (arg.rfind("--cd-root=", 0) == 0)
        {
            cli.cdRoot = arg.substr(10);
            cli.hasCdRoot = true;
        }
        else if (arg.rfind("--config=", 0) == 0)
        {
            configFileArg = arg.substr(9);
            hasConfigArg = true;
        }
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
        else if (arg == "--enable-savestates")
        {
            savestatesEnabled = true;
        }
        else if (arg == "--disable-savestates")
        {
            savestatesEnabled = false;
        }
        else if (arg.rfind("--state-path=", 0) == 0)
        {
            savestatePath = arg.substr(13);
            hasCustomStatePath = true;
        }
        else if (arg.rfind("--load-state=", 0) == 0)
        {
            savestatesEnabled = true;
            loadStateOnStart = true;
            if (!hasCustomStatePath)
                savestatePath = arg.substr(13);
        }
#endif
        else if (arg == "-h" || arg == "--help")
        {
            std::printf("usage: dq8 [path-to-SLUS_212.07] [options]\n"
                        "  When no ELF path is given, dq8 loads launch parameters from dq8.ini\n"
                        "  beside the executable (created on first run from launcher.ini defaults).\n"
                        "  --config=PATH    launch .ini path (overrides DQ8_CONFIG_FILE and ./dq8.ini)\n"
                        "  --entry=0xADDR   override the start PC (default 0x%08X = crt0_start)\n"
                        "  --iso=PATH       disc image for sector reads, including HD6 archives\n"
                        "  --cd-root=DIR    cdrom0: directory (default: the ELF's directory)\n"
                        "  --gs=BACKEND     raster backend: sw (default for CLI) or sdlgpu\n"
                        "  --scale=N        internal resolution multiplier for --gs=sdlgpu, for this run\n"
                        "                   (default: the in-game menu's setting)\n"
                        "  --mute           run the sound driver without playing anything\n"
                        "  --trace-printf   restore retail debug logging through the guest formatter\n"
                        "                   Set PS2X_DECI2_LOG_LIMIT=0 to remove the log limit.\n"
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
                        "  --enable-savestates  debug-only single-slot savestates (F5 save, F9 load)\n"
                        "  --state-path=PATH    debug savestate file (default: <exe>/debug.dq8state)\n"
                        "  --load-state=PATH    implies --enable-savestates and loads state on boot\n"
#endif
                        ,
                        kDefaultEntryPoint);
            return 0;
        }
        else if (!cli.hasElf)
        {
            cli.elfPath = arg;
            cli.hasElf = true;
        }
    }

    LaunchConfig active = cli;
    const std::filesystem::path exeDir = executableDirectory(argc > 0 ? argv[0] : nullptr);
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    if (savestatePath.empty())
    {
        savestatePath = exeDir / "debug.dq8state";
    }
#endif
    if (!cli.hasElf || hasConfigArg)
    {
        const char *envConfig = std::getenv("DQ8_CONFIG_FILE");
        std::filesystem::path configPath;
        bool explicitConfig = false;
        if (hasConfigArg)
        {
            configPath = utf8Path(configFileArg);
            explicitConfig = true;
        }
        else if (envConfig && *envConfig)
        {
            configPath = utf8Path(envConfig);
            explicitConfig = true;
        }
        else
        {
            configPath = exeDir.empty() ? std::filesystem::path(kDefaultLaunchIniName)
                                        : (exeDir / kDefaultLaunchIniName);
        }

        LaunchConfig iniConfig;
        std::error_code ec;
        const bool exists = std::filesystem::is_regular_file(configPath, ec);
        if (exists)
        {
            if (!loadLaunchConfig(configPath, exeDir, iniConfig))
            {
                std::fprintf(stderr, "[dq8] could not read launch config %s\n", pathUtf8(configPath).c_str());
                return 1;
            }
            std::printf("[dq8] launch config = %s\n", pathUtf8(configPath).c_str());
            if (iniConfig.elfPath.empty() && !cli.hasElf)
            {
                const LauncherIniData launcher = loadLauncherIni();
                iniConfig.elfPath = discoverDefaultElf(exeDir, launcher);
                if (!iniConfig.hasIso)
                    iniConfig.isoPath = discoverDefaultIso(exeDir, launcher);
            }
            else if (!iniConfig.hasIso && !cli.hasIso)
            {
                const LauncherIniData launcher = loadLauncherIni();
                iniConfig.isoPath = discoverDefaultIso(exeDir, launcher);
            }
        }
        else if (explicitConfig)
        {
            std::fprintf(stderr, "[dq8] launch config not found: %s\n", pathUtf8(configPath).c_str());
            return 1;
        }
        else
        {
            const LauncherIniData launcher = loadLauncherIni();
            iniConfig.elfPath = discoverDefaultElf(exeDir, launcher);
            iniConfig.isoPath = discoverDefaultIso(exeDir, launcher);
            if (!iniConfig.elfPath.empty() && saveLaunchConfig(configPath, iniConfig))
            {
                std::printf("[dq8] created default launch config = %s\n", pathUtf8(configPath).c_str());
            }
        }

        if (cli.hasElf) iniConfig.elfPath = cli.elfPath;
        if (cli.hasIso) iniConfig.isoPath = cli.isoPath;
        if (cli.hasCdRoot) iniConfig.cdRoot = cli.cdRoot;
        if (cli.hasEntry) iniConfig.entryPoint = cli.entryPoint;
        if (cli.hasTracePrintf) iniConfig.tracePrintf = cli.tracePrintf;
        if (cli.hasMute) iniConfig.sound = cli.sound;
        if (cli.hasGs) iniConfig.rasterBackend = cli.rasterBackend;
        if (cli.hasScale) iniConfig.resolutionScale = cli.resolutionScale;
        active = std::move(iniConfig);
    }

    const std::string &elfPath = active.elfPath;
    const std::string &isoPath = active.isoPath;
    const std::string &cdRoot = active.cdRoot;
    const uint32_t entryPoint = active.entryPoint;
    const bool tracePrintf = active.tracePrintf;
    const bool sound = active.sound;
    const std::string &rasterBackend = active.rasterBackend;
    const uint32_t resolutionScale = active.resolutionScale;

    if (elfPath.empty())
    {
        std::fprintf(stderr,
                     "DQ8Recomp %s\n"
                     "usage: dq8 [path-to-SLUS_212.07] [--entry=0xADDR]\n"
                     "       Or create %s beside the executable (e.g. from launcher.ini).\n",
                     DQ8_VERSION, kDefaultLaunchIniName);
        return 1;
    }

    std::printf("DQ8Recomp %s -- loading %s, entry 0x%08X\n",
               DQ8_VERSION, elfPath.c_str(), entryPoint);

    PS2Runtime runtime;

#if defined(DQ8_HAS_SDLGPU)
    // Built before initialize(), because that is where the runtime would open
    // its own window: with a presenter installed it opens none, and raylib is
    // never initialised at all.
    std::unique_ptr<dq8::gfx::SdlGpuBackend> sdlBackend;
    // Declared after the runtime, so it goes before the backend it draws with.
    std::unique_ptr<dq8::ui::Overlay> menu;
    std::string backendError;
    if (rasterBackend == "sdlgpu")
    {
        sdlBackend = dq8::gfx::createSdlGpuBackend(backendError);
        if (sdlBackend)
        {
            dq8::ui::Settings settings;
            const std::string settingsPath = dq8::ui::defaultSettingsPath();
            if (!dq8::ui::loadSettings(settingsPath, settings))
            {
                std::fprintf(stderr, "[dq8] could not read %s; using default settings\n", settingsPath.c_str());
            }
            // --scale is for this run; the saved setting stays as it was.
            sdlBackend->setResolutionScale(resolutionScale != 0u ? resolutionScale : settings.resolutionScale);
            const auto [width, height] = initialWindowSize(settings);
            std::string windowError;
            // Allow renderer comparisons using the runtime's presenter.
            const char *noWindow = std::getenv("DQ8_GFX_NO_WINDOW");
            if (noWindow != nullptr && *noWindow != '\0')
            {
                std::printf("[dq8] DQ8_GFX_NO_WINDOW: presenting through the runtime\n");
            }
            else if (!sdlBackend->openWindow("DQ8Recomp", width, height, windowError))
            {
                std::fprintf(stderr,
                             "[dq8] could not open a window (%s); presenting through "
                             "the runtime instead\n",
                             windowError.c_str());
            }
            else
            {
                runtime.setExternalPresenter(&pumpSdlGpuPresenter, sdlBackend.get());
                menu = createMenu(runtime, *sdlBackend, std::move(settings), settingsPath, sound
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
                                  , savestatesEnabled, entryPoint, savestatePath, traceSlot
#endif
                                  );
            }
        }
    }
    auto *sdlWindowBackend = sdlBackend.get();
#endif

    if (!runtime.initialize("DQ8Recomp"))
    {
        std::fprintf(stderr, "[dq8] PS2Runtime::initialize() failed\n");
        return 1;
    }

    // The sound drivers from the disc run unmodified on an emulated IOP, and
    // the game's libsdr and Sound Kit reach them over SIF. Audio output starts
    // when sceSifLoadModule loads the first of them.
    ps2_native_iop::setModules(runtime, {"LIBSD.IRX", "SDRDRV.IRX", "MODHSYN.IRX", "MODMIDI.IRX",
                                         "MODMSIN.IRX", "SKSOUND.IRX", "SKHSYNTH.IRX", "SKMIDI.IRX",
                                         "SKMSIN.IRX", "PCMPLAY.IRX"});
    if (!sound)
        ps2_native_iop::setVolume(0.0f);

    // After initialize(), which is what creates GS local memory and hands it to
    // the default software backend. setRasterBackend flushes and carries local
    // memory across, so swapping here is safe.
    if (rasterBackend == "sdlgpu")
    {
#if defined(DQ8_HAS_SDLGPU)
        if (!sdlBackend)
        {
            std::fprintf(stderr,
                         "[dq8] --gs=sdlgpu: %s\n"
                         "[dq8] falling back to the software rasteriser\n",
                         backendError.c_str());
        }
        else
        {
            std::printf("[dq8] GS backend: sdlgpu (%s), video %s, internal scale %ux, %s\n",
                        sdlBackend->driverName().c_str(),
                        sdlBackend->videoDriverName().c_str(),
                        sdlBackend->resolutionScale(),
                        sdlBackend->hasWindow()
                            ? "presenting natively (raylib not initialised)"
                            : "presenting through the runtime");
            std::unique_ptr<GSRasterBackend> backend = std::move(sdlBackend);
            if (const char *trace = std::getenv("DQ8_GS_TRACE")) {
                const char *start = std::getenv("DQ8_GS_TRACE_START");
                const char *framesEnv = std::getenv("DQ8_GS_TRACE_FRAMES");
                const char *trigger = std::getenv("DQ8_GS_TRACE_TRIGGER");
                const uint32_t traceFrames = framesEnv
                    ? std::max<uint32_t>(1u, static_cast<uint32_t>(std::strtoul(framesEnv, nullptr, 10)))
                    : 4u;
                auto traceWrapper = std::make_unique<dq8::gfx::GsTraceBackend>(
                    std::move(backend), trace, start ? std::strtoul(start, nullptr, 10) : 7550u,
                    traceFrames, trigger ? trigger : "", false);
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
                *traceSlot = traceWrapper.get();
#endif
                backend = std::move(traceWrapper);
            }
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
            else {
                const std::string defaultTrace = (exeDir / "debug.gstrace").string();
                auto traceWrapper = std::make_unique<dq8::gfx::GsTraceBackend>(
                    std::move(backend), defaultTrace, 0u, 0u, "", true,
                    8.0, 512ull * 1024ull * 1024ull);
                *traceSlot = traceWrapper.get();
                backend = std::move(traceWrapper);
            }
#endif
            if (const char *worker = std::getenv("DQ8_GS_WORKER"); !worker || std::string(worker) != "0") {
                // 4 MiB of queued GS work. A deeper queue lets the GPU fall a
                // quarter second behind in heavy scenes, and the window then
                // shows a third of the frames. DQ8_GS_QUEUE_MB overrides it.
                backend = std::make_unique<GSThreadedBackend>(std::move(backend), [] {
                    const char *mib = std::getenv("DQ8_GS_QUEUE_MB");
                    const long value = mib ? std::atol(mib) : 0;
                    return static_cast<size_t>(value > 0 ? value : 4) * 1024u * 1024u;
                }());
                std::printf("[dq8] ordered GS worker enabled\n");
            }
            runtime.gs().setRasterBackend(dq8::diagnostics::wrapGsFanProbe(
                std::move(backend), runtime.memory().getRDRAM(), PS2_RAM_SIZE));
        }
#else
        std::fprintf(stderr,
                     "[dq8] --gs=sdlgpu: this build has no SDL GPU backend "
                     "(SDL3 was not found at configure time)\n");
        return 1;
#endif
    }
    else if (rasterBackend != "sw")
    {
        std::fprintf(stderr, "[dq8] --gs=%s: expected sw or sdlgpu\n", rasterBackend.c_str());
        return 1;
    }

    if (!runtime.loadELF(elfPath))
    {
        std::fprintf(stderr, "[dq8] PS2Runtime::loadELF(%s) failed\n", elfPath.c_str());
        return 1;
    }

    // Both of these must come after loadELF(): it calls
    // configureIoPathsFromElf(), which overwrites cdRoot with the ELF's own
    // directory. That default is already correct when the ELF is read straight
    // out of an extracted disc tree, so --cd-root only matters when it is not.
    if (!isoPath.empty() || !cdRoot.empty())
    {
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        if (!isoPath.empty())
        {
            paths.cdImage = isoPath;
        }
        if (!cdRoot.empty())
        {
            paths.cdRoot = cdRoot;
        }
        PS2Runtime::setIoPaths(paths);
        std::printf("[dq8] cd root = %s\n", paths.cdRoot.string().c_str());
        if (!paths.cdImage.empty())
        {
            std::printf("[dq8] cd image = %s\n", paths.cdImage.string().c_str());
        }
    }

    // Keep the runtime arena above the guest allocator's ceiling to prevent overlap.
    {
        // The guest reserves most available RAM, so keep this arena small.
        constexpr uint32_t kRuntimeArenaBytes = 0x00010000u;
        const uint32_t heapTop = runtime.guestHeapHardLimit();
        const uint32_t guestCeiling = heapTop - kRuntimeArenaBytes;
        runtime.setGuestHeapCeiling(guestCeiling);
        runtime.configureGuestHeap(guestCeiling, heapTop);
        std::printf("[dq8] guest heap ends 0x%08X, runtime arena 0x%08X-0x%08X\n",
                    guestCeiling, guestCeiling, heapTop);
    }

    // loadELF() just set cpu().pc to the raw ELF header entry (see above);
    // override it with crt0_start (or the caller's --entry) before the
    // scheduler starts executing.
    runtime.cpu().pc = entryPoint;

    if (!std::getenv("DQ8_DISABLE_FAST_SOFTFLOAT") && !dq8::installFastSoftFloat(runtime))
        std::fprintf(stderr, "[dq8] fast soft-float acceleration could not be installed\n");

    if (tracePrintf)
    {
        // Must come after loadELF(): it is what populates the function table
        // these addresses are replaced in.
        const bool redirected =
            runtime.replaceFunction(kDebugPrintfWrapper, &FUN_00119508_0x119508) &&
            runtime.replaceFunction(kBattleLogWrapper, &FUN_00119508_0x119508);
        if (redirected)
        {
            std::printf("[dq8] debug-printf tracing on: 0x%08X and 0x%08X -> 0x00119508\n",
                        kDebugPrintfWrapper, kBattleLogWrapper);
        }
        else
        {
            std::fprintf(stderr,
                         "[dq8] --trace-printf: replaceFunction failed; are 0x%08X/0x%08X "
                         "in the recompiled function table?\n",
                         kDebugPrintfWrapper, kBattleLogWrapper);
        }
    }

#if defined(DQ8_LINK_OVERLAYS)
    // Arena addresses must dispatch through the currently resident overlay.
    if (!dq8::overlay::install(runtime))
    {
        std::fprintf(stderr, "[dq8] overlay manager failed to install\n");
    }
#endif

    std::printf("[dq8] starting execution at 0x%08X\n", entryPoint);
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    if (savestatesEnabled)
    {
        runtime.eeScheduler().setSavestateSafeMode(true);
        std::printf("[dq8] debug savestates enabled (F5 save, F9 load): %s\n", savestatePath.string().c_str());
        if (loadStateOnStart)
        {
            runtime.eeScheduler().queueSavestateCheckpoint([&runtime, entryPoint, savestatePath]() {
                std::string error;
                if (!dq8::debug::loadDebugSavestate(runtime, entryPoint, savestatePath, error))
                {
                    std::fprintf(stderr, "[dq8] --load-state failed: %s\n", error.c_str());
                    return false;
                }
                std::printf("[dq8] loaded debug savestate: %s\n", savestatePath.string().c_str());
                return true;
            });
        }
    }
#endif
#if defined(DQ8_HAS_SDLGPU)
    // Both feed the window's menu, so they are installed only with one.
    const bool hasMenu = menu != nullptr;
    if (hasMenu && dq8::installScreenSizeProbe(runtime))
        sdlWindowBackend->setGameWidescreenQuery(&dq8::gameScreenSize);
#else
    const bool hasMenu = false;
#endif
    [[maybe_unused]] const bool renderCounterReady =
        dq8::diagnostics::configureRenderCadenceProbe(runtime, hasMenu);
#if defined(DQ8_HAS_SDLGPU)
    if (renderCounterReady && sdlWindowBackend && sdlWindowBackend->hasWindow())
        sdlWindowBackend->setCompletedRenderCounter([] {
            return dq8::diagnostics::RenderCadenceProbe::instance().publishedCompletedRoutines();
        });
#endif
    runtime.run();

#if defined(DQ8_HAS_SDLGPU)
    if (sdlWindowBackend)
        sdlWindowBackend->setOverlay(nullptr);
    menu.reset();
#endif
    std::printf("[dq8] PS2Runtime::run() returned\n");
    return 0;
}

#else // !DQ8_LINK_GENERATED

int main(int /*argc*/, char ** /*argv*/)
{
    std::printf("DQ8Recomp %s - runtime stub "
               "(configure with -DDQ8_LINK_GENERATED=ON to link the recompiled game)\n",
               DQ8_VERSION);
    return 0;
}

#endif
