#include "radio.h"

#include <arpa/inet.h>
#include <linux/spi/spidev.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sys/file.h>
#include <sys/ioctl.h>

namespace nt {
namespace {
constexpr uint32_t secondary_offset = 0x5000;
constexpr uint32_t frames = mailbox + 0x3740, ring = mailbox + 0x80;
constexpr uint32_t downlink = mailbox + 0x4284;
constexpr size_t frame_size = 104, frame_count = 8, imu_entry = 24, spi_tail = 32;
constexpr uint32_t notifications = mailbox + 0x2480, controller_text = mailbox + 0x3a80;
constexpr size_t notification_count = 48, notification_size = 36, text_chunks = 512;
// Uplink transport frames: a bitmap of registers not to capture, a count, then the ring.
constexpr uint32_t reply_ignore = mailbox + 0x42b4, reply_count = mailbox + 0x42d4, reply_ring = mailbox + 0x42d8;
constexpr size_t reply_entries = 32, reply_entry = 44;
constexpr size_t spi_padding = 256, spi_header = 8;

sockaddr_in local_address(uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

float round_input(double value) { return std::nearbyint(value * 1000) / 1000; }
uint32_t touch_mask(uint32_t value, const std::array<int, 6>& bits) {
    uint32_t result = 0;
    for (size_t i = 0; i < bits.size(); ++i) result |= ((value >> bits[i]) & 1u) << i;
    return result;
}
}

RadioLock::RadioLock() : fd(open("/tmp/roy_dongle_program.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0666)) {
    check(fd.get(), "open Roy program lock");
    check(flock(fd.get(), LOCK_EX | LOCK_NB), "another process is programming or hosting Roy");
}
RoyLink::RoyLink() {
    Fd reservation(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    check(reservation.get(), "reserve Tcl port");
    auto address = local_address(0);
    socklen_t length = sizeof(address);
    check(bind(reservation.get(), reinterpret_cast<sockaddr*>(&address), length), "reserve Tcl port");
    check(getsockname(reservation.get(), reinterpret_cast<sockaddr*>(&address), &length), "read Tcl port");
    reservation.reset();

    char path[] = "/tmp/nice-touch-openocd-XXXXXX";
    logfile.reset(mkstemp(path));
    check(logfile.get(), "open OpenOCD log");
    unlink(path);
    check(fcntl(logfile.get(), F_SETFD, FD_CLOEXEC), "set OpenOCD log close-on-exec");
    openocd.start({"openocd", "-c", "gdb_port disabled; tcl_port " + std::to_string(ntohs(address.sin_port))
                   + "; telnet_port disabled", "-c", "bindto 127.0.0.1", "-f",
                   (checkout() / "roy/swd.cfg").string(), "-c", "init"}, -1, logfile.get(), true);
    const double deadline = now() + 5;
    while (!openocd.poll() && now() < deadline) {
        connection.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        check(connection.get(), "create Tcl connection");
        if (connect(connection.get(), reinterpret_cast<sockaddr*>(&address), length) == 0) {
            timeout(connection.get(), 3);
            return;
        }
        sleep(.05);
    }
    char buffer[4096];
    const auto length_log = lseek(logfile.get(), 0, SEEK_END);
    const auto count = pread(logfile.get(), buffer, sizeof(buffer), std::max<off_t>(0, length_log - static_cast<off_t>(sizeof(buffer))));
    throw std::runtime_error("OpenOCD did not start" + (count > 0 ? "\n" + std::string(buffer, count) : ""));
}
std::string RoyLink::command(const std::string& tcl) {
    write_all(connection.get(), "if {[catch {" + tcl + "} result]} {error $result}; list ok $result\x1a", true);
    auto response = read_record(connection.get(), '\x1a');
    require(response.rfind("ok ", 0) == 0, "OpenOCD command failed: " + response);
    response.erase(0, 3);
    if (response.size() >= 2 && response.front() == '{' && response.back() == '}')
        return response.substr(1, response.size() - 2);
    return response;
}
std::vector<uint32_t> RoyLink::words(uint32_t address, unsigned count, unsigned width) {
    std::istringstream reply(command("read_memory 0x" + hex(address) + " " + std::to_string(width)
                                     + " " + std::to_string(count)));
    std::vector<uint32_t> result;
    std::string word;
    while (reply >> word) result.push_back(std::stoul(word, nullptr, 0));
    require(result.size() == count, "short OpenOCD read");
    return result;
}
Bytes RoyLink::bytes(uint32_t address, unsigned count) {
    const auto skip = address % 4;
    Bytes result;
    for (auto word : words(address - skip, (skip + count + 3) / 4)) append(result, word);
    return Bytes(result.begin() + skip, result.begin() + skip + count);
}
void RoyLink::write_words(uint32_t address, const std::vector<uint32_t>& values, unsigned width) {
    std::string tcl = "write_memory 0x" + hex(address) + " " + std::to_string(width) + " {";
    for (auto value : values) tcl += std::to_string(value) + " ";
    command(tcl + "}");
}
void RoyLink::write_bytes(uint32_t address, const Bytes& values) {
    write_words(address, std::vector<uint32_t>(values.begin(), values.end()), 8);
}
void RoyLink::reset() noexcept {
    try { command("reset run"); }
    catch (const std::exception& error) { std::cerr << "Roy reset: " << error.what() << '\n'; }
}
Bond load_bond(const fs::path& path) {
    const auto data = read_json(path);
    require(data.value("confirmed", false), path.string() + " is not a confirmed bond");
    auto serial = data.at("controller_id").get<std::string>();
    auto network = unhex(data.at("network_key").get<std::string>());
    auto device = unhex(data.at("device_key").get<std::string>());
    require(network.size() == 16 && device.size() == 16, "bond keys must be 16 bytes");
    return {data.at("host_id").get<uint32_t>(), std::stoull(serial, nullptr, 16), serial, network, device};
}
Bytes random_bytes(int count) {
    Bytes result(count);
    require(RAND_bytes(result.data(), count) == 1, "random number generation failed");
    return result;
}
std::optional<Bytes> decrypt(const Bytes& key, uint8_t header, const Bytes& data, uint64_t timestamp, uint16_t nonce) {
    if (data.size() < 4) return {};
    std::array<uint8_t, 13> iv{};
    const uint64_t legacy = (timestamp & 0xffffffffffffULL) | (uint64_t(nonce) << 48);
    std::memcpy(iv.data() + 5, &legacy, sizeof(legacy));
    auto ctx = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    require(bool(ctx), "allocate AES-CCM context");
    const int size = data.size() - 4;
    Bytes plain(std::max(1, size));
    const uint8_t aad = header & 0xe3;
    int count;
    require(EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_ccm(), nullptr, nullptr, nullptr) == 1
            && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_CCM_SET_IVLEN, iv.size(), nullptr) == 1
            && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_CCM_SET_TAG, 4, const_cast<uint8_t*>(data.data() + size)) == 1
            && EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), iv.data()) == 1
            && EVP_DecryptUpdate(ctx.get(), nullptr, &count, nullptr, size) == 1
            && EVP_DecryptUpdate(ctx.get(), nullptr, &count, &aad, 1) == 1, "initialize AES-CCM");
    if (EVP_DecryptUpdate(ctx.get(), plain.data(), &count, data.data(), size) != 1) return {};
    plain.resize(count);
    return plain;
}
Bytes encrypt(const Bytes& key, uint8_t aad, const Bytes& plaintext, const Bytes& nonce) {
    auto ctx = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    Bytes result(plaintext.size() + 4);
    int count, final_count;
    require(bool(ctx) && EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_ccm(), nullptr, nullptr, nullptr) == 1
            && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_CCM_SET_IVLEN, nonce.size(), nullptr) == 1
            && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_CCM_SET_TAG, 4, nullptr) == 1
            && EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), nonce.data()) == 1
            && EVP_EncryptUpdate(ctx.get(), nullptr, &count, nullptr, plaintext.size()) == 1
            && EVP_EncryptUpdate(ctx.get(), nullptr, &count, &aad, 1) == 1
            && EVP_EncryptUpdate(ctx.get(), result.data(), &count, plaintext.data(), plaintext.size()) == 1
            && EVP_EncryptFinal_ex(ctx.get(), result.data() + count, &final_count) == 1
            && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_CCM_GET_TAG, 4, result.data() + plaintext.size()) == 1,
            "encrypt pairing record");
    return result;
}
void Input::update(uint8_t id, const Bytes& frame, size_t at) {
    switch (id) {
    case 0: battery = frame[at]; break;
    case 4: buttons = frame[at] & 15; break;
    case 9: {
        const auto bits = read<uint16_t>(frame, at);
        touches = touch_mask(bits, {0, 1, 2, 3, 4, 10});
        proximity = touch_mask(bits, {5, 6, 7, 9, 8, 11});
        break;
    }
    case 3:
        trigger = round_input(1 - (frame[at] | (frame[at + 1] & 15) << 8) / 4095.0);
        grip = round_input(1 - (frame[at + 1] >> 4 | frame[at + 2] << 4) / 4095.0);
        break;
    case 2: {
        const auto x = read<int16_t>(frame, at), y = read<int16_t>(frame, at + 2);
        stick_x = round_input(x / (x > 0 ? 32767.0 : 32768.0));
        stick_y = round_input(y / (y > 0 ? 32767.0 : 32768.0));
        break;
    }
    }
}
void Input::update_stylus(const Bytes& r) {
    // MX Ink stylus report (notification id 20; r[0]=0x04). Mapping: tip -> trigger, side/squeeze ->
    // grip, front button -> A, middle -> B, Meta (eraser end) -> System. Pressures are NOT inverted
    // (rest = 0), unlike the controller's trigger/grip. Button bits mirror shared_state.h: A=0x01,
    // B=0x02, System=0x08; touches: A=0x01, B=0x02, grip=0x20.
    if (r.size() < 5) return;
    const int tip = r[1] | ((r[2] & 0x0F) << 8);
    const int side = (r[2] >> 4) | (r[3] << 4);
    trigger = round_input(tip / 4095.0);
    grip = round_input(side / 4095.0);
    const uint8_t b = r[4];
    buttons = (b & 0x01 ? 0x01u : 0) | (b & 0x02 ? 0x02u : 0) | (b & 0x04 ? 0x08u : 0);
    touches = (b & 0x08 ? 0x01u : 0) | (b & 0x20 ? 0x02u : 0) | (b & 0x10 ? 0x20u : 0);
}
Host::Host(RoyLink& connection, Bond primary, const std::optional<Bond>& secondary)
    : token(read<uint32_t>(random_bytes(4))), nonce(read<uint16_t>(random_bytes(2))),
      link(connection), bond(std::move(primary)) {
    if (secondary) {
        require(secondary->host == bond.host && secondary->network == bond.network && secondary->id != bond.id,
                "dual controllers require distinct IDs on the same Pulsar network");
        second = std::make_unique<Host>(link, *secondary);
        second->offset = secondary_offset;
    }
}
void Host::start(bool use_spi, const std::vector<Address>& targets) {
    if (use_spi) {
        spi.reset(open("/dev/spidev0.1", O_RDWR | O_CLOEXEC));
        if (second && spi.get() >= 0) {
            second->spi.reset(open("/dev/spidev0.1", O_RDWR | O_CLOEXEC));
            if (second->spi.get() < 0) spi.reset();
        }
        if (spi.get() < 0) log("Roy SPI unavailable; reading frames over SWD");
    }
    const auto firmware = checkout() / "build" / (spi.get() >= 0 ? "host-spi.elf" : "host.elf");
    link.command("reset halt; load_image {" + firmware.string() + "} 0 elf");
    link.write_words(mailbox, {0, bond.host, nonce, 0, 0, 0});
    link.write_words(mailbox + 0x34, {second ? 10u : 2u, 1000000, 0});
    auto key = [&](uint32_t address, const Bytes& bytes) {
        std::vector<uint32_t> words;
        for (size_t i = 0; i < bytes.size(); i += 4) words.push_back(read<uint32_t>(bytes, i));
        link.write_words(address, words);
    };
    key(mailbox + 0x40, bond.device);
    link.write_words(mailbox + 0x5c, {1, 0});
    link.write_words(mailbox + 0x68, {0});
    link.write_words(mailbox + secondary_offset + 0x5c, {second ? 3u : 0u});
    if (second) key(mailbox + secondary_offset + 0x40, second->bond.device);
    link.write_words(mailbox + 0x4a58, targets.empty() ? std::vector<uint32_t>{0} : std::vector<uint32_t>{2, 280, 940, 1100, 1540});
    link.write_words(ble_scan, {static_cast<uint32_t>(targets.size())});
    link.write_words(mailbox + 0x4b04, {0, 0, 0});
    for (size_t i = 0; i < targets.size(); ++i) {
        Bytes address(targets[i].begin(), targets[i].end());
        address.resize(8);
        key(ble_scan + 4 + i * 24, address);
    }
    link.command("reg sp 0x20020000; reg xpsr 0x01000000; resume 0x20002000");
    const double deadline = now() + 2;
    while (now() < deadline) {
        if (link.word(mailbox) == 0x504c5352) return;
        sleep(.02);
    }
    throw std::runtime_error("Roy host program did not start");
}
Bytes Host::spi_read() {
    Bytes request{'N', 'T', 'F', uint8_t(offset ? '2' : '1')};
    append(request, ++token);
    append(request, imu_index);
    auto transfer = [&](const Bytes& tx) {
        Bytes rx(tx.size());
        spi_ioc_transfer operation{};
        operation.tx_buf = reinterpret_cast<uintptr_t>(tx.data());
        operation.rx_buf = reinterpret_cast<uintptr_t>(rx.data());
        operation.len = tx.size();
        operation.speed_hz = 8000000;
        operation.bits_per_word = 8;
        check(ioctl(spi.get(), SPI_IOC_MESSAGE(1), &operation), "Roy SPI transfer");
        return rx;
    };
    const Bytes zeros(spi_padding + spi_header + frame_size + 12 + spi_tail * imu_entry);
    for (int attempt = 0; attempt < 3; ++attempt) {
        transfer(request);
        sleep(.0002);
        auto reply = transfer(zeros);
        if (std::equal(request.begin(), request.begin() + spi_header, reply.begin() + spi_padding))
            return Bytes(reply.begin() + spi_padding + spi_header, reply.end());
    }
    throw std::runtime_error("Roy did not answer the SPI frame request");
}
void Host::accept(uint32_t ring_slot) {
    const auto packet = link.bytes(ring + ring_slot * 144, 144);
    if (packet[5] != 1) return;
    const uint32_t beacon = read<uint32_t>(packet);
    const auto stamp = read<uint64_t>(link.bytes(mailbox + 0x4858 + ring_slot * 8, 8));
    const Bytes cipher(packet.begin() + 11, packet.begin() + 11 + std::min<unsigned>(packet[9], 133));
    std::optional<Bytes> plain;
    for (const uint64_t candidate : {stamp, uint64_t(1000000 + int64_t(beacon) * 2000 + timestamp_shift),
                                     uint64_t(998000 + int64_t(beacon) * 2000 + timestamp_shift),
                                     uint64_t(1002000 + int64_t(beacon) * 2000 + timestamp_shift),
                                     uint64_t(996000 + int64_t(beacon) * 2000 + timestamp_shift),
                                     uint64_t(1004000 + int64_t(beacon) * 2000 + timestamp_shift)}) {
        plain = decrypt(bond.network, packet[8], cipher, candidate, nonce);
        if (plain) break;
    }
    if (!plain || plain->size() < 25 || (*plain)[0] != 0 || ((*plain)[1] & 7) != 1) return;
    const auto id = read<uint64_t>(*plain, 2);
    if (const auto it = heard.find(id); it == heard.end() || now() - it->second >= 1) ++knocks[id];
    heard[id] = now();
    const uint8_t endpoint = second && second->bond.id == id ? 3 : 1;
    // Only this session's endpoints. Other bonded devices share the network key (the stylus does),
    // so without this a single-controller session would hand them the primary slot.
    if (id != bond.id && endpoint != 3) return;
    if (second && link.word(mailbox + 0x14)) return;
    log("beacon " + std::to_string(beacon) + ": connection request from " + hex(id, 16));
    Bytes response{1, 0, 18};
    append(response, id);
    response.insert(response.end(), {endpoint, 0, uint8_t((*plain)[14] == 2 ? 2 : 1)});
    link.write_bytes(mailbox + 0x18, response);
    link.write_words(mailbox + 0x28, {static_cast<uint32_t>(response.size())});
    link.write_words(mailbox + 0x14, {6});
}
std::optional<Frame> Host::poll(bool accept_connections) {
    if (!offset && now() >= next_keepalive) {
        link.write_words(mailbox + 0x0c, {++keepalive});
        require(link.word(mailbox + 0x3c) == 0, "Roy host program stopped");
        next_keepalive = now() + .5;
    }
    Bytes data;
    if (spi.get() >= 0) {
        try {
            data = spi_read();
            if (spi_failures || !frame_index) log("Reading Roy frames over SPI");
            spi_failures = 0;
        } catch (const std::exception& error) {
            if (++spi_failures == 3) {
                log(std::string("Roy SPI unavailable; reading frames over SWD: ") + error.what());
                spi.reset();
            }
        }
    }
    const auto count = data.empty() ? link.word(mailbox + offset + 0x64) : read<uint32_t>(data);
    if (count == frame_index) return {};
    if (data.empty()) data = link.bytes(frames + offset + ((count - 1) % frame_count) * frame_size, frame_size);
    if (read<uint32_t>(data) != count) return {};
    frame_index = count;
    const double received = now();
    stats.beacons = read<uint32_t>(data, 4);
    stats.uplinks = read<uint32_t>(data, 8);
    stats.last_uplink = read<uint32_t>(data, 12);
    const auto rx_count = read<uint32_t>(data, 16);
    stats.imu = read<uint32_t>(data, 20);
    stats.mic_failed = read<uint32_t>(data, 72);
    stats.crc_failed = read<uint32_t>(data, 76);
    Frame frame{received, read<uint32_t>(data, 24), (data[28] & 1) != 0,
                read<std::array<float, 4>>(data, 32), read<std::array<float, 3>>(data, 48),
                read<std::array<float, 3>>(data, 80), read<std::array<float, 3>>(data, 92), {}};
    if (data.size() > frame_size) {
        const auto total = read<uint32_t>(data, frame_size);
        const auto first = read<uint32_t>(data, frame_size + 4);
        const auto entries = std::min<uint32_t>(spi_tail, read<uint32_t>(data, frame_size + 8));
        if (total < imu_index) imu_index = 0;
        else {
            if (imu_index < first) {
                if (imu_index) stats.dropped += first - imu_index;
                imu_index = first;
            }
            for (auto i = imu_index - first; i < entries; ++i) {
                auto at = frame_size + 12 + i * imu_entry;
                if (read<uint32_t>(data, at) != imu_index + 1) break;
                frame.samples.push_back({received, Bytes(data.begin() + at + 4, data.begin() + at + 22)});
                ++imu_index;
            }
        }
    }
    if (offset) rx_index = rx_count;
    // The ring only holds uplinks from devices that aren't hosted: connection requests. Each costs
    // a few SWD reads (~10 ms), and an idle bonded controller sends bursts of ~35 every 4 s, so
    // draining them all starved the hosted controllers' frames for ~350 ms. Requests repeat, so
    // looking at the newest one every 30 ms is enough.
    if (rx_index != rx_count) {
        if (accept_connections && received >= next_accept) {
            next_accept = received + .03;
            accept((rx_count - 1) % 64);
        }
        rx_index = rx_count;
    }
    constexpr int ids[] = {4, 0, 9, 3, 2};
    constexpr int offsets[] = {60, 61, 62, 64, 67};
    for (size_t i = 0; i < std::size(ids); ++i)
        if (data[71] & (1u << i)) input.update(ids[i], data, offsets[i]);
    return frame;
}
void Host::send_register(uint8_t reg, const Bytes& data, uint32_t repeat, bool read_register) {
    require(data.size() <= 32, "register payload too large");
    const fs::path path = "/tmp/nice-touch-downlink-seq";
    unsigned seq = 0;
    try { seq = (std::stoul(contents(path)) + 1) & 15; } catch (const std::exception&) {}
    atomic_write(path, std::to_string(seq), 0644);
    link.write_words(downlink + 4, {0});
    link.write_words(downlink, {offset ? 8u : 2u, 0, static_cast<uint32_t>(data.size())});
    Bytes payload{reg, static_cast<uint8_t>(seq | (read_register ? 0x10 : 0)), 0, 0};
    payload.insert(payload.end(), data.begin(), data.end());
    payload.resize((payload.size() + 3) & ~size_t(3), 0);
    std::vector<uint32_t> words;
    for (size_t at = 0; at < payload.size(); at += 4) words.push_back(read<uint32_t>(payload, at));
    link.write_words(downlink + 12, words);
    link.write_words(downlink + 4, {repeat});
}
void Host::read_register(uint8_t reg) {
    // Every uplink is a transport frame, so without the filter the ring turns over in 64 ms.
    std::vector<uint32_t> ignore(8, 0xffffffff);
    ignore[reg / 32] &= ~(1u << (reg % 32));
    link.write_words(reply_ignore + offset, ignore);
    reply_index = link.word(reply_count + offset);
    send_register(reg, {}, 16, true);
}
std::vector<Bytes> Host::replies() {
    const auto count = link.word(reply_count + offset);
    if (count - reply_index > reply_entries) reply_index = count - reply_entries;
    std::vector<Bytes> result;
    for (; reply_index != count; ++reply_index) {
        const auto entry = link.bytes(reply_ring + offset + (reply_index % reply_entries) * reply_entry, reply_entry);
        const auto size = std::min<size_t>(entry[4], reply_entry - 5);
        result.emplace_back(entry.begin() + 5, entry.begin() + 5 + size);
    }
    return result;
}
void Host::stop_replies() { link.write_words(reply_ignore + offset, std::vector<uint32_t>(8, 0)); }
bool Host::downlink_busy() { return link.word(downlink + 4) != 0; }
std::pair<uint32_t, Bytes> Host::notification(uint8_t id) {
    const auto data = link.bytes(notifications + offset + id * notification_size, notification_size);
    return {read<uint32_t>(data), Bytes(data.begin() + 12, data.begin() + 12 + std::min<int>(data[8], 24))};
}
std::string Host::message_summary() {
    const auto data = link.bytes(notifications + offset, notification_count * notification_size);
    std::string result;
    for (size_t id = 0; id < notification_count; ++id) {
        const auto at = data.begin() + id * notification_size;
        const auto count = read<uint32_t>(data, id * notification_size);
        if (!count) continue;
        const int size = at[8];
        result += (result.empty() ? "" : ", ") + std::to_string(id) + ":" + std::to_string(size) + " x " + std::to_string(count)
            + " = " + hex(Bytes(at + 12, at + 12 + std::min(size, 24)));
    }
    return result.empty() ? "none" : result;
}
// The newest text the controller firmware logged: a ring of chunks, each a header byte and three characters.
std::string Host::controller_log() {
    const auto data = link.bytes(controller_text + offset, 4 + text_chunks * 4);
    const auto count = read<uint32_t>(data);
    std::string result;
    for (uint32_t i = count - std::min<uint32_t>(count, text_chunks); i != count; ++i) {
        for (size_t k = 1; k < 4; ++k) {
            const char c = data[4 + (i % text_chunks) * 4 + k];
            if (c == '\n' || (c >= ' ' && c <= '~')) result += c;
        }
    }
    return result;
}
void Host::adjust(int microseconds) {
    timestamp_shift = microseconds;
    link.write_words(mailbox + 0x68, {static_cast<uint32_t>(microseconds)});
}
std::string Host::summary() const {
    return std::to_string(stats.beacons) + " beacons, " + std::to_string(stats.uplinks) + " uplinks, "
        + std::to_string(stats.mic_failed) + " MIC failures, " + std::to_string(stats.crc_failed)
        + " CRC failures, " + std::to_string(stats.imu) + " IMU samples, " + std::to_string(stats.dropped) + " missed";
}
}
