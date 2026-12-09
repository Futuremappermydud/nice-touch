#pragma once

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nt {
constexpr char release_repo[] = "Futuremappermydud/nice-touch";
constexpr char release_asset[] = "nice-touch-linux-arm64.tar.gz";

// Release tags are dotted numbers with an optional leading v ("1.2.0", "v1.2"). Anything else, such as a
// development build's "dev-…" or a pre-release suffix, has no version and is never updated to or from.
inline std::optional<std::vector<unsigned long>> version_parts(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    std::vector<unsigned long> parts;
    while (true) {
        const auto end = text.find('.');
        const auto part = text.substr(0, end);
        if (part.empty() || part.size() > 9 || part.find_first_not_of("0123456789") != std::string_view::npos) return {};
        parts.push_back(std::stoul(std::string(part)));
        if (end == std::string_view::npos) return parts;
        text.remove_prefix(end + 1);
    }
}

inline bool newer_version(std::string_view latest, std::string_view installed) {
    auto a = version_parts(latest), b = version_parts(installed);
    if (!a || !b) return false;
    const auto size = std::max(a->size(), b->size());
    a->resize(size);
    b->resize(size);
    return *a > *b;
}

// The installer passes a tag straight into a download URL.
inline bool safe_tag(std::string_view tag) {
    return !tag.empty() && tag.size() <= 64 && tag.front() != '-' && tag.front() != '.'
        && tag.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == std::string_view::npos;
}
}  // namespace nt
