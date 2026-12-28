#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <iterator>
#include <thread>
#include <string>
#include <vector>

#include "pluginrack/MixerEngine.h"
#include "pluginrack/Recorder.h"
#include "pluginrack/RecordingScanner.h"

using namespace pluginrack;
namespace fs = std::filesystem;

namespace {

struct WavData {
    int channels = 0;
    int rate = 0;
    int bits = 0;
    int format = 0;
    std::uint32_t dataBytes = 0;
    std::uint32_t riffSize = 0;
    std::size_t fileSize = 0;
    std::vector<float> samples; // interleaved
};

std::uint32_t rd32(const std::vector<char>& b, std::size_t p) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(static_cast<unsigned char>(b[p + i])) << (8 * i);
    return v;
}
std::uint16_t rd16(const std::vector<char>& b, std::size_t p) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(b[p]) |
                                      (static_cast<unsigned char>(b[p + 1]) << 8));
}

WavData readWav(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<char> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    WavData w;
    w.fileSize = b.size();
    REQUIRE(b.size() >= 44);
    REQUIRE(std::memcmp(b.data(), "RIFF", 4) == 0);
    REQUIRE(std::memcmp(b.data() + 8, "WAVE", 4) == 0);
    w.riffSize = rd32(b, 4);
    std::size_t pos = 12;
    bool gotData = false;
    while (pos + 8 <= b.size()) {
        const std::uint32_t size = rd32(b, pos + 4);
        if (std::memcmp(b.data() + pos, "fmt ", 4) == 0) {
            w.format = rd16(b, pos + 8);
            w.channels = rd16(b, pos + 10);
            w.rate = static_cast<int>(rd32(b, pos + 12));
            w.bits = rd16(b, pos + 22);
        } else if (std::memcmp(b.data() + pos, "data", 4) == 0) {
            w.dataBytes = size;
            const std::size_t start = pos + 8;
            const int bytes = w.bits / 8;
            for (std::size_t i = 0; i + bytes <= size; i += static_cast<std::size_t>(bytes)) {
                if (w.format == 3) {
                    std::uint32_t u = rd32(b, start + i);
                    float f;
                    std::memcpy(&f, &u, 4);
                    w.samples.push_back(f);
                } else {
                    std::int32_t v = static_cast<std::int32_t>(
                        static_cast<unsigned char>(b[start + i]) |
                        (static_cast<unsigned char>(b[start + i + 1]) << 8) |
                        (static_cast<unsigned char>(b[start + i + 2]) << 16));
                    if (v & 0x800000) v -= 0x1000000;
                    w.samples.push_back(static_cast<float>(v) / 8388607.0f);
                }
            }
            gotData = true;
            // Declared sizes must match the file (including pad byte).
            REQUIRE(start + size + (size & 1u) == b.size());
            REQUIRE(w.riffSize + 8 == b.size());
            break;
        }
        pos += 8 + size + (size & 1u);
    }
    REQUIRE(gotData);
    return w;
}

fs::path tempDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("pluginrack_rec_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

std::string folderStampAt(std::time_t t) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    return takeFolderName(local);
}

std::string readText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<float> ramp(int n, float scale = 1.0f) {
    std::vector<float> v(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) v[static_cast<std::size_t>(i)] = scale * (static_cast<float>(i % 200) - 100.0f) / 128.0f;
    return v;
}

} // namespace

TEST_CASE("ring preserves order across many wraparounds") {
    BlockRing ring;
    ring.allocate(4, 8, 1);
    float next = 0.0f;
    float expect = 0.0f;
    for (int round = 0; round < 50; ++round) {
        for (int k = 0; k < 3; ++k) {
            float block[8];
            for (float& s : block) s = next++;
            REQUIRE(ring.push(block, 8));
        }
        for (int k = 0; k < 3; ++k) {
            BlockRing::Block b;
            REQUIRE(ring.peek(b));
            REQUIRE(b.frames == 8);
            REQUIRE(b.gapBefore == 0);
            for (int i = 0; i < 8; ++i) REQUIRE(b.samples[i] == expect++);
            ring.release();
        }
        BlockRing::Block none;
        REQUIRE_FALSE(ring.peek(none));
    }
    REQUIRE(ring.droppedFrames() == 0);
}

