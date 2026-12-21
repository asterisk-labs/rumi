#include "rumi/rumi.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace rumi {
namespace {

// Each calling thread reuses its own connection pool, except on Windows. A
// configuration change is noticed when the next TransportSession asks for the
// client.
#ifndef _WIN32
thread_local std::shared_ptr<karu_client> cached_transport_client;
#else
// Windows runs thread_local destructors under the loader lock, where a
// client's worker threads cannot be joined. So the process shares one client
// that is never freed, and the module is pinned so that it is never unloaded
// under the client's threads. ExitProcess stops those threads first.
struct ProcessClient {
    std::mutex mutex;
    std::shared_ptr<karu_client> client;
};

ProcessClient& process_client() noexcept
{
    alignas(ProcessClient) static unsigned char storage[sizeof(ProcessClient)];
    static ProcessClient* const shared = ::new (storage) ProcessClient;
    return *shared;
}

void pin_module() noexcept
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                           | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&pin_module), &module);
}
#endif

std::unexpected<std::string>
transport_error(std::string_view action, const char* uri,
                karu_status status)
{
    const char* detail = karu_last_error();
    std::string message(action);
    if (uri && *uri) {
        message += ' ';
        message += uri;
    }
    message += ": ";
    message += detail && *detail ? detail : karu_status_string(status);
    return std::unexpected(std::move(message));
}

}  // namespace


TransportSession::~TransportSession() = default;

karu_client* TransportSession::client() noexcept
{
    if (initialized_) return client_.get();
    initialized_ = true;

    karu_config* config = nullptr;
    status_ = karu_config_create(&config);
    if (status_ != KARU_OK) return nullptr;

    // Declared before the lock, so a replaced client is freed after unlocking.
    std::shared_ptr<karu_client> replaced;
#ifdef _WIN32
    ProcessClient& shared = process_client();
    const std::lock_guard lock(shared.mutex);
    std::shared_ptr<karu_client>& cached = shared.client;
#else
    std::shared_ptr<karu_client>& cached = cached_transport_client;
#endif
    if (cached) {
        int matches = 0;
        status_ = karu_client_matches_config(cached.get(), config, &matches);
        if (status_ != KARU_OK) {
            karu_config_free(config);
            return nullptr;
        }
        if (matches) {
            client_ = cached;
            karu_config_free(config);
            return client_.get();
        }
    }

    karu_client* created = nullptr;
    status_ = karu_client_create(config, &created);
    karu_config_free(config);
    if (status_ != KARU_OK) return nullptr;

    try {
        client_ = std::shared_ptr<karu_client>(created, karu_client_free);
    } catch (...) {
        // The constructor calls the deleter if it throws.
        status_ = KARU_ERR_NOMEM;
        return nullptr;
    }
#ifdef _WIN32
    pin_module();
#endif
    replaced = std::exchange(cached, client_);
    return client_.get();
}


std::string environment(const char* name) noexcept
{
    try {
#ifdef _WIN32
        // The C runtime's copy of the environment is taken at load.
        std::string value;
        DWORD size = GetEnvironmentVariableA(name, nullptr, 0);
        // The value can grow between the two calls, so ask until it fits.
        while (size > 0) {
            value.resize(size);
            const DWORD written = GetEnvironmentVariableA(name, value.data(), size);
            if (written < size) {
                value.resize(written);
                break;
            }
            size = written;
        }
        return value;
#else
        const char* value = std::getenv(name);
        return value ? std::string(value) : std::string();
#endif
    } catch (const std::bad_alloc&) {
        return {};
    }
}


std::expected<std::unique_ptr<TransportSource>, std::string>
TransportSource::open(const char* path) noexcept
{
    if (!path) {
        return std::unexpected(std::string("could not resolve: path is null"));
    }
    std::unique_ptr<TransportSource> source(
        new (std::nothrow) TransportSource);
    if (!source) {
        return std::unexpected(std::string("out of memory opening ") + path);
    }

    const karu_status status = karu_resolve(path, &source->locator_);
    if (status != KARU_OK) return transport_error("could not resolve", path, status);
    source->remote_ = karu_locator_is_remote(source->locator_) != 0;
    return source;
}

TransportSource::~TransportSource()
{
    karu_locator_free(locator_);
}

std::size_t
TransportSource::read(TransportSession& transport, std::uint64_t offset,
                      std::size_t count, void* buffer,
                      const char* if_match) noexcept
{
    if (count == 0) return 0;
    karu_client* client = transport.client();
    if (!client) return 0;

    const karu_req request{
        locator_, offset, static_cast<std::uint64_t>(count), buffer,
        nullptr, if_match,
    };
    return karu_client_fetch(client, &request, 1) == KARU_OK ? count : 0;
}

std::expected<std::uint64_t, std::string>
TransportSource::size(TransportSession& transport) const
{
    karu_client* client = transport.client();
    if (!client) {
        return transport_error("could not initialize transport for",
                               karu_locator_uri(locator_), transport.status());
    }

    std::uint64_t result = 0;
    const karu_status status = karu_client_size(client, locator_, &result);
    if (status != KARU_OK) {
        return transport_error("could not open", karu_locator_uri(locator_),
                               status);
    }
    return result;
}

std::expected<SourceEnds, std::string>
TransportSource::read_ends(TransportSession& transport,
                           std::span<std::byte> head,
                           std::span<std::byte> tail) const
{
    karu_client* client = transport.client();
    if (!client) {
        return transport_error("could not initialize transport for",
                               karu_locator_uri(locator_), transport.status());
    }

    karu_object_info info = KARU_OBJECT_INFO_INIT;
    const karu_status status = karu_client_read_ends(
        client, locator_, head.data(), head.size(), tail.data(), tail.size(),
        &info);
    if (status != KARU_OK) {
        return transport_error("could not open", karu_locator_uri(locator_),
                               status);
    }
    return SourceEnds{info.size, info.etag};
}

const karu_locator* TransportSource::remote_locator() const noexcept
{
    return remote_ ? locator_ : nullptr;
}

const karu_locator* TransportSource::transport_locator() const noexcept
{
    return locator_;
}

std::size_t
MemorySource::read(TransportSession&, std::uint64_t offset,
                   std::size_t count, void* buffer, const char*) noexcept
{
    if (offset >= size_) return 0;
    const std::size_t n = std::min<std::uint64_t>(count, size_ - offset);
    std::memcpy(buffer, data_ + offset, n);
    return n;
}

std::expected<SourceEnds, std::string>
MemorySource::read_ends(TransportSession&, std::span<std::byte> head,
                        std::span<std::byte> tail) const
{
    const std::size_t head_n = std::min<std::uint64_t>(head.size(), size_);
    const std::size_t tail_n = std::min<std::uint64_t>(tail.size(), size_);
    std::memcpy(head.data(), data_, head_n);
    std::memcpy(tail.data(), data_ + (size_ - tail_n), tail_n);
    return SourceEnds{size_, {}};
}

}  // namespace rumi
