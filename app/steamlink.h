#pragma once

#include <nlohmann/json.hpp>
#include "../steamlink/sha256.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace nt::steamlink {

namespace fs = std::filesystem;

enum class SteamState { not_running, ready, needs_restart };

inline fs::path home_dir() {
    const char* home = std::getenv("HOME");
    return home && *home ? fs::path(home) : fs::path();
}

inline fs::path default_steamvr_root() {
    const char* override_root = std::getenv("NT_STEAMVR_ROOT");
    return override_root && *override_root ? fs::path(override_root) : fs::path("/opt/steamvr");
}

inline fs::path choice_path() { return home_dir() / ".local/state/nice-touch/steam-link-patch"; }
inline fs::path stage_root() { return home_dir() / ".local/state/nice-touch/steamlink"; }
inline fs::path stage_resources_dir() { return stage_root() / "resources"; }
inline fs::path dropin_dir() { return home_dir() / ".config/systemd/user/steam.service.d"; }
inline fs::path dropin_path() { return dropin_dir() / "nice-touch-link.conf"; }

inline std::string read_line(const fs::path& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}

inline bool read_file_bytes(const fs::path& path, std::string& out, size_t max_bytes = 8u * 1024u * 1024u) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    const auto sz = fs::file_size(path, ec);
    if (ec || sz > max_bytes) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && !in.read(out.data(), static_cast<std::streamsize>(sz))) return false;
    return true;
}

inline bool write_file_atomic(const fs::path& path, std::string_view data, mode_t mode = 0644) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::string tmp = path.string() + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    bool ok = (fchmod(fd, mode) == 0);
    size_t pos = 0;
    while (ok && pos < data.size()) {
        ssize_t n = write(fd, data.data() + pos, data.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        pos += static_cast<size_t>(n);
    }
    if (close(fd) != 0) ok = false;
    if (ok && rename(tmp.c_str(), path.c_str()) != 0) ok = false;
    if (!ok) unlink(tmp.c_str());
    return ok;
}

inline fs::path preload_library() {
    std::error_code ec;
    if (const char* override_lib = std::getenv("NT_STEAMLINK_PRELOAD"); override_lib && *override_lib) {
        fs::path p(override_lib);
        if (fs::is_regular_file(p, ec)) return fs::canonical(p, ec);
    }
#ifdef __linux__
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        fs::path sibling = fs::path(exe).parent_path() / "libnice_touch_link.so";
        if (fs::is_regular_file(sibling, ec)) return fs::canonical(sibling, ec);
    }
#endif
    const auto home = home_dir();
    if (!home.empty()) {
        for (const auto& candidate : {
                 home / ".local/share/nice-touch/build/libnice_touch_link.so",
                 home / "nice-touch/build/libnice_touch_link.so",
             }) {
            if (fs::is_regular_file(candidate, ec)) return fs::canonical(candidate, ec);
        }
    }
    return {};
}

inline bool installed() { return !preload_library().empty(); }
inline bool enabled() { return read_line(choice_path()) == "on"; }

struct DuplicateKeyChecker : nlohmann::json::json_sax_t {
    std::vector<std::set<std::string>> stack;
    bool ok = true;
    bool null() override { return true; }
    bool boolean(bool) override { return true; }
    bool number_integer(number_integer_t) override { return true; }
    bool number_unsigned(number_unsigned_t) override { return true; }
    bool number_float(number_float_t, const string_t&) override { return true; }
    bool string(string_t&) override { return true; }
    bool binary(binary_t&) override { return true; }
    bool start_object(std::size_t) override { stack.emplace_back(); return true; }
    bool key(string_t& val) override {
        if (!stack.empty() && !stack.back().insert(val).second) { ok = false; return false; }
        return true;
    }
    bool end_object() override { if (!stack.empty()) stack.pop_back(); return true; }
    bool start_array(std::size_t) override { return true; }
    bool end_array() override { return true; }
    bool parse_error(std::size_t, const std::string&, const nlohmann::json::exception&) override {
        ok = false;
        return false;
    }
};

inline bool parse_unique_json(const std::string& raw, nlohmann::json& out, std::string* error = nullptr) {
    DuplicateKeyChecker checker;
    if (!nlohmann::json::sax_parse(raw, &checker) || !checker.ok) {
        if (error) *error = "Duplicate or invalid JSON key";
        return false;
    }
    try {
        out = nlohmann::json::parse(raw);
        return true;
    } catch (const std::exception&) {
        if (error) *error = "Invalid JSON";
        return false;
    }
}