TEST_CASE("ring counts dropped frames and reports the gap on the next block") {
    BlockRing ring;
    ring.allocate(2, 8, 1);
    float block[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    REQUIRE(ring.push(block, 8));
    REQUIRE(ring.push(block, 8));
    REQUIRE_FALSE(ring.push(block, 5));
    REQUIRE_FALSE(ring.push(block, 3));
    REQUIRE(ring.droppedFrames() == 8);
    BlockRing::Block b;
    REQUIRE(ring.peek(b));
    ring.release();
    REQUIRE(ring.push(block, 8));
    REQUIRE(ring.peek(b));
    REQUIRE(b.gapBefore == 0);
    ring.release();
    REQUIRE(ring.peek(b));
    REQUIRE(b.gapBefore == 8);
    REQUIRE(ring.droppedFrames() == 8);
}

TEST_CASE("streaming WAV 24-bit reads back with correct header and samples") {
    const auto dir = tempDir("wav24");
    const auto path = (dir / "a.wav").string();
    const auto in = ramp(1001 * 2);
    {
        StreamingWavWriter w;
        REQUIRE(w.open(path, 2, 44100, WavSampleFormat::Pcm24));
        REQUIRE(fs::exists(path + ".part"));
        REQUIRE_FALSE(fs::exists(path));
        REQUIRE(w.append({in.data(), 600}));
        REQUIRE(w.append({in.data() + 600, in.size() - 600}));
        REQUIRE(w.finalize());
        REQUIRE_FALSE(fs::exists(path + ".part"));
    }
    const WavData r = readWav(path);
    REQUIRE(r.channels == 2);
    REQUIRE(r.rate == 44100);
    REQUIRE(r.bits == 24);
    REQUIRE(r.format == 1);
    REQUIRE(r.dataBytes == 1001u * 2u * 3u);
    REQUIRE(r.samples.size() == in.size());
    for (std::size_t i = 0; i < in.size(); ++i) REQUIRE(r.samples[i] == Catch::Approx(in[i]).margin(1.0 / 8388607.0));
    fs::remove_all(dir);
}

TEST_CASE("streaming WAV odd-sized 24-bit mono data is padded and float is exact") {
    const auto dir = tempDir("wavodd");
    {
        StreamingWavWriter w;
        REQUIRE(w.open((dir / "m.wav").string(), 1, 48000, WavSampleFormat::Pcm24));
        const auto in = ramp(3);
        REQUIRE(w.append(in));
        REQUIRE(w.finalize());
        const WavData r = readWav(dir / "m.wav");
        REQUIRE(r.dataBytes == 9);
        REQUIRE(r.samples.size() == 3);
    }
    {
        StreamingWavWriter w;
        std::vector<float> in = ramp(500);
        in[7] = 1.5f; // float keeps overs
        REQUIRE(w.open((dir / "f.wav").string(), 1, 96000, WavSampleFormat::Float32));
        REQUIRE(w.append(in));
        REQUIRE(w.finalize());
        const WavData r = readWav(dir / "f.wav");
        REQUIRE(r.format == 3);
        REQUIRE(r.bits == 32);
        REQUIRE(r.rate == 96000);
        REQUIRE(r.samples == in);
    }
    fs::remove_all(dir);
}

TEST_CASE("streaming WAV enforces a small size limit without partial appends") {
    const auto dir = tempDir("wavlimit");
    const auto path = (dir / "lim.wav").string();
    {
        StreamingWavWriter w;
        REQUIRE(w.open(path, 1, 48000, WavSampleFormat::Pcm24, 30));
        const auto first = ramp(6);
        const auto second = ramp(4);
        REQUIRE(w.append(first));
        REQUIRE(w.append(second));
        const float extra[] = {0.25f};
        REQUIRE_FALSE(w.append(extra));
        REQUIRE_FALSE(w.lastError().empty());
        REQUIRE(w.framesWritten() == 10);
        REQUIRE(w.finalize());
    }
    const WavData r = readWav(path);
    REQUIRE(r.dataBytes == 30);
    REQUIRE(r.samples.size() == 10);

    const auto floatPath = (dir / "limf.wav").string();
    {
        StreamingWavWriter w;
        REQUIRE(w.open(floatPath, 1, 48000, WavSampleFormat::Float32, 8));
        const std::vector<float> tooBig(3, 0.5f); // 12 bytes > 8
        REQUIRE_FALSE(w.append(tooBig));
        REQUIRE(w.framesWritten() == 0);
        const std::vector<float> fits(2, 0.5f); // 8 bytes
        REQUIRE(w.append(fits));
        REQUIRE(w.finalize());
    }
    const WavData r2 = readWav(floatPath);
    REQUIRE(r2.dataBytes == 8);
    REQUIRE(r2.samples.size() == 2);
    fs::remove_all(dir);
}

TEST_CASE("streaming WAV refuses to clobber an existing .part or destination") {
    const auto dir = tempDir("wavclobber");
    const fs::path tempBlocker = dir / "a.wav.part";
    {
        std::ofstream out(tempBlocker, std::ios::binary);
        out << "existing part";
    }
    {
        StreamingWavWriter w;
        REQUIRE_FALSE(w.open((dir / "a.wav").string(), 1, 48000, WavSampleFormat::Pcm24));
        REQUIRE_FALSE(w.lastError().empty());
    }
    REQUIRE(fs::file_size(tempBlocker) == 13u);
    {
        std::ifstream in(tempBlocker, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(text == "existing part");
    }

    const fs::path lateDestination = dir / "late.wav";
    {
        StreamingWavWriter w;
        REQUIRE(w.open(lateDestination.string(), 1, 48000, WavSampleFormat::Pcm24));
        const auto in = ramp(4);
        REQUIRE(w.append(in));
        {
            std::ofstream out(lateDestination, std::ios::binary);
            out << "original";
        }
        REQUIRE_FALSE(w.finalize());
        REQUIRE_FALSE(w.lastError().empty());
    }
    {
        std::ifstream in(lateDestination, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(text == "original");
    }
    REQUIRE(fs::exists(dir / "late.wav.part"));
    fs::remove_all(dir);
}

TEST_CASE("concurrent streaming writers cannot both create the same path") {
    const auto dir = tempDir("wavrace");
    for (int round = 0; round < 16; ++round) {
        const auto path = (dir / ("race" + std::to_string(round) + ".wav")).string();
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> attempted{0};
        std::atomic<int> opened{0};
        std::atomic<bool> failed{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&, t] {
                StreamingWavWriter w;
                ready.fetch_add(1);
                while (!go.load()) std::this_thread::yield();
                const bool won = w.open(path, 1, 48000, WavSampleFormat::Float32);
                if (won) opened.fetch_add(1);
                attempted.fetch_add(1);
                while (attempted.load() < 2) std::this_thread::yield();
                if (!won) return;
                const std::vector<float> data(16, t == 0 ? 0.25f : -0.25f);
                if (!w.append(data) || !w.finalize()) failed.store(true);
            });
        }
        while (ready.load() < 2) std::this_thread::yield();
        go.store(true);
        for (auto& thread : threads) thread.join();
        REQUIRE(opened.load() == 1);
        REQUIRE_FALSE(failed.load());
        const WavData r = readWav(path);
        REQUIRE(r.samples.size() == 16u);
        for (const float s : r.samples) {
            REQUIRE((s == Catch::Approx(0.25f).margin(1e-6) ||
                     s == Catch::Approx(-0.25f).margin(1e-6)));
        }
    }
    fs::remove_all(dir);
}

TEST_CASE("unfinalized writer finalizes on destruction") {
    const auto dir = tempDir("dtor");
    {
        StreamingWavWriter w;
        REQUIRE(w.open((dir / "x.wav").string(), 1, 48000, WavSampleFormat::Pcm24));
        const auto in = ramp(64);
        REQUIRE(w.append(in));
    }
    REQUIRE(readWav(dir / "x.wav").samples.size() == 64);
    fs::remove_all(dir);
}

TEST_CASE("track names are sanitized") {
    REQUIRE(sanitizeTrackName("Kick/In") == "Kick_In");
    REQUIRE(sanitizeTrackName("a<b>c:d\"e|f?g*h\\i") == "a_b_c_d_e_f_g_h_i");
    REQUIRE(sanitizeTrackName("  ..vox.. ") == "vox");
    REQUIRE(sanitizeTrackName("") == "track");
    REQUIRE(sanitizeTrackName("...") == "track");
    REQUIRE(sanitizeTrackName("CON") == "_CON");
    REQUIRE(sanitizeTrackName("lpt3") == "_lpt3");
    REQUIRE(sanitizeTrackName("Com10") == "Com10");
    REQUIRE(sanitizeTrackName(std::string("a\tb\nc")) == "a_b_c");
    const std::string longName(200, 'x');
    REQUIRE(sanitizeTrackName(longName).size() == 64);
    // Never cut inside a multibyte character: 63 ASCII bytes then 2-byte chars.
    const std::string utf = std::string(63, 'a') + "\xC3\xA9\xC3\xA9";
    REQUIRE(sanitizeTrackName(utf) == std::string(63, 'a'));
}

TEST_CASE("duplicate names are de-duplicated case-insensitively") {
    const auto u = uniqueTrackNames({"Vocal", "vocal", "VOCAL", "Vocal_2", "Gtr"});
    REQUIRE(u.size() == 5);
    REQUIRE(u[0] == "Vocal");
    REQUIRE(u[1] == "vocal_2");
    REQUIRE(u[2] == "VOCAL_3");
    REQUIRE(u[3] == "Vocal_2_2");
    REQUIRE(u[4] == "Gtr");
    const auto v = uniqueTrackNames({"a/b", "a:b"});
    REQUIRE(v[0] == "a_b");
    REQUIRE(v[1] == "a_b_2");
}

TEST_CASE("take folder name and size estimate") {
    std::tm t{};
    t.tm_year = 2026 - 1900;
    t.tm_mon = 11;
    t.tm_mday = 5;
    t.tm_hour = 9;
    t.tm_min = 3;
    t.tm_sec = 7;
    REQUIRE(takeFolderName(t) == "20261205_090307");
    REQUIRE(estimateBytesPerHour(48000, WavSampleFormat::Pcm24, 1) == 518400000ull);
    REQUIRE(estimateBytesPerHour(48000, WavSampleFormat::Float32, 2) == 1382400000ull);
}

TEST_CASE("recorder writes aligned tracks and keeps its track list fixed") {
    const auto dir = tempDir("take");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Kick", 1},
        {RecordSourceKind::Channel, 2, "Kick", 2},
        {RecordSourceKind::Output, 9, "Main/Out", 2},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 128, {WavSampleFormat::Float32, RecordTapPoint::PreFader}, 1700000000);
    REQUIRE(res.ok);
    REQUIRE(fs::is_directory(res.folder));
    REQUIRE(fs::path(res.folder).parent_path() == dir);
    REQUIRE(rec.isRecording());
    REQUIRE(rec.trackCount() == 3);
    REQUIRE(rec.trackIndexFor(RecordSourceKind::Channel, 3) == -1);

    const int blocks = 40;
    const int frames = 100;
    std::vector<float> a = ramp(blocks * frames, 0.5f);
    std::vector<float> b = ramp(blocks * frames, -0.25f);
    for (int k = 0; k < blocks; ++k) {
        const std::size_t o = static_cast<std::size_t>(k * frames);
        rec.beginBlock(frames);
        rec.pushBlock(RecordSourceKind::Channel, 1, a.data() + o, nullptr, frames);
        rec.pushBlock(RecordSourceKind::Channel, 2, a.data() + o, b.data() + o, frames);
        rec.pushBlock(RecordSourceKind::Output, 9, b.data() + o, b.data() + o, frames);
        // A strip added mid-take is not part of the take.
        rec.pushBlock(RecordSourceKind::Channel, 3, a.data() + o, a.data() + o, frames);
        if (k % 8 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(rec.elapsedFrames() == static_cast<std::uint64_t>(blocks * frames));
    REQUIRE(rec.stop());
    REQUIRE_FALSE(rec.isRecording());
    REQUIRE(rec.droppedFrames() == 0);

    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(res.folder)) { (void)e; ++files; }
    REQUIRE(files == 4); // three WAVs and the take marker
    const WavData k1 = readWav(fs::path(res.folder) / "Kick.wav");
    const WavData k2 = readWav(fs::path(res.folder) / "Kick_2.wav");
    const WavData mo = readWav(fs::path(res.folder) / "Main_Out.wav");
    REQUIRE(k1.channels == 1);
    REQUIRE(k2.channels == 2);
    // Sample-for-sample alignment: same frame count, same content at each index.
    REQUIRE(k1.samples.size() == a.size());
    REQUIRE(k2.samples.size() == a.size() * 2);
    REQUIRE(mo.samples.size() == a.size() * 2);
    for (std::size_t i = 0; i < a.size(); ++i) {
        REQUIRE(k1.samples[i] == a[i]); // mono mixdown of identical L/R
        REQUIRE(k2.samples[i * 2] == a[i]);
        REQUIRE(k2.samples[i * 2 + 1] == b[i]);
        REQUIRE(mo.samples[i * 2 + 1] == b[i]);
    }
    fs::remove_all(dir);
}

TEST_CASE("a strip that is missing for a while keeps its place in the take") {
    // Two scenes switched during a take: strip 2 exists in only one of them.
    const auto dir = tempDir("absent");
    MultiTrackRecorder rec;
    const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                                {RecordSourceKind::Channel, 2, "b", 1}};
    const int frames = 100;
    const int blocks = 2000;
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Float32, RecordTapPoint::PreFader}, 1700000000);
    REQUIRE(res.ok);
    const auto present = [](int k) { return k < 20 || k >= 1500; };
    for (int k = 0; k < blocks; ++k) {
        const std::vector<float> block(static_cast<std::size_t>(frames), static_cast<float>(k + 1) / 4096.0f);
        rec.beginBlock(frames);
        rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, frames);
        if (present(k)) rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), nullptr, frames);
        if (k % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (k == 1400) {
            // The silence reaches the file while the strip is away, not in one
            // go when it returns or when the take ends.
            for (int wait = 0; wait < 400 && rec.trackBytesWritten(1) < 48000 * 4; ++wait)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            CHECK(rec.trackBytesWritten(1) >= 48000 * 4);
        }
    }
    CHECK(rec.elapsedFrames() == static_cast<std::uint64_t>(blocks * frames));
    CHECK(rec.droppedFrames() == 0);
    REQUIRE(rec.stop());
    const WavData a = readWav(fs::path(res.folder) / "a.wav");
    const WavData b = readWav(fs::path(res.folder) / "b.wav");
    REQUIRE(a.samples.size() == static_cast<std::size_t>(blocks * frames));
    REQUIRE(b.samples.size() == a.samples.size());
    int wrong = 0;
    for (std::size_t i = 0; i < b.samples.size(); ++i) {
        const float expected = present(static_cast<int>(i) / frames) ? a.samples[i] : 0.0f;
        if (b.samples[i] != expected) ++wrong;
    }
    CHECK(wrong == 0);
    fs::remove_all(dir);
}

