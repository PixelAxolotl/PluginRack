#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "pluginrack/RecordingRecovery.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/StreamingWav.h"
#include "pluginrack/WavReader.h"

using namespace pluginrack;
namespace fs = std::filesystem;

namespace {

fs::path recoveryDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("pluginrack_recover_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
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

// A live recorder's ".wav.part": placeholder 0 sizes in RIFF/fact/data.
void writePart(const fs::path& path, int channels, int rate, bool isFloat, int frames,
               int extraBytes = 0) {
    const int bits = isFloat ? 32 : 24;
    const int sampleBytes = bits / 8;
    const std::uint32_t factBytes = isFloat ? 12u : 0u;
    std::vector<char> bytes;
    appendText(bytes, "RIFF");
    put32(bytes, 4u + 24u + factBytes + 8u); // placeholder size
    appendText(bytes, "WAVE");
    appendText(bytes, "fmt ");
    put32(bytes, 16);
    put16(bytes, static_cast<std::uint16_t>(isFloat ? 3 : 1));
    put16(bytes, static_cast<std::uint16_t>(channels));
    put32(bytes, static_cast<std::uint32_t>(rate));
    put32(bytes, static_cast<std::uint32_t>(rate * channels * sampleBytes));
    put16(bytes, static_cast<std::uint16_t>(channels * sampleBytes));
    put16(bytes, static_cast<std::uint16_t>(bits));
    if (isFloat) {
        appendText(bytes, "fact");
        put32(bytes, 4);
        put32(bytes, 0);
    }
    appendText(bytes, "data");
    put32(bytes, 0);

    const int samples = frames * channels;
    for (int i = 0; i < samples; ++i) {
        const float value = static_cast<float>((i % 17) - 8) / 16.0f;
        if (isFloat) {
            std::uint32_t bitsValue = 0;
            std::memcpy(&bitsValue, &value, 4);
            put32(bytes, bitsValue);
        } else {
            const auto pcm = static_cast<std::int32_t>(std::lrintf(value * 8388607.0f));
            const auto u = static_cast<std::uint32_t>(pcm);
            bytes.push_back(static_cast<char>(u & 0xFFu));
            bytes.push_back(static_cast<char>((u >> 8) & 0xFFu));
            bytes.push_back(static_cast<char>((u >> 16) & 0xFFu));
        }
    }
    for (int i = 0; i < extraBytes; ++i) bytes.push_back(static_cast<char>(0x55));

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
}

void writeBadHeader(const fs::path& path, std::uint16_t tag, std::uint16_t channels,
                    std::uint16_t blockAlign, std::uint16_t bits, int dataBytes) {
    std::vector<char> bytes;
    appendText(bytes, "RIFF");
    put32(bytes, static_cast<std::uint32_t>(36 + dataBytes));
    appendText(bytes, "WAVE");
    appendText(bytes, "fmt ");
    put32(bytes, 16);
    put16(bytes, tag);
    put16(bytes, channels);
    put32(bytes, 48000);
    put32(bytes, static_cast<std::uint32_t>(48000 * blockAlign));
    put16(bytes, blockAlign);
    put16(bytes, bits);
    appendText(bytes, "data");
    put32(bytes, static_cast<std::uint32_t>(dataBytes));
    for (int i = 0; i < dataBytes; ++i) bytes.push_back(0);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
}

std::vector<char> readBytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
}

void patchBytes(const fs::path& path, std::streamoff offset, const char* data, std::size_t size) {
    std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
    REQUIRE(io);
    io.seekp(offset);
    io.write(data, static_cast<std::streamsize>(size));
    REQUIRE(io.good());
}

void patchU32(const fs::path& path, std::streamoff offset, std::uint32_t value) {
    std::vector<char> bytes;
    put32(bytes, value);
    patchBytes(path, offset, bytes.data(), bytes.size());
}

std::uint32_t u32At(const std::vector<char>& bytes, std::size_t pos) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[pos])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[pos + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[pos + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[pos + 3])) << 24);
}

