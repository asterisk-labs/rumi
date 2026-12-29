#include "gcs_credentials.hpp"

#include "../text.hpp"
#include "credentials.hpp"
#include "crypto.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <memory>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <ranges>
#include <span>

namespace karu::backends {
namespace {

constexpr std::string_view READ_ONLY_SCOPE = "https://www.googleapis.com/auth/devstorage.read_only";

std::string normalize_pem(std::string value) {
    std::size_t position = 0;
    while ((position = value.find("\\n", position)) != std::string::npos) {
        value.replace(position, 2, "\n");
        ++position;
    }
    value.erase(std::remove(value.begin(), value.end(), '\r'), value.end());
    return value;
}

std::string base64url(std::span<const unsigned char> bytes) {
    std::string result = base64(bytes);
    std::ranges::replace(result, '+', '-');
    std::ranges::replace(result, '/', '_');
    while (result.ends_with('='))
        result.pop_back();
    return result;
}

std::string base64url(std::string_view text) {
    return base64url(std::span(reinterpret_cast<const unsigned char*>(text.data()), text.size()));
}

std::string json_escape(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const char character : value) {
        switch (character) {
        case '"':
            result += "\\\"";
            break;
        case '\\':
            result += "\\\\";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            result.push_back(character);
            break;
        }
    }
    return result;
}

std::expected<std::string, RequestError> rsa_sha256(std::string_view private_key,
                                                    std::string_view message) {
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(private_key.data(), static_cast<int>(private_key.size())), BIO_free);
    if (!bio)
        return std::unexpected(RequestError{KARU_ERR_NOMEM, "cannot allocate key reader"});
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
    if (!key)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "service account private_key is invalid"});
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                    EVP_MD_CTX_free);
    if (!context)
        return std::unexpected(RequestError{KARU_ERR_NOMEM, "cannot allocate signer"});
    if (EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1 ||
        EVP_DigestSignUpdate(context.get(), message.data(), message.size()) != 1) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "cannot initialize service account signature"});
    }
    std::size_t size = 0;
    if (EVP_DigestSignFinal(context.get(), nullptr, &size) != 1) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "cannot size service account signature"});
    }
    std::vector<unsigned char> signature(size);
    if (EVP_DigestSignFinal(context.get(), signature.data(), &size) != 1) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "cannot sign service account assertion"});
    }
    signature.resize(size);
    return base64url(signature);
}

std::expected<ProviderCredentials, RequestError>
gcs_service_account_values(std::string_view email, std::string_view private_key,
                           std::string_view token_uri, std::string_view scope,
                           const HttpRequestOptions& options) {
    if (email.empty() || private_key.empty())
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "GCS service_account JSON is incomplete"});
    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    const std::string header = base64url(R"({"alg":"RS256","typ":"JWT"})");
    const std::string claims = "{\"iss\":\"" + json_escape(email) + "\",\"scope\":\"" +
                               json_escape(scope) + "\",\"aud\":\"" + json_escape(token_uri) +
                               "\",\"iat\":" + std::to_string(now) +
                               ",\"exp\":" + std::to_string(now + 3600) + "}";
    const std::string unsigned_assertion = header + "." + base64url(claims);
    auto signature = rsa_sha256(private_key, unsigned_assertion);
    if (!signature)
        return std::unexpected(signature.error());
    return oauth_token(
        "GCS service account token request", std::string(token_uri),
        "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" +
            form_encode(unsigned_assertion + "." + *signature),
        {}, options);
}

std::expected<ProviderCredentials, RequestError>
gcs_service_account(std::string_view json, const ConfigSnapshot& config, std::string_view path) {
    const auto email = json_string(json, "client_email");
    const auto private_key = json_string(json, "private_key");
    if (!email || !private_key)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "GCS service_account JSON is incomplete"});
    const std::string token_uri =
        json_string(json, "token_uri").value_or("https://oauth2.googleapis.com/token");
    const std::string scope = config.option(path, "GCS_SCOPE", READ_ONLY_SCOPE);
    return gcs_service_account_values(*email, normalize_pem(*private_key), token_uri, scope,
                                      config.http_options(path));
}

std::expected<ProviderCredentials, RequestError>
gcs_authorized_user(std::string_view json, const ConfigSnapshot& config, std::string_view path) {
    const std::string client_id =
        config.option(path, "GCS_CLIENT_ID", json_string(json, "client_id").value_or(""));
    const std::string client_secret =
        config.option(path, "GCS_CLIENT_SECRET", json_string(json, "client_secret").value_or(""));
    const std::string refresh_token =
        config.option(path, "GCS_REFRESH_TOKEN", json_string(json, "refresh_token").value_or(""));
    const std::string token_uri =
        json_string(json, "token_uri").value_or("https://oauth2.googleapis.com/token");
    if (client_id.empty() || client_secret.empty() || refresh_token.empty()) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "GCS authorized_user credentials are incomplete"});
    }
    return oauth_token(
        "GCS authorized_user token request", token_uri,
        "client_id=" + form_encode(client_id) + "&client_secret=" + form_encode(client_secret) +
            "&refresh_token=" + form_encode(refresh_token) + "&grant_type=refresh_token",
        {}, config.http_options(path));
}

