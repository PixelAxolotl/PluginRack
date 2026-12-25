#include "pluginrack/RecordingScanner.h"

#include <algorithm>
#include <exception>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

namespace pluginrack {

namespace fs = std::filesystem;

namespace {

std::uint32_t rd32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint16_t rd16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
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

std::time_t fileTimeToTimeT(fs::file_time_type ft) {
    // Portable file_clock -> system_clock conversion (no clock_cast needed).
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         ft - fs::file_time_type::clock::now());
    return std::chrono::system_clock::to_time_t(sys);
}

} // namespace

WavFileInfo readWavFileInfo(const fs::path& file) {
    WavFileInfo info;
    std::error_code ec;
    const std::uint64_t fileSize = fs::file_size(file, ec);
    if (ec || fileSize < 44) return info;
    std::ifstream in(file, std::ios::binary);
    if (!in) return info;

    unsigned char head[12];
    if (!in.read(reinterpret_cast<char*>(head), 12)) return info;
    if (std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) return info;

    bool haveFmt = false;
    int formatTag = 0;
    int blockAlign = 0;
    std::uint64_t pos = 12;
    // Walk the chunks. Bounded so a corrupt file cannot loop for long.
    for (int guard = 0; guard < 64 && pos + 8 <= fileSize; ++guard) {
        unsigned char ch[8];
        in.seekg(static_cast<std::streamoff>(pos));
        if (!in.read(reinterpret_cast<char*>(ch), 8)) break;
        const std::uint64_t size = rd32(ch + 4);
        const std::uint64_t body = pos + 8;
        if (std::memcmp(ch, "fmt ", 4) == 0 && size >= 16 && body + 16 <= fileSize) {
            unsigned char f[16];
            if (!in.read(reinterpret_cast<char*>(f), 16)) break;
            formatTag = rd16(f);
            info.channels = rd16(f + 2);
            info.sampleRate = static_cast<int>(rd32(f + 4));
            blockAlign = rd16(f + 12);
            info.bitsPerSample = rd16(f + 14);
            if (formatTag == 0xFFFE && size >= 26 && body + 26 <= fileSize) {
                unsigned char x[10];
                if (in.read(reinterpret_cast<char*>(x), 10)) formatTag = rd16(x + 8); // sub-format
            }
            info.isFloat = formatTag == 3;
            haveFmt = true;
        } else if (std::memcmp(ch, "data", 4) == 0) {
            if (!haveFmt) return WavFileInfo{};
            const std::uint64_t present = fileSize > body ? fileSize - body : 0;
            // A file still being written (or cut short) has a placeholder or
            // oversized length: trust the bytes that are really there.
            info.dataBytes = (size == 0 || size > present) ? present : size;
            break;
        }
        pos = body + size + (size & 1u);
    }
    if (!haveFmt || (formatTag != 1 && formatTag != 3) || info.channels <= 0 ||
        info.sampleRate <= 0 || blockAlign <= 0) {
        return WavFileInfo{};
    }
    info.frames = info.dataBytes / static_cast<std::uint64_t>(blockAlign);
    info.valid = true;
    return info;
}

std::string recordingPartStem(const std::string& base, int part) {
    if (part <= 1) return base;
    return base + "_part" + std::to_string(part);
}

bool parseRecordingPartStem(const std::string& stem, std::string& base, int& part) {
    const std::size_t at = stem.rfind("_part");
    if (at == std::string::npos || at == 0 || at + 5 >= stem.size()) return false;
    const std::string digits = stem.substr(at + 5);
    if (digits.size() > 9 || digits[0] == '0') return false;
    int value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
    }
    if (value < 2) return false;
    base = stem.substr(0, at);
    part = value;
    return true;
}

bool parseTakeFolderName(const std::string& name, std::tm& localTime) {
    if (name.size() < 15 || name[8] != '_') return false;
    for (std::size_t i = 0; i < 15; ++i) {
        if (i == 8) continue;
        if (name[i] < '0' || name[i] > '9') return false;
    }
    if (name.size() > 15) {
        if (name[15] != '_' || name.size() == 16) return false;
        for (std::size_t i = 16; i < name.size(); ++i) {
            if (name[i] < '0' || name[i] > '9') return false;
        }
    }
    auto num = [&](std::size_t at, std::size_t len) {
        return std::stoi(name.substr(at, len));
    };
    const int year = num(0, 4), mon = num(4, 2), day = num(6, 2);
    const int hour = num(9, 2), min = num(11, 2), sec = num(13, 2);
    if (year < 1970 || mon < 1 || mon > 12 || day < 1 || day > 31 || hour > 23 || min > 59 ||
        sec > 60) {
        return false;
    }
    localTime = std::tm{};
    localTime.tm_year = year - 1900;
    localTime.tm_mon = mon - 1;
    localTime.tm_mday = day;
    localTime.tm_hour = hour;
    localTime.tm_min = min;
    localTime.tm_sec = sec;
    localTime.tm_isdst = -1;
    return true;
}

namespace {
// UTF-8 form of a path element. path::string() throws on Windows when the name
// holds characters the ANSI code page cannot represent (e.g. Japanese file names).
std::string utf8Name(const fs::path& p) {
    const auto u = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}
}  // namespace