void checkWav(const fs::path& path, int channels, int rate, bool isFloat, int frames) {
    WavReader reader;
    std::string error;
    REQUIRE(reader.open(path.string(), &error));
    const auto& info = reader.info();
    REQUIRE(info.numChannels == channels);
    REQUIRE(info.sampleRate == rate);
    REQUIRE(info.isFloat == isFloat);
    REQUIRE(info.bitsPerSample == (isFloat ? 32 : 24));
    REQUIRE(info.numFrames == static_cast<std::uint64_t>(frames));
    std::vector<float> samples(static_cast<std::size_t>(frames) *
                               static_cast<std::size_t>(channels));
    REQUIRE(reader.read(samples.data(), static_cast<std::size_t>(frames)) ==
            static_cast<std::size_t>(frames));
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const float expected =
            static_cast<float>((static_cast<int>(i) % 17) - 8) / 16.0f;
        REQUIRE(samples[i] == Catch::Approx(expected).margin(1.0 / 8388607.0));
    }
}

const RecoveredPart* findPart(const std::vector<RecoveredPart>& parts,
                              const std::string& filename) {
    for (const auto& part : parts) {
        if (part.source.filename().string() == filename) return &part;
    }
    return nullptr;
}

std::size_t fileCount(const fs::path& dir) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        (void)entry;
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE("recovery copies complete frames of interrupted parts and keeps sources") {
    const auto dir = recoveryDir("basic");
    const auto take = dir / "20261214_093005";
    fs::create_directories(take);
    const auto vox = take / "Vox.wav.part";
    const auto synth = take / "Synth.wav.part";
    writePart(vox, 2, 48000, false, 123, 4); // 4 trailing bytes: incomplete frame
    writePart(synth, 1, 44100, true, 77, 1); // 1 trailing byte
    const auto voxBefore = readBytes(vox);
    const auto synthBefore = readBytes(synth);

    const auto parts = recoverInterruptedParts(dir);
    REQUIRE(parts.size() == 2);
    const auto* a = findPart(parts, "Vox.wav.part");
    const auto* b = findPart(parts, "Synth.wav.part");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(a->recovered);
    REQUIRE(b->recovered);
    REQUIRE(a->frames == 123);
    REQUIRE(b->frames == 77);
    REQUIRE(a->output == take / "Vox_recovered.wav");
    REQUIRE(b->output == take / "Synth_recovered.wav");

    checkWav(a->output, 2, 48000, false, 123);
    checkWav(b->output, 1, 44100, true, 77);
    REQUIRE(readWavFileInfo(a->output).frames == 123);
    REQUIRE_FALSE(fs::exists(take / "Vox_recovered.wav.part"));
    REQUIRE_FALSE(fs::exists(take / "Synth_recovered.wav.part"));

    REQUIRE(fs::exists(vox));
    REQUIRE(fs::exists(synth));
    REQUIRE(readBytes(vox) == voxBefore);
    REQUIRE(readBytes(synth) == synthBefore);
    fs::remove_all(dir);
}

TEST_CASE("recovery copies complete frame bytes unchanged and writes final sizes and pad") {
    const auto dir = recoveryDir("bytes");
    const auto take = dir / "20261214_093005";
    fs::create_directories(take);
    const auto pcmPart = take / "Odd.wav.part";
    writePart(pcmPart, 1, 48000, false, 3, 2); // 9 data bytes + 2 incomplete bytes
    const auto pcmSource = readBytes(pcmPart);
    const auto pcmParts = recoverInterruptedParts(dir);
    const auto* pcm = findPart(pcmParts, "Odd.wav.part");
    REQUIRE(pcm != nullptr);
    REQUIRE(pcm->recovered);
    REQUIRE(pcm->frames == 3);
    const auto pcmOutput = readBytes(pcm->output);
    REQUIRE(pcmOutput.size() == 44u + 9u + 1u);
    REQUIRE(pcmOutput[0] == 'R');
    REQUIRE(pcmOutput[8] == 'W');
    REQUIRE(u32At(pcmOutput, 4) == 44u - 8u + 9u + 1u);
    REQUIRE(u32At(pcmOutput, 40) == 9u);
    REQUIRE(std::equal(pcmOutput.begin() + 44, pcmOutput.begin() + 53, pcmSource.begin() + 44));
    REQUIRE(pcmOutput[53] == 0);
    REQUIRE(readBytes(pcmPart) == pcmSource);
    fs::remove_all(dir);
    fs::create_directories(take);

    const auto floatPart = take / "Float.wav.part";
    writePart(floatPart, 2, 48000, true, 1);
    const auto floatSource = readBytes(floatPart);
    const auto floatParts = recoverInterruptedParts(dir);
    const auto* flt = findPart(floatParts, "Float.wav.part");
    REQUIRE(flt != nullptr);
    REQUIRE(flt->recovered);
    REQUIRE(flt->frames == 1);
    const auto floatOutput = readBytes(flt->output);
    REQUIRE(floatOutput.size() == 56u + 8u);
    REQUIRE(u32At(floatOutput, 4) == 56u - 8u + 8u);
    REQUIRE(u32At(floatOutput, 44) == 1u);
    REQUIRE(u32At(floatOutput, 52) == 8u);
    REQUIRE(std::equal(floatOutput.begin() + 56, floatOutput.end(), floatSource.begin() + 56));
    REQUIRE(readBytes(floatPart) == floatSource);
    fs::remove_all(dir);
}

