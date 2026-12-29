#pragma once
#include <fstream>
#include <string>
#include <unistd.h>
#include <fcntl.h>
namespace nt::steamlink {
constexpr auto choice = "/var/lib/nice-touch-link/choice";
constexpr auto state = "/run/nice-touch-link/state";
inline std::string read(const char* path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}
inline bool installed() { return access(choice, W_OK) == 0; }
inline bool enabled() { return read(choice) == "on"; }
inline bool select(bool on) {
    int fd = open(choice, O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    int len = on ? 3 : 4;
    bool ok = write(fd, on ? "on\n" : "off\n", len) == len;
    return close(fd) == 0 && ok;
}
inline std::string message() {
    if (!installed()) return "Optional patcher not installed";
    auto s = read(state);
    if (s == "unsupported" && enabled()) return "Unsupported Steam Link build. Patch inactive.";
    if (s == "error") return "Patch failed. Check nice-touch-link.service.";
    if (s != (enabled() ? "on" : "off")) return "Waiting for patcher…";
    return enabled() ? "Touch Plus input enabled. Restart Frame SteamVR after changes."
                     : "Patch disabled. Restart Frame SteamVR after changes.";
}
}
