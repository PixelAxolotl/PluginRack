#include "pluginrack/RecordingRecovery.h"
#include "pluginrack/StreamingWav.h"
#include "pluginrack/Utf8Path.h"
#include "pluginrack/WavReader.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <span>
#include <system_error>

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

struct PartFormat {
    int channels = 0;
    int sampleRate = 0;
    int bitsPerSample = 0;
    bool isFloat = false;
    std::uint64_t frames = 0;
};

// Validates the actual PluginRack recording layout: 24-bit PCM or 32-bit
// float, mono or stereo, consistent fmt sizes, and an unfinalized placeholder
// data length (0) or a length clamped to the bytes on disk.
bool parsePluginRackPart(const fs::path& file, PartFormat& out, std::string& error) {
    std::error_code ec;
    const std::uint64_t fileSize = fs::file_size(file, ec);
    if (ec) {
        error = "cannot read file size";
        return false;
    }
    if (fileSize < 44) {
        error = "header too short";
        return false;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        error = "cannot open file";
        return false;
    }
    unsigned char head[12];
    if (!in.read(reinterpret_cast<char*>(head), 12) || in.gcount() != 12 ||
        std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) {
        error = "not a RIFF/WAVE file";
        return false;
    }

    bool haveFmt = false;
    std::uint64_t pos = 12;
    for (int guard = 0; guard < 64 && pos <= fileSize && fileSize - pos >= 8; ++guard) {
        unsigned char chunk[8];
        in.clear();
        in.seekg(static_cast<std::streamoff>(pos));
        if (!in.read(reinterpret_cast<char*>(chunk), 8) || in.gcount() != 8) {
            error = "truncated chunk header";
            return false;
        }
        const std::uint64_t size = rd32(chunk + 4);
        const std::uint64_t body = pos + 8;

        if (std::memcmp(chunk, "fmt ", 4) == 0) {
            if (size < 16 || fileSize - body < 16) {
                error = "malformed fmt chunk";
                return false;
            }
            unsigned char f[16];
            if (!in.read(reinterpret_cast<char*>(f), 16) || in.gcount() != 16) {
                error = "malformed fmt chunk";
                return false;
            }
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
            const std::uint64_t sampleBytes = bits / 8u;
            const std::uint64_t frameBytes = channels * sampleBytes;
            if (static_cast<std::uint64_t>(blockAlign) != frameBytes ||
                static_cast<std::uint64_t>(byteRate) != rate * frameBytes) {
                error = "inconsistent fmt sizes";
                return false;
            }
            out.channels = channels;
            out.sampleRate = static_cast<int>(rate);
            out.bitsPerSample = bits;
            out.isFloat = tag == 3;
            haveFmt = true;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            if (!haveFmt) {
                error = "data before fmt";
                return false;
            }
            const std::uint64_t present = fileSize - body;
            const std::uint64_t dataBytes = (size == 0 || size > present) ? present : size;
            out.frames = dataBytes / (static_cast<std::uint64_t>(out.channels) *
                                      static_cast<std::uint64_t>(out.bitsPerSample / 8));
            return true;
        }

        if (size > fileSize - body) {
            error = "truncated chunk";
            return false;
        }
        const std::uint64_t next = body + size + (size & 1u);
        if (next > fileSize) {
            error = "truncated chunk";
            return false;
        }
        pos = next;
    }
    error = haveFmt ? "missing data chunk" : "missing fmt chunk";
    return false;
}

fs::path uniqueOutputPath(const fs::path& source, std::string& error) {
    fs::path base = source.filename().stem().stem();
    if (base.empty()) base = fs::path("track");
    for (int n = 1; n <= 9999; ++n) {
        fs::path name = base;
        name += "_recovered";
        if (n > 1) name += "_" + std::to_string(n);
        name += ".wav";
        const fs::path candidate = source.parent_path() / name;
        fs::path temp = candidate;
        temp += ".part";
        std::error_code ec1, ec2;
        const bool exists = fs::exists(candidate, ec1);
        const bool tempExists = fs::exists(temp, ec2);
        if (ec1 || ec2) {
            error = "cannot check output name";
            return {};
        }
        if (!exists && !tempExists) return candidate;
    }
    error = "too many recovered copies";
    return {};
}

RecoveredPart recoverOne(const fs::path& source, const std::atomic<bool>* cancel) {
    RecoveredPart result;
    result.source = source;
    if (isCancelled(cancel)) {
        result.error = "cancelled";
        return result;
    }
    PartFormat format;
    std::string error;
    if (!parsePluginRackPart(source, format, error)) {
        result.error = error;
        return result;
    }
    if (format.frames == 0) {
        result.error = "no complete frames";
        return result;
    }

    WavReader reader;
    std::string readerError;
    if (!reader.open(utf8String(source), &readerError)) {
        result.error = readerError.empty() ? "cannot decode WAV" : readerError;
        return result;
    }
    const auto& info = reader.info();
    if (info.numChannels != format.channels || info.sampleRate != format.sampleRate ||
        info.bitsPerSample != format.bitsPerSample || info.isFloat != format.isFloat ||
        info.numFrames != format.frames) {
        result.error = "inconsistent WAV header";
        return result;
    }

    const fs::path output = uniqueOutputPath(source, error);
    if (output.empty()) {
        result.error = error;
        return result;
    }

    bool ok = true;
    {
        StreamingWavWriter writer;
        if (!writer.open(utf8String(output), format.channels, format.sampleRate,
                         format.isFloat ? WavSampleFormat::Float32 : WavSampleFormat::Pcm24)) {
            error = "cannot create recovered WAV";
            ok = false;
        } else {
            const std::size_t channels = static_cast<std::size_t>(format.channels);
            constexpr int kChunkFrames = 4096;
            std::vector<float> buffer(static_cast<std::size_t>(kChunkFrames) * channels);
            std::uint64_t remaining = format.frames;
            while (ok && remaining > 0) {
                if (isCancelled(cancel)) {
                    error = "cancelled";
                    ok = false;
                    break;
                }
                const auto want = static_cast<std::size_t>(
                    std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(kChunkFrames)));
                const std::size_t got = reader.read(buffer.data(), want);
                if (got == 0) {
                    error = "source ended early";
                    ok = false;
                    break;
                }
                if (!writer.append(std::span<const float>(buffer.data(), got * channels))) {
                    error = "cannot write recovered WAV";
                    ok = false;
                    break;
                }
                remaining -= got;
            }
            if (ok && writer.framesWritten() != format.frames) {
                error = "incomplete copy";
                ok = false;
            }
            if (ok && !writer.finalize()) {
                error = "cannot finalize recovered WAV";
                ok = false;
            }
        }
    }
    if (!ok) {
        std::error_code removeEc;
        fs::remove(output, removeEc);
        fs::path temp = output;
        temp += ".part";
        fs::remove(temp, removeEc);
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
            results.push_back(recoverOne(source, cancel));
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
