#include "probe.hpp"

#include "../curl_options.hpp"
#include "../text.hpp"
#include "http_response.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <random>
#include <thread>
#include <utility>

namespace karu::transport {
namespace {

using Reply = std::expected<RangeReply, Failure>;

// What a probe asks for. It stays the same through every attempt.
struct Wanted {
    ByteRange range;
    std::span<std::byte> destination;
    std::string_view if_match;
    std::uint64_t fallback_limit = 0;
};

// How far the body of one response has come.
struct ProbeBody {
    // Set by start_body() from the headers it accepts.
    bool started = false;
    std::optional<std::uint64_t> total{};
    std::uint64_t first = 0;
    std::uint64_t skip = 0;
    std::uint64_t length = 0;

    std::uint64_t stored = 0;
    // The callback ended the transfer, so libcurl's write error is not a failure.
    bool stopped = false;
    bool exceeded_range = false;
    bool suffix_ignored = false;
    bool fallback_rejected = false;
    bool version_changed = false;
};

// One request and its response, as the libcurl callbacks see them.
struct Attempt {
    CURL* easy;
    const Wanted& wanted;
    const PreparedRequest& request;
    RangeStats& stats;

    ResponseHead head{};
    ProbeBody body{};
    ErrorBody error_body{};
};

// An absolute range may stop at the end of the object, and a suffix covers
// the whole object when the object is shorter. A probe always needs the total.
bool answers(const ByteRange& range, const std::optional<ContentRange>& reply) noexcept {
    if (!reply || !reply->total)
        return false;
    const std::uint64_t total = *reply->total;
    if (range.suffix)
        return reply->last + 1 == total && reply->length() == std::min(range.length, total);
    const std::uint64_t end = range.first + range.length - 1;
    return reply->first == range.first && reply->last <= end &&
           (reply->last == end || reply->last + 1 == total);
}

// The size of an object that arrives whole, when the server states it.
std::optional<std::uint64_t> whole_size(const Attempt& attempt) noexcept {
    if (attempt.head.content_range)
        return attempt.head.content_range->total;
    curl_off_t length = -1;
    curl_easy_getinfo(attempt.easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    return length < 0 ? std::nullopt : std::optional(static_cast<std::uint64_t>(length));
}

// The server ignored Range and sends the whole object. Picks the wanted bytes
// from it; false when that is impossible or costs too much.
bool start_whole_body(Attempt& attempt) noexcept {
    const ByteRange& range = attempt.wanted.range;
    ProbeBody& body = attempt.body;
    body.total = whole_size(attempt);
    if (!body.total)
        return false;
    if (range.suffix) {
        // A request by offset costs less than reading a longer object to its end.
        body.suffix_ignored = *body.total > range.length;
        body.length = *body.total;
        return !body.suffix_ignored;
    }
    if (range.first > attempt.wanted.fallback_limit) {
        body.fallback_rejected = true;
        return false;
    }
    body.first = range.first;
    body.skip = range.first;
    if (range.first < *body.total)
        body.length = std::min(range.length, *body.total - range.first);
    return true;
}

// Decides where a successful body goes. False stops the transfer.
bool start_body(Attempt& attempt) noexcept {
    const ResponseHead& head = attempt.head;
    ProbeBody& body = attempt.body;
    body.started = true;
    if (detail::transformed(head.encoding))
        return false;
    if (detail::contradicts_pin(head.etag, attempt.wanted.if_match)) {
        body.version_changed = true;
        return false;
    }
    if (head.status == 206) {
        if (!answers(attempt.wanted.range, head.content_range))
            return false;
        body.total = head.content_range->total;
        body.first = head.content_range->first;
        body.length = head.content_range->length();
    } else if (head.status != 200 || detail::mislabelled_partial(head) ||
               !start_whole_body(attempt)) {
        return false;
    }
    // Every length above comes from the server.
    return body.length <= attempt.wanted.destination.size();
}

std::size_t body_callback(char* data, std::size_t size, std::size_t count,
                          void* userdata) noexcept {
    const auto bytes = callback_size(size, count);
    if (!bytes)
        return 0;
    auto& attempt = *static_cast<Attempt*>(userdata);
    ProbeBody& body = attempt.body;
    curl_easy_getinfo(attempt.easy, CURLINFO_RESPONSE_CODE, &attempt.head.status);
    const long status = attempt.head.status;
    if (status >= 300 && status < 400 && attempt.request.http.follow_redirects)
        return *bytes;
    if (status >= 300)
        return attempt.error_body.append({data, *bytes}) ? *bytes : 0;
    const auto stop = [&body] {
        body.stopped = true;
        return std::size_t{0};
    };
    attempt.stats.received_bytes += *bytes;
    if (!body.started && !start_body(attempt))
        return stop();

    std::size_t remaining = *bytes;
    const auto drop = static_cast<std::size_t>(std::min<std::uint64_t>(body.skip, remaining));
    data += drop;
    remaining -= drop;
    body.skip -= drop;

    const std::uint64_t room = body.length - body.stored;
    if (status == 206 && remaining > room) {
        body.exceeded_range = true;
        return stop();
    }
    const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(room, remaining));
    if (take > 0) {
        std::memcpy(attempt.wanted.destination.data() + body.stored, data, take);
        body.stored += take;
    }
    // The rest of a whole-object body is not needed.
    if (status == 200 && body.skip == 0 && body.stored == body.length)
        return stop();
    return *bytes;
}

std::size_t header_callback(char* data, std::size_t size, std::size_t count,
                            void* userdata) noexcept {
    const auto bytes = callback_size(size, count);
    if (!bytes)
        return 0;
    auto& attempt = *static_cast<Attempt*>(userdata);
    const std::string_view line(data, *bytes);
    if (starts_response(line)) {
        attempt.body = {};
        attempt.error_body.clear();
    }
    return read_header(attempt.head, line, attempt.request.http, attempt.request.url) ? *bytes : 0;
}

template <typename... Parts>
Failure failure_at(std::string_view url, karu_status status, const Parts&... parts) {
    return {status, concat(redact_url(url), ": ", parts...)};
}

class Probe {
  public:
    Probe(const Locator& locator, CURL* easy, RequestBuilder& request_builder,
          const ClientOptions& options, const Wanted& wanted)
        : locator_(locator), easy_(easy), request_builder_(request_builder), options_(options),
          wanted_(wanted), region_hint_(request_builder.known_region(locator)) {
        deadline_.start(options.request_timeout_seconds);
    }

