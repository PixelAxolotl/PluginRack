#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace pluginrack {

struct WavInfo {
    int numChannels = 0;
    int sampleRate = 0;
    int bitsPerSample = 0; // 16, 24 or 32
    bool isFloat = false;  // true for 32-bit IEEE float
    std::uint64_t numFrames = 0;
};

// Streaming reader for the WAV files this app writes (WavWriter 16-bit,
// StreamingWavWriter 24-bit / 32-bit float) and the common variants of the
// same formats: 16/24-bit PCM and 32-bit float, mono or stereo, plain or
// WAVE_FORMAT_EXTENSIBLE headers, unknown chunks skipped. Samples are decoded
// with the inverse of the writers' scaling (16-bit /32767, 24-bit /8388607,
// clamped to [-1, 1]), so a file written by this app reads back to within one
// least-significant bit. Not thread safe; one reader per thread.
class WavReader {
public:
    WavReader() = default;
    WavReader(const WavReader&) = delete;
    WavReader& operator=(const WavReader&) = delete;

    // Returns false and fills *error when the file is missing, is not a WAV,
    // or uses an unsupported layout (more than two channels, 8-bit, ...).
    bool open(const std::string& path, std::string* error = nullptr);
    void close();
    bool isOpen() const noexcept { return open_; }
    const WavInfo& info() const noexcept { return info_; }

    // Frame index of the next read, in [0, numFrames].
    std::uint64_t position() const noexcept { return position_; }
    // Positions the next read; clamps to numFrames. Returns false when closed.
    bool seek(std::uint64_t frame);
    // Decodes up to `frames` frames into `interleaved` (frames * numChannels
    // floats) and returns the number of frames read, 0 at the end of data.
    std::size_t read(float* interleaved, std::size_t frames);

private:
    std::ifstream in_;
    WavInfo info_;
    std::uint64_t dataStart_ = 0; // byte offset of the first sample
    std::uint64_t position_ = 0;
    std::vector<char> bytes_;
    bool open_ = false;
};

} // namespace pluginrack