TEST_CASE("recovery keeps a verified take verified and leaves a foreign folder unclaimed") {
    const auto dir = recoveryDir("verified");
    const auto take = dir / "20261214_093005";
    const auto foreign = dir / "20261214_093006";
    for (const auto& folder : {take, foreign}) {
        fs::create_directories(folder);
        writePart(folder / "Vox.wav.part", 1, 48000, false, 20);
        writePart(folder / "Synth.wav.part", 1, 48000, false, 30);
    }
    REQUIRE(writeTakeMarker(take, {"Vox.wav", "Synth.wav"}));
    REQUIRE(verifyTakeFolder(take));

    const auto parts = recoverInterruptedParts(dir);
    REQUIRE(parts.size() == 4);
    for (const auto& part : parts) REQUIRE(part.recovered);
    REQUIRE(verifyTakeFolder(take));
    REQUIRE_FALSE(verifyTakeFolder(foreign));
    REQUIRE_FALSE(fs::exists(foreign / kTakeMarkerFile));
    fs::remove_all(dir);
}

TEST_CASE("recovery refuses a live part held open by the recorder") {
    const auto dir = recoveryDir("live");
    const auto take = dir / "20261214_093005";
    fs::create_directories(take);
    StreamingWavWriter writer;
    REQUIRE(writer.open((take / "Live.wav").string(), 1, 48000, WavSampleFormat::Pcm24));
    std::vector<float> data(48000, 0.25f);
    REQUIRE(writer.append(data));
    const auto part = take / "Live.wav.part";
    const auto before = readBytes(part);
    const auto keepWav = take / "Live_recovered.wav";
    const auto keepPart = take / "Live_recovered.wav.part";
    std::ofstream(keepWav, std::ios::binary) << "existing recovered wav";
    std::ofstream(keepPart, std::ios::binary) << "existing recovered part";
    const auto keepWavBefore = readBytes(keepWav);
    const auto keepPartBefore = readBytes(keepPart);

    const auto parts = recoverInterruptedParts(dir);
    REQUIRE(parts.size() == 2); // the live part and the existing .wav.part candidate
    const auto* live = findPart(parts, "Live.wav.part");
    REQUIRE(live != nullptr);
    REQUIRE_FALSE(live->recovered);
    REQUIRE(live->output.empty());
    REQUIRE_FALSE(live->error.empty());
    REQUIRE_FALSE(fs::exists(take / "Live_recovered_2.wav"));
    REQUIRE(readBytes(part) == before);
    REQUIRE(readBytes(keepWav) == keepWavBefore);
    REQUIRE(readBytes(keepPart) == keepPartBefore);
    for (const auto& entry : fs::directory_iterator(take)) {
        REQUIRE(entry.path().extension() != ".tmp");
    }
    REQUIRE(writer.finalize());
    REQUIRE(fs::exists(take / "Live.wav"));
    fs::remove_all(dir);
}