TEST_CASE("a strip that is gone at the end of a take still gets a file of full length") {
    const auto dir = tempDir("gone");
    MultiTrackRecorder rec;
    const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                                {RecordSourceKind::Channel, 2, "b", 2}};
    const auto res = rec.start(dir.string(), specs, 48000, 128, {}, 1700000000);
    REQUIRE(res.ok);
    const std::vector<float> one(100, 0.5f);
    for (int k = 0; k < 700; ++k) {
        rec.beginBlock(100);
        rec.pushBlock(RecordSourceKind::Channel, 1, one.data(), nullptr, 100);
        if (k < 3) rec.pushBlock(RecordSourceKind::Channel, 2, one.data(), nullptr, 100);
    }
    REQUIRE(rec.stop());
    CHECK(readWav(fs::path(res.folder) / "a.wav").samples.size() == 70000);
    CHECK(readWav(fs::path(res.folder) / "b.wav").samples.size() == 140000);
    fs::remove_all(dir);
}

TEST_CASE("a take starts on the same block for every track") {
    // Record is pressed while the engine is in the middle of a block: strip 1 is
    // already done, strip 2 is not.
    const auto dir = tempDir("start");
    MultiTrackRecorder rec;
    const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                                {RecordSourceKind::Channel, 2, "b", 1}};
    for (int take = 0; take < 2; ++take) { // the second take must not inherit a block either
        rec.beginBlock(100);
        const auto res = rec.start(dir.string(), specs, 48000, 128,
                                   {WavSampleFormat::Float32, RecordTapPoint::PreFader}, 1700000000);
        REQUIRE(res.ok);
        const std::vector<float> early(100, 0.9f);
        rec.pushBlock(RecordSourceKind::Channel, 2, early.data(), nullptr, 100);
        for (int k = 0; k < 5; ++k) {
            const std::vector<float> block(100, static_cast<float>(k + 1) / 16.0f);
            rec.beginBlock(100);
            rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 100);
            rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), nullptr, 100);
        }
        rec.beginBlock(100); // stopped in the middle of the next one
        rec.pushBlock(RecordSourceKind::Channel, 1, early.data(), nullptr, 100);
        REQUIRE(rec.stop());
        const WavData a = readWav(fs::path(res.folder) / "a.wav");
        const WavData b = readWav(fs::path(res.folder) / "b.wav");
        REQUIRE(a.samples.size() == b.samples.size());
        REQUIRE(a.samples.size() == 600);
        CHECK(std::equal(a.samples.begin(), a.samples.begin() + 500, b.samples.begin()));
        CHECK(a.samples[0] == 1.0f / 16.0f);
    }
    fs::remove_all(dir);
}

