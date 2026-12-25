#include "pluginrack/RecordingScanner.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <exception>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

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

bool sameWavFormat(const WavFileInfo& a, const WavFileInfo& b) {
    return a.valid && b.valid && a.channels == b.channels && a.sampleRate == b.sampleRate &&
           a.bitsPerSample == b.bitsPerSample && a.isFloat == b.isFloat;
}

std::time_t fileTimeToTimeT(fs::file_time_type ft) {
    // Portable file_clock -> system_clock conversion (no clock_cast needed).
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         ft - fs::file_time_type::clock::now());
    return std::chrono::system_clock::to_time_t(sys);
}

std::string utf8Name(const fs::path& p) {
    const auto u = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

bool isReparsePoint(const fs::path& p) {
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }
#endif
    std::error_code ec;
    return fs::is_symlink(fs::symlink_status(p, ec));
}

bool isUsableFolder(const fs::path& folder) {
    std::error_code ec;
    const auto st = fs::symlink_status(folder, ec);
    return !ec && fs::is_directory(st) && !isReparsePoint(folder);
}

constexpr const char* kTakeMarkerMagic = "pluginrack-take 1";

bool validTakeFileName(const std::string& name) {
    if (name.size() <= 4) return false;
    if (!endsWith(lowerAscii(name), ".wav")) return false;
    for (const unsigned char c : name) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    }
    return true;
}

void stripCarriageReturn(std::string& line) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
}

fs::path markerPath(const fs::path& takeFolder) {
    return takeFolder / fs::path(kTakeMarkerFile);
}

bool readTakeMarker(const fs::path& takeFolder, std::vector<std::string>& names) {
    names.clear();
    const fs::path marker = markerPath(takeFolder);
    std::error_code ec;
    if (isReparsePoint(marker)) return false;
    const auto st = fs::symlink_status(marker, ec);
    if (ec || !fs::is_regular_file(st)) return false;
    const auto size = fs::file_size(marker, ec);
    if (ec || size > (1u << 20)) return false;
    std::ifstream in(marker, std::ios::binary);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    stripCarriageReturn(line);
    if (line != kTakeMarkerMagic) return false;
    std::set<std::string> seen;
    while (std::getline(in, line)) {
        stripCarriageReturn(line);
        if (!validTakeFileName(line)) return false;
        if (!seen.insert(lowerAscii(line)).second) return false;
        names.push_back(line);
    }
    if (!in.eof()) return false;
    return !names.empty();
}

std::string markerContent(const std::vector<std::string>& names) {
    std::string text = kTakeMarkerMagic;
    text += "\n";
    for (const auto& name : names) {
        text += name;
        text += "\n";
    }
    return text;
}

// Creates `path` exclusively with the full contents. Any existing entry (file,
// directory or link) is left untouched and reported as failure; a partially
// written file we created is removed again.
bool writeExclusiveFile(const fs::path& path, const std::string& content) {
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    const char* p = content.data();
    std::size_t left = content.size();
    while (ok && left > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 20));
        DWORD wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, nullptr) || wrote != chunk) {
            ok = false;
        } else {
            p += wrote;
            left -= wrote;
        }
    }
    if (ok && !FlushFileBuffers(h)) ok = false;
    if (!CloseHandle(h)) ok = false;
    if (!ok) {
        std::error_code ec;
        fs::remove(path, ec);
    }
    return ok;
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    bool ok = true;
    const char* p = content.data();
    std::size_t left = content.size();
    while (ok && left > 0) {
        const ssize_t wrote = ::write(fd, p, left);
        if (wrote < 0) {
            if (errno != EINTR) ok = false;
        } else if (wrote == 0) {
            ok = false;
        } else {
            p += wrote;
            left -= static_cast<std::size_t>(wrote);
        }
    }
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        std::error_code ec;
        fs::remove(path, ec);
    }
    return ok;
#endif
}

bool replaceFileAtomically(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

bool replaceTakeMarker(const fs::path& takeFolder, const std::vector<std::string>& names) {
    const fs::path temp = takeFolder / fs::path(std::string(kTakeMarkerFile) + ".tmp");
    if (!writeExclusiveFile(temp, markerContent(names))) return false;
    if (!replaceFileAtomically(temp, markerPath(takeFolder))) {
        std::error_code ec;
        fs::remove(temp, ec);
        return false;
    }
    return true;
}

} // namespace

bool writeTakeMarker(const fs::path& takeFolder, const std::vector<std::string>& fileNames) {
    if (!isUsableFolder(takeFolder) || fileNames.empty()) return false;
    std::set<std::string> seen;
    for (const auto& name : fileNames) {
        if (!validTakeFileName(name)) return false;
        if (!seen.insert(lowerAscii(name)).second) return false;
    }
    return writeExclusiveFile(markerPath(takeFolder), markerContent(fileNames));
}

bool registerTakeFileName(const fs::path& takeFolder, const std::string& fileName) {
    if (!isUsableFolder(takeFolder) || !validTakeFileName(fileName)) return false;
    std::vector<std::string> names;
    if (!readTakeMarker(takeFolder, names)) return false;
    const std::string key = lowerAscii(fileName);
    for (const auto& name : names) {
        if (lowerAscii(name) == key) return true;
    }
    names.push_back(fileName);
    return replaceTakeMarker(takeFolder, names);
}

