#ifndef KARU_BACKENDS_AZURE_CREDENTIALS_HPP
#define KARU_BACKENDS_AZURE_CREDENTIALS_HPP

#include "credentials.hpp"

#include <string>
#include <string_view>
#include <unordered_map>

namespace karu::backends {

// AZURE_STORAGE_CONNECTION_STRING, by lowercase name.
class AzureConnection {
  public:
    AzureConnection(const ConfigSnapshot& config, std::string_view path);
    // Empty when the string does not set the name.
    [[nodiscard]] std::string value(const std::string& name) const;

  private:
    std::unordered_map<std::string, std::string> values_;
};

// The storage account set as an option or, when that is set more specifically, by
// the connection string.
[[nodiscard]] std::string azure_account(const ConfigSnapshot& config, std::string_view path,
                                        const AzureConnection& connection);

[[nodiscard]] std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path);
// Tests replace the default for IMDS_ENDPOINT, whose address is link-local.
[[nodiscard]] std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path,
                       std::string_view default_imds);

} // namespace karu::backends

#endif
