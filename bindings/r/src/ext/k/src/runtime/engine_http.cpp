#include "../text.hpp"
#include "engine.hpp"
#include "http_response.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <utility>

// The I/O threads. Each one owns an IoLoop and drives its transfers through one
// libcurl multi handle.
namespace karu {
namespace {

using SteadyClock = std::chrono::steady_clock;
using Step = std::expected<void, transport::Failure>;

Step in_time(const Transfer& transfer) {
    if (transfer.exchange->deadline.expired())
        return std::unexpected(transport::timed_out(transfer));
    return {};
}

void count_response(Transfer& transfer) noexcept {
    BatchCounters& counters = transfer.batch->counters;
    long connects = 0;
    if (curl_easy_getinfo(transfer.easy.get(), CURLINFO_NUM_CONNECTS, &connects) == CURLE_OK &&
        connects > 0) {
        counters.add(counters.new_connections, static_cast<std::uint64_t>(connects));
    }
    const long status = transfer.exchange->head.status;
    if (status == 429 || status == 503)
        counters.add(counters.throttled, 1);
}

} // namespace

void Engine::io_loop(IoLoop& loop) {
    while (!stop_.load(std::memory_order_acquire)) {
        collect_work(loop);
        start_pending(loop);

        int running = 0;
        const CURLMcode performed = curl_multi_perform(loop.multi.get(), &running);
        if (performed != CURLM_OK)
            fail_active(loop, performed);
        int remaining_messages = 0;
        while (CURLMsg* message = curl_multi_info_read(loop.multi.get(), &remaining_messages)) {
            if (message->msg == CURLMSG_DONE)
                complete_transfer(loop, message->easy_handle, message->data.result);
        }

        publish_occupied(loop);
        // Redirect queued work if the count was stale.
        if (loop.occupied.load(std::memory_order_relaxed) >= loop.limit &&
            http_backlog_.load(std::memory_order_seq_cst) != 0) {
            wake_for_backlog(&loop);
        }
        wait_for_work(loop, running);
    }

    for (auto& [key, transfer] : loop.active) {
        curl_multi_remove_handle(loop.multi.get(), transfer->easy.get());
        discard_transfer(std::move(transfer));
    }
    loop.active.clear();
    for (auto* queue : {&loop.pending, &loop.resolving}) {
        for (auto& transfer : *queue)
            discard_transfer(std::move(transfer));
        queue->clear();
    }
    for (Retry& retry : loop.retries)
        discard_transfer(std::move(retry.transfer));
    loop.retries.clear();
}

void Engine::collect_work(IoLoop& loop) noexcept {
    try {
        take_http(loop);
        if (loop.cancellation_pending.exchange(false, std::memory_order_acq_rel))
            discard_cancelled_http(loop);

        const auto now = SteadyClock::now();
        for (auto iterator = loop.retries.begin(); iterator != loop.retries.end();) {
            if (iterator->due > now) {
                ++iterator;
                continue;
            }
            loop.pending.push_back(std::move(iterator->transfer));
            iterator = loop.retries.erase(iterator);
        }
    } catch (const std::bad_alloc&) {
        // A failed push leaves the transfer in its queue for a later pass.
    }
}

void Engine::take_http(IoLoop& loop) {
    if (http_backlog_.load(std::memory_order_acquire) == 0)
        return;
    // Let a lower loop with room take the queue first.
    for (const auto& lower : loops_) {
        if (lower.get() == &loop)
            break;
        if (lower->occupied.load(std::memory_order_seq_cst) < lower->limit)
            return;
    }
    std::size_t left = 0;
    {
        std::lock_guard lock(http_mutex_);
        while (loop.slots_taken() < loop.limit && !http_queue_.empty()) {
            loop.pending.push_back(std::move(http_queue_.front()));
            http_queue_.pop_front();
        }
        left = http_queue_.size();
        http_backlog_.store(left, std::memory_order_seq_cst);
    }
    publish_occupied(loop);
    // Wake another loop if transfers remain.
    if (left > 0)
        wake_for_backlog(&loop);
}

void Engine::discard_cancelled_http(IoLoop& loop) noexcept {
    discard_cancelled(loop.pending);
    discard_cancelled(loop.resolving);
    discard_cancelled(loop.retries);
    for (auto entry = loop.active.begin(); entry != loop.active.end();) {
        if (!entry->second->batch->is_cancelled()) {
            ++entry;
            continue;
        }
        auto transfer = std::move(entry->second);
        entry = loop.active.erase(entry);
        curl_multi_remove_handle(loop.multi.get(), transfer->easy.get());
        discard_transfer(std::move(transfer));
    }
}

void Engine::start_pending(IoLoop& loop) noexcept {
    const auto start_front = [&](std::deque<std::unique_ptr<Transfer>>& queue, bool prepared) {
        auto transfer = std::move(queue.front());
        queue.pop_front();
        if (transfer->batch->is_cancelled())
            discard_transfer(std::move(transfer));
        else
            start_transfer(loop, std::move(transfer), prepared);
    };
    // Transfers that wait again go to the back, behind the ones counted here.
    for (std::size_t waiting = loop.resolving.size(); waiting > 0; --waiting)
        start_front(loop.resolving, true);
    while (loop.has_room() && !loop.pending.empty())
        start_front(loop.pending, false);
}

void Engine::start_transfer(IoLoop& loop, std::unique_ptr<Transfer> transfer,
                            bool prepared) noexcept {
    const auto fail = [&](karu_status status, const auto&... detail) {
        // Harmless when the handle never joined.
        if (transfer->easy)
            curl_multi_remove_handle(loop.multi.get(), transfer->easy.get());
        finish_transfer(std::move(transfer), status, detail...);
    };
    // Every step leaves the transfer here when it fails or throws.
    try {
        if (const Step ready = prepared ? in_time(*transfer) : build_request(*transfer); !ready)
            return fail(ready.error().status, ready.error().detail);
        const auto resolved = resolve_host(*transfer);
        if (!resolved)
            return fail(resolved.error().status, resolved.error().detail);
        if (!*resolved) {
            loop.resolving.push_back(std::move(transfer));
            return;
        }
        if (const Step attached = attach_handle(loop, *transfer); !attached)
            return fail(attached.error().status, attached.error().detail);
        std::unique_ptr<Transfer>& slot = loop.active[transfer.get()];
        slot = std::move(transfer);
    } catch (const std::bad_alloc&) {
        fail(KARU_ERR_NOMEM, "out of memory preparing request");
    } catch (const std::exception& error) {
        fail(KARU_ERR_INVALID, "could not prepare request: ", error.what());
    } catch (...) {
        fail(KARU_ERR_INVALID, "could not prepare request: unknown C++ exception");
    }
}

std::expected<void, transport::Failure> Engine::build_request(Transfer& transfer) {
    HttpExchange& exchange = *transfer.exchange;
    exchange.deadline.start(options_.request_timeout_seconds);
    if (Step ready = in_time(transfer); !ready)
        return ready;
    if (!transport::ensure_sink(transfer)) {
        return std::unexpected(transport::Failure{
            KARU_ERR_NOMEM, "out of memory allocating a coalesced transfer buffer"});
    }

    const Locator& locator = *transfer.locator;
    if (exchange.region_hint.empty())
        exchange.region_hint = request_builder_.known_region(locator);
    const bool with_credentials = RequestBuilder::needs_credentials(locator.resolved.backend);
    // The credential workers resolve these transfers before queue_http().
    assert(!with_credentials || exchange.credentials_ready);
    const std::uint64_t first = transfer.offset + exchange.resumed;
    const std::uint64_t length = transfer.length - exchange.resumed;
    const std::string_view pin = transport::version_pin(transfer);
    auto request =
        with_credentials
            ? request_builder_.materialize(locator, exchange.credentials, first, length,
                                           exchange.region_hint, pin)
            : request_builder_.prepare(locator, first, length, exchange.region_hint, pin);
    if (!request) {
        return std::unexpected(
            transport::Failure{request.error().status, std::move(request.error().message)});
    }
    if (Step ready = in_time(transfer); !ready)
        return ready;
    exchange.request_url = std::move(request->url);
    exchange.request_range = std::move(request->range);
    exchange.request_headers = std::move(request->headers);
    exchange.http = std::make_unique<HttpRequestOptions>(std::move(request->http));
    if (!request->routing_region.empty())
        exchange.region_hint = std::move(request->routing_region);
    return {};
}

std::expected<bool, transport::Failure> Engine::resolve_host(Transfer& transfer) {
    HostResolver::Entry host;
    if (transfer.exchange->http->proxy.empty())
        host = resolver_.entry(transfer.exchange->request_url);
    if (host.waiting)
        return false;
    transfer.resolve.reset();
    if (!host.resolve.empty()) {
        transfer.resolve.reset(curl_slist_append(nullptr, host.resolve.c_str()));
        if (!transfer.resolve) {
            return std::unexpected(
                transport::Failure{KARU_ERR_NOMEM, "out of memory preparing request"});
        }
    }
    return true;
}

std::expected<void, transport::Failure> Engine::attach_handle(IoLoop& loop, Transfer& transfer) {
    if (loop.easy_pool.empty()) {
        transfer.easy.reset(curl_easy_init());
    } else {
        transfer.easy = std::move(loop.easy_pool.back());
        loop.easy_pool.pop_back();
    }
    if (!transfer.easy) {
        return std::unexpected(transport::Failure{KARU_ERR_NOMEM, "curl_easy_init: out of memory"});
    }
    transfer.exchange->buffers = std::make_unique<HttpBuffers>();
    if (auto configured = transport::configure(transfer, share_.get(), options_); !configured) {
        return std::unexpected(transport::Failure{
            KARU_ERR_NETWORK, "could not configure HTTP request: " + configured.error()});
    }
    const CURLMcode added = curl_multi_add_handle(loop.multi.get(), transfer.easy.get());
    if (added != CURLM_OK) {
        return std::unexpected(transport::Failure{
            KARU_ERR_NETWORK, concat("curl_multi_add_handle: ", curl_multi_strerror(added))});
    }
    return {};
}

void Engine::recycle_handle(IoLoop& loop, Transfer& transfer) noexcept {
    if (!transfer.easy)
        return;
    curl_easy_reset(transfer.easy.get());
    // A reset keeps this pointer, and the list dies with the transfer.
    curl_easy_setopt(transfer.easy.get(), CURLOPT_RESOLVE, static_cast<curl_slist*>(nullptr));
    try {
        loop.easy_pool.push_back(std::move(transfer.easy));
    } catch (...) {
        // The handle is dropped with the transfer instead of pooled.
    }
}

void Engine::fail_active(IoLoop& loop, CURLMcode code) noexcept {
    for (auto& [key, transfer] : loop.active) {
        curl_multi_remove_handle(loop.multi.get(), transfer->easy.get());
        finish_transfer(std::move(transfer), KARU_ERR_NETWORK,
                        "curl_multi_perform: ", curl_multi_strerror(code));
    }
    loop.active.clear();
}

void Engine::complete_transfer(IoLoop& loop, CURL* easy, CURLcode result) noexcept {
    Transfer* key = nullptr;
    curl_easy_getinfo(easy, CURLINFO_PRIVATE, &key);
    auto node = loop.active.extract(key);
    if (node.empty())
        return;
    curl_multi_remove_handle(loop.multi.get(), easy);
    std::unique_ptr<Transfer> transfer = std::move(node.mapped());
    // Publish the free slot before delivering the completion.
    publish_occupied(loop);

    HttpExchange& exchange = *transfer->exchange;
    if (exchange.head.status == 0)
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &exchange.head.status);
    count_response(*transfer);
    const auto finish = [&](karu_status status, std::string_view detail = {}) {
        recycle_handle(loop, *transfer);
        finish_transfer(std::move(transfer), status, detail);
    };
    // Every push below leaves the transfer here when it throws.
    try {
        if (result == CURLE_OK)
            transport::finish_response(*transfer);
        if (transport::succeeded(*transfer, result))
            return finish(KARU_OK);
        if (exchange.deadline.expired())
            return finish(KARU_TIMEOUT, transport::timed_out(*transfer).detail);

        if (correct_region(*transfer)) {
            recycle_handle(loop, *transfer);
            loop.pending.push_front(std::move(transfer));
            return;
        }
        if (drop_expired_credentials(*transfer)) {
            recycle_handle(loop, *transfer);
            {
                std::lock_guard lock(queue_mutex_);
                credential_queue_.push_front(std::move(transfer));
            }
            credential_cv_.notify_one();
            return;
        }
        if (plan_retry(*transfer, result)) {
            const auto delay = transport::detail::retry_delay(
                exchange.attempt, exchange.head.retry_after, loop.random);
            if (!exchange.deadline.can_wait_for(delay)) {
                return finish(KARU_TIMEOUT,
                              transport::timed_out(
                                  *transfer, "request timeout leaves no time for another attempt")
                                  .detail);
            }
            recycle_handle(loop, *transfer);
            loop.retries.emplace_back(SteadyClock::now() + delay, std::move(transfer));
            return;
        }
        const transport::Failure failed = transport::failure(*transfer, result);
        finish(failed.status, failed.detail);
    } catch (const std::bad_alloc&) {
        finish_transfer(std::move(transfer), KARU_ERR_NOMEM, "out of memory completing request");
    } catch (const std::exception& error) {
        finish_transfer(std::move(transfer), KARU_ERR_INVALID,
                        "could not complete request: ", error.what());
    } catch (...) {
        finish_transfer(std::move(transfer), KARU_ERR_INVALID,
                        "could not complete request: unknown C++ exception");
    }
}

