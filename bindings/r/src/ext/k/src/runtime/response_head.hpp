#ifndef KARU_RESPONSE_HEAD_HPP
#define KARU_RESPONSE_HEAD_HPP

#include "../request.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>

namespace karu {

// A transformed body may no longer use the stored object's byte offsets.
struct EncodingHeaders {
    std::string content;
    std::string stored;
    bool transformation_warning = false;
};

// The bytes a 206 carries, and the object's size when the server knows it.
struct ContentRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::optional<std::uint64_t> total;

    [[nodiscard]] std::uint64_t length() const noexcept { return last - first + 1; }
    bool operator==(const ContentRange&) const = default;
};

// What the status line and the headers of one response say.
struct ResponseHead {
    long status = 0;
    // Empty when Content-Range is malformed, or repeated with another value.
    bool content_range_seen = false;
    std::optional<ContentRange> content_range{};
    // The size of the object, from the Content-Range of a 416.
    std::optional<std::uint64_t> unsatisfied_total{};
    // As received, weak or strong.
    std::string etag{};
    std::string s3_region{};
    int retry_after = 0;
    EncodingHeaders encoding{};
    // Why reading the headers stopped the transfer.
    bool redirect_blocked = false;
    bool out_of_memory = false;
};

// The start of an error response's body, kept for the message.
class ErrorBody {
  public:
    // False once the rest is too long to be worth receiving.
    [[nodiscard]] bool append(std::string_view bytes) noexcept;
    void clear() noexcept;
    [[nodiscard]] std::string_view text() const noexcept { return {text_.data(), size_}; }

  private:
    std::array<char, 4u << 10> text_{};
    std::size_t size_ = 0;
    std::uint64_t received_ = 0;
};

namespace transport {

// Finishing a small unwanted body keeps the connection reusable. Larger ones
// are cut short rather than wasting bandwidth.
inline constexpr std::uint64_t kDrainLimit = 256u << 10;

// libcurl passes the headers of every response of a request, such as redirects
// and interim responses. Each one starts with a status line.
[[nodiscard]] bool starts_response(std::string_view line) noexcept;

// Adds one line to the head of its response. False stops the transfer.
[[nodiscard]] bool read_header(ResponseHead& head, std::string_view line,
                               const HttpRequestOptions& http,
                               std::string_view request_url) noexcept;

namespace detail {

// "bytes first-last/total" or "bytes first-last/*".
[[nodiscard]] std::optional<ContentRange> parse_content_range(std::string_view value) noexcept;
// The total of "bytes */total", from a 416 response.
[[nodiscard]] std::optional<std::uint64_t>
parse_unsatisfied_content_range(std::string_view value) noexcept;
[[nodiscard]] int retry_after_seconds(std::string_view value, std::time_t now) noexcept;

} // namespace detail
} // namespace transport
} // namespace karu

#endif
