#include "credentials.hpp"

#include "../platform.hpp"
#include "../text.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <openssl/pem.h>
#include <ranges>
#include <span>
#include <sstream>
#include <unordered_map>

namespace karu::backends {

std::expected<bool, RequestError> path_exists(const std::string& path, std::string_view purpose) {
    const auto native = os::checked_path(path);
    std::error_code error = native ? std::error_code{} : native.error();
    const bool exists = native && std::filesystem::exists(*native, error);
    if (error) {
        return std::unexpected(RequestError{KARU_ERR_CREDENTIALS, std::string(purpose) +
                                                                      ": cannot inspect '" + path +
                                                                      "': " + error.message()});
    }
    return exists;
}

std::expected<std::string, RequestError> read_text_file(const std::string& path,
                                                        std::string_view purpose) {
    const auto native = os::checked_path(path);
    std::ifstream stream;
    if (native)
        stream.open(*native, std::ios::binary);
    if (!stream.is_open()) {
        return std::unexpected(RequestError{KARU_ERR_CREDENTIALS,
                                            std::string(purpose) + ": cannot open '" + path + "'"});
    }
    constexpr std::size_t limit = 1u << 20;
    std::string contents;
    std::array<char, 4096> buffer{};
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::size_t read = static_cast<std::size_t>(stream.gcount());
        if (read > limit - contents.size()) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS, std::string(purpose) + ": file exceeds 1 MiB"});
        }
        contents.append(buffer.data(), read);
    }
    if (!stream.eof()) {
        return std::unexpected(RequestError{KARU_ERR_CREDENTIALS,
                                            std::string(purpose) + ": cannot read '" + path + "'"});
    }
    return contents;
}

namespace {

std::size_t skip_json_space(std::string_view json, std::size_t cursor) {
    while (cursor < json.size() && ascii_space(json[cursor]))
        ++cursor;
    return cursor;
}

// The position after the string that opens at cursor.
std::optional<std::size_t> skip_json_string(std::string_view json, std::size_t cursor) {
    for (++cursor; cursor < json.size(); ++cursor) {
        if (json[cursor] == '\\')
            ++cursor;
        else if (json[cursor] == '"')
            return cursor + 1;
    }
    return std::nullopt;
}

// The position after the value that starts at cursor. Objects and arrays are
// skipped whole, so a nested key never answers a top-level lookup.
std::optional<std::size_t> skip_json_value(std::string_view json, std::size_t cursor) {
    if (cursor >= json.size())
        return std::nullopt;
    if (json[cursor] == '"')
        return skip_json_string(json, cursor);
    if (json[cursor] != '{' && json[cursor] != '[') {
        const std::size_t end = std::min(json.find_first_of(",}] \t\r\n", cursor), json.size());
        return end == cursor ? std::nullopt : std::optional(end);
    }
    std::size_t depth = 0;
    while (cursor < json.size()) {
        const char c = json[cursor];
        if (c == '"') {
            const auto end = skip_json_string(json, cursor);
            if (!end)
                return std::nullopt;
            cursor = *end;
            continue;
        }
        if (c == '{' || c == '[')
            ++depth;
        else if ((c == '}' || c == ']') && --depth == 0)
            return cursor + 1;
        ++cursor;
    }
    return std::nullopt;
}

// Calls visit(key, value) for each member of a JSON object, both still in their
// JSON spelling, until visit returns false. Returns false for a malformed object.
template <typename Visit> bool visit_json_members(std::string_view json, Visit visit) {
    std::size_t cursor = skip_json_space(json, 0);
    if (cursor >= json.size() || json[cursor] != '{')
        return false;
    cursor = skip_json_space(json, cursor + 1);
    if (cursor < json.size() && json[cursor] == '}')
        return true;
    while (cursor < json.size() && json[cursor] == '"') {
        const auto key_end = skip_json_string(json, cursor);
        if (!key_end)
            return false;
        const std::string_view key = json.substr(cursor, *key_end - cursor);
        cursor = skip_json_space(json, *key_end);
        if (cursor >= json.size() || json[cursor] != ':')
            return false;
        const std::size_t value_start = skip_json_space(json, cursor + 1);
        const auto value_end = skip_json_value(json, value_start);
        if (!value_end)
            return false;
        if (!visit(key, json.substr(value_start, *value_end - value_start)))
            return true;
        cursor = skip_json_space(json, *value_end);
        if (cursor < json.size() && json[cursor] == '}')
            return true;
        if (cursor >= json.size() || json[cursor] != ',')
            return false;
        cursor = skip_json_space(json, cursor + 1);
    }
    return false;
}

std::optional<std::string_view> json_member(std::string_view json, std::string_view name) {
    std::optional<std::string_view> found;
    visit_json_members(json, [&](std::string_view key, std::string_view value) {
        if (key.substr(1, key.size() - 2) != name)
            return true;
        found = value;
        return false;
    });
    return found;
}

std::optional<std::string> decode_json_string(std::string_view quoted) {
    if (quoted.size() < 2 || quoted.front() != '"' || quoted.back() != '"')
        return std::nullopt;
    std::string result;
    for (std::size_t cursor = 1; cursor + 1 < quoted.size(); ++cursor) {
        if (quoted[cursor] != '\\') {
            result.push_back(quoted[cursor]);
            continue;
        }
        switch (quoted[++cursor]) {
        case '"':
        case '\\':
        case '/':
            result.push_back(quoted[cursor]);
            break;
        case 'b':
            result.push_back('\b');
            break;
        case 'f':
            result.push_back('\f');
            break;
        case 'n':
            result.push_back('\n');
            break;
        case 'r':
            result.push_back('\r');
            break;
        case 't':
            result.push_back('\t');
            break;
        default:
            return std::nullopt;
        }
    }
    return result;
}

} // namespace

