#include "http_response.hpp"

#include "../text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>

namespace karu::transport {
namespace detail {

constexpr std::size_t kErrorSummaryLimit = 200;
constexpr int kMaximumRetryAfterSeconds = 60;

std::string_view coding(std::string_view value) noexcept {
    return value.empty() ? std::string_view("identity") : value;
}

bool same_coding(std::string_view left, std::string_view right) noexcept {
    return ascii_iequal(coding(left), coding(right));
}

std::string summarize(std::string_view body) {
    std::string result;
    result.reserve(std::min(body.size(), kErrorSummaryLimit));
    bool pending_space = false;
    for (const char character : body) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte <= ' ') {
            pending_space = true;
            continue;
        }
        // Stop before a UTF-8 sequence that would not fit whole.
        const std::size_t sequence = byte >= 0xf0 ? 4 : byte >= 0xe0 ? 3 : byte >= 0xc0 ? 2 : 1;
        const std::size_t space = pending_space && !result.empty() ? 1 : 0;
        if (result.size() + space + sequence > kErrorSummaryLimit)
            break;
        if (space != 0)
            result.push_back(' ');
        pending_space = false;
        result.push_back(character);
    }
    return result;
}

karu_status status_for_http(long status) noexcept {
    if (status == 401 || status == 403)
        return KARU_ERR_AUTH;
    if (status == 404)
        return KARU_ERR_NOT_FOUND;
    if (status == 412)
        return KARU_ERR_PRECONDITION;
    if (status == 416)
        return KARU_ERR_RANGE;
    return KARU_ERR_HTTP;
}

bool transient(CURLcode code, long status) noexcept {
    switch (code) {
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_COULDNT_CONNECT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
        return true;
    default:
        // 501 and 505 refuse the request itself, and a retry sends the same one.
        return status == 408 || status == 425 || status == 429 ||
               (status >= 500 && status < 600 && status != 501 && status != 505);
    }
}

std::string s3_region(std::string_view body) {
    constexpr std::string_view open = "<Region>";
    constexpr std::string_view close = "</Region>";
    const std::size_t first = body.find(open);
    if (first == std::string_view::npos)
        return {};
    const std::size_t begin = first + open.size();
    const std::size_t end = body.find(close, begin);
    return end == std::string_view::npos ? std::string{}
                                         : std::string(body.substr(begin, end - begin));
}

namespace {

bool parse_u64(std::string_view text, std::uint64_t& value) noexcept {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

} // namespace

bool parse_content_range(std::string_view value, std::uint64_t& first, std::uint64_t& last,
                         std::uint64_t& total, bool& have_total) noexcept {
    constexpr std::string_view prefix = "bytes ";
    if (!value.starts_with(prefix))
        return false;
    value.remove_prefix(prefix.size());
    const auto dash = value.find('-');
    const auto slash = value.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash == 0 ||
        dash > slash) {
        return false;
    }
    if (!parse_u64(value.substr(0, dash), first) ||
        !parse_u64(value.substr(dash + 1, slash - dash - 1), last) || last < first) {
        return false;
    }
    const std::string_view total_text = value.substr(slash + 1);
    have_total = total_text != "*";
    if (have_total && (!parse_u64(total_text, total) || total == 0 || last >= total))
        return false;
    return !total_text.empty();
}

bool parse_unsatisfied_content_range(std::string_view value, std::uint64_t& total) noexcept {
    constexpr std::string_view prefix = "bytes */";
    return value.starts_with(prefix) && parse_u64(value.substr(prefix.size()), total);
}

bool is_strong_etag(std::string_view value) noexcept {
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        return false;
    value.remove_prefix(1);
    value.remove_suffix(1);
    return std::ranges::all_of(value,
                               [](unsigned char c) { return c >= 0x21 && c != '"' && c != 0x7f; });
}

bool credentials_expired(Backend backend, long status, std::string_view body) noexcept {
    if (status == 401 &&
        (backend == Backend::Gcs || backend == Backend::Azure || backend == Backend::Source)) {
        return true;
    }
    if (status != 403 || (backend != Backend::S3 && backend != Backend::Source))
        return false;
    return body.find("<Code>ExpiredToken</Code>") != std::string_view::npos ||
           body.find("<Code>InvalidToken</Code>") != std::string_view::npos ||
           body.find("<Code>RequestExpired</Code>") != std::string_view::npos;
}

