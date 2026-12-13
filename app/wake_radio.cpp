#include "wake_radio.h"

namespace nt {
namespace {
// roy/stock_probe.c's claim in the stock heap, from its base, and the base its ELF is linked for.
constexpr uint32_t linked_heap_base = 0x2001d090;
constexpr uint32_t state_offset = 0x870;
constexpr uint32_t code_offset = 0xaf0;
constexpr uint32_t data_alias = 0x20000000 - 0x00800000;
constexpr uint32_t magic = 0x45425250;
constexpr uint32_t heap_size = 0x1400;
constexpr uint32_t flash_size = 0x40000;
const fs::path roy_firmware = "/opt/steamvr/drivers/frame_hmd/resources/firmware/roy";
constexpr uint32_t paused_period = 1000000;
constexpr uint64_t timestamp_base = uint64_t{1} << 32;
constexpr uint8_t frequencies[] = {4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 30, 32,
    34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54, 56, 58, 60, 62, 64, 66, 68, 70, 72, 74, 76, 78};
constexpr unsigned seek_channels[] = {0, 17, 36};

bool still_running(RoyLink& link, const StockLayout& layout) {
    for (const auto& [address, bytes] : layout.code)
        if (link.bytes(address, bytes.size()) != bytes) return false;
    return true;
}

StockLayout checked(StockLayout layout) {
    require(layout.heap_base + heap_size <= stock_image::heap_end, "the stock heap has no room for the wake listener");
    return layout;
}

// The running Roy build's routines and RAM (app/stock_image.h). SteamVR programs Roy from one of
// the images it ships when it starts, so those are tried first and only confirmed against Roy:
// reading all of Roy's flash over the bit-banged SWD takes ~14 s. A cached layout is rechecked
// the same way, since SteamVR may have programmed another build since.
const StockLayout& stock_layout(RoyLink& link) {
    static std::optional<StockLayout> cached;
    if (cached && still_running(link, *cached)) return *cached;
    cached.reset();
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(roy_firmware, error)) {
        if (entry.path().extension() != ".hex") continue;
        try {
            auto layout = stock_image::discover(stock_image::from_intel_hex(contents(entry.path())));
            if (!still_running(link, layout)) continue;
            log("Roy runs " + entry.path().filename().string() + ": heap 0x" + hex(layout.heap_base)
                + ", MPSL open 0x" + hex(layout.open) + ", arch_swap return 0x" + hex(layout.swap_return));
            return cached.emplace(checked(std::move(layout)));
        } catch (const std::exception& failure) {
            log("Roy image " + entry.path().filename().string() + ": " + failure.what());
        }
    }
    log("Roy runs none of SteamVR's images; reading its flash");
    Bytes flash;
    for (uint32_t address = 0; address < flash_size; address += 0x4000)
        for (auto word : link.words(address, 0x1000)) append(flash, word);
    auto layout = stock_image::discover(flash);
    log("Roy flash: heap 0x" + hex(layout.heap_base) + ", MPSL open 0x" + hex(layout.open)
        + ", arch_swap return 0x" + hex(layout.swap_return));
    return cached.emplace(checked(std::move(layout)));
}

void claim_heap(RoyLink& link, const StockLayout& layout) {
    const auto used = link.word(layout.heap_used);
    if (used == heap_size) return;
    require(used == 0 || used == 0xb00 || used == 0x1000,
            "the stock heap is already in use (" + std::to_string(used) + " bytes)");
    link.write_words(layout.heap_used, {heap_size});
}

uint32_t watchdog_thread(RoyLink& link, const StockLayout& layout) {
    const uint32_t thread_head = layout.kernel + 0x24;
    uint32_t thread = link.word(thread_head);
    for (int i = 0; i < 32 && thread >= 0x20000000 && thread <= 0x20020000 - 0x98; ++i) {
        const auto bytes = link.bytes(thread + 0x78, 32);
        const auto end = std::find(bytes.begin(), bytes.end(), 0);
        if (std::string(bytes.begin(), end) == "wdt_thread_id") return thread;
        thread = link.word(thread + 0x74);
    }
    throw std::runtime_error("no Zephyr thread named wdt_thread_id");
}

void dispatch(RoyLink& link, const StockLayout& layout, uint32_t state) {
    // Redirect a parked watchdog thread and let it resume at arch_swap after setup.
    // Halting Roy here would interrupt the stock radio scheduler.
    const auto swap_return = layout.swap_return;
    const auto entry = layout.heap_base + code_offset - data_alias;
    const auto thread = watchdog_thread(link, layout);
    const auto psp = link.word(thread + 0x50);
    require(psp >= 0x20000000 && psp <= 0x20020000 - 0x20 && !(psp & 3),
            "watchdog thread stack is outside Roy RAM");
    const auto pc = psp + 0x18;
    require(link.word(pc) == swap_return, "wdt_thread_id is not parked in arch_swap");
    link.write_words(state + 0x1b4, {swap_return});
    link.write_words(pc, {entry});
    require(link.word(thread + 0x50) == psp, "wdt_thread_id ran during the redirect");
}

Bytes configuration(const StockLayout& layout, uint32_t host, uint16_t nonce, std::optional<int> cadence) {
    Bytes result;
    const uint32_t words[] = {
        0, 0, 0, 0, 0, 3000000, // header and keepalive timeout
        cadence ? uint32_t(*cadence) : paused_period, 4350, 200, 200, 290, 50, // timing
        3, 0, 0, 4, 1, 0x00100108, 0x01040028, host, host, // radio registers
        0x030201f0, 0x504, 0, 2, 3, 0x108421, 0xffffff, 1
    };
    for (auto value : words) append(result, value);
    const unsigned hop = (host & 0xff) % 11 + 5;
    for (auto seek : seek_channels)
        for (unsigned n = 0; n < 3; ++n) result.push_back(frequencies[(seek + n * hop) % std::size(frequencies)]);
    result.insert(result.end(), 3, 0);
    for (auto seek : seek_channels) {
        for (unsigned n = 0; n < 2; ++n) {
            const auto channel = static_cast<uint8_t>((seek + n * hop) % std::size(frequencies));
            result.insert(result.end(), {4, 16, 0, 0xf8, 0xff, 0xff, 0xff, 0xff, channel});
            append(result, nonce);
            const uint64_t timestamp = timestamp_base + 2000 * n;
            for (unsigned byte = 0; byte < 6; ++byte) result.push_back(timestamp >> (8 * byte));
            result.insert(result.end(), 3, 0);
        }
    }
    require(result.size() == 0xf8, "invalid Roy wake listener configuration size");
    result.resize(0x248);
    for (auto value : {layout.open | 1, layout.request | 1, layout.close | 1, layout.count_set | 1, layout.session_table})
        append(result, value);
    result.resize(0x280);
    return result;
}
}

