#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "pluginrack/FilePlayer.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/StreamingWav.h"
#include "pluginrack/WavReader.h"
#include "pluginrack/WavWriter.h"

using namespace pluginrack;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        static int counter = 0;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("pluginrack_player_" + std::to_string(stamp) + "_" + std::to_string(counter++));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    std::string file(const std::string& name) const { return (path / name).string(); }
};

// Interleaved samples of a signal; `channels` copies (offset per channel so
// the sides differ).
std::vector<float> makeSignal(int frames, int channels, float (*fn)(int, int)) {
    std::vector<float> out(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels));
    for (int i = 0; i < frames; ++i) {
        for (int c = 0; c < channels; ++c) {
            out[static_cast<std::size_t>(i * channels + c)] = fn(i, c);
        }
    }
    return out;
}

float rampSample(int i, int c) {
    // Exactly representable in float32 and distinct per frame within a period.
    return static_cast<float>((i % 4000) - 2000 + c * 3) / 2048.0f;
}

float sineSample(int i, int c) {
    return 0.8f * std::sin(static_cast<float>(i) * 0.05f + static_cast<float>(c));
}

bool writeStreaming(const std::string& path, const std::vector<float>& samples, int channels,
                    int rate, WavSampleFormat format) {
    StreamingWavWriter writer;
    if (!writer.open(path, channels, rate, format)) return false;
    if (!writer.append(samples)) return false;
    return writer.finalize();
}

std::vector<float> readAll(WavReader& reader) {
    std::vector<float> out;
    std::vector<float> chunk(1000 * static_cast<std::size_t>(reader.info().numChannels));
    for (;;) {
        const std::size_t got = reader.read(chunk.data(), 1000);
        if (got == 0) break;
        out.insert(out.end(), chunk.begin(),
                   chunk.begin() + static_cast<std::ptrdiff_t>(got) * reader.info().numChannels);
    }
    return out;
}

void put32(std::vector<char>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void put16(std::vector<char>& b, std::uint16_t v) {
    b.push_back(static_cast<char>(v & 0xFF));
    b.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void putTag(std::vector<char>& b, const char* tag) { b.insert(b.end(), tag, tag + 4); }

// Hand-built 16-bit file with extra chunks and (optionally) an extensible fmt.
std::string writeCustomWav(const std::string& path, int channels, bool extensible,
                           const std::vector<std::int16_t>& pcm, int rate = 48000) {
    std::vector<char> b;
    putTag(b, "RIFF");
    put32(b, 0); // patched below
    putTag(b, "WAVE");
    putTag(b, "LIST");
    put32(b, 5); // odd size: padded to a word
    for (int i = 0; i < 5; ++i) b.push_back('x');
    b.push_back('\0');
    putTag(b, "fmt ");
    put32(b, extensible ? 40 : 16);
    put16(b, extensible ? 0xFFFE : 1);
    put16(b, static_cast<std::uint16_t>(channels));
    put32(b, static_cast<std::uint32_t>(rate));
    put32(b, static_cast<std::uint32_t>(rate * channels * 2));
    put16(b, static_cast<std::uint16_t>(channels * 2));
    put16(b, 16);
    if (extensible) {
        put16(b, 22);
        put16(b, 16);
        put32(b, 3);
        put16(b, 1); // sub-format: PCM
        for (int i = 0; i < 14; ++i) b.push_back('\0');
    }
    putTag(b, "data");
    put32(b, static_cast<std::uint32_t>(pcm.size() * 2));
    for (const std::int16_t s : pcm) put16(b, static_cast<std::uint16_t>(s));
    const auto riff = static_cast<std::uint32_t>(b.size() - 8);
    for (int i = 0; i < 4; ++i) b[4 + static_cast<std::size_t>(i)] = static_cast<char>((riff >> (8 * i)) & 0xFF);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(b.data(), static_cast<std::streamsize>(b.size()));
    return path;
}

bool waitFor(const std::function<bool()>& predicate, double seconds = 5.0) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              std::chrono::duration<double>(seconds));
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Pulls like an engine would, but waits for the reader before each block so a
// slow CI disk cannot cause an underrun in tests that are not about underruns.
struct Pulled {
    std::vector<float> left;
    std::vector<float> right;
};

Pulled pullPaced(FilePlayer& player, int totalFrames, int block) {
    Pulled out;
    std::vector<float> l(static_cast<std::size_t>(block));
    std::vector<float> r(static_cast<std::size_t>(block));
    int done = 0;
    while (done < totalFrames) {
        const int n = std::min(block, totalFrames - done);
        REQUIRE(waitFor([&] { return player.queuedSlots() >= 2 || !player.isPlaying(); }));
        player.pull(l.data(), r.data(), n);
        out.left.insert(out.left.end(), l.begin(), l.begin() + n);
        out.right.insert(out.right.end(), r.begin(), r.begin() + n);
        done += n;
    }
    return out;
}

} // namespace