std::optional<std::string> json_string(std::string_view json, std::string_view name) {
    const auto value = json_member(json, name);
    return value ? decode_json_string(*value) : std::nullopt;
}

std::optional<std::int64_t> json_integer(std::string_view json, std::string_view name) {
    const auto value = json_member(json, name);
    if (!value)
        return std::nullopt;
    std::string_view digits = *value;
    std::optional<std::string> quoted;
    if (digits.starts_with('"')) {
        quoted = decode_json_string(digits);
        if (!quoted)
            return std::nullopt;
        digits = *quoted;
    }
    std::int64_t result = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
        return std::nullopt;
    return result;
}

std::optional<std::string_view> json_object(std::string_view json, std::string_view name) {
    const auto value = json_member(json, name);
    return value && value->starts_with('{') ? value : std::nullopt;
}

std::optional<std::vector<Header>> json_string_members(std::string_view object) {
    std::vector<Header> members;
    bool strings = true;
    const bool parsed =
        visit_json_members(object, [&](std::string_view key, std::string_view value) {
            auto name = decode_json_string(key);
            auto text = decode_json_string(value);
            strings = name && text;
            if (strings)
                members.emplace_back(std::move(*name), std::move(*text));
            return strings;
        });
    if (!parsed || !strings)
        return std::nullopt;
    return members;
}

std::optional<std::string> xml_value(std::string_view xml, std::string_view name) {
    const std::string open = "<" + std::string(name) + ">";
    const std::string close = "</" + std::string(name) + ">";
    const std::size_t first = xml.find(open);
    if (first == std::string_view::npos)
        return std::nullopt;
    const std::size_t start = first + open.size();
    const std::size_t end = xml.find(close, start);
    return end == std::string_view::npos
               ? std::nullopt
               : std::optional(std::string(xml.substr(start, end - start)));
}

