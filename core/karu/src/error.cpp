#include "error.hpp"

#include <cstring>
#include <initializer_list>

namespace karu {
namespace {
constexpr std::size_t MESSAGE_MAX = 512;
thread_local char g_message[MESSAGE_MAX] = {'\0'};

// Bindings decode the text strictly, so a cut must not split a UTF-8 sequence.
std::size_t fitting(std::string_view text, std::size_t room) noexcept {
    if (text.size() <= room)
        return text.size();
    while (room > 0 && (static_cast<unsigned char>(text[room]) & 0xC0) == 0x80)
        --room;
    return room;
}
} // namespace

void set_error(std::string_view message) noexcept {
    const std::size_t n = fitting(message, MESSAGE_MAX - 1);
    std::memcpy(g_message, message.data(), n);
    g_message[n] = '\0';
}

void set_error(std::string_view context, std::string_view message) noexcept {
    std::size_t length = 0;
    for (const std::string_view part : {context, std::string_view(": "), message}) {
        const std::size_t n = fitting(part, MESSAGE_MAX - 1 - length);
        std::memcpy(g_message + length, part.data(), n);
        length += n;
    }
    g_message[length] = '\0';
}

void clear_error() noexcept {
    g_message[0] = '\0';
}

const char* last_error() noexcept {
    return g_message;
}

} // namespace karu