bool Engine::correct_region(Transfer& transfer) {
    HttpExchange& exchange = *transfer.exchange;
    if (exchange.region_retried)
        return false;
    std::string region = transport::detail::corrected_region(
        transfer.locator->resolved.backend, exchange.head, exchange.buffers->error_body.text(),
        exchange.region_hint);
    if (region.empty())
        return false;
    request_builder_.remember_region(*transfer.locator, region);
    exchange.region_hint = std::move(region);
    exchange.region_retried = true;
    return true;
}

bool Engine::drop_expired_credentials(Transfer& transfer) {
    HttpExchange& exchange = *transfer.exchange;
    if (exchange.credentials_retried || !transport::detail::credentials_expired(transfer))
        return false;
    request_builder_.invalidate_credentials(*transfer.locator, exchange.credentials.generation);
    BatchCounters& counters = transfer.batch->counters;
    counters.add(counters.credential_refreshes, 1);
    exchange.credentials_retried = true;
    exchange.credentials = {};
    exchange.credentials_ready = false;
    return true;
}

bool Engine::plan_retry(Transfer& transfer, CURLcode result) {
    HttpExchange& exchange = *transfer.exchange;
    if (transport::unreachable(result))
        ++exchange.unreachable_attempts;
    if (exchange.attempt + 1 >= options_.max_attempts ||
        exchange.unreachable_attempts >= transport::kUnreachableAttempts ||
        !transport::retryable(transfer, result)) {
        return false;
    }
    ++exchange.attempt;
    BatchCounters& counters = transfer.batch->counters;
    counters.add(counters.retries, 1);
    const std::uint64_t kept = exchange.resumed;
    transport::plan_resume(transfer);
    if (exchange.resumed > kept)
        counters.add(counters.resumed, 1);
    return true;
}

