#include "pluginrack/StreamingWav.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <system_error>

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
    out_.write(h, static_cast<std::streamsize>(pos));
    return static_cast<bool>(out_);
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
    if (std::filesystem::exists(tempFs, ec)) {
        return fail("temporary file already exists");
    }
    if (ec) {
        return fail("cannot check temporary path");
    }
    out_.open(tempFs, std::ios::binary | std::ios::trunc);
    if (!out_) {
        return fail("cannot create file");
    }
    open_ = true;
    if (!writeHeader(0)) {
        out_.close();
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
    out_.write(bytes_.data(), static_cast<std::streamsize>(bytes_.size()));
    if (!out_) {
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
    if ((dataBytes & 1u) != 0) {
        out_.seekp(0, std::ios::end);
        out_.put('\0'); // RIFF chunks are word aligned
    }
    out_.seekp(0);
    bool ok = static_cast<bool>(out_) && writeHeader(dataBytes);
    out_.close();
    ok = ok && !out_.fail();
    if (!ok) {
        return fail("cannot finalize WAV header");
    }
    const auto tempFs = utf8Path(tempPath_);
    const auto destFs = utf8Path(path_);
    std::error_code ec;
    if (std::filesystem::exists(destFs, ec)) {
        error_ = "destination file already exists";
        return false;
    }
    if (ec) {
        error_ = "cannot check destination path";
        return false;
    }
    std::filesystem::rename(tempFs, destFs, ec);
    if (ec) {
        error_ = "cannot rename temporary file: " + ec.message();
        return false;
    }
    error_.clear();
    return true;
}

} // namespace pluginrack