TEST_CASE("a block that could not be rendered is silence on every track") {
    const auto dir = tempDir("missed");
    MultiTrackRecorder rec;
    const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                                {RecordSourceKind::Output, 2, "b", 1}};
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Float32, RecordTapPoint::PreFader}, 1700000000);
    REQUIRE(res.ok);
    const std::vector<float> one(100, 0.5f);
    for (int k = 0; k < 10; ++k) {
        if (k == 4) {
            rec.skipBlock(100);
            continue;
        }
        rec.beginBlock(100);
        rec.pushBlock(RecordSourceKind::Channel, 1, one.data(), nullptr, 100);
        rec.pushBlock(RecordSourceKind::Output, 2, one.data(), one.data(), 100);
    }
    REQUIRE(rec.stop());
    for (const char* name : {"a.wav", "b.wav"}) {
        const WavData w = readWav(fs::path(res.folder) / name);
        REQUIRE(w.samples.size() == 1000);
        for (std::size_t i = 0; i < w.samples.size(); ++i)
            if (w.samples[i] != (i / 100 == 4 ? 0.0f : 0.5f)) FAIL("wrong sample at " << i);
    }
    fs::remove_all(dir);
}

TEST_CASE("the ring holds its seconds of audio whatever the block size") {
    // The engine passes 8192 as the largest block but renders far smaller ones.
    // Three seconds pushed at once stand in for a disk that stalls that long.
    for (const int blockFrames : {128, 256, 480, 8192}) {
        CAPTURE(blockFrames);
        const auto dir = tempDir("stall" + std::to_string(blockFrames));
        MultiTrackRecorder rec;
        const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1}};
        const auto res = rec.start(dir.string(), specs, 48000, 8192, {}, 1700000000);
        REQUIRE(res.ok);
        const std::vector<float> one(static_cast<std::size_t>(blockFrames), 0.5f);
        const int blocks = 3 * 48000 / blockFrames;
        for (int k = 0; k < blocks; ++k) {
            rec.beginBlock(blockFrames);
            rec.pushBlock(RecordSourceKind::Channel, 1, one.data(), one.data(), blockFrames);
        CHECK(rec.droppedFrames() == 0);
        }
        REQUIRE(rec.stop());
        const WavData a = readWav(fs::path(res.folder) / "a.wav");
        REQUIRE(a.samples.size() == static_cast<std::size_t>(blocks * blockFrames));
        CHECK(std::count_if(a.samples.begin(), a.samples.end(),
                            [](float s) { return std::fabs(s - 0.5f) > 1.0e-3f; }) == 0);
        fs::remove_all(dir);
    }
}

TEST_CASE("overflowing rings keep tracks aligned with silence and report drops") {
    const auto dir = tempDir("drop");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                          {RecordSourceKind::Channel, 2, "b", 1}};
    // Tiny ring (8 slots minimum) and the writer is raced by a fast producer.
    const auto res = rec.start(dir.string(), specs, 48000, 64, {}, 1700000000, 0.0);
    REQUIRE(res.ok);
    const int blocks = 5000;
    std::vector<float> one(64, 0.5f);
    for (int k = 0; k < blocks; ++k) {
        rec.beginBlock(64);
        rec.pushBlock(RecordSourceKind::Channel, 1, one.data(), one.data(), 64);
        rec.pushBlock(RecordSourceKind::Channel, 2, one.data(), one.data(), 64);
    }
    REQUIRE(rec.stop());
    const WavData a = readWav(fs::path(res.folder) / "a.wav");
    const WavData b = readWav(fs::path(res.folder) / "b.wav");
    const std::size_t total = static_cast<std::size_t>(blocks) * 64;
    // Whatever was dropped was replaced by silence: lengths are exact.
    REQUIRE(a.samples.size() == total);
    REQUIRE(b.samples.size() == total);
    std::uint64_t zeros = 0;
    for (float s : a.samples) if (std::fabs(s) < 1e-6f) ++zeros;
    REQUIRE(zeros <= rec.droppedFrames(0) + 0u);
    REQUIRE(zeros + (total - zeros) == total);
    REQUIRE(rec.droppedFrames() == rec.droppedFrames(0) + rec.droppedFrames(1));
    fs::remove_all(dir);
}

