#include "config.hpp"

#include "config_options.hpp"
#include "platform.hpp"
#include "text.hpp"
#include "uri.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <limits>
#include <type_traits>

namespace karu {
namespace {

template <typename Integer>
std::expected<Integer, std::string> parse_integer(std::string_view name, std::string_view text,
                                                  Integer minimum, Integer maximum) {
    Integer value{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value < minimum ||
        value > maximum) {
        return std::unexpected(std::string(name) + " must be an integer in [" +
                               std::to_string(minimum) + ", " + std::to_string(maximum) +
                               "], not '" + std::string(text) + "'");
    }
    return value;
}

// Defer malformed-header errors to request construction.
std::vector<ConfiguredHeader> parse_configured_headers(std::string_view text) {
    std::vector<ConfiguredHeader> result;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find_first_of("\r\n", start);
        const std::string_view line = trim_ascii(text.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if (!line.empty()) {
            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                result.push_back(ConfiguredHeader{
                    .name = {}, .lowercase_name = {}, .value = {}, .malformed = true});
                break;
            }
            std::string name(trim_ascii(line.substr(0, colon)));
            std::string lowercase_name = ascii_lower(name);
            result.push_back(
                ConfiguredHeader{.name = std::move(name),
                                 .lowercase_name = std::move(lowercase_name),
                                 .value = std::string(trim_ascii(line.substr(colon + 1))),
                                 .malformed = false});
        }
        if (end == std::string_view::npos)
            break;
        start = text.find_first_not_of("\r\n", end);
        if (start == std::string_view::npos)
            break;
    }
    return result;
}

const std::string* find(const OptionMap& values, const std::string& name) {
    const auto iterator = values.find(name);
    return iterator == values.end() ? nullptr : &iterator->second;
}

bool known_option(std::string_view canonical) {
    bool known = false;
    config_options::for_each_environment([&](const char* candidate) {
        known = known || canonical_option_name(candidate) == canonical;
    });
    return known;
}

bool valid_boolean(std::string_view value) {
    const std::string normalized = ascii_upper(value);
    return normalized == "YES" || normalized == "NO" || normalized == "TRUE" ||
           normalized == "FALSE" || normalized == "ON" || normalized == "OFF" ||
           normalized == "1" || normalized == "0";
}

bool valid_http_version(std::string_view value) {
    const std::string normalized = ascii_upper(value);
    return normalized == "AUTO" || normalized == "1.1" || normalized == "2" ||
           normalized == "2TLS" || normalized == "2PRIOR_KNOWLEDGE";
}

std::string system_ca_bundle() {
#if defined(__linux__)
    static constexpr std::array candidates{
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/etc/pki/tls/cacert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
        "/etc/ssl/cert.pem",
    };
#elif defined(__APPLE__)
    static constexpr std::array candidates{
        "/etc/ssl/cert.pem",
    };
#endif
#if defined(__linux__) || defined(__APPLE__)
    for (const char* path : candidates) {
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error))
            return path;
    }
#endif
    return {};
}

std::string append_local_path(std::string base, std::string_view suffix) {
    if (!base.empty() && base.back() != '/' && base.back() != '\\')
        base.push_back('/');
    base.append(suffix);
    return base;
}

std::expected<void, std::string> validate_values(const OptionMap& values) {
    static constexpr std::array BOOLEAN_OPTIONS{
        "AWS_NO_SIGN_REQUEST",   "AWS_HTTPS",
        "AWS_VIRTUAL_HOSTING",   "AWS_EC2_METADATA_DISABLED",
        "GCS_NO_SIGN_REQUEST",   "GCS_METADATA_DISABLED",
        "AZURE_NO_SIGN_REQUEST", "SOURCE_NO_SIGN_REQUEST",
    };
    for (const char* name : BOOLEAN_OPTIONS) {
        if (const std::string* value = find(values, name);
            value != nullptr && !valid_boolean(*value)) {
            return std::unexpected(std::string(name) +
                                   " must be YES/NO, TRUE/FALSE, ON/OFF, or 1/0");
        }
    }
    if (const std::string* value = find(values, "AWS_METADATA_SERVICE_TIMEOUT"); value != nullptr) {
        if (auto parsed = parse_integer<long>("AWS_METADATA_SERVICE_TIMEOUT", *value, 1, 60);
            !parsed) {
            return std::unexpected(parsed.error());
        }
    }
    if (const std::string* value = find(values, "AWS_REQUEST_PAYER");
        value != nullptr && ascii_upper(*value) != "REQUESTER") {
        return std::unexpected(std::string("AWS_REQUEST_PAYER must be 'requester'"));
    }
    if (const std::string* value = find(values, "KARU_HTTP_VERSION");
        value != nullptr && !valid_http_version(*value)) {
        return std::unexpected("KARU_HTTP_VERSION must be AUTO, 1.1, 2TLS, 2, or "
                               "2PRIOR_KNOWLEDGE");
    }
    return {};
}

} // namespace

