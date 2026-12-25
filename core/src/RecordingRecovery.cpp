#include "pluginrack/RecordingRecovery.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pluginrack {

namespace {

namespace fs = std::filesystem;

std::uint16_t rd16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t rd32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

void put16(std::vector<char>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFu));
    bytes.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void put32(std::vector<char>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFu));
    bytes.push_back(static_cast<char>((value >> 8) & 0xFFu));
    bytes.push_back(static_cast<char>((value >> 16) & 0xFFu));
    bytes.push_back(static_cast<char>((value >> 24) & 0xFFu));
}

void appendText(std::vector<char>& bytes, const char* text) {
    bytes.insert(bytes.end(), text, text + 4);
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool isCancelled(const std::atomic<bool>* cancel) {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

#ifdef _WIN32
unsigned long currentProcessId() {
    return static_cast<unsigned long>(::GetCurrentProcessId());
}
#else
unsigned long currentProcessId() {
    return static_cast<unsigned long>(::getpid());
}
#endif

// Opens a source read-only and denies writers for as long as it is held, so a
// live take cannot be copied and a recorder cannot open it mid-recovery.
class LockedFile {
public:
    LockedFile() = default;
    LockedFile(const LockedFile&) = delete;
    LockedFile& operator=(const LockedFile&) = delete;
    ~LockedFile() { close(); }

    bool open(const fs::path& file, std::string& error) {
        close();
#ifdef _WIN32
        const HANDLE handle = ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD code = ::GetLastError();
            error = (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION)
                        ? "source is in use"
                        : "cannot open file";
            return false;
        }
        LARGE_INTEGER size{};
        if (!::GetFileSizeEx(handle, &size) || size.QuadPart < 0) {
            ::CloseHandle(handle);
            error = "cannot read file size";
            return false;
        }
        handle_ = handle;
        size_ = static_cast<std::uint64_t>(size.QuadPart);
#else
        const int fd = ::open(file.c_str(), O_RDONLY);
        if (fd < 0) {
            error = "cannot open file";
            return false;
        }
        if (::flock(fd, LOCK_SH | LOCK_NB) != 0) {
            ::close(fd);
            error = "recording still in use";
            return false;
        }
        struct stat status {};
        if (::fstat(fd, &status) != 0 || status.st_size < 0) {
            ::close(fd);
            error = "cannot read file size";
            return false;
        }
        fd_ = fd;
        size_ = static_cast<std::uint64_t>(status.st_size);
#endif
        return true;
    }

    void close() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        size_ = 0;
    }

    std::uint64_t size() const noexcept { return size_; }

    bool readAt(std::uint64_t offset, void* data, std::size_t bytes, std::string& error) const {
        if (offset > size_ || bytes > size_ - offset) {
            error = "unexpected end of file";
            return false;
        }
        char* out = static_cast<char*>(data);
        std::uint64_t position = offset;
        std::size_t remaining = bytes;
        while (remaining > 0) {
#ifdef _WIN32
            LARGE_INTEGER seek{};
            seek.QuadPart = static_cast<LONGLONG>(position);
            if (!::SetFilePointerEx(handle_, seek, nullptr, FILE_BEGIN)) {
                error = "cannot read file";
                return false;
            }
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 20));
            DWORD got = 0;
            if (!::ReadFile(handle_, out, chunk, &got, nullptr) || got == 0) {
                error = "cannot read file";
                return false;
            }
#else
            const std::size_t chunk = std::min<std::size_t>(remaining, 1u << 20);
            const ssize_t got =
                ::pread(fd_, out, chunk, static_cast<off_t>(position));
            if (got <= 0) {
                if (got < 0 && errno == EINTR) continue;
                error = "cannot read file";
                return false;
            }
#endif
            const std::size_t done = static_cast<std::size_t>(got);
            out += done;
            position += done;
            remaining -= done;
        }
        return true;
    }

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    std::uint64_t size_ = 0;
};

