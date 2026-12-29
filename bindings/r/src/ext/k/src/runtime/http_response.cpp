#include "http_response.hpp"

#include "../backends/s3_signing.hpp"
#include "../text.hpp"

#include <algorithm>
#include <optional>

namespace karu::transport {
namespace detail {

namespace {

constexpr std::size_t kErrorSummaryLimit = 200;
constexpr int kMaximumRetryAfterSeconds = 60;

std::string_view coding(std::string_view value) noexcept {
    return value.empty() ? std::string_view("identity") : value;
}

bool same_coding(std::string_view left, std::string_view right) noexcept {
    return ascii_iequal(coding(left), coding(right));
}

// A 206 body that ended cleanly before its Content-Range did. It is retried
// like a connection cut short (CURLE_PARTIAL_FILE).
bool short_partial_body(const Transfer& transfer, CURLcode code) noexcept {
    const HttpExchange& exchange = *transfer.exchange;
    return code == CURLE_OK && exchange.body.accepted && exchange.head.status == 206 &&
           transfer.received - exchange.resumed < exchange.head.content_range->length();
}

} // namespace

std::string summarize(std::string_view body) {
    std::string result;
    result.reserve(std::min(body.size(), kErrorSummaryLimit));
    bool pending_space = false;
    for (const char character : body) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte <= ' ') {
            pending_space = true;
            continue;
        }
        // Stop before a UTF-8 sequence that would not fit whole.
        const std::size_t sequence = byte >= 0xf0 ? 4 : byte >= 0xe0 ? 3 : byte >= 0xc0 ? 2 : 1;
        const std::size_t space = pending_space && !result.empty() ? 1 : 0;
        if (result.size() + space + sequence > kErrorSummaryLimit)
            break;
        if (space != 0)
            result.push_back(' ');
        pending_space = false;
        result.push_back(character);
    }
    return result;
}

karu_status status_for_http(long status) noexcept {
    if (status == 401 || status == 403)
        return KARU_ERR_AUTH;
    if (status == 404)
        return KARU_ERR_NOT_FOUND;
    if (status == 412)
        return KARU_ERR_PRECONDITION;
    if (status == 416)
        return KARU_ERR_RANGE;
    return KARU_ERR_HTTP;
}

bool transient(CURLcode code, long status) noexcept {
    switch (code) {
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_COULDNT_CONNECT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
        return true;
    default:
        // 501 and 505 refuse the request itself, and a retry sends the same one.
        return status == 408 || status == 425 || status == 429 ||
               (status >= 500 && status < 600 && status != 501 && status != 505);
    }
}

std::string s3_region(std::string_view body) {
    constexpr std::string_view open = "<Region>";
    constexpr std::string_view close = "</Region>";
    const std::size_t first = body.find(open);
    if (first == std::string_view::npos)
        return {};
    const std::size_t begin = first + open.size();
    const std::size_t end = body.find(close, begin);
    return end == std::string_view::npos ? std::string{}
                                         : std::string(body.substr(begin, end - begin));
}

std::string corrected_region(Backend backend, const ResponseHead& head, std::string_view error_body,
                             std::string_view hint) {
    if (backend != Backend::S3 || head.status < 300)
        return {};
    std::string region = head.s3_region.empty() ? s3_region(error_body) : head.s3_region;
    if (region == hint || !backends::valid_aws_region(region))
        return {};
    return region;
}

bool server_timed_out(long status, std::string_view error_body) noexcept {
    return status == 400 && error_body.contains("RequestTimeout");
}

bool answers(const Transfer& transfer) noexcept {
    const auto& range = transfer.exchange->head.content_range;
    if (!range || range->first != transfer.offset + transfer.exchange->resumed)
        return false;
    const std::uint64_t requested_last = transfer.offset + transfer.length - 1;
    return range->last == requested_last ||
           (range->last < requested_last && range->total && range->last + 1 == *range->total);
}

bool mislabelled_partial(const ResponseHead& head) noexcept {
    if (head.status != 200 || !head.content_range_seen)
        return false;
    const auto& range = head.content_range;
    return !range || range->first != 0 || !range->total || range->last + 1 != *range->total;
}

bool is_strong_etag(std::string_view value) noexcept {
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        return false;
    value.remove_prefix(1);
    value.remove_suffix(1);
    return std::ranges::all_of(value,
                               [](unsigned char c) { return c >= 0x21 && c != '"' && c != 0x7f; });
}

std::string_view strong_etag(std::string_view value) noexcept {
    return is_strong_etag(value) ? value : std::string_view{};
}

