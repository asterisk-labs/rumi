#include "engine.hpp"

#include "../backends/contract.hpp"
#include "../curl_options.hpp"
#include "../platform.hpp"
#include "../text.hpp"
#include "planner.hpp"
#include "transport.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <random>
#include <stdexcept>
#include <utility>

namespace karu {
namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr int kFileWorkers = 4;
constexpr int kCredentialWorkers = 4;

CURLcode initialize_curl() {
    static std::once_flag initialized;
    static CURLcode result = CURLE_FAILED_INIT;
    std::call_once(initialized, [] { result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    return result;
}

void share_lock(CURL*, curl_lock_data data, curl_lock_access, void* user_data) {
    auto& state = *static_cast<CurlShareState*>(user_data);
    state.locks[static_cast<std::size_t>(data) % state.locks.size()].lock();
}

void share_unlock(CURL*, curl_lock_data data, void* user_data) {
    auto& state = *static_cast<CurlShareState*>(user_data);
    state.locks[static_cast<std::size_t>(data) % state.locks.size()].unlock();
}

template <typename Value>
void require_share_option(CURLSH* share, CURLSHoption option, Value value) {
    const CURLSHcode result = curl_share_setopt(share, option, value);
    if (result != CURLSHE_OK)
        throw std::runtime_error(curl_share_strerror(result));
}

template <typename Value> void require_multi_option(CURLM* multi, CURLMoption option, Value value) {
    const CURLMcode result = curl_multi_setopt(multi, option, value);
    if (result != CURLM_OK)
        throw std::runtime_error(curl_multi_strerror(result));
}

std::mt19937 retry_generator(const void* identity) {
    const auto ticks = static_cast<std::uint64_t>(SteadyClock::now().time_since_epoch().count());
    const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(identity));
    std::seed_seq seed{static_cast<std::uint32_t>(os::pid()), static_cast<std::uint32_t>(ticks),
                       static_cast<std::uint32_t>(ticks >> 32), static_cast<std::uint32_t>(address),
                       static_cast<std::uint32_t>(address >> 32)};
    return std::mt19937(seed);
}

} // namespace

Engine::Engine(ConfigSnapshot config)
    : request_builder_(std::move(config)), options_(request_builder_.config().client_options()) {
    const CURLcode initialized = initialize_curl();
    if (initialized != CURLE_OK) {
        throw std::runtime_error(curl_easy_strerror(initialized));
    }

    share_.reset(curl_share_init());
    if (!share_)
        throw std::bad_alloc();

    require_share_option(share_.get(), CURLSHOPT_LOCKFUNC, share_lock);
    require_share_option(share_.get(), CURLSHOPT_UNLOCKFUNC, share_unlock);
    require_share_option(share_.get(), CURLSHOPT_USERDATA, &share_state_);
    require_share_option(share_.get(), CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    require_share_option(share_.get(), CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    // Check the bundle file before starting I/O threads.
    static_cast<void>(running_curl_ca_support());
    size_pool_.reserve(static_cast<std::size_t>(options_.concurrency));

    // Split the client-wide limit, with at least one transfer slot per loop.
    const auto concurrency = static_cast<std::size_t>(options_.concurrency);
    const std::size_t count = std::clamp<std::size_t>(static_cast<std::size_t>(options_.io_threads),
                                                      1, std::min<std::size_t>(concurrency, 64));
    loops_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        auto loop = std::make_unique<IoLoop>();
        loop->bit = std::uint64_t{1} << index;
        loop->random = retry_generator(loop.get());
        loop->limit = concurrency / count + (index < concurrency % count ? 1 : 0);
        loop->multi.reset(curl_multi_init());
        if (!loop->multi)
            throw std::bad_alloc();
        require_multi_option(loop->multi.get(), CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
        require_multi_option(loop->multi.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, 0L);
        require_multi_option(loop->multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, 0L);
        require_multi_option(loop->multi.get(), CURLMOPT_MAXCONNECTS,
                             static_cast<long>(loop->limit));
        loop->easy_pool.reserve(loop->limit);
        loop->active.reserve(loop->limit);
        loops_.push_back(std::move(loop));
    }

    try {
        for (auto& loop : loops_) {
            IoLoop* owned = loop.get();
            loop->thread = std::thread([this, owned] { io_loop(*owned); });
        }
        file_workers_.reserve(kFileWorkers);
        for (int index = 0; index < kFileWorkers; ++index) {
            file_workers_.emplace_back([this] { file_loop(); });
        }
        credential_workers_.reserve(kCredentialWorkers);
        for (int index = 0; index < kCredentialWorkers; ++index) {
            credential_workers_.emplace_back([this] { credential_loop(); });
        }
    } catch (...) {
        stop_workers();
        throw;
    }
}

Engine::~Engine() {
    stop_workers();

    for (auto* queue : {&http_queue_, &file_queue_, &credential_queue_}) {
        for (auto& transfer : *queue)
            discard_transfer(std::move(transfer));
    }
}

void Engine::stop_workers() noexcept {
    resolver_.stop();
    {
        // Publish shutdown while holding the mutex used by file workers for
        // their wait predicate. Without this pairing, a notify can land
        // between the predicate check and the worker actually sleeping.
        std::lock_guard lock(queue_mutex_);
        stop_.store(true, std::memory_order_release);
    }
    file_cv_.notify_all();
    credential_cv_.notify_all();
    wake_loops();
    for (auto& loop : loops_) {
        if (loop->thread.joinable())
            loop->thread.join();
    }
    for (std::thread& worker : file_workers_) {
        if (worker.joinable())
            worker.join();
    }
    for (std::thread& worker : credential_workers_) {
        if (worker.joinable())
            worker.join();
    }
}

std::unique_ptr<BatchCore> Engine::submit(std::span<const Request> requests,
                                          const ClientOptions& plan_options, karu_status& status) {
    auto batch = std::make_unique<BatchCore>();
    if (requests.empty()) {
        status = KARU_OK;
        return batch;
    }

    TransferPlan plan = plan_transfers(*batch, requests, plan_options, status);
    if (status != KARU_OK)
        return batch;

    {
        std::lock_guard lock(batch->mutex);
        std::uint64_t requested = 0;
        for (const auto& transfer : plan.transfers) {
            batch->pending_parts += transfer->parts.size();
            for (const Part& part : transfer->parts)
                requested += part.length;
        }
        batch->pending_parts += plan.immediate.size();
        batch->spare.resize(batch->pending_parts);
        batch->live_transfers = plan.transfers.size();
        batch->counters.add(batch->counters.transfers, plan.transfers.size());
        batch->counters.add(batch->counters.requested_bytes, requested);
    }
    for (Completion& completion : plan.immediate) {
        batch->push(std::move(completion));
    }

    std::deque<std::unique_ptr<Transfer>> ready;
    std::size_t files = 0;
    std::size_t lookups = 0;
    try {
        {
            std::lock_guard lock(queue_mutex_);
            for (auto& transfer : plan.transfers) {
                if (transfer->locator->resolved.backend == Backend::File) {
                    file_queue_.push_back(std::move(transfer));
                    ++files;
                } else if (RequestBuilder::needs_credentials(transfer->locator->resolved.backend)) {
                    credential_queue_.push_back(std::move(transfer));
                    ++lookups;
                } else {
                    ready.push_back(std::move(transfer));
                }
            }
        }
        // Wake only the workers that can take this batch's queued transfers.
        const auto notify = [](std::condition_variable& cv, std::size_t count, int workers) {
            if (count >= static_cast<std::size_t>(workers)) {
                cv.notify_all();
                return;
            }
            for (std::size_t index = 0; index < count; ++index)
                cv.notify_one();
        };
        notify(file_cv_, files, kFileWorkers);
        notify(credential_cv_, lookups, kCredentialWorkers);
        if (!ready.empty()) {
            {
                std::lock_guard lock(http_mutex_);
                for (auto& transfer : ready)
                    http_queue_.push_back(std::move(transfer));
                http_backlog_.store(http_queue_.size(), std::memory_order_seq_cst);
            }
            wake_for_backlog();
        }
    } catch (...) {
        // Workers may already hold the queued transfers, so the batch must outlive them.
        for (auto& transfer : plan.transfers) {
            if (transfer)
                discard_transfer(std::move(transfer));
        }
        for (auto& transfer : ready) {
            if (transfer)
                discard_transfer(std::move(transfer));
        }
        cancel(*batch);
        throw;
    }
    return batch;
}

void Engine::wake_loops() noexcept {
    for (auto& loop : loops_) {
        if (loop->multi)
            curl_multi_wakeup(loop->multi.get());
    }
}

void Engine::publish_occupied(IoLoop& loop) noexcept {
    loop.occupied.store(loop.slots_taken(), std::memory_order_seq_cst);
}

void Engine::wake_for_backlog(const IoLoop* except) noexcept {
    // Wake the first loop with room. A full loop wakes the next one.
    for (auto& loop : loops_) {
        if (loop.get() == except || loop->occupied.load(std::memory_order_seq_cst) >= loop->limit) {
            continue;
        }
        idle_loops_.fetch_and(~loop->bit, std::memory_order_seq_cst);
        curl_multi_wakeup(loop->multi.get());
        return;
    }
    // Counts can lag behind the loops.
    wake_idle_loop();
}

void Engine::wake_idle_loop() noexcept {
    // Clear the bit first so concurrent producers choose different loops.
    std::uint64_t idle = idle_loops_.load(std::memory_order_seq_cst);
    while (idle != 0) {
        const int index = std::countr_zero(idle);
        const std::uint64_t bit = std::uint64_t{1} << index;
        idle &= ~bit;
        if ((idle_loops_.fetch_and(~bit, std::memory_order_seq_cst) & bit) != 0) {
            curl_multi_wakeup(loops_[static_cast<std::size_t>(index)]->multi.get());
            return;
        }
    }
}

void Engine::queue_http(std::unique_ptr<Transfer>&& transfer) {
    {
        std::lock_guard lock(http_mutex_);
        if (stop_.load(std::memory_order_acquire)) {
            discard_transfer(std::move(transfer));
            return;
        }
        http_queue_.push_back(std::move(transfer));
        http_backlog_.store(http_queue_.size(), std::memory_order_seq_cst);
    }
    wake_for_backlog();
}

void Engine::deliver(Transfer& transfer, karu_status status, std::string_view detail) noexcept {
    const auto delivered = [&transfer](const Part& part) -> std::uint64_t {
        if (part.relative_offset + part.length <= transfer.received)
            return part.length;
        return transfer.received > part.relative_offset ? transfer.received - part.relative_offset
                                                        : 0;
    };
    if (status == KARU_OK && !transfer.scratch.empty()) {
        for (const Part& part : transfer.parts) {
            std::memcpy(part.buffer, transfer.scratch.data() + part.relative_offset,
                        static_cast<std::size_t>(delivered(part)));
        }
    }

    BatchCore& batch = *transfer.batch;
    std::lock_guard lock(batch.mutex);
    for (Part& part : transfer.parts) {
        Completion& completion = batch.claim();
        completion = Completion{
            .tag = part.tag,
            .status = status,
            .got = status == KARU_OK ? delivered(part) : 0,
            .buffer = part.buffer,
            .owned_buffer = std::move(part.owned_buffer),
            .detail = {},
        };
        // Without memory for the text, the status still reaches the caller.
        try {
            if (status == KARU_OK && completion.got < part.length) {
                completion.status = KARU_ERR_RANGE;
                completion.detail =
                    ended_early(transfer.locator->resolved, transfer.offset + transfer.received,
                                transfer.offset + part.relative_offset, part.length);
            } else {
                completion.detail = detail;
            }
        } catch (const std::bad_alloc&) {
        }
        if (batch.pending_parts > 0)
            --batch.pending_parts;
    }
    batch.cv.notify_all();
}

void Engine::finish_transfer(std::unique_ptr<Transfer>&& transfer, karu_status status,
                             std::string_view detail) noexcept {
    std::unique_ptr<Transfer> finished = std::move(transfer);
    BatchCore* batch = finished->batch;
    // Publish completions before dropping the last live transfer. A waiter may
    // destroy the batch as soon as transfer_finished() reaches zero.
    // The consumer must see the final count when it receives the last result.
    batch->counters.add(batch->counters.transfers_finished, 1);
    deliver(*finished, status, detail);
    finished.reset();
    batch->transfer_finished();
}

void Engine::finish_transfer(std::unique_ptr<Transfer>&& transfer, karu_status status,
                             std::string_view context, std::string_view cause) noexcept {
    std::string detail;
    try {
        detail = concat(context, cause);
    } catch (...) {
        finish_transfer(std::move(transfer), status, cause);
        return;
    }
    finish_transfer(std::move(transfer), status, detail);
}

void Engine::discard_transfer(std::unique_ptr<Transfer> transfer) noexcept {
    BatchCore* batch = transfer->batch;
    transfer.reset();
    batch->transfer_finished();
}

void Engine::file_loop() {
    while (true) {
        std::unique_ptr<Transfer> transfer;
        {
            std::unique_lock lock(queue_mutex_);
            file_cv_.wait(lock, [this] {
                return stop_.load(std::memory_order_acquire) || !file_queue_.empty();
            });
            if (file_queue_.empty()) {
                if (stop_.load(std::memory_order_acquire))
                    return;
                continue;
            }
            transfer = std::move(file_queue_.front());
            file_queue_.pop_front();
        }

        read_local(std::move(transfer));
    }
}

void Engine::read_local(std::unique_ptr<Transfer> transfer) noexcept {
    try {
        const std::string& path = transfer->locator->resolved.target;
        if (transfer->batch->is_cancelled())
            return discard_transfer(std::move(transfer));
        if (!transport::ensure_sink(*transfer)) {
            return finish_transfer(std::move(transfer), KARU_ERR_NOMEM,
                                   concat(path, ": out of memory staging the read"));
        }
        os::File file;
        if (const std::error_code error = file.open(path)) {
            return finish_transfer(std::move(transfer), KARU_ERR_IO,
                                   concat(path, ": ", error.message()));
        }

        std::string failure;
        while (transfer->received < transfer->length && !transfer->batch->is_cancelled()) {
            const auto read =
                file.read_at(transfer->sink + transfer->received,
                             static_cast<std::size_t>(transfer->length - transfer->received),
                             transfer->offset + transfer->received);
            if (!read) {
                failure = concat(path, ": ", read.error().message());
                break;
            }
            if (*read == 0)
                break;
            transfer->received += *read;
        }

        BatchCounters& counters = transfer->batch->counters;
        counters.add(counters.received_bytes, transfer->received);
        if (transfer->batch->is_cancelled())
            discard_transfer(std::move(transfer));
        else if (!failure.empty())
            finish_transfer(std::move(transfer), KARU_ERR_IO, failure);
        else
            finish_transfer(std::move(transfer), KARU_OK);
    } catch (const std::bad_alloc&) {
        finish_transfer(std::move(transfer), KARU_ERR_NOMEM, "out of memory reading a local file");
    } catch (const std::exception& error) {
        finish_transfer(std::move(transfer), KARU_ERR_IO,
                        "could not read a local file: ", error.what());
    } catch (...) {
        finish_transfer(std::move(transfer), KARU_ERR_IO,
                        "could not read a local file: unknown C++ exception");
    }
}

void Engine::credential_loop() {
    // Profile helpers, metadata endpoints, and user callbacks may block. Keep
    // them away from the curl event loop.
    while (true) {
        std::unique_ptr<Transfer> transfer;
        {
            std::unique_lock lock(queue_mutex_);
            credential_cv_.wait(lock, [this] {
                return stop_.load(std::memory_order_acquire) || !credential_queue_.empty();
            });
            if (stop_.load(std::memory_order_acquire))
                return;
            transfer = std::move(credential_queue_.front());
            credential_queue_.pop_front();
        }
        look_up_credentials(std::move(transfer));
    }
}

void Engine::look_up_credentials(std::unique_ptr<Transfer> transfer) noexcept {
    transfer->exchange->lookup_started = RequestDeadline::Clock::now();
    // The lookup outlives a cancelled batch, so it holds the locator and not the
    // transfer.
    const std::shared_ptr<const Locator> locator = transfer->locator;
    std::string name;
    std::vector<std::unique_ptr<Transfer>> waiting;
    try {
        name = request_builder_.credential_lookup(*locator);
        if (name.empty())
            waiting.push_back(std::move(transfer));
        else if (!join_lookup(name, std::move(transfer)))
            return;
    } catch (...) {
        finish_transfer(std::move(transfer), KARU_ERR_NOMEM, "out of memory resolving credentials");
        return;
    }

    std::expected<ResolvedCredentials, RequestError> credentials;
    try {
        credentials = request_builder_.resolve_credentials(*locator);
    } catch (...) {
        // Loaders report their own failures, so this is an allocation.
        credentials = std::unexpected(RequestError{KARU_ERR_NOMEM, {}});
    }
    if (!name.empty()) {
        std::lock_guard lock(queue_mutex_);
        waiting = std::move(credential_lookups_.extract(name).mapped());
    }
    for (std::unique_ptr<Transfer>& ready : waiting)
        continue_with(std::move(ready), credentials);
}

bool Engine::join_lookup(const std::string& name, std::unique_ptr<Transfer>&& transfer) {
    std::lock_guard lock(queue_mutex_);
    // cancel() marks the batch before it takes this lock.
    if (transfer->batch->is_cancelled()) {
        discard_transfer(std::move(transfer));
        return false;
    }
    const auto [lookup, first] = credential_lookups_.try_emplace(name);
    try {
        lookup->second.push_back(std::move(transfer));
    } catch (...) {
        if (first)
            credential_lookups_.erase(lookup);
        throw;
    }
    return first;
}

void Engine::continue_with(
    std::unique_ptr<Transfer> transfer,
    const std::expected<ResolvedCredentials, RequestError>& credentials) noexcept {
    try {
        if (transfer->batch->is_cancelled()) {
            discard_transfer(std::move(transfer));
        } else if (!credentials) {
            const RequestError error = credential_error(*transfer->locator, credentials.error());
            finish_transfer(std::move(transfer), error.status,
                            error.message.empty() ? "out of memory resolving credentials"
                                                  : std::string_view(error.message));
        } else if (transfer->exchange->deadline.expired()) {
            const transport::Failure late = transport::timed_out(*transfer);
            finish_transfer(std::move(transfer), late.status, late.detail);
        } else {
            transfer->exchange->deadline.charge(RequestDeadline::Clock::now() -
                                                transfer->exchange->lookup_started);
            transfer->exchange->credentials = *credentials;
            transfer->exchange->credentials_ready = true;
            queue_http(std::move(transfer));
        }
    } catch (...) {
        finish_transfer(std::move(transfer), KARU_ERR_NOMEM, "out of memory resolving credentials");
    }
}

void Engine::cancel(BatchCore& batch) {
    {
        // No live transfers means no workers need cancellation or a wait.
        std::lock_guard lock(batch.mutex);
        if (batch.live_transfers == 0) {
            batch.cancelled.store(true, std::memory_order_release);
            return;
        }
    }
    batch.cancelled.store(true, std::memory_order_release);
    batch.cv.notify_all();

    {
        std::lock_guard lock(queue_mutex_);
        discard_cancelled(file_queue_);
        discard_cancelled(credential_queue_);
        for (auto& [name, waiting] : credential_lookups_)
            discard_cancelled(waiting);
    }

    {
        std::lock_guard lock(http_mutex_);
        discard_cancelled(http_queue_);
        http_backlog_.store(http_queue_.size(), std::memory_order_seq_cst);
    }

    for (auto& loop : loops_)
        loop->cancellation_pending.store(true, std::memory_order_release);
    wake_loops();

    // Caller-owned destinations are safe to release once every transfer has
    // left its worker or the curl event loop.
    std::unique_lock lock(batch.mutex);
    batch.cv.wait(lock, [&batch] { return batch.live_transfers == 0; });
}

} // namespace karu
