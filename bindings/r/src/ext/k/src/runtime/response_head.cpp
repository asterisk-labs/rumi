#include "response_head.hpp"

#include "../text.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <curl/curl.h>
#include <limits>
#include <memory>
#include <new>

namespace karu {

bool ErrorBody::append(std::string_view bytes) noexcept {
    const std::size_t take = std::min(text_.size() - size_, bytes.size());
    if (take > 0) {
        std::memcpy(text_.data() + size_, bytes.data(), take);
        size_ += take;
    }
    if (bytes.size() > transport::kDrainLimit - std::min(transport::kDrainLimit, received_))
        return false;
    received_ += bytes.size();
    return true;
}

void ErrorBody::clear() noexcept {
    size_ = 0;
    received_ = 0;
}

namespace transport {
namespace {

// The longest ETag that karu_object_info can report.
constexpr std::size_t kEtagLimit = 255;

bool header_name_is(std::string_view line, std::string_view name) noexcept {
    return ascii_iequal(line.substr(0, name.size()), name);
}

bool same_origin_redirect(std::string_view original, std::string_view location) noexcept {
    // Resolve the Location with the same URL implementation that follows it.
    // Besides avoiding two subtly different parsers, this correctly handles
    // colons in relative paths, queries and fragments.
    try {
        const std::string original_copy(original);
        const std::string location_copy(location);
        std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
        if (!url || curl_url_set(url.get(), CURLUPART_URL, original_copy.c_str(), 0) != CURLUE_OK) {
            return false;
        }

        using CurlText = std::unique_ptr<char, decltype(&curl_free)>;
        const auto part = [&](CURLUPart requested, unsigned flags) -> CurlText {
            char* value = nullptr;
            if (curl_url_get(url.get(), requested, &value, flags) != CURLUE_OK)
                value = nullptr;
            return CurlText(value, curl_free);
        };
        CurlText source_scheme = part(CURLUPART_SCHEME, 0);
        CurlText source_host = part(CURLUPART_HOST, 0);
        CurlText source_port = part(CURLUPART_PORT, CURLU_DEFAULT_PORT);
        if (!source_scheme || !source_host || !source_port ||
            curl_url_set(url.get(), CURLUPART_URL, location_copy.c_str(), 0) != CURLUE_OK) {
            return false;
        }

        CurlText target_scheme = part(CURLUPART_SCHEME, 0);
        CurlText target_host = part(CURLUPART_HOST, 0);
        CurlText target_port = part(CURLUPART_PORT, CURLU_DEFAULT_PORT);
        return target_scheme && target_host && target_port &&
               ascii_iequal(source_scheme.get(), target_scheme.get()) &&
               ascii_iequal(source_host.get(), target_host.get()) &&
               std::string_view(source_port.get()) == target_port.get();
    } catch (...) {
        // Allocation failure while validating a redirect must fail closed.
        return false;
    }
}

long response_status(std::string_view line) noexcept {
    // The reason phrase is optional, so the code may run up to the CRLF.
    line = trim_ascii(line);
    const std::size_t first = line.find(' ');
    if (first == std::string_view::npos)
        return 0;
    const std::size_t begin = line.find_first_not_of(' ', first);
    const std::size_t end = line.find(' ', begin);
    if (begin == std::string_view::npos)
        return 0;
    long status = 0;
    const std::string_view text = line.substr(begin, end - begin);
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), status);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? status : 0;
}

std::string_view header_value(std::string_view line, std::string_view name) noexcept {
    std::string_view value = line.substr(name.size());
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ' ||
                              value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return value;
}

// Whether a Location header would take the user's headers to another origin.
// libcurl may follow a status line that response_status could not parse, so
// that counts as a redirect.
bool blocks_redirect(std::string_view line, long status, const HttpRequestOptions& http,
                     std::string_view original_url) noexcept {
    if (!header_name_is(line, "location:") || !http.follow_redirects ||
        !http.same_origin_redirects_only || (status != 0 && (status < 300 || status >= 400))) {
        return false;
    }
    return !same_origin_redirect(original_url, header_value(line, "location:"));
}

void record_encoding(EncodingHeaders& encoding, std::string_view line) {
    // Bound storage for untrusted encoding headers.
    constexpr std::size_t kLimit = 64;
    if (header_name_is(line, "content-encoding:")) {
        encoding.content = std::string(header_value(line, "content-encoding:").substr(0, kLimit));
    } else if (header_name_is(line, "x-goog-stored-content-encoding:")) {
        encoding.stored =
            std::string(header_value(line, "x-goog-stored-content-encoding:").substr(0, kLimit));
    } else if (header_name_is(line, "warning:")) {
        // GCS still uses Warning 214 for transcoding despite RFC 9111 retiring it.
        const std::string_view value = header_value(line, "warning:");
        if (value == "214" || value.starts_with("214 "))
            encoding.transformation_warning = true;
    }
}

} // namespace

