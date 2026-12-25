#include "pluginrack/WavReader.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <system_error>

namespace pluginrack {

namespace {

std::uint16_t get16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t get32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool fail(std::string* error, const char* message) {
    if (error != nullptr) {
        *error = message;
    }
    return false;
}

constexpr std::uint16_t kFormatPcm = 1;
constexpr std::uint16_t kFormatFloat = 3;
constexpr std::uint16_t kFormatExtensible = 0xFFFE;

} // namespace

void WavReader::close() {
    if (in_.is_open()) {
        in_.close();
    }
    in_.clear();
    open_ = false;
    info_ = WavInfo{};
    position_ = 0;
    dataStart_ = 0;
}

bool WavReader::open(const std::string& path, std::string* error) {
    close();
    std::error_code ec;
    const std::uintmax_t fileSize = std::filesystem::file_size(utf8Path(path), ec);
    if (ec) {
        return fail(error, "cannot open file");
    }
    in_.open(utf8Path(path), std::ios::binary);
    if (!in_) {
        close();
        return fail(error, "cannot open file");
    }
    unsigned char head[12] = {};
    in_.read(reinterpret_cast<char*>(head), 12);
    if (in_.gcount() != 12 || std::memcmp(head, "RIFF", 4) != 0 ||
        std::memcmp(head + 8, "WAVE", 4) != 0) {
        close();
        return fail(error, "not a RIFF/WAVE file");
    }

    bool haveFmt = false;
    bool haveData = false;
    std::uint16_t tag = 0;
    std::uint64_t dataBytes = 0;
    WavInfo info;
    std::uint64_t pos = 12;
    while (pos + 8 <= fileSize) {
        unsigned char chunk[8] = {};
        in_.seekg(static_cast<std::streamoff>(pos));
        in_.read(reinterpret_cast<char*>(chunk), 8);
        if (in_.gcount() != 8) {
            break;
        }
        const std::uint64_t size = get32(chunk + 4);
        const std::uint64_t body = pos + 8;
        if (std::memcmp(chunk, "fmt ", 4) == 0) {
            if (size < 16 || body + size > fileSize) {
                close();
                return fail(error, "malformed fmt chunk");
            }
            unsigned char fmt[40] = {};
            const auto want = static_cast<std::streamsize>(std::min<std::uint64_t>(size, 40));
            in_.read(reinterpret_cast<char*>(fmt), want);
            if (in_.gcount() != want) {
                close();
                return fail(error, "malformed fmt chunk");
            }
            tag = get16(fmt);
            info.numChannels = get16(fmt + 2);
            info.sampleRate = static_cast<int>(get32(fmt + 4));
            info.bitsPerSample = get16(fmt + 14);
            if (tag == kFormatExtensible) {
                if (size < 40) {
                    close();
                    return fail(error, "malformed extensible fmt chunk");
                }
                tag = get16(fmt + 24); // first two bytes of the sub-format GUID
            }
            haveFmt = true;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            dataStart_ = body;
            // A streamed part declares 0 (or 0xFFFFFFFF); never trust the size
            // past EOF.
            const std::uint64_t present = fileSize > body ? fileSize - body : 0;
            dataBytes = (size == 0 || size > present) ? present : size;
            haveData = true;
            break;
        }
        pos = body + size + (size & 1u);
    }
    if (!haveFmt) {
        close();
        return fail(error, "missing fmt chunk");
    }
    if (!haveData) {
        close();
        return fail(error, "missing data chunk");
    }
    if (info.numChannels < 1 || info.numChannels > 2) {
        close();
        return fail(error, "only mono and stereo files are supported");
    }
    if (info.sampleRate <= 0) {
        close();
        return fail(error, "invalid sample rate");
    }
    if (tag == kFormatPcm && (info.bitsPerSample == 16 || info.bitsPerSample == 24)) {
        info.isFloat = false;
    } else if (tag == kFormatFloat && info.bitsPerSample == 32) {
        info.isFloat = true;
    } else {
        close();
        return fail(error, "unsupported sample format (need 16/24-bit PCM or 32-bit float)");
    }
    const auto frameBytes =
        static_cast<std::uint64_t>(info.numChannels) * static_cast<std::uint64_t>(info.bitsPerSample / 8);
    info.numFrames = dataBytes / frameBytes;
    info_ = info;
    position_ = 0;
    open_ = true;
    in_.clear();
    in_.seekg(static_cast<std::streamoff>(dataStart_));
    return true;
}

bool WavReader::seek(std::uint64_t frame) {
    if (!open_) {
        return false;
    }
    position_ = std::min(frame, info_.numFrames);
    return true;
}

std::size_t WavReader::read(float* interleaved, std::size_t frames) {
    if (!open_ || interleaved == nullptr || frames == 0 || position_ >= info_.numFrames) {
        return 0;
    }
    const std::uint64_t left = info_.numFrames - position_;
    const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(frames, left));
    const auto channels = static_cast<std::size_t>(info_.numChannels);
    const auto sampleBytes = static_cast<std::size_t>(info_.bitsPerSample / 8);
    const std::size_t total = count * channels;
    bytes_.resize(total * sampleBytes);
    in_.clear();
    in_.seekg(static_cast<std::streamoff>(
        dataStart_ + position_ * channels * sampleBytes));
    in_.read(bytes_.data(), static_cast<std::streamsize>(bytes_.size()));
    const auto got = static_cast<std::size_t>(std::max<std::streamsize>(in_.gcount(), 0));
    const std::size_t gotFrames = got / (channels * sampleBytes);
    const auto* p = reinterpret_cast<const unsigned char*>(bytes_.data());
    const std::size_t samples = gotFrames * channels;
    for (std::size_t i = 0; i < samples; ++i, p += sampleBytes) {
        float v = 0.0f;
        if (info_.isFloat) {
            const std::uint32_t bits = get32(p);
            std::memcpy(&v, &bits, 4);
            if (!(v == v) || v > 1.0e9f || v < -1.0e9f) {
                v = 0.0f; // NaN / absurd values never reach the engine
            }
        } else if (sampleBytes == 2) {
            const auto s = static_cast<std::int16_t>(get16(p));
            v = static_cast<float>(s) / 32767.0f;
        } else {
            std::int32_t s = static_cast<std::int32_t>(p[0]) | (static_cast<std::int32_t>(p[1]) << 8) |
                             (static_cast<std::int32_t>(p[2]) << 16);
            if ((s & 0x800000) != 0) {
                s -= 0x1000000;
            }
            v = static_cast<float>(s) / 8388607.0f;
        }
        // PCM can decode to just past full scale (-32768 / 32767); float files
        // keep any overs they were recorded with.
        interleaved[i] = info_.isFloat ? v : std::clamp(v, -1.0f, 1.0f);
    }
    position_ += gotFrames;
    return gotFrames;
}

} // namespace pluginrack
