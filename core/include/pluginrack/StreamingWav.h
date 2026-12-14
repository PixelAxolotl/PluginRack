#pragma once

#include <cstdint>
#include <fstream>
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

    bool open(const std::string& path, int numChannels, int sampleRate,
              WavSampleFormat format);
    // Appends whole frames. Returns false on a write error or when the 4 GB
    // RIFF limit would be exceeded; the file stays valid up to that point.
    bool append(std::span<const float> interleaved);
    bool finalize();
    bool isOpen() const noexcept { return open_; }
    std::uint64_t framesWritten() const noexcept { return frames_; }

    static int bytesPerSample(WavSampleFormat format) noexcept {
        return format == WavSampleFormat::Pcm24 ? 3 : 4;
    }

private:
    bool writeHeader(std::uint64_t dataBytes);

    std::ofstream out_;
    std::string path_;
    std::string tempPath_;
    std::vector<char> bytes_;
    std::uint64_t frames_ = 0;
    int channels_ = 0;
    int rate_ = 0;
    WavSampleFormat format_ = WavSampleFormat::Pcm24;
    bool open_ = false;
};

} // namespace pluginrack
