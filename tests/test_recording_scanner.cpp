#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "pluginrack/Recorder.h"
#include "pluginrack/RecordingScanner.h"

using namespace pluginrack;
namespace fs = std::filesystem;

namespace {

fs::path scanDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("pluginrack_scan_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

// Writes a finished WAV of `frames` frames through the real writer.
void writeWav(const fs::path& path, int channels, int rate, WavSampleFormat format,
              int frames) {
    StreamingWavWriter w;
    REQUIRE(w.open(path.string(), channels, rate, format));
    std::vector<float> data(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels),
                            0.25f);
    REQUIRE(w.append(data));
    REQUIRE(w.finalize());
}

void touch(const fs::path& p, const std::string& content = "x") {
    std::ofstream(p, std::ios::binary) << content;
}

} // namespace

TEST_CASE("readWavFileInfo reports format, channels and length for both sample formats") {
    const auto dir = scanDir("info");
    writeWav(dir / "a.wav", 2, 48000, WavSampleFormat::Pcm24, 96000);
    writeWav(dir / "b.wav", 1, 44100, WavSampleFormat::Float32, 22050);
    const auto a = readWavFileInfo(dir / "a.wav");
    REQUIRE(a.valid);
    REQUIRE(a.channels == 2);
    REQUIRE(a.sampleRate == 48000);
    REQUIRE(a.bitsPerSample == 24);
    REQUIRE_FALSE(a.isFloat);
    REQUIRE(a.frames == 96000);
    REQUIRE(a.seconds() == 2.0);
    const auto b = readWavFileInfo(dir / "b.wav");
    REQUIRE(b.valid);
    REQUIRE(b.channels == 1);
    REQUIRE(b.bitsPerSample == 32);
    REQUIRE(b.isFloat);
    REQUIRE(b.frames == 22050);
    REQUIRE(b.seconds() == 0.5);
    fs::remove_all(dir);
}

TEST_CASE("readWavFileInfo rejects junk and tolerates unfinished files") {
    const auto dir = scanDir("junk");
    REQUIRE_FALSE(readWavFileInfo(dir / "missing.wav").valid);
    touch(dir / "empty.wav", "");
    REQUIRE_FALSE(readWavFileInfo(dir / "empty.wav").valid);
    touch(dir / "text.wav", std::string(200, 'z'));
    REQUIRE_FALSE(readWavFileInfo(dir / "text.wav").valid);

    // A writer that never finalizes leaves placeholder sizes in the header;
    // the length must come from the bytes actually on disk.
    {
        StreamingWavWriter w;
        REQUIRE(w.open((dir / "live.wav").string(), 2, 48000, WavSampleFormat::Pcm24));
        std::vector<float> data(2 * 4800, 0.1f);
        REQUIRE(w.append(data));
        // Not finalized: the data sits in "live.wav.part". Flushing is not
        // guaranteed mid-write, so only check what is robustly readable.
        const auto part = readWavFileInfo(dir / "live.wav.part");
        if (part.valid) {
            REQUIRE(part.channels == 2);
            REQUIRE(part.frames <= 4800);
        }
        REQUIRE(w.finalize());
    }
    // A finished file cut short: header promises more than the file holds.
    writeWav(dir / "full.wav", 1, 48000, WavSampleFormat::Float32, 1000);
    const auto fullSize = fs::file_size(dir / "full.wav");
    fs::copy_file(dir / "full.wav", dir / "cut.wav");
    fs::resize_file(dir / "cut.wav", fullSize - 2000);
    const auto cut = readWavFileInfo(dir / "cut.wav");
    REQUIRE(cut.valid);
    REQUIRE(cut.frames == 500);
    fs::remove_all(dir);
}

TEST_CASE("take folder names parse and reject look-alikes") {
    std::tm tm{};
    REQUIRE(parseTakeFolderName("20261214_093005", tm));
    REQUIRE(tm.tm_year == 126);
    REQUIRE(tm.tm_mon == 11);
    REQUIRE(tm.tm_mday == 14);
    REQUIRE(tm.tm_hour == 9);
    REQUIRE(tm.tm_min == 30);
    REQUIRE(tm.tm_sec == 5);
    REQUIRE(parseTakeFolderName("20261214_093005_2", tm));
    REQUIRE_FALSE(parseTakeFolderName("20261214_093005_", tm));
    REQUIRE_FALSE(parseTakeFolderName("20261214_093005x", tm));
    REQUIRE_FALSE(parseTakeFolderName("20261314_093005", tm));
    REQUIRE_FALSE(parseTakeFolderName("my takes", tm));
    REQUIRE_FALSE(parseTakeFolderName("", tm));
}

