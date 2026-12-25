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

// Name of the marker file written inside every take folder the app creates.
// Its first line is a version line; each further line lists one final WAV
// file name the app owns. Anything else in the folder makes it unverified.
inline constexpr const char* kTakeMarkerFile = ".pluginrack-take";

// Creates the marker for a new take folder with its final ".wav" file names.
// Returns false when the folder is missing or the marker cannot be written.
bool writeTakeMarker(const std::filesystem::path& takeFolder,
                     const std::vector<std::string>& fileNames);

// Adds one final ".wav" file name (for example a rollover part) to an
// existing take's marker. Returns false if the marker is missing, invalid or
// cannot be rewritten.
bool registerTakeFileName(const std::filesystem::path& takeFolder,
                          const std::string& fileName);

// True when the folder has a valid marker, holds only the marker and its
// registered WAV files (or their ".part" files), and has no subdirectories
// or reparse points. Legacy or mixed folders return false.
bool verifyTakeFolder(const std::filesystem::path& takeFolder);

// Reads the final WAV names registered in a take folder's marker. Returns
// false when the folder has no valid marker. Reads only the marker, never
// scans the folder.
bool readTakeManifest(const std::filesystem::path& takeFolder,
                      std::vector<std::string>& fileNames);

// Files that form the logical track selected by `file`, in play order.
// Grouping follows only names registered in the folder's marker: unmarked
// folders and unlisted files stay standalone. A later part resolves to part 1
// only when the base is listed, present and has the same format; otherwise it
// stays its own file. Reads the marker and candidate headers, never scans the
// folder.
std::vector<std::filesystem::path> logicalTrackFiles(const std::filesystem::path& file);

// First file of logicalTrackFiles(file): the canonical file that represents
// the whole playable track. Returns `file` when it stands alone.
std::filesystem::path canonicalTrackFile(const std::filesystem::path& file);

struct RecordedTake {
    std::filesystem::path folder;
    std::string name;        // folder name
    std::time_t startTime = 0; // from the folder name, else the folder's mtime
    std::vector<RecordedTrack> tracks; // sorted by logical track, then part
    double seconds = 0.0;      // longest logical track (parts summed)
    std::uint64_t sizeBytes = 0; // files in the take folder, marker excluded
    bool partial = false;      // any track is still a ".part" file
    bool verified = false;     // created by the app and unchanged: editable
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
// skipped. Each take carries `verified` for app-created, unchanged folders;
// legacy or mixed folders stay browsable with verified=false. Split parts
// group only when the folder's marker lists both the part and its base;
// legacy folders and unlisted files stay standalone. Newest first (ties
// broken by folder name, descending). `cancel` is polled between folders and
// files; a cancelled scan returns what it has.
// Blocking and filesystem-bound: call from a worker thread.
std::vector<RecordedTake> scanRecordings(const std::filesystem::path& baseFolder,
                                         const std::atomic<bool>* cancel = nullptr);

// "1:02:03" or "2:03" for a length in seconds.
std::string formatTakeLength(double seconds);
// "12.3 MB" style size.
std::string formatByteSize(std::uint64_t bytes);

} // namespace pluginrack
