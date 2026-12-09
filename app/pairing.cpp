#include "pairing.h"

#include <openssl/evp.h>

#include <algorithm>

namespace nt {
namespace {
// Keep in sync with roy/listen.cpp and roy/listen.ld.
constexpr uint32_t capture = 0x20004000, capture_slots = 16, slot_size = 256;
constexpr uint32_t dmm = 0x20006000;

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
}

Pairing::Pairing(std::function<bool()> cancelled) : cancelled(std::move(cancelled)) {}

void Pairing::discover() {
    link.command("reset halt; load_image {" + (checkout() / "build/listen.elf").string() + "} 0 elf");
    link.write_words(dmm, {0});
    link.write_words(dmm + 528, {0});
    link.command("reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000");
    seen = 0;
}

std::vector<Advert> Pairing::adverts() {
    const auto header = link.words(capture, 2);
    std::vector<Advert> result;
    if (header[0] != 0x524f5931) return result;
    const uint32_t count = header[1];
    if (count < seen) seen = 0;
    for (uint32_t i = std::max(seen, count > capture_slots ? count - capture_slots : 0); i < count; ++i) {
        const auto packet = link.bytes(capture + 12 + i % capture_slots * slot_size, 14);
        if (packet[0] == 32 && packet[1] == 2) result.push_back({read<uint64_t>(packet, 6), read<uint32_t>(packet, 2)});
    }
    seen = count;
    return result;
}

void Pairing::connect(uint64_t controller, double seconds) {
    link.command("reset halt; load_image {" + (checkout() / "build/listen.elf").string() + "} 0 elf");
    link.write_words(dmm, {static_cast<uint32_t>(controller)});
    link.write_words(dmm + 528, {static_cast<uint32_t>(controller >> 32)});
    link.command("reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000");
    sequence = 0;
    const double deadline = now() + seconds;
    while (!cancelled() && now() < deadline) {
        if (link.word(dmm + 12)) return;
        sleep(.025);
    }
    require(!cancelled(), "pairing cancelled");
    const auto counts = link.words(dmm + 532, 3);
    throw std::runtime_error("Roy received no DMM replies (" + std::to_string(counts[0])
        + " matching advertisements, " + std::to_string(counts[1]) + " polls, "
        + std::to_string(counts[2]) + " invalid replies)");
}

Bytes Pairing::exchange(uint8_t reg, const Bytes& data, bool read_register) {
    Bytes request{static_cast<uint8_t>(data.size() + 2), static_cast<uint8_t>((reg << 1) | read_register), 0};
    request.insert(request.end(), data.begin(), data.end());
    link.write_bytes(dmm + 16, request);
    link.write_words(dmm + 4, {++sequence});
    const double deadline = now() + 2;
    while (!cancelled() && now() < deadline) {
        if (link.word(dmm + 8) == sequence) {
            const auto length = link.words(dmm + 272, 1, 8).front();
            require(length >= 2 && length <= 252, "invalid DMM reply length");
            const auto reply = link.bytes(dmm + 272, length + 1);
            // The reply's register field need not echo the request (the Python tool that made the first bonds
            // never checked it); the listener has already matched the sequence number.
            require(reply[0] == length && !(reply[1] & 1),
                    "unexpected DMM reply " + hex(Bytes(reply.begin(), reply.begin() + 3)) + " to register 0x" + hex(reg));
            require(!(reply[1] & 0x80), "controller rejected pairing register 0x" + hex(reg));
            return Bytes(reply.begin() + 3, reply.end());
        }
        sleep(.01);
    }
    require(!cancelled(), "pairing cancelled");
    throw std::runtime_error("controller did not answer pairing register 0x" + hex(reg));
}

void Pairing::bond(uint64_t controller, const fs::path& path, const std::optional<Bond>& share) {
    KeyContext generation(EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* generated = nullptr;
    require(bool(generation) && EVP_PKEY_keygen_init(generation.get()) == 1
            && EVP_PKEY_keygen(generation.get(), &generated) == 1, "generate X25519 key");
    Key local(generated, EVP_PKEY_free);
    Bytes public_key(32);
    size_t size = public_key.size();
    require(EVP_PKEY_get_raw_public_key(local.get(), public_key.data(), &size) == 1, "read X25519 public key");
    const auto remote = exchange(0x12, public_key, true);
    require(remote.size() == 32, "controller returned an invalid public key length");
    Key peer(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, remote.data(), remote.size()), EVP_PKEY_free);
    KeyContext derive(EVP_PKEY_CTX_new(local.get(), nullptr), EVP_PKEY_CTX_free);
    Bytes device(32);
    size = device.size();
    require(bool(peer) && bool(derive) && EVP_PKEY_derive_init(derive.get()) == 1
            && EVP_PKEY_derive_set_peer(derive.get(), peer.get()) == 1
            && EVP_PKEY_derive(derive.get(), device.data(), &size) == 1, "controller returned an invalid public key");
    device.resize(16);

    uint32_t host = share ? share->host : 0;
    while (!host) host = read<uint32_t>(random_bytes(4));
    const auto network = share ? share->network : random_bytes(16);
    auto iv = random_bytes(8);
    // Five zero bytes then the IV. Sized up front: GCC 13 reports a false
    // -Warray-bounds on insert() growing a 5-byte vector.
    Bytes nonce(5 + iv.size());
    std::copy(iv.begin(), iv.end(), nonce.begin() + 5);
    Bytes info;
    append(info, host);
    info.insert(info.end(), network.begin(), network.end());
    const auto encrypted = encrypt(device, 0, info, nonce);
    iv.insert(iv.end(), encrypted.begin(), encrypted.end());

    Json record{{"controller_id", hex(controller, 16)}, {"host_id", host}, {"network_key", hex(network)},
                {"device_key", hex(device)}, {"confirmed", false}};
    {
        Fd file(open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        check(file.get(), "stage bond " + path.string());
        write_all(file.get(), record.dump() + "\n");
        check(fsync(file.get()), "sync staged bond");
    }
    exchange(0x1d, iv, false);
    record["confirmed"] = true;
    write_json(path, record);

    // Quest requests a reboot into the controller's main firmware before closing DMM.
    try {
        exchange(0x15, {}, false);
    } catch (const std::exception& error) {
        // The bond is already valid. The controller can still reboot when pairing mode times out.
        log("controller reboot after pairing was not confirmed: " + std::string(error.what()));
    }
}
}
