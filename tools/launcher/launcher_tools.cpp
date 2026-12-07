#include "launcher_tools.h"

#include "launcher_iso.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace dq8::launcher {
namespace {
std::string home() {
    if (const char *value = SDL_getenv("HOME"))
        return value;
    if (const char *value = SDL_getenv("USERPROFILE"))
        return value;
    return {};
}

std::string versionText(const std::vector<int> &version) {
    std::string text;
    for (size_t i = 0; i < version.size(); ++i)
        text += (i ? "." : "") + std::to_string(version[i]);
    return text;
}

ToolCheck probe(const char *name, const char *purpose, const std::vector<std::string> &args,
                const ChildEnvironment &environment, std::initializer_list<int> minimum = {}) {
    ToolCheck check{name, purpose};
    const std::string output = probeOutput(args, environment);
    if (output.empty())
        return check;
    check.found = true;
    const std::vector<int> version = parseVersion(output);
    check.version = version.empty() ? output : versionText(version);
    if (minimum.size() != 0u && !versionAtLeast(version, minimum)) {
        std::string needed;
        for (const int part : minimum)
            needed += (needed.empty() ? "" : ".") + std::to_string(part);
        check.problem = "Version " + needed + " or newer is needed.";
    }
    return check;
}

#if defined(__linux__)
// ID and ID_LIKE from /etc/os-release, which name the package manager.
std::string distribution() {
    std::ifstream file("/etc/os-release");
    std::string line, id, like;
    while (std::getline(file, line)) {
        const auto take = [&](const char *key, std::string &out) {
            const std::string prefix = std::string(key) + "=";
            if (line.rfind(prefix, 0) == 0u) {
                out = line.substr(prefix.size());
                out.erase(std::remove(out.begin(), out.end(), '"'), out.end());
            }
        };
        take("ID", id);
        take("ID_LIKE", like);
    }
    return id + " " + like;
}
#endif
} // namespace

std::vector<int> parseVersion(const std::string &text) {
    std::vector<int> version;
    size_t i = 0;
    while (i < text.size() && !std::isdigit(static_cast<unsigned char>(text[i])))
        ++i;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
        int part = 0;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])))
            part = part * 10 + (text[i++] - '0');
        version.push_back(part);
        if (i + 1u < text.size() && text[i] == '.' && std::isdigit(static_cast<unsigned char>(text[i + 1u])))
            ++i;
        else
            break;
    }
    return version;
}

bool versionAtLeast(const std::vector<int> &version, std::initializer_list<int> minimum) {
    size_t i = 0;
    for (const int wanted : minimum) {
        const int have = i < version.size() ? version[i] : 0;
        if (have != wanted)
            return have > wanted;
        ++i;
    }
    return true;
}

bool ToolReport::ready() const {
    return std::all_of(tools.begin(), tools.end(), [](const ToolCheck &tool) { return tool.optional || tool.usable(); });
}

std::vector<std::string> extraToolDirs() {
    const std::string user = home();
    std::vector<std::string> dirs;
#if defined(__APPLE__)
    dirs = {"/opt/homebrew/bin", "/opt/homebrew/sbin", "/usr/local/bin"};
#elif defined(_WIN32)
    dirs = {"C:\\Program Files\\CMake\\bin"};
    if (const char *local = SDL_getenv("LOCALAPPDATA"))
        dirs.push_back(std::string(local) + "\\Microsoft\\WinGet\\Links");
#else
    dirs = {"/usr/local/bin"};
#endif
    if (!user.empty())
        dirs.push_back(pathUtf8(utf8Path(user) / ".local" / "bin"));
    return dirs;
}

