#include "azure_credentials.hpp"

#include "../text.hpp"
#include "credentials.hpp"
#include "crypto.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <span>
#include <unordered_map>

namespace karu::backends {
namespace {

constexpr std::string_view CONNECTION_STRING = "AZURE_STORAGE_CONNECTION_STRING";

// The storage credential set as options. A SAS, a token and a key are
// alternatives, so one that is set less specifically than another is left out:
// it can belong to another account.
ProviderCredentials storage_options(const ConfigSnapshot& config, std::string_view path) {
    struct Secret {
        std::string ProviderCredentials::* member;
        std::string_view option;
        const char* connection_name;
    };
    // SAS first, the order in which a request uses them.
    static constexpr std::array<Secret, 3> SECRETS{{
        {&ProviderCredentials::sas_token, "AZURE_STORAGE_SAS_TOKEN", "sharedaccesssignature"},
        {&ProviderCredentials::bearer_token, "AZURE_STORAGE_ACCESS_TOKEN", ""},
        {&ProviderCredentials::secret_access_key, "AZURE_STORAGE_ACCESS_KEY", "accountkey"},
    }};
    const AzureConnection connection(config, path);
    const std::size_t connection_level = config.specificity(path, CONNECTION_STRING);
    ProviderCredentials result;
    std::size_t level = 0;
    const auto offer = [&](std::string& member, std::string value, std::size_t set_at) {
        if (value.empty() || set_at < level)
            return;
        if (set_at > level)
            result = {};
        level = set_at;
        if (member.empty())
            member = std::move(value);
    };
    for (const auto& [member, option, connection_name] : SECRETS) {
        offer(result.*member, config.option(path, option), config.specificity(path, option));
        offer(result.*member, connection.value(connection_name), connection_level);
    }
    result.account_name = azure_account(config, path, connection);
    return result;
}

// Service principal or workload identity.
struct ServicePrincipal {
    std::string tenant;
    std::string client;
    // The name of the option that holds the secret or the token file, and its value.
    std::string_view proof_option;
    std::string proof;

    [[nodiscard]] bool configured() const noexcept {
        return !tenant.empty() && !client.empty() && !proof.empty();
    }
};

constexpr std::string_view CLIENT_SECRET = "AZURE_CLIENT_SECRET";

ServicePrincipal service_principal(const ConfigSnapshot& config, std::string_view path) {
    // Azure's SDKs also try the secret first; a cluster can set the token file in
    // every container.
    const std::string_view proof =
        config.preferred(path, CLIENT_SECRET, "AZURE_FEDERATED_TOKEN_FILE");
    return {.tenant = config.option(path, "AZURE_TENANT_ID"),
            .client = config.option(path, "AZURE_CLIENT_ID"),
            .proof_option = proof,
            .proof = config.option(path, proof)};
}

std::expected<ProviderCredentials, RequestError>
service_principal_token(const ConfigSnapshot& config, std::string_view path,
                        const ServicePrincipal& principal) {
    std::string grant;
    if (principal.proof_option == CLIENT_SECRET) {
        grant = "&client_secret=" + form_encode(principal.proof);
    } else {
        auto assertion =
            read_text_file(config.expand_user_path(principal.proof), "Azure federated token");
        if (!assertion)
            return std::unexpected(assertion.error());
        grant = "&client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%"
                "3Ajwt-bearer&client_assertion=" +
                form_encode(trim(std::move(*assertion)));
    }
    const std::string authority = without_trailing_slash(
        config.option(path, "AZURE_AUTHORITY_HOST", "https://login.microsoftonline.com"));
    const std::string scope =
        config.option(path, "AZURE_STORAGE_SCOPE", "https://storage.azure.com/.default");
    return oauth_token("Azure service principal token request",
                       authority + "/" + form_encode(principal.tenant) + "/oauth2/v2.0/token",
                       "client_id=" + form_encode(principal.client) + grant +
                           "&scope=" + form_encode(scope) + "&grant_type=client_credentials",
                       {}, config.http_options(path));
}

// The query parameter that picks a managed identity, or empty for the default
// one. App Service and the instance metadata service name a resource ID differently.
std::expected<std::string, RequestError> identity_selector(const ConfigSnapshot& config,
                                                           std::string_view path,
                                                           std::string_view resource_name) {
    const std::array<std::pair<std::string_view, std::string>, 3> selectors{{
        {"object_id", config.option(path, "AZURE_IMDS_OBJECT_ID")},
        {"client_id",
         config.option(path, "AZURE_IMDS_CLIENT_ID", config.option(path, "AZURE_CLIENT_ID"))},
        {resource_name, config.option(path, "AZURE_IMDS_MSI_RES_ID")},
    }};
    std::string result;
    for (const auto& [name, value] : selectors) {
        if (value.empty())
            continue;
        if (!result.empty()) {
            return std::unexpected(RequestError{
                KARU_ERR_CONFIG, "set only one Azure managed-identity selector: object ID, "
                                 "client ID, or resource ID"});
        }
        result = concat("&", name, "=", form_encode(value));
    }
    return result;
}

// Asks App Service or the instance metadata service for a token.
std::expected<ProviderCredentials, RequestError>
managed_identity_token(std::string_view source, const ConfigSnapshot& config, std::string_view path,
                       std::string url, std::string_view version, std::string_view selector,
                       const std::vector<Header>& headers, long timeout) {
    url += url.contains('?') ? '&' : '?';
    url += concat(
        "api-version=", version, "&resource=",
        form_encode(config.option(path, "AZURE_STORAGE_RESOURCE", "https://storage.azure.com/")),
        selector);
    auto response = credential_request("GET", url, {}, headers, timeout, config.http_options(path));
    if (!response)
        return std::unexpected(response.error());
    if (!response->ok())
        return std::unexpected(refused_by(source, *response));
    ProviderCredentials result;
    result.bearer_token = json_string(response->body, "access_token").value_or("");
    result.expires_at = json_integer(response->body, "expires_on")
                            .value_or(static_cast<std::int64_t>(std::time(nullptr)) + 3600);
    if (result.bearer_token.empty()) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, concat(source, " response has no access token")});
    }
    return result;
}

} // namespace