TEST_CASE("wav reader round-trips what the writers produce") {
    TempDir dir;
    const int frames = 3000;
    for (const int channels : {1, 2}) {
        const std::vector<float> signal = makeSignal(frames, channels, sineSample);

        SECTION("float32 is exact, channels=" + std::to_string(channels)) {
            const std::string path = dir.file("f.wav");
            REQUIRE(writeStreaming(path, signal, channels, 44100, WavSampleFormat::Float32));
            WavReader reader;
            REQUIRE(reader.open(path));
            CHECK(reader.info().numChannels == channels);
            CHECK(reader.info().sampleRate == 44100);
            CHECK(reader.info().isFloat);
            CHECK(reader.info().numFrames == static_cast<std::uint64_t>(frames));
            const std::vector<float> got = readAll(reader);
            REQUIRE(got.size() == signal.size());
            for (std::size_t i = 0; i < got.size(); ++i) REQUIRE(got[i] == signal[i]);
        }
        SECTION("24-bit is within one step, channels=" + std::to_string(channels)) {
            const std::string path = dir.file("p24.wav");
            REQUIRE(writeStreaming(path, signal, channels, 48000, WavSampleFormat::Pcm24));
            WavReader reader;
            REQUIRE(reader.open(path));
            CHECK(reader.info().bitsPerSample == 24);
            CHECK_FALSE(reader.info().isFloat);
            const std::vector<float> got = readAll(reader);
            REQUIRE(got.size() == signal.size());
            for (std::size_t i = 0; i < got.size(); ++i) {
                REQUIRE(std::fabs(got[i] - signal[i]) <= 1.0f / 8388607.0f);
            }
        }
        SECTION("16-bit is within one step, channels=" + std::to_string(channels)) {
            const std::string path = dir.file("p16.wav");
            REQUIRE(writeWav(path, signal, channels, 32000));
            WavReader reader;
            REQUIRE(reader.open(path));
            CHECK(reader.info().bitsPerSample == 16);
            CHECK(reader.info().sampleRate == 32000);
            const std::vector<float> got = readAll(reader);
            REQUIRE(got.size() == signal.size());
            for (std::size_t i = 0; i < got.size(); ++i) {
                REQUIRE(std::fabs(got[i] - signal[i]) <= 1.0f / 32767.0f);
            }
        }
    }
}

TEST_CASE("wav reader seeks, clamps and reports the end") {
    TempDir dir;
    const std::vector<float> signal = makeSignal(500, 2, rampSample);
    const std::string path = dir.file("r.wav");
    REQUIRE(writeStreaming(path, signal, 2, 48000, WavSampleFormat::Float32));
    WavReader reader;
    REQUIRE(reader.open(path));
    REQUIRE(reader.seek(100));
    float frame[2] = {};
    REQUIRE(reader.read(frame, 1) == 1);
    CHECK(frame[0] == signal[200]);
    CHECK(frame[1] == signal[201]);
    REQUIRE(reader.seek(100000));
    CHECK(reader.position() == 500);
    CHECK(reader.read(frame, 1) == 0);
}

TEST_CASE("wav reader skips unknown chunks and reads extensible headers") {
    TempDir dir;
    const std::vector<std::int16_t> pcm = {0, 16384, -16384, 32767, -32767, 100};
    for (const bool extensible : {false, true}) {
        const std::string path = writeCustomWav(dir.file("c.wav"), 2, extensible, pcm);
        WavReader reader;
        std::string error;
        REQUIRE(reader.open(path, &error));
        CHECK(reader.info().numFrames == 3);
        const std::vector<float> got = readAll(reader);
        REQUIRE(got.size() == pcm.size());
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            REQUIRE(got[i] == Catch::Approx(static_cast<float>(pcm[i]) / 32767.0f).margin(1e-7));
        }
    }
}

TEST_CASE("wav reader rejects what it cannot play") {
    TempDir dir;
    WavReader reader;
    std::string error;
    CHECK_FALSE(reader.open(dir.file("missing.wav"), &error));
    CHECK_FALSE(error.empty());

    {
        std::ofstream out(dir.file("junk.wav"), std::ios::binary);
        out << "this is not a wave file at all, just some text";
    }
    CHECK_FALSE(reader.open(dir.file("junk.wav"), &error));

    const std::vector<std::int16_t> pcm(12, 5);
    writeCustomWav(dir.file("three.wav"), 3, false, pcm);
    CHECK_FALSE(reader.open(dir.file("three.wav"), &error));
    CHECK(error.find("mono and stereo") != std::string::npos);

    // A header that declares more data than the file holds reads what exists.
    const std::vector<std::int16_t> shortPcm = {1000, -1000, 2000, -2000};
    const std::string path = writeCustomWav(dir.file("trunc.wav"), 2, false, shortPcm);
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(0, std::ios::end);
        const auto end = f.tellp();
        f.seekp(end - std::streamoff(8) - std::streamoff(4));
        const std::uint32_t big = 0xFFFFFFFFu; // data size field
        f.write(reinterpret_cast<const char*>(&big), 4);
    }
    REQUIRE(reader.open(path, &error));
    CHECK(reader.info().numFrames == 2);
}

TEST_CASE("resampling gives the right length and pitch") {
    TempDir dir;
    // 1 kHz sine at 44.1 kHz, one second.
    const int srcRate = 44100;
    std::vector<float> sine(static_cast<std::size_t>(srcRate));
    for (std::size_t i = 0; i < sine.size(); ++i) {
        sine[i] = 0.9f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 1000.0 *
                                                     static_cast<double>(i) / srcRate));
    }
    const std::string path = dir.file("s.wav");
    REQUIRE(writeStreaming(path, sine, 1, srcRate, WavSampleFormat::Float32));

    for (const double outRate : {48000.0, 96000.0, 22050.0}) {
        WavFileStream stream;
        REQUIRE(stream.open(path, outRate));
        CHECK(stream.lengthFrames() == static_cast<std::uint64_t>(outRate));
        std::vector<float> l(static_cast<std::size_t>(outRate));
        std::vector<float> r(l.size());
        int total = 0;
        while (total < static_cast<int>(l.size())) {
            const int n = stream.read(l.data() + total, r.data() + total,
                                      std::min(777, static_cast<int>(l.size()) - total));
            if (n <= 0) break;
            total += n;
        }
        REQUIRE(total == static_cast<int>(outRate));
        double maxError = 0.0;
        for (int i = 10; i < total - 10; ++i) {
            const double expected = 0.9 * std::sin(2.0 * 3.14159265358979323846 * 1000.0 *
                                                   static_cast<double>(i) / outRate);
            maxError = std::max(maxError, std::fabs(static_cast<double>(l[static_cast<std::size_t>(i)]) - expected));
            REQUIRE(l[static_cast<std::size_t>(i)] == r[static_cast<std::size_t>(i)]); // mono -> both sides
        }
        INFO("outRate " << outRate);
        CHECK(maxError < 2.0e-3);
        int crossings = 0;
        for (int i = 1; i < total; ++i) {
            if ((l[static_cast<std::size_t>(i - 1)] < 0.0f) != (l[static_cast<std::size_t>(i)] < 0.0f)) ++crossings;
        }
        CHECK(std::abs(crossings - 2000) <= 2); // 1 kHz stays 1 kHz
    }
}

