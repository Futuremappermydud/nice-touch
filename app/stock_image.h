#pragma once
#include "common.h"

// Finds the stock Roy firmware routines and RAM that roy/stock_probe.c relies on.
//
// SteamVR ships more than one Roy build (roy_dongle_fw.hex, and roy_dongle_fw_beta.hex for
// the beta firmware manifest), and every build moves code and RAM. Each routine is found by
// its instructions with call offsets and literal pools masked, and must match exactly once.
// Addresses are then read from the routines themselves: never assumed from one build.
namespace nt {

struct StockLayout {
    uint32_t open, request, close, count_set; // MPSL timeslot API, Thumb bit clear
    uint32_t session_table;                    // MPSL session count (byte) and records pointer
    uint32_t heap_used, heap_base;             // the stock sbrk: bytes handed out, and where from
    uint32_t kernel;                           // Zephyr _kernel
    uint32_t swap_return;                      // arch_swap after PendSV switches back
    // Every matched routine, for a cheap recheck against Roy's flash.
    std::vector<std::pair<uint32_t, Bytes>> code;
};

namespace stock_image {
constexpr uint32_t heap_end = 0x20020000;
constexpr uint32_t ram_start = 0x20000000;

struct Pattern {
    const char* name;
    // Hex bytes; ".." matches any byte (call offsets, literal pool offsets that vary).
    const char* bytes;
};

// From the stock build (roy_dongle_fw.hex, flash offsets in comments); checked to match the
// beta build too.
constexpr Pattern open_pattern{"MPSL session open", // 0x10580
    "2de9f0410e46050004d0........074600240be06ff01500bde8f0812046........90f8260030b1641ce4b2bc42f5d3"};
constexpr Pattern request_pattern{"MPSL timeslot request", // 0x18948
    "2de9f0410d46........040008d094f826006ff02206012806d0022811d103e06ff00100bde8f081"};
constexpr Pattern close_pattern{"MPSL session close", // 0x189be
    "10b50446........010005d091f824006ff0220278b902e06ff0010010bd91f8260040b1"};
constexpr Pattern count_set_pattern{"MPSL session count", // 0x18a00
    "2de9f0410e460746........054600240be02046........90f8260018b14ff0ff30bde8f081641ce4b2ac42f1d3082e"};
constexpr Pattern heap_pattern{"stock sbrk", // 0x20c6c: push; ldr r4,=used; ...; ldr r0,=base
    "10b5074c2368c2180648c0f1005101f500318a423abf2260c0184ff0ff3010bd"};
constexpr Pattern swap_pattern{"Zephyr arch_swap", // 0x204f8
    "0a4a0b4993680968c3f8b0100949c3f8ac004b6843f080534b60002383f31188bff36f8f9368d3f8b0007047"};

inline std::pair<Bytes, std::vector<bool>> parse(const Pattern& pattern) {
    const std::string_view text(pattern.bytes);
    Bytes bytes;
    std::vector<bool> fixed;
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        const bool any = text.substr(i, 2) == "..";
        bytes.push_back(any ? 0 : unhex(text.substr(i, 2)).front());
        fixed.push_back(!any);
    }
    return {bytes, fixed};
}

inline uint32_t find(const Bytes& image, const Pattern& pattern) {
    const auto [bytes, fixed] = parse(pattern);
    std::vector<uint32_t> hits;
    for (size_t at = 0; at + bytes.size() <= image.size(); at += 2) {
        size_t i = 0;
        while (i < bytes.size() && (!fixed[i] || image[at + i] == bytes[i])) ++i;
        if (i == bytes.size()) hits.push_back(at);
    }
    require(!hits.empty(), std::string("this Roy firmware build has no ") + pattern.name);
    require(hits.size() == 1, std::string("this Roy firmware build has ") + std::to_string(hits.size())
            + " candidates for " + pattern.name);
    return hits.front();
}

inline uint16_t half(const Bytes& image, uint32_t at) { return read<uint16_t>(image, at); }

// Target of the Thumb-2 BL at `at`.
inline uint32_t call_target(const Bytes& image, uint32_t at) {
    const uint32_t first = half(image, at), second = half(image, at + 2);
    require((first & 0xf800) == 0xf000 && (second & 0xd000) == 0xd000, "expected a BL at 0x" + hex(at));
    const uint32_t s = (first >> 10) & 1;
    const uint32_t i1 = !(((second >> 13) & 1) ^ s), i2 = !(((second >> 11) & 1) ^ s);
    uint32_t offset = (s << 24) | (i1 << 23) | (i2 << 22) | ((first & 0x3ff) << 12) | ((second & 0x7ff) << 1);
    if (s) offset |= 0xfe000000;
    return at + 4 + offset;
}

// Word loaded by the 16-bit Thumb `ldr rN, [pc, #imm]` at `at`.
inline uint32_t literal(const Bytes& image, uint32_t at, unsigned reg) {
    const uint32_t instruction = half(image, at);
    require(instruction >> 8 == (0x48u | reg), "expected ldr r" + std::to_string(reg) + ", [pc] at 0x" + hex(at));
    return read<uint32_t>(image, ((at + 4) & ~3u) + 4 * (instruction & 0xff));
}

// The MPSL getter `ldr r0, =table; ldrb r0, [r0]; bx lr` both open and count_set call first.
inline uint32_t session_table(const Bytes& image, uint32_t getter) {
    require(getter + 6 <= image.size() && half(image, getter + 2) == 0x7800 && half(image, getter + 4) == 0x4770,
            "unexpected MPSL session count getter at 0x" + hex(getter));
    return literal(image, getter, 0);
}

inline bool in_ram(uint32_t address) { return address >= ram_start && address < heap_end; }

// Flat image from address 0 of an Intel HEX file (the form SteamVR ships Roy firmware in).
inline Bytes from_intel_hex(const std::string& text, uint32_t limit = 0x100000) {
    Bytes image;
    uint32_t base = 0;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        if (line.empty()) continue;
        require(line[0] == ':', "invalid Intel HEX line");
        const auto record = unhex(std::string_view(line).substr(1));
        require(record.size() >= 5 && record.size() == record[0] + 5u, "invalid Intel HEX record");
        uint8_t sum = 0;
        for (auto byte : record) sum += byte;
        require(sum == 0, "Intel HEX checksum mismatch");
        const uint32_t offset = record[1] << 8 | record[2];
        const auto type = record[3];
        if (type == 0) {
            const auto at = base + offset;
            if (at >= limit) continue; // UICR and other non-code regions
            if (image.size() < at + record[0]) image.resize(at + record[0], 0xff);
            std::copy(record.begin() + 4, record.end() - 1, image.begin() + at);
        } else if (type == 1) {
            break;
        } else if (type == 2 || type == 4) {
            require(record[0] == 2, "invalid Intel HEX address record");
            base = uint32_t(record[4] << 8 | record[5]) << (type == 4 ? 16 : 4);
        }
    }
    return image;
}