std::string failed_response(const HttpResponse& response) {
    // OAuth and Google APIs answer in JSON, AWS STS in XML. Only the error
    // fields are quoted, never the rest of the body.
    std::string detail;
    if (auto code = json_string(response.body, "error")) {
        detail = std::move(*code);
        if (auto description = json_string(response.body, "error_description");
            description && !description->empty())
            detail += ": " + *description;
    } else if (auto error = json_object(response.body, "error")) {
        detail = json_string(*error, "message").value_or("");
    } else if (auto message = json_string(response.body, "message")) {
        detail = std::move(*message);
    } else if (auto xml_code = xml_value(response.body, "Code")) {
        detail = std::move(*xml_code);
        if (auto xml_message = xml_value(response.body, "Message");
            xml_message && !xml_message->empty())
            detail += ": " + *xml_message;
    }
    detail = redact_urls(detail);
    constexpr std::size_t limit = 300;
    if (detail.size() > limit) {
        std::size_t end = limit;
        while (end > 0 && (static_cast<unsigned char>(detail[end]) & 0xC0) == 0x80)
            --end;
        detail.resize(end);
        detail += "...";
    }
    std::ranges::replace_if(
        detail, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }, ' ');
    if (detail.empty())
        return concat("HTTP ", response.status);
    return concat("HTTP ", response.status, ": ", detail);
}

namespace {

std::size_t collect_body(char* data, std::size_t size, std::size_t count,
                         void* user_data) noexcept {
    if (size != 0 && count > std::numeric_limits<std::size_t>::max() / size)
        return 0;
    const std::size_t length = size * count;
    constexpr std::size_t limit = 1u << 20;
    auto& result = *static_cast<std::string*>(user_data);
    if (length > limit - std::min(result.size(), limit))
        return 0;
    try {
        result.append(data, length);
    } catch (...) {
        return 0;
    }
    return length;
}

long curl_http_version(HttpVersion version) noexcept {
    switch (version) {
    case HttpVersion::Automatic:
        return CURL_HTTP_VERSION_NONE;
    case HttpVersion::Http2Tls:
        return CURL_HTTP_VERSION_2TLS;
    case HttpVersion::Http2PriorKnowledge:
        return CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE;
    case HttpVersion::Http1_1:
        return CURL_HTTP_VERSION_1_1;
    }
    return CURL_HTTP_VERSION_1_1;
}

template <typename Value>
std::expected<void, RequestError> set_credential_option(CURL* easy, CURLoption option,
                                                        Value value) {
    const CURLcode code = curl_easy_setopt(easy, option, value);
    if (code == CURLE_OK)
        return {};
    return std::unexpected(
        RequestError{KARU_ERR_CREDENTIALS,
                     std::string("credential endpoint setup: ") + curl_easy_strerror(code)});
}

template <typename Value, typename... Rest>
std::expected<void, RequestError> set_credential_options(CURL* easy, CURLoption option, Value value,
                                                         Rest... rest) {
    if (auto configured = set_credential_option(easy, option, value); !configured)
        return configured;
    if constexpr (sizeof...(rest) == 0)
        return {};
    else
        return set_credential_options(easy, rest...);
}

} // namespace

bool has_hashed_certificates(const char* path) {
    if (path == nullptr)
        return false;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end;
         entry.increment(error)) {
        const std::string name = entry->path().filename().string();
        if (name.size() != 10 || name[8] != '.' || name[9] != '0' ||
            !std::all_of(name.begin(), name.begin() + 8, ascii_xdigit))
            continue;
        if (!entry->is_regular_file(error) || error) {
            error.clear();
            continue;
        }
        std::unique_ptr<BIO, decltype(&BIO_free)> file(
            BIO_new_file(entry->path().string().c_str(), "r"), BIO_free);
        if (!file)
            continue;
        std::unique_ptr<X509, decltype(&X509_free)> certificate(
            PEM_read_bio_X509(file.get(), nullptr, nullptr, nullptr), X509_free);
        unsigned long hash = 0;
        std::from_chars(name.data(), name.data() + 8, hash, 16);
        if (certificate && X509_subject_name_hash(certificate.get()) == hash)
            return true;
    }
    return false;
}

const CurlCaSupport& running_curl_ca_support() {
    static const CurlCaSupport support = [] {
        CurlCaSupport result;
        const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
        if (info == nullptr)
            return result;
        result.version = info->version_num;
        result.tls = info->ssl_version != nullptr ? info->ssl_version : "";
        result.default_ca_path = info->capath != nullptr;
        std::error_code error;
        result.default_bundle =
            info->cainfo != nullptr && std::filesystem::is_regular_file(info->cainfo, error);
        result.hashed_ca_directory =
            info->capath != nullptr && has_hashed_certificates(info->capath);
        return result;
    }();
    return support;
}