bool contradicts_pin(std::string_view etag, std::string_view pin) noexcept {
    if (etag.starts_with("W/"))
        etag.remove_prefix(2);
    return is_strong_etag(pin) && is_strong_etag(etag) && etag != pin;
}

std::string curl_message(const char* detail, CURLcode code) {
    return redact_urls(detail[0] != '\0' ? detail : curl_easy_strerror(code));
}

std::string http_error(long status, std::string_view body) {
    std::string message = concat(": HTTP ", status);
    if (const std::string summary = summarize(redact_urls(body)); !summary.empty())
        message += ": " + summary;
    return message;
}

bool credentials_expired(Backend backend, long status, std::string_view body) noexcept {
    if (status == 401 &&
        (backend == Backend::Gcs || backend == Backend::Azure || backend == Backend::Source)) {
        return true;
    }
    // Azure answers 403 to an expired SAS token.
    if (backend == Backend::Azure)
        return status == 403 && body.contains("<Code>AuthenticationFailed</Code>");
    // AWS answers 400 to an expired token, and other S3 servers 403.
    if ((status != 400 && status != 403) ||
        (backend != Backend::S3 && backend != Backend::Source)) {
        return false;
    }
    return body.contains("<Code>ExpiredToken</Code>") ||
           body.contains("<Code>InvalidToken</Code>") ||
           body.contains("<Code>RequestExpired</Code>");
}

bool credentials_expired(const Transfer& transfer) noexcept {
    return credentials_expired(transfer.locator->resolved.backend, transfer.exchange->head.status,
                               transfer.exchange->buffers->error_body.text());
}

std::chrono::milliseconds retry_delay(int attempt, int retry_after, std::mt19937& random) {
    const int requested = std::clamp(retry_after, 0, kMaximumRetryAfterSeconds);
    if (requested > 0) {
        std::uniform_int_distribution<int> jitter(0, 1000);
        return std::chrono::seconds(requested) + std::chrono::milliseconds(jitter(random));
    }
    const int base = 100 << std::clamp(attempt, 0, 6);
    std::uniform_int_distribution<int> jitter(0, base);
    return std::chrono::milliseconds(base + jitter(random));
}

bool transformed(const EncodingHeaders& encoding) noexcept {
    return encoding.transformation_warning ||
           (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored));
}

std::string transformation_detail(std::string_view url, const EncodingHeaders& encoding) {
    if (!encoding.stored.empty() && encoding.content.empty()) {
        return concat(url, ": the server decoded an object stored with Content-Encoding ",
                      encoding.stored,
                      " (GCS decompressive transcoding), so the body is not the stored bytes; "
                      "read it through gs://");
    }
    if (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored)) {
        return concat(url, ": the server sent Content-Encoding ", encoding.content,
                      " for an object stored as ", coding(encoding.stored),
                      ", so the body is not the stored bytes");
    }
    return concat(url, ": the response carries Warning 214 (transformation applied), so the "
                       "body is not the stored bytes");
}

} // namespace detail

bool succeeded(const Transfer& transfer, CURLcode code) noexcept {
    const HttpExchange& exchange = *transfer.exchange;
    // accept_body() lets only 200 and 206 through.
    if ((code != CURLE_OK && !exchange.body.satisfied) || !exchange.body.accepted)
        return false;
    return exchange.head.status == 200 ||
           transfer.received - exchange.resumed == exchange.head.content_range->length();
}

bool retryable(const Transfer& transfer, CURLcode code) noexcept {
    const HttpExchange& exchange = *transfer.exchange;
    const long status = exchange.head.status;
    if (exchange.head.out_of_memory)
        return false;
    if (detail::transient(code, status) || detail::short_partial_body(transfer, code) ||
        detail::server_timed_out(status, exchange.buffers->error_body.text()))
        return true;
    // Karu may restart on a new version, but must honor a caller's if_match.
    return transfer.if_match.empty() &&
           (exchange.body.version_changed || (status == 412 && !exchange.resume_etag.empty()));
}

bool unreachable(CURLcode code) noexcept {
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT;
}