TEST_CASE("recorder rolls all tracks over on a common frame boundary") {
    const auto dir = tempDir("roll");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Mono", 1},
        {RecordSourceKind::Channel, 2, "Stereo", 2},
    };
    // 384 bytes is 64 stereo 24-bit frames, the limiting track.
    const std::uint64_t limit = 384;
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Pcm24, RecordTapPoint::PreFader},
                               1700000000, 4.0, limit);
    REQUIRE(res.ok);
    const int total = 300;
    std::vector<float> mono(static_cast<std::size_t>(total));
    std::vector<float> left(static_cast<std::size_t>(total));
    std::vector<float> right(static_cast<std::size_t>(total));
    for (int i = 0; i < total; ++i) {
        mono[static_cast<std::size_t>(i)] = 0.001f * static_cast<float>(i + 1);
        left[static_cast<std::size_t>(i)] = -0.001f * static_cast<float>(i + 1);
        right[static_cast<std::size_t>(i)] = 0.0005f * static_cast<float>(i + 1);
    }
    for (int offset = 0; offset < total; offset += 60) {
        rec.beginBlock(60);
        rec.pushBlock(RecordSourceKind::Channel, 1, mono.data() + offset, nullptr, 60);
        rec.pushBlock(RecordSourceKind::Channel, 2, left.data() + offset, right.data() + offset, 60);
    }
    REQUIRE(rec.stop());
    REQUIRE_FALSE(rec.hadDiskError());
    REQUIRE(rec.lastError().empty());
    REQUIRE(rec.droppedFrames() == 0);
    REQUIRE(rec.elapsedFrames() == static_cast<std::uint64_t>(total));
    REQUIRE(rec.trackBytesWritten(0) == static_cast<std::uint64_t>(total) * 3u);
    REQUIRE(rec.trackBytesWritten(1) == static_cast<std::uint64_t>(total) * 2u * 3u);

    const int expected[5] = {64, 64, 64, 64, 44};
    for (int part = 1; part <= 5; ++part) {
        const std::string suffix = part == 1 ? std::string() : "_part" + std::to_string(part);
        const WavData mw = readWav(fs::path(res.folder) / ("Mono" + suffix + ".wav"));
        const WavData sw = readWav(fs::path(res.folder) / ("Stereo" + suffix + ".wav"));
        const int frames = expected[part - 1];
        REQUIRE(mw.samples.size() == static_cast<std::size_t>(frames));
        REQUIRE(sw.samples.size() == static_cast<std::size_t>(frames) * 2u);
        REQUIRE(mw.dataBytes == static_cast<std::uint32_t>(frames * 3));
        REQUIRE(sw.dataBytes == static_cast<std::uint32_t>(frames * 2 * 3));
        const int first = (part - 1) * 64;
        for (int i = 0; i < frames; ++i) {
            const int at = first + i;
            REQUIRE(mw.samples[static_cast<std::size_t>(i)] ==
                    Catch::Approx(mono[static_cast<std::size_t>(at)]).margin(1.0 / 8388607.0));
            REQUIRE(sw.samples[static_cast<std::size_t>(i * 2)] ==
                    Catch::Approx(left[static_cast<std::size_t>(at)]).margin(1.0 / 8388607.0));
            REQUIRE(sw.samples[static_cast<std::size_t>(i * 2 + 1)] ==
                    Catch::Approx(right[static_cast<std::size_t>(at)]).margin(1.0 / 8388607.0));
        }
    }
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(res.folder)) { (void)e; ++files; }
    REQUIRE(files == 11u); // ten WAVs and the take marker
    REQUIRE(verifyTakeFolder(fs::path(res.folder)));
    fs::remove_all(dir);
}

TEST_CASE("rollover part names do not collide with another track's name") {
    const auto dir = tempDir("rollname");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Kick", 1},
        {RecordSourceKind::Channel, 2, "Kick_part2", 1},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Pcm24, RecordTapPoint::PreFader},
                               1700000000, 4.0, 30); // 10 frames per part
    REQUIRE(res.ok);
    const auto names = rec.trackFileNames();
    REQUIRE(names.size() == 2);
    REQUIRE(names[0] == "Kick");
    REQUIRE(names[1] != "Kick_part2");
    std::vector<float> block(15, 0.25f);
    rec.beginBlock(15);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 15);
    rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), nullptr, 15);
    REQUIRE(rec.stop());
    const WavData k1 = readWav(fs::path(res.folder) / "Kick.wav");
    const WavData k2 = readWav(fs::path(res.folder) / "Kick_part2.wav");
    REQUIRE(k1.samples.size() == 10);
    REQUIRE(k2.samples.size() == 5);
    const WavData b1 = readWav(fs::path(res.folder) / (names[1] + ".wav"));
    const WavData b2 = readWav(fs::path(res.folder) / (names[1] + "_part2.wav"));
    REQUIRE(b1.samples.size() == 10);
    REQUIRE(b2.samples.size() == 5);
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(res.folder)) { (void)e; ++files; }
    REQUIRE(files == 5u); // four WAVs and the take marker
    REQUIRE(verifyTakeFolder(fs::path(res.folder)));
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE(takes[0].verified);
    REQUIRE(takes[0].trackCount == 2);
    fs::remove_all(dir);
}

TEST_CASE("ordinary part-like names are disambiguated case-insensitively and nested") {
    const auto dir = tempDir("reserve");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Kick", 1},
        {RecordSourceKind::Channel, 2, "Kick_Part2", 1},
        {RecordSourceKind::Channel, 3, "Kick_part2_part2", 1},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Pcm24, RecordTapPoint::PreFader},
                               1700000000, 4.0, 30); // 10 frames per part
    REQUIRE(res.ok);
    const auto names = rec.trackFileNames();
    REQUIRE(names.size() == 3);
    REQUIRE(names[0] == "Kick");
    for (const auto& name : names) {
        std::string lowerName = name;
        for (char& c : lowerName) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        std::string base;
        int part = 1;
        REQUIRE_FALSE(parseRecordingPartStem(lowerName, base, part));
    }
    REQUIRE(names[1] != "Kick_Part2");
    REQUIRE(names[2] != "Kick_part2_part2");
    std::vector<std::string> manifest;
    REQUIRE(readTakeManifest(fs::path(res.folder), manifest));
    REQUIRE(manifest.size() == 3);
    REQUIRE(manifest[0] == "Kick.wav");
    REQUIRE(manifest[1] == names[1] + ".wav");
    REQUIRE(manifest[2] == names[2] + ".wav");

    std::vector<float> block(15, 0.25f);
    rec.beginBlock(15);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 15);
    REQUIRE(rec.stop());
    REQUIRE_FALSE(rec.hadDiskError());
    const WavData k1 = readWav(fs::path(res.folder) / "Kick.wav");
    const WavData k2 = readWav(fs::path(res.folder) / "Kick_part2.wav");
    REQUIRE(k1.samples.size() == 10);
    REQUIRE(k2.samples.size() == 5);
    REQUIRE(verifyTakeFolder(fs::path(res.folder)));
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE(takes[0].verified);
    REQUIRE(takes[0].trackCount == 3);
    // Every track is as long as the take, so all three have a second part.
    REQUIRE(takes[0].tracks.size() == 6);
    bool sawRollover = false;
    for (const auto& track : takes[0].tracks) {
        if (track.name == "Kick_part2") {
            sawRollover = true;
            REQUIRE(track.baseName == "Kick");
            REQUIRE(track.part == 2);
            REQUIRE(track.partCount == 2);
        }
    }
    REQUIRE(sawRollover);
    fs::remove_all(dir);
}