TEST_CASE("recovery rejects invalid headers and parts without a complete frame") {
    const auto dir = recoveryDir("invalid");
    const auto take = dir / "20261214_093005";
    fs::create_directories(take);

    std::ofstream(take / "Junk.wav.part", std::ios::binary) << std::string(200, 'z');
    std::ofstream(take / "Short.wav.part", std::ios::binary) << "RIFF";
    writePart(take / "Empty.wav.part", 1, 48000, false, 0);
    writePart(take / "Partial.wav.part", 1, 48000, false, 0, 2); // 2 of 3 bytes
    writeBadHeader(take / "Pcm16.wav.part", 1, 1, 2, 16, 200);
    writeBadHeader(take / "BadAlign.wav.part", 1, 2, 2, 24, 24);
    writeBadHeader(take / "Extensible.wav.part", 0xFFFE, 2, 6, 24, 24);

    writePart(take / "BadRiff.wav.part", 1, 48000, false, 2);
    patchU32(take / "BadRiff.wav.part", 4, 0);
    writePart(take / "BadFmtSize.wav.part", 1, 48000, false, 2);
    patchU32(take / "BadFmtSize.wav.part", 16, 18);
    writePart(take / "BadFact.wav.part", 1, 48000, true, 1);
    patchBytes(take / "BadFact.wav.part", 36, "junk", 4);
    writePart(take / "BadDataSize.wav.part", 1, 48000, false, 2);
    patchU32(take / "BadDataSize.wav.part", 40, 3);

    std::vector<std::pair<std::string, std::vector<char>>> before;
    for (const auto& entry : fs::directory_iterator(take)) {
        before.emplace_back(entry.path().filename().string(), readBytes(entry.path()));
    }
    const std::size_t countBefore = fileCount(take);

    const auto parts = recoverInterruptedParts(dir);
    REQUIRE(parts.size() == countBefore);
    for (const auto& part : parts) {
        REQUIRE_FALSE(part.recovered);
        REQUIRE(part.output.empty());
        REQUIRE_FALSE(part.error.empty());
    }
    REQUIRE(fileCount(take) == countBefore);
    for (const auto& [name, bytes] : before) {
        REQUIRE(readBytes(take / name) == bytes);
    }
    REQUIRE_FALSE(fs::exists(take / "Junk_recovered.wav"));
    REQUIRE_FALSE(fs::exists(take / "Partial_recovered.wav"));
    fs::remove_all(dir);
}

TEST_CASE("recovery skips the active take folder") {
    const auto dir = recoveryDir("active");
    const auto active = dir / "20261214_100000";
    const auto old = dir / "20261214_090000";
    fs::create_directories(active);
    fs::create_directories(old);
    const auto live = active / "Live.wav.part";
    const auto done = old / "Old.wav.part";
    writePart(live, 2, 48000, false, 64);
    writePart(done, 1, 48000, true, 32);
    const auto liveBefore = readBytes(live);

    const auto parts = recoverInterruptedParts(dir, active);
    REQUIRE(parts.size() == 1);
    REQUIRE(parts[0].recovered);
    REQUIRE(parts[0].source == done);
    REQUIRE(fs::exists(parts[0].output));
    REQUIRE(fs::exists(old / "Old_recovered.wav"));
    REQUIRE_FALSE(fs::exists(active / "Live_recovered.wav"));
    REQUIRE_FALSE(fs::exists(active / "Live_recovered.wav.part"));
    REQUIRE(fs::exists(live));
    REQUIRE(readBytes(live) == liveBefore);
    fs::remove_all(dir);
}

TEST_CASE("recovery never overwrites existing recovered files or parts") {
    const auto dir = recoveryDir("collision");
    const auto take = dir / "20261214_093005";
    fs::create_directories(take);
    const auto source = take / "Track.wav.part";
    writePart(source, 2, 48000, false, 40);
    const auto keepWav = take / "Track_recovered.wav";
    const auto keepPart = take / "Track_recovered_2.wav.part";
    std::ofstream(keepWav, std::ios::binary) << "keep existing wav";
    std::ofstream(keepPart, std::ios::binary) << "keep existing part";
    const auto keepWavBefore = readBytes(keepWav);
    const auto keepPartBefore = readBytes(keepPart);
    const auto sourceBefore = readBytes(source);

    const auto first = recoverInterruptedParts(dir);
    const auto* recovered = findPart(first, "Track.wav.part");
    REQUIRE(recovered != nullptr);
    REQUIRE(recovered->recovered);
    REQUIRE(recovered->output == take / "Track_recovered_3.wav");
    checkWav(recovered->output, 2, 48000, false, 40);
    REQUIRE(readBytes(keepWav) == keepWavBefore);
    REQUIRE(readBytes(keepPart) == keepPartBefore);
    REQUIRE(readBytes(source) == sourceBefore);

    const auto firstOutputBefore = readBytes(recovered->output);
    const auto second = recoverInterruptedParts(dir);
    const auto* again = findPart(second, "Track.wav.part");
    REQUIRE(again != nullptr);
    REQUIRE(again->recovered);
    REQUIRE(again->output == take / "Track_recovered_4.wav");
    checkWav(again->output, 2, 48000, false, 40);
    REQUIRE(readBytes(take / "Track_recovered_3.wav") == firstOutputBefore);
    REQUIRE(readBytes(source) == sourceBefore);
    fs::remove_all(dir);
}
