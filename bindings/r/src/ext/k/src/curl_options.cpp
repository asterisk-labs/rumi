#include "curl_options.hpp"

#include "text.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <memory>
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <system_error>

namespace karu {
namespace {

long curl_http_version(HttpVersion version) noexcept {
    switch (version) {
    case HttpVersion::Automatic:
        return CURL_HTTP_VERSION_NONE;
    case HttpVersion::Http2Tls:
        return CURL_HTTP_VERSION_2TLS;
    case HttpVersion::Http2PriorKnowledge:
        return CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE;
    case HttpVersion::Http1_1:
        return CURL_HTTP_VERSION_1_1;
    }
    return CURL_HTTP_VERSION_1_1;
}

} // namespace

std::string option_error(CURLoption option, CURLcode code) {
    const curl_easyoption* details = curl_easy_option_by_id(option);
    return details != nullptr
               ? concat("CURLOPT_", details->name, ": ", curl_easy_strerror(code))
               : concat("curl option ", static_cast<long>(option), ": ", curl_easy_strerror(code));
}

std::expected<void, std::string> restrict_to_http(CURL* easy) {
#if LIBCURL_VERSION_NUM >= 0x075500
    return set_options(easy, CURLOPT_PROTOCOLS_STR, "http,https", CURLOPT_REDIR_PROTOCOLS_STR,
                       "http,https");
#else
    constexpr long protocols = CURLPROTO_HTTP | CURLPROTO_HTTPS;
    return set_options(easy, CURLOPT_PROTOCOLS, protocols, CURLOPT_REDIR_PROTOCOLS, protocols);
#endif
}

std::expected<void, std::string> apply_connection_options(CURL* easy,
                                                          const HttpRequestOptions& options) {
    if (auto set = set_options(easy, CURLOPT_HTTP_VERSION, curl_http_version(options.version));
        !set) {
        return set;
    }
    // An empty value keeps libcurl's own default.
    for (const auto& [option, value] :
         {std::pair(CURLOPT_CAINFO, &options.ca_bundle),
          std::pair(CURLOPT_CAPATH, &options.ca_path), std::pair(CURLOPT_PROXY, &options.proxy),
          std::pair(CURLOPT_PROXYUSERPWD, &options.proxy_user_password),
          std::pair(CURLOPT_USERAGENT, &options.user_agent)}) {
        if (value->empty())
            continue;
        if (auto set = set_options(easy, option, value->c_str()); !set)
            return set;
    }
    switch (ca_default_to_clear(options, running_curl_ca_support())) {
    case CaDefault::directory:
        return set_options(easy, CURLOPT_CAPATH, static_cast<char*>(nullptr));
    case CaDefault::bundle:
        return set_options(easy, CURLOPT_CAINFO, static_cast<char*>(nullptr));
    case CaDefault::none:
        break;
    }
    return {};
}

bool append_header(Slist& headers, std::string_view name, std::string_view value) {
    const std::string line = concat(name, ": ", value);
    curl_slist* appended = curl_slist_append(headers.get(), line.c_str());
    if (appended == nullptr)
        return false;
    // The list keeps its head once it has one.
    static_cast<void>(headers.release());
    headers.reset(appended);
    return true;
}

bool has_hashed_certificates(const char* path) {
    if (path == nullptr)
        return false;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end;
         entry.increment(error)) {
        const std::string name = entry->path().filename().string();
        if (name.size() != 10 || name[8] != '.' || name[9] != '0' ||
            !std::all_of(name.begin(), name.begin() + 8, ascii_xdigit))
            continue;
        if (!entry->is_regular_file(error) || error) {
            error.clear();
            continue;
        }
        std::unique_ptr<BIO, decltype(&BIO_free)> file(
            BIO_new_file(entry->path().string().c_str(), "r"), BIO_free);
        if (!file)
            continue;
        std::unique_ptr<X509, decltype(&X509_free)> certificate(
            PEM_read_bio_X509(file.get(), nullptr, nullptr, nullptr), X509_free);
        unsigned long hash = 0;
        std::from_chars(name.data(), name.data() + 8, hash, 16);
        if (certificate && X509_subject_name_hash(certificate.get()) == hash)
            return true;
    }
    return false;
}

const CurlCaSupport& running_curl_ca_support() {
    static const CurlCaSupport support = [] {
        CurlCaSupport result;
        const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
        if (info == nullptr)
            return result;
        result.version = info->version_num;
        result.tls = info->ssl_version != nullptr ? info->ssl_version : "";
        result.default_ca_path = info->capath != nullptr;
        std::error_code error;
        result.default_bundle =
            info->cainfo != nullptr && std::filesystem::is_regular_file(info->cainfo, error);
        result.hashed_ca_directory =
            info->capath != nullptr && has_hashed_certificates(info->capath);
        return result;
    }();
    return support;
}

// A hashed directory loads certificates on demand. An explicit bundle uses
// libcurl's CA cache instead, which requires clearing the default directory.
CaDefault ca_default_to_clear(const HttpRequestOptions& options,
                              const CurlCaSupport& curl) noexcept {
    const bool openssl = curl.tls.starts_with("OpenSSL/") || curl.tls.starts_with("LibreSSL/") ||
                         curl.tls.starts_with("BoringSSL") || curl.tls.starts_with("AWS-LC/") ||
                         curl.tls.starts_with("quictls/");
    if (!openssl || !options.ca_path.empty())
        return CaDefault::none;
    const bool configured_bundle = !options.ca_bundle.empty() && !options.system_ca_bundle;
    if (!configured_bundle && curl.hashed_ca_directory)
        return CaDefault::bundle;
    if (curl.version >= 0x075700 && curl.default_ca_path &&
        (!options.ca_bundle.empty() || curl.default_bundle)) {
        return CaDefault::directory;
    }
    return CaDefault::none;
}

} // namespace karu