// A temporary file created exclusively by this recovery. Only this exact file
// is ever removed on failure; a published destination is never deleted.
class OwnedTempFile {
public:
    OwnedTempFile() = default;
    OwnedTempFile(const OwnedTempFile&) = delete;
    OwnedTempFile& operator=(const OwnedTempFile&) = delete;
    ~OwnedTempFile() { cleanup(); }

    bool create(const fs::path& folder, const fs::path& source, std::string& error) {
        cleanup();
        base_ = source.filename().stem().stem();
        if (base_.empty()) base_ = fs::path("track");
        const auto pid = std::to_string(currentProcessId());
        for (int n = 1; n <= 9999; ++n) {
            fs::path name(".");
            name += base_;
            name += "_recover_";
            name += pid;
            name += "_";
            name += std::to_string(n);
            name += ".tmp";
            const fs::path candidate = folder / name;
#ifdef _WIN32
            const HANDLE handle =
                ::CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                const DWORD code = ::GetLastError();
                if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
                error = "cannot create recovery temp file";
                return false;
            }
            handle_ = handle;
#else
            const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
            if (fd < 0) {
                if (errno == EEXIST) continue;
                error = "cannot create recovery temp file";
                return false;
            }
            fd_ = fd;
#endif
            path_ = candidate;
            owned_ = true;
            return true;
        }
        error = "too many temporary files";
        return false;
    }

    bool writeAll(const void* data, std::size_t bytes, std::string& error) {
        const char* in = static_cast<const char*>(data);
        std::size_t remaining = bytes;
        while (remaining > 0) {
#ifdef _WIN32
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 20));
            DWORD wrote = 0;
            if (!::WriteFile(handle_, in, chunk, &wrote, nullptr) || wrote == 0) {
                error = "cannot write recovered WAV";
                return false;
            }
#else
            const ssize_t wrote = ::write(fd_, in, remaining);
            if (wrote <= 0) {
                if (wrote < 0 && errno == EINTR) continue;
                error = "cannot write recovered WAV";
                return false;
            }
#endif
            const std::size_t done = static_cast<std::size_t>(wrote);
            in += done;
            remaining -= done;
        }
        return true;
    }

    bool close(std::string& error) {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            const HANDLE handle = handle_;
            handle_ = INVALID_HANDLE_VALUE;
            if (!::CloseHandle(handle)) {
                error = "cannot close recovered WAV";
                return false;
            }
        }
#else
        if (fd_ >= 0) {
            const int fd = fd_;
            fd_ = -1;
            if (::close(fd) != 0) {
                error = "cannot close recovered WAV";
                return false;
            }
        }
#endif
        return true;
    }

    // Moves the temp to the first free "_recovered[_N].wav" name without
    // replacing any existing file. Leaves the temp owned on failure.
    bool publishWithoutReplace(fs::path& destination, std::string& error) {
        if (!owned_) {
            error = "missing recovery temp file";
            return false;
        }
        for (int n = 1; n <= 9999; ++n) {
            fs::path name = base_;
            name += "_recovered";
            if (n > 1) name += "_" + std::to_string(n);
            name += ".wav";
            const fs::path candidate = path_.parent_path() / name;
            fs::path part = candidate;
            part += ".part";
            std::error_code partEc;
            const bool partExists = fs::exists(part, partEc);
            if (partEc) {
                error = "cannot check destination";
                return false;
            }
            if (partExists) continue;
            std::error_code destEc;
            const bool destExists = fs::exists(candidate, destEc);
            if (destEc) {
                error = "cannot check destination";
                return false;
            }
            if (destExists) continue;
#ifdef _WIN32
            if (::MoveFileExW(path_.c_str(), candidate.c_str(), 0)) {
                owned_ = false;
                path_.clear();
                destination = candidate;
                return true;
            }
            const DWORD code = ::GetLastError();
            if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
            std::error_code raceEc;
            if (code == ERROR_ACCESS_DENIED && fs::exists(candidate, raceEc) && !raceEc) continue;
            error = "cannot publish recovered WAV";
            return false;
#else
            if (::link(path_.c_str(), candidate.c_str()) == 0) {
                ::unlink(path_.c_str());
                owned_ = false;
                path_.clear();
                destination = candidate;
                return true;
            }
            if (errno == EEXIST) continue;
            error = "cannot publish recovered WAV";
            return false;
#endif
        }
        error = "too many recovered copies";
        return false;
    }