// The token that the credential_source of an external account names.
std::expected<std::string, RequestError>
external_subject(std::string_view source, const ConfigSnapshot& config, std::string_view path) {
    std::vector<Header> headers;
    if (const auto object = json_object(source, "headers")) {
        auto parsed = json_string_members(*object);
        if (!parsed) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS,
                             "GCS external_account credential_source.headers must map header "
                             "names to strings"});
        }
        headers = std::move(*parsed);
    }
    std::string subject;
    if (const auto file = json_string(source, "file")) {
        auto loaded =
            read_text_file(config.expand_user_path(*file), "GCS external account subject token");
        if (!loaded)
            return std::unexpected(loaded.error());
        subject = trim(*loaded);
    } else {
        const std::string url = json_string(source, "url").value_or("");
        auto loaded = credential_request("GET", url, {}, headers, 5, config.http_options(path));
        if (!loaded)
            return std::unexpected(loaded.error());
        if (!loaded->ok())
            return std::unexpected(refused_by("GCS external account subject endpoint", *loaded));
        subject = trim(loaded->body);
    }
    const auto field =
        json_string(json_object(source, "format").value_or("{}"), "subject_token_field_name");
    if (!field || field->empty())
        return subject;
    auto extracted = json_string(subject, *field);
    if (!extracted || extracted->empty()) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS,
                         "GCS external account response has no configured subject token field"});
    }
    return std::move(*extracted);
}

std::expected<ProviderCredentials, RequestError>
impersonate_service_account(const std::string& url, const std::string& bearer_token,
                            std::string_view scope, const HttpRequestOptions& http) {
    auto response = credential_request(
        "POST", url, "{\"scope\":[\"" + json_escape(scope) + "\"],\"lifetime\":\"3600s\"}",
        {{"Authorization", "Bearer " + bearer_token}, {"Content-Type", "application/json"}}, 5,
        http);
    if (!response)
        return std::unexpected(response.error());
    if (!response->ok())
        return std::unexpected(refused_by("GCS service account impersonation", *response));
    ProviderCredentials result;
    result.bearer_token = json_string(response->body, "accessToken").value_or("");
    if (const auto expire_time = json_string(response->body, "expireTime")) {
        const auto parsed = iso8601_epoch(*expire_time);
        if (!parsed) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "GCS impersonation expireTime is not an ISO 8601 time"});
        }
        result.expires_at = *parsed;
    }
    if (result.bearer_token.empty() || result.expires_at <= std::time(nullptr))
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "GCS impersonation response has no token"});
    return result;
}

std::expected<ProviderCredentials, RequestError>
gcs_external_account(std::string_view json, const ConfigSnapshot& config, std::string_view path) {
    const HttpRequestOptions http = config.http_options(path);
    const auto audience = json_string(json, "audience");
    const auto subject_type = json_string(json, "subject_token_type");
    const std::string token_url =
        json_string(json, "token_url").value_or("https://sts.googleapis.com/v1/token");
    const std::string_view source = json_object(json, "credential_source").value_or("{}");
    if (!audience || !subject_type || (!json_string(source, "file") && !json_string(source, "url")))
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, "GCS external_account credential_source is incomplete"});
    const auto subject = external_subject(source, config, path);
    if (!subject)
        return std::unexpected(subject.error());
    const std::string scope = config.option(path, "GCS_SCOPE", READ_ONLY_SCOPE);
    auto exchanged = oauth_token(
        "GCS external account token exchange", token_url,
        "audience=" + form_encode(*audience) +
            "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Atoken-exchange" +
            "&requested_token_type=urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Aaccess_token" +
            "&scope=" + form_encode(scope) + "&subject_token_type=" + form_encode(*subject_type) +
            "&subject_token=" + form_encode(*subject),
        {}, http);
    if (!exchanged)
        return std::unexpected(exchanged.error());

    const auto impersonation = json_string(json, "service_account_impersonation_url");
    if (!impersonation || impersonation->empty())
        return exchanged;
    return impersonate_service_account(*impersonation, exchanged->bearer_token, scope, http);
}

// The file of Application Default Credentials, or empty when there is none.
std::expected<std::string, RequestError> default_credentials_file(const ConfigSnapshot& config,
                                                                  std::string_view path) {
    std::string named =
        config.expand_user_path(config.option(path, "GOOGLE_APPLICATION_CREDENTIALS"));
    if (!named.empty())
        return named;
    const std::string cloud_config =
        config.expand_user_path(config.option(path, "CLOUDSDK_CONFIG"));
    std::string found = cloud_config.empty() ? config.default_gcloud_adc_path()
                                             : without_trailing_slash(cloud_config) +
                                                   "/application_default_credentials.json";
    if (found.empty())
        return found;
    const auto exists =
        path_exists(found, "Google application credentials",
                    cloud_config.empty() ? PathSource::standard : PathSource::named);
    if (!exists)
        return std::unexpected(exists.error());
    return *exists ? found : std::string{};
}

