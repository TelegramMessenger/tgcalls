#include "group/GroupExternalAudio.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "common_audio/include/audio_util.h"
#include "common_audio/resampler/push_sinc_resampler.h"
#include "modules/audio_processing/audio_buffer.h"

namespace tgcalls {

void appendGroupExternalAudioSamples(std::vector<float> &buffer, webrtc::Mutex &mutex, std::vector<uint8_t> const &samples) {
    if (samples.size() % 2 != 0) {
        return;
    }
    webrtc::MutexLock lock(&mutex);

    size_t previousSize = buffer.size();
    buffer.resize(buffer.size() + samples.size() / 2);
    webrtc::S16ToFloatS16((const int16_t *)samples.data(), samples.size() / 2, buffer.data() + previousSize);

    if (buffer.size() > 2 * 48000) {
        buffer.erase(buffer.begin(), buffer.begin() + (buffer.size() - 2 * 48000));
    }
}

void addOneToOneExternalAudioSamples(std::vector<float> &buffer, webrtc::Mutex &mutex, std::vector<uint8_t> const &samples, bool muted) {
    if (samples.empty()) {
        webrtc::MutexLock lock(&mutex);
        buffer.clear();
    } else if (!muted) {
        appendGroupExternalAudioSamples(buffer, mutex, samples);
    }
}

ExternalAudioRecorder::ExternalAudioRecorder(std::vector<float> *externalAudioSamples, webrtc::Mutex *externalAudioSamplesMutex, std::function<void(float)> levelUpdated) :
_externalAudioSamples(externalAudioSamples),
_externalAudioSamplesMutex(externalAudioSamplesMutex),
_levelUpdated(std::move(levelUpdated)) {
    _samples.resize(480);
}

ExternalAudioRecorder::~ExternalAudioRecorder() {
}

AudioFrame ExternalAudioRecorder::Record() {
    AudioFrame result;

    _externalAudioSamplesMutex->Lock();
    if (!_externalAudioSamples->empty() && _externalAudioSamples->size() >= 480) {
        size_t takenSamples = std::min(_samples.size(), _externalAudioSamples->size());
        webrtc::FloatS16ToS16(_externalAudioSamples->data(), takenSamples, _samples.data());

        result.num_samples = takenSamples;

        if (takenSamples != 0) {
            _externalAudioSamples->erase(_externalAudioSamples->begin(), _externalAudioSamples->begin() + takenSamples);
        }
    } else {
        result.num_samples = 0;
    }
    _externalAudioSamplesMutex->Unlock();

    if (_levelUpdated && result.num_samples != 0) {
        for (size_t i = 0; i < result.num_samples; i++) {
            const float sample = std::fabs((float)_samples[i]);
            if (_peak < sample) {
                _peak = sample;
            }
        }
        _peakCount += (int)result.num_samples;
        if (_peakCount >= 4400) {
            const float level = _peak / 4000.0f;
            _peak = 0.0f;
            _peakCount = 0;
            _levelUpdated(level);
        }
    }

    result.audio_samples = _samples.data();
    result.bytes_per_sample = 2;
    result.num_channels = 1;
    result.samples_per_sec = 48000;
    result.elapsed_time_ms = 0;
    result.ntp_time_ms = 0;

    return result;
}

int32_t ExternalAudioRecorder::WaitForUs() {
    _externalAudioSamplesMutex->Lock();
    _externalAudioSamplesMutex->Unlock();

    return 1000;
}

AudioInjectionPostProcessor::AudioInjectionPostProcessor(std::vector<float> *externalAudioSamples, webrtc::Mutex *externalAudioSamplesMutex) :
_externalAudioSamples(externalAudioSamples),
_externalAudioSamplesMutex(externalAudioSamplesMutex) {
}

AudioInjectionPostProcessor::~AudioInjectionPostProcessor() {
}

void AudioInjectionPostProcessor::Initialize(int sample_rate_hz, int num_channels) {
    _resampler.reset();
    _resamplerNeedsFlush = false;
}

void AudioInjectionPostProcessor::Process(webrtc::AudioBuffer *buffer) {
    if (!buffer || !_externalAudioSamples || !_externalAudioSamplesMutex) {
        return;
    }

    std::array<float, 480> input;
    size_t count;
    {
        webrtc::MutexLock lock(_externalAudioSamplesMutex);
        count = std::min(input.size(), _externalAudioSamples->size());
        if (count) {
            std::copy_n(_externalAudioSamples->begin(), count, input.begin());
            _externalAudioSamples->erase(_externalAudioSamples->begin(), _externalAudioSamples->begin() + count);
        }
    }
    if (!count) {
        if (_resamplerNeedsFlush) {
            input.fill(0.f);
            _resampler->Resample(input.data(), input.size(), _resampled.data(), _resampled.size());
            _resamplerNeedsFlush = false;
        }
        return;
    }

    const float *samples = input.data();
    const auto frames = buffer->num_frames();
    if (frames != input.size()) {
        if (!_resampler || _resampled.size() != frames) {
            _resampler = std::make_unique<webrtc::PushSincResampler>(input.size(), frames);
            _resampled.resize(frames);
        }
        std::fill(input.begin() + count, input.end(), 0.f);
        count = _resampler->Resample(input.data(), input.size(), _resampled.data(), frames);
        _resamplerNeedsFlush = true;
        samples = _resampled.data();
    }
    for (size_t channel = 0; channel < buffer->num_channels(); ++channel) {
        float *data = buffer->channels()[channel];
        for (size_t i = 0; i < count; ++i) {
            data[i] = std::clamp(data[i] + samples[i], -32768.f, 32768.f);
        }
    }
}

std::string AudioInjectionPostProcessor::ToString() const {
    return "CustomPostProcessing";
}

void AudioInjectionPostProcessor::SetRuntimeSetting(webrtc::AudioProcessing::RuntimeSetting setting) {
}

} // namespace tgcalls