TEST_CASE("scanRecordings lists takes newest first with tracks, length and size") {
    const auto dir = scanDir("scan");
    const fs::path old = dir / "20260101_100000";
    const fs::path mid = dir / "20260615_120000";
    const fs::path mid2 = dir / "20260615_120000_2";
    const fs::path fresh = dir / "20261214_093005";
    for (const auto& p : {old, mid, mid2, fresh}) fs::create_directories(p);
    writeWav(old / "Kick.wav", 1, 48000, WavSampleFormat::Pcm24, 48000);
    writeWav(mid / "Vox.wav", 2, 48000, WavSampleFormat::Pcm24, 48000);
    writeWav(mid2 / "Vox.wav", 2, 48000, WavSampleFormat::Pcm24, 48000);
    writeWav(fresh / "snare.wav", 1, 48000, WavSampleFormat::Float32, 96000);
    writeWav(fresh / "Kick.wav", 1, 48000, WavSampleFormat::Float32, 48000);
    // Not takes: empty folder, folder without wavs, loose file.
    fs::create_directories(dir / "empty");
    fs::create_directories(dir / "docs");
    touch(dir / "docs" / "notes.txt");
    touch(dir / "loose.wav");

    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 4);
    REQUIRE(takes[0].name == "20261214_093005");
    REQUIRE(takes[1].name == "20260615_120000_2"); // same second: higher suffix first
    REQUIRE(takes[2].name == "20260615_120000");
    REQUIRE(takes[3].name == "20260101_100000");

    const auto& t = takes[0];
    REQUIRE(t.tracks.size() == 2);
    REQUIRE(t.tracks[0].name == "Kick"); // sorted, case-insensitively
    REQUIRE(t.tracks[1].name == "snare");
    REQUIRE(t.seconds == 2.0);
    REQUIRE_FALSE(t.partial);
    REQUIRE(t.sizeBytes == fs::file_size(fresh / "Kick.wav") + fs::file_size(fresh / "snare.wav"));
    REQUIRE(t.tracks[1].info.channels == 1);
    REQUIRE(t.tracks[1].sizeBytes == fs::file_size(fresh / "snare.wav"));
    fs::remove_all(dir);
}

TEST_CASE("scanRecordings orders split parts as one logical track with summed length") {
    const auto dir = scanDir("parts");
    const fs::path take = dir / "20261214_120000";
    fs::create_directories(take);
    writeWav(take / "Kick.wav", 1, 48000, WavSampleFormat::Pcm24, 1000);
    writeWav(take / "Kick_part2.wav", 1, 48000, WavSampleFormat::Pcm24, 1000);
    writeWav(take / "Kick_part3.wav", 1, 48000, WavSampleFormat::Pcm24, 500);
    writeWav(take / "Vox.wav", 2, 48000, WavSampleFormat::Pcm24, 2000);
    writeWav(take / "Solo_part2.wav", 1, 48000, WavSampleFormat::Pcm24, 700);
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    const auto& t = takes[0];
    REQUIRE(t.trackCount == 3); // Kick, Solo_part2, Vox
    REQUIRE(t.tracks.size() == 5);
    REQUIRE(t.tracks[0].baseName == "Kick");
    REQUIRE(t.tracks[0].name == "Kick");
    REQUIRE(t.tracks[0].part == 1);
    REQUIRE(t.tracks[0].partCount == 3);
    REQUIRE(t.tracks[1].baseName == "Kick");
    REQUIRE(t.tracks[1].name == "Kick_part2");
    REQUIRE(t.tracks[1].part == 2);
    REQUIRE(t.tracks[1].partCount == 3);
    REQUIRE(t.tracks[2].baseName == "Kick");
    REQUIRE(t.tracks[2].name == "Kick_part3");
    REQUIRE(t.tracks[2].part == 3);
    REQUIRE(t.tracks[3].name == "Solo_part2");
    REQUIRE(t.tracks[3].baseName == "Solo_part2");
    REQUIRE(t.tracks[3].part == 1);
    REQUIRE(t.tracks[3].partCount == 1);
    REQUIRE(t.tracks[4].baseName == "Vox");
    REQUIRE(t.tracks[4].part == 1);
    REQUIRE(t.tracks[4].partCount == 1);
    REQUIRE(t.seconds == Catch::Approx(2500.0 / 48000.0));
    fs::remove_all(dir);
}

