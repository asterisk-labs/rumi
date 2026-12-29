#include "s3_credentials.hpp"

#include "../text.hpp"
#include "aws_profile.hpp"
#include "credentials.hpp"
#include "s3_signing.hpp"
#include "url.hpp"

#include <charconv>
#include <ctime>

namespace karu::backends {
namespace {

bool safe_container_endpoint(std::string_view url) {
    auto parts = split_url(url);
    if (!parts)
        return false;
    const std::string scheme = lower(parts->scheme);
    if (scheme == "https")
        return true;
    if (scheme != "http")
        return false;

    // Loopback, then the ECS and EKS Pod Identity agents.
    const std::string host = authority_host(parts->authority);
    return host == "127.0.0.1" || host == "::1" || host == "localhost" || host == "169.254.170.2" ||
           host == "169.254.170.23" || host == "fd00:ec2::23";
}

// Session tokens of the global endpoint do not work in opt-in regions.
std::string default_sts_endpoint(std::string_view region) {
    return region.empty() || !valid_aws_region(region)
               ? "https://sts.amazonaws.com/"
               : concat("https://sts.", region, ".", aws_dns_suffix(region), "/");
}

// Whether a role's temporary credentials have every field and still last.
bool usable_session(const ProviderCredentials& credentials) {
    return !credentials.access_key_id.empty() && !credentials.secret_access_key.empty() &&
           !credentials.session_token.empty() && credentials.expires_at > std::time(nullptr);
}

std::expected<ProviderCredentials, RequestError>
aws_web_identity(const std::string& role, const std::string& token_file, std::string session_name,
                 const std::string& endpoint, const HttpRequestOptions& http) {
    auto token = read_text_file(token_file, "AWS web identity token");
    if (!token)
        return std::unexpected(token.error());
    if (session_name.empty())
        session_name = "karu-" + std::to_string(std::time(nullptr));
    const std::string form =
        "Action=AssumeRoleWithWebIdentity&Version=2011-06-15&RoleArn=" + form_encode(role) +
        "&RoleSessionName=" + form_encode(session_name) +
        "&WebIdentityToken=" + form_encode(trim(*token));
    auto response = credential_request(
        "POST", endpoint, form, {{"Content-Type", "application/x-www-form-urlencoded"}}, 5, http);
    if (!response)
        return std::unexpected(response.error());
    if (!response->ok())
        return std::unexpected(refused_by("AWS web identity exchange", *response));
    ProviderCredentials result;
    result.access_key_id = xml_value(response->body, "AccessKeyId").value_or("");
    result.secret_access_key = xml_value(response->body, "SecretAccessKey").value_or("");
    result.session_token = xml_value(response->body, "SessionToken").value_or("");
    if (const auto expiration = xml_value(response->body, "Expiration")) {
        const auto parsed = iso8601_epoch(*expiration);
        if (!parsed) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "AWS web identity Expiration is not an ISO 8601 time"});
        }
        result.expires_at = *parsed;
    }
    if (!usable_session(result)) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "AWS web identity response is incomplete"});
    }
    return result;
}

// The URL of the ECS or EKS endpoint, or empty outside of a container.
std::string container_endpoint(const ConfigSnapshot& config, std::string_view path) {
    // As in the AWS SDKs, the relative URI and the token file win. An option set
    // for this client or path still replaces one that the container set.
    constexpr std::string_view relative_option = "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI";
    const std::string_view option =
        config.preferred(path, relative_option, "AWS_CONTAINER_CREDENTIALS_FULL_URI");
    std::string url = config.option(path, option);
    if (!url.empty() && option == relative_option)
        url.insert(0, "http://169.254.170.2");
    return url;
}

std::expected<std::string, RequestError> container_token(const ConfigSnapshot& config,
                                                         std::string_view path) {
    constexpr std::string_view file_option = "AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE";
    const std::string_view option =
        config.preferred(path, file_option, "AWS_CONTAINER_AUTHORIZATION_TOKEN");
    const std::string value = config.option(path, option);
    if (value.empty() || option != file_option)
        return value;
    return read_text_file(config.expand_user_path(value), "AWS container authorization token")
        .transform([](const std::string& token) { return trim(token); });
}

std::expected<ProviderCredentials, RequestError>
container_credentials(const ConfigSnapshot& config, std::string_view path, const std::string& url) {
    if (!safe_container_endpoint(url)) {
        return std::unexpected(RequestError{KARU_ERR_CREDENTIALS,
                                            "AWS_CONTAINER_CREDENTIALS_FULL_URI must use "
                                            "HTTPS or a loopback, ECS or EKS host"});
    }
    const auto token = container_token(config, path);
    if (!token)
        return std::unexpected(token.error());
    std::vector<Header> headers;
    if (!token->empty())
        headers.emplace_back("Authorization", *token);
    auto response = credential_request("GET", url, {}, headers, 2, config.http_options(path));
    if (!response)
        return std::unexpected(response.error());
    if (!response->ok())
        return std::unexpected(refused_by("AWS container credentials endpoint", *response));
    ProviderCredentials result = aws_json_credentials(response->body);
    if (!usable_session(result)) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "AWS container credentials are incomplete"});
    }
    return result;
}

