#pragma once

#include <cstdint>

// The capture time burned into FakeVideoTrackSource's frames, so a receiver in the same process can tell how long each
// frame took from capture to its sink (encode, the SFU, the jitter buffer and its playout delay, decode). A row of 26
// flat blocks along the bottom of the 1280x720 frame: a bright start block, the 24 low bits of webrtc::TimeMillis()
// (most significant first, bright = 1), a dark end block. Blocks are 38x40 px, so they survive H264 and AV1 at any
// layer the CLI sends (a 320x180 layer keeps ~10x10 px of each); a frame whose samples are not clearly bright or dark
// (a scaled or smeared frame, another source's frame) is not read.
namespace video_capture_stamp {

constexpr int kSourceWidth = 1280;
constexpr int kSourceHeight = 720;
constexpr int kBits = 24;
constexpr int kBlocks = kBits + 2;
constexpr int kLeft = 16;
constexpr int kPitch = 46;
constexpr int kBlockWidth = 38;
constexpr int kTop = 672;
constexpr int kBlockHeight = 40;
constexpr uint8_t kDark = 80;
constexpr uint8_t kBright = 235;
constexpr uint32_t kMask = (1u << kBits) - 1;

inline bool blockIsBright(int block, uint32_t value) {
    if (block == 0) return true;
    if (block == kBlocks - 1) return false;
    const int bit = kBits - block;
    return ((value >> bit) & 1u) != 0;
}

// Draws `milliseconds` (its low 24 bits) into a kSourceWidth x kSourceHeight Y plane.
inline void write(uint8_t* yPlane, int strideY, int64_t milliseconds) {
    const uint32_t value = (uint32_t)milliseconds & kMask;
    for (int block = 0; block < kBlocks; ++block) {
        const uint8_t luma = blockIsBright(block, value) ? kBright : kDark;
        const int x0 = kLeft + block * kPitch;
        for (int y = kTop; y < kTop + kBlockHeight; ++y) {
            uint8_t* row = yPlane + y * strideY;
            for (int x = x0; x < x0 + kBlockWidth; ++x) {
                row[x] = luma;
            }
        }
    }
}

// Reads the stamp from a decoded frame of any size with the source's aspect; false when it is not clean.
inline bool read(const uint8_t* yPlane, int strideY, int width, int height, uint32_t* value) {
    if (width <= 0 || height <= 0) return false;
    uint32_t result = 0;
    for (int block = 0; block < kBlocks; ++block) {
        const int x = (kLeft + block * kPitch + kBlockWidth / 2) * width / kSourceWidth;
        const int y = (kTop + kBlockHeight / 2) * height / kSourceHeight;
        if (x >= width || y >= height) return false;
        const uint8_t luma = yPlane[y * strideY + x];
        bool bright;
        if (luma >= 185) {
            bright = true;
        } else if (luma <= 130) {
            bright = false;
        } else {
            return false;
        }
        if (block == 0 || block == kBlocks - 1) {
            if (bright != (block == 0)) return false;
            continue;
        }
        result = (result << 1) | (bright ? 1u : 0u);
    }
    *value = result;
    return true;
}

// now - stamp, in milliseconds, across the 24-bit wrap (every 4.6 hours).
inline int64_t elapsedSince(uint32_t stamp, int64_t nowMilliseconds) {
    return (int64_t)(((uint32_t)nowMilliseconds - stamp) & kMask);
}

} // namespace video_capture_stamp
