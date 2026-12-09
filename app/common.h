#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iomanip>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace nt {
using Json = nlohmann::json;
using Bytes = std::vector<uint8_t>;
using Log = std::function<void(const std::string&)>;
namespace fs = std::filesystem;
inline void log(const std::string& message) { std::cout << message << std::endl; }
inline double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline double wall() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
inline void sleep(double seconds) {
    if (seconds > 0) std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}
inline std::string env(const char* name, std::string fallback = {}) {
    const char* value = std::getenv(name);
    return value && *value ? value : fallback;
}
inline fs::path home() { return env("HOME"); }
inline fs::path state_dir() { return home() / ".local/state/nice-touch"; }
inline fs::path runtime_dir() {
    return fs::path(env("XDG_RUNTIME_DIR", "/run/user/" + std::to_string(getuid()))) / "nice-touch";
}
inline fs::path checkout() { return fs::canonical("/proc/self/exe").parent_path().parent_path(); }
inline void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
inline void check(int result, const std::string& action) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), action);
}
class Fd {
    int value = -1;
public:
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value(other.release()) {}
    Fd& operator=(Fd&& other) noexcept { reset(other.release()); return *this; }
    int get() const { return value; }
    int release() { const int old = value; value = -1; return old; }
    void reset(int fd = -1) { if (value >= 0) close(value); value = fd; }
};
template<class T> T read(const Bytes& bytes, size_t offset = 0) {
    require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset, "short binary record");
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}
template<class T> void append(Bytes& bytes, T value) {
    size_t offset = bytes.size();
    bytes.resize(offset + sizeof(value));
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}
inline std::string hex(uint64_t value, int width = 0) {
    std::ostringstream out;
    out << std::hex << std::setw(width) << std::setfill('0') << value;
    return out.str();
}
inline Bytes unhex(std::string_view value) {
    require(value.size() % 2 == 0, "invalid hex byte count");
    Bytes bytes;
    for (size_t i = 0; i < value.size(); i += 2) {
        const std::string byte(value.substr(i, 2));
        require(byte.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos, "invalid hex byte");
        bytes.push_back(std::stoul(byte, nullptr, 16));
    }
    return bytes;
}
inline std::string hex(const Bytes& bytes) {
    std::string result;
    for (auto byte : bytes) result += hex(byte, 2);
    return result;
}
inline std::string contents(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), {}};
}
inline Json read_json(const fs::path& path) { return Json::parse(contents(path)); }
inline void write_all(int fd, std::string_view data, bool socket = false) {
    while (!data.empty()) {
        const auto count = socket ? send(fd, data.data(), data.size(), MSG_NOSIGNAL) : write(fd, data.data(), data.size());
        if (count < 0 && errno == EINTR) continue;
        check(static_cast<int>(count), "write");
        require(count > 0, "write closed");
        data.remove_prefix(count);
    }
}
inline void atomic_write(const fs::path& path, std::string_view data, mode_t mode = 0600) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::string temporary = path.string() + ".XXXXXX";
    Fd fd(mkstemp(temporary.data()));
    check(fd.get(), "create " + path.string());
    try {
        check(fchmod(fd.get(), mode), "chmod " + temporary);
        write_all(fd.get(), data);
        check(rename(temporary.c_str(), path.c_str()), "replace " + path.string());
    } catch (...) {
        unlink(temporary.c_str());
        throw;
    }
}
inline void write_json(const fs::path& path, const Json& value) { atomic_write(path, value.dump(2) + "\n"); }
inline sockaddr_un unix_address(const fs::path& path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto name = path.string();
    require(name.size() < sizeof(address.sun_path), "socket path too long");
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    return address;
}
inline void timeout(int fd, double seconds) {
    const timeval time{static_cast<long>(seconds), static_cast<int>((seconds - std::floor(seconds)) * 1e6)};
    check(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &time, sizeof(time)), "set receive timeout");
    check(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &time, sizeof(time)), "set send timeout");
}
inline std::string read_record(int fd, char delimiter, size_t limit = 65536) {
    std::string data;
    char buffer[4096];
    while (data.size() < limit) {
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        check(static_cast<int>(count), "read");
        require(count > 0, "connection closed");
        const auto end = std::find(buffer, buffer + count, delimiter);
        data.append(buffer, end);
        if (end != buffer + count) {
            require(data.size() <= limit, "record too large");
            return data;
        }
    }
    throw std::runtime_error("record too large");
}
inline Json request(const Json& command) {
    Fd socket_fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    check(socket_fd.get(), "control socket");
    timeout(socket_fd.get(), 1);
    const auto address = unix_address(runtime_dir() / "control.sock");
    check(connect(socket_fd.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)), "connect to Nice Touch");
    write_all(socket_fd.get(), command.dump() + "\n", true);
    return Json::parse(read_record(socket_fd.get(), '\n'));
}
template<class T> std::optional<T> optional(const Json& object, const char* key) {
    auto it = object.find(key);
    if (it == object.end() || it->is_null()) return {};
    return it->get<T>();
}
template<class T> Json nullable(const std::optional<T>& value) { return value ? Json(*value) : Json(); }
inline bool truth(const Json& object, const char* key) {
    auto it = object.find(key);
    if (it == object.end() || it->is_null()) return false;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0;
    return !it->empty() && (!it->is_string() || !it->get_ref<const std::string&>().empty());
}
}  // namespace nt
