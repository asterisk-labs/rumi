#ifndef KARU_TRANSFER_HPP
#define KARU_TRANSFER_HPP

#include "../buffer.hpp"
#include "../locator.hpp"
#include "../request.hpp"
#include "batch.hpp"
#include "curl_types.hpp"
#include "deadline.hpp"
#include "response_head.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace karu {

struct Request {
    const Locator* locator = nullptr;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    void* buffer = nullptr;
    void* tag = nullptr;
    std::string if_match;
    // Set by downloads: every response must describe an object of this size.
    std::optional<std::uint64_t> object_size = std::nullopt;
};

struct Part {
    std::uint64_t relative_offset = 0;
    std::uint64_t length = 0;
    void* buffer = nullptr;
    void* tag = nullptr;
    OwnedBuffer owned_buffer;
};

struct HttpBuffers {
    ErrorBody error_body;
    // What libcurl writes about a failed attempt.
    std::array<char, CURL_ERROR_SIZE> error{};
};

// How far the body of one response has come.
struct ResponseBody {
    // accepted is the verdict of accept_body(), once checked is set.
    bool checked = false;
    bool accepted = false;
    // Why accept_body() refused it: another version of the object, an object that
    // no longer has the size a download started with, or a server that ignored
    // Range for an offset beyond the fallback limit.
    bool version_changed = false;
    bool size_changed = false;
    bool fallback_rejected = false;

    std::int64_t announced_length = -1;
    // Bytes still to drop before the first requested one, when Range was ignored.
    std::uint64_t skip = 0;
    // Bytes of the body that are dropped or stored, out of announced_length.
    std::uint64_t needed = 0;
    // Every requested byte has arrived.
    bool satisfied = false;
};

// Request and response state that only HTTP transfers use. Local reads never
// allocate it, so a batch of local ranges costs a fraction of the memory.
struct HttpExchange {
    // Rebuilt for every attempt after the byte range is known. This keeps
    // renewable credentials and signatures out of the locator.
    std::string request_url;
    std::string request_range;
    std::vector<std::pair<std::string, std::string>> request_headers;
    std::unique_ptr<HttpRequestOptions> http;
    std::string region_hint;
    ResolvedCredentials credentials;
    bool credentials_ready = false;

    // Reset for every response, see reset_response().
    ResponseHead head;
    ResponseBody body;
    std::unique_ptr<HttpBuffers> buffers;

    // Bytes kept from interrupted attempts. A strong ETag pins them to one
    // version of the object: resume_etag, when the caller gave no if_match.
    std::uint64_t resumed = 0;
    std::string resume_etag;

    std::uint64_t range_fallback_limit = 0;
    bool region_retried = false;
    bool credentials_retried = false;
    int attempt = 0;
    // Attempts that failed to resolve the host or to connect to it.
    int unreachable_attempts = 0;
    RequestDeadline deadline;
    RequestDeadline::Clock::time_point lookup_started;
};

struct Transfer {
    BatchCore* batch = nullptr;
    std::shared_ptr<const Locator> locator;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::vector<Part> parts;
    std::string if_match;
    std::optional<std::uint64_t> object_size;

    bool scattered = false;
    std::byte* sink = nullptr;
    std::vector<std::byte> scratch;
    std::size_t scatter_cursor = 0;
    std::uint64_t received = 0;

    // Set by the planner for every backend except local files.
    std::unique_ptr<HttpExchange> exchange;

    Easy easy;
    Slist headers;
    // The host's addresses from HostResolver, for CURLOPT_RESOLVE.
    Slist resolve;

    [[nodiscard]] const std::string& url() const noexcept {
        assert(exchange);
        return exchange->request_url;
    }
};

} // namespace karu

#endif
