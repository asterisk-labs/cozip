#ifndef KARU_TEXT_HPP
#define KARU_TEXT_HPP

#include <algorithm>
#include <concepts>
#include <string>
#include <string_view>
#include <utility>

namespace karu {

inline void append_text(std::string& output, std::string_view value) {
    output.append(value);
}

template <std::integral Integer> void append_text(std::string& output, Integer value) {
    output.append(std::to_string(value));
}

// Protocol tokens, option names and header values are ASCII. <cctype> follows the
// host locale, so tr_TR folds 'i' to a non-ASCII byte and UTF-8 locales treat 0xA0
// as space.
[[nodiscard]] constexpr bool ascii_space(char c) noexcept {
    return c == ' ' || (c >= '\t' && c <= '\r');
}
[[nodiscard]] constexpr bool ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}
[[nodiscard]] constexpr bool ascii_alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
[[nodiscard]] constexpr bool ascii_xdigit(char c) noexcept {
    return ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
[[nodiscard]] constexpr bool ascii_alnum(char c) noexcept {
    return ascii_alpha(c) || ascii_digit(c);
}
[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}
[[nodiscard]] constexpr char ascii_upper(char c) noexcept {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

[[nodiscard]] inline std::string ascii_lower(std::string_view text) {
    std::string result(text);
    for (char& c : result)
        c = ascii_lower(c);
    return result;
}

[[nodiscard]] inline std::string ascii_upper(std::string_view text) {
    std::string result(text);
    for (char& c : result)
        c = ascii_upper(c);
    return result;
}

[[nodiscard]] constexpr bool ascii_iequal(std::string_view left, std::string_view right) noexcept {
    return std::ranges::equal(left, right,
                              [](char a, char b) { return ascii_lower(a) == ascii_lower(b); });
}

[[nodiscard]] constexpr std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && ascii_space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && ascii_space(text.back()))
        text.remove_suffix(1);
    return text;
}

template <class... Parts> [[nodiscard]] std::string concat(Parts&&... parts) {
    std::string output;
    (append_text(output, std::forward<Parts>(parts)), ...);
    return output;
}

[[nodiscard]] inline std::string redact_url(std::string_view url) {
    std::string result(url);
    const std::size_t scheme = result.find("://");
    if (scheme != std::string::npos) {
        const std::size_t authority = scheme + 3;
        const std::size_t authority_end = result.find_first_of("/?#", authority);
        const std::size_t at = result.find('@', authority);
        if (at != std::string::npos && (authority_end == std::string::npos || at < authority_end)) {
            result.replace(authority, at - authority, "<redacted>");
        }
    }
    const std::size_t query = result.find('?');
    const std::size_t fragment = result.find('#');
    const std::size_t secret = std::min(query, fragment);
    if (secret != std::string::npos) {
        const bool had_query = query == secret;
        result.resize(secret);
        result += had_query ? "?<redacted>" : "#<redacted>";
    }
    return result;
}

// Redacts every URL in free text, such as a helper's stderr or a server's error
// description, before it is quoted in a message.
[[nodiscard]] inline std::string redact_urls(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    while (!text.empty()) {
        const std::size_t space = text.find_first_of(" \t\r\n\"'<>");
        const std::string_view word = text.substr(0, space);
        result += word.contains("://") ? redact_url(word) : std::string(word);
        if (space == std::string_view::npos)
            break;
        result += text[space];
        text.remove_prefix(space + 1);
    }
    return result;
}

} // namespace karu

#endif
