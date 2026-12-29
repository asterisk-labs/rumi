#include "../text.hpp"
#include "azure_credentials.hpp"
#include "contract.hpp"
#include "crypto.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <span>

namespace karu::backends {
namespace {

// Sent on every request. Without it Azure serves anonymous requests as 2009-09-19,
// whose unquoted ETags cannot pin reads, and SAS requests as the token's sv. The sv
// still decides how Azure checks the SAS itself.
constexpr std::string_view SERVICE_VERSION = "2023-11-03";

constexpr std::array<std::string_view, 18> CREDENTIAL_OPTIONS{"AZURE_STORAGE_CONNECTION_STRING",
                                                              "AZURE_STORAGE_ACCOUNT",
                                                              "AZURE_STORAGE_ACCESS_KEY",
                                                              "AZURE_STORAGE_SAS_TOKEN",
                                                              "AZURE_STORAGE_ACCESS_TOKEN",
                                                              "AZURE_TENANT_ID",
                                                              "AZURE_CLIENT_ID",
                                                              "AZURE_CLIENT_SECRET",
                                                              "AZURE_FEDERATED_TOKEN_FILE",
                                                              "AZURE_AUTHORITY_HOST",
                                                              "AZURE_STORAGE_SCOPE",
                                                              "AZURE_STORAGE_RESOURCE",
                                                              "AZURE_IMDS_OBJECT_ID",
                                                              "AZURE_IMDS_CLIENT_ID",
                                                              "AZURE_IMDS_MSI_RES_ID",
                                                              "IDENTITY_ENDPOINT",
                                                              "IDENTITY_HEADER",
                                                              "IMDS_ENDPOINT"};

std::expected<std::vector<unsigned char>, RequestError> decode_base64(std::string value,
                                                                      std::string_view context) {
    value.erase(std::remove_if(value.begin(), value.end(), ascii_space), value.end());
    if (value.empty() || value.size() % 4 != 0)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, std::string(context) + " is not base64"});
    std::vector<unsigned char> result(value.size() / 4 * 3);
    const int decoded =
        EVP_DecodeBlock(result.data(), reinterpret_cast<const unsigned char*>(value.data()),
                        static_cast<int>(value.size()));
    if (decoded < 0)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, std::string(context) + " is not base64"});
    std::size_t length = static_cast<std::size_t>(decoded);
    if (value.ends_with("=="))
        length -= 2;
    else if (value.ends_with('='))
        --length;
    result.resize(length);
    return result;
}

// The account's own endpoint. Every part becomes the request host, whichever
// source supplied it.
std::expected<std::string, RequestError> account_endpoint(const std::string& account,
                                                          const AzureConnection& connection,
                                                          const Resolved& object) {
    const std::string& path = object.canonical_uri;
    if (account.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CONFIG, path + ": Azure needs AZURE_STORAGE_ACCOUNT or an explicit endpoint"});
    }
    // DNS is case-insensitive, so a mixed-case account still names the right host.
    if (account.size() < 3 || account.size() > 24 ||
        !std::ranges::all_of(account, [](char c) { return ascii_alnum(c); })) {
        return std::unexpected(RequestError{
            KARU_ERR_CONFIG, path + ": Azure account names have 3 to 24 letters and digits"});
    }
    std::string suffix = connection.value("endpointsuffix");
    if (suffix.empty())
        suffix = "core.windows.net";
    if (!std::ranges::all_of(suffix,
                             [](char c) { return ascii_alnum(c) || c == '.' || c == '-'; })) {
        return std::unexpected(
            RequestError{KARU_ERR_CONFIG, "Azure EndpointSuffix is not a host name"});
    }
    std::string protocol = lower(connection.value("defaultendpointsprotocol"));
    if (protocol.empty())
        protocol = "https";
    if (protocol != "http" && protocol != "https") {
        return std::unexpected(
            RequestError{KARU_ERR_CONFIG, "Azure DefaultEndpointsProtocol must be http or https"});
    }
    return concat(protocol, "://", account, object.azure_dfs ? ".dfs." : ".blob.", suffix);
}