TEST_CASE("resampled output does not depend on how the reads are blocked") {
    TempDir dir;
    const std::vector<float> signal = makeSignal(20000, 2, sineSample);
    const std::string path = dir.file("b.wav");
    REQUIRE(writeStreaming(path, signal, 2, 44100, WavSampleFormat::Float32));

    const auto render = [&](int block) {
        WavFileStream stream;
        REQUIRE(stream.open(path, 48000.0));
        std::vector<float> l;
        std::vector<float> r;
        std::vector<float> bl(static_cast<std::size_t>(block));
        std::vector<float> br(static_cast<std::size_t>(block));
        for (;;) {
            const int n = stream.read(bl.data(), br.data(), block);
            if (n <= 0) break;
            l.insert(l.end(), bl.begin(), bl.begin() + n);
            r.insert(r.end(), br.begin(), br.begin() + n);
        }
        l.insert(l.end(), r.begin(), r.end());
        return l;
    };
    const std::vector<float> a = render(64);
    const std::vector<float> b = render(1000);
    const std::vector<float> c = render(7);
    REQUIRE(a.size() == b.size());
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
    CHECK(std::memcmp(a.data(), c.data(), a.size() * sizeof(float)) == 0);
}

TEST_CASE("split WAV parts play as one continuous track") {
    TempDir dir;
    const int aFrames = 1200, bFrames = 900, cFrames = 700;
    const int total = aFrames + bFrames + cFrames;
    const std::vector<float> a = makeSignal(aFrames, 1, rampSample);
    const std::vector<float> b = makeSignal(bFrames, 1, [](int i, int c) {
        return rampSample(i + 1200, c);
    });
    const std::vector<float> c = makeSignal(cFrames, 1, [](int i, int c) {
        return rampSample(i + 2100, c);
    });
    std::vector<float> expected;
    expected.insert(expected.end(), a.begin(), a.end());
    expected.insert(expected.end(), b.begin(), b.end());
    expected.insert(expected.end(), c.begin(), c.end());
    REQUIRE(writeStreaming(dir.file("Take.wav"), a, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("Take_part2.wav"), b, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("Take_part3.wav"), c, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeTakeMarker(dir.path, {"Take.wav", "Take_part2.wav", "Take_part3.wav"}));

    WavFileStream stream;
    REQUIRE(stream.open(dir.file("Take.wav"), 48000.0));
    CHECK(stream.lengthFrames() == static_cast<std::uint64_t>(total));
    std::vector<float> l(static_cast<std::size_t>(total));
    std::vector<float> r(static_cast<std::size_t>(total));
    int got = 0;
    while (got < total) {
        const int n = stream.read(l.data() + got, r.data() + got, 333);
        if (n <= 0) break;
        got += n;
    }
    REQUIRE(got == total);
    for (int i = 0; i < total; ++i) {
        REQUIRE(l[static_cast<std::size_t>(i)] == expected[static_cast<std::size_t>(i)]);
        REQUIRE(r[static_cast<std::size_t>(i)] == expected[static_cast<std::size_t>(i)]);
    }

    // Selecting a later part resolves to the same logical sequence.
    WavFileStream fromPart;
    REQUIRE(fromPart.open(dir.file("Take_part2.wav"), 48000.0));
    CHECK(fromPart.lengthFrames() == static_cast<std::uint64_t>(total));
    CHECK(pluginrack::canonicalTrackFile(dir.path / "Take_part2.wav") ==
          dir.path / "Take.wav");

    // Resampling fetches across part boundaries too.
    WavFileStream resampled;
    REQUIRE(resampled.open(dir.file("Take.wav"), 44100.0));
    CHECK(resampled.lengthFrames() ==
          static_cast<std::uint64_t>(std::floor(static_cast<double>(total) / (48000.0 / 44100.0))));
    std::uint64_t resampledFrames = 0;
    std::vector<float> rl(512), rr(512);
    for (;;) {
        const int n = resampled.read(rl.data(), rr.data(), 512);
        if (n <= 0) break;
        resampledFrames += static_cast<std::uint64_t>(n);
    }
    CHECK(resampledFrames == resampled.lengthFrames());

    FilePlayer player;
    REQUIRE(player.open(dir.file("Take.wav"), 48000, 256));
    CHECK(player.lengthFrames() == static_cast<std::uint64_t>(total));
    player.play();
    const Pulled pulled = pullPaced(player, total, 256);
    for (int i = 0; i < total; ++i) {
        REQUIRE(pulled.left[static_cast<std::size_t>(i)] == expected[static_cast<std::size_t>(i)]);
    }
    CHECK(player.underrunCount() == 0);
}

TEST_CASE("a differently formatted sibling is not merged as a rollover part") {
    TempDir dir;
    REQUIRE(writeStreaming(dir.file("Take.wav"), makeSignal(1000, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("Take_part2.wav"), makeSignal(500, 2, rampSample), 2, 48000,
                           WavSampleFormat::Float32));
    REQUIRE(writeTakeMarker(dir.path, {"Take.wav", "Take_part2.wav"}));
    WavFileStream stream;
    REQUIRE(stream.open(dir.file("Take.wav"), 48000.0));
    CHECK(stream.lengthFrames() == 1000u);

    // A selected later part whose base is incompatible plays itself, never base.
    WavFileStream selectedPart;
    REQUIRE(selectedPart.open(dir.file("Take_part2.wav"), 48000.0));
    CHECK(selectedPart.lengthFrames() == 500u);
}

TEST_CASE("legacy and unlisted files stay standalone instead of grouping by suffix") {
    {
        TempDir legacy;
        REQUIRE(writeStreaming(legacy.file("Take.wav"), makeSignal(1200, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        REQUIRE(writeStreaming(legacy.file("Take_part2.wav"), makeSignal(900, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        WavFileStream base;
        REQUIRE(base.open(legacy.file("Take.wav"), 48000.0));
        CHECK(base.lengthFrames() == 1200u);
        WavFileStream part;
        REQUIRE(part.open(legacy.file("Take_part2.wav"), 48000.0));
        CHECK(part.lengthFrames() == 900u);
    }
    {
        TempDir marked;
        REQUIRE(writeStreaming(marked.file("Take.wav"), makeSignal(1200, 1, rampSample), 1, 48000,
                               WavSampleFormat::Float32));
        REQUIRE(writeStreaming(marked.file("Take_part2.wav"), makeSignal(900, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        REQUIRE(writeStreaming(marked.file("Take_2.wav"), makeSignal(400, 1, rampSample), 1, 48000,
                               WavSampleFormat::Float32));
        REQUIRE(writeStreaming(marked.file("Take_part2_2.wav"), makeSignal(300, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        REQUIRE(writeStreaming(marked.file("Take_part3.wav"), makeSignal(200, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        REQUIRE(writeTakeMarker(marked.path,
                                {"Take.wav", "Take_part2.wav", "Take_2.wav", "Take_part2_2.wav"}));
        WavFileStream base;
        REQUIRE(base.open(marked.file("Take.wav"), 48000.0));
        CHECK(base.lengthFrames() == 2100u); // listed part 2 only; part 3 is unlisted
        WavFileStream numbered;
        REQUIRE(numbered.open(marked.file("Take_2.wav"), 48000.0));
        CHECK(numbered.lengthFrames() == 400u);
        WavFileStream disambiguated;
        REQUIRE(disambiguated.open(marked.file("Take_part2_2.wav"), 48000.0));
        CHECK(disambiguated.lengthFrames() == 300u);
        WavFileStream unlistedPart;
        REQUIRE(unlistedPart.open(marked.file("Take_part3.wav"), 48000.0));
        CHECK(unlistedPart.lengthFrames() == 200u);
    }
    {
        TempDir missingBase;
        REQUIRE(writeStreaming(missingBase.file("Take_part2.wav"), makeSignal(900, 1, rampSample),
                               1, 48000, WavSampleFormat::Float32));
        REQUIRE(writeTakeMarker(missingBase.path, {"Take.wav", "Take_part2.wav"}));
        WavFileStream part;
        REQUIRE(part.open(missingBase.file("Take_part2.wav"), 48000.0));
        CHECK(part.lengthFrames() == 900u);
    }
    {
        TempDir unlistedBase;
        REQUIRE(writeStreaming(unlistedBase.file("Take.wav"), makeSignal(1200, 1, rampSample), 1,
                               48000, WavSampleFormat::Float32));
        REQUIRE(writeStreaming(unlistedBase.file("Take_part2.wav"), makeSignal(900, 1, rampSample),
                               1, 48000, WavSampleFormat::Float32));
        REQUIRE(writeTakeMarker(unlistedBase.path, {"Take_part2.wav"}));
        WavFileStream part;
        REQUIRE(part.open(unlistedBase.file("Take_part2.wav"), 48000.0));
        CHECK(part.lengthFrames() == 900u);
    }
}

TEST_CASE("a later part with a missing earlier part plays itself instead of base") {
    TempDir dir;
    REQUIRE(writeStreaming(dir.file("Take.wav"), makeSignal(1200, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("Take_part3.wav"), makeSignal(700, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    REQUIRE(writeTakeMarker(dir.path, {"Take.wav", "Take_part2.wav", "Take_part3.wav"}));
    const fs::path basePath = dir.path / "Take.wav";
    const fs::path part3Path = dir.path / "Take_part3.wav";
    CHECK(pluginrack::canonicalTrackFile(basePath) == basePath);
    CHECK(pluginrack::canonicalTrackFile(part3Path) == part3Path);
    WavFileStream base;
    REQUIRE(base.open(dir.file("Take.wav"), 48000.0));
    CHECK(base.lengthFrames() == 1200u);
    WavFileStream selected;
    REQUIRE(selected.open(dir.file("Take_part3.wav"), 48000.0));
    CHECK(selected.lengthFrames() == 700u);
}

TEST_CASE("file player plays a file sample for sample at the engine rate") {
    TempDir dir;
    const int frames = 10000;
    const std::vector<float> signal = makeSignal(frames, 2, rampSample);
    const std::string path = dir.file("p.wav");
    REQUIRE(writeStreaming(path, signal, 2, 48000, WavSampleFormat::Float32));

    FilePlayer player;
    REQUIRE(player.open(path, 48000, 512));
    CHECK(player.lengthFrames() == static_cast<std::uint64_t>(frames));
    CHECK(player.state() == FilePlayer::State::Stopped);
    REQUIRE(waitFor([&] { return player.isReady(); }));

    // Not playing: silence, position untouched.
    std::vector<float> l(512);
    std::vector<float> r(512);
    player.pull(l.data(), r.data(), 512);
    CHECK(std::all_of(l.begin(), l.end(), [](float v) { return v == 0.0f; }));
    CHECK(player.positionFrames() == 0);

    player.play();
    const Pulled got = pullPaced(player, frames, 333);
    for (int i = 0; i < frames; ++i) {
        REQUIRE(got.left[static_cast<std::size_t>(i)] == signal[static_cast<std::size_t>(i) * 2]);
        REQUIRE(got.right[static_cast<std::size_t>(i)] == signal[static_cast<std::size_t>(i) * 2 + 1]);
    }
    CHECK(player.positionFrames() == static_cast<std::uint64_t>(frames));
    CHECK(player.underrunCount() == 0);

    // The next block reaches the end marker: Ended and silent.
    player.pull(l.data(), r.data(), 100);
    CHECK(player.state() == FilePlayer::State::Ended);
    CHECK(std::all_of(l.begin(), l.begin() + 100, [](float v) { return v == 0.0f; }));
}

TEST_CASE("file player mono files feed both sides") {
    TempDir dir;
    const std::vector<float> signal = makeSignal(2000, 1, rampSample);
    const std::string path = dir.file("m.wav");
    REQUIRE(writeStreaming(path, signal, 1, 48000, WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 256));
    player.play();
    const Pulled got = pullPaced(player, 2000, 256);
    for (std::size_t i = 0; i < 2000; ++i) {
        REQUIRE(got.left[i] == signal[i]);
        REQUIRE(got.right[i] == signal[i]);
    }
}

// Frames a pause, stop or seek fades over: 5 ms at 48 kHz.
constexpr int kFade = 240;

TEST_CASE("file player transport: pause, resume, stop, seek") {
    TempDir dir;
    const int frames = 20000;
    const std::vector<float> signal = makeSignal(frames, 1, rampSample);
    const std::string path = dir.file("t.wav");
    REQUIRE(writeStreaming(path, signal, 1, 48000, WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 512));
    REQUIRE(waitFor([&] { return player.isReady(); }));

    player.play();
    Pulled a = pullPaced(player, 1000, 250);
    CHECK(player.positionFrames() == 1000);

    player.pause();
    CHECK(player.state() == FilePlayer::State::Paused);
    Pulled silent = pullPaced(player, 500, 250);
    CHECK(std::all_of(silent.left.begin() + kFade, silent.left.end(), [](float v) { return v == 0.0f; }));
    CHECK(player.positionFrames() == 1000);

    player.play(); // resume exactly where it paused
    Pulled b = pullPaced(player, 500, 250);
    for (std::size_t i = kFade; i < 500; ++i) REQUIRE(b.left[i] == signal[1000 + i]);

    player.seek(7000);
    CHECK(player.positionFrames() == 7000);
    REQUIRE(waitFor([&] { return player.isReady(); }));
    Pulled c = pullPaced(player, 600, 200);
    for (std::size_t i = kFade; i < 600; ++i) REQUIRE(c.left[i] == signal[7000 + i]);
    CHECK(player.positionFrames() == 7600);
    CHECK(player.underrunCount() == 0); // a seek's pre-roll is not an underrun

    player.stop();
    CHECK(player.state() == FilePlayer::State::Stopped);
    CHECK(player.positionFrames() == 0);
    REQUIRE(waitFor([&] { return player.isReady(); }));
    player.play();
    Pulled d = pullPaced(player, 300, 300); // what was stopped fades out underneath
    for (std::size_t i = kFade; i < 300; ++i) REQUIRE(d.left[i] == signal[i]);

    // Seeking past the end clamps; the player ends cleanly.
    player.seek(999999);
    CHECK(player.positionFrames() == static_cast<std::uint64_t>(frames));
    std::vector<float> l(64);
    std::vector<float> r(64);
    REQUIRE(waitFor([&] { return player.isReady(); }));
    player.pull(l.data(), r.data(), 64);
    CHECK(player.state() == FilePlayer::State::Ended);
    player.play(); // restarts from the top
    REQUIRE(waitFor([&] { return player.isReady(); }));
    Pulled e = pullPaced(player, 400, 100);
    for (std::size_t i = kFade; i < 400; ++i) REQUIRE(e.left[i] == signal[i]);
}

TEST_CASE("file player loops seamlessly") {
    TempDir dir;
    const int frames = 3000; // not a multiple of the slot size
    const std::vector<float> signal = makeSignal(frames, 1, rampSample);
    const std::string path = dir.file("l.wav");
    REQUIRE(writeStreaming(path, signal, 1, 48000, WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 256));
    player.setLoop(true);
    CHECK(player.loop());
    REQUIRE(waitFor([&] { return player.isReady(); }));
    player.play();
    const int total = frames * 3 + 777;
    const Pulled got = pullPaced(player, total, 256);
    for (int i = 0; i < total; ++i) {
        REQUIRE(got.left[static_cast<std::size_t>(i)] == signal[static_cast<std::size_t>(i % frames)]);
    }
    CHECK(player.state() == FilePlayer::State::Playing);
    CHECK(player.positionFrames() == static_cast<std::uint64_t>(total % frames));
    CHECK(player.underrunCount() == 0);
}

TEST_CASE("file player survives many ring wraparounds") {
    TempDir dir;
    const int frames = 48000 * 3;
    const std::vector<float> signal = makeSignal(frames, 2, sineSample);
    const std::string path = dir.file("w.wav");
    REQUIRE(writeStreaming(path, signal, 2, 48000, WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 480, nullptr, 0.1)); // ~5 slots: wraps ~30 times
    player.play();
    const Pulled got = pullPaced(player, frames, 480);
    for (int i = 0; i < frames; ++i) {
        REQUIRE(got.left[static_cast<std::size_t>(i)] == signal[static_cast<std::size_t>(i) * 2]);
        REQUIRE(got.right[static_cast<std::size_t>(i)] == signal[static_cast<std::size_t>(i) * 2 + 1]);
    }
    CHECK(player.underrunCount() == 0);
}

TEST_CASE("file player resamples to the engine rate") {
    TempDir dir;
    const int srcRate = 44100;
    std::vector<float> sine(static_cast<std::size_t>(srcRate));
    for (std::size_t i = 0; i < sine.size(); ++i) {
        sine[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 440.0 *
                                                     static_cast<double>(i) / srcRate));
    }
    const std::string path = dir.file("rs.wav");
    REQUIRE(writeStreaming(path, sine, 1, srcRate, WavSampleFormat::Pcm24));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 512));
    CHECK(player.lengthFrames() == 48000);
    CHECK(player.lengthSeconds() == Catch::Approx(1.0));
    player.play();
    const Pulled got = pullPaced(player, 48000, 512);
    float peak = 0.0f;
    for (const float v : got.left) peak = std::max(peak, std::fabs(v));
    CHECK(peak == Catch::Approx(0.5f).margin(0.01));
    CHECK(player.positionSeconds() == Catch::Approx(1.0));
}

TEST_CASE("file player counts an underrun, outputs silence and stays aligned") {
    TempDir dir;
    const int frames = 48000;
    const std::vector<float> signal = makeSignal(frames, 1, rampSample);
    const std::string path = dir.file("u.wav");
    REQUIRE(writeStreaming(path, signal, 1, 48000, WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 1024, nullptr, 0.5));
    REQUIRE(waitFor([&] { return player.isReady(); }));
    REQUIRE(waitFor([&] { return player.queuedSlots() >= 8; }));
    player.holdReader(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // let an in-flight slot land
    player.play();

    // Drain everything that was queued, then keep pulling with the reader held.
    const std::size_t queued = player.queuedSlots();
    std::vector<float> l(1024);
    std::vector<float> r(1024);
    std::vector<float> all;
    const std::size_t firstRun = queued * static_cast<std::size_t>(FilePlayer::kSlotFrames);
    std::size_t pulled = 0;
    while (pulled < firstRun + 2048) {
        player.pull(l.data(), r.data(), 1024);
        all.insert(all.end(), l.begin(), l.end());
        pulled += 1024;
    }
    CHECK(player.underrunCount() >= 1);
    CHECK(player.underrunFrames() >= 1);
    // Frames before the drain are the file; the starved tail is silence (the
    // ramp has no zero run this long).
    for (std::size_t i = 0; i + 1024 < firstRun; ++i) REQUIRE(all[i] == signal[i]);
    CHECK(std::all_of(l.begin(), l.end(), [](float v) { return v == 0.0f; }));

    // Release the reader: playback resumes at the *play-time* position, not
    // where the data stopped, so the track stays aligned with its peers.
    const std::uint64_t counted = player.underrunFrames();
    player.holdReader(false);
    REQUIRE(waitFor([&] { return player.queuedSlots() >= 4; }));
    const std::uint64_t timeNow = pulled; // play time elapsed so far
    std::vector<float> after;
    for (int guard = 0; guard < 40 && after.size() < 2048; ++guard) {
        player.pull(l.data(), r.data(), 512);
        after.insert(after.end(), l.begin(), l.begin() + 512);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    (void)counted;
    // Every non-silent frame must equal the file sample at its play-time index.
    bool sawAudio = false;
    for (std::size_t i = 0; i < after.size(); ++i) {
        if (after[i] != 0.0f) {
            sawAudio = true;
            const std::size_t at = timeNow + i;
            REQUIRE(after[i] == signal[at]);
        }
    }
    CHECK(sawAudio);
}

TEST_CASE("a missing or unreadable file leaves the player closed and silent") {
    TempDir dir;
    FilePlayer player;
    std::string error;
    CHECK_FALSE(player.open(dir.file("nope.wav"), 48000, 256, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(player.isOpen());
    player.play(); // harmless
    std::vector<float> l(256, 1.0f);
    std::vector<float> r(256, 1.0f);
    player.pull(l.data(), r.data(), 256);
    CHECK(std::all_of(l.begin(), l.end(), [](float v) { return v == 0.0f; }));
}

TEST_CASE("players started together by a group stay sample-aligned") {
    TempDir dir;
    const int frames = 30000;
    const std::vector<float> a = makeSignal(frames, 1, rampSample);
    const std::vector<float> b = makeSignal(frames, 1, [](int i, int) { return -rampSample(i, 0); });
    // A shorter third track and a different file rate resampled to the engine.
    const std::vector<float> c = makeSignal(9000, 1, rampSample);
    REQUIRE(writeStreaming(dir.file("a.wav"), a, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("b.wav"), b, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("c.wav"), c, 1, 48000, WavSampleFormat::Float32));

    FilePlayer pa;
    FilePlayer pb;
    FilePlayer pc;
    REQUIRE(pa.open(dir.file("a.wav"), 48000, 256));
    REQUIRE(pb.open(dir.file("b.wav"), 48000, 256));
    REQUIRE(pc.open(dir.file("c.wav"), 48000, 256));
    PlaybackGroup group;
    group.add(pa);
    group.add(pb);
    group.add(pc);
    CHECK(group.size() == 3);

    // Engine stand-in: one beginBlock, then every member pulls the same block.
    const auto runBlocks = [&](int blocks, std::vector<float>& oa, std::vector<float>& ob,
                               std::vector<float>& oc) {
        std::vector<float> l(256);
        std::vector<float> r(256);
        for (int i = 0; i < blocks; ++i) {
            const auto fed = [](const FilePlayer& p) { return p.queuedSlots() >= 2 || !p.isPlaying(); };
            REQUIRE(waitFor([&] { return fed(pa) && fed(pb) && fed(pc); }));
            group.beginBlock();
            pa.pull(l.data(), r.data(), 256);
            oa.insert(oa.end(), l.begin(), l.end());
            pb.pull(l.data(), r.data(), 256);
            ob.insert(ob.end(), l.begin(), l.end());
            pc.pull(l.data(), r.data(), 256);
            oc.insert(oc.end(), l.begin(), l.end());
        }
    };

    std::vector<float> oa;
    std::vector<float> ob;
    std::vector<float> oc;
    // Idle until told: nothing plays before playAll.
    runBlocks(2, oa, ob, oc);
    CHECK(std::all_of(oa.begin(), oa.end(), [](float v) { return v == 0.0f; }));

    CHECK(group.playAll(std::uint64_t{0}, 5.0));
    oa.clear(); ob.clear(); oc.clear();
    runBlocks(40, oa, ob, oc);
    for (std::size_t i = 0; i < oa.size(); ++i) {
        REQUIRE(oa[i] == a[i]);
        REQUIRE(ob[i] == b[i]);
        REQUIRE(oc[i] == (i < 9000 ? c[i] : 0.0f));
    }
    CHECK(pc.state() == FilePlayer::State::Ended);
    CHECK(pa.state() == FilePlayer::State::Playing);

    // Pause on one block for everyone, then resume from a mid-file position.
    group.pauseAll();
    oa.clear(); ob.clear(); oc.clear();
    runBlocks(2, oa, ob, oc);
    CHECK(pa.state() == FilePlayer::State::Paused);
    CHECK(pb.state() == FilePlayer::State::Paused);
    CHECK(std::all_of(oa.begin() + kFade, oa.end(), [](float v) { return v == 0.0f; }));
    CHECK(pa.positionFrames() == pb.positionFrames());

    CHECK(group.playAll(std::uint64_t{12345}, 5.0));
    oa.clear(); ob.clear(); oc.clear();
    runBlocks(10, oa, ob, oc);
    for (std::size_t i = kFade; i < oa.size(); ++i) {
        REQUIRE(oa[i] == a[12345 + i]);
        REQUIRE(ob[i] == b[12345 + i]);
    }
    CHECK(pa.positionFrames() == pb.positionFrames());

    group.stopAll();
    oa.clear(); ob.clear(); oc.clear();
    runBlocks(1, oa, ob, oc);
    CHECK(pa.state() == FilePlayer::State::Stopped);
    CHECK(pb.state() == FilePlayer::State::Stopped);
    CHECK(pa.positionFrames() == 0);
    CHECK(pb.positionFrames() == 0);

    // playAll() with no argument resumes from the first member's position (0
    // after a stop) and every member starts on the same block again.
    CHECK(group.playAll(5.0));
    oa.clear(); ob.clear(); oc.clear();
    runBlocks(6, oa, ob, oc);
    for (std::size_t i = 0; i < oa.size(); ++i) {
        REQUIRE(oa[i] == a[i]);
        REQUIRE(ob[i] == b[i]);
    }
}

TEST_CASE("a late member of a group start keeps its place on the timeline") {
    TempDir dir;
    const std::vector<float> a = makeSignal(48000, 1, rampSample);
    REQUIRE(writeStreaming(dir.file("a.wav"), a, 1, 48000, WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("b.wav"), a, 1, 48000, WavSampleFormat::Float32));
    FilePlayer pa;
    FilePlayer pb;
    REQUIRE(pa.open(dir.file("a.wav"), 48000, 256));
    REQUIRE(pb.open(dir.file("b.wav"), 48000, 256));
    PlaybackGroup group;
    group.add(pa);
    group.add(pb);
    pb.holdReader(true); // b's disk is stalled when the group starts
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK_FALSE(group.playAll(std::uint64_t{0}, 0.05)); // times out waiting for b

    std::vector<float> l(256);
    std::vector<float> r(256);
    REQUIRE(waitFor([&] { return pa.queuedSlots() > 0; }));
    group.beginBlock();
    pa.pull(l.data(), r.data(), 256);
    pb.pull(l.data(), r.data(), 256); // nothing for b: silence, counted
    CHECK(pa.state() == FilePlayer::State::Playing);
    CHECK(pb.state() == FilePlayer::State::Playing);
    CHECK(pb.underrunCount() == 1);
    CHECK(pa.underrunCount() == 0);
    CHECK(std::all_of(l.begin(), l.end(), [](float v) { return v == 0.0f; }));
}

TEST_CASE("resuming a group follows the longest track, not the first") {
    TempDir dir;
    REQUIRE(writeStreaming(dir.file("short.wav"), makeSignal(4800, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    REQUIRE(writeStreaming(dir.file("long.wav"), makeSignal(48000, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    FilePlayer shortTrack;
    FilePlayer longTrack;
    REQUIRE(shortTrack.open(dir.file("short.wav"), 48000, 256));
    REQUIRE(longTrack.open(dir.file("long.wav"), 48000, 256));
    PlaybackGroup group;
    group.add(shortTrack);
    group.add(longTrack);
    shortTrack.seek(30000);
    longTrack.seek(30000);
    CHECK(group.playAll(5.0));
    CHECK(longTrack.positionFrames() == 30000);
}

TEST_CASE("turning loop off ends the file at the end of the current pass") {
    // The file is shorter than the ring, so the reader has long started over
    // when loop is switched off.
    TempDir dir;
    const std::string path = dir.file("short.wav");
    const int frames = 20000;
    REQUIRE(writeStreaming(path, makeSignal(frames, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(path, 48000, 512));
    player.setLoop(true);
    for (int wait = 0; wait < 400 && player.queuedSlots() < 60; ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(player.queuedSlots() >= 60); // three passes ahead
    player.play();
    std::vector<float> left(500);
    std::vector<float> right(500);
    std::vector<float> heard;
    const auto pull = [&] {
        player.pull(left.data(), right.data(), 500);
        heard.insert(heard.end(), left.begin(), left.end());
    };
    // Into the second pass, which goes on to its end.
    while (heard.size() < 25000) pull();
    player.setLoop(false);
    for (int i = 0; i < 100 && player.isPlaying(); ++i) pull();
    CHECK(player.state() == FilePlayer::State::Ended);
    CHECK(player.positionFrames() == static_cast<std::uint64_t>(frames));
    REQUIRE(heard.size() >= 2u * static_cast<std::size_t>(frames));
    REQUIRE(heard.size() <= 2u * static_cast<std::size_t>(frames) + 500u);
    int wrong = 0;
    for (std::size_t i = 0; i < heard.size(); ++i) {
        const int at = static_cast<int>(i);
        const float expected = at < 2 * frames ? rampSample(at % frames, 0) : 0.0f;
        if (heard[i] != expected) ++wrong;
    }
    CHECK(wrong == 0);
}

TEST_CASE("turning loop on after the reader reached the end still loops") {
    TempDir dir;
    REQUIRE(writeStreaming(dir.file("a.wav"), makeSignal(512, 1, rampSample), 1, 48000,
                           WavSampleFormat::Float32));
    FilePlayer player;
    REQUIRE(player.open(dir.file("a.wav"), 48000, 256));
    player.play();
    REQUIRE(waitFor([&] { return player.isReady(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30)); // reader hits the end
    player.setLoop(true);
    REQUIRE(waitFor([&] { return player.isReady(); }));
    std::vector<float> l(256);
    std::vector<float> r(256);
    for (int i = 0; i < 8; ++i) {
        REQUIRE(waitFor([&] { return player.queuedSlots() > 0; }));
        player.pull(l.data(), r.data(), 256);
    }
    CHECK(player.state() == FilePlayer::State::Playing);
}

namespace {

// Half scale on every frame, so a jump in what comes out is a click.
std::string writeDc(const TempDir& dir, const std::string& name, float value) {
    const std::string path = dir.file(name);
    const std::vector<float> dc(48000, value);
    REQUIRE(writeStreaming(path, dc, 1, 48000, WavSampleFormat::Float32));
    return path;
}

float largestStep(const std::vector<float>& v) {
    float step = 0.0f;
    for (std::size_t i = 1; i < v.size(); ++i) step = std::max(step, std::fabs(v[i] - v[i - 1]));
    return step;
}

// Appends `blocks` blocks of 64, shorter than a fade.
void pullBlocks(FilePlayer& player, int blocks, std::vector<float>& out) {
    const Pulled got = pullPaced(player, blocks * 64, 64);
    out.insert(out.end(), got.left.begin(), got.left.end());
}

constexpr float kSmooth = 0.005f; // half scale over 5 ms is about 0.002 a frame

} // namespace

TEST_CASE("pausing, resuming, seeking and stopping a recording do not click") {
    TempDir dir;
    FilePlayer player;
    REQUIRE(player.open(writeDc(dir, "dc.wav", 0.5f), 48000, 512));
    REQUIRE(waitFor([&] { return player.isReady(); }));
    player.play();
    std::vector<float> out;
    pullBlocks(player, 20, out);
    CHECK(out.front() == 0.5f); // from frame 0 the file starts as it is

    const auto step = [&](const char* what, const std::function<void()>& act) {
        const std::size_t from = out.size() - 1;
        act();
        pullBlocks(player, 1, out);
        REQUIRE(waitFor([&] { return player.isReady(); }));
        pullBlocks(player, 10, out);
        const std::vector<float> part(out.begin() + static_cast<std::ptrdiff_t>(from), out.end());
        INFO(what << ": largest step " << largestStep(part));
        CHECK(largestStep(part) < kSmooth);
    };
    step("pause", [&] { player.pause(); });
    CHECK(player.positionFrames() == 20 * 64);
    CHECK(out.back() == 0.0f);
    step("resume", [&] { player.play(); });
    CHECK(out.back() == 0.5f);
    step("seek", [&] { player.seek(20000); });
    CHECK(out.back() == 0.5f);
    step("stop", [&] { player.stop(); });
    CHECK(out.back() == 0.0f);
    CHECK(player.positionFrames() == 0);
    CHECK(player.underrunCount() == 0);
}

TEST_CASE("a pause with little queued fades what there is") {
    TempDir dir;
    FilePlayer player;
    REQUIRE(player.open(writeDc(dir, "dc.wav", 0.5f), 48000, 1024, nullptr, 0.5));
    REQUIRE(waitFor([&] { return player.queuedSlots() >= 8; }));
    player.holdReader(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    player.play();
    std::vector<float> l(1024);
    std::vector<float> r(1024);
    const int queued = static_cast<int>(player.queuedSlots()) * FilePlayer::kSlotFrames;
    for (int left = queued - 100; left > 0; left -= 1024) {
        player.pull(l.data(), r.data(), std::min(left, 1024));
    }
    player.pause();
    player.pull(l.data(), r.data(), 256);
    std::vector<float> out{0.5f};
    out.insert(out.end(), l.begin(), l.begin() + 256);
    CHECK(out[1] > 0.45f);
    CHECK(out[100] > 0.0f);
    CHECK(out[101] == 0.0f);
    CHECK(largestStep(out) < 2.0f * kSmooth);
}

TEST_CASE("a group fades its members on the same block") {
    TempDir dir;
    FilePlayer pa;
    FilePlayer pb;
    REQUIRE(pa.open(writeDc(dir, "a.wav", 0.5f), 48000, 512));
    REQUIRE(pb.open(writeDc(dir, "b.wav", -0.5f), 48000, 512));
    PlaybackGroup group;
    group.add(pa);
    group.add(pb);
    CHECK(group.playAll(std::uint64_t{1000}, 5.0));

    std::vector<float> a{0.0f};
    std::vector<float> b{0.0f};
    const auto run = [&](int blocks) {
        std::vector<float> l(64);
        std::vector<float> r(64);
        for (int i = 0; i < blocks; ++i) {
            const auto fed = [](const FilePlayer& p) { return p.queuedSlots() >= 2 || !p.isPlaying(); };
            REQUIRE(waitFor([&] { return fed(pa) && fed(pb); }));
            group.beginBlock();
            pa.pull(l.data(), r.data(), 64);
            a.insert(a.end(), l.begin(), l.end());
            pb.pull(l.data(), r.data(), 64);
            b.insert(b.end(), l.begin(), l.end());
        }
    };
    const auto check = [&] {
        for (std::size_t i = 0; i < a.size(); ++i) REQUIRE(a[i] == -b[i]);
        INFO("largest step " << largestStep(a));
        CHECK(largestStep(a) < kSmooth);
    };
    run(10); // a start in the middle fades in
    check();
    group.pauseAll();
    run(10);
    CHECK(a.back() == 0.0f);
    CHECK(pa.positionFrames() == 1000 + 10 * 64);
    check();
    CHECK(group.playAll(5.0));
    run(10);
    check();
    group.stopAll();
    run(10);
    CHECK(a.back() == 0.0f);
    check();
}