    [[nodiscard]] Reply run(CURLSH* share);

  private:
    [[nodiscard]] std::expected<PreparedRequest, RequestError> prepare();
    [[nodiscard]] std::expected<CURLcode, Failure> perform(Attempt& attempt);
    [[nodiscard]] bool correct_request(const Attempt& attempt);
    [[nodiscard]] std::optional<Reply> interpret(const Attempt& attempt) const;
    [[nodiscard]] std::optional<Reply> out_of_range(const Attempt& attempt) const;
    [[nodiscard]] bool may_retry(const Attempt& attempt, CURLcode code);

    const Locator& locator_;
    CURL* easy_;
    RequestBuilder& request_builder_;
    const ClientOptions& options_;
    Wanted wanted_;
    std::string region_hint_;
    RequestDeadline deadline_;
    RangeStats stats_;
    std::array<char, CURL_ERROR_SIZE> error_{};
    int attempts_ = 0;
    int unreachable_attempts_ = 0;
    bool region_retried_ = false;
    bool credentials_retried_ = false;
    bool suffix_refused_ = false;
};

Reply Probe::run(CURLSH* share) {
    auto set = set_options(easy_, CURLOPT_HEADERFUNCTION, header_callback, CURLOPT_WRITEFUNCTION,
                           body_callback, CURLOPT_SHARE, share, CURLOPT_ERRORBUFFER, error_.data());
    if (set)
        set = configure_client(easy_, options_);
    if (!set)
        return std::unexpected(Failure{KARU_ERR_NETWORK, set.error()});
    std::mt19937 random{static_cast<std::mt19937::result_type>(
        std::chrono::steady_clock::now().time_since_epoch().count())};

    constexpr std::string_view timed_out = "request timeout exceeded";
    while (true) {
        if (deadline_.expired()) {
            return std::unexpected(
                failure_at(locator_.resolved.canonical_uri, KARU_TIMEOUT, timed_out));
        }
        const auto request = prepare();
        if (!request)
            return std::unexpected(Failure{request.error().status, request.error().message});
        // Finding the credentials may have used up the time.
        if (deadline_.expired())
            return std::unexpected(failure_at(request->url, KARU_TIMEOUT, timed_out));

        Attempt attempt{.easy = easy_, .wanted = wanted_, .request = *request, .stats = stats_};
        const auto code = perform(attempt);
        if (!code)
            return std::unexpected(code.error());
        if (attempt.head.out_of_memory) {
            return std::unexpected(
                failure_at(request->url, KARU_ERR_NOMEM, "out of memory reading the response"));
        }
        if (attempt.head.redirect_blocked) {
            return std::unexpected(
                failure_at(request->url, KARU_ERR_HTTP,
                           "cross-origin redirect blocked because KARU_HTTP_HEADERS is set"));
        }
        if (correct_request(attempt))
            continue;
        if (*code == CURLE_OK) {
            if (auto reply = interpret(attempt))
                return std::move(*reply);
        }
        if (deadline_.expired())
            return std::unexpected(failure_at(request->url, KARU_TIMEOUT, timed_out));
        if (!may_retry(attempt, *code)) {
            return std::unexpected(request_failure(redact_url(request->url), attempt.head.status,
                                                   *code, error_.data(), attempt.error_body.text(),
                                                   request->http.follow_redirects));
        }
        ++stats_.retries;
        const auto wait = detail::retry_delay(attempts_, attempt.head.retry_after, random);
        if (!deadline_.can_wait_for(wait)) {
            return std::unexpected(failure_at(request->url, KARU_TIMEOUT,
                                              "request timeout leaves no time for another "
                                              "attempt"));
        }
        std::this_thread::sleep_for(wait);
    }
}

std::expected<PreparedRequest, RequestError> Probe::prepare() {
    const ByteRange& range = wanted_.range;
    return range.suffix ? request_builder_.prepare_suffix(locator_, range.length, region_hint_,
                                                          wanted_.if_match)
                        : request_builder_.prepare(locator_, range.first, range.length,
                                                   region_hint_, wanted_.if_match);
}

std::expected<CURLcode, Failure> Probe::perform(Attempt& attempt) {
    const PreparedRequest& request = attempt.request;
    region_hint_ = request.routing_region;
    const auto headers = request_headers(request.headers, request.range);
    if (!headers)
        return std::unexpected(Failure{KARU_ERR_NOMEM, headers.error()});
    auto set = set_options(easy_, CURLOPT_URL, request.url.c_str(), CURLOPT_HTTPHEADER,
                           headers->get(), CURLOPT_HEADERDATA, &attempt, CURLOPT_WRITEDATA,
                           &attempt, CURLOPT_TIMEOUT_MS, deadline_.curl_timeout_ms());
    if (set)
        set = configure_request(easy_, request.http);
    if (!set)
        return std::unexpected(Failure{KARU_ERR_NETWORK, set.error()});

    error_[0] = '\0';
    const CURLcode code = curl_easy_perform(easy_);
    long connects = 0;
    if (curl_easy_getinfo(easy_, CURLINFO_NUM_CONNECTS, &connects) == CURLE_OK && connects > 0)
        stats_.new_connections += static_cast<std::uint64_t>(connects);
    curl_easy_getinfo(easy_, CURLINFO_RESPONSE_CODE, &attempt.head.status);
    const long status = attempt.head.status;
    if (status == 429 || status == 503)
        ++stats_.throttled;
    if (code == CURLE_WRITE_ERROR && attempt.body.stopped)
        return CURLE_OK;
    // An empty body never reached the callback.
    if (code == CURLE_OK && status >= 200 && status < 300 && !attempt.body.started)
        static_cast<void>(start_body(attempt));
    return code;
}

// Each correction happens once, outside the ordinary retry budget.
bool Probe::correct_request(const Attempt& attempt) {
    const Backend backend = locator_.resolved.backend;
    const std::string_view error_body = attempt.error_body.text();
    if (!region_retried_) {
        std::string region =
            detail::corrected_region(backend, attempt.head, error_body, region_hint_);
        if (!region.empty()) {
            region_hint_ = std::move(region);
            request_builder_.remember_region(locator_, region_hint_);
            region_retried_ = true;
            return true;
        }
    }
    // Some CDNs, such as that of GitHub releases, implement every range but a
    // suffix. The first byte still tells the size, and the caller then reads the
    // tail by offset.
    if (wanted_.range.suffix && attempt.head.status == 501) {
        wanted_.range = {0, 1};
        suffix_refused_ = true;
        return true;
    }
    if (!credentials_retried_ &&
        detail::credentials_expired(backend, attempt.head.status, error_body)) {
        request_builder_.invalidate_credentials(locator_, attempt.request.credential_generation);
        credentials_retried_ = true;
        ++stats_.credential_refreshes;
        return true;
    }
    return false;
}

// What a complete response says. Empty for an error status, which may be retried.
std::optional<Reply> Probe::interpret(const Attempt& attempt) const {
    const ByteRange& range = wanted_.range;
    const ResponseHead& head = attempt.head;
    const ProbeBody& body = attempt.body;
    const auto refuse = [&attempt](karu_status status, const auto&... parts) {
        return Reply(std::unexpected(failure_at(attempt.request.url, status, parts...)));
    };
    if (head.status == 416)
        return out_of_range(attempt);
    if (head.status < 200 || head.status >= 300)
        return std::nullopt;

    if (detail::transformed(head.encoding)) {
        return Reply(std::unexpected(
            Failure{KARU_ERR_HTTP, detail::transformation_detail(redact_url(attempt.request.url),
                                                                 head.encoding)}));
    }
    if (body.version_changed) {
        return refuse(KARU_ERR_PRECONDITION, "the server ignored If-Match and sent ETag ",
                      head.etag, ", so the object no longer matches if_match");
    }
    if (head.status == 206) {
        if (!head.content_range || !head.content_range->total)
            return refuse(KARU_ERR_HTTP, "partial response has no valid object size");
        const ContentRange& sent = *head.content_range;
        if (!answers(range, sent)) {
            return refuse(KARU_ERR_HTTP, "Content-Range [", sent.first, ", ", sent.last,
                          "] does not answer ", attempt.request.range);
        }
        if (body.exceeded_range) {
            return refuse(KARU_ERR_HTTP, "response exceeded bytes ", sent.first, "-", sent.last);
        }
        if (body.stored != body.length)
            return refuse(KARU_ERR_HTTP, "response body does not match Content-Range");
    } else if (head.status == 200) {
        if (detail::mislabelled_partial(head)) {
            return refuse(KARU_ERR_HTTP, "HTTP 200 whose Content-Range is not the whole object");
        }
        if (!body.total)
            return refuse(KARU_ERR_HTTP, "the server reported no size");
        if (body.fallback_rejected) {
            return refuse(KARU_ERR_HTTP, "server ignored Range; refusing to discard ", range.first,
                          " bytes (limit ", wanted_.fallback_limit, ")");
        }
        if (!body.suffix_ignored && body.stored != body.length)
            return refuse(KARU_ERR_HTTP, "response body ended before the object");
    } else {
        return refuse(KARU_ERR_HTTP, "unexpected HTTP ", head.status,
                      " response to a range request");
    }
    return RangeReply{.total = *body.total,
                      .first = body.first,
                      .got = body.stored,
                      .etag = std::string(detail::strong_etag(head.etag)),
                      .suffix_ignored = body.suffix_ignored || suffix_refused_,
                      .stats = stats_};
}

// A 416 names the size of the object, which answers a range past its end.
std::optional<Reply> Probe::out_of_range(const Attempt& attempt) const {
    const ByteRange& range = wanted_.range;
    const auto total = attempt.head.unsatisfied_total;
    if (!total) {
        return Reply(std::unexpected(
            failure_at(attempt.request.url, KARU_ERR_HTTP, "invalid Content-Range in HTTP 416")));
    }
    if (!range.suffix && range.first < *total)
        return std::nullopt;
    return RangeReply{.total = *total,
                      .first = range.first,
                      .got = 0,
                      .etag = std::string(detail::strong_etag(attempt.head.etag)),
                      // Some servers refuse a suffix that they do not support.
                      .suffix_ignored = range.suffix && *total != 0,
                      .stats = stats_};
}

bool Probe::may_retry(const Attempt& attempt, CURLcode code) {
    ++attempts_;
    if (unreachable(code))
        ++unreachable_attempts_;
    return attempts_ < options_.max_attempts && unreachable_attempts_ < kUnreachableAttempts &&
           (detail::transient(code, attempt.head.status) ||
            detail::server_timed_out(attempt.head.status, attempt.error_body.text()));
}

} // namespace

std::expected<RangeReply, Failure> get_range(const Locator& locator, CURL* easy, CURLSH* share,
                                             RequestBuilder& request_builder,
                                             const ClientOptions& options, const ByteRange& range,
                                             std::span<std::byte> destination,
                                             std::string_view if_match) {
    const Wanted wanted{.range = range,
                        .destination = destination,
                        .if_match = if_match,
                        .fallback_limit = options.range_fallback_limit};
    return Probe(locator, easy, request_builder, options, wanted).run(share);
}

std::expected<ObjectInfo, Failure> object_info(const Locator& locator, CURL* easy, CURLSH* share,
                                               RequestBuilder& request_builder,
                                               const ClientOptions& options) {
    // A one-byte GET is more dependable than HEAD across object stores; the
    // total comes from Content-Range and no object metadata is retained.
    std::array<std::byte, 1> first{};
    auto reply = get_range(locator, easy, share, request_builder, options, ByteRange{0, 1}, first);
    if (!reply)
        return std::unexpected(std::move(reply.error()));
    return ObjectInfo{reply->total, std::move(reply->etag)};
}

} // namespace karu::transport