// A hashed directory loads certificates on demand. An explicit bundle uses
// libcurl's CA cache instead, which requires clearing the default directory.
CaDefault ca_default_to_clear(const HttpRequestOptions& options,
                              const CurlCaSupport& curl) noexcept {
    const bool openssl = curl.tls.starts_with("OpenSSL/") || curl.tls.starts_with("LibreSSL/") ||
                         curl.tls.starts_with("BoringSSL") || curl.tls.starts_with("AWS-LC/") ||
                         curl.tls.starts_with("quictls/");
    if (!openssl || !options.ca_path.empty())
        return CaDefault::none;
    const bool configured_bundle = !options.ca_bundle.empty() && !options.system_ca_bundle;
    if (!configured_bundle && curl.hashed_ca_directory)
        return CaDefault::bundle;
    if (curl.version >= 0x075700 && curl.default_ca_path &&
        (!options.ca_bundle.empty() || curl.default_bundle)) {
        return CaDefault::directory;
    }
    return CaDefault::none;
}

std::expected<HttpResponse, RequestError>
credential_request(std::string_view method, const std::string& url, std::string_view body,
                   const std::vector<Header>& headers, long timeout_seconds,
                   const HttpRequestOptions& options) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
    if (!easy)
        return std::unexpected(RequestError{KARU_ERR_NOMEM, "curl_easy_init failed"});
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(nullptr, curl_slist_free_all);
    for (const auto& [name, value] : headers) {
        if (name.empty() || name.find_first_of(":\r\n") != std::string::npos ||
            value.find_first_of("\r\n") != std::string::npos) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS, "credential header is invalid"});
        }
        const std::string line = name + ": " + value;
        curl_slist* appended = curl_slist_append(list.get(), line.c_str());
        if (appended == nullptr)
            return std::unexpected(RequestError{KARU_ERR_NOMEM, "cannot build credential headers"});
        static_cast<void>(list.release());
        list.reset(appended);
    }
    HttpResponse response;
    std::array<char, CURL_ERROR_SIZE> error{};
    auto configured = set_credential_options(
        easy.get(), CURLOPT_URL, url.c_str(), CURLOPT_NOSIGNAL, 1L, CURLOPT_CONNECTTIMEOUT,
        timeout_seconds, CURLOPT_TIMEOUT, timeout_seconds * 2, CURLOPT_WRITEFUNCTION, collect_body,
        CURLOPT_WRITEDATA, &response.body, CURLOPT_ERRORBUFFER, error.data(), CURLOPT_HTTP_VERSION,
        curl_http_version(options.version));
    if (!configured)
        return std::unexpected(configured.error());
    if (!options.ca_bundle.empty()) {
        configured = set_credential_option(easy.get(), CURLOPT_CAINFO, options.ca_bundle.c_str());
        if (!configured)
            return std::unexpected(configured.error());
    }
    if (!options.ca_path.empty()) {
        configured = set_credential_option(easy.get(), CURLOPT_CAPATH, options.ca_path.c_str());
        if (!configured)
            return std::unexpected(configured.error());
    }
    switch (ca_default_to_clear(options, running_curl_ca_support())) {
    case CaDefault::directory:
        configured = set_credential_option(easy.get(), CURLOPT_CAPATH, static_cast<char*>(nullptr));
        break;
    case CaDefault::bundle:
        configured = set_credential_option(easy.get(), CURLOPT_CAINFO, static_cast<char*>(nullptr));
        break;
    case CaDefault::none:
        break;
    }
    if (!configured)
        return std::unexpected(configured.error());
    if (!options.proxy.empty()) {
        configured = set_credential_option(easy.get(), CURLOPT_PROXY, options.proxy.c_str());
        if (!configured)
            return std::unexpected(configured.error());
    }
    if (!options.proxy_user_password.empty()) {
        configured = set_credential_option(easy.get(), CURLOPT_PROXYUSERPWD,
                                           options.proxy_user_password.c_str());
        if (!configured)
            return std::unexpected(configured.error());
    }
    if (!options.user_agent.empty()) {
        configured =
            set_credential_option(easy.get(), CURLOPT_USERAGENT, options.user_agent.c_str());
        if (!configured)
            return std::unexpected(configured.error());
    }