std::expected<std::string, RequestError> azure_endpoint(const ConfigSnapshot& config,
                                                        const std::string& account,
                                                        const AzureConnection& connection,
                                                        const Resolved& object) {
    std::string configured = config.option(object.canonical_uri, "AZURE_STORAGE_ENDPOINT");
    if (configured.empty())
        configured = connection.value(object.azure_dfs ? "dfsendpoint" : "blobendpoint");
    if (configured.empty())
        return account_endpoint(account, connection, object);
    auto endpoint = http_endpoint(std::move(configured), "AZURE_STORAGE_ENDPOINT");
    if (!endpoint)
        return endpoint;
    const auto parts = split_url(*endpoint);
    if (!parts)
        return std::unexpected(parts.error());
    if (!parts->query.empty()) {
        return std::unexpected(
            RequestError{KARU_ERR_CONFIG, "AZURE_STORAGE_ENDPOINT cannot contain a query"});
    }
    return endpoint;
}

// The Authorization header of a Shared Key request that sends `date` and
// SERVICE_VERSION in its x-ms- headers.
std::expected<std::string, RequestError> shared_key(const std::string& account,
                                                    const std::string& key, const std::string& url,
                                                    std::string_view date, std::string_view range,
                                                    std::string_view if_match) {
    const auto decoded_key = decode_base64(key, "AZURE_STORAGE_ACCESS_KEY");
    if (!decoded_key)
        return std::unexpected(decoded_key.error());
    const auto parts = split_url(url);
    if (!parts)
        return std::unexpected(parts.error());
    const std::array<std::string_view, 11> standard_headers{"", "",       "", "", "",   "",
                                                            "", if_match, "", "", range};
    std::string string_to_sign = "GET\n";
    for (std::string_view value : standard_headers) {
        string_to_sign.append(value);
        string_to_sign.push_back('\n');
    }
    string_to_sign +=
        concat("x-ms-date:", date, "\nx-ms-version:", SERVICE_VERSION, "\n/", account, parts->path);
    const auto signature = hmac_sha256(*decoded_key, string_to_sign);
    if (!signature)
        return std::unexpected(signature.error());
    return concat("SharedKey ", account, ":", base64(*signature));
}

std::expected<PreparedRequest, RequestError>
prepare_azure(const ConfigSnapshot& config, const Resolved& object,
              const ProviderCredentials* credentials, std::string_view range,
              std::string_view if_match, std::time_t signing_time) {
    const std::string& path = object.canonical_uri;
    const AzureConnection connection(config, path);
    const std::string account = credentials != nullptr && !credentials->account_name.empty()
                                    ? credentials->account_name
                                    : azure_account(config, path, connection);
    const auto endpoint = azure_endpoint(config, account, connection, object);
    if (!endpoint)
        return std::unexpected(endpoint.error());

    PreparedRequest request{append_object(*endpoint, object.container, object.key), {}};
    if (!if_match.empty())
        request.headers.emplace_back("If-Match", if_match);
    request.headers.emplace_back("x-ms-version", SERVICE_VERSION);
    if (credentials == nullptr)
        return request;

    request.http.follow_redirects = false;
    if (!credentials->sas_token.empty()) {
        std::string_view sas = credentials->sas_token;
        while (sas.starts_with('?') || sas.starts_with('&'))
            sas.remove_prefix(1);
        request.url += concat(request.url.contains('?') ? "&" : "?", sas);
        return request;
    }
    if (!credentials->bearer_token.empty()) {
        request.headers.emplace_back("Authorization", "Bearer " + credentials->bearer_token);
        return request;
    }
    if (account.empty() || credentials->secret_access_key.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, path + ": no Azure credentials; configure a SAS, access token or "
                                         "account key, install a custom provider, or set "
                                         "AZURE_NO_SIGN_REQUEST=YES"});
    }
    std::string date = rfc7231_date(signing_time);
    auto authorization =
        shared_key(account, credentials->secret_access_key, request.url, date, range, if_match);
    if (!authorization)
        return std::unexpected(authorization.error());
    request.headers.emplace_back("x-ms-date", std::move(date));
    request.headers.emplace_back("Authorization", std::move(*authorization));
    return request;
}

} // namespace

const CloudProvider& azure_provider() noexcept {
    static const CloudProvider provider{
        Backend::Azure,
        KARU_CREDENTIALS_AZURE,
        "AZURE_NO_SIGN_REQUEST",
        false,
        CREDENTIAL_OPTIONS,
        load_azure_credentials,
        [](const RequestContext& request) {
            return prepare_azure(request.config, request.object, request.credentials, request.range,
                                 request.if_match, request.signing_time);
        }};
    return provider;
}

} // namespace karu::backends
