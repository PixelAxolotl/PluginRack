#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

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
    REQUIRE(files == 3);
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