private:
    void cleanup() {
        std::string ignored;
        close(ignored);
        if (owned_) {
            std::error_code ec;
            fs::remove(path_, ec);
            owned_ = false;
        }
    }

    fs::path path_;
    fs::path base_;
    bool owned_ = false;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

struct PartFormat {
    int channels = 0;
    int sampleRate = 0;
    int bitsPerSample = 0;
    bool isFloat = false;
    std::uint64_t frames = 0;
    std::uint64_t dataOffset = 0;
    std::uint64_t dataBytes = 0;
};

// Accepts only the exact layout StreamingWavWriter writes: fixed fmt, optional
// float fact chunk, then data; placeholder zero sizes or a finalized header.
bool parsePluginRackPart(const LockedFile& file, PartFormat& out, std::string& error) {
    const std::uint64_t fileSize = file.size();
    if (fileSize < 44) {
        error = "header too short";
        return false;
    }
    unsigned char head[12];
    if (!file.readAt(0, head, sizeof head, error)) return false;
    if (std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) {
        error = "not a RIFF/WAVE file";
        return false;
    }
    unsigned char fmtChunk[8];
    if (!file.readAt(12, fmtChunk, sizeof fmtChunk, error)) return false;
    if (std::memcmp(fmtChunk, "fmt ", 4) != 0 || rd32(fmtChunk + 4) != 16) {
        error = "not a PluginRack WAV layout";
        return false;
    }
    unsigned char f[16];
    if (!file.readAt(20, f, sizeof f, error)) return false;
    const std::uint16_t tag = rd16(f);
    const std::uint16_t channels = rd16(f + 2);
    const std::uint32_t rate = rd32(f + 4);
    const std::uint32_t byteRate = rd32(f + 8);
    const std::uint16_t blockAlign = rd16(f + 12);
    const std::uint16_t bits = rd16(f + 14);
    if (tag != 1 && tag != 3) {
        error = "not a PluginRack WAV format";
        return false;
    }
    if ((tag == 1 && bits != 24) || (tag == 3 && bits != 32)) {
        error = "not a PluginRack WAV format";
        return false;
    }
    if (channels < 1 || channels > 2 || rate == 0 || rate > 0x7FFFFFFFu) {
        error = "unsupported channels or sample rate";
        return false;
    }
    const bool isFloat = tag == 3;
    const std::uint64_t frameBytes = static_cast<std::uint64_t>(channels) * (bits / 8u);
    const std::uint64_t expectedByteRate = static_cast<std::uint64_t>(rate) * frameBytes;
    if (static_cast<std::uint64_t>(blockAlign) != frameBytes ||
        expectedByteRate > 0xFFFFFFFFull || static_cast<std::uint64_t>(byteRate) != expectedByteRate) {
        error = "inconsistent fmt sizes";
        return false;
    }

    std::uint32_t factFrames = 0;
    std::uint64_t dataHeader = 36;
    if (isFloat) {
        if (fileSize < 56) {
            error = "header too short";
            return false;
        }
        unsigned char fact[8];
        if (!file.readAt(36, fact, sizeof fact, error)) return false;
        if (std::memcmp(fact, "fact", 4) != 0 || rd32(fact + 4) != 4) {
            error = "not a PluginRack WAV layout";
            return false;
        }
        unsigned char frames[4];
        if (!file.readAt(44, frames, sizeof frames, error)) return false;
        factFrames = rd32(frames);
        dataHeader = 48;
    }
    if (fileSize < dataHeader + 8) {
        error = "header too short";
        return false;
    }
    unsigned char dataChunk[8];
    if (!file.readAt(dataHeader, dataChunk, sizeof dataChunk, error)) return false;
    if (std::memcmp(dataChunk, "data", 4) != 0) {
        error = "not a PluginRack WAV layout";
        return false;
    }
    const std::uint64_t headerSize = dataHeader + 8;
    const std::uint32_t dataSize = rd32(dataChunk + 4);
    const std::uint32_t riffSize = rd32(head + 4);
    const std::uint64_t placeholderRiff = headerSize - 8;

    if (dataSize == 0) {
        if (riffSize != placeholderRiff) {
            error = "invalid RIFF size";
            return false;
        }
        if (isFloat && factFrames != 0) {
            error = "invalid fact chunk";
            return false;
        }
        const std::uint64_t present = fileSize - headerSize;
        out.frames = present / frameBytes;
        out.dataOffset = headerSize;
        out.dataBytes = out.frames * frameBytes;
    } else {
        if (dataSize % frameBytes != 0) {
            error = "incomplete data size";
            return false;
        }
        const std::uint64_t expectedFile = headerSize + dataSize + (dataSize & 1u);
        if (fileSize != expectedFile) {
            error = "invalid data size";
            return false;
        }
        if (static_cast<std::uint64_t>(riffSize) != fileSize - 8 ||
            fileSize - 8 > 0xFFFFFFFFull) {
            error = "invalid RIFF size";
            return false;
        }
        const std::uint64_t frames = dataSize / frameBytes;
        if (isFloat && factFrames != frames) {
            error = "invalid fact chunk";
            return false;
        }
        out.frames = frames;
        out.dataOffset = headerSize;
        out.dataBytes = dataSize;
    }
    out.channels = channels;
    out.sampleRate = static_cast<int>(rate);
    out.bitsPerSample = bits;
    out.isFloat = isFloat;
    return true;
}