TEST_CASE("rollover keeps audio when the take marker cannot be updated") {
    const auto dir = tempDir("markerfail");
    MultiTrackRecorder rec;
    const auto res = rec.start(dir.string(), {{RecordSourceKind::Channel, 1, "A", 1}}, 48000,
                               128, {WavSampleFormat::Pcm24, RecordTapPoint::PreFader},
                               1700000000, 4.0, 30); // 10 frames per part
    REQUIRE(res.ok);
    const fs::path folder = res.folder;
    REQUIRE(fs::create_directories(folder / (std::string(kTakeMarkerFile) + ".tmp")));
    std::vector<float> block(15, 0.25f);
    rec.beginBlock(15);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 15);
    REQUIRE_FALSE(rec.stop());
    REQUIRE(rec.hadDiskError());
    REQUIRE_FALSE(rec.trackFailed(0));
    REQUIRE(rec.lastError().find("marker") != std::string::npos);
    const WavData a1 = readWav(folder / "A.wav");
    const WavData a2 = readWav(folder / "A_part2.wav");
    REQUIRE(a1.samples.size() == 10);
    REQUIRE(a2.samples.size() == 5);
    std::vector<std::string> manifest;
    REQUIRE(readTakeManifest(folder, manifest));
    REQUIRE(manifest.size() == 1);
    REQUIRE(manifest[0] == "A.wav");
    const auto takes = scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE_FALSE(takes[0].verified);
    REQUIRE(takes[0].trackCount == 2);
    fs::remove_all(dir);
}

TEST_CASE("rollover through dropped-frame gaps keeps every part aligned") {
    const auto dir = tempDir("rollgap");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Mono", 1},
        {RecordSourceKind::Channel, 2, "Stereo", 2},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 64,
                               {WavSampleFormat::Float32, RecordTapPoint::PreFader},
                               1700000000, 0.0, 65536); // 8192 stereo float frames
    REQUIRE(res.ok);
    const int blockFrames = 64;
    std::vector<float> mono(blockFrames, 0.5f);
    std::vector<float> left(blockFrames, -0.25f);
    std::vector<float> right(blockFrames, 0.25f);
    int blocks = 0;
    while (rec.droppedFrames() == 0 && blocks < 5000) {
        rec.beginBlock(blockFrames);
        rec.pushBlock(RecordSourceKind::Channel, 1, mono.data(), nullptr, blockFrames);
        rec.pushBlock(RecordSourceKind::Channel, 2, left.data(), right.data(), blockFrames);
        ++blocks;
    }
    REQUIRE(rec.droppedFrames() > 0);
    while (blocks < 300) {
        rec.beginBlock(blockFrames);
        rec.pushBlock(RecordSourceKind::Channel, 1, mono.data(), nullptr, blockFrames);
        rec.pushBlock(RecordSourceKind::Channel, 2, left.data(), right.data(), blockFrames);
        ++blocks;
    }
    REQUIRE(rec.stop());
    REQUIRE_FALSE(rec.hadDiskError());
    const std::uint64_t total = static_cast<std::uint64_t>(blocks) * blockFrames;
    std::uint64_t monoFrames = 0;
    std::uint64_t stereoFrames = 0;
    std::uint64_t zeros = 0;
    int part = 1;
    for (;; ++part) {
        const std::string suffix = part == 1 ? std::string() : "_part" + std::to_string(part);
        const fs::path mPath = fs::path(res.folder) / ("Mono" + suffix + ".wav");
        const fs::path sPath = fs::path(res.folder) / ("Stereo" + suffix + ".wav");
        if (!fs::exists(mPath)) break;
        REQUIRE(fs::exists(sPath));
        const WavData mw = readWav(mPath);
        const WavData sw = readWav(sPath);
        const std::uint64_t frames = mw.samples.size();
        REQUIRE(frames <= 8192u);
        REQUIRE(sw.samples.size() == frames * 2u);
        for (const float s : mw.samples) if (std::fabs(s) < 1e-6f) ++zeros;
        monoFrames += frames;
        stereoFrames += frames;
    }
    REQUIRE(monoFrames == total);
    REQUIRE(stereoFrames == total);
    REQUIRE(zeros == rec.droppedFrames(0));
    REQUIRE(rec.trackBytesWritten(0) == total * 4u);
    REQUIRE(rec.trackBytesWritten(1) == total * 2u * 4u);
    fs::remove_all(dir);
}

TEST_CASE("rollover failures are reported and leave readable earlier parts") {
    const auto dir = tempDir("rollerr");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "A", 1},
        {RecordSourceKind::Channel, 2, "B", 1},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 128, {}, 1700000000, 4.0, 30);
    REQUIRE(res.ok);
    REQUIRE(fs::create_directories(fs::path(res.folder) / "A_part2.wav.part"));
    std::vector<float> block(10, 0.25f);
    rec.beginBlock(10);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 10);
    rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), nullptr, 10);
    rec.beginBlock(5);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 5);
    rec.pushBlock(RecordSourceKind::Channel, 2, block.data(), nullptr, 5);
    REQUIRE_FALSE(rec.stop());
    REQUIRE(rec.hadDiskError());
    REQUIRE(rec.trackFailed(0));
    REQUIRE_FALSE(rec.trackFailed(1));
    REQUIRE(rec.lastError().find("A_part2") != std::string::npos);
    const WavData a1 = readWav(fs::path(res.folder) / "A.wav");
    REQUIRE(a1.samples.size() == 10);
    const WavData b1 = readWav(fs::path(res.folder) / "B.wav");
    const WavData b2 = readWav(fs::path(res.folder) / "B_part2.wav");
    REQUIRE(b1.samples.size() == 10);
    REQUIRE(b2.samples.size() == 5);
    REQUIRE(rec.trackBytesWritten(0) == 10u * 3u);
    REQUIRE(rec.trackBytesWritten(1) == 15u * 3u);
    fs::remove_all(dir);
}