inline StockLayout discover(const Bytes& image) {
    StockLayout layout{};
    const std::pair<const Pattern*, uint32_t*> routines[] = {
        {&open_pattern, &layout.open}, {&request_pattern, &layout.request}, {&close_pattern, &layout.close},
        {&count_set_pattern, &layout.count_set}};
    for (auto [pattern, address] : routines) {
        *address = find(image, *pattern);
        const auto length = parse(*pattern).first.size();
        layout.code.emplace_back(*address, Bytes(image.begin() + *address, image.begin() + *address + length));
    }
    const auto from_open = call_target(image, layout.open + 0x0a);
    const auto from_count = call_target(image, layout.count_set + 0x08);
    require(from_open == from_count, "MPSL open and session count disagree on the session table");
    layout.session_table = session_table(image, from_open);
    require(in_ram(layout.session_table), "MPSL session table outside RAM");

    const auto heap = find(image, heap_pattern);
    layout.heap_used = literal(image, heap + 2, 4);
    layout.heap_base = literal(image, heap + 8, 0);
    require(in_ram(layout.heap_used) && in_ram(layout.heap_base) && !(layout.heap_base & 3),
            "stock sbrk points outside RAM");
    const auto swap = find(image, swap_pattern);
    layout.kernel = literal(image, swap, 2);
    layout.swap_return = swap + 0x24;
    require(in_ram(layout.kernel), "Zephyr _kernel outside RAM");
    for (auto [pattern, at] : {std::pair{&heap_pattern, heap}, std::pair{&swap_pattern, swap}}) {
        const auto length = parse(*pattern).first.size();
        // Include the literal pool, so a recheck also catches changed RAM addresses.
        layout.code.emplace_back(at, Bytes(image.begin() + at, image.begin() + at + length + 0x10));
    }
    return layout;
}
}
}