bool credentials_expired(const Transfer& transfer) noexcept {
    return credentials_expired(transfer.locator->resolved.backend, transfer.exchange->http_status,
                               std::string_view(transfer.exchange->http_buffers->error_body.data(),
                                                transfer.exchange->error_body_size));
}

int retry_after_seconds(std::string_view value, std::time_t now) noexcept {
    std::int64_t seconds = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) {
        if (seconds <= 0)
            return 0;
        return static_cast<int>(std::min<std::int64_t>(seconds, std::numeric_limits<int>::max()));
    }

    std::array<char, 128> copy{};
    if (value.size() >= copy.size())
        return 0;
    std::memcpy(copy.data(), value.data(), value.size());
    const std::time_t when = curl_getdate(copy.data(), nullptr);
    if (when == static_cast<std::time_t>(-1) || when <= now)
        return 0;
    const auto delay = static_cast<std::int64_t>(when - now);
    return static_cast<int>(std::min<std::int64_t>(delay, std::numeric_limits<int>::max()));
}

std::chrono::milliseconds retry_delay(int attempt, int retry_after, std::mt19937& random) {
    const int requested = std::clamp(retry_after, 0, kMaximumRetryAfterSeconds);
    if (requested > 0) {
        std::uniform_int_distribution<int> jitter(0, 1000);
        return std::chrono::seconds(requested) + std::chrono::milliseconds(jitter(random));
    }
    const int base = 100 << std::clamp(attempt, 0, 6);
    std::uniform_int_distribution<int> jitter(0, base);
    return std::chrono::milliseconds(base + jitter(random));
}

bool transformed(const EncodingHeaders& encoding) noexcept {
    return encoding.transformation_warning ||
           (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored));
}

std::string transformation_detail(std::string_view url, const EncodingHeaders& encoding) {
    if (!encoding.stored.empty() && encoding.content.empty()) {
        return concat(url, ": the server decoded an object stored with Content-Encoding ",
                      encoding.stored,
                      " (GCS decompressive transcoding), so the body is not the stored bytes; "
                      "read it through gs:// or send 'Accept-Encoding: ",
                      encoding.stored, "' with KARU_HTTP_HEADERS");
    }
    if (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored)) {
        return concat(url, ": the server sent Content-Encoding ", encoding.content,
                      " for an object stored as ", coding(encoding.stored),
                      ", so the body is not the stored bytes");
    }
    return concat(url, ": the response carries Warning 214 (transformation applied), so the "
                       "body is not the stored bytes");
}

std::uint64_t announced_length(const Transfer& transfer) noexcept {
    return transfer.exchange->content_range_end - transfer.exchange->content_range_start + 1;
}

// A 206 body that ended cleanly before its Content-Range did. It is retried
// like a connection cut short (CURLE_PARTIAL_FILE).
bool short_partial_body(const Transfer& transfer, CURLcode code) noexcept {
    return code == CURLE_OK && transfer.exchange->http_status == 206 &&
           transfer.exchange->content_range_matches &&
           transfer.received - transfer.exchange->resumed < announced_length(transfer);
}

} // namespace detail

bool succeeded(const Transfer& transfer, CURLcode code) noexcept {
    const bool transport_ok = code == CURLE_OK || transfer.exchange->satisfied;
    // Only 200 and 206 carry the object's bytes at known offsets.
    if (!transport_ok ||
        (transfer.exchange->http_status != 200 && transfer.exchange->http_status != 206))
        return false;
    if (detail::transformed(transfer.exchange->encoding))
        return false;
    if (transfer.exchange->http_status == 200)
        return true;
    if (!transfer.exchange->content_range_matches) {
        return false;
    }
    return transfer.received - transfer.exchange->resumed == detail::announced_length(transfer);
}

bool retryable(const Transfer& transfer, CURLcode code) noexcept {
    if (detail::transient(code, transfer.exchange->http_status) ||
        detail::short_partial_body(transfer, code))
        return true;
    // Karu may restart on a new version, but must honor a caller's if_match.
    if (transfer.if_match.empty() &&
        (transfer.exchange->version_changed ||
         (transfer.exchange->http_status == 412 && !transfer.exchange->resume_etag.empty()))) {
        return true;
    }
    const std::string_view body(transfer.exchange->http_buffers->error_body.data(),
                                transfer.exchange->error_body_size);
    return transfer.exchange->http_status == 400 &&
           body.find("RequestTimeout") != std::string_view::npos;
}

bool unreachable(CURLcode code) noexcept {
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT;
}