bool readTakeManifest(const fs::path& takeFolder, std::vector<std::string>& fileNames) {
    if (!isUsableFolder(takeFolder)) return false;
    return readTakeMarker(takeFolder, fileNames);
}

bool verifyTakeFolder(const fs::path& takeFolder) {
    if (!isUsableFolder(takeFolder)) return false;
    std::vector<std::string> names;
    if (!readTakeMarker(takeFolder, names)) return false;
    std::set<std::string> expected;
    for (const auto& name : names) expected.insert(lowerAscii(name));

    bool sawMarker = false;
    std::set<std::string> found;
    std::error_code ec;
    for (fs::directory_iterator it(takeFolder, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        const fs::path entryPath = it->path();
        if (isReparsePoint(entryPath)) return false;
        std::error_code typeEc;
        if (it->is_directory(typeEc) || typeEc) return false;
        typeEc.clear();
        if (!it->is_regular_file(typeEc) || typeEc) return false;
        const std::string name = utf8Name(entryPath);
        if (name == kTakeMarkerFile) {
            sawMarker = true;
            continue;
        }
        const std::string lowered = lowerAscii(name);
        std::string finalName;
        if (endsWith(lowered, ".wav.part")) {
            finalName = name.substr(0, name.size() - 5);
        } else if (endsWith(lowered, ".wav")) {
            finalName = name;
        } else {
            return false;
        }
        const std::string key = lowerAscii(finalName);
        if (expected.count(key) == 0) return false;
        if (!found.insert(key).second) return false;
    }
    if (ec) return false;
    return sawMarker && found.size() == expected.size();
}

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

std::vector<fs::path> logicalTrackFiles(const fs::path& file) {
    const std::vector<fs::path> standalone{file};
    std::error_code ec;
    if (file.empty() || !fs::is_regular_file(file, ec) || ec) return standalone;
    const fs::path folder = file.parent_path();
    std::vector<std::string> manifest;
    if (!readTakeManifest(folder, manifest)) return standalone;
    std::set<std::string> listed;
    for (const auto& name : manifest) listed.insert(lowerAscii(name));

    const std::string ext = utf8String(file.extension());
    const std::string stem = utf8String(file.stem());
    const auto isListed = [&](const std::string& candidateStem) {
        return listed.count(lowerAscii(candidateStem + ext)) != 0;
    };
    if (!isListed(stem)) return standalone;

    const WavFileInfo selectedInfo = readWavFileInfo(file);
    std::string baseStem = stem;
    int selectedPart = 1;
    std::string parsedBase;
    if (parseRecordingPartStem(stem, parsedBase, selectedPart)) {
        const fs::path basePath = folder / utf8Path(recordingPartStem(parsedBase, 1) + ext);
        std::error_code baseEc;
        const bool baseReady = isListed(parsedBase) &&
                               fs::is_regular_file(basePath, baseEc) && !baseEc &&
                               sameWavFormat(readWavFileInfo(basePath), selectedInfo);
        if (!baseReady) return standalone;
        baseStem = parsedBase;
    }

    std::vector<fs::path> sequence;
    bool reachedSelected = selectedPart <= 1;
    for (int part = 1; part < 100000; ++part) {
        const std::string candidateStem = recordingPartStem(baseStem, part);
        if (!isListed(candidateStem)) break;
        const fs::path candidate = folder / utf8Path(candidateStem + ext);
        std::error_code candidateEc;
        if (!fs::is_regular_file(candidate, candidateEc) || candidateEc) break;
        if (part > 1 && !sameWavFormat(readWavFileInfo(candidate), selectedInfo)) break;
        sequence.push_back(candidate);
        if (part == selectedPart) reachedSelected = true;
    }
    if (!reachedSelected || sequence.empty()) return standalone;
    return sequence;
}

fs::path canonicalTrackFile(const fs::path& file) {
    const auto files = logicalTrackFiles(file);
    return files.empty() ? file : files.front();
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
            const std::string fileName = utf8Name(f->path());
            if (fileName == kTakeMarkerFile) continue;
            const std::uint64_t size = f->file_size(fileEc);
            if (fileEc) continue;
            take.sizeBytes += size;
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

        // Group "_partN" only when the marker registers both files; legacy
        // folders and unlisted files stay standalone.
        std::vector<std::string> manifestNames;
        std::set<std::string> manifest;
        if (readTakeManifest(take.folder, manifestNames)) {
            for (const auto& name : manifestNames) manifest.insert(lowerAscii(name));
        }
        const auto listedStem = [&](const std::string& stem) {
            return manifest.count(lowerAscii(stem + ".wav")) != 0;
        };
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
            if (listedStem(track.name) && parseRecordingPartStem(track.name, base, part) &&
                listedStem(base) && stems.count(lowerAscii(base)) != 0) {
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
        take.verified = verifyTakeFolder(take.folder);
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
