#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace pluginrack {

// Paths travel through the core as UTF-8 std::strings. On Windows a plain
// std::string is read with the ANSI code page, which garbles or rejects
// non-ASCII folder and strip names, so every conversion goes through these.
inline std::filesystem::path utf8Path(std::string_view text) {
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

inline std::string utf8String(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

} // namespace pluginrack
