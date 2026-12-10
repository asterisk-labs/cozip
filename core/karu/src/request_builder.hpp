#ifndef KARU_REQUEST_BUILDER_HPP
#define KARU_REQUEST_BUILDER_HPP

#include "config.hpp"
#include "credential_cache.hpp"
#include "locator.hpp"
#include "request.hpp"

#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace karu {

namespace backends {
struct CloudProvider;
}

// Per-client request materializer. Locators stay free of endpoints and
// credentials; this object resolves and signs after the byte range is known.
class RequestBuilder {
  public:
    explicit RequestBuilder(ConfigSnapshot config) : config_(std::move(config)) {}

    [[nodiscard]] std::expected<PreparedRequest, RequestError>
    prepare(const Locator& locator, std::uint64_t first, std::uint64_t length,
            std::string_view region_hint = {}, std::string_view if_match = {});

    // May read files, run helpers or call metadata services: keep it off the I/O loop.
    [[nodiscard]] std::expected<ResolvedCredentials, RequestError>
    resolve_credentials(const Locator& locator);

    // Whether a request for this backend needs resolve_credentials() first.
    [[nodiscard]] static bool needs_credentials(Backend backend) noexcept;

    [[nodiscard]] std::expected<PreparedRequest, RequestError>
    materialize(const Locator& locator, const ResolvedCredentials& credentials, std::uint64_t first,
                std::uint64_t length, std::string_view region_hint = {},
                std::string_view if_match = {});

    // The last `length` bytes of the object, whatever its size.
    [[nodiscard]] std::expected<PreparedRequest, RequestError>
    prepare_suffix(const Locator& locator, std::uint64_t length, std::string_view region_hint = {},
                   std::string_view if_match = {});

    // generation is the one the rejected request was signed with.
    void invalidate_credentials(const Locator& locator, std::uint64_t generation);

    // Cache S3 regions by endpoint and bucket for this client.
    [[nodiscard]] std::string known_region(const Locator& locator);
    void remember_region(const Locator& locator, std::string_view region);

    [[nodiscard]] const ConfigSnapshot& config() const noexcept { return config_; }

  private:
    [[nodiscard]] std::expected<PreparedRequest, RequestError>
    materialize_range(const Locator& locator, const ResolvedCredentials& credentials,
                      std::string range, std::string_view region_hint, std::string_view if_match);

    ConfigSnapshot config_;
    CredentialCache credentials_;
    std::mutex regions_mutex_;
    std::unordered_map<std::string, std::string> regions_;
};

} // namespace karu

#endif