namespace {

constexpr std::string_view kChangedWhileResuming =
    ": the object changed while an interrupted read was being resumed";

// Why a 2xx response was refused, or empty when its body was good but cut short.
std::optional<Failure> refusal(const Transfer& transfer, const std::string& url) {
    const HttpExchange& exchange = *transfer.exchange;
    const ResponseHead& head = exchange.head;
    if (detail::transformed(head.encoding))
        return Failure{KARU_ERR_HTTP, detail::transformation_detail(url, head.encoding)};
    if (head.status != 200 && head.status != 206) {
        return Failure{KARU_ERR_HTTP, concat(url, ": unexpected HTTP ", head.status,
                                             " response to a range request")};
    }
    if (exchange.body.size_changed) {
        return Failure{
            KARU_ERR_PRECONDITION,
            concat(url, ": the object changed during the download, the server no longer reports ",
                   *transfer.object_size, " bytes")};
    }
    if (exchange.body.version_changed && !transfer.if_match.empty()) {
        return Failure{KARU_ERR_PRECONDITION,
                       concat(url, ": the server ignored If-Match and sent ETag ", head.etag,
                              ", so the object no longer matches if_match")};
    }
    if (exchange.body.version_changed) {
        return Failure{KARU_ERR_HTTP, concat(url, kChangedWhileResuming)};
    }
    if (exchange.body.fallback_rejected) {
        return Failure{KARU_ERR_HTTP,
                       concat(url, ": server ignored Range; refusing to discard ", transfer.offset,
                              " bytes (limit ", exchange.range_fallback_limit, ")")};
    }
    if (detail::mislabelled_partial(head)) {
        return Failure{KARU_ERR_HTTP,
                       concat(url, ": HTTP 200 whose Content-Range is not the whole object")};
    }
    if (head.status == 206 && !detail::answers(transfer)) {
        const std::string requested = concat("requested [", transfer.offset + exchange.resumed,
                                             ", ", transfer.offset + transfer.length - 1, "]");
        if (!head.content_range_seen)
            return Failure{KARU_ERR_HTTP, concat(url, ": missing Content-Range for ", requested)};
        if (!head.content_range)
            return Failure{KARU_ERR_HTTP, concat(url, ": malformed Content-Range for ", requested)};
        return Failure{KARU_ERR_HTTP,
                       concat(url, ": Content-Range [", head.content_range->first, ", ",
                              head.content_range->last, "] does not satisfy ", requested)};
    }
    return std::nullopt;
}

} // namespace

Failure failure(const Transfer& transfer, CURLcode code) {
    const HttpExchange& exchange = *transfer.exchange;
    const ResponseHead& head = exchange.head;
    const std::string url = redact_url(transfer.url());
    if (head.out_of_memory)
        return {KARU_ERR_NOMEM, concat(url, ": out of memory reading the response")};
    if (head.redirect_blocked) {
        return {KARU_ERR_HTTP,
                concat(url, ": cross-origin redirect blocked because KARU_HTTP_HEADERS is set")};
    }
    if (head.status >= 200 && head.status < 300) {
        if (auto refused = refusal(transfer, url))
            return std::move(*refused);
        if (head.status == 206 && (code == CURLE_OK || exchange.body.satisfied)) {
            const std::uint64_t got = transfer.received - exchange.resumed;
            const std::uint64_t announced = head.content_range->length();
            if (got < announced) {
                return {KARU_ERR_NETWORK, concat(url, ": body has ", got,
                                                 " bytes, Content-Range announced ", announced)};
            }
            return {KARU_ERR_HTTP, concat(url, ": body exceeds the ", announced,
                                          " bytes announced by Content-Range")};
        }
    }
    if (head.status == 412 && transfer.if_match.empty() && !exchange.resume_etag.empty())
        return {KARU_ERR_HTTP, concat(url, kChangedWhileResuming)};
    return request_failure(url, head.status, code, exchange.buffers->error.data(),
                           exchange.buffers->error_body.text(), exchange.http->follow_redirects);
}

Failure timed_out(const Transfer& transfer, std::string_view reason) {
    const std::string& uri = transfer.exchange->request_url.empty()
                                 ? transfer.locator->resolved.canonical_uri
                                 : transfer.exchange->request_url;
    return {KARU_TIMEOUT, concat(redact_url(uri), ": ", reason)};
}

Failure request_failure(const std::string& url, long status, CURLcode code, const char* curl_error,
                        std::string_view error_body, bool follow_redirects) {
    const bool lost_redirect =
        code != CURLE_OK && status >= 300 && status < 400 && follow_redirects;
    if (status >= 300 && !lost_redirect)
        return {detail::status_for_http(status), url + detail::http_error(status, error_body)};
    return {code == CURLE_URL_MALFORMAT && !lost_redirect ? KARU_ERR_URI : KARU_ERR_NETWORK,
            concat(url, ": ", detail::curl_message(curl_error, code))};
}

} // namespace karu::transport