std::vector<RecordedTake> scanRecordings(const fs::path& baseFolder,
                                         const std::atomic<bool>* cancel) {
    std::vector<RecordedTake> takes;
    std::error_code ec;
    if (baseFolder.empty() || !fs::is_directory(baseFolder, ec)) return takes;

    for (fs::directory_iterator it(baseFolder, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (isCancelled(cancel)) break;
        std::error_code entryEc;
        if (!it->is_directory(entryEc) || entryEc) continue;

        try {
        RecordedTake take;
        take.folder = it->path();
        take.name = utf8Name(take.folder);

        std::error_code innerEc;
        for (fs::directory_iterator f(take.folder, fs::directory_options::skip_permission_denied,
                                      innerEc),
             fend;
             !innerEc && f != fend; f.increment(innerEc)) {
            if (isCancelled(cancel)) break;
            std::error_code fileEc;
            if (!f->is_regular_file(fileEc) || fileEc) continue;
            const std::uint64_t size = f->file_size(fileEc);
            if (fileEc) continue;
            take.sizeBytes += size;
            const std::string fileName = utf8Name(f->path());
            const std::string lowered = lowerAscii(fileName);
            const bool isWav = endsWith(lowered, ".wav");
            const bool isPart = endsWith(lowered, ".wav.part");
            if (!isWav && !isPart) continue;
            RecordedTrack track;
            track.file = f->path();
            track.name = fileName.substr(0, fileName.size() - (isPart ? 9 : 4));
            track.sizeBytes = size;
            track.partial = isPart;
            track.info = readWavFileInfo(track.file);
            if (isPart) take.partial = true;
            take.tracks.push_back(std::move(track));
        }
        if (take.tracks.empty()) continue;

        // A "_partN" suffix is only a rollover part when the base file exists
        // in the same take; otherwise it is an ordinary track name.
        std::set<std::string> stems;
        std::map<std::string, std::string> stemDisplay;
        for (const auto& track : take.tracks) {
            const std::string key = lowerAscii(track.name);
            stems.insert(key);
            stemDisplay.emplace(key, track.name);
        }
        for (auto& track : take.tracks) {
            std::string base;
            int part = 1;
            if (parseRecordingPartStem(track.name, base, part) &&
                stems.count(lowerAscii(base)) != 0) {
                track.baseName = stemDisplay[lowerAscii(base)];
                track.part = part;
            } else {
                track.baseName = track.name;
                track.part = 1;
            }
        }
        std::sort(take.tracks.begin(), take.tracks.end(),
                  [](const RecordedTrack& a, const RecordedTrack& b) {
                      const std::string aBase = lowerAscii(a.baseName);
                      const std::string bBase = lowerAscii(b.baseName);
                      if (aBase != bBase) return aBase < bBase;
                      if (a.part != b.part) return a.part < b.part;
                      return lowerAscii(a.name) < lowerAscii(b.name);
                  });
        take.trackCount = 0;
        for (std::size_t begin = 0; begin < take.tracks.size();) {
            const std::string base = lowerAscii(take.tracks[begin].baseName);
            std::size_t groupEnd = begin;
            double logicalSeconds = 0.0;
            int maxPart = 1;
            while (groupEnd < take.tracks.size() &&
                   lowerAscii(take.tracks[groupEnd].baseName) == base) {
                const auto& track = take.tracks[groupEnd];
                if (track.info.valid) logicalSeconds += track.info.seconds();
                maxPart = std::max(maxPart, track.part);
                ++groupEnd;
            }
            for (std::size_t i = begin; i < groupEnd; ++i) take.tracks[i].partCount = maxPart;
            take.seconds = std::max(take.seconds, logicalSeconds);
            ++take.trackCount;
            begin = groupEnd;
        }
        std::tm parsed{};
        if (parseTakeFolderName(take.name, parsed)) {
            take.startTime = std::mktime(&parsed);
        } else {
            std::error_code timeEc;
            const auto ft = fs::last_write_time(take.folder, timeEc);
            take.startTime = timeEc ? 0 : fileTimeToTimeT(ft);
        }
        takes.push_back(std::move(take));
        } catch (const std::exception&) {
            // Skip a folder whose entries cannot be read; never abort the whole scan.
        }
    }

    std::sort(takes.begin(), takes.end(), [](const RecordedTake& a, const RecordedTake& b) {
        if (a.startTime != b.startTime) return a.startTime > b.startTime;
        return a.name > b.name;
    });
    return takes;
}

std::string formatTakeLength(double seconds) {
    const auto total = static_cast<long long>(seconds < 0.0 ? 0.0 : seconds);
    char buf[32];
    if (total >= 3600) {
        std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", total / 3600, (total / 60) % 60,
                      total % 60);
    } else {
        std::snprintf(buf, sizeof buf, "%lld:%02lld", total / 60, total % 60);
    }
    return buf;
}

std::string formatByteSize(std::uint64_t bytes) {
    char buf[32];
    const double b = static_cast<double>(bytes);
    if (bytes >= (1ull << 30)) std::snprintf(buf, sizeof buf, "%.2f GB", b / (1ull << 30));
    else if (bytes >= (1ull << 20)) std::snprintf(buf, sizeof buf, "%.1f MB", b / (1ull << 20));
    else if (bytes >= (1ull << 10)) std::snprintf(buf, sizeof buf, "%.0f KB", b / (1ull << 10));
    else std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(bytes));
    return buf;
}

} // namespace pluginrack