TEST_CASE("a rolled-over take scans back with ordered equal-length parts") {
    const auto dir = scanDir("rollscan");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Mono", 1},
        {RecordSourceKind::Channel, 2, "Stereo", 2},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 256, {}, 1700000000, 4.0, 384);
    REQUIRE(res.ok);
    std::vector<float> mono(150, 0.25f);
    std::vector<float> left(150, 0.5f);
    std::vector<float> right(150, -0.5f);
    rec.pushBlock(RecordSourceKind::Channel, 1, mono.data(), nullptr, 150);
    rec.pushBlock(RecordSourceKind::Channel, 2, left.data(), right.data(), 150);
    REQUIRE(rec.stop());
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE(takes[0].trackCount == 2);
    REQUIRE(takes[0].tracks.size() == 6);
    REQUIRE(takes[0].tracks[0].baseName == "Mono");
    REQUIRE(takes[0].tracks[0].part == 1);
    REQUIRE(takes[0].tracks[0].partCount == 3);
    REQUIRE(takes[0].tracks[0].info.frames == 64);
    REQUIRE(takes[0].tracks[1].name == "Mono_part2");
    REQUIRE(takes[0].tracks[1].info.frames == 64);
    REQUIRE(takes[0].tracks[2].name == "Mono_part3");
    REQUIRE(takes[0].tracks[2].info.frames == 22);
    REQUIRE(takes[0].tracks[3].baseName == "Stereo");
    REQUIRE(takes[0].tracks[3].part == 1);
    REQUIRE(takes[0].tracks[3].info.frames == 64);
    REQUIRE(takes[0].tracks[5].info.frames == 22);
    REQUIRE(takes[0].seconds == Catch::Approx(150.0 / 48000.0));
    fs::remove_all(dir);
}

TEST_CASE("scanRecordings tolerates partial, corrupt and unrelated files") {
    const auto dir = scanDir("tolerant");
    const fs::path take = dir / "20261214_101500";
    fs::create_directories(take);
    writeWav(take / "Good.wav", 1, 48000, WavSampleFormat::Pcm24, 4800);
    touch(take / "Broken.wav", std::string(100, 'q'));
    touch(take / "readme.txt");
    {
        StreamingWavWriter w;
        REQUIRE(w.open((take / "Live.wav").string(), 1, 48000, WavSampleFormat::Pcm24));
        std::vector<float> data(480, 0.0f);
        REQUIRE(w.append(data));
        // Left open: only Live.wav.part exists on disk.
        const auto takes = scanRecordings(dir);
        REQUIRE(takes.size() == 1);
        REQUIRE(takes[0].partial);
        REQUIRE(takes[0].tracks.size() == 3);
        bool sawPartial = false;
        bool sawBroken = false;
        for (const auto& tr : takes[0].tracks) {
            if (tr.name == "Live") sawPartial = tr.partial;
            if (tr.name == "Broken") sawBroken = !tr.info.valid;
        }
        REQUIRE(sawPartial);
        REQUIRE(sawBroken);
        REQUIRE(takes[0].seconds >= 0.1); // Good.wav
        REQUIRE(w.finalize());
    }
    REQUIRE_FALSE(scanRecordings(dir)[0].partial);
    fs::remove_all(dir);
}

TEST_CASE("scanRecordings handles missing folders and cancellation") {
    REQUIRE(scanRecordings(fs::path{}).empty());
    REQUIRE(scanRecordings(fs::temp_directory_path() / "pluginrack_scan_nonexistent").empty());
    const auto dir = scanDir("cancel");
    fs::create_directories(dir / "20260101_000000");
    writeWav(dir / "20260101_000000" / "A.wav", 1, 48000, WavSampleFormat::Pcm24, 100);
    std::atomic<bool> cancel{true};
    REQUIRE(scanRecordings(dir, &cancel).empty());
    fs::remove_all(dir);
}

TEST_CASE("a take written by the recorder scans back with matching tracks") {
    const auto dir = scanDir("roundtrip");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "Gtr", 1},
                                          {RecordSourceKind::Channel, 2, "Keys", 2}};
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Pcm24, RecordTapPoint::PreFader}, 1700000000);
    REQUIRE(res.ok);
    std::vector<float> block(100, 0.5f);
    for (int k = 0; k < 10; ++k) {
        rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 100);
        rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), block.data(), 100);
    }
    REQUIRE(rec.takeTrackPeak(0) > 0.49f);
    REQUIRE(rec.takeTrackPeak(0) == 0.0f); // reading resets the peak
    REQUIRE(rec.stop());
    REQUIRE(rec.trackBytesWritten(0) == 1000u * 3u);
    REQUIRE(rec.trackBytesWritten(1) == 1000u * 2u * 3u);
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE(takes[0].tracks.size() == 2);
    REQUIRE(takes[0].tracks[0].name == "Gtr");
    REQUIRE(takes[0].tracks[0].info.frames == 1000);
    REQUIRE(takes[0].tracks[1].info.channels == 2);
    fs::remove_all(dir);
}

TEST_CASE("take length and size formatting") {
    REQUIRE(formatTakeLength(0.0) == "0:00");
    REQUIRE(formatTakeLength(65.9) == "1:05");
    REQUIRE(formatTakeLength(3723.0) == "1:02:03");
    REQUIRE(formatTakeLength(-4.0) == "0:00");
    REQUIRE(formatByteSize(512) == "512 B");
    REQUIRE(formatByteSize(2048) == "2 KB");
    REQUIRE(formatByteSize(5u * 1024u * 1024u) == "5.0 MB");
    REQUIRE(formatByteSize(3ull << 30) == "3.00 GB");
}
