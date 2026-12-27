// Maps the wide-character kernel object names used by the plugin-host IPC
// (NamedSection / NamedEvent) to names that POSIX shm_open and sem_open accept.
//
// Windows names may contain backslashes and are case-insensitive; POSIX names
// must start with one '/' and contain no other, and are limited to NAME_MAX
// (sem_open adds a "sem." prefix on Linux). Characters outside [A-Za-z0-9._-]
// become '_', and a name that would run past kMaxLength is replaced by a hash,
// so two long names that share a prefix still map to different objects.
#pragma once

#ifndef _WIN32

#include <cstdint>
#include <string>

namespace pluginHostIpc {

inline std::string posixIpcName(const wchar_t* name, const char* kind) {
    constexpr std::size_t kMaxLength = 200;
    std::string clean;
    std::uint64_t hash = 1469598103934665603ull; // FNV-1a
    for (const wchar_t* c = name; c != nullptr && *c != L'\0'; ++c) {
        const auto code = static_cast<std::uint32_t>(*c);
        hash = (hash ^ code) * 1099511628211ull;
        const bool plain = (code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z')
                           || (code >= '0' && code <= '9') || code == '.' || code == '-'
                           || code == '_';
        clean.push_back(plain ? static_cast<char>(code) : '_');
    }
    std::string out = std::string("/pr-") + kind + "-" + clean;
    if (out.size() > kMaxLength) {
        char tail[17];
        std::snprintf(tail, sizeof(tail), "%016llx", static_cast<unsigned long long>(hash));
        out.resize(kMaxLength - 17);
        out += "-";
        out += tail;
    }
    return out;
}

} // namespace pluginHostIpc

#endif // !_WIN32