CredentialCallback::~CredentialCallback() {
    if (release != nullptr)
        release(user_data);
}

std::string canonical_option_name(std::string_view name) {
    std::string result = ascii_upper(name);
    // Provider-specific endpoint wins over a general SDK endpoint, but all
    // explicit spellings target the same Karu option. This prevents an env
    // alias from silently overriding a value set through the API.
    if (result == "AWS_ENDPOINT_URL" || result == "AWS_ENDPOINT_URL_S3")
        return "AWS_S3_ENDPOINT";
    if (result == "AWS_DEFAULT_PROFILE")
        return "AWS_PROFILE";
    if (result == "AWS_DEFAULT_REGION")
        return "AWS_REGION";
    if (result == "KARU_MAX_RETRIES")
        return "KARU_MAX_ATTEMPTS";
    if (result == "HUGGING_FACE_HUB_TOKEN")
        return "HF_TOKEN";
    if (result == "CURL_CA_BUNDLE" || result == "SSL_CERT_FILE")
        return "KARU_HTTP_CA_BUNDLE";
    if (result == "SOURCE_PROXY_URL")
        return "SOURCE_ENDPOINT";
    return result;
}

std::string canonical_vsi_path(std::string_view path) {
    for (const auto& [scheme, vsi] : SCHEME_ALIASES) {
        if (path.starts_with(scheme))
            return std::string(vsi) + std::string(path.substr(scheme.size()));
    }
    return std::string(path);
}

bool path_prefix_matches(std::string_view path, std::string_view prefix) noexcept {
    if (!path.starts_with(prefix))
        return false;
    return path.size() == prefix.size() || prefix.ends_with('/') || path[prefix.size()] == '/';
}

bool option_is_true(std::string_view value) noexcept {
    return ascii_iequal(value, "yes") || ascii_iequal(value, "true") || ascii_iequal(value, "on") ||
           value == "1";
}

ConfigBuilder::ConfigBuilder(bool include_environment)
    : discover_default_credentials_(include_environment) {
    if (!include_environment)
        return;
    system_ca_bundle_ = system_ca_bundle();
    // Later aliases in this table never override an earlier, more specific
    // spelling. Explicit builder values are held in a separate higher layer.
    config_options::for_each_environment([&](const char* name) {
        std::string value = os::environment(name);
        if (!value.empty())
            environment_.try_emplace(canonical_option_name(name), std::move(value));
    });
    cache_directory_ = os::environment("XDG_CACHE_HOME");
#ifdef _WIN32
    home_directory_ = os::environment("USERPROFILE");
    app_data_directory_ = os::environment("APPDATA");
#else
    home_directory_ = os::environment("HOME");
#endif
}

std::expected<void, std::string> ConfigBuilder::set(std::string_view name, const char* value) {
    if (name.empty())
        return std::unexpected("option name is empty");
    const std::string canonical = canonical_option_name(name);
    if (!known_option(canonical))
        return std::unexpected("unknown Karu option '" + std::string(name) + "'");
    if (value == nullptr) {
        explicit_.erase(canonical);
    } else {
        explicit_[canonical] = value;
    }
    return {};
}

std::expected<void, std::string> ConfigBuilder::set_path(std::string_view prefix,
                                                         std::string_view name, const char* value) {
    if (prefix.empty())
        return std::unexpected("path-specific option has an empty prefix");
    if (name.empty())
        return std::unexpected("option name is empty");
    const std::string canonical_prefix = canonical_vsi_path(prefix);
    const std::string canonical_name = canonical_option_name(name);
    if (!known_option(canonical_name))
        return std::unexpected("unknown Karu option '" + std::string(name) + "'");
    if (canonical_name.starts_with("KARU_"))
        return std::unexpected(canonical_name + " is client-wide and cannot be path-specific");

    if (value != nullptr) {
        paths_[canonical_prefix][canonical_name] = value;
        return {};
    }
    if (const auto rule = paths_.find(canonical_prefix); rule != paths_.end()) {
        rule->second.erase(canonical_name);
        if (rule->second.empty())
            paths_.erase(rule);
    }
    return {};
}

