#pragma once

#include <algorithm>
#include <span>

namespace pluginrack {

// Auto picks only inside [kAutoMinBufferSize, kMaxBufferSize]. Smaller and
// larger advertised sizes stay reachable as explicit choices (16 is a valid
// ASIO block), and a device with nothing in range keeps what it already has.
inline constexpr int kMinManualBufferSize = 16;
inline constexpr int kAutoMinBufferSize = 32;
inline constexpr int kMaxBufferSize = 4096;

inline constexpr int kUiBufferSizes[] = {
    kMinManualBufferSize, kAutoMinBufferSize, 64, 128, 256, 480, 512, 1024, 2048,
    kMaxBufferSize};

inline bool isAutoBufferSize(int bufferSize) {
    return bufferSize >= kAutoMinBufferSize && bufferSize <= kMaxBufferSize;
}

// Remembered sizes are Auto hints only, so a manually chosen 16 never leaks
// back into an Auto open.
inline int reusableRememberedBufferSize(int bufferSize) {
    return isAutoBufferSize(bufferSize) ? bufferSize : 0;
}

// Which buffer size to end up at for a stream.
//
// "Auto" used to mean "ask the driver for nothing and keep whatever it handed
// back". That is not a decision the app can live with: with the same device,
// Windows returned 960 samples on one launch and 480 on the next, so the clock
// period — and every latency derived from it — moved between loads.
//
// Auto now means "the smallest this endpoint says it supports inside
// [kAutoMinBufferSize, kMaxBufferSize]", which is both the lowest value
// available and stable for a given device. An explicit request is returned
// unchanged; a device with nothing in range (JACK's fixed server period, an
// interface offering only 16 or only 8192) keeps its current size.
inline int smallestSupportedBufferSize(std::span<const int> availableSizes,
                                       int currentBufferSize, int requestedBufferSize) {
    if (requestedBufferSize > 0) return requestedBufferSize;
    int smallest = 0;
    for (const int size : availableSizes) {
        if (!isAutoBufferSize(size)) continue;
        if (smallest == 0 || size < smallest) smallest = size;
    }
    return smallest > 0 ? smallest : currentBufferSize;
}

} // namespace pluginrack