std::string metadata_failure(std::string_view step,
                             const std::expected<HttpResponse, RequestError>& response) {
    return response ? concat(step, " returned ", failed_response(*response))
                    : concat(step, ": ", response.error().message);
}

// IMDSv2. The error names the step that failed.
std::expected<ProviderCredentials, std::string>
instance_metadata(std::string_view service, long timeout, const HttpRequestOptions& http) {
    const std::string roles = concat(service, "/latest/meta-data/iam/security-credentials/");
    auto token =
        credential_request("PUT", concat(service, "/latest/api/token"), {},
                           {{"X-aws-ec2-metadata-token-ttl-seconds", "21600"}}, timeout, http);
    if (!token || !token->ok())
        return std::unexpected(metadata_failure("IMDS token request", token));
    const std::vector<Header> headers{{"X-aws-ec2-metadata-token", trim(token->body)}};
    auto role_name = credential_request("GET", roles, {}, headers, timeout, http);
    if (!role_name || !role_name->ok())
        return std::unexpected(metadata_failure("IMDS role request", role_name));
    auto response = credential_request("GET", concat(roles, form_encode(trim(role_name->body))), {},
                                       headers, timeout, http);
    if (!response || !response->ok())
        return std::unexpected(metadata_failure("IMDS credentials request", response));
    ProviderCredentials result = aws_json_credentials(response->body);
    if (!usable_session(result))
        return std::unexpected("IMDS credentials are incomplete");
    return result;
}

} // namespace

std::expected<ProviderCredentials, RequestError> load_aws_credentials(const ConfigSnapshot& config,
                                                                      std::string_view path) {
    return load_aws_credentials(config, path, "http://169.254.169.254");
}

std::expected<ProviderCredentials, RequestError>
load_aws_credentials(const ConfigSnapshot& config, std::string_view path,
                     std::string_view metadata_service) {
    // Keep this order in sync with CONFIGURATION.md: explicit values, profile
    // or web identity, container credentials, then instance metadata.
    auto direct = credentials_from_options(config, path, "AWS", "AWS");
    if (!direct || !direct->access_key_id.empty())
        return direct;

    const std::string profile = config.option(path, "AWS_PROFILE", "default");
    const bool profile_was_explicit = config.has_option(path, "AWS_PROFILE");
    auto loaded_profile = read_aws_profile(config, path, profile, "AWS_CONFIG_FILE",
                                           "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    if (!loaded_profile)
        return std::unexpected(loaded_profile.error());
    if (profile_was_explicit && !loaded_profile->found) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "AWS profile '" + profile + "' was not found"});
    }

    std::string role = config.option(path, "AWS_ROLE_ARN", loaded_profile->value("role_arn"));
    std::string web_token = config.expand_user_path(config.option(
        path, "AWS_WEB_IDENTITY_TOKEN_FILE", loaded_profile->value("web_identity_token_file")));
    if (!role.empty() && !web_token.empty()) {
        auto credentials = aws_web_identity(
            role, web_token,
            config.option(path, "AWS_ROLE_SESSION_NAME",
                          loaded_profile->value("role_session_name")),
            config.option(path, "AWS_STS_ENDPOINT",
                          default_sts_endpoint(
                              config.option(path, "AWS_REGION", loaded_profile->value("region")))),
            config.http_options(path));
        if (credentials)
            credentials->region = loaded_profile->value("region");
        return credentials;
    }
    // AWS_ROLE_ARN alone names no way to assume the role, and other tools set it too.
    if (!loaded_profile->value("role_arn").empty()) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS,
                         "AWS chained AssumeRole profiles require a custom credential provider; "
                         "credential_process and web identity profiles are supported natively"});
    }
    auto profile_credentials = credentials_from_aws_profile(
        *loaded_profile, "AWS", config.client_options().request_timeout_seconds);
    if (!profile_credentials)
        return std::unexpected(profile_credentials.error());
    if (!profile_credentials->access_key_id.empty())
        return profile_credentials;

    if (const std::string url = container_endpoint(config, path); !url.empty())
        return container_credentials(config, path, url);

    const bool metadata_setting = config.has_option(path, "AWS_EC2_METADATA_DISABLED");
    const bool metadata_disabled =
        option_is_true(config.option(path, "AWS_EC2_METADATA_DISABLED", "NO"));
    const bool try_imds =
        !metadata_disabled && (config.discover_default_credentials() || metadata_setting);
    if (!try_imds)
        return ProviderCredentials{};
    // ConfigBuilder::freeze() has checked the value.
    const std::string timeout_text = config.option(path, "AWS_METADATA_SERVICE_TIMEOUT", "1");
    long timeout = 1;
    std::from_chars(timeout_text.data(), timeout_text.data() + timeout_text.size(), timeout);
    auto metadata = instance_metadata(metadata_service, timeout, config.http_options(path));
    if (metadata)
        return std::move(*metadata);
    // The chain falls through silently, so this is the one place that says
    // what each source found.
    const std::string profile_note =
        "AWS profile '" + profile + (loaded_profile->found ? "' has no keys" : "' was not found");
    return std::unexpected(RequestError{KARU_ERR_CREDENTIALS,
                                        concat("no AWS credentials (", profile_note, "; ",
                                               metadata.error(), "); ", AWS_CREDENTIALS_REMEDY)});
}

} // namespace karu::backends
