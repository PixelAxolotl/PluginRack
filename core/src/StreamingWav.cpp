#include "pluginrack/StreamingWav.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <system_error>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <Windows.h>
 #include <fcntl.h>
 #include <io.h>
 #include <share.h>
 #include <sys/stat.h>
#else
 #include <fcntl.h>
 #include <sys/file.h>
 #include <unistd.h>
#endif

namespace pluginrack {

namespace {

void put16(char* p, std::uint16_t v) {
    p[0] = static_cast<char>(v & 0xFFu);
    p[1] = static_cast<char>((v >> 8) & 0xFFu);
}

void put32(char* p, std::uint32_t v) {
    p[0] = static_cast<char>(v & 0xFFu);
    p[1] = static_cast<char>((v >> 8) & 0xFFu);
    p[2] = static_cast<char>((v >> 16) & 0xFFu);
    p[3] = static_cast<char>((v >> 24) & 0xFFu);
}

} // namespace

StreamingWavWriter::~StreamingWavWriter() {
    if (open_) {
        finalize();
    }
}

bool StreamingWavWriter::fail(const char* message) {
    error_ = message;
    return false;
}

bool StreamingWavWriter::writeHeader(std::uint64_t dataBytes) {
    const bool isFloat = format_ == WavSampleFormat::Float32;
    const int sampleBytes = bytesPerSample(format_);
    const auto channels = static_cast<std::uint32_t>(channels_);
    const auto d32 = static_cast<std::uint32_t>(dataBytes);
    const std::uint32_t factBytes = isFloat ? 12u : 0u;
    char h[58] = {};
    std::memcpy(h, "RIFF", 4);
    put32(h + 4, 4u + 24u + factBytes + 8u + d32 + (d32 & 1u));
    std::memcpy(h + 8, "WAVE", 4);
    std::memcpy(h + 12, "fmt ", 4);
    put32(h + 16, 16);
    put16(h + 20, isFloat ? 3 : 1);
    put16(h + 22, static_cast<std::uint16_t>(channels));
    put32(h + 24, static_cast<std::uint32_t>(rate_));
    put32(h + 28, static_cast<std::uint32_t>(rate_) * channels *
                      static_cast<std::uint32_t>(sampleBytes));
    put16(h + 32, static_cast<std::uint16_t>(channels * static_cast<std::uint32_t>(sampleBytes)));
    put16(h + 34, static_cast<std::uint16_t>(sampleBytes * 8));
    std::size_t pos = 36;
    if (isFloat) {
        std::memcpy(h + pos, "fact", 4);
        put32(h + pos + 4, 4);
        put32(h + pos + 8, static_cast<std::uint32_t>(frames_));
        pos += 12;
    }
    std::memcpy(h + pos, "data", 4);
    put32(h + pos + 4, d32);
    pos += 8;
    return std::fwrite(h, 1, pos, out_) == pos;
}

bool StreamingWavWriter::open(const std::string& path, int numChannels, int sampleRate,
                              WavSampleFormat format, std::uint64_t maxDataBytes) {
    error_.clear();
    if (open_ || numChannels <= 0 || numChannels > 64 || sampleRate <= 0) {
        return fail("invalid writer settings");
    }
    path_ = path;
    tempPath_ = path + ".part";
    channels_ = numChannels;
    rate_ = sampleRate;
    format_ = format;
    frames_ = 0;
    maxDataBytes_ = std::min(maxDataBytes, kDefaultMaxDataBytes);
    const auto tempFs = utf8Path(tempPath_);
    const auto destFs = utf8Path(path_);
    std::error_code ec;
    if (std::filesystem::exists(destFs, ec)) {
        return fail("destination file already exists");
    }
    if (ec) {
        return fail("cannot check destination path");
    }
#ifdef _WIN32
    const std::wstring wide = tempFs.wstring();
    int fd = -1;
    const errno_t err = _wsopen_s(&fd, wide.c_str(),
                                  _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                                  _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (err != 0 || fd < 0) {
        return fail(err == EEXIST ? "temporary file already exists" : "cannot create file");
    }
    out_ = _fdopen(fd, "wb");
    if (out_ == nullptr) {
        _close(fd);
        return fail("cannot create file");
    }
#else
    const int fd = ::open(tempFs.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        return fail(errno == EEXIST ? "temporary file already exists" : "cannot create file");
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return fail("cannot lock temporary recording");
    }
    out_ = ::fdopen(fd, "wb");
    if (out_ == nullptr) {
        ::close(fd);
        return fail("cannot create file");
    }
#endif
    open_ = true;
    if (!writeHeader(0)) {
        std::fclose(out_);
        out_ = nullptr;
        open_ = false;
        return fail("cannot write header");
    }
    return true;
}

bool StreamingWavWriter::append(std::span<const float> interleaved) {
    if (!open_) {
        return fail("writer is not open");
    }
    if (interleaved.size() % static_cast<std::size_t>(channels_) != 0) {
        return fail("sample count does not match channels");
    }
    const auto sampleBytes = static_cast<std::size_t>(bytesPerSample(format_));
    const std::uint64_t add = interleaved.size() * sampleBytes;
    const std::uint64_t have = frames_ * static_cast<std::uint64_t>(channels_) * sampleBytes;
    if (add > maxDataBytes_ || have > maxDataBytes_ - add) {
        return fail("would exceed the WAV size limit");
    }
    bytes_.resize(interleaved.size() * sampleBytes);
    char* p = bytes_.data();
    for (const float s : interleaved) {
        const float v = std::isfinite(s) ? s : 0.0f;
        if (format_ == WavSampleFormat::Float32) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &v, 4);
            put32(p, bits);
            p += 4;
        } else {
            const float c = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
            const auto pcm = static_cast<std::int32_t>(std::lrintf(c * 8388607.0f));
            const auto u = static_cast<std::uint32_t>(pcm);
            p[0] = static_cast<char>(u & 0xFFu);
            p[1] = static_cast<char>((u >> 8) & 0xFFu);
            p[2] = static_cast<char>((u >> 16) & 0xFFu);
            p += 3;
        }
    }
    if (std::fwrite(bytes_.data(), 1, bytes_.size(), out_) != bytes_.size()) {
        return fail("write failed");
    }
    frames_ += interleaved.size() / static_cast<std::size_t>(channels_);
    error_.clear();
    return true;
}

