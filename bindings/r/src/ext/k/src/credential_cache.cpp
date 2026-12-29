#include "credential_cache.hpp"

#include "backends/contract.hpp"
#include "backends/credentials.hpp"
#include "uri.hpp"

#include <algorithm>
#include <ctime>
#include <exception>
#include <limits>
#include <mutex>
#include <new>

namespace karu {
namespace {

constexpr std::int64_t kStaticCredentialTtlSeconds = 60;
constexpr std::int64_t kFailedRefreshRetrySeconds = 5;
// A custom provider picks its own cache_prefix, possibly one per object.
constexpr std::size_t kMaxEntries = 1024;

std::expected<ProviderCredentials, RequestError>
load_credentials(const std::function<std::expected<ProviderCredentials, RequestError>()>& load) {
    try {
        try {
            return load();
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& error) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, std::string("credential provider: ") + error.what()});
        } catch (...) {
            return std::unexpected(RequestError{KARU_ERR_CREDENTIALS,
                                                "credential provider raised an unknown exception"});
        }
    } catch (...) {
        // The message itself could not be allocated, so none is.
        return std::unexpected(RequestError{KARU_ERR_NOMEM, {}});
    }
}

bool has_secret(const ProviderCredentials& credentials) noexcept {
    return !credentials.access_key_id.empty() || !credentials.secret_access_key.empty() ||
           !credentials.session_token.empty() || !credentials.bearer_token.empty() ||
           !credentials.sas_token.empty();
}

std::string credential_family(std::string_view source, karu_credentials_kind kind) {
    std::string family(source);
    family.push_back('\n');
    family += std::to_string(static_cast<int>(kind));
    family.push_back('\n');
    return family;
}

std::string credential_key(std::string_view family, std::string_view scope) {
    std::string key;
    key.reserve(family.size() + scope.size());
    key.append(family);
    key.append(scope);
    return key;
}

std::string native_credential_key(const ConfigSnapshot& config,
                                  const backends::CloudProvider& provider, std::string_view path) {
    return credential_key(credential_family("native", provider.credentials_kind),
                          config.scope_key(path, provider.credential_options));
}

} // namespace

CredentialCache::CredentialCache(Clock clock) : clock_(std::move(clock)) {}

std::int64_t CredentialCache::now() const {
    return clock_ ? clock_() : static_cast<std::int64_t>(std::time(nullptr));
}

std::int64_t CredentialCache::refresh_time(const ProviderCredentials& credentials, std::int64_t now,
                                           bool refresh_static) noexcept {
    if (credentials.expires_at == 0) {
        return refresh_static ? now + kStaticCredentialTtlSeconds
                              : std::numeric_limits<std::int64_t>::max();
    }
    if (credentials.expires_at <= now)
        return now;
    const std::int64_t lifetime = credentials.expires_at - now;
    const std::int64_t margin = std::clamp<std::int64_t>(lifetime / 10, 1, 60);
    return std::max<std::int64_t>(now + 1, credentials.expires_at - margin);
}

bool CredentialCache::valid(const Entry& entry, std::int64_t now) noexcept {
    return entry.credentials.expires_at == 0 || now < entry.credentials.expires_at;
}

bool CredentialCache::fresh(const Entry& entry, std::int64_t now) noexcept {
    return now < entry.refresh_at && valid(entry, now);
}

std::uint64_t CredentialCache::store(std::string key, const ProviderCredentials& credentials,
                                     std::int64_t refresh_at, std::int64_t now) {
    std::erase_if(entries_, [&](const auto& entry) { return !valid(entry.second, now); });
    if (entries_.size() >= kMaxEntries && !entries_.contains(key))
        entries_.clear();
    entries_.insert_or_assign(std::move(key), Entry{credentials, refresh_at, ++generation_});
    return generation_;
}

std::string CredentialCache::lookup_key(const ConfigSnapshot& config,
                                        const backends::CloudProvider& provider,
                                        std::string_view path) {
    // A callback chooses its cache scope, so its lookups can only be named by
    // the exact path.
    return config.provider(provider.credentials_kind) != nullptr
               ? credential_key(credential_family("custom", provider.credentials_kind), path)
               : native_credential_key(config, provider, path);
}

