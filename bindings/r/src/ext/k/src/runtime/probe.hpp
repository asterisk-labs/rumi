#ifndef KARU_PROBE_HPP
#define KARU_PROBE_HPP

#include "transport.hpp"

#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <expected>
#include <span>
#include <string>
#include <string_view>

// Ranged reads on the calling thread, for sizes and for the ends of an object.
namespace karu::transport {

// Absolute offsets. A suffix asks for the last `length` bytes of the object.
struct ByteRange {
    std::uint64_t first = 0;
    std::uint64_t length = 0;
    bool suffix = false;
};

// Counters collected by a synchronous ranged probe. Keep these aligned with
// the transfer counters exposed by karu_batch_stats.
struct RangeStats {
    std::uint64_t received_bytes = 0;
    std::uint64_t retries = 0;
    std::uint64_t throttled = 0;
    std::uint64_t new_connections = 0;
    std::uint64_t resumed = 0;
    std::uint64_t credential_refreshes = 0;
};

struct RangeReply {
    std::uint64_t total = 0;
    // The bytes stored at the destination start at this offset. They are all the
    // object has in the range, never fewer.
    std::uint64_t first = 0;
    std::uint64_t got = 0;
    // Strong entity tag with its quotes, or empty.
    std::string etag;
    // The server ignored or refused the suffix, so the tail was not stored.
    bool suffix_ignored = false;
    RangeStats stats{};
};

// One ranged GET with the retries, corrections and deadline of a read. The
// destination holds range.length bytes. An absolute range may reach past the
// object, and a suffix may be longer than it.
[[nodiscard]] std::expected<RangeReply, Failure>
get_range(const Locator& locator, CURL* easy, CURLSH* share, RequestBuilder& request_builder,
          const ClientOptions& options, const ByteRange& range, std::span<std::byte> destination,
          std::string_view if_match = {});

struct ObjectInfo {
    std::uint64_t size = 0;
    // Strong entity tag with its quotes, or empty.
    std::string etag;
};

[[nodiscard]] std::expected<ObjectInfo, Failure> object_info(const Locator& locator, CURL* easy,
                                                             CURLSH* share,
                                                             RequestBuilder& request_builder,
                                                             const ClientOptions& options);

} // namespace karu::transport

#endif
