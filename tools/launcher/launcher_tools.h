// What building the game needs on this machine, found or not, with what to
// install when it is missing.
#pragma once

#include "launcher_payload.h"
#include "launcher_process.h"

#include <optional>
#include <string>
#include <vector>

namespace dq8::launcher {

struct ToolCheck {
    std::string name;    // "CMake"
    std::string purpose; // "Configures the build"
    bool found = false;
    std::string version; // "3.31.6", or what was found instead
    std::string problem; // why it does not do, when found but unsuitable
    bool optional = false;
    bool included = false; // ships with the launcher
    bool usable() const { return found && problem.empty(); }
};

// What "Install for me" runs: the system's own installer for what is missing.
struct InstallAction {
    std::string label;       // the button
    std::string explanation; // what happens once it is pressed
    std::vector<std::string> command;
    // macOS: the command only opens Apple's installer, which then works alone.
    bool installerRunsOnItsOwn = false;
};

struct ToolReport {
    std::vector<ToolCheck> tools;
    // One command that installs everything missing, for this platform; empty
    // when there is none to give (then `instructions` says what to do).
    std::string installCommand;
    std::string instructions;
    std::optional<InstallAction> install;
    bool ready() const;
};

// The directories searched besides PATH: where Homebrew, the CMake and Python
// installers, and user-local installs put tools.
std::vector<std::string> extraToolDirs();

// A tool the payload carries, as the Tools page lists it.
ToolCheck includedTool(const std::string &name, const std::string &version);
// macOS: Apple's installer for the Command Line Tools, which bring the compiler.
InstallAction commandLineToolsInstall();

// Runs the version probes; takes a second or two. With a payload, only what
// it cannot carry is looked for: the compiler, and on Windows the Windows
// SDK or on Linux the window headers.
ToolReport checkTools(const ChildEnvironment &environment, const Payload *payload = nullptr);

// Windows: cleans the WindowsSDKVersion line vcvars64.bat prints (which ends
// with a backslash); empty when no SDK was found.
std::string parseWindowsSdkVersion(const std::string &output);
// Windows: what installs the missing compiler and/or Windows SDK.
struct WindowsInstall {
    std::string command;
    std::string instructions;
    std::optional<InstallAction> action;
};
WindowsInstall windowsInstall(bool compilerMissing, bool sdkMissing, bool payload);
#if defined(_WIN32)
// Visual Studio's installation folder for the latest C++ toolset, or empty.
std::string visualStudioInstallPath(const ChildEnvironment &environment);
#endif

// Linux: the headers the game's window builds against that `include`,
// /usr/include on a player's system, does not have.
std::vector<std::string> missingWindowHeaders(const std::filesystem::path &include);
// Linux: what installs the compiler and those headers, by /etc/os-release's ID
// and ID_LIKE; with no payload, the other tools as well.
struct LinuxInstall {
    std::string command;      // run as root; empty for a distribution not known
    std::string instructions; // shown above it
    std::string explanation;  // what "Install for me" does
};
LinuxInstall linuxInstall(const std::string &distribution, bool payload);

// "cmake version 3.31.6" -> {3, 31, 6}; missing parts are 0.
std::vector<int> parseVersion(const std::string &text);
bool versionAtLeast(const std::vector<int> &version, std::initializer_list<int> minimum);

} // namespace dq8::launcher
