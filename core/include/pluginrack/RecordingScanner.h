#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace pluginrack {

// What the header of one WAV file says. Tolerant of files that are still
// being written (a ".part" file carries placeholder chunk sizes) and of
// truncated files: the data size is clamped to the bytes actually present.
struct WavFileInfo {
    bool valid = false;
    int channels = 0;
    int sampleRate = 0;
    int bitsPerSample = 0;
    bool isFloat = false;
    std::uint64_t frames = 0;
    std::uint64_t dataBytes = 0;
    double seconds() const noexcept {
        return sampleRate > 0 ? static_cast<double>(frames) / sampleRate : 0.0;
    }
};

// Reads only the header chunks, never the sample data. Returns valid=false
// for a missing, empty, non-WAV or unsupported file.
WavFileInfo readWavFileInfo(const std::filesystem::path& file);

struct RecordedTrack {
    std::filesystem::path file;
    std::string name;      // file name without ".wav" / ".wav.part"
    std::string baseName;  // logical track name, without the part suffix
    int part = 1;          // 1-based part number; 1 when not split
    int partCount = 1;     // parts belonging to the same logical track
    WavFileInfo info;
    std::uint64_t sizeBytes = 0;
    bool partial = false; // still a ".part" file: being recorded or interrupted
};

struct RecordedTake {
    std::filesystem::path folder;
    std::string name;        // folder name
    std::time_t startTime = 0; // from the folder name, else the folder's mtime
    std::vector<RecordedTrack> tracks; // sorted by logical track, then part
    double seconds = 0.0;      // longest logical track (parts summed)
    std::uint64_t sizeBytes = 0; // every file in the take folder
    bool partial = false;      // any track is still a ".part" file
    std::size_t trackCount = 0; // distinct logical tracks
};

// "Kick" + 1 -> "Kick"; "Kick" + 2 -> "Kick_part2". Part 1 keeps the
// ordinary file name; later parts split at a common frame boundary.
std::string recordingPartStem(const std::string& base, int part);
// Splits "<base>_part<N>" (N >= 2) into base and part. Returns false for
// ordinary stems.
bool parseRecordingPartStem(const std::string& stem, std::string& base, int& part);

// "yyyymmdd_hhmmss" with an optional "_N" collision suffix, as written by
// takeFolderName(). Returns false for any other name.
bool parseTakeFolderName(const std::string& name, std::tm& localTime);

// Scans `baseFolder` for take folders: every direct sub-folder that holds at
// least one ".wav" or ".wav.part" file. Unreadable files are listed with
// info.valid=false rather than aborting the scan; unrelated folders are
// skipped. Newest first (ties broken by folder name, descending). `cancel`
// is polled between folders and files; a cancelled scan returns what it has.
// Blocking and filesystem-bound: call from a worker thread.
std::vector<RecordedTake> scanRecordings(const std::filesystem::path& baseFolder,
                                         const std::atomic<bool>* cancel = nullptr);

// "1:02:03" or "2:03" for a length in seconds.
std::string formatTakeLength(double seconds);
// "12.3 MB" style size.
std::string formatByteSize(std::uint64_t bytes);

} // namespace pluginrack