Failure failure(const Transfer& transfer, CURLcode code) {
    const std::string url = redact_url(transfer.url());
    if (transfer.exchange->redirect_blocked) {
        return {KARU_ERR_HTTP,
                concat(url, ": cross-origin redirect blocked because KARU_HTTP_HEADERS is set")};
    }
    if (transfer.exchange->http_status >= 200 && transfer.exchange->http_status < 300 &&
        detail::transformed(transfer.exchange->encoding)) {
        return {KARU_ERR_HTTP, detail::transformation_detail(url, transfer.exchange->encoding)};
    }
    if (transfer.exchange->http_status >= 200 && transfer.exchange->http_status < 300 &&
        transfer.exchange->http_status != 200 && transfer.exchange->http_status != 206) {
        return {KARU_ERR_HTTP, concat(url, ": unexpected HTTP ", transfer.exchange->http_status,
                                      " response to a range request")};
    }
    if (transfer.exchange->version_changed && !transfer.if_match.empty()) {
        return {KARU_ERR_PRECONDITION, concat(url, ": the server ignored If-Match and sent ETag ",
                                              transfer.exchange->response_etag,
                                              ", so the object no longer matches if_match")};
    }
    if (transfer.exchange->version_changed ||
        (transfer.exchange->http_status == 412 && transfer.if_match.empty() &&
         !transfer.exchange->resume_etag.empty())) {
        return {KARU_ERR_HTTP,
                concat(url, ": the object changed while an interrupted read was being resumed")};
    }
    if (transfer.exchange->range_fallback_rejected) {
        return {KARU_ERR_HTTP,
                concat(url, ": server ignored Range; refusing to discard ", transfer.offset,
                       " bytes (limit ", transfer.exchange->range_fallback_limit, ")")};
    }
    if (transfer.exchange->http_status == 206 && !transfer.exchange->content_range_matches) {
        const std::uint64_t requested_first = transfer.offset + transfer.exchange->resumed;
        const std::uint64_t requested_end = transfer.offset + transfer.length - 1;
        if (!transfer.exchange->content_range_seen) {
            return {KARU_ERR_HTTP, concat(url, ": missing Content-Range for requested [",
                                          requested_first, ", ", requested_end, "]")};
        }
        if (!transfer.exchange->content_range_valid) {
            return {KARU_ERR_HTTP, concat(url, ": malformed Content-Range for requested [",
                                          requested_first, ", ", requested_end, "]")};
        }
        return {KARU_ERR_HTTP,
                concat(url, ": Content-Range [", transfer.exchange->content_range_start, ", ",
                       transfer.exchange->content_range_end, "] does not satisfy requested [",
                       requested_first, ", ", requested_end, "]")};
    }
    if (transfer.exchange->http_status == 206 &&
        (code == CURLE_OK || transfer.exchange->satisfied)) {
        const std::uint64_t got = transfer.received - transfer.exchange->resumed;
        const std::uint64_t announced = detail::announced_length(transfer);
        if (got < announced) {
            return {KARU_ERR_NETWORK,
                    concat(url, ": body has ", got, " bytes, Content-Range announced ", announced)};
        }
        if (got > announced) {
            return {KARU_ERR_HTTP, concat(url, ": body exceeds the ", announced,
                                          " bytes announced by Content-Range")};
        }
    }
    if (code != CURLE_OK && transfer.exchange->http_status >= 300 &&
        transfer.exchange->http_status < 400 && transfer.exchange->http->follow_redirects) {
        const char* message = transfer.exchange->http_buffers->error[0] != '\0'
                                  ? transfer.exchange->http_buffers->error.data()
                                  : curl_easy_strerror(code);
        return {KARU_ERR_NETWORK, concat(url, ": ", message)};
    }
    if (transfer.exchange->http_status >= 300) {
        std::string message = concat(url, ": HTTP ", transfer.exchange->http_status);
        const std::string body =
            detail::summarize(std::string_view(transfer.exchange->http_buffers->error_body.data(),
                                               transfer.exchange->error_body_size));
        if (!body.empty())
            message += ": " + body;
        return {detail::status_for_http(transfer.exchange->http_status), std::move(message)};
    }
    const char* message = transfer.exchange->http_buffers->error[0] != '\0'
                              ? transfer.exchange->http_buffers->error.data()
                              : curl_easy_strerror(code);
    return {KARU_ERR_NETWORK, concat(url, ": ", message)};
}

} // namespace karu::transport
