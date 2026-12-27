#pragma once

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace pluginrack {

enum class WavSampleFormat { Pcm24, Float32 };

// Streaming WAV writer for live recording. The data goes to "<path>.part"
// with a placeholder header; finalize() patches the sizes, closes the file and
// renames it to `path`. Samples are interleaved floats. A file that is never
// finalized stays a ".part" file, so a crash never leaves a half-written file
// under its final name. The destructor finalizes an open file.
class StreamingWavWriter {
public:
    StreamingWavWriter() = default;
    StreamingWavWriter(const StreamingWavWriter&) = delete;
    StreamingWavWriter& operator=(const StreamingWavWriter&) = delete;
    ~StreamingWavWriter();

    // Largest data chunk that still fits a RIFF uint32 size after the header.
    static constexpr std::uint64_t kDefaultMaxDataBytes = 0xFFFFFFFFull - 64u;

    bool open(const std::string& path, int numChannels, int sampleRate,
              WavSampleFormat format, std::uint64_t maxDataBytes = kDefaultMaxDataBytes);
    // Appends whole frames. Returns false on a write error or when maxDataBytes
    // would be exceeded; the file stays valid up to that point.
    bool append(std::span<const float> interleaved);
    bool finalize();
    bool isOpen() const noexcept { return open_; }
    std::uint64_t framesWritten() const noexcept { return frames_; }
    const std::string& lastError() const noexcept { return error_; }

    static int bytesPerSample(WavSampleFormat format) noexcept {
        return format == WavSampleFormat::Pcm24 ? 3 : 4;
    }

private:
    bool writeHeader(std::uint64_t dataBytes);
    bool fail(const char* message);

    std::FILE* out_ = nullptr;
    std::string path_;
    std::string tempPath_;
    std::vector<char> bytes_;
    std::string error_;
    std::uint64_t frames_ = 0;
    std::uint64_t maxDataBytes_ = kDefaultMaxDataBytes;
    int channels_ = 0;
    int rate_ = 0;
    WavSampleFormat format_ = WavSampleFormat::Pcm24;
    bool open_ = false;
};

} // namespace pluginrack
