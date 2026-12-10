#ifndef KARU_BACKENDS_CREDENTIALS_HPP
#define KARU_BACKENDS_CREDENTIALS_HPP

#include "../config.hpp"
#include "../request.hpp"

#include <array>
#include <cstdint>
#include <ctime>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace karu::backends {

using Header = std::pair<std::string, std::string>;

struct HttpResponse {
    long status = 0;
    std::string body;
};

// "HTTP 401: invalid_client: <description>" for a credential endpoint that
// refused the request.
[[nodiscard]] std::string failed_response(const HttpResponse& response);

using IniSection = std::unordered_map<std::string, std::string>;
using IniFile = std::unordered_map<std::string, IniSection>;

[[nodiscard]] std::expected<std::string, RequestError> read_text_file(const std::string& path,
                                                                      std::string_view purpose);
[[nodiscard]] std::expected<bool, RequestError> path_exists(const std::string& path,
                                                            std::string_view purpose);
[[nodiscard]] std::optional<std::string> json_string(std::string_view json, std::string_view name);
[[nodiscard]] std::optional<std::int64_t> json_integer(std::string_view json,
                                                       std::string_view name);
// The raw text of a top-level member whose value is an object.
[[nodiscard]] std::optional<std::string_view> json_object(std::string_view json,
                                                          std::string_view name);
// The members of an object whose values must all be strings.
[[nodiscard]] std::optional<std::vector<Header>> json_string_members(std::string_view object);
[[nodiscard]] std::optional<std::string> xml_value(std::string_view xml, std::string_view name);

// How the running libcurl finds CA certificates.
struct CurlCaSupport {
    unsigned version = 0;
    std::string_view tls;
    bool default_ca_path = false;
    bool default_bundle = false;
    bool hashed_ca_directory = false;
};

enum class CaDefault { none, directory, bundle };

[[nodiscard]] bool has_hashed_certificates(const char* path);
[[nodiscard]] const CurlCaSupport& running_curl_ca_support();
[[nodiscard]] CaDefault ca_default_to_clear(const HttpRequestOptions& options,
                                            const CurlCaSupport& curl) noexcept;

[[nodiscard]] std::expected<HttpResponse, RequestError>
credential_request(std::string_view method, const std::string& url, std::string_view body,
                   const std::vector<Header>& headers, long timeout_seconds = 5,
                   const HttpRequestOptions& options = {});
[[nodiscard]] std::expected<ProviderCredentials, RequestError>
oauth_token(std::string_view source, const std::string& url, const std::string& form,
            const std::vector<Header>& extra_headers = {}, const HttpRequestOptions& options = {});
[[nodiscard]] std::int64_t token_expiry(std::int64_t lifetime);

[[nodiscard]] std::string date_utc(std::time_t now, const char* format);
[[nodiscard]] std::string rfc7231_date(std::time_t now);
[[nodiscard]] std::optional<std::int64_t> iso8601_epoch(std::string_view text);
[[nodiscard]] IniFile parse_ini(std::string_view contents);
[[nodiscard]] std::expected<IniFile, RequestError> read_ini(const std::string& path,
                                                            std::string_view purpose);
[[nodiscard]] std::string range_header(std::uint64_t first, std::uint64_t length);
[[nodiscard]] std::string suffix_range_header(std::uint64_t length);

[[nodiscard]] std::expected<ProviderCredentials, RequestError>
copy_callback_credentials(const std::shared_ptr<CredentialCallback>& callback,
                          karu_credentials_kind kind, std::string_view path);
[[nodiscard]] std::expected<void, RequestError> add_configured_headers(const ConfigSnapshot& config,
                                                                       std::string_view path,
                                                                       std::vector<Header>& headers,
                                                                       bool protect_authentication);

} // namespace karu::backends

#endif