TEST_CASE("rollover leaves an existing .part file untouched and fails the track") {
    const auto dir = tempDir("rollpartclash");
    MultiTrackRecorder rec;
    const auto res = rec.start(dir.string(), {{RecordSourceKind::Channel, 1, "A", 1}},
                               48000, 128, {}, 1700000000, 4.0, 30); // 10 frames per part
    REQUIRE(res.ok);
    const fs::path blocker = fs::path(res.folder) / "A_part2.wav.part";
    {
        std::ofstream out(blocker, std::ios::binary);
        out << "keep this part";
    }
    std::vector<float> block(15, 0.25f);
    rec.beginBlock(15);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 15);
    REQUIRE_FALSE(rec.stop());
    REQUIRE(rec.hadDiskError());
    REQUIRE(rec.trackFailed(0));
    REQUIRE(rec.lastError().find("A_part2") != std::string::npos);
    {
        std::ifstream in(blocker, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(text == "keep this part");
    }
    REQUIRE_FALSE(fs::exists(fs::path(res.folder) / "A_part2.wav"));
    const WavData a1 = readWav(fs::path(res.folder) / "A.wav");
    REQUIRE(a1.samples.size() == 10);
    fs::remove_all(dir);
}

TEST_CASE("rollover leaves an existing WAV destination untouched and fails the track") {
    const auto dir = tempDir("rollwavclash");
    MultiTrackRecorder rec;
    const auto res = rec.start(dir.string(), {{RecordSourceKind::Channel, 1, "A", 1}},
                               48000, 128, {}, 1700000000, 4.0, 30); // 10 frames per part
    REQUIRE(res.ok);
    const fs::path blocker = fs::path(res.folder) / "A_part2.wav";
    {
        std::ofstream out(blocker, std::ios::binary);
        out << "original wav";
    }
    std::vector<float> block(15, 0.25f);
    rec.beginBlock(15);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 15);
    REQUIRE_FALSE(rec.stop());
    REQUIRE(rec.hadDiskError());
    REQUIRE(rec.trackFailed(0));
    REQUIRE(rec.lastError().find("A_part2") != std::string::npos);
    {
        std::ifstream in(blocker, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(text == "original wav");
    }
    REQUIRE_FALSE(fs::exists(fs::path(res.folder) / "A_part2.wav.part"));
    const WavData a1 = readWav(fs::path(res.folder) / "A.wav");
    REQUIRE(a1.samples.size() == 10);
    fs::remove_all(dir);
}

TEST_CASE("a failed finalize keeps the unfinished file and reports the real error") {
    const auto dir = tempDir("finerr");
    MultiTrackRecorder rec;
    const auto res = rec.start(dir.string(), {{RecordSourceKind::Channel, 1, "A", 1}},
                               48000, 128, {}, 1700000000);
    REQUIRE(res.ok);
    std::vector<float> block(4, 0.25f);
    rec.beginBlock(4);
    rec.pushBlock(RecordSourceKind::Channel, 1, block.data(), nullptr, 4);
    REQUIRE(fs::create_directories(fs::path(res.folder) / "A.wav"));
    REQUIRE_FALSE(rec.stop());
    REQUIRE(rec.hadDiskError());
    REQUIRE(rec.trackFailed(0));
    REQUIRE(rec.lastError().find("A.wav") != std::string::npos);
    REQUIRE(fs::exists(fs::path(res.folder) / "A.wav.part"));
    fs::remove_all(dir);
}

TEST_CASE("starting without tracks or into a clash picks a fresh folder") {
    const auto dir = tempDir("clash");
    MultiTrackRecorder rec;
    REQUIRE_FALSE(rec.start(dir.string(), {}, 48000, 64, {}, 1700000000).ok);
    std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1}};
    const auto first = rec.start(dir.string(), specs, 48000, 64, {}, 1700000000);
    REQUIRE(first.ok);
    REQUIRE_FALSE(rec.start(dir.string(), specs, 48000, 64, {}, 1700000000).ok);
    REQUIRE(rec.stop());
    const auto second = rec.start(dir.string(), specs, 48000, 64, {}, 1700000000);
    REQUIRE(second.ok);
    REQUIRE(first.folder != second.folder);
    REQUIRE(rec.stop());
    fs::remove_all(dir);
}

TEST_CASE("starting a take skips existing folders and files without touching them") {
    const auto dir = tempDir("exclusive");
    const std::time_t stamp = 1700000000;
    const std::string stem = folderStampAt(stamp);
    const fs::path first = dir / stem;
    fs::create_directories(first);
    {
        std::ofstream(first / "keep.wav", std::ios::binary) << "original";
    }
    const fs::path second = dir / (stem + "_2");
    {
        std::ofstream(second, std::ios::binary) << "file-original";
    }
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1}};
    const auto res = rec.start(dir.string(), specs, 48000, 64, {}, stamp);
    REQUIRE(res.ok);
    REQUIRE(fs::path(res.folder) == dir / (stem + "_3"));
    REQUIRE(rec.stop());
    REQUIRE(fs::is_directory(first));
    REQUIRE(readText(first / "keep.wav") == "original");
    REQUIRE(fs::is_regular_file(second));
    REQUIRE(readText(second) == "file-original");
    fs::remove_all(dir);
}

TEST_CASE("starting a take creates missing parents and fails safely on a file parent") {
    const auto dir = tempDir("parent");
    const fs::path nested = dir / "missing" / "takes";
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1}};
    const auto res = rec.start(nested.string(), specs, 48000, 64, {}, 1700000000);
    REQUIRE(res.ok);
    REQUIRE(fs::is_directory(nested));
    REQUIRE(fs::path(res.folder).parent_path() == nested);
    REQUIRE(rec.stop());

    const fs::path blocker = dir / "blocker";
    {
        std::ofstream(blocker, std::ios::binary) << "keep";
    }
    MultiTrackRecorder blocked;
    const auto failed = blocked.start(blocker.string(), specs, 48000, 64, {}, 1700000000);
    REQUIRE_FALSE(failed.ok);
    REQUIRE(fs::is_regular_file(blocker));
    REQUIRE(readText(blocker) == "keep");
    fs::remove_all(dir);
}