std::expected<void, std::string>
ConfigBuilder::set_provider(karu_credentials_kind kind, karu_credentials_provider provider,
                            void* user_data, karu_credentials_provider_free release) {
    if (kind < KARU_CREDENTIALS_AWS || kind > KARU_CREDENTIALS_SOURCE)
        return std::unexpected("unknown credentials kind");
    if (provider == nullptr) {
        if (user_data != nullptr || release != nullptr) {
            return std::unexpected(
                "clearing a credentials provider requires null user_data and release");
        }
        providers_.erase(static_cast<int>(kind));
        return {};
    }
    // Take ownership last: user_data still belongs to the caller if this throws.
    auto callback = std::make_shared<CredentialCallback>(provider, user_data, nullptr);
    providers_.insert_or_assign(static_cast<int>(kind), callback);
    callback->release = release;
    return {};
}

const PathRules::value_type* ConfigSnapshot::path_rule(std::string_view canonical_path,
                                                       const std::string& canonical_name) const {
    const PathRules::value_type* best = nullptr;
    for (const PathRules::value_type& rule : paths_) {
        const auto& [prefix, options] = rule;
        if (path_prefix_matches(canonical_path, prefix) && options.contains(canonical_name) &&
            (best == nullptr || prefix.size() > best->first.size())) {
            best = &rule;
        }
    }
    return best;
}

std::string ConfigSnapshot::option(std::string_view path, std::string_view name,
                                   std::string_view fallback) const {
    const std::string canonical_name = canonical_option_name(name);
    if (const auto* rule = path_rule(canonical_vsi_path(path), canonical_name))
        return rule->second.at(canonical_name);
    if (const std::string* value = find(explicit_, canonical_name))
        return *value;
    if (const std::string* value = find(environment_, canonical_name))
        return *value;
    return std::string(fallback);
}

bool ConfigSnapshot::has_option(std::string_view path, std::string_view name) const {
    const std::string sentinel("\0missing", 8);
    return option(path, name, sentinel) != sentinel;
}

std::size_t ConfigSnapshot::specificity(std::string_view path, std::string_view name) const {
    const std::string canonical_name = canonical_option_name(name);
    if (const auto* rule = path_rule(canonical_vsi_path(path), canonical_name))
        return 2 + rule->first.size();
    if (explicit_.contains(canonical_name))
        return 2;
    return environment_.contains(canonical_name) ? 1 : 0;
}

std::string_view ConfigSnapshot::preferred(std::string_view path, std::string_view first,
                                           std::string_view second) const {
    if (option(path, second).empty())
        return first;
    return option(path, first).empty() || specificity(path, second) > specificity(path, first)
               ? second
               : first;
}

std::shared_ptr<CredentialCallback> ConfigSnapshot::provider(karu_credentials_kind kind) const {
    const auto iterator = providers_.find(static_cast<int>(kind));
    return iterator == providers_.end() ? nullptr : iterator->second;
}

std::string ConfigSnapshot::scope_key(std::string_view path,
                                      std::span<const std::string_view> names) const {
    // A client owns one immutable snapshot, so the supplying layer and path
    // prefix are enough to identify a credential scope without copying secrets.
    const std::string canonical_path = canonical_vsi_path(path);
    std::string result;
    for (std::string_view raw_name : names) {
        const std::string name = canonical_option_name(raw_name);
        result += name;
        result.push_back('=');
        if (const auto* rule = path_rule(canonical_path, name))
            result += rule->first;
        else if (explicit_.contains(name))
            result += "explicit";
        else if (environment_.contains(name))
            result += "environment";
        else
            result += "default";
        result.push_back('\n');
    }
    return result;
}

std::string ConfigSnapshot::expand_user_path(std::string_view path) const {
    if (home_directory_.empty())
        return std::string(path);
    if (path == "~")
        return home_directory_;
    if (!path.starts_with("~/") && !path.starts_with("~\\"))
        return std::string(path);
    return home_directory_ + std::string(path.substr(1));
}

std::string ConfigSnapshot::default_aws_path(std::string_view suffix) const {
    if (home_directory_.empty())
        return {};
    return home_directory_ + "/.aws/" + std::string(suffix);
}

std::string ConfigSnapshot::default_gcloud_adc_path() const {
#ifdef _WIN32
    if (!app_data_directory_.empty())
        return app_data_directory_ + "/gcloud/application_default_credentials.json";
    if (home_directory_.empty())
        return {};
    return home_directory_ + "/AppData/Roaming/gcloud/application_default_credentials.json";
#else
    if (home_directory_.empty())
        return {};
    return home_directory_ + "/.config/gcloud/application_default_credentials.json";
#endif
}

std::string ConfigSnapshot::hugging_face_token_path(std::string_view path) const {
    if (std::string configured = option(path, "HF_TOKEN_PATH"); !configured.empty())
        return expand_user_path(configured);

    if (std::string home = option(path, "HF_HOME"); !home.empty())
        return append_local_path(expand_user_path(home), "token");

    if (!discover_default_credentials_)
        return {};
    if (!cache_directory_.empty())
        return append_local_path(expand_user_path(cache_directory_), "huggingface/token");
    if (home_directory_.empty())
        return {};
    return home_directory_ + "/.cache/huggingface/token";
}