std::expected<ProviderCredentials, RequestError> credentials_from_file(const std::string& file,
                                                                       const ConfigSnapshot& config,
                                                                       std::string_view path) {
    const auto json = read_text_file(file, "Google application credentials");
    if (!json)
        return std::unexpected(json.error());
    const std::string type = json_string(*json, "type").value_or("");
    if (type == "service_account")
        return gcs_service_account(*json, config, path);
    if (type == "authorized_user")
        return gcs_authorized_user(*json, config, path);
    if (type == "external_account")
        return gcs_external_account(*json, config, path);
    return std::unexpected(
        RequestError{KARU_ERR_CREDENTIALS,
                     "GOOGLE_APPLICATION_CREDENTIALS has unsupported type '" + type + "'"});
}

// A service account given as options. Empty credentials when none is set.
std::expected<ProviderCredentials, RequestError>
service_account_options(const ConfigSnapshot& config, std::string_view path) {
    std::string private_key = config.option(path, "GCS_PRIVATE_KEY");
    const std::string private_key_file =
        config.expand_user_path(config.option(path, "GCS_PRIVATE_KEY_FILE"));
    const std::string client_email = config.option(path, "GCS_CLIENT_EMAIL");
    if (private_key.empty() && private_key_file.empty() && client_email.empty())
        return ProviderCredentials{};
    if (!private_key.empty() && !private_key_file.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, "set only one of GCS_PRIVATE_KEY and GCS_PRIVATE_KEY_FILE"});
    }
    if (!private_key_file.empty()) {
        auto loaded = read_text_file(private_key_file, "GCS OAuth private key");
        if (!loaded)
            return std::unexpected(loaded.error());
        private_key = std::move(*loaded);
    }
    if (private_key.empty() || client_email.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, "GCS_CLIENT_EMAIL and a GCS private key must be set together"});
    }
    return gcs_service_account_values(
        client_email, normalize_pem(std::move(private_key)), "https://oauth2.googleapis.com/token",
        config.option(path, "GCS_SCOPE", READ_ONLY_SCOPE), config.http_options(path));
}

std::expected<ProviderCredentials, RequestError> metadata_token(const std::string& endpoint,
                                                                const HttpRequestOptions& http) {
    const auto response =
        credential_request("GET", endpoint, {}, {{"Metadata-Flavor", "Google"}}, 1, http);
    if (!response)
        return std::unexpected(response.error());
    if (!response->ok()) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS,
                         concat("GCS credential endpoint returned HTTP ", response->status)});
    }
    ProviderCredentials result;
    result.bearer_token = json_string(response->body, "access_token").value_or("");
    result.expires_at = token_expiry(json_integer(response->body, "expires_in").value_or(3600));
    if (result.bearer_token.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, "GCS credential endpoint response has no access token"});
    }
    return result;
}

} // namespace

std::expected<ProviderCredentials, RequestError> load_gcs_credentials(const ConfigSnapshot& config,
                                                                      std::string_view path) {
    // Explicit tokens and keys win, followed by ADC, service-account values,
    // and finally the metadata service.
    ProviderCredentials direct;
    direct.bearer_token = config.option(path, "GCS_ACCESS_TOKEN");
    direct.access_key_id = config.option(path, "GCS_HMAC_ACCESS_KEY_ID");
    direct.secret_access_key = config.option(path, "GCS_HMAC_SECRET_ACCESS_KEY");
    if (!direct.bearer_token.empty())
        return direct;
    if (!direct.access_key_id.empty() || !direct.secret_access_key.empty()) {
        if (direct.access_key_id.empty() || direct.secret_access_key.empty()) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "GCS HMAC access key and secret must be set together"});
        }
        return direct;
    }

    if (!config.option(path, "GCS_REFRESH_TOKEN").empty())
        return gcs_authorized_user("{}", config, path);

    const auto file = default_credentials_file(config, path);
    if (!file)
        return std::unexpected(file.error());
    if (!file->empty())
        return credentials_from_file(*file, config, path);

    auto service_account = service_account_options(config, path);
    if (!service_account || !service_account->bearer_token.empty())
        return service_account;

    constexpr std::string_view endpoint_option = "GCS_METADATA_ENDPOINT";
    const bool named_endpoint = config.has_option(path, endpoint_option);
    const bool wanted = config.discover_default_credentials() || named_endpoint ||
                        config.has_option(path, "GCS_METADATA_DISABLED");
    if (!wanted || option_is_true(config.option(path, "GCS_METADATA_DISABLED", "NO")))
        return ProviderCredentials{};
    auto token =
        metadata_token(config.option(path, endpoint_option,
                                     "http://metadata.google.internal/computeMetadata/v1/instance/"
                                     "service-accounts/default/token"),
                       config.http_options(path));
    // Most machines have no metadata service, so only a named one has to answer.
    if (!token && !named_endpoint)
        return ProviderCredentials{};
    return token;
}

} // namespace karu::backends
