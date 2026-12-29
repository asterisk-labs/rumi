#ifndef KARU_TRANSPORT_HPP
#define KARU_TRANSPORT_HPP

#include "../config.hpp"
#include "../locator.hpp"
#include "../request_builder.hpp"
#include "curl_types.hpp"
#include "transfer.hpp"

#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace karu::transport {

struct Failure {
    karu_status status;
    std::string detail;
};

[[nodiscard]] bool ensure_sink(Transfer& transfer) noexcept;

// Store one response-body chunk at the current transfer position. Merged HTTP
// transfers write only the intersections requested by their parts; gaps are
// consumed without being staged.
void store_payload(Transfer& transfer, const void* data, std::size_t size) noexcept;

// The setup that a read and a probe share: libcurl callback sizes, the header
// list, and the options that come from the client and from the request.
[[nodiscard]] std::optional<std::size_t> callback_size(std::size_t size,
                                                       std::size_t count) noexcept;
[[nodiscard]] std::expected<Slist, std::string>
request_headers(const std::vector<std::pair<std::string, std::string>>& values,
                std::string_view range);
[[nodiscard]] std::expected<void, std::string> configure_client(CURL* easy,
                                                                const ClientOptions& options);
[[nodiscard]] std::expected<void, std::string> configure_request(CURL* easy,
                                                                 const HttpRequestOptions& options);

[[nodiscard]] std::expected<void, std::string> configure(Transfer& transfer, CURLSH* share,
                                                         const ClientOptions& options);

// Runs the checks of the first body byte on a response that had no body.
void finish_response(Transfer& transfer) noexcept;
// Keep a partial response only if the retry can request the same version.
void plan_resume(Transfer& transfer);
// Prefer the caller's condition over an ETag saved for resumption.
[[nodiscard]] std::string_view version_pin(const Transfer& transfer) noexcept;

[[nodiscard]] bool succeeded(const Transfer& transfer, CURLcode code) noexcept;
[[nodiscard]] bool retryable(const Transfer& transfer, CURLcode code) noexcept;
[[nodiscard]] Failure failure(const Transfer& transfer, CURLcode code);
[[nodiscard]] Failure timed_out(const Transfer& transfer,
                                std::string_view reason = "request timeout exceeded");
// The failure of a request that got no usable 2xx response. `url` is redacted.
[[nodiscard]] Failure request_failure(const std::string& url, long status, CURLcode code,
                                      const char* curl_error, std::string_view error_body,
                                      bool follow_redirects);

// Limit DNS and connection failures separately from server-side retries.
// Connection and request timeouts still bound how long each attempt can take.
inline constexpr int kUnreachableAttempts = 3;
[[nodiscard]] bool unreachable(CURLcode code) noexcept;

} // namespace karu::transport

#endif