bool buildHeader(const PartFormat& format, std::vector<char>& header, std::string& error) {
    const std::uint64_t pad = format.dataBytes & 1u;
    const std::uint64_t riffSize =
        (format.isFloat ? 48u : 36u) + format.dataBytes + pad;
    if (format.dataBytes > 0xFFFFFFFFull || riffSize > 0xFFFFFFFFull) {
        error = "recovered WAV would exceed the RIFF limit";
        return false;
    }
    const std::uint32_t sampleBytes = static_cast<std::uint32_t>(format.bitsPerSample / 8);
    const std::uint32_t blockAlign =
        static_cast<std::uint32_t>(format.channels) * sampleBytes;
    header.clear();
    header.reserve(format.isFloat ? 56u : 44u);
    appendText(header, "RIFF");
    put32(header, static_cast<std::uint32_t>(riffSize));
    appendText(header, "WAVE");
    appendText(header, "fmt ");
    put32(header, 16);
    put16(header, static_cast<std::uint16_t>(format.isFloat ? 3 : 1));
    put16(header, static_cast<std::uint16_t>(format.channels));
    put32(header, static_cast<std::uint32_t>(format.sampleRate));
    put32(header, static_cast<std::uint32_t>(
                       static_cast<std::uint64_t>(format.sampleRate) * blockAlign));
    put16(header, static_cast<std::uint16_t>(blockAlign));
    put16(header, static_cast<std::uint16_t>(format.bitsPerSample));
    if (format.isFloat) {
        appendText(header, "fact");
        put32(header, 4);
        put32(header, static_cast<std::uint32_t>(format.frames));
    }
    appendText(header, "data");
    put32(header, static_cast<std::uint32_t>(format.dataBytes));
    return true;
}

