#ifndef KARU_HTTP_RESPONSE_HPP
#define KARU_HTTP_RESPONSE_HPP

#include "response_head.hpp"
#include "transport.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>

namespace karu::transport::detail {

[[nodiscard]] std::string summarize(std::string_view body);
[[nodiscard]] karu_status status_for_http(long status) noexcept;
[[nodiscard]] bool transient(CURLcode code, long status) noexcept;
[[nodiscard]] std::string s3_region(std::string_view body);
// The region that an S3 error names, when it is another one than `hint`; else empty.
[[nodiscard]] std::string corrected_region(Backend backend, const ResponseHead& head,
                                           std::string_view error_body, std::string_view hint);
// S3 answers 400 RequestTimeout when a request took too long to arrive.
[[nodiscard]] bool server_timed_out(long status, std::string_view error_body) noexcept;
// Whether the 206 answers the transfer, ending where it does or at the object's end.
[[nodiscard]] bool answers(const Transfer& transfer) noexcept;
// A 200 carries the whole object. Some caches label a stored partial body that way,
// so a Content-Range has to describe the whole object too.
[[nodiscard]] bool mislabelled_partial(const ResponseHead& head) noexcept;
[[nodiscard]] bool is_strong_etag(std::string_view value) noexcept;
// The tag itself when it is strong, else empty. Only a strong tag names one version.
[[nodiscard]] std::string_view strong_etag(std::string_view value) noexcept;
// Whether a response with this ETag cannot be the version `pin` names. A proxy may
// weaken a tag without changing the object, so W/"v1" does not contradict "v1".
[[nodiscard]] bool contradicts_pin(std::string_view etag, std::string_view pin) noexcept;
// What libcurl says about a failed attempt, without the URLs it may quote.
[[nodiscard]] std::string curl_message(const char* detail, CURLcode code);
// ": HTTP <status>", with the start of the server's explanation.
[[nodiscard]] std::string http_error(long status, std::string_view body);
[[nodiscard]] bool credentials_expired(Backend backend, long status,
                                       std::string_view body) noexcept;
[[nodiscard]] bool credentials_expired(const Transfer& transfer) noexcept;
[[nodiscard]] std::chrono::milliseconds retry_delay(int attempt, int retry_after,
                                                    std::mt19937& random);
// Whether the headers report a transformation of the stored bytes.
[[nodiscard]] bool transformed(const EncodingHeaders& encoding) noexcept;
[[nodiscard]] std::string transformation_detail(std::string_view url,
                                                const EncodingHeaders& encoding);

} // namespace karu::transport::detail

#endif