AzureConnection::AzureConnection(const ConfigSnapshot& config, std::string_view path) {
    const std::string text = config.option(path, CONNECTION_STRING);
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find(';', start);
        const std::string_view item = std::string_view(text).substr(start, end - start);
        const std::size_t equals = item.find('=');
        if (equals != std::string_view::npos)
            values_.emplace(lower(std::string(item.substr(0, equals))),
                            std::string(item.substr(equals + 1)));
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
}

std::string AzureConnection::value(const std::string& name) const {
    const auto found = values_.find(name);
    return found == values_.end() ? std::string{} : found->second;
}

std::string azure_account(const ConfigSnapshot& config, std::string_view path,
                          const AzureConnection& connection) {
    const std::string connected = connection.value("accountname");
    constexpr std::string_view option = "AZURE_STORAGE_ACCOUNT";
    const bool closer =
        config.specificity(path, CONNECTION_STRING) > config.specificity(path, option);
    return closer && !connected.empty() ? connected : config.option(path, option, connected);
}

std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path) {
    return load_azure_credentials(config, path,
                                  "http://169.254.169.254/metadata/identity/oauth2/token");
}

std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path,
                       std::string_view default_imds) {
    // Prefer storage credentials, then service-principal or workload identity,
    // App Service, and finally managed identity from IMDS.
    ProviderCredentials direct = storage_options(config, path);
    if (config.has_option(path, CONNECTION_STRING))
        return direct;
    if (!direct.sas_token.empty() || !direct.bearer_token.empty() ||
        !direct.secret_access_key.empty())
        return direct;

    if (const auto principal = service_principal(config, path); principal.configured())
        return service_principal_token(config, path, principal);

    const std::string app_service = config.option(path, "IDENTITY_ENDPOINT");
    const auto selector =
        identity_selector(config, path, app_service.empty() ? "msi_res_id" : "mi_res_id");
    if (!selector)
        return std::unexpected(selector.error());
    if (!app_service.empty()) {
        std::vector<Header> headers;
        if (std::string secret = config.option(path, "IDENTITY_HEADER"); !secret.empty())
            headers.emplace_back("X-IDENTITY-HEADER", std::move(secret));
        return managed_identity_token("Azure App Service identity", config, path, app_service,
                                      "2019-08-01", *selector, headers, 2);
    }

    const bool named_endpoint = config.has_option(path, "IMDS_ENDPOINT");
    if (!config.discover_default_credentials() && !named_endpoint)
        return direct;
    auto token = managed_identity_token("Azure managed identity endpoint", config, path,
                                        config.option(path, "IMDS_ENDPOINT", default_imds),
                                        "2018-02-01", *selector, {{"Metadata", "true"}}, 1);
    // Most machines have no metadata service, so only a named one has to answer.
    if (!token && !named_endpoint)
        return direct;
    return token;
}

} // namespace karu::backends
