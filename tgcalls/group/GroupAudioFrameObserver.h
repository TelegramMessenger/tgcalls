#ifndef TGCALLS_GROUP_AUDIO_FRAME_OBSERVER_H
#define TGCALLS_GROUP_AUDIO_FRAME_OBSERVER_H

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "api/scoped_refptr.h"
#include "modules/audio_device/include/audio_device.h"
#include "modules/audio_device/include/audio_device_data_observer.h"

namespace tgcalls {

// Hands every 10 ms playout frame to GroupInstanceDescriptor::onPlayoutFrame, which may write into it in place, and
// every capture frame to onCaptureFrame: the desktop apps' broadcast players render through it. Both group engines
// attach it when the descriptor sets a frame hook (withAudioFrameObserver), the reference engine only to a module of
// its own; iOS attaches its player below the shared audio device instead and never sets it.
class AudioDeviceFrameObserver : public webrtc::AudioDeviceDataObserver {
public:
    AudioDeviceFrameObserver(
        std::function<void(int16_t *, size_t, size_t, uint32_t)> onPlayoutFrame,
        std::function<void(const int16_t *, size_t, size_t, uint32_t)> onCaptureFrame
    ) :
    _onPlayoutFrame(std::move(onPlayoutFrame)),
    _onCaptureFrame(std::move(onCaptureFrame)) {
    }

    virtual void OnCaptureData(const void* audio_samples,
                               const size_t num_samples,
                               const size_t bytes_per_sample,
                               const size_t num_channels,
                               const uint32_t samples_per_sec) override {
        if (_onCaptureFrame && bytes_per_sample == num_channels * sizeof(int16_t)) {
            _onCaptureFrame(static_cast<const int16_t *>(audio_samples), num_samples, num_channels, samples_per_sec);
        }
    }

    virtual void OnRenderData(const void* audio_samples,
                              const size_t num_samples,
                              const size_t bytes_per_sample,
                              const size_t num_channels,
                              const uint32_t samples_per_sec) override {
        if (!_onPlayoutFrame || bytes_per_sample != num_channels * sizeof(int16_t)) {
            return;
        }
        if (samples_per_sec % 100 != 0) {
            return;
        }
        if (num_samples != samples_per_sec / 100) {
            return;
        }
        _onPlayoutFrame((int16_t *)audio_samples, num_samples, num_channels, samples_per_sec);
    }

private:
    const std::function<void(int16_t *, size_t, size_t, uint32_t)> _onPlayoutFrame;
    const std::function<void(const int16_t *, size_t, size_t, uint32_t)> _onCaptureFrame;
};

// The module itself without either hook, else the module behind an AudioDeviceFrameObserver.
inline webrtc::scoped_refptr<webrtc::AudioDeviceModule> withAudioFrameObserver(
    webrtc::scoped_refptr<webrtc::AudioDeviceModule> module,
    const std::function<void(int16_t *, size_t, size_t, uint32_t)> &onPlayoutFrame,
    const std::function<void(const int16_t *, size_t, size_t, uint32_t)> &onCaptureFrame
) {
    if (!onPlayoutFrame && !onCaptureFrame) {
        return module;
    }
    return webrtc::CreateAudioDeviceWithDataObserver(
        std::move(module), std::make_unique<AudioDeviceFrameObserver>(onPlayoutFrame, onCaptureFrame)
    );
}

} // namespace tgcalls

#endif
