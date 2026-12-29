#ifndef KARU_CURL_OPTIONS_HPP
#define KARU_CURL_OPTIONS_HPP

#include "request.hpp"
#include "runtime/curl_types.hpp"

#include <curl/curl.h>
#include <expected>
#include <string>
#include <string_view>

// The libcurl setup that object requests and credential requests share.
namespace karu {

// Names the option that libcurl refused.
[[nodiscard]] std::string option_error(CURLoption option, CURLcode code);

// Sets option and value pairs, and stops at the first one that libcurl refuses.
template <typename Value, typename... Rest>
[[nodiscard]] std::expected<void, std::string> set_options(CURL* easy, CURLoption option,
                                                           Value value, Rest... rest) {
    if (const CURLcode code = curl_easy_setopt(easy, option, value); code != CURLE_OK)
        return std::unexpected(option_error(option, code));
    if constexpr (sizeof...(rest) == 0)
        return {};
    else
        return set_options(easy, rest...);
}

// Never leave HTTP, not even on a redirect.
[[nodiscard]] std::expected<void, std::string> restrict_to_http(CURL* easy);

// HTTP version, CA certificates, proxy and user agent. Redirects are left out: a
// credential request never follows one.
[[nodiscard]] std::expected<void, std::string>
apply_connection_options(CURL* easy, const HttpRequestOptions& options);

// False when libcurl is out of memory; the list is then unchanged.
[[nodiscard]] bool append_header(Slist& headers, std::string_view name, std::string_view value);

// How the running libcurl finds CA certificates.
struct CurlCaSupport {
    unsigned version = 0;
    std::string_view tls;
    bool default_ca_path = false;
    bool default_bundle = false;
    bool hashed_ca_directory = false;
};

enum class CaDefault { none, directory, bundle };

[[nodiscard]] bool has_hashed_certificates(const char* path);
[[nodiscard]] const CurlCaSupport& running_curl_ca_support();
[[nodiscard]] CaDefault ca_default_to_clear(const HttpRequestOptions& options,
                                            const CurlCaSupport& curl) noexcept;

} // namespace karu

#endif