bool StreamingWavWriter::finalize() {
    if (!open_) {
        return fail("writer is not open");
    }
    open_ = false;
    const auto dataBytes = frames_ * static_cast<std::uint64_t>(channels_) *
                           static_cast<std::uint64_t>(bytesPerSample(format_));
    bool ok = true;
    if ((dataBytes & 1u) != 0 && std::fputc('\0', out_) == EOF) ok = false; // RIFF word alignment
    if (ok && std::fflush(out_) != 0) ok = false;
    if (ok && std::fseek(out_, 0, SEEK_SET) != 0) ok = false;
    if (ok && !writeHeader(dataBytes)) ok = false;
    if (ok && std::fflush(out_) != 0) ok = false;
    if (std::fclose(out_) != 0) ok = false;
    out_ = nullptr;
    if (!ok) {
        return fail("cannot finalize WAV header");
    }
    const auto tempFs = utf8Path(tempPath_);
    const auto destFs = utf8Path(path_);
#ifdef _WIN32
    if (!MoveFileExW(tempFs.c_str(), destFs.c_str(), 0)) {
        const DWORD code = GetLastError();
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            error_ = "destination file already exists";
        } else {
            error_ = "cannot publish temporary file: " +
                     std::error_code(static_cast<int>(code), std::system_category()).message();
        }
        return false;
    }
#else
    if (::link(tempFs.c_str(), destFs.c_str()) != 0) {
        const int code = errno;
        error_ = code == EEXIST
                     ? "destination file already exists"
                     : "cannot publish temporary file: " +
                           std::error_code(code, std::generic_category()).message();
        return false;
    }
    if (::unlink(tempFs.c_str()) != 0) {
        error_ = "cannot remove temporary file: " +
                 std::error_code(errno, std::generic_category()).message();
        return false;
    }
#endif
    error_.clear();
    return true;
}

} // namespace pluginrack