void Engine::wait_for_work(IoLoop& loop, int running) noexcept {
    // Skip polling when queued work can start now.
    const bool room = loop.has_room();
    int timeout_ms = 50;
    if (room && (!loop.pending.empty() || http_backlog_.load(std::memory_order_acquire) != 0)) {
        timeout_ms = 0;
    } else if (!loop.retries.empty()) {
        const auto next = std::min_element(loop.retries.begin(), loop.retries.end(),
                                           [](const Retry& left, const Retry& right) {
                                               return left.due < right.due;
                                           })
                              ->due;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(next - SteadyClock::now())
                .count();
        timeout_ms = static_cast<int>(std::clamp<std::int64_t>(remaining, 0, 50));
    } else if (running == 0 && loop.pending.empty()) {
        timeout_ms = 200;
    }
    // Recheck waiting transfers, in case a lookup never answers.
    if (!loop.resolving.empty())
        timeout_ms = std::min(timeout_ms, 20);
    // Publish the idle bit before checking the queue. With seq_cst on
    // both sides, either the producer sees the bit and wakes us, or we
    // see its queued work before polling.
    bool announced = false;
    if (room && timeout_ms != 0) {
        idle_loops_.fetch_or(loop.bit, std::memory_order_seq_cst);
        announced = true;
        if (http_backlog_.load(std::memory_order_seq_cst) != 0)
            timeout_ms = 0;
    }
    int descriptors = 0;
    curl_multi_poll(loop.multi.get(), nullptr, 0, timeout_ms, &descriptors);
    if (announced)
        idle_loops_.fetch_and(~loop.bit, std::memory_order_seq_cst);
}

} // namespace karu
