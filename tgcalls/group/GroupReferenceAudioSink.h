#pragma once

#include "AudioFrame.h"

#include "api/media_stream_interface.h"
#include "api/scoped_refptr.h"
#include "rtc_base/logging.h"

#include <cstdint>
#include <functional>
#include <mutex>

namespace tgcalls {

// --- Per-receiver audio level sink ---
//
// Computes a peak amplitude for one remote audio track by sinking decoded PCM
// samples from PeerConnection. The polling timer reads `consumeLevel()` to
// build `audioLevelsUpdated` reports — a sink that has not received any
// samples since the last poll returns 0 and is skipped, so we never report a
// level for a known-but-silent SSRC.
class GRAudioLevelSink : public webrtc::AudioTrackSinkInterface {
public:
    // `onAudioFrame` (GroupInstanceDescriptor::onAudioFrame, live captions) gets every frame with `ssrc`, on the
    // thread OnData runs on (WebRTC's real-time playout thread), before the level is measured.
    GRAudioLevelSink(uint32_t ssrc = 0, std::function<void(uint32_t, const AudioFrame &)> onAudioFrame = nullptr) :
        _ssrc(ssrc),
        _onAudioFrame(std::move(onAudioFrame)) {
    }

    void OnData(const void* audio_data,
                int bits_per_sample,
                int sample_rate,
                size_t number_of_channels,
                size_t number_of_frames) override {
        if (bits_per_sample != 16 || !audio_data) return;
        const int16_t* samples = static_cast<const int16_t*>(audio_data);
        const size_t total = number_of_channels * number_of_frames;
        if (total == 0) return;

        if (_onAudioFrame) {
            AudioFrame frame;
            frame.audio_samples = samples;
            frame.num_samples = number_of_frames;
            frame.bytes_per_sample = 2;
            frame.num_channels = number_of_channels;
            frame.samples_per_sec = (uint32_t)sample_rate;
            frame.elapsed_time_ms = 0;
            frame.ntp_time_ms = 0;
            _onAudioFrame(_ssrc, frame);
        }

        if (!_loggedFirstSamples) {
            _loggedFirstSamples = true;
            RTC_LOG(LS_WARNING) << "GroupRef levelSink: first OnData total=" << total
                                << " sampleRate=" << sample_rate;
        }

        int32_t peak = 0;
        for (size_t i = 0; i < total; ++i) {
            int32_t s = samples[i];
            int32_t a = (s < 0) ? -s : s;
            if (a > peak) peak = a;
        }

        std::lock_guard<std::mutex> lock(_mu);
        if (peak > _runningPeak) _runningPeak = peak;
        _samplesAccumulated += total;
    }

    // Returns peak amplitude observed since last call, normalized so a
    // full-scale sine wave (peak = 32768) reads ~1.0. Concretely: peak is
    // divided by `INT16_MAX / sqrt(2)`, matching RFC 6464's convention that
    // 0 dBov corresponds to a full-scale sine — the same reference CustomImpl
    // uses (CustomImpl reads the sender-encoded RTP audio-level extension and
    // applies `pow(10, -dbov/20)`). Returns 0 if no samples arrived since the
    // last call. Clamped to [0, 1] for non-sine signals whose crest factor
    // exceeds sqrt(2).
    float consumeLevel() {
        int32_t peak;
        size_t samples;
        {
            std::lock_guard<std::mutex> lock(_mu);
            peak = _runningPeak;
            samples = _samplesAccumulated;
            _runningPeak = 0;
            _samplesAccumulated = 0;
        }
        if (samples == 0) return 0.0f;
        // 32768 / sqrt(2) ≈ 23170.475 — peak amplitude of a 0-dBov sine.
        constexpr float kZeroDbovSinePeak = 23170.475f;
        float level = static_cast<float>(peak) / kZeroDbovSinePeak;
        if (level > 1.0f) level = 1.0f;
        return level;
    }

    void attachTo(webrtc::AudioTrackInterface* track) {
        if (_attachedTrack.get() == track) return;
        detach();
        if (track) {
            track->AddSink(this);
            _attachedTrack = webrtc::scoped_refptr<webrtc::AudioTrackInterface>(track);
        }
    }

    void detach() {
        if (_attachedTrack) {
            _attachedTrack->RemoveSink(this);
            _attachedTrack = nullptr;
        }
    }

    ~GRAudioLevelSink() override {
        detach();
    }

private:
    uint32_t _ssrc = 0;
    std::function<void(uint32_t, const AudioFrame &)> _onAudioFrame;
    std::mutex _mu;
    int32_t _runningPeak{0};
    size_t _samplesAccumulated{0};
    webrtc::scoped_refptr<webrtc::AudioTrackInterface> _attachedTrack;
    bool _loggedFirstSamples = false;
};

} // namespace tgcalls
