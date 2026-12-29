#include "../error.hpp"
#include "../text.hpp"
#include "engine.hpp"
#include "local_file.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <future>
#include <utility>

// Synchronous requests on the caller's thread: an object's size, and its ends.
namespace karu {
namespace {

std::size_t at_most(std::size_t length, std::uint64_t limit) noexcept {
    return static_cast<std::size_t>(std::min<std::uint64_t>(length, limit));
}

karu_status short_read(const Resolved& resolved, std::uint64_t first, std::uint64_t length,
                       std::uint64_t got) {
    set_error(ended_early(resolved, first + got, first, length));
    return KARU_ERR_RANGE;
}

karu_status read_file_ends(const Resolved& resolved, std::span<std::byte> head,
                           std::span<std::byte> tail, std::uint64_t& size) {
    LocalFile file;
    if (const karu_status status = file.open(resolved); status != KARU_OK)
        return status;
    const std::size_t tail_length = at_most(tail.size(), file.size());
    if (const karu_status status = file.read(0, head.first(at_most(head.size(), file.size())));
        status != KARU_OK) {
        return status;
    }
    if (const karu_status status = file.read(file.size() - tail_length, tail.first(tail_length));
        status != KARU_OK) {
        return status;
    }
    size = file.size();
    return KARU_OK;
}

// The first requests of Engine::read_ends(). One without a buffer is not sent.
struct EndRequests {
    transport::ByteRange head_range;
    std::span<std::byte> head;
    transport::ByteRange tail_range;
    std::span<std::byte> tail;
};

EndRequests end_requests(const Resolved& resolved, std::span<std::byte> head,
                         std::span<std::byte> tail, std::span<std::byte> scratch) {
    EndRequests first;
    if (resolved.window_length != TO_END) {
        // A bounded window knows where its tail starts.
        first.head = head.first(at_most(head.size(), resolved.window_length));
        if (resolved.window_length > first.head.size()) {
            first.tail = tail.first(at_most(tail.size(), resolved.window_length));
            first.tail_range = {resolved.window_offset + resolved.window_length - first.tail.size(),
                                first.tail.size()};
        }
    } else {
        first.head = head;
        if (!tail.empty() && resolved.backend != Backend::Azure) {
            first.tail = tail;
            first.tail_range = {0, tail.size(), true};
        } else if (head.empty()) {
            // Azure answers a suffix with the whole blob, so its tail needs the
            // size first.
            first.head = scratch;
        }
    }
    first.head_range = {resolved.window_offset, first.head.size()};
    return first;
}

// Replies to separate requests must describe one version of the object.
bool same_version(const transport::RangeReply& left, const transport::RangeReply& right) noexcept {
    return left.total == right.total &&
           (left.etag.empty() || right.etag.empty() || left.etag == right.etag);
}

void add_range_stats(transport::RangeStats& destination,
                     const transport::RangeStats& source) noexcept {
    destination.received_bytes += source.received_bytes;
    destination.retries += source.retries;
    destination.throttled += source.throttled;
    destination.new_connections += source.new_connections;
    destination.resumed += source.resumed;
    destination.credential_refreshes += source.credential_refreshes;
}

} // namespace

karu_status Engine::size_of(const Locator& locator, std::uint64_t& size) {
    // Bounded windows need no size probe.
    if (locator.resolved.window_length != TO_END) {
        size = locator.resolved.window_length;
        return KARU_OK;
    }
    ObjectState object;
    const karu_status status = object_info(locator, object);
    if (status == KARU_OK)
        size = object.size;
    return status;
}

karu_status Engine::object_info(const Locator& locator, ObjectState& object) {
    const auto& resolved = locator.resolved;

    if (resolved.backend == Backend::File) {
        const auto total = os::file_size(resolved.target);
        if (!total) {
            set_error(concat(resolved.target, ": ", total.error().message()));
            return KARU_ERR_IO;
        }
        object = {.size = visible_size(resolved, *total), .total = *total, .etag = {}};
        return KARU_OK;
    }

    Easy handle = take_size_handle();
    if (!handle) {
        set_error("curl_easy_init: out of memory");
        return KARU_ERR_NOMEM;
    }
    auto result =
        transport::object_info(locator, handle.get(), share_.get(), request_builder_, options_);
    return_size_handle(std::move(handle));
    if (!result) {
        set_error(result.error().detail);
        return result.error().status;
    }
    object = {.size = visible_size(resolved, result->size),
              .total = result->size,
              .etag = std::move(result->etag)};
    return KARU_OK;
}

karu_status Engine::read_ends(const Locator& locator, std::span<std::byte> head,
                              std::span<std::byte> tail, ObjectState& object,
                              transport::RangeStats* stats) {
    using Reply = std::expected<transport::RangeReply, transport::Failure>;
    const Resolved& resolved = locator.resolved;
    if (resolved.backend == Backend::File) {
        object = {};
        return read_file_ends(resolved, head, tail, object.size);
    }
    if (head.empty() && tail.empty())
        return object_info(locator, object);

    std::array<std::byte, 1> scratch{};
    const EndRequests first = end_requests(resolved, head, tail, scratch);
    const bool head_sent = !first.head.empty();
    const bool tail_sent = !first.tail.empty();
    const auto get_head = [&] { return get_range(locator, first.head_range, first.head, {}); };
    Reply head_reply = transport::RangeReply{};
    Reply tail_reply = transport::RangeReply{};
    std::future<Reply> pending;
    if (head_sent && tail_sent)
        pending = std::async(std::launch::async, get_head);
    else if (head_sent)
        head_reply = get_head();
    if (tail_sent)
        tail_reply = get_range(locator, first.tail_range, first.tail, {});
    if (pending.valid())
        head_reply = pending.get();

    const auto fail = [](const transport::Failure& failure) {
        set_error(failure.detail);
        return failure.status;
    };
    const auto changed = [&resolved] {
        set_error(concat(shown_uri(resolved),
                         ": the object changed between reading its head and its tail"));
        return KARU_ERR_PRECONDITION;
    };
    if (!head_reply)
        return fail(head_reply.error());
    if (!tail_reply)
        return fail(tail_reply.error());
    if (stats != nullptr) {
        add_range_stats(*stats, head_reply->stats);
        add_range_stats(*stats, tail_reply->stats);
    }
    if (head_sent && tail_sent && !same_version(*head_reply, *tail_reply))
        return changed();
    // Ranges inside a bounded window must exist in full.
    if (resolved.window_length != TO_END) {
        if (head_reply->got != first.head.size()) {
            return short_read(resolved, first.head_range.first, first.head.size(), head_reply->got);
        }
        if (tail_reply->got != first.tail.size()) {
            return short_read(resolved, first.tail_range.first, first.tail.size(), tail_reply->got);
        }
    }

    const transport::RangeReply& known = head_sent ? *head_reply : *tail_reply;
    const std::uint64_t visible = visible_size(resolved, known.total);
    const std::size_t head_length = at_most(head.size(), visible);
    const std::size_t tail_length = at_most(tail.size(), visible);
    std::string etag = known.etag.empty() ? tail_reply->etag : known.etag;
    if (tail_length > 0) {
        if (tail_sent && !tail_reply->suffix_ignored) {
            // A suffix longer than the window starts before it.
            if (first.tail_range.suffix) {
                assert(tail_reply->got >= tail_length);
                std::memmove(tail.data(), tail.data() + (tail_reply->got - tail_length),
                             tail_length);
            }
        } else if (visible <= head_length) {
            std::memcpy(tail.data(), head.data() + (visible - tail_length), tail_length);
        } else {
            const std::uint64_t start = resolved.window_offset + visible - tail_length;
            auto reply = get_range(locator, {start, tail_length}, tail.first(tail_length), etag);
            if (!reply)
                return fail(reply.error());
            if (!same_version(*reply, known))
                return changed();
            if (etag.empty())
                etag = std::move(reply->etag);
        }
    }
    object = {.size = visible, .total = known.total, .etag = std::move(etag)};
    return KARU_OK;
}

Easy Engine::take_size_handle() {
    std::lock_guard lock(size_pool_mutex_);
    if (size_pool_.empty())
        return Easy(curl_easy_init());
    Easy handle = std::move(size_pool_.back());
    size_pool_.pop_back();
    return handle;
}

void Engine::return_size_handle(Easy handle) noexcept {
    curl_easy_reset(handle.get());
    std::lock_guard lock(size_pool_mutex_);
    if (size_pool_.size() < static_cast<std::size_t>(options_.concurrency))
        size_pool_.push_back(std::move(handle));
}

std::expected<transport::RangeReply, transport::Failure>
Engine::get_range(const Locator& locator, const transport::ByteRange& range,
                  std::span<std::byte> destination, std::string_view if_match) {
    Easy handle = take_size_handle();
    if (!handle)
        return std::unexpected(transport::Failure{KARU_ERR_NOMEM, "curl_easy_init: out of memory"});
    auto reply = transport::get_range(locator, handle.get(), share_.get(), request_builder_,
                                      options_, range, destination, if_match);
    return_size_handle(std::move(handle));
    return reply;
}

} // namespace karu