RecoveredPart recoverOne(const fs::path& source, const std::atomic<bool>* cancel) {
    RecoveredPart result;
    result.source = source;
    if (isCancelled(cancel)) {
        result.error = "cancelled";
        return result;
    }
    std::string error;
    LockedFile input;
    if (!input.open(source, error)) {
        result.error = error;
        return result;
    }
    PartFormat format;
    if (!parsePluginRackPart(input, format, error)) {
        result.error = error;
        return result;
    }
    if (format.frames == 0) {
        result.error = "no complete frames";
        return result;
    }

    OwnedTempFile temp;
    if (!temp.create(source.parent_path(), source, error)) {
        result.error = error;
        return result;
    }
    std::vector<char> header;
    if (!buildHeader(format, header, error) ||
        !temp.writeAll(header.data(), header.size(), error)) {
        result.error = error;
        return result;
    }
    std::vector<char> buffer(64u * 1024u);
    std::uint64_t remaining = format.dataBytes;
    std::uint64_t offset = format.dataOffset;
    while (remaining > 0) {
        if (isCancelled(cancel)) {
            result.error = "cancelled";
            return result;
        }
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        if (!input.readAt(offset, buffer.data(), chunk, error) ||
            !temp.writeAll(buffer.data(), chunk, error)) {
            result.error = error;
            return result;
        }
        offset += chunk;
        remaining -= chunk;
    }
    if ((format.dataBytes & 1u) != 0) {
        const char pad = 0;
        if (!temp.writeAll(&pad, 1, error)) {
            result.error = error;
            return result;
        }
    }
    if (!temp.close(error)) {
        result.error = error;
        return result;
    }
    fs::path output;
    if (!temp.publishWithoutReplace(output, error)) {
        result.error = error;
        return result;
    }
    result.output = output;
    result.frames = format.frames;
    result.recovered = true;
    return result;
}

} // namespace

std::vector<RecoveredPart> recoverInterruptedParts(const fs::path& baseFolder,
                                                   const fs::path& activeTakeFolder,
                                                   const std::atomic<bool>* cancel) {
    std::vector<RecoveredPart> results;
    std::error_code ec;
    if (baseFolder.empty() || !fs::is_directory(baseFolder, ec)) return results;

    std::vector<fs::path> candidates;
    for (fs::directory_iterator it(baseFolder, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (isCancelled(cancel)) break;
        std::error_code dirEc;
        const auto dirStatus = it->symlink_status(dirEc);
        if (dirEc || !fs::is_directory(dirStatus)) continue;
        const fs::path folder = it->path();
        if (!activeTakeFolder.empty()) {
            std::error_code eqEc;
            const bool same = fs::equivalent(folder, activeTakeFolder, eqEc);
            if (!eqEc && same) continue;
        }
        std::error_code innerEc;
        for (fs::directory_iterator f(folder, fs::directory_options::skip_permission_denied,
                                      innerEc),
             fend;
             !innerEc && f != fend; f.increment(innerEc)) {
            if (isCancelled(cancel)) break;
            std::error_code fileEc;
            const auto fileStatus = f->symlink_status(fileEc);
            if (fileEc || !fs::is_regular_file(fileStatus)) continue;
            const std::string name = utf8String(f->path().filename());
            if (!endsWith(lowerAscii(name), ".wav.part")) continue;
            candidates.push_back(f->path());
        }
        if (isCancelled(cancel)) break;
    }

    std::sort(candidates.begin(), candidates.end(), [](const fs::path& a, const fs::path& b) {
        return utf8String(a) < utf8String(b);
    });
    for (const auto& source : candidates) {
        if (isCancelled(cancel)) break;
        try {
            const fs::path folder = source.parent_path();
            const bool verified = verifyTakeFolder(folder);
            results.push_back(recoverOne(source, cancel));
            // An unlisted copy would make a take PluginRack recorded look foreign,
            // which locks its rename and delete.
            if (verified && results.back().recovered)
                registerTakeFileName(folder, utf8String(results.back().output.filename()));
        } catch (const std::exception&) {
            RecoveredPart failed;
            failed.source = source;
            failed.error = "recovery failed";
            results.push_back(std::move(failed));
        }
    }
    return results;
}

} // namespace pluginrack