namespace {
#if defined(_WIN32)
std::string vswherePath() {
    const char *programFiles = SDL_getenv("ProgramFiles(x86)");
    return std::string(programFiles && *programFiles ? programFiles : "C:\\Program Files (x86)") +
           "\\Microsoft Visual Studio\\Installer\\vswhere.exe";
}

// Runs vcvars64.bat to check whether Visual Studio actually locates a Windows SDK.
ToolCheck checkWindowsSdk(const ChildEnvironment &environment, const std::string &install) {
    ToolCheck sdk{"Windows SDK", "Windows headers and libraries"};
    if (install.empty())
        return sdk;
    std::error_code ec;
    const std::filesystem::path script =
        std::filesystem::temp_directory_path(ec) / ("dq8-launcher-sdk-" + std::to_string(SDL_GetTicksNS()) + ".bat");
    if (ec)
        return sdk;
    {
        std::ofstream bat(script, std::ios::binary | std::ios::trunc);
        // An inherited developer prompt must not mask a missing Windows SDK.
        bat << "@echo off\r\n"
               "set \"WindowsSdkDir=\"\r\n"
               "set \"WindowsSDKVersion=\"\r\n"
               "call \"%DQ8_LAUNCHER_VCVARS%\" >nul 2>&1 || exit /b 1\r\n"
               "if not defined WindowsSdkDir exit /b 2\r\n"
               "if defined WindowsSDKVersion echo(%WindowsSDKVersion%\r\n"
               "echo found\r\n"
               "exit /b 0\r\n";
    }
    ChildEnvironment probeEnv = environment;
    probeEnv.set.emplace_back("DQ8_LAUNCHER_VCVARS", install + "\\VC\\Auxiliary\\Build\\vcvars64.bat");
    const std::string output = probeOutput({"cmd.exe", "/d", "/c", pathUtf8(script)}, probeEnv);
    std::filesystem::remove(script, ec);
    sdk.version = parseWindowsSdkVersion(output);
    sdk.found = !sdk.version.empty();
    return sdk;
}
#endif

// What no release can carry: Apple's SDK, Microsoft's, a distribution's.
ToolCheck checkCompiler(const ChildEnvironment &environment) {
#if defined(_WIN32)
    ToolCheck compiler{"Visual Studio C++", "Compiles the game"};
    const std::string found = probeOutput({vswherePath(), "-latest", "-products", "*", "-requires",
                                           "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                                           "installationVersion"},
                                          environment);
    compiler.found = !found.empty();
    compiler.version = found;
    return compiler;
#else
#if defined(__APPLE__)
    // Without the Command Line Tools, running c++ itself pops Apple's installer.
    if (probeOutput({"xcode-select", "-p"}, environment).empty())
        return ToolCheck{"C++ compiler", "Compiles the game"};
#endif
    return probe("C++ compiler", "Compiles the game", {"c++", "--version"}, environment);
#endif
}

#if defined(__linux__)
ToolCheck checkWindowHeaders() {
    ToolCheck check{"Window headers", "X11 and OpenGL, for the game's window"};
    std::string missing;
    for (const std::string &header : missingWindowHeaders("/usr/include"))
        missing += (missing.empty() ? "" : ", ") + header;
    check.found = missing.empty();
    check.version = missing.empty() ? "found" : "";
    // As the problem, which Tools wraps: SteamOS can lack every one of them.
    if (!missing.empty())
        check.problem = "Missing " + missing;
    return check;
}

// Runs a distribution's package command with its password prompt, when it has one.
std::optional<InstallAction> packageAction(const LinuxInstall &install, const ChildEnvironment &environment) {
    if (install.command.empty() || probeOutput({"pkexec", "--version"}, environment).empty())
        return std::nullopt;
    return InstallAction{"Install for me", install.explanation, {"pkexec", "sh", "-c", install.command}};
}
#endif

const char *includedPurpose(const std::string &name) {
    if (name == "Python")
        return "Translates the game code";
    if (name == "CMake")
        return "Configures the build";
    if (name == "Ninja")
        return "Runs the build";
    if (name == "pkgconf")
        return "Finds SDL3 and FFmpeg";
    if (name == "SDL3")
        return "Window, graphics, sound and controllers";
    if (name == "FFmpeg")
        return "Plays the movies";
    return "";
}
} // namespace

std::vector<std::string> missingWindowHeaders(const std::filesystem::path &include) {
    // The game's window comes from raylib, whose GLFW builds against these:
    // every header its X11 code includes, and one from each package those
    // need in turn (libxrender, libxfixes), in the order of linuxInstall's
    // packages. A distribution that ships its packages without their headers
    // gets them back one package at a time.
    std::vector<std::string> missing;
    for (const char *header :
         {"X11/X.h", "X11/Xmd.h", "X11/keysym.h", "X11/extensions/XKB.h", "X11/Xlib.h", "X11/Xatom.h",
          "X11/Xresource.h", "X11/cursorfont.h", "X11/XKBlib.h", "X11/extensions/shape.h",
          "X11/extensions/Xrender.h", "X11/extensions/Xfixes.h", "X11/extensions/Xrandr.h",
          "X11/extensions/Xinerama.h", "X11/Xcursor/Xcursor.h", "X11/extensions/XInput2.h", "GL/gl.h"}) {
        std::error_code ec;
        if (!std::filesystem::exists(include / header, ec))
            missing.emplace_back(header);
    }
    return missing;
}

LinuxInstall linuxInstall(const std::string &distribution, bool payload) {
    const auto is = [&](const char *name) { return distribution.find(name) != std::string::npos; };
    LinuxInstall install;
    install.instructions = "Your distribution's packages provide them.";
    install.explanation = "Your system asks for your password, then installs them.";
    // The packages of missingWindowHeaders' headers, in its order.
    const std::string arch = " xorgproto libx11 libxext libxrender libxfixes libxrandr libxinerama libxcursor libxi "
                             "libglvnd";
    if (is("steamos")) {
        // An Arch whose packages are installed without their headers, on a
        // read-only system: --needed would skip every one of them.
        install.command = "steamos-devmode enable --no-prompt && pacman -S --noconfirm gcc glibc linux-api-headers" +
                          arch + (payload ? "" : " cmake ninja python pkgconf sdl3 ffmpeg alsa-lib");
        install.instructions = "SteamOS comes without a compiler or its libraries' headers, and keeps its system "
                               "files read-only. Its developer mode unlocks them. A SteamOS update undoes all of "
                               "this, and they need installing again.";
        install.explanation = "SteamOS asks for your password (set one with passwd in Konsole if you never did), "
                              "turns on its developer mode, then installs them.";
    } else if (is("debian") || is("ubuntu")) {
        install.command = std::string("apt-get update && apt-get install -y ") +
                          (payload ? "g++" : "cmake ninja-build python3 g++ pkg-config libsdl3-dev libavcodec-dev "
                                             "libavformat-dev libavutil-dev libswresample-dev libswscale-dev "
                                             "libasound2-dev") +
                          " x11proto-dev libx11-dev libxext-dev libxrender-dev libxfixes-dev libxrandr-dev "
                          "libxinerama-dev libxcursor-dev libxi-dev libgl-dev";
    } else if (is("fedora") || is("rhel")) {
        install.command = std::string("dnf install -y ") +
                          (payload ? "gcc-c++" : "cmake ninja-build python3 gcc-c++ pkgconf SDL3-devel "
                                                 "ffmpeg-free-devel alsa-lib-devel") +
                          " xorg-x11-proto-devel libX11-devel libXext-devel libXrender-devel libXfixes-devel "
                          "libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel mesa-libGL-devel";
    } else if (is("arch")) {
        install.command = std::string("pacman -S --needed --noconfirm ") +
                          (payload ? "gcc" : "cmake ninja python gcc pkgconf sdl3 ffmpeg alsa-lib") + " mesa" + arch;
    } else {
        install.instructions = "Install the tools above with your distribution's package manager, then check again.";
    }
    return install;
}

ToolCheck includedTool(const std::string &name, const std::string &version) {
    ToolCheck tool{name, includedPurpose(name)};
    tool.found = true;
    tool.included = true;
    tool.version = version;
    return tool;
}

InstallAction commandLineToolsInstall() {
    return InstallAction{"Install the Command Line Tools",
                         "Apple's installer opens; accept it, and it downloads them in a few minutes.",
                         {"xcode-select", "--install"}, true};
}

std::string parseWindowsSdkVersion(const std::string &output) {
    const char *whitespace = " \t\r\n";
    const size_t first = output.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return {};
    size_t last = output.find_last_not_of(whitespace);
    std::string version = output.substr(first, last - first + 1u);
    while (!version.empty() && (version.back() == '\\' || version.back() == '/'))
        version.pop_back();
    last = version.find_last_not_of(whitespace);
    if (last == std::string::npos)
        return {};
    version.resize(last + 1u);
    return version;
}

WindowsInstall windowsInstall(bool compilerMissing, bool sdkMissing, bool payload) {
    WindowsInstall install;
    if (compilerMissing) {
        if (payload) {
            install.command = "winget install --id Microsoft.VisualStudio.2022.BuildTools -e --override "
                              "\"--passive --wait --add Microsoft.VisualStudio.Workload.VCTools "
                              "--includeRecommended\"";
            install.instructions = "The compiler and Windows SDK come with Microsoft's Visual Studio Build Tools.";
        } else {
            install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12 "
                              "Microsoft.VisualStudio.2022.BuildTools";
            install.instructions = "Paste this into a terminal. In the Visual Studio installer that follows, pick "
                                   "\"Desktop development with C++\" (with a Windows 10 or 11 SDK). SDL3 and FFmpeg "
                                   "come from vcpkg; see the wiki's Building page.";
        }
        install.action = InstallAction{
            "Install the Build Tools",
            "Windows asks for permission, then downloads several gigabytes. Pressing it accepts Microsoft's "
            "license terms for the Build Tools.",
            {"winget", "install", "--id", "Microsoft.VisualStudio.2022.BuildTools", "-e",
             "--accept-package-agreements", "--accept-source-agreements", "--override",
             "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"}};
    } else if (sdkMissing) {
        if (payload) {
            install.command = "winget install --id Microsoft.WindowsSDK.10.0.22621 -e";
            install.instructions = "Visual Studio has no Windows SDK. Install it here, or add a Windows 10 or 11 SDK "
                                   "in the Visual Studio Installer (Modify, then Individual components).";
        } else {
            install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12 "
                              "Microsoft.WindowsSDK.10.0.22621";
            install.instructions = "Visual Studio has no Windows SDK. Install it here, or add a Windows 10 or 11 SDK "
                                   "in the Visual Studio Installer. SDL3 and FFmpeg come from vcpkg; see the wiki's "
                                   "Building page.";
        }
        install.action = InstallAction{
            "Install the Windows SDK",
            "Windows asks for permission, then downloads the Windows SDK. Pressing it accepts Microsoft's "
            "license terms for the Windows SDK.",
            {"winget", "install", "--id", "Microsoft.WindowsSDK.10.0.22621", "-e", "--accept-package-agreements",
             "--accept-source-agreements"}};
    } else {
        install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12";
        install.instructions = "Paste this into a terminal. SDL3 and FFmpeg come from vcpkg; see the wiki's "
                               "Building page.";
    }
    return install;
}

#if defined(_WIN32)
std::string visualStudioInstallPath(const ChildEnvironment &environment) {
    return probeOutput({vswherePath(), "-latest", "-products", "*", "-requires",
                        "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"},
                       environment);
}
#endif

ToolReport checkTools(const ChildEnvironment &environment, const Payload *payload) {
    ToolReport report;
    report.tools.push_back(checkCompiler(environment));
#if defined(_WIN32)
    report.tools.push_back(checkWindowsSdk(
        environment, report.tools.front().usable() ? visualStudioInstallPath(environment) : std::string()));
#elif defined(__linux__)
    report.tools.push_back(checkWindowHeaders());
#endif
    if (payload) {
        for (const auto &[name, version] : payload->versions)
            report.tools.push_back(includedTool(name, version));
    } else {
        report.tools.push_back(probe("CMake", "Configures the build", {"cmake", "--version"}, environment, {3, 24}));
        report.tools.push_back(probe("Ninja", "Runs the build", {"ninja", "--version"}, environment));
#if defined(_WIN32)
        ToolCheck python =
            probe("Python", "Translates the game code", {"py", "-3", "--version"}, environment, {3, 10});
        if (!python.found)
            python = probe("Python", "Translates the game code", {"python", "--version"}, environment, {3, 10});
        report.tools.push_back(python);
#else
        report.tools.push_back(
            probe("Python", "Translates the game code", {"python3", "--version"}, environment, {3, 10}));
        report.tools.push_back(
            probe("pkg-config", "Finds SDL3 and FFmpeg", {"pkg-config", "--version"}, environment));
        report.tools.push_back(probe("SDL3", "Window, graphics, sound and controllers",
                                     {"pkg-config", "--modversion", "sdl3"}, environment, {3, 2}));
        report.tools.push_back(probe("FFmpeg", "Plays the movies; without it they show garbage",
                                     {"pkg-config", "--modversion", "libavcodec"}, environment));
        report.tools.back().optional = true;
#endif
#if defined(__APPLE__)
        // Homebrew's LLVM stays off the build's PATH, where its clang++ would
        // replace Apple's; CMake finds llvm-ar there by itself, and without it
        // splits the archive.
        ChildEnvironment llvm = environment;
        llvm.extraPath.insert(llvm.extraPath.end(), {"/opt/homebrew/opt/llvm/bin", "/usr/local/opt/llvm/bin"});
        report.tools.push_back(probe("LLVM", "Archives the compiled game faster", {"llvm-ar", "--version"}, llvm));
        report.tools.back().optional = true;
#endif
    }

    if (report.ready())
        return report;
    [[maybe_unused]] const bool compilerMissing = !report.tools.front().usable();
#if defined(__APPLE__)
    if (compilerMissing) {
        report.installCommand = "xcode-select --install";
        report.instructions = "The compiler comes with Apple's Command Line Tools.";
        report.install = commandLineToolsInstall();
    } else if (probeOutput({"brew", "--version"}, environment).empty()) {
        report.instructions = "Install Homebrew from brew.sh, then come back and check again.";
    } else {
        report.installCommand = "brew install cmake ninja pkgconf sdl3 ffmpeg llvm python";
        report.instructions = "Homebrew can install the rest.";
        report.install = InstallAction{"Install with Homebrew", "Homebrew installs them; it takes a while.",
                                       {"brew", "install", "cmake", "ninja", "pkgconf", "sdl3", "ffmpeg", "llvm",
                                        "python"}};
    }
#elif defined(_WIN32)
    const bool sdkMissing = report.tools.size() > 1u && !report.tools[1].usable();
    const WindowsInstall install = windowsInstall(compilerMissing, sdkMissing, payload != nullptr);
    report.installCommand = install.command;
    report.instructions = install.instructions;
    report.install = install.action;
#else
    const LinuxInstall install = linuxInstall(distribution(), payload != nullptr);
    report.installCommand = install.command.empty() ? std::string() : "sudo sh -c '" + install.command + "'";
    report.instructions = install.instructions;
    report.install = packageAction(install, environment);
#endif
    return report;
}

} // namespace dq8::launcher