#if LIBCURL_VERSION_NUM >= 0x075500
    configured = set_credential_option(easy.get(), CURLOPT_PROTOCOLS_STR, "http,https");
#else
    configured =
        set_credential_option(easy.get(), CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
    if (!configured)
        return std::unexpected(configured.error());
    if (list) {
        configured = set_credential_option(easy.get(), CURLOPT_HTTPHEADER, list.get());
        if (!configured)
            return std::unexpected(configured.error());
    }

    if (body.size() > static_cast<std::size_t>(std::numeric_limits<long>::max())) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, "credential request body is too large"});
    }
    std::string stable_method;
    if (method == "POST") {
        configured =
            set_credential_options(easy.get(), CURLOPT_POST, 1L, CURLOPT_POSTFIELDS, body.data(),
                                   CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    } else if (method != "GET") {
        stable_method.assign(method);
        configured =
            set_credential_option(easy.get(), CURLOPT_CUSTOMREQUEST, stable_method.c_str());
        if (configured && !body.empty()) {
            configured =
                set_credential_options(easy.get(), CURLOPT_POSTFIELDS, body.data(),
                                       CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        }
    }
    if (!configured)
        return std::unexpected(configured.error());

    const CURLcode code = curl_easy_perform(easy.get());
    curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &response.status);
    if (code != CURLE_OK) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS,
                         std::string("credential endpoint: ") +
                             (error[0] == '\0' ? curl_easy_strerror(code) : error.data())});
    }
    return response;
}

std::expected<ProviderCredentials, RequestError>
oauth_token(std::string_view source, const std::string& url, const std::string& form,
            const std::vector<Header>& extra_headers, const HttpRequestOptions& options) {
    std::vector<Header> headers = extra_headers;
    headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    auto response = credential_request("POST", url, form, headers, 5, options);
    if (!response) {
        return std::unexpected(
            RequestError{response.error().status, concat(source, ": ", response.error().message)});
    }
    if (response->status < 200 || response->status >= 300) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, concat(source, " returned ", failed_response(*response))});
    }
    auto token = json_string(response->body, "access_token");
    if (!token || token->empty())
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, concat(source, " response has no access_token")});
    ProviderCredentials result;
    result.bearer_token = std::move(*token);
    result.expires_at = token_expiry(json_integer(response->body, "expires_in").value_or(3600));
    return result;
}

std::int64_t token_expiry(std::int64_t lifetime) {
    // The lifetime comes from the server, so a hostile value must neither
    // overflow nor expire the token before its first use.
    return static_cast<std::int64_t>(std::time(nullptr)) +
           std::clamp<std::int64_t>(lifetime, 60, 86400);
}

namespace {

std::tm utc_time(std::time_t now) {
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    return utc;
}

} // namespace

std::string date_utc(std::time_t now, const char* format) {
    const std::tm utc = utc_time(now);
    std::array<char, 64> result{};
    std::strftime(result.data(), result.size(), format, &utc);
    return result.data();
}

