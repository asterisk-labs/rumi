#include "transport.hpp"

#include "../curl_options.hpp"
#include "http_response.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>

namespace karu::transport {
namespace {

void reset_response(Transfer& transfer) noexcept {
    HttpExchange& exchange = *transfer.exchange;
    exchange.head = {};
    exchange.body = {};
    exchange.buffers->error_body.clear();
    transfer.received = exchange.resumed;
    transfer.scatter_cursor = 0;
}

// The object's size, when this response tells it.
std::optional<std::uint64_t> announced_size(const HttpExchange& exchange) noexcept {
    if (exchange.head.content_range)
        return exchange.head.content_range->total;
    if (exchange.head.status == 200 && exchange.body.announced_length >= 0)
        return static_cast<std::uint64_t>(exchange.body.announced_length);
    return std::nullopt;
}

// Checks a 2xx response before any of its bytes is copied, and works out where
// they go. False refuses it; failure() then explains why.
bool accept_body(Transfer& transfer) noexcept {
    HttpExchange& exchange = *transfer.exchange;
    const ResponseHead& head = exchange.head;
    ResponseBody& body = exchange.body;
    if (head.status != 200 && head.status != 206)
        return false;
    if (detail::transformed(head.encoding))
        return false;
    // A server may ignore If-Match, but it evaluates lists and "*".
    if (detail::contradicts_pin(head.etag, version_pin(transfer))) {
        body.version_changed = true;
        return false;
    }
    curl_off_t length = -1;
    curl_easy_getinfo(transfer.easy.get(), CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    body.announced_length = length;
    // Without an ETag the size is all that tells versions apart, so the response
    // has to state it.
    const auto size = announced_size(exchange);
    if (transfer.object_size && size != transfer.object_size &&
        (size || version_pin(transfer).empty())) {
        body.size_changed = true;
        return false;
    }
    if (head.status == 206 && !detail::answers(transfer))
        return false;
    if (detail::mislabelled_partial(head))
        return false;
    if (head.status == 200) {
        // Range was ignored. Restart from this full body so the fallback
        // limit applies to the original offset, not offset + resumed.
        exchange.resumed = 0;
        transfer.received = 0;
        if (transfer.offset > exchange.range_fallback_limit && length != 0) {
            body.fallback_rejected = true;
            return false;
        }
        body.skip = transfer.offset;
    }
    const std::uint64_t wanted = transfer.length - exchange.resumed;
    constexpr std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    body.needed = body.skip > maximum - wanted ? maximum : body.skip + wanted;
    return true;
}

void check_body(Transfer& transfer) noexcept {
    HttpExchange& exchange = *transfer.exchange;
    if (exchange.body.checked)
        return;
    exchange.body.checked = true;
    curl_easy_getinfo(transfer.easy.get(), CURLINFO_RESPONSE_CODE, &exchange.head.status);
    exchange.body.accepted = accept_body(transfer);
}

// Once every requested byte is here, whether to receive the rest of the body and
// keep the connection reusable. `ends_here` is set when this chunk held no more.
bool worth_draining(const HttpExchange& exchange, bool ends_here) noexcept {
    const ResponseBody& body = exchange.body;
    if (body.announced_length >= 0) {
        const auto length = static_cast<std::uint64_t>(body.announced_length);
        return length <= body.needed || length - body.needed <= kDrainLimit;
    }
    return ends_here && exchange.head.status != 200;
}

std::size_t write_callback(char* data, std::size_t size, std::size_t count,
                           void* userdata) noexcept {
    const auto incoming = callback_size(size, count);
    if (!incoming)
        return 0;
    auto& transfer = *static_cast<Transfer*>(userdata);
    HttpExchange& exchange = *transfer.exchange;
    ResponseBody& body = exchange.body;
    BatchCounters& counters = transfer.batch->counters;
    if (body.satisfied) {
        counters.add(counters.received_bytes, *incoming);
        return *incoming;
    }

    check_body(transfer);
    const long status = exchange.head.status;
    if (status >= 300 && status < 400 && exchange.http->follow_redirects)
        return *incoming;
    if (status >= 300)
        return exchange.buffers->error_body.append({data, *incoming}) ? *incoming : 0;
    if (!body.accepted)
        return 0;
    counters.add(counters.received_bytes, *incoming);

    std::size_t remaining = *incoming;
    const auto drop = static_cast<std::size_t>(std::min<std::uint64_t>(body.skip, remaining));
    data += drop;
    remaining -= drop;
    body.skip -= drop;
    if (remaining == 0)
        return *incoming;

    const std::uint64_t room = transfer.length - transfer.received;
    const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(room, remaining));
    if (take > 0)
        store_payload(transfer, data, take);
    if (transfer.received == transfer.length) {
        body.satisfied = true;
        if (!worth_draining(exchange, take == remaining))
            return 0;
    }
    return *incoming;
}

std::size_t header_callback(char* data, std::size_t size, std::size_t count,
                            void* userdata) noexcept {
    const auto bytes = callback_size(size, count);
    if (!bytes)
        return 0;
    auto& transfer = *static_cast<Transfer*>(userdata);
    const std::string_view line(data, *bytes);
    if (starts_response(line))
        reset_response(transfer);
    HttpExchange& exchange = *transfer.exchange;
    return read_header(exchange.head, line, *exchange.http, exchange.request_url) ? *bytes : 0;
}

// libcurl 8.7.0 shares one receive buffer per multi handle. Older
// versions allocate one per transfer, so use a smaller buffer there.
long receive_buffer_size() noexcept {
    static const long size = [] {
        const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
        return info != nullptr && info->version_num >= 0x080700 ? 256L << 10 : 64L << 10;
    }();
    return size;
}

} // namespace

std::optional<std::size_t> callback_size(std::size_t size, std::size_t count) noexcept {
    if (size != 0 && count > std::numeric_limits<std::size_t>::max() / size)
        return std::nullopt;
    return size * count;
}

std::expected<Slist, std::string>
request_headers(const std::vector<std::pair<std::string, std::string>>& values,
                std::string_view range) {
    Slist headers;
    // add_configured_headers has already rejected names and values that could
    // split a header line.
    bool complete = true;
    for (const auto& [name, value] : values)
        complete = complete && append_header(headers, name, value);
    if (!complete || !append_header(headers, "Range", range))
        return std::unexpected("out of memory building HTTP headers");
    return headers;
}

std::expected<void, std::string> configure_client(CURL* easy, const ClientOptions& options) {
    // The DNS lifetime bounds fallback lookups and injected addresses alike.
    auto set = set_options(
        easy, CURLOPT_NOSIGNAL, 1L, CURLOPT_PATH_AS_IS, 1L, CURLOPT_UNRESTRICTED_AUTH, 0L,
        CURLOPT_MAXREDIRS, 10L, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L, CURLOPT_CONNECTTIMEOUT,
        options.connect_timeout_seconds, CURLOPT_LOW_SPEED_LIMIT, options.low_speed_limit,
        CURLOPT_LOW_SPEED_TIME, options.low_speed_time_seconds, CURLOPT_DNS_SHUFFLE_ADDRESSES, 1L,
        CURLOPT_DNS_CACHE_TIMEOUT, 60L);
    return set ? restrict_to_http(easy) : set;
}

std::expected<void, std::string> configure_request(CURL* easy, const HttpRequestOptions& options) {
    const bool http2 = options.version == HttpVersion::Http2Tls ||
                       options.version == HttpVersion::Http2PriorKnowledge;
    auto set = set_options(easy, CURLOPT_FOLLOWLOCATION, options.follow_redirects ? 1L : 0L,
                           CURLOPT_PIPEWAIT, http2 ? 1L : 0L);
    return set ? apply_connection_options(easy, options) : set;
}

std::expected<void, std::string> configure(Transfer& transfer, CURLSH* share,
                                           const ClientOptions& options) {
    HttpExchange& exchange = *transfer.exchange;
    if (!exchange.http || !exchange.buffers)
        return std::unexpected("HTTP transfer state is not initialized");
    reset_response(transfer);
    exchange.range_fallback_limit = options.range_fallback_limit;
    exchange.buffers->error[0] = '\0';

    auto headers = request_headers(exchange.request_headers, exchange.request_range);
    if (!headers)
        return std::unexpected(headers.error());
    transfer.headers = std::move(*headers);

    CURL* const easy = transfer.easy.get();
    auto set = set_options(
        easy, CURLOPT_URL, exchange.request_url.c_str(), CURLOPT_HTTPHEADER, transfer.headers.get(),
        CURLOPT_WRITEFUNCTION, write_callback, CURLOPT_WRITEDATA, &transfer, CURLOPT_HEADERFUNCTION,
        header_callback, CURLOPT_HEADERDATA, &transfer, CURLOPT_PRIVATE, &transfer, CURLOPT_SHARE,
        share, CURLOPT_ERRORBUFFER, exchange.buffers->error.data(), CURLOPT_TCP_KEEPALIVE, 1L,
        CURLOPT_TIMEOUT_MS, exchange.deadline.curl_timeout_ms());
    if (set && transfer.resolve)
        set = set_options(easy, CURLOPT_RESOLVE, transfer.resolve.get());
    if (set)
        set = configure_client(easy, options);
    if (set)
        set = configure_request(easy, *exchange.http);
    // Older libcurl may reject resizing a pooled handle's buffer. Its
    // existing buffer remains usable, so this failure is harmless.
    static_cast<void>(curl_easy_setopt(easy, CURLOPT_BUFFERSIZE, receive_buffer_size()));
    return set;
}

std::string_view version_pin(const Transfer& transfer) noexcept {
    return transfer.if_match.empty() ? std::string_view(transfer.exchange->resume_etag)
                                     : std::string_view(transfer.if_match);
}

void finish_response(Transfer& transfer) noexcept {
    check_body(transfer);
}

void plan_resume(Transfer& transfer) {
    HttpExchange& exchange = *transfer.exchange;
    const ResponseHead& head = exchange.head;
    const auto start_over = [&exchange] {
        exchange.resumed = 0;
        exchange.resume_etag.clear();
    };
    // Lists and "*" may accept a different version.
    if (!transfer.if_match.empty() && !detail::is_strong_etag(transfer.if_match))
        return start_over();
    if (exchange.body.version_changed || (head.status == 412 && transfer.if_match.empty()))
        return start_over();
    const bool data = head.status == 200 || head.status == 206;
    if (!data || transfer.received <= exchange.resumed || transfer.received >= transfer.length)
        return;
    if (transfer.if_match.empty()) {
        // Nothing identifies the version of an object without a strong ETag.
        if (!detail::is_strong_etag(head.etag))
            return start_over();
        exchange.resume_etag = head.etag;
    }
    exchange.resumed = transfer.received;
}

bool ensure_sink(Transfer& transfer) noexcept {
    if (transfer.sink != nullptr)
        return true;
    if (!transfer.scattered) {
        transfer.sink = static_cast<std::byte*>(transfer.parts.front().buffer);
        return true;
    }
    // Curl can scatter each incoming chunk directly. pread needs one contiguous
    // destination, so coalesced local reads use scratch space.
    if (transfer.locator->resolved.backend != Backend::File)
        return true;
    if (transfer.length > std::numeric_limits<std::size_t>::max())
        return false;
    try {
        transfer.scratch.resize(static_cast<std::size_t>(transfer.length));
    } catch (...) {
        return false;
    }
    transfer.sink = transfer.scratch.data();
    return true;
}

void store_payload(Transfer& transfer, const void* data, std::size_t size) noexcept {
    const auto* source = static_cast<const std::byte*>(data);
    const std::uint64_t chunk_begin = transfer.received;
    const std::uint64_t chunk_end = chunk_begin + size;

    if (!transfer.scattered) {
        std::memcpy(transfer.sink + static_cast<std::size_t>(chunk_begin), source, size);
        transfer.received = chunk_end;
        return;
    }

    // Parts may overlap. Advance only past parts that this chunk cannot touch.
    while (transfer.scatter_cursor < transfer.parts.size()) {
        const Part& part = transfer.parts[transfer.scatter_cursor];
        if (part.relative_offset + part.length > chunk_begin)
            break;
        ++transfer.scatter_cursor;
    }

    for (std::size_t index = transfer.scatter_cursor; index < transfer.parts.size(); ++index) {
        const Part& part = transfer.parts[index];
        const std::uint64_t part_begin = part.relative_offset;
        if (part_begin >= chunk_end)
            break;
        const std::uint64_t part_end = part_begin + part.length;
        const std::uint64_t begin = std::max(chunk_begin, part_begin);
        const std::uint64_t end = std::min(chunk_end, part_end);
        if (begin >= end)
            continue;
        std::memcpy(static_cast<std::byte*>(part.buffer) +
                        static_cast<std::size_t>(begin - part_begin),
                    source + static_cast<std::size_t>(begin - chunk_begin),
                    static_cast<std::size_t>(end - begin));
    }
    transfer.received = chunk_end;
}

} // namespace karu::transport
