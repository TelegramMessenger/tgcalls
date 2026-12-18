#pragma once
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "rtc_base/time_utils.h"
#include "video_capture_stamp.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

class FakeVideoSink : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    void OnFrame(const webrtc::VideoFrame& frame) override {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        if (frameCount_.fetch_add(1, std::memory_order_relaxed) == 0) {
            firstFrameTime_.store(now, std::memory_order_relaxed);
        }
        int w = frame.width();
        int h = frame.height();
        lastWidth_.store(w, std::memory_order_relaxed);
        lastHeight_.store(h, std::memory_order_relaxed);
        recordCaptureDelay(frame, now);
    }
    int lastWidth() const { return lastWidth_.load(std::memory_order_relaxed); }
    int lastHeight() const { return lastHeight_.load(std::memory_order_relaxed); }
    int frameCount() const {
        return frameCount_.load(std::memory_order_relaxed);
    }
    // steady_clock time of the first frame (time_since_epoch ticks), 0 before it.
    int64_t firstFrameTime() const {
        return firstFrameTime_.load(std::memory_order_relaxed);
    }
    // The median time from capture to this sink of the stamped frames (FakeVideoTrackSource's,
    // video_capture_stamp.h) that arrived from 2 s after the first frame on; -1 without any. `count` gets how many.
    int medianCaptureDelayMs(size_t* count) const {
        std::lock_guard<std::mutex> lock(delaysMutex_);
        if (count) *count = delays_.size();
        if (delays_.empty()) return -1;
        std::vector<int> sorted = delays_;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        return sorted[sorted.size() / 2];
    }
private:
    void recordCaptureDelay(const webrtc::VideoFrame& frame, int64_t now) {
        const int64_t first = firstFrameTime_.load(std::memory_order_relaxed);
        if (now - first < std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(2)).count()) {
            return;
        }
        const auto buffer = frame.video_frame_buffer();
        if (!buffer || buffer->type() != webrtc::VideoFrameBuffer::Type::kI420) {
            return;
        }
        const auto* i420 = buffer->GetI420();
        uint32_t stamp = 0;
        if (!video_capture_stamp::read(i420->DataY(), i420->StrideY(), i420->width(), i420->height(), &stamp)) {
            return;
        }
        const int64_t delay = video_capture_stamp::elapsedSince(stamp, webrtc::TimeMillis());
        std::lock_guard<std::mutex> lock(delaysMutex_);
        if (delays_.size() < 100000) {
            delays_.push_back((int)delay);
        }
    }

    std::atomic<int> frameCount_{0};
    std::atomic<int64_t> firstFrameTime_{0};
    std::atomic<int> lastWidth_{0};
    std::atomic<int> lastHeight_{0};
    mutable std::mutex delaysMutex_;
    std::vector<int> delays_;
};