std::expected<ProviderCredentials, RequestError>
CredentialCache::lookup(const Source& source, std::uint64_t* generation) {
    std::uint64_t ignored = 0;
    std::uint64_t& loaded_from = generation != nullptr ? *generation : ignored;
    std::shared_ptr<Flight> flight;
    {
        std::unique_lock lock(mutex_);
        const std::int64_t checked_at = now();
        if (const Entry* entry =
                source.find([&](const Entry& candidate) { return fresh(candidate, checked_at); })) {
            loaded_from = entry->generation;
            return entry->credentials;
        }
        if (const auto current = flights_.find(source.key); current != flights_.end()) {
            const auto current_flight = current->second;
            current_flight->ready.wait(lock, [&] { return current_flight->done; });
            loaded_from = current_flight->generation;
            return *current_flight->result;
        }
        flight = std::make_shared<Flight>();
        flights_.emplace(source.key, flight);
    }

    auto loaded = load_credentials(source.load);

    std::unique_lock lock(mutex_);
    // Declared after the lock so the final Flight owner is released while the
    // mutex is still held, including while copying the return value.
    const auto completed = std::move(flight);
    const std::int64_t loaded_at = now();
    try {
        if (loaded && has_secret(*loaded)) {
            const std::string key = source.cache_key(*loaded);
            if (!key.empty() && !completed->invalidated) {
                completed->generation =
                    store(key, *loaded, refresh_time(*loaded, loaded_at, source.reread_static),
                          loaded_at);
            }
        } else if (Entry* entry = source.find(
                       [&](const Entry& candidate) { return valid(candidate, loaded_at); })) {
            // Credentials outlive a failed refresh for as long as they are valid.
            ProviderCredentials kept = entry->credentials;
            entry->refresh_at = loaded_at + kFailedRefreshRetrySeconds;
            completed->generation = entry->generation;
            loaded = std::move(kept);
        }
    } catch (...) {
        // The cache must not strand waiters or fail a usable credential load.
    }
    completed->result.emplace(std::move(loaded));
    completed->done = true;
    if (const auto current = flights_.find(source.key);
        current != flights_.end() && current->second == completed) {
        flights_.erase(current);
    }
    completed->ready.notify_all();
    loaded_from = completed->generation;
    return *completed->result;
}

std::expected<ProviderCredentials, RequestError>
CredentialCache::custom(const ConfigSnapshot& config, karu_credentials_kind kind,
                        std::string_view path, std::uint64_t* generation) {
    const auto callback = config.provider(kind);
    if (!callback)
        return std::unexpected(RequestError{KARU_ERR_CREDENTIALS, {}});

    const std::string family = credential_family("custom", kind);
    Source source;
    source.key = credential_key(family, path);
    source.find = [&](const std::function<bool(const Entry&)>& accepts) {
        Entry* best = nullptr;
        for (auto& [key, entry] : entries_) {
            const std::string& prefix = entry.credentials.cache_prefix;
            if (key.starts_with(family) && path_prefix_matches(path, prefix) && accepts(entry) &&
                (best == nullptr || prefix.size() > best->credentials.cache_prefix.size())) {
                best = &entry;
            }
        }
        return best;
    };
    source.load = [&]() -> std::expected<ProviderCredentials, RequestError> {
        auto value = backends::copy_callback_credentials(callback, kind, path);
        if (!value)
            return value;
        value->cache_prefix = canonical_vsi_path(value->cache_prefix);
        if (!value->cache_prefix.empty() && !path_prefix_matches(path, value->cache_prefix)) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS,
                             "custom credential cache_prefix does not contain the requested path"});
        }
        if (value->expires_at != 0 && value->expires_at <= now()) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "custom credential provider returned expired credentials"});
        }
        return value;
    };
    source.cache_key = [&](const ProviderCredentials& loaded) {
        return loaded.cache_prefix.empty() ? std::string{}
                                           : credential_key(family, loaded.cache_prefix);
    };
    return lookup(source, generation);
}

std::expected<ProviderCredentials, RequestError>
CredentialCache::native(const ConfigSnapshot& config, const backends::CloudProvider& provider,
                        std::string_view path, std::uint64_t* generation) {
    Source source;
    source.key = native_credential_key(config, provider, path);
    source.find = [&](const std::function<bool(const Entry&)>& accepts) {
        const auto found = entries_.find(source.key);
        return found != entries_.end() && accepts(found->second) ? &found->second : nullptr;
    };
    source.load = [&]() -> std::expected<ProviderCredentials, RequestError> {
        auto value = provider.load_credentials(config, path);
        if (value && value->expires_at != 0 && value->expires_at <= now()) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "credential provider returned expired credentials"});
        }
        return value;
    };
    source.cache_key = [&](const ProviderCredentials&) { return source.key; };
    // Keys without an expiration come from files that may change.
    source.reread_static = true;
    return lookup(source, generation);
}

void CredentialCache::invalidate(const ConfigSnapshot& config,
                                 const backends::CloudProvider& provider, std::string_view path,
                                 bool custom, std::uint64_t generation) {
    std::unique_lock lock(mutex_);
    // With a known generation, a lookup in flight is the reload a sibling
    // already started, so it is left alone. Without one, mark it too, otherwise
    // its late result could refill the entry rejected by the server.
    const auto drop_flight = [&](const std::string& key) {
        if (generation != 0)
            return;
        if (const auto flight = flights_.find(key); flight != flights_.end()) {
            flight->second->invalidated = true;
            flights_.erase(flight);
        }
    };
    const auto rejected = [&](const Entry& entry) {
        return generation == 0 || entry.generation == generation;
    };
    if (!custom) {
        const std::string key = native_credential_key(config, provider, path);
        if (const auto found = entries_.find(key);
            found != entries_.end() && rejected(found->second))
            entries_.erase(found);
        drop_flight(key);
        return;
    }

    const std::string family = credential_family("custom", provider.credentials_kind);
    drop_flight(credential_key(family, path));
    for (auto iterator = entries_.begin(); iterator != entries_.end();) {
        if (iterator->first.starts_with(family) &&
            path_prefix_matches(path, iterator->second.credentials.cache_prefix) &&
            rejected(iterator->second)) {
            iterator = entries_.erase(iterator);
        } else {
            ++iterator;
        }
    }
}

} // namespace karu
