#pragma once

// Named shared-memory section for the plugin host audio block.
//
// Windows keeps a pagefile-backed section's *name* resolvable only while a
// handle to it is open. A mapped view alone is not enough: after the last
// handle closes, OpenFileMapping by name fails with ERROR_FILE_NOT_FOUND even
// though the view is still mapped and usable. The owner must therefore hold
// the create handle for as long as another process needs to open the name.
//
// This is deliberately free of JUCE so it can be covered by the core test
// binary; RestrictedHost owns the app-side instance and runHost owns the
// host-side one.

#include <cstddef>

#ifdef _WIN32
// See NamedEvent.h: keep the min/max macros out of headers that are included
// next to core code using std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace pluginHostIpc {

class NamedSection {
public:
    NamedSection() = default;
    ~NamedSection() { close(); }

    NamedSection(const NamedSection&) = delete;
    NamedSection& operator=(const NamedSection&) = delete;

    // Creates and maps the section. The caller must keep this object alive
    // for as long as the name must remain openable by the host.
    bool create(const wchar_t* name, std::size_t bytes) {
        close();
        mapping = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                       PAGE_READWRITE | SEC_COMMIT, 0,
                                       static_cast<DWORD>(bytes), name);
        lastError = ::GetLastError();
        if (mapping == nullptr) return false;

        view = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
        lastError = ::GetLastError();
        if (view == nullptr) {
            ::CloseHandle(mapping);
            mapping = nullptr;
            return false;
        }
        sectionSize = bytes;
        // Keep `mapping` open: the name is only resolvable while a handle to
        // the section exists, even though the view already references it.
        return true;
    }

    // Opens and maps an existing section by name. The opened handle is kept
    // open so the name cannot vanish underneath a second opener.
    bool open(const wchar_t* name, std::size_t bytes) {
        close();
        mapping = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        lastError = ::GetLastError();
        if (mapping == nullptr) return false;

        view = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
        lastError = ::GetLastError();
        if (view == nullptr) {
            ::CloseHandle(mapping);
            mapping = nullptr;
            return false;
        }
        sectionSize = bytes;
        return true;
    }

    bool isOpen() const { return view != nullptr; }
    void* data() const { return view; }
    unsigned long error() const { return lastError; }

    void close() {
        if (view != nullptr) {
            ::UnmapViewOfFile(view);
            view = nullptr;
        }
        if (mapping != nullptr) {
            ::CloseHandle(mapping);
            mapping = nullptr;
        }
        sectionSize = 0;
    }

private:
    HANDLE mapping = nullptr;
    void* view = nullptr;
    std::size_t sectionSize = 0;
    unsigned long lastError = 0;
};

} // namespace pluginHostIpc

#else // !_WIN32
// POSIX: a named shared-memory region (shm_open + mmap). The creating handle
// owns the name and unlinks it on close, so, as on Windows, the name stays
// resolvable exactly as long as the creator keeps the section open, and
// open() after the creator closed fails (ENOENT). Fresh regions are
// zero-filled by ftruncate, like a pagefile-backed section.
#include "PosixIpcName.h"

#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pluginHostIpc {

class NamedSection {
public:
    NamedSection() = default;
    ~NamedSection() { close(); }

    NamedSection(const NamedSection&) = delete;
    NamedSection& operator=(const NamedSection&) = delete;

    bool create(const wchar_t* name, std::size_t bytes) {
        close();
        path_ = posixIpcName(name, "sec");
        // A name left behind by an owner that was killed still holds that run's
        // bytes (sequence counters, ready flags). A Windows section always starts
        // zeroed, so remove any stale object and create a fresh one.
        ::shm_unlink(path_.c_str());
        fd_ = ::shm_open(path_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd_ < 0) return fail();
        if (::ftruncate(fd_, static_cast<off_t>(bytes)) != 0 || !map(bytes)) {
            const int saved = errno;
            ::close(fd_);
            fd_ = -1;
            ::shm_unlink(path_.c_str());
            lastError = static_cast<unsigned long>(saved);
            return false;
        }
        owner_ = true;
        lastError = 0;
        return true;
    }

    bool open(const wchar_t* name, std::size_t bytes) {
        close();
        path_ = posixIpcName(name, "sec");
        fd_ = ::shm_open(path_.c_str(), O_RDWR, 0600);
        if (fd_ < 0) return fail();
        struct stat info{};
        if (::fstat(fd_, &info) != 0 || static_cast<std::size_t>(info.st_size) < bytes
            || !map(bytes)) {
            const int saved = errno != 0 ? errno : EINVAL;
            ::close(fd_);
            fd_ = -1;
            lastError = static_cast<unsigned long>(saved);
            return false;
        }
        lastError = 0;
        return true;
    }

    bool isOpen() const { return view_ != nullptr; }
    void* data() const { return view_; }
    unsigned long error() const { return lastError; }

    void close() {
        if (view_ != nullptr) {
            ::munmap(view_, bytes_);
            view_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
            if (owner_) ::shm_unlink(path_.c_str());
        }
        owner_ = false;
        bytes_ = 0;
    }

private:
    bool fail() {
        lastError = static_cast<unsigned long>(errno);
        return false;
    }
    bool map(std::size_t bytes) {
        void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) return false;
        view_ = p;
        bytes_ = bytes;
        return true;
    }

    int fd_ = -1;
    void* view_ = nullptr;
    std::size_t bytes_ = 0;
    bool owner_ = false;
    std::string path_;
    unsigned long lastError = 0;
};

} // namespace pluginHostIpc

#endif // _WIN32
