#ifndef KARU_BACKENDS_S3_CREDENTIALS_HPP
#define KARU_BACKENDS_S3_CREDENTIALS_HPP

#include "credentials.hpp"

#include <string_view>

namespace karu::backends {

inline constexpr std::string_view AWS_CREDENTIALS_REMEDY =
    "set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY, install a custom provider, or set "
    "AWS_NO_SIGN_REQUEST=YES for a public object";

std::expected<ProviderCredentials, RequestError> load_aws_credentials(const ConfigSnapshot& config,
                                                                      std::string_view path);

} // namespace karu::backends

#endif
