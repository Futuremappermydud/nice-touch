// Unit tests for rootless Steam Link client validation, manifest rewriting, and state management.
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../app/steamlink.h"

namespace {

void test_sha256() {
    char hex[65];
    nt_sha256_bytes_hex("", 0, hex);
    assert(std::string(hex) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    nt_sha256_bytes_hex("abc", 3, hex);
    assert(std::string(hex) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const std::string msg55(55, 'a');
    nt_sha256_bytes_hex(msg55.data(), msg55.size(), hex);
    assert(std::string(hex) == "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");

    const std::string msg56(56, 'a');
    nt_sha256_bytes_hex(msg56.data(), msg56.size(), hex);
    assert(std::string(hex) == "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");

    const std::string msg64(64, 'a');
    nt_sha256_bytes_hex(msg64.data(), msg64.size(), hex);
    assert(std::string(hex) == "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
}

void test_layout() {
    using namespace nt::steamlink;
    const std::string bogus = "unknown client";
    assert(!check_client_bytes(reinterpret_cast<const uint8_t*>(bogus.data()), bogus.size()).ok);

    std::vector<uint8_t> data(NT_VRLINK_SIZE, 0);
    assert(!check_client_bytes(data.data(), data.size()).ok);

    char before[65], after[65];
    assert(nt_vrlink_fingerprint_hex(data.data(), data.size(), before));
    data[0x29c] ^= 1;  // build ID is ignored
    assert(nt_vrlink_fingerprint_hex(data.data(), data.size(), after));
    assert(std::strcmp(before, after) == 0);
    data[0x29c] ^= 1;

    for (size_t offset : {size_t(0x592a8), size_t(0x5ae58), size_t(0x5af04), size_t(0xe3460), size_t(0x1c4818)}) {
        data[offset] ^= 1;
        assert(nt_vrlink_fingerprint_hex(data.data(), data.size(), after));
        assert(std::strcmp(before, after) != 0);
        data[offset] ^= 1;
    }
}

void test_manifest() {
    using namespace nt::steamlink;
    const nlohmann::json entries = nlohmann::json::array({
        {{"controller_type", "frame_controller"}, {"binding_url", "vrlink_legacy_bindings_frame_controller.json"}},
        {{"controller_type", "other"}, {"binding_url", "other.json"}},
    });
    const nlohmann::json manifest = {
        {"legacy_binding_manifest", true},
        {"default_bindings", entries},
    };
    const std::string raw_manifest = manifest.dump();
    nlohmann::json out;
    std::string err;

    // Wrong bindings hash must be rejected.
    assert(!build_manifest(raw_manifest, "{}", out, &err));

    // Skip binding hash check to verify manifest rewriting without bundling Valve's file.
    assert(build_manifest(raw_manifest, "{}", out, &err, nullptr));
    assert(out["default_bindings"].size() == 3);
    assert(out["default_bindings"][0] == entries[0]);
    assert(out["default_bindings"][1] == entries[1]);
    assert(out["default_bindings"][2]["controller_type"] == "oculus_touch");
    assert(out["default_bindings"][2]["binding_url"] == "legacy_bindings_touch.json");

    // Already having oculus_touch must be rejected.
    assert(!build_manifest(out.dump(), "{}", out, &err, nullptr));

    // Duplicate JSON keys must be rejected.
    assert(!build_manifest("{\"a\":1,\"a\":2}", "{}", out, &err, nullptr));
    assert(!build_manifest(raw_manifest, "{\"a\":1,\"a\":2}", out, &err, nullptr));
}

void test_state_cleanup() {
    using namespace nt::steamlink;
    namespace fs = std::filesystem;
    std::string tmp_tpl = (fs::temp_directory_path() / "nt-sl-test-XXXXXX").string();
    char* created = mkdtemp(tmp_tpl.data());
    assert(created != nullptr);
    const fs::path home(created);

    setenv("HOME", home.c_str(), 1);
    setenv("NT_SKIP_SYSTEMD", "1", 1);

    assert(!enabled());
    assert(write_dropin("/tmp/fake/libnice_touch_link.so"));
    assert(fs::is_regular_file(dropin_path()));
    assert(write_file_atomic(choice_path(), "on\n", 0644));
    assert(enabled());
    assert(write_file_atomic(stage_resources_dir() / "legacy_manifest.json", "{}\n", 0644));

    // Disabling removes preference, drop-in, and staged directory without sudo.
    assert(select(false));
    assert(!enabled());
    assert(!fs::exists(dropin_path()));
    assert(!fs::exists(stage_root()));

    std::error_code ec;
    fs::remove_all(home, ec);
}

}  // namespace

int main() {
    test_sha256();
    test_layout();
    test_manifest();
    test_state_cleanup();
    return 0;
}
