#ifndef KARU_LOCATOR_HPP
#define KARU_LOCATOR_HPP

#include "text.hpp"
#include "uri.hpp"

#include <cstdint>
#include <string>

struct karu_locator {
    karu::Resolved resolved;
};

namespace karu {

using Locator = ::karu_locator;

// The locator as messages may show it.
[[nodiscard]] inline std::string shown_uri(const Resolved& resolved) {
    return resolved.backend == Backend::Http ? redact_url(resolved.canonical_uri)
                                             : resolved.canonical_uri;
}

// How much of an object of `total` bytes the locator shows.
[[nodiscard]] inline std::uint64_t visible_size(const Resolved& resolved,
                                                std::uint64_t total) noexcept {
    if (resolved.window_length != TO_END)
        return resolved.window_length;
    return total > resolved.window_offset ? total - resolved.window_offset : 0;
}

// The message of KARU_ERR_RANGE when an object ends inside a requested range.
[[nodiscard]] inline std::string ended_early(const Resolved& resolved, std::uint64_t end,
                                             std::uint64_t first, std::uint64_t length) {
    return concat(shown_uri(resolved), ": object ended at byte ", end, " while reading [", first,
                  ", +", length, ")");
}

} // namespace karu

#endif