WakeRadio::WakeRadio(const Bond& bond) : bond(bond), nonce(read<uint16_t>(random_bytes(2))) {}
WakeRadio::~WakeRadio() {
    if (started) {
        try { stop(); }
        catch (const std::exception& error) { log(std::string("Roy wake listener stop: ") + error.what()); }
    }
}

void WakeRadio::start(std::optional<int> cadence) {
    const auto& layout = stock_layout(link);
    claim_heap(link, layout);
    state = layout.heap_base + state_offset;
    if (link.word(state) == magic && !link.word(state + 0x190)) stop();
    const auto firmware = checkout() / "build/stock-wake.elf";
    // The probe is position-independent: load it at the same offset into this build's heap.
    link.command("load_image {" + firmware.string() + "} 0x" + hex(data_alias + layout.heap_base - linked_heap_base) + " elf");
    auto bytes = configuration(layout, bond.host, nonce, cadence);
    for (size_t offset = 0; offset < bytes.size();) {
        std::vector<uint32_t> words;
        const auto start = offset;
        for (; offset < bytes.size() && words.size() < 32; offset += 4)
            words.push_back(read<uint32_t>(bytes, offset));
        link.write_words(state + start, words);
    }
    if (!cadence) link.write_words(state + 0x244, {1});
    started = true;
    dispatch(link, layout, state);
    const double deadline = now() + 3;
    while (now() < deadline) {
        const auto setup = link.words(state, 3);
        if (setup[0] == magic) {
            period = cadence;
            return;
        }
        require(!setup[1], "Roy wake listener setup failed at step " + std::to_string(setup[1])
                + " (MPSL error " + std::to_string(static_cast<int32_t>(setup[2])) + ")");
        sleep(.02);
    }
    throw std::runtime_error("Roy wake listener did not start");
}

void WakeRadio::stop() {
    link.write_words(state + 0x0c, {1});
    const double deadline = now() + 1;
    while (now() < deadline && !link.word(state + 0x190)) sleep(.02);
    started = false;
}

void WakeRadio::set_period(std::optional<int> cadence) {
    link.write_words(state + 0x18, {cadence ? uint32_t(*cadence) : paused_period});
    link.write_words(state + 0x244, {cadence ? 0u : 1u});
    period = cadence;
}

std::optional<uint64_t> WakeRadio::identify() {
    const auto packet = link.bytes(state + 0x158, 48);
    const Bytes cipher(packet.begin() + 3, packet.begin() + 3 + std::min<unsigned>(packet[1], 45));
    const uint64_t first = timestamp_base | link.word(state + 0x23c);
    for (uint64_t delta : {4000, 2000, 6000, 0}) {
        const auto plain = decrypt(bond.network, packet[0], cipher, first + delta, nonce);
        if (!plain) continue;
        if (plain->size() < 25 || (*plain)[0] != 0 || ((*plain)[1] & 7) != 1) return {};
        return read<uint64_t>(*plain, 2);
    }
    return {};
}

WakePoll WakeRadio::poll(std::optional<int> cadence, bool reload) {
    require(!cadence || *cadence >= 4000, "Roy wake cadence must be at least 4000 µs");
    if (!started || reload) start(cadence);
    else if (period != cadence) set_period(cadence);
    link.write_words(state + 0x10, {++keepalive});
    const auto count = link.word(state + 0x148);
    WakePoll result{0, count != heard, {}};
    if (result.packet) {
        heard = count;
        result.controller = identify();
    }
    result.cycles = link.word(state + 0x128);
    return result;
}
}
