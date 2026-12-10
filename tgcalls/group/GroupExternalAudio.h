#ifndef TGCALLS_GROUP_EXTERNAL_AUDIO_H
#define TGCALLS_GROUP_EXTERNAL_AUDIO_H

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "FakeAudioDeviceModule.h"
#include "api/audio/audio_processing.h"
#include "rtc_base/synchronization/mutex.h"

namespace webrtc {
class PushSincResampler;
}

namespace tgcalls {

// A screencast's app audio, as addExternalAudioSamples hands it over (48 kHz mono s16, native
// byte order), shared by the group and one-to-one engines.

// Appends samples to buffer (as float s16 values), keeping the newest 2 s. An odd byte count is ignored.
void appendGroupExternalAudioSamples(std::vector<float> &buffer, webrtc::Mutex &mutex, std::vector<uint8_t> const &samples);

// The one-to-one engines' addExternalAudioSamples: an empty block clears buffer, other samples are dropped while the
// microphone is muted and appended otherwise.
void addOneToOneExternalAudioSamples(std::vector<float> &buffer, webrtc::Mutex &mutex, std::vector<uint8_t> const &samples, bool muted);

// FakeAudioDeviceModule's recorder for that buffer: 10 ms (480 samples) per Record() once that much is
// buffered, nothing before.
//
// levelUpdated (optional) gets the level of the audio it records: the share connection's own level, which an
// encrypted call stamps into every Opus frame's trailer and its peers read (a share connection has no microphone
// processor to measure it). It is the microphone's measure (AudioCapturePostProcessor): the peak over at least 4400
// samples, divided by 4000 (float s16), on the recording thread.
class ExternalAudioRecorder : public FakeAudioDeviceModule::Recorder {
public:
    ExternalAudioRecorder(std::vector<float> *externalAudioSamples, webrtc::Mutex *externalAudioSamplesMutex, std::function<void(float)> levelUpdated = nullptr);
    ~ExternalAudioRecorder() override;

    AudioFrame Record() override;
    int32_t WaitForUs() override;

private:
    std::vector<float> *_externalAudioSamples = nullptr;
    webrtc::Mutex *_externalAudioSamplesMutex = nullptr;
    std::vector<int16_t> _samples;
    std::function<void(float)> _levelUpdated;
    float _peak = 0.0f;
    int _peakCount = 0;
};

class AudioInjectionPostProcessor : public webrtc::CustomProcessing {
public:
    AudioInjectionPostProcessor(std::vector<float> *externalAudioSamples, webrtc::Mutex *externalAudioSamplesMutex);
    ~AudioInjectionPostProcessor() override;

private:
    void Initialize(int sample_rate_hz, int num_channels) override;
    void Process(webrtc::AudioBuffer *buffer) override;
    std::string ToString() const override;
    void SetRuntimeSetting(webrtc::AudioProcessing::RuntimeSetting setting) override;

    std::vector<float> *_externalAudioSamples = nullptr;
    webrtc::Mutex *_externalAudioSamplesMutex = nullptr;
    std::unique_ptr<webrtc::PushSincResampler> _resampler;
    std::vector<float> _resampled;
    bool _resamplerNeedsFlush = false;
};

} // namespace tgcalls

#endif
