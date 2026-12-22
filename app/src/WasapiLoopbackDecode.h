#pragma once

#include <cstddef>
#include <cstdint>

// Interleaved frame decode for the WASAPI loopback capture. The stream is
// opened for float32 at the requested channel count with AUTOCONVERTPCM, so
// packets arrive in that layout; the tag/bit-depth path stays explicit for a
// future negotiated format. JUCE- and Windows-free so the app tests pin it.
namespace wasapiloopback {

inline void decodeFrame(const unsigned char* data, int frame, int channels, int tag,
                        int bits, float& s0, float& s1) noexcept {
    channels = channels > 0 ? channels : 1;
    const auto index = static_cast<std::size_t>(frame) * static_cast<std::size_t>(channels);
    if (tag == 3) { // IEEE float
        const auto* f = reinterpret_cast<const float*>(data);
        s0 = f[index];
        s1 = channels > 1 ? f[index + 1] : s0;
        return;
    }
    if (bits == 16) {
        const auto* v = reinterpret_cast<const std::int16_t*>(data);
        s0 = static_cast<float>(v[index]) / 32768.0f;
        s1 = channels > 1 ? static_cast<float>(v[index + 1]) / 32768.0f : s0;
        return;
    }
    if (bits == 24) {
        const unsigned char* p = data + index * 3;
        const auto lane = [](const unsigned char* q) {
            std::int32_t v =
                static_cast<std::int32_t>(q[0] | (q[1] << 8) | (q[2] << 16));
            if ((v & 0x800000) != 0) v |= ~0xffffff;
            return static_cast<float>(v) / 8388608.0f;
        };
        s0 = lane(p);
        s1 = channels > 1 ? lane(p + 3) : s0;
        return;
    }
    // 32-bit PCM fallback.
    const auto* v = reinterpret_cast<const std::int32_t*>(data);
    s0 = static_cast<float>(v[index]) / 2147483648.0f;
    s1 = channels > 1 ? static_cast<float>(v[index + 1]) / 2147483648.0f : s0;
}

} // namespace wasapiloopback