bool starts_response(std::string_view line) noexcept {
    return line.starts_with("HTTP/");
}

bool read_header(ResponseHead& head, std::string_view line, const HttpRequestOptions& http,
                 std::string_view request_url) noexcept {
    try {
        if (starts_response(line)) {
            head = {};
            head.status = response_status(line);
        } else if (blocks_redirect(line, head.status, http, request_url)) {
            head.redirect_blocked = true;
            return false;
        } else if (header_name_is(line, "content-range:")) {
            const std::string_view value = header_value(line, "content-range:");
            const auto agreed = [&head](auto parsed, const auto& earlier) {
                return !head.content_range_seen || parsed == earlier ? parsed : std::nullopt;
            };
            head.content_range = agreed(detail::parse_content_range(value), head.content_range);
            head.unsatisfied_total =
                agreed(detail::parse_unsatisfied_content_range(value), head.unsatisfied_total);
            head.content_range_seen = true;
        } else if (header_name_is(line, "x-amz-bucket-region:")) {
            head.s3_region = std::string(header_value(line, "x-amz-bucket-region:"));
        } else if (header_name_is(line, "retry-after:")) {
            head.retry_after =
                detail::retry_after_seconds(header_value(line, "retry-after:"), std::time(nullptr));
        } else if (header_name_is(line, "etag:")) {
            const std::string_view value = header_value(line, "etag:");
            if (value.size() <= kEtagLimit)
                head.etag = std::string(value);
        } else {
            record_encoding(head.encoding, line);
        }
    } catch (const std::bad_alloc&) {
        head.out_of_memory = true;
        return false;
    }
    return true;
}

namespace detail {
namespace {

std::optional<std::uint64_t> parse_u64(std::string_view text) noexcept {
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        return std::nullopt;
    return value;
}

// Range units are case-insensitive.
bool remove_bytes_unit(std::string_view& value) noexcept {
    constexpr std::string_view unit = "bytes ";
    if (!ascii_iequal(value.substr(0, unit.size()), unit))
        return false;
    value.remove_prefix(unit.size());
    return true;
}

} // namespace

std::optional<ContentRange> parse_content_range(std::string_view value) noexcept {
    if (!remove_bytes_unit(value))
        return std::nullopt;
    const auto dash = value.find('-');
    const auto slash = value.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash)
        return std::nullopt;
    const auto first = parse_u64(value.substr(0, dash));
    const auto last = parse_u64(value.substr(dash + 1, slash - dash - 1));
    if (!first || !last || *last < *first)
        return std::nullopt;
    const std::string_view total_text = value.substr(slash + 1);
    if (total_text == "*")
        return ContentRange{*first, *last, std::nullopt};
    const auto total = parse_u64(total_text);
    if (!total || *last >= *total)
        return std::nullopt;
    return ContentRange{*first, *last, total};
}

std::optional<std::uint64_t> parse_unsatisfied_content_range(std::string_view value) noexcept {
    if (!remove_bytes_unit(value) || !value.starts_with("*/"))
        return std::nullopt;
    return parse_u64(value.substr(2));
}

int retry_after_seconds(std::string_view value, std::time_t now) noexcept {
    std::int64_t seconds = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) {
        if (seconds <= 0)
            return 0;
        return static_cast<int>(std::min<std::int64_t>(seconds, std::numeric_limits<int>::max()));
    }

    std::array<char, 128> copy{};
    if (value.size() >= copy.size())
        return 0;
    std::memcpy(copy.data(), value.data(), value.size());
    const std::time_t when = curl_getdate(copy.data(), nullptr);
    if (when == static_cast<std::time_t>(-1) || when <= now)
        return 0;
    const auto delay = static_cast<std::int64_t>(when - now);
    return static_cast<int>(std::min<std::int64_t>(delay, std::numeric_limits<int>::max()));
}

} // namespace detail
} // namespace transport
} // namespace karu
