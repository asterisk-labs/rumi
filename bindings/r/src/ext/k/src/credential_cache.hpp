#ifndef KARU_CREDENTIAL_CACHE_HPP
#define KARU_CREDENTIAL_CACHE_HPP

#include "config.hpp"
#include "request.hpp"

#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace karu {

namespace backends {
struct CloudProvider;
}

class CredentialCache {
  public:
    using Clock = std::function<std::int64_t()>;

    explicit CredentialCache(Clock clock = {});

    // generation, when given, receives the cache load the credentials came
    // from, or 0 when they were not cached.
    [[nodiscard]] std::expected<ProviderCredentials, RequestError>
    custom(const ConfigSnapshot& config, karu_credentials_kind kind, std::string_view path,
           std::uint64_t* generation = nullptr);

    [[nodiscard]] std::expected<ProviderCredentials, RequestError>
    native(const ConfigSnapshot& config, const backends::CloudProvider& provider,
           std::string_view path, std::uint64_t* generation = nullptr);

    // Names the lookup that custom() or native() makes for path. Lookups with one
    // name have one result.
    [[nodiscard]] static std::string lookup_key(const ConfigSnapshot& config,
                                                const backends::CloudProvider& provider,
                                                std::string_view path);

    // Drops the entry a rejected request was signed with. Siblings that fail
    // with the same generation after a reload leave the new entry alone; 0 drops
    // whatever is cached, including a lookup still in flight.
    void invalidate(const ConfigSnapshot& config, const backends::CloudProvider& provider,
                    std::string_view path, bool custom, std::uint64_t generation = 0);

  private:
    struct Entry {
        ProviderCredentials credentials;
        std::int64_t refresh_at = 0;
        std::uint64_t generation = 0;
    };

    struct Flight {
        // Callers waiting on the same lookup share its result.
        std::condition_variable ready;
        bool done = false;
        bool invalidated = false;
        std::uint64_t generation = 0;
        std::optional<std::expected<ProviderCredentials, RequestError>> result;
    };

    // Where one lookup reads from: the cache first, then a load shared by
    // everyone who asks meanwhile.
    struct Source {
        std::string key;
        // The best cached entry that is accepted, or null. Called with mutex_ held.
        std::function<Entry*(const std::function<bool(const Entry&)>& accepts)> find;
        std::function<std::expected<ProviderCredentials, RequestError>()> load;
        // Empty when the credentials must not be cached.
        std::function<std::string(const ProviderCredentials&)> cache_key;
        bool reread_static = false;
    };

    [[nodiscard]] std::expected<ProviderCredentials, RequestError>
    lookup(const Source& source, std::uint64_t* generation);
    [[nodiscard]] static std::int64_t refresh_time(const ProviderCredentials& credentials,
                                                   std::int64_t now, bool refresh_static) noexcept;
    [[nodiscard]] static bool valid(const Entry& entry, std::int64_t now) noexcept;
    // Valid and not yet due for a refresh.
    [[nodiscard]] static bool fresh(const Entry& entry, std::int64_t now) noexcept;
    [[nodiscard]] std::int64_t now() const;
    std::uint64_t store(std::string key, const ProviderCredentials& credentials,
                        std::int64_t refresh_at, std::int64_t now);

    Clock clock_;
    std::mutex mutex_;
    std::uint64_t generation_ = 0;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, std::shared_ptr<Flight>> flights_;
};

} // namespace karu

#endif