HttpRequestOptions ConfigSnapshot::default_http_options() {
    HttpRequestOptions result;
    result.user_agent = "karu/" KARU_VERSION_STRING;
    return result;
}

HttpRequestOptions ConfigSnapshot::compute_http_options() const {
    const std::string_view path;
    HttpRequestOptions result;
    const std::string version = ascii_upper(option(path, "KARU_HTTP_VERSION", "1.1"));
    if (version == "AUTO")
        result.version = HttpVersion::Automatic;
    else if (version == "2" || version == "2TLS")
        result.version = HttpVersion::Http2Tls;
    else if (version == "2PRIOR_KNOWLEDGE")
        result.version = HttpVersion::Http2PriorKnowledge;
    result.ca_bundle = option(path, "KARU_HTTP_CA_BUNDLE");
    result.ca_path = option(path, "KARU_HTTP_CA_PATH");
    if (!has_option(path, "KARU_HTTP_CA_BUNDLE") && !has_option(path, "KARU_HTTP_CA_PATH")) {
        result.ca_bundle = system_ca_bundle_;
        result.system_ca_bundle = !system_ca_bundle_.empty();
    }
    result.proxy = option(path, "KARU_HTTP_PROXY");
    result.proxy_user_password = option(path, "KARU_HTTP_PROXY_CREDENTIALS");
    result.user_agent = option(path, "KARU_HTTP_USER_AGENT", "karu/" KARU_VERSION_STRING);
    return result;
}

std::expected<ConfigSnapshot, std::string> ConfigBuilder::freeze() const {
    ConfigSnapshot result;
    result.environment_ = environment_;
    result.explicit_ = explicit_;
    result.paths_ = paths_;
    result.providers_ = providers_;
    result.home_directory_ = home_directory_;
    result.cache_directory_ = cache_directory_;
    result.app_data_directory_ = app_data_directory_;
    result.system_ca_bundle_ = system_ca_bundle_;
    result.discover_default_credentials_ = discover_default_credentials_;

    // An environment value that is overridden is never used, so it may be invalid.
    OptionMap effective = result.explicit_;
    effective.insert(result.environment_.begin(), result.environment_.end());
    if (auto valid = validate_values(effective); !valid)
        return std::unexpected(valid.error());
    for (const auto& [prefix, options] : result.paths_) {
        if (auto valid = validate_values(options); !valid)
            return std::unexpected(prefix + ": " + valid.error());
    }

    // ClientOptions holds the defaults. The first invalid option is reported.
    std::string invalid;
    const auto read = [&]<typename Integer>(Integer& value, std::string_view name,
                                            std::type_identity_t<Integer> minimum,
                                            std::type_identity_t<Integer> maximum) {
        if (!invalid.empty())
            return;
        const std::string text = result.option({}, name, std::to_string(value));
        if (const auto parsed = parse_integer<Integer>(name, text, minimum, maximum))
            value = *parsed;
        else
            invalid = parsed.error();
    };
    constexpr auto any_size = std::numeric_limits<std::uint64_t>::max();
    ClientOptions& client = result.client_;
    read(client.concurrency, "KARU_CONCURRENCY", 1, 4096);
    read(client.io_threads, "KARU_IO_THREADS", 1, 64);
    read(client.coalesce_gap, "KARU_COALESCE_GAP", 0, any_size);
    read(client.coalesce_limit, "KARU_COALESCE_LIMIT", 1, any_size);
    read(client.coalesce_parts, "KARU_COALESCE_PARTS", 1, 1048576);
    read(client.coalesce_amplification, "KARU_COALESCE_AMPLIFICATION", 1, 1048576);
    read(client.range_fallback_limit, "KARU_RANGE_FALLBACK_LIMIT", 0, any_size);
    read(client.max_attempts, "KARU_MAX_ATTEMPTS", 1, 16);
    read(client.request_timeout_seconds, "KARU_REQUEST_TIMEOUT", 0, 86400);
    read(client.connect_timeout_seconds, "KARU_CONNECT_TIMEOUT", 1, 3600);
    read(client.low_speed_time_seconds, "KARU_LOW_SPEED_TIME", 0, 3600);
    read(client.low_speed_limit, "KARU_LOW_SPEED_LIMIT", 0, std::numeric_limits<long>::max());
    if (!invalid.empty())
        return std::unexpected(std::move(invalid));

    result.http_ = result.compute_http_options();
    const std::string headers = result.option({}, "KARU_HTTP_HEADERS");
    result.has_configured_headers_ = !headers.empty();
    result.configured_headers_ = parse_configured_headers(headers);
    return result;
}

} // namespace karu