#ifdef _WIN32
TEST_CASE("a take that cannot start leaves nothing behind") {
    // The second file name makes the path too long for Windows, the first fits.
    const auto dir = tempDir("cleanup");
    std::string base = dir.string();
    while (base.size() < 215) base += "\\" + std::string(std::min<std::size_t>(40, 219 - base.size()), 'x');
    const std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "a", 1},
                                                {RecordSourceKind::Channel, 2, std::string(64, 'b'), 1}};
    MultiTrackRecorder rec;
    const auto res = rec.start(base, specs, 48000, 64, {}, 1700000000);
    REQUIRE_FALSE(res.ok);
    CHECK_FALSE(res.error.empty());
    CHECK_FALSE(rec.isRecording());
    REQUIRE(fs::is_directory(base));
    CHECK(fs::is_empty(base));
    fs::remove_all(dir);
}
#endif

TEST_CASE("mixer engine taps channels pre/post fader and output") {
    Scene scene;
    scene.schemaVersion = 1;
    scene.sampleRate = 48000;
    scene.bufferFrames = 128;
    Channel ch;
    ch.id = 1;
    ch.name = "c";
    ch.layout = ChannelLayout::Mono;
    ch.gainDb = -6.0206f; // half
    scene.channels.push_back(ch);
    Output out;
    out.id = 5;
    out.name = "o";
    scene.outputs.push_back(out);
    Route route;
    route.channelId = 1;
    route.outputId = 5;
    scene.routes.push_back(route);

    for (const RecordTapPoint tap : {RecordTapPoint::PreFader, RecordTapPoint::PostFader}) {
        const auto dir = tempDir("engine");
        MixerEngine engine;
        std::string error;
        REQUIRE(engine.prepare(scene, 128, &error));
        MultiTrackRecorder rec;
        std::vector<RecordTrackSpec> specs = {{RecordSourceKind::Channel, 1, "c", 1},
                                              {RecordSourceKind::Output, 5, "o", 2}};
        const auto res = rec.start(dir.string(), specs, 48000, 128, {WavSampleFormat::Float32, tap}, 1700000000);
        REQUIRE(res.ok);
        engine.setRecorder(&rec);
        std::vector<float> in(128, 0.5f), l(128), r(128);
        float* inPtr[1] = {in.data()};
        float* outPtr[2] = {l.data(), r.data()};
        AudioBlock inBlock{inPtr, 1, 128};
        AudioBlock outBlock{outPtr, 2, 128};
        for (int k = 0; k < 4; ++k) engine.render({&inBlock, 1}, {&outBlock, 1});
        engine.setRecorder(nullptr);
        REQUIRE(rec.stop());
        const WavData c = readWav(fs::path(res.folder) / "c.wav");
        const WavData o = readWav(fs::path(res.folder) / "o.wav");
        REQUIRE(c.samples.size() == 512);
        REQUIRE(o.samples.size() == 1024);
        const float expect = tap == RecordTapPoint::PreFader ? 0.5f : 0.25f * 0.70710678f; // half gain, centre pan law
        REQUIRE(c.samples[300] == Catch::Approx(expect).margin(0.002));
        // Output tap is the final post-fader mix regardless of the choice.
        REQUIRE(o.samples[600] == Catch::Approx(l[0]).margin(1e-6));
        fs::remove_all(dir);
    }
}

TEST_CASE("a take written by the recorder is listed by the recordings scanner") {
    const auto dir = tempDir("scanned_take");
    MultiTrackRecorder rec;
    std::vector<RecordTrackSpec> specs = {
        {RecordSourceKind::Channel, 1, "Channel 4", 1},
        {RecordSourceKind::Bus, 2, "BUS Bus 14", 2},
    };
    const auto res = rec.start(dir.string(), specs, 48000, 128,
                               {WavSampleFormat::Pcm24, RecordTapPoint::PreFader}, 1700000000);
    REQUIRE(res.ok);
    std::vector<float> a = ramp(4800, 0.5f);
    for (int k = 0; k < 48; ++k) {
        const std::size_t o = static_cast<std::size_t>(k * 100);
        rec.beginBlock(100);
        rec.pushBlock(RecordSourceKind::Channel, 1, a.data() + o, nullptr, 100);
        rec.pushBlock(RecordSourceKind::Bus, 2, a.data() + o, a.data() + o, 100);
    }
    REQUIRE(rec.stop());
    const auto takes = pluginrack::scanRecordings(dir);
    REQUIRE(takes.size() == 1);
    REQUIRE(takes[0].tracks.size() == 2);
    REQUIRE(takes[0].seconds > 0.09);
    fs::remove_all(dir);
}

TEST_CASE("the recordings scanner survives non-ASCII file and folder names") {
    const auto dir = tempDir("scanned_unicode");
    const auto odd = dir / fs::path(u8"\u30c6\u30b9\u30c8");  // Japanese folder
    fs::create_directories(odd);
    {
        std::ofstream(odd / fs::path(u8"\u6b4c.lrc")) << "lyrics";
        std::ofstream(odd / fs::path(u8"\u66f2.wav")) << "not a wav";
    }
    const auto take = dir / "20261215_035830";
    fs::create_directories(take);
    std::ofstream(take / "Channel 4.wav") << "x";
    const auto takes = pluginrack::scanRecordings(dir);
    REQUIRE_NOTHROW(takes.size());
    bool sawTake = false;
    for (const auto& t : takes) sawTake = sawTake || t.name == "20261215_035830";
    REQUIRE(sawTake);
    fs::remove_all(dir);
}

TEST_CASE("a take records into a folder and file with non-ASCII names") {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path base = fs::temp_directory_path() /
                          fs::path(u8"pluginrack_録音_José_") += std::to_string(stamp);
    const auto u8 = base.u8string();
    const std::string baseUtf8(reinterpret_cast<const char*>(u8.data()), u8.size());
    MultiTrackRecorder recorder;
    const auto started = recorder.start(baseUtf8,
                                        {{RecordSourceKind::Channel, 1,
                                          "\xE5\xA3\xB0 Jos\xC3\xA9", 1}},
                                        48000, 256, RecordFormat{}, std::time(nullptr));
    INFO(started.error);
    REQUIRE(started.ok);
    REQUIRE(recorder.stop());
    const auto takes = scanRecordings(base, nullptr);
    REQUIRE(takes.size() == 1);
    CHECK(takes[0].tracks.size() == 1);
    CHECK(takes[0].tracks[0].name == "\xE5\xA3\xB0 Jos\xC3\xA9");
    std::error_code ec;
    fs::remove_all(base, ec);
}