struct ClientCheck {
    bool ok = false;
    bool exact = false;
    std::string error;
};

inline ClientCheck check_client_bytes(const uint8_t* data, size_t len) {
    ClientCheck res;
    if (len != NT_VRLINK_SIZE) {
        res.error = "Different ELF layout";
        return res;
    }
    char raw_hex[65];
    char fp_hex[65];
    nt_sha256_bytes_hex(data, len, raw_hex);
    if (!nt_vrlink_fingerprint_hex(data, len, fp_hex)) {
        res.error = "Different ELF layout";
        return res;
    }
    res.exact = (std::strcmp(raw_hex, NT_VRLINK_BASE_SHA256) == 0);
    if (!res.exact && std::strcmp(fp_hex, NT_VRLINK_UNPATCHED_FP) != 0) {
        res.error = "Incompatible Steam Link code or layout";
        return res;
    }
    res.ok = true;
    return res;
}

inline ClientCheck check_client_file(const fs::path& client_path) {
    std::string bytes;
    if (!read_file_bytes(client_path, bytes, NT_VRLINK_SIZE + 1u)) {
        return {false, false, "Steam Link client missing or different size"};
    }
    return check_client_bytes(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

inline bool build_manifest(const std::string& raw_manifest, const std::string& raw_bindings,
                           nlohmann::json& out_manifest, std::string* error = nullptr,
                           const char* expected_bindings_hash = NT_VRLINK_BINDINGS_COMPACT_SHA256) {
    nlohmann::json manifest;
    nlohmann::json bindings;
    if (!parse_unique_json(raw_manifest, manifest, error) ||
        !parse_unique_json(raw_bindings, bindings, error)) {
        return false;
    }
    if (expected_bindings_hash) {
        const std::string canonical = bindings.dump();
        char hex[65];
        nt_sha256_bytes_hex(canonical.data(), canonical.size(), hex);
        if (std::strcmp(hex, expected_bindings_hash) != 0) {
            if (error) *error = "Unrecognized Oculus Touch legacy bindings";
            return false;
        }
    }
    if (!manifest.is_object() ||
        !manifest.contains("legacy_binding_manifest") ||
        !manifest["legacy_binding_manifest"].is_boolean() ||
        !manifest["legacy_binding_manifest"].get<bool>() ||
        !manifest.contains("default_bindings") ||
        !manifest["default_bindings"].is_array()) {
        if (error) *error = "Unknown manifest format";
        return false;
    }
    auto& entries = manifest["default_bindings"];
    std::set<std::string> seen;
    bool has_frame = false;
    for (const auto& entry : entries) {
        if (!entry.is_object() ||
            !entry.contains("controller_type") || !entry["controller_type"].is_string() ||
            !entry.contains("binding_url") || !entry["binding_url"].is_string()) {
            if (error) *error = "Unexpected manifest entry";
            return false;
        }
        const auto ctype = entry["controller_type"].get<std::string>();
        const auto url = entry["binding_url"].get<std::string>();
        if (!seen.insert(ctype).second || ctype == "oculus_touch") {
            if (error) *error = "Changed controller mapping or built-in Touch binding";
            return false;
        }
        if (ctype == "frame_controller" && url == "vrlink_legacy_bindings_frame_controller.json")
            has_frame = true;
    }
    if (!has_frame) {
        if (error) *error = "Changed frame_controller mapping";
        return false;
    }
    entries.push_back({{"controller_type", "oculus_touch"}, {"binding_url", "legacy_bindings_touch.json"}});
    out_manifest = std::move(manifest);
    return true;
}

inline bool stage_resources(const fs::path& root = default_steamvr_root(), std::string* error = nullptr) {
    const fs::path client = root / "tools/vrlink/bin/linuxarm64/vrlink";
    const fs::path res = root / "tools/vrlink/resources";
    const fs::path bind = root / "drivers/oculus/resources/input/legacy_bindings_touch.json";
    const fs::path manifest_file = res / "legacy_manifest.json";

    const auto check = check_client_file(client);
    if (!check.ok) {
        if (error) *error = check.error;
        return false;
    }
    std::error_code ec;
    if (fs::exists(res / "legacy_bindings_touch.json", ec)) {
        if (error) *error = "Existing Touch resource";
        return false;
    }
    std::string raw_manifest;
    std::string raw_bindings;
    if (!read_file_bytes(manifest_file, raw_manifest) || !read_file_bytes(bind, raw_bindings)) {
        if (error) *error = "Steam Link resource files missing";
        return false;
    }
    nlohmann::json patched_manifest;
    if (!build_manifest(raw_manifest, raw_bindings, patched_manifest, error)) return false;

    char manifest_hash[65];
    char bindings_hash[65];
    nt_sha256_bytes_hex(raw_manifest.data(), raw_manifest.size(), manifest_hash);
    nt_sha256_bytes_hex(raw_bindings.data(), raw_bindings.size(), bindings_hash);
    const std::string stamp = std::string(manifest_hash) + " " + bindings_hash + "\n";

    const fs::path dest = stage_resources_dir();
    std::string existing_stamp;
    if (fs::is_regular_file(dest / "legacy_manifest.json", ec) &&
        fs::is_regular_file(dest / "legacy_bindings_touch.json", ec) &&
        read_file_bytes(dest / ".stamp", existing_stamp, 256) &&
        existing_stamp == stamp) {
        return true;
    }

    fs::create_directories(stage_root(), ec);
    if (ec) {
        if (error) *error = "Cannot create staging directory";
        return false;
    }
    std::string tmp_str = (stage_root() / ".resources.XXXXXX").string();
    char* created = mkdtemp(tmp_str.data());
    if (!created) {
        if (error) *error = "Cannot create temporary staging directory";
        return false;
    }
    const fs::path tmp(created);
    try {
        for (const auto& entry : fs::directory_iterator(res)) {
            if (!entry.is_regular_file()) continue;
            const auto name = entry.path().filename();
            if (name == "legacy_manifest.json") continue;
            fs::copy_file(entry.path(), tmp / name, fs::copy_options::overwrite_existing);
        }
        if (!write_file_atomic(tmp / "legacy_bindings_touch.json", raw_bindings, 0644) ||
            !write_file_atomic(tmp / "legacy_manifest.json", patched_manifest.dump(2) + "\n", 0644) ||
            !write_file_atomic(tmp / ".stamp", stamp, 0644)) {
            fs::remove_all(tmp, ec);
            if (error) *error = "Failed to write staged resources";
            return false;
        }
        const fs::path old = stage_root() / ".resources.old";
        fs::remove_all(old, ec);
        if (fs::exists(dest, ec)) fs::rename(dest, old, ec);
        fs::rename(tmp, dest);
        fs::remove_all(old, ec);
        return true;
    } catch (const std::exception& e) {
        fs::remove_all(tmp, ec);
        if (error) *error = e.what();
        return false;
    }
}

inline SteamState steam_state() {
#ifdef __linux__
    const uid_t me = getuid();
    std::error_code ec;
    bool found_steam = false;
    for (const auto& entry : fs::directory_iterator("/proc", ec)) {
        const auto name = entry.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
        struct stat st {};
        if (stat(entry.path().c_str(), &st) != 0 || st.st_uid != me) continue;
        if (read_line(entry.path() / "comm") != "steam") continue;
        found_steam = true;
        std::ifstream env_in(entry.path() / "environ", std::ios::binary);
        std::string environ_data((std::istreambuf_iterator<char>(env_in)), {});
        bool has_preload = false;
        size_t start = 0;
        while (start < environ_data.size()) {
            size_t end = environ_data.find('\0', start);
            if (end == std::string::npos) end = environ_data.size();
            const std::string_view item(environ_data.data() + start, end - start);
            if (item.rfind("LD_PRELOAD=", 0) == 0 &&
                item.find("libnice_touch_link.so") != std::string_view::npos) {
                has_preload = true;
                break;
            }
            start = end + 1;
        }
        if (!has_preload) return SteamState::needs_restart;
    }
    return found_steam ? SteamState::ready : SteamState::not_running;
#else
    return SteamState::not_running;
#endif
}

inline void reload_user_systemd() {
    if (std::getenv("NT_SKIP_SYSTEMD")) return;
    pid_t pid = fork();
    if (pid == 0) {
        if (!std::getenv("XDG_RUNTIME_DIR")) {
            const std::string runtime = "/run/user/" + std::to_string(getuid());
            setenv("XDG_RUNTIME_DIR", runtime.c_str(), 0);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execlp("systemctl", "systemctl", "--user", "daemon-reload", nullptr);
        _exit(127);
    }
    if (pid > 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
}

inline bool write_dropin(const fs::path& lib_path) {
    const std::string content =
        "# Managed by Nice Touch (disable Steam Link input patch or uninstall Nice Touch to remove)\n"
        "[Service]\n"
        "Environment=\"LD_PRELOAD=" + lib_path.string() + "\"\n";
    if (!write_file_atomic(dropin_path(), content, 0644)) return false;
    reload_user_systemd();
    return true;
}

inline void remove_dropin() {
    std::error_code ec;
    fs::remove(dropin_path(), ec);
    fs::remove(dropin_dir(), ec);  // only succeeds when empty
    reload_user_systemd();
}

// Cached by stat metadata so periodic UI refreshes avoid re-hashing vrlink.
inline bool compatible(std::string* reason = nullptr, const fs::path& root = default_steamvr_root()) {
    const fs::path client = root / "tools/vrlink/bin/linuxarm64/vrlink";
    const fs::path manifest = root / "tools/vrlink/resources/legacy_manifest.json";
    const fs::path bind = root / "drivers/oculus/resources/input/legacy_bindings_touch.json";

    struct StatKey {
        std::string root_str;
        uint64_t ino[3]{};
        uint64_t size[3]{};
        int64_t mtime[3]{};
        bool operator==(const StatKey& o) const {
            return root_str == o.root_str &&
                   std::memcmp(ino, o.ino, sizeof(ino)) == 0 &&
                   std::memcmp(size, o.size, sizeof(size)) == 0 &&
                   std::memcmp(mtime, o.mtime, sizeof(mtime)) == 0;
        }
    };
    StatKey key{root.string()};
    const fs::path files[3] = {client, manifest, bind};
    for (int i = 0; i < 3; ++i) {
        struct stat st {};
        if (stat(files[i].c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            if (reason) *reason = "Steam Link files missing";
            return false;
        }
        key.ino[i] = static_cast<uint64_t>(st.st_ino);
        key.size[i] = static_cast<uint64_t>(st.st_size);
        key.mtime[i] = static_cast<int64_t>(st.st_mtime);
    }

    static bool has_cache = false;
    static StatKey cached_key;
    static bool cached_ok = false;
    static std::string cached_reason;

    if (has_cache && key == cached_key) {
        if (reason) *reason = cached_reason;
        return cached_ok;
    }

    std::string err;
    bool ok = false;
    const auto check = check_client_file(client);
    if (!check.ok) {
        err = check.error;
    } else {
        std::error_code ec;
        std::string raw_manifest, raw_bindings;
        nlohmann::json parsed;
        if (fs::exists(root / "tools/vrlink/resources/legacy_bindings_touch.json", ec)) {
            err = "Existing Touch resource";
        } else if (!read_file_bytes(manifest, raw_manifest) || !read_file_bytes(bind, raw_bindings)) {
            err = "Steam Link resource files missing";
        } else if (build_manifest(raw_manifest, raw_bindings, parsed, &err)) {
            ok = true;
        }
    }

    has_cache = true;
    cached_key = key;
    cached_ok = ok;
    cached_reason = err;
    if (reason) *reason = err;
    return ok;
}

inline bool select(bool on, std::string* error = nullptr, const fs::path& root = default_steamvr_root()) {
    std::error_code ec;
    if (!on) {
        fs::remove(choice_path(), ec);
        remove_dropin();
        fs::remove_all(stage_root(), ec);
        return true;
    }
    const fs::path lib = preload_library();
    if (lib.empty()) {
        if (error) *error = "Steam Link patch library missing";
        return false;
    }
    if (!stage_resources(root, error)) return false;
    if (!write_dropin(lib)) {
        if (error) *error = "Could not write steam.service user drop-in";
        return false;
    }
    if (!write_file_atomic(choice_path(), "on\n", 0644)) {
        remove_dropin();
        if (error) *error = "Could not save Steam Link patch preference";
        return false;
    }
    return true;
}

inline bool driver_active(const fs::path& root = default_steamvr_root()) {
    std::error_code ec;
    if (!enabled()) return false;
    if (!fs::is_regular_file(dropin_path(), ec)) return false;
    if (steam_state() == SteamState::needs_restart) return false;
    return stage_resources(root);
}

inline std::string message(const fs::path& root = default_steamvr_root()) {
    if (!installed()) return "Steam Link patch library missing";
    std::error_code ec;
    const bool on = enabled();
    const bool compat = compatible(nullptr, root);
    if (on) {
        if (!compat) return "Unsupported Steam Link build. Patch inactive.";
        if (!fs::is_regular_file(dropin_path(), ec) || steam_state() == SteamState::needs_restart)
            return "Touch Plus input enabled. Restart Steam and SteamVR (or reboot) to apply.";
        return "Touch Plus input enabled. Restart Frame SteamVR after changes.";
    }
    if (!compat) return "Unsupported Steam Link build.";
    return "Patch disabled. Restart Frame SteamVR after changes.";
}

}  // namespace nt::steamlink