std::string rfc7231_date(std::time_t now) {
    // %a and %b follow LC_TIME. A host that called setlocale() would otherwise
    // sign a localised date, which the server rejects.
    static constexpr std::array<std::string_view, 7> days{"Sun", "Mon", "Tue", "Wed",
                                                          "Thu", "Fri", "Sat"};
    static constexpr std::array<std::string_view, 12> months{
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const std::tm utc = utc_time(now);
    std::array<char, 32> day{};
    std::array<char, 32> time{};
    std::strftime(day.data(), day.size(), "%d", &utc);
    std::strftime(time.data(), time.size(), "%Y %H:%M:%S", &utc);
    return concat(days[static_cast<std::size_t>(utc.tm_wday)], ", ", day.data(), " ",
                  months[static_cast<std::size_t>(utc.tm_mon)], " ", time.data(), " GMT");
}

std::optional<std::int64_t> iso8601_epoch(std::string_view text) {
    std::tm utc{};
    std::istringstream stream(std::string(text.substr(0, 19)));
    stream.imbue(std::locale::classic());
    stream >> std::get_time(&utc, "%Y-%m-%dT%H:%M:%S");
    if (stream.fail())
        return std::nullopt;
    return static_cast<std::int64_t>(os::timegm(utc));
}

IniFile parse_ini(std::string_view contents) {
    IniFile result;
    std::string section;
    std::istringstream lines{std::string(contents)};
    std::string line;
    while (std::getline(lines, line)) {
        line = trim(std::move(line));
        if (line.empty() || line.starts_with('#') || line.starts_with(';'))
            continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        const std::size_t separator = line.find_first_of("=:");
        if (separator == std::string::npos || section.empty())
            continue;
        result[section][lower(trim(line.substr(0, separator)))] = trim(line.substr(separator + 1));
    }
    return result;
}

std::expected<IniFile, RequestError> read_ini(const std::string& path, std::string_view purpose) {
    auto contents = read_text_file(path, purpose);
    if (!contents)
        return std::unexpected(contents.error());
    return parse_ini(*contents);
}

std::string range_header(std::uint64_t first, std::uint64_t length) {
    return concat("bytes=", first, "-", first + length - 1);
}

std::string suffix_range_header(std::uint64_t length) {
    return concat("bytes=-", length);
}

std::expected<ProviderCredentials, RequestError>
copy_callback_credentials(const std::shared_ptr<CredentialCallback>& callback,
                          karu_credentials_kind kind, std::string_view path) {
    karu_credentials raw{};
    const std::string stable_path(path);
    const karu_status status =
        callback->function(callback->user_data, kind, stable_path.c_str(), &raw);
    if (status != KARU_OK) {
        return std::unexpected(RequestError{
            status < 0 ? status : KARU_ERR_CREDENTIALS,
            concat(path, ": custom credential provider returned ", karu_status_string(status))});
    }
    const auto copy = [](const char* value) { return value == nullptr ? "" : value; };
    return ProviderCredentials{copy(raw.access_key_id),
                               copy(raw.secret_access_key),
                               copy(raw.session_token),
                               copy(raw.bearer_token),
                               copy(raw.sas_token),
                               copy(raw.account_name),
                               {},
                               copy(raw.cache_prefix),
                               raw.expires_at};
}

std::expected<void, RequestError> add_configured_headers(const ConfigSnapshot& config,
                                                         std::string_view path,
                                                         std::vector<Header>& headers,
                                                         bool protect_authentication) {
    for (const auto& [name, value] : headers) {
        if (name.empty() || name.find_first_of(":\r\n") != std::string::npos ||
            value.find_first_of("\r\n") != std::string::npos) {
            return std::unexpected(
                RequestError{KARU_ERR_CONFIG, "a generated HTTP header is invalid"});
        }
    }
    static_cast<void>(path);
    for (const ConfiguredHeader& configured : config.configured_headers()) {
        if (configured.malformed) {
            return std::unexpected(
                RequestError{KARU_ERR_CONFIG, "KARU_HTTP_HEADERS contains a malformed header"});
        }
        const std::string& normalized = configured.lowercase_name;
        const bool duplicate = std::ranges::any_of(
            headers, [&](const Header& current) { return lower(current.first) == normalized; });
        const bool protected_header =
            protect_authentication &&
            (normalized == "authorization" || normalized == "date" || normalized == "if-match" ||
             normalized.starts_with("x-amz-") || normalized.starts_with("x-goog-") ||
             normalized.starts_with("x-ms-"));
        if (normalized == "host" || normalized == "range" || duplicate || protected_header) {
            return std::unexpected(RequestError{
                KARU_ERR_CONFIG,
                "KARU_HTTP_HEADERS cannot override Karu-managed header '" + configured.name + "'"});
        }
        headers.emplace_back(configured.name, configured.value);
    }
    return {};
}

} // namespace karu::backends
