#include "radio.h"

#include <openssl/evp.h>

using namespace nt;

namespace {
constexpr uint32_t dmm = 0x20006000;
volatile std::sig_atomic_t interrupted = 0;
void stop(int) { interrupted = 1; }

class Session {
    uint32_t sequence = 0;
public:
    RadioLock lock;
    RoyLink link;
    ~Session() { link.reset(); }
    void start(uint64_t controller, double seconds) {
        link.command("reset halt; load_image {" + (checkout() / "build/listen.elf").string() + "} 0 elf");
        link.write_words(dmm, {static_cast<uint32_t>(controller)});
        link.write_words(dmm + 528, {static_cast<uint32_t>(controller >> 32)});
        link.command("reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000");
        log("Roy is listening for the selected controller");
        const double deadline = now() + seconds;
        while (!interrupted && now() < deadline) {
            if (link.word(dmm + 12)) {
                log("Roy received a DMM reply from the selected controller");
                return;
            }
            sleep(.025);
        }
        require(!interrupted, "pairing interrupted");
        const auto counts = link.words(dmm + 532, 3);
        throw std::runtime_error("Roy received no DMM replies (" + std::to_string(counts[0])
            + " matching advertisements, " + std::to_string(counts[1]) + " polls, "
            + std::to_string(counts[2]) + " invalid replies)");
    }
    Bytes exchange(uint8_t reg, const Bytes& data, bool read_register) {
        Bytes request{static_cast<uint8_t>(data.size() + 2), static_cast<uint8_t>((reg << 1) | read_register), 0};
        request.insert(request.end(), data.begin(), data.end());
        link.write_bytes(dmm + 16, request);
        link.write_words(dmm + 4, {++sequence});
        const double deadline = now() + 2;
        while (!interrupted && now() < deadline) {
            if (link.word(dmm + 8) == sequence) {
                const auto length = link.words(dmm + 272, 1, 8).front();
                require(length >= 2 && length <= 252, "invalid DMM reply length");
                const auto reply = link.bytes(dmm + 272, length + 1);
                require(reply[0] == length && !(reply[1] & 1) && ((reply[1] >> 1) & 63) == reg,
                        "unexpected DMM reply");
                require(!(reply[1] & 0x80), "controller rejected pairing register 0x" + hex(reg));
                return Bytes(reply.begin() + 3, reply.end());
            }
            sleep(.01);
        }
        require(!interrupted, "pairing interrupted");
        throw std::runtime_error("controller did not answer pairing register 0x" + hex(reg));
    }
};
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
Bytes exchange_keys(Session& session) {
    KeyContext generation(EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* generated = nullptr;
    require(bool(generation) && EVP_PKEY_keygen_init(generation.get()) == 1
            && EVP_PKEY_keygen(generation.get(), &generated) == 1, "generate X25519 key");
    Key local(generated, EVP_PKEY_free);
    Bytes public_key(32);
    size_t size = public_key.size();
    require(EVP_PKEY_get_raw_public_key(local.get(), public_key.data(), &size) == 1, "read X25519 public key");
    const auto remote = session.exchange(0x12, public_key, true);
    require(remote.size() == 32, "controller returned an invalid public key length");
    Key peer(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, remote.data(), remote.size()), EVP_PKEY_free);
    KeyContext derive(EVP_PKEY_CTX_new(local.get(), nullptr), EVP_PKEY_CTX_free);
    Bytes shared(32);
    size = shared.size();
    require(bool(peer) && bool(derive) && EVP_PKEY_derive_init(derive.get()) == 1
            && EVP_PKEY_derive_set_peer(derive.get(), peer.get()) == 1
            && EVP_PKEY_derive(derive.get(), shared.data(), &size) == 1, "controller returned an invalid public key");
    shared.resize(16);
    return shared;
}
void pair(Session& session, uint64_t controller, const fs::path& path, const std::optional<Bond>& share) {
    uint32_t host = share ? share->host : 0;
    while (!host) host = read<uint32_t>(random_bytes(4));
    const auto network = share ? share->network : random_bytes(16);
    const auto device = exchange_keys(session);
    auto iv = random_bytes(8);
    Bytes nonce(5);
    nonce.insert(nonce.end(), iv.begin(), iv.end());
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
    session.exchange(0x1d, iv, false);
    record["confirmed"] = true;
    write_json(path, record);
    log("Controller accepted secure pairing. Bond saved to " + path.string());
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") {
            log("Usage: nice-touch-pair CONTROLLER_ID (--bond NEW_PATH | --probe) [--share-host PATH] [--timeout SECONDS]");
            return 0;
        }
        require(argc >= 2, "specify a controller ID in hex");
        std::string id = argv[1];
        if (id.rfind("0x", 0) == 0 || id.rfind("0X", 0) == 0) id.erase(0, 2);
        require(!id.empty() && id.size() <= 16 && id.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos,
                "expected a 64-bit controller ID in hex");
        const auto controller = std::stoull(id, nullptr, 16);
        require(static_cast<uint32_t>(controller) != 0, "controller ID must have a nonzero radio address");
        std::optional<fs::path> path, share_path;
        bool probe = false;
        double seconds = 15;
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--probe") { probe = true; continue; }
            require(++i < argc, "missing value for " + option);
            if (option == "--bond") path = argv[i];
            else if (option == "--share-host") share_path = argv[i];
            else if (option == "--timeout") {
                size_t end;
                seconds = std::stod(argv[i], &end);
                require(end == std::strlen(argv[i]), "invalid pairing timeout");
            } else throw std::runtime_error("unknown option " + option);
        }
        require(probe != path.has_value(), "specify either --probe or --bond");
        require(seconds > 0 && seconds <= 90, "timeout must be greater than zero and at most 90 seconds");
        require(!path || !fs::exists(*path), "the bond path already exists");
        const auto share = share_path ? std::optional<Bond>(load_bond(*share_path)) : std::nullopt;
        require(!share || share->id != controller, "select a different controller to share the host");
        std::signal(SIGTERM, stop);
        std::signal(SIGINT, stop);
        Session session;
        session.start(controller, seconds);
        if (path) pair(session, controller, *path, share);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
