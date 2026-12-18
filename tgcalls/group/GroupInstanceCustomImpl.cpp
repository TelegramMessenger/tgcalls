#include "GroupInstanceCustomImpl.h"

#include <memory>
#include <iomanip>
#include <algorithm>

#include "Instance.h"
#include "VideoCaptureInterfaceImpl.h"
#include "VideoCapturerInterface.h"
#include "CodecSelectHelper.h"
#include "Message.h"
#include "platform/PlatformInterface.h"
#include "StaticThreads.h"
#include "GroupNetworkManager.h"
#include "group/GroupFrameTransformer.h"
#include "group/GroupOpusDred.h"
#include "group/GroupAudioCapturePostProcessor.h"
#include "group/ScreencastSendParameters.h"
#include "group/GroupVideoPayloadTypes.h"
#include "group/GroupAv1Decision.h"
#include "group/VideoFrameTimingStats.h"
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
#include "av1/Av1TopLayerFactory.h"
#endif
#include "group/GroupExternalAudio.h"

#include "api/audio_codecs/audio_decoder_factory_template.h"
#include "api/audio_codecs/audio_encoder_factory_template.h"
#include "api/video_codecs/scalability_mode.h"
#include "api/audio_codecs/opus/audio_decoder_opus.h"
#include "api/audio_codecs/opus/audio_decoder_multi_channel_opus.h"
#include "api/audio_codecs/opus/audio_encoder_opus.h"
#include "api/audio_codecs/L16/audio_decoder_L16.h"
#include "api/audio_codecs/L16/audio_encoder_L16.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "media/engine/webrtc_media_engine.h"
#include "api/environment/deprecated_global_field_trials.h"
#include "api/video/builtin_video_bitrate_allocator_factory.h"
#include "call/call.h"
#include "media/base/rtp_utils.h"
#include "api/call/audio_sink.h"
#include "modules/audio_processing/audio_buffer.h"
#include "modules/audio_device/include/audio_device_data_observer.h"
#include "absl/strings/match.h"
#include "rtc_base/strings/string_builder.h"
#include "rtc_base/time_utils.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio/audio_view.h"
#include "modules/audio_processing/agc2/vad_wrapper.h"
#include "pc/channel.h"
#include "pc/rtp_transport.h"
#include "audio/audio_state.h"
#include "api/neteq/default_neteq_factory.h"
#include "modules/audio_coding/include/audio_coding_module.h"
#include "common_audio/include/audio_util.h"
#include "modules/rtp_rtcp/source/rtp_util.h"
#include "api/environment/environment_factory.h"
#include "api/peer_connection_interface.h"
#include "api/enable_media.h"
#include "pc/media_factory.h"
#include "pc/rtp_sender.h"

#include "ChannelManager.h"
#include "AudioFrame.h"
#include "ThreadLocalObject.h"
#include "VideoCaptureInterfaceImpl.h"
#include "platform/PlatformInterface.h"
#include "LogSinkImpl.h"
#include "CodecSelectHelper.h"
#include "AudioDeviceHelper.h"
#include "FakeAudioDeviceModule.h"
#ifdef WEBRTC_IOS
#include "platform/darwin/iOS/tgcalls_audio_device_module_ios.h"
#endif
#include <mutex>
#include <random>
#include <sstream>
#include <iostream>



#include "GroupJoinPayloadInternal.h"
#include "FieldTrialsConfig.h"

#include "third-party/json11.hpp"

#include "common_video/h264/h264_common.h"
#include "common_video/h264/h264_bitstream_parser.h"

namespace tgcalls {

namespace {

template <typename Out>
void splitString(const std::string &s, char delim, Out result) {
    std::istringstream iss(s);
    std::string item;
    while (std::getline(iss, item, delim)) {
        *result++ = item;
    }
}

std::vector<std::string> splitString(const std::string &s, char delim) {
    std::vector<std::string> elems;
    splitString(s, delim, std::back_inserter(elems));
    return elems;
}

static int stringToInt(std::string const &string) {
    std::stringstream stringStream(string);
    int value = 0;
    stringStream >> value;
    return value;
}

static std::string intToString(int value) {
    return std::to_string(value);
}

static std::string uint32ToString(uint32_t value) {
    return std::to_string(value);
}

static uint32_t stringToUInt32(std::string const &string) {
    std::stringstream stringStream(string);
    uint32_t value = 0;
    stringStream >> value;
    return value;
}

static uint16_t stringToUInt16(std::string const &string) {
    std::stringstream stringStream(string);
    uint16_t value = 0;
    stringStream >> value;
    return value;
}

static std::string formatTimestampMillis(int64_t timestamp) {
    std::ostringstream stringStream;
    stringStream.imbue(std::locale::classic());
    stringStream << std::fixed << std::setprecision(3) << (double)timestamp / 1000.0;
    return stringStream.str();
}

struct VideoSsrcs {
    struct SimulcastLayer {
        uint32_t ssrc = 0;
        uint32_t fidSsrc = 0;

        SimulcastLayer(uint32_t ssrc_, uint32_t fidSsrc_) :
            ssrc(ssrc_), fidSsrc(fidSsrc_) {
        }

        SimulcastLayer(const SimulcastLayer &other) :
            ssrc(other.ssrc), fidSsrc(other.fidSsrc) {
        }
    };

    std::vector<SimulcastLayer> simulcastLayers;

    VideoSsrcs() {
    }

    VideoSsrcs(const VideoSsrcs &other) :
        simulcastLayers(other.simulcastLayers) {
    }
};

struct InternalGroupLevelValue {
    GroupLevelValue value;
    int64_t timestamp = 0;
};

struct InternalGroupActivityValue {
    int64_t timestamp = 0;
};

struct ChannelId {
  uint32_t networkSsrc = 0;
  uint32_t actualSsrc = 0;

  ChannelId(uint32_t networkSsrc_, uint32_t actualSsrc_) :
      networkSsrc(networkSsrc_),
      actualSsrc(actualSsrc_) {
  }

  explicit ChannelId(uint32_t networkSsrc_) :
      networkSsrc(networkSsrc_),
      actualSsrc(networkSsrc_) {
  }

  bool operator <(const ChannelId& rhs) const {
    if (networkSsrc != rhs.networkSsrc) {
      return networkSsrc < rhs.networkSsrc;
    }
    return actualSsrc < rhs.actualSsrc;
  }

  std::string name() {
    if (networkSsrc == actualSsrc) {
      return uint32ToString(networkSsrc);
    } else {
      return uint32ToString(networkSsrc) + "to" + uint32ToString(actualSsrc);
    }
  }
};

struct VideoChannelId {
    std::string endpointId;

    explicit VideoChannelId(std::string const &endpointId_) :
    endpointId(endpointId_) {
    }

    bool operator <(const VideoChannelId& rhs) const {
      return endpointId < rhs.endpointId;
    }
};

struct ChannelSsrcInfo {
    enum class Type {
        Audio,
        Video
    };

    Type type = Type::Audio;
    std::vector<uint32_t> allSsrcs;
    std::string videoEndpointId;
};

struct RequestedMediaChannelDescriptions {
    std::shared_ptr<RequestMediaChannelDescriptionTask> task;
    std::vector<uint32_t> ssrcs;

    RequestedMediaChannelDescriptions(std::shared_ptr<RequestMediaChannelDescriptionTask> task_, std::vector<uint32_t> ssrcs_) :
    task(task_), ssrcs(std::move(ssrcs_)) {
    }
};


class CombinedVad {
private:
    webrtc::VoiceActivityDetectorWrapper _vadWithLevel;
    VadHistory _history;

public:
    CombinedVad() :
    _vadWithLevel(500, webrtc::GetAvailableCpuFeatures(), webrtc::AudioProcessing::kSampleRate48kHz) {
    }

    ~CombinedVad() {
    }

    bool update(webrtc::AudioBuffer *buffer) {
        if (buffer->num_channels() <= 0) {
            return _history.update(0.0f);
        }
        webrtc::DeinterleavedView<const float> frameView(buffer->channels(), buffer->num_frames(), buffer->num_channels());
        float peak = 0.0f;
        for (const auto &x : frameView[0]) {
            peak = std::max(std::fabs(x), peak);
        }
        if (peak <= 0.01f) {
            return _history.update(false);
        }

        auto result = _vadWithLevel.Analyze(frameView);

        return _history.update(result);
    }

    bool update() {
        return _history.update(0.0f);
    }
};

class SparseVad {
public:
    SparseVad() {
    }

    bool update(webrtc::AudioBuffer *buffer) {
        _sampleCount += buffer->num_frames();
        if (_sampleCount < 400) {
            return _currentValue;
        }
        _sampleCount = 0;

        _currentValue = _vad.update(buffer);

        return _currentValue;
    }

private:
    CombinedVad _vad;
    bool _currentValue = false;
    size_t _sampleCount = 0;
};

class AudioSinkImpl: public webrtc::AudioSinkInterface {
public:
    struct Update {
        float level = 0.0f;
        bool hasSpeech = false;

        Update(float level_, bool hasSpech_) :
            level(level_), hasSpeech(hasSpech_) {
        }

        Update(const Update &other) :
            level(other.level), hasSpeech(other.hasSpeech) {
        }
    };

public:
    AudioSinkImpl(std::function<void(Update)> update,
        ChannelId channel_id, std::function<void(uint32_t, const AudioFrame &)> onAudioFrame) :
    _update(update), _channel_id(channel_id), _onAudioFrame(std::move(onAudioFrame)) {
    }

    virtual ~AudioSinkImpl() {
    }

    virtual void OnData(const Data& audio) override {
      if (_onAudioFrame) {
        AudioFrame frame;
        frame.audio_samples = audio.data;
        frame.num_samples = audio.samples_per_channel;
        frame.bytes_per_sample = 2;
        frame.num_channels = audio.channels;
        frame.samples_per_sec = audio.sample_rate;
        frame.elapsed_time_ms = 0;
        frame.ntp_time_ms = 0;
        _onAudioFrame(_channel_id.actualSsrc, frame);
      }
      if (_update && audio.channels == 1) {
            const int16_t *samples = (const int16_t *)audio.data;
            int numberOfSamplesInFrame = (int)audio.samples_per_channel;

            int16_t currentPeak = 0;
            for (int i = 0; i < numberOfSamplesInFrame; i++) {
                int16_t sample = samples[i];
                if (sample < 0) {
                    sample = -sample;
                }
                if (_peak < sample) {
                    _peak = sample;
                }
                if (currentPeak < sample) {
                    currentPeak = sample;
                }
                _peakCount += 1;
            }

            /*bool vadResult = false;
            if (currentPeak > 10) {
                webrtc::AudioBuffer buffer(audio.sample_rate, 1, 48000, 1, 48000, 1);
                webrtc::StreamConfig config(audio.sample_rate, 1);
                buffer.CopyFrom(samples, config);

                vadResult = _vad.update(&buffer);
            } else {
                vadResult = _vad.update();
            }*/

            if (_peakCount >= 4400) {
                float level = ((float)(_peak)) / 8000.0f;
                _peak = 0;
                _peakCount = 0;
                _update(Update(level, level >= 1.0f));
            }
        }
    }

private:
    std::function<void(Update)> _update;
    ChannelId _channel_id;
    std::function<void(uint32_t, const AudioFrame &)> _onAudioFrame;

  int _peakCount = 0;
    uint16_t _peak = 0;

    CombinedVad _vad;

};

class VideoSinkImpl : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    VideoSinkImpl(std::string const &endpointId) :
    _endpointId(endpointId) {
    }

    virtual ~VideoSinkImpl() {
    }

    virtual void OnFrame(const webrtc::VideoFrame& frame) override {
        std::optional<VideoFrameTimingStats::Report> timingReport;
        {
            std::unique_lock<std::mutex> lock{ _mutex };
            timingReport = _timing.onFrame(frame.rtp_timestamp(), webrtc::TimeMicros());
            deliverFrame(frame);
        }
        if (timingReport) {
            RTC_LOG(LS_INFO) << "VideoSinkImpl: video timing for " << _endpointId << ": " << timingReport->description();
        }
    }

    virtual void OnDiscardedFrame() override {
        std::unique_lock<std::mutex> lock{ _mutex };
        for (int i = (int)(_sinks.size()) - 1; i >= 0; i--) {
            auto strong = _sinks[i].lock();
            if (!strong) {
                _sinks.erase(_sinks.begin() + i);
            } else {
                strong->OnDiscardedFrame();
            }
        }
    }

private:
    // Under _mutex.
    void deliverFrame(const webrtc::VideoFrame& frame) {
        int64_t timestamp = webrtc::TimeMillis();
        const int width = frame.video_frame_buffer()->width();
        const int height = frame.video_frame_buffer()->height();
        if (_hasLastFrameSize) {
            if (_lastFrameWidth != width) {
                int64_t deltaTime = std::abs(_lastFrameSizeChangeTimestamp - timestamp);
                if (deltaTime < 200) {
                    RTC_LOG(LS_WARNING) << "VideoSinkImpl: frequent frame size change detected for " << _endpointId << ": " << _lastFrameSizeChangeHeight << " -> " << _lastFrameHeight << " -> " << height << " in " << deltaTime << " ms";
                }

                _lastFrameSizeChangeHeight = _lastFrameHeight;
                _lastFrameSizeChangeTimestamp = timestamp;
            }
        } else {
            _lastFrameSizeChangeHeight = 0;
            _lastFrameSizeChangeTimestamp = timestamp;
        }
        _lastFrameWidth = width;
        _lastFrameHeight = height;
        _hasLastFrameSize = true;
#ifndef WEBRTC_ANDROID
        // Android texture frames are delivered one at a time: a retained frame
        // holds the decoder's or capturer's only buffer and stops the source.
        _lastFrame = frame;
#endif
        for (int i = (int)(_sinks.size()) - 1; i >= 0; i--) {
            auto strong = _sinks[i].lock();
            if (!strong) {
                _sinks.erase(_sinks.begin() + i);
            } else {
                strong->OnFrame(frame);
            }
        }
    }

public:
    void addSink(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> impl) {
        if (const auto strong = impl.lock()) {
            std::unique_lock<std::mutex> lock{ _mutex };
            _sinks.push_back(impl);
#ifndef WEBRTC_ANDROID
            if (_lastFrame) {
                strong->OnFrame(_lastFrame.value());
            }
#endif
        }
    }

    std::vector<std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>> getSinks() {
        return _sinks;
    }

private:
    std::vector<std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>> _sinks;
#ifndef WEBRTC_ANDROID
    std::optional<webrtc::VideoFrame> _lastFrame;
#endif
    bool _hasLastFrameSize = false;
    int _lastFrameWidth = 0;
    int _lastFrameHeight = 0;
    std::mutex _mutex;
    int64_t _lastFrameSizeChangeTimestamp = 0;
    int _lastFrameSizeChangeHeight = 0;
    std::string _endpointId;
    // Logged every 5 s: where a hitch in this endpoint's video comes from (VideoFrameTimingStats.h).
    VideoFrameTimingStats _timing;

};



class AudioInjectionPostProcessor : public webrtc::CustomProcessing {
public:
    AudioInjectionPostProcessor(std::vector<float> *externalAudioSamples, webrtc::Mutex *externalAudioSamplesMutex) :
    _externalAudioSamples(externalAudioSamples),
    _externalAudioSamplesMutex(externalAudioSamplesMutex) {
    }

    virtual ~AudioInjectionPostProcessor() {
    }

private:
    virtual void Initialize(int sample_rate_hz, int num_channels) override {
    }

    virtual void Process(webrtc::AudioBuffer *buffer) override {
        if (!buffer) {
            return;
        }
        if (buffer->num_channels() != 1) {
            return;
        }

        if (_externalAudioSamplesMutex && _externalAudioSamples) {
            _externalAudioSamplesMutex->Lock();
            if (!_externalAudioSamples->empty()) {
                float *bufferData = buffer->channels()[0];
                int takenSamples = 0;
                for (int i = 0; i < _externalAudioSamples->size() && i < buffer->num_frames(); i++) {
                    float sample = (*_externalAudioSamples)[i];
                    sample += bufferData[i];
                    sample = std::min(sample, 32768.f);
                    sample = std::max(sample, -32768.f);
                    bufferData[i] = sample;
                    takenSamples++;
                }
                if (takenSamples != 0) {
                    _externalAudioSamples->erase(_externalAudioSamples->begin(), _externalAudioSamples->begin() + takenSamples);
                }
            }
            _externalAudioSamplesMutex->Unlock();
        }
    }

    virtual std::string ToString() const override {
        return "CustomPostProcessing";
    }

    virtual void SetRuntimeSetting(webrtc::AudioProcessing::RuntimeSetting setting) override {
    }

private:
    std::vector<float> *_externalAudioSamples = nullptr;
    webrtc::Mutex *_externalAudioSamplesMutex = nullptr;
};

class MyAudioLevelHolder {
public:
    MyAudioLevelHolder() {
    }

    void set(GroupLevelValue value) {
        webrtc::MutexLock lock(&_mutex);
        _value = value;
    }
    
    GroupLevelValue get() {
        webrtc::MutexLock lock(&_mutex);
        return _value;
    }

private:
    webrtc::Mutex _mutex;
    GroupLevelValue _value;
};


class IncomingAudioChannel {
public:
    IncomingAudioChannel(
        ChannelManager *channelManager,
        webrtc::Call *call,
        webrtc::RtpTransport *rtpTransport,
        webrtc::UniqueRandomIdGenerator *randomIdGenerator,
        bool isRawPcm,
        ChannelId ssrc,
        int64_t userId,
        std::function<void(AudioSinkImpl::Update)> &&onAudioLevelUpdated,
        std::function<void(uint32_t, const AudioFrame &)> onAudioFrame,
        std::shared_ptr<Threads> threads,
        std::function<std::vector<uint8_t>(std::vector<uint8_t> const &, int64_t, bool, int32_t)> e2eEncryptDecrypt,
        std::map<int32_t, FrameTransformerPayloadType> const &payloadTypeMapping,
        std::function<void(uint32_t, uint8_t, bool)> setAudioLevelAndSpeech) :
    _threads(threads),
    _ssrc(ssrc),
    _channelManager(channelManager),
    _call(call) {
        _creationTimestamp = webrtc::TimeMillis();

        threads->getWorkerThread()->BlockingCall([this, rtpTransport, ssrc, onAudioFrame = std::move(onAudioFrame), onAudioLevelUpdated = std::move(onAudioLevelUpdated), isRawPcm, userId, e2eEncryptDecrypt, payloadTypeMapping, setAudioLevelAndSpeech]() mutable {
            webrtc::AudioOptions audioOptions;
            audioOptions.audio_jitter_buffer_fast_accelerate = true;
            audioOptions.audio_jitter_buffer_min_delay_ms = 50;

            std::string streamId = std::string("stream") + ssrc.name();

            _audioChannel = _channelManager->CreateVoiceChannel(_call, webrtc::MediaConfig(), std::string("audio") + uint32ToString(ssrc.networkSsrc), false, GroupNetworkManager::getDefaulCryptoOptions(), audioOptions);

            _threads->getNetworkThread()->BlockingCall([&]() {
                _audioChannel->SetRtpTransport(rtpTransport);
            });

            const uint8_t opusPTimeMs = 120;

            webrtc::Codec opusCodec = webrtc::CreateAudioCodec(111, "opus", 48000, 2);
            opusCodec.SetParam(webrtc::kCodecParamUseInbandFec, 1);
            opusCodec.SetParam(webrtc::kCodecParamPTime, opusPTimeMs);

            webrtc::Codec pcmCodec = webrtc::CreateAudioCodec(112, "l16", 48000, 1);

            auto outgoingAudioDescription = std::make_unique<webrtc::AudioContentDescription>();
            if (!isRawPcm) {
                outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
                outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
                outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
            }
            outgoingAudioDescription->set_rtcp_mux(true);
            outgoingAudioDescription->set_rtcp_reduced_size(true);
            outgoingAudioDescription->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
            outgoingAudioDescription->set_codecs({ opusCodec, pcmCodec });
            outgoingAudioDescription->set_bandwidth(1300000);

            auto incomingAudioDescription = std::make_unique<webrtc::AudioContentDescription>();
            if (!isRawPcm) {
                incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
                incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
                incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
            }
            incomingAudioDescription->set_rtcp_mux(true);
            incomingAudioDescription->set_rtcp_reduced_size(true);
            incomingAudioDescription->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);
            incomingAudioDescription->set_codecs({ opusCodec, pcmCodec });
            incomingAudioDescription->set_bandwidth(1300000);
            webrtc::StreamParams streamParams = webrtc::StreamParams::CreateLegacy(ssrc.networkSsrc);
            streamParams.set_stream_ids({ streamId });
            incomingAudioDescription->AddStream(streamParams);

            disablePayloadTypeDemuxing(_audioChannel);
            setLocalContent(_audioChannel, outgoingAudioDescription.get(), webrtc::SdpType::kOffer);
            setRemoteContent(_audioChannel, incomingAudioDescription.get(), webrtc::SdpType::kAnswer);

            outgoingAudioDescription.reset();
            incomingAudioDescription.reset();

            if (e2eEncryptDecrypt) {
                _audioChannel->receive_channel()->SetDepacketizerToDecoderFrameTransformer(_ssrc.networkSsrc, webrtc::make_ref_counted<FrameTransformer>(false, e2eEncryptDecrypt, userId, payloadTypeMapping, nullptr, [ssrc, setAudioLevelAndSpeech](uint8_t audioLevel, bool hasSpeech) {
                    setAudioLevelAndSpeech(ssrc.networkSsrc, audioLevel, hasSpeech);
                }));
            }

            if (_ssrc.actualSsrc != 1) {
                std::unique_ptr<AudioSinkImpl> audioLevelSink(new AudioSinkImpl(std::move(onAudioLevelUpdated), _ssrc, std::move(onAudioFrame)));
                _audioChannel->receive_channel()->SetRawAudioSink(ssrc.networkSsrc, std::move(audioLevelSink));
            }
        });

        _audioChannel->Enable(true);
    }

    ~IncomingAudioChannel() {
        _threads->getNetworkThread()->BlockingCall([&]() {
            _audioChannel->SetRtpTransport(nullptr);
        });
        _threads->getWorkerThread()->BlockingCall([this]() {
            _channelManager->DestroyChannel(_audioChannel);
            _audioChannel = nullptr;
        });
    }

    void setVolume(double value) {
        _threads->getWorkerThread()->BlockingCall([this, value]() {
            _audioChannel->receive_channel()->SetOutputVolume(_ssrc.networkSsrc, value);
        });
    }

    void updateActivity() {
        _activityTimestamp = webrtc::TimeMillis();
    }

    int64_t getActivity() {
        return _activityTimestamp;
    }

private:
    void OnSentPacket_w(const webrtc::SentPacketInfo& sent_packet) {
        _call->OnSentPacket(sent_packet);
    }

private:
    std::shared_ptr<Threads> _threads;
    ChannelId _ssrc;
    // Memory is managed by _channelManager
    VoiceChannel *_audioChannel = nullptr;
    // Memory is managed externally
    ChannelManager *_channelManager = nullptr;
    webrtc::Call *_call = nullptr;
    int64_t _creationTimestamp = 0;
    int64_t _activityTimestamp = 0;
};

class IncomingVideoChannel {
public:
    IncomingVideoChannel(
        ChannelManager *channelManager,
        webrtc::Call *call,
        webrtc::RtpTransport *rtpTransport,
        webrtc::UniqueRandomIdGenerator *randomIdGenerator,
        std::vector<webrtc::SdpVideoFormat> const &availableVideoFormats,
        GroupJoinVideoInformation sharedVideoInformation,
        uint32_t audioSsrc,
        int64_t userId,
        VideoChannelDescription::Quality minQuality,
        VideoChannelDescription::Quality maxQuality,
        GroupParticipantVideoInformation const &description,
        std::shared_ptr<Threads> threads,
        std::function<std::vector<uint8_t>(std::vector<uint8_t> const &, int64_t, bool, int32_t)> e2eEncryptDecrypt,
        std::map<int32_t, FrameTransformerPayloadType> const &payloadTypeMapping) :
    _threads(threads),
    _endpointId(description.endpointId),
    _channelManager(channelManager),
    _call(call),
    _requestedMinQuality(minQuality),
    _requestedMaxQuality(maxQuality) {
        _videoSink.reset(new VideoSinkImpl(_endpointId));

        // Every receiver registers the AV1 dependency descriptor, as an AV1 sender sends it (groupDependencyDescriptorExtensionId).
        uint32_t dependencyDescriptorId = 0;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        dependencyDescriptorId = groupDependencyDescriptorExtensionId(sharedVideoInformation.extensionMap);
#endif

        _threads->getWorkerThread()->BlockingCall([this, rtpTransport, &availableVideoFormats, &description, randomIdGenerator, e2eEncryptDecrypt, userId, payloadTypeMapping, dependencyDescriptorId]() mutable {
            uint32_t mid = randomIdGenerator->GenerateId();
            std::string streamId = std::string("video") + uint32ToString(mid);

            _videoBitrateAllocatorFactory = webrtc::CreateBuiltinVideoBitrateAllocatorFactory();

            auto payloadTypes = assignGroupVideoPayloadTypes(availableVideoFormats);
            std::vector<webrtc::Codec> codecs;
            for (const auto &payloadType : payloadTypes) {
                codecs.push_back(payloadType.videoCodec);
                if (payloadType.rtxCodec) {
                    codecs.push_back(payloadType.rtxCodec.value());
                }
            }

            auto outgoingVideoDescription = std::make_unique<webrtc::VideoContentDescription>();
            outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
            outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
            outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
            outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kVideoRotationUri, webrtc::RtpHeaderExtensionId(13)));
            if (dependencyDescriptorId != 0) {
                outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(kGroupDependencyDescriptorUri, webrtc::RtpHeaderExtensionId(dependencyDescriptorId)));
            }
            outgoingVideoDescription->set_rtcp_mux(true);
            outgoingVideoDescription->set_rtcp_reduced_size(true);
            outgoingVideoDescription->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
            outgoingVideoDescription->set_codecs(codecs);
            outgoingVideoDescription->set_bandwidth(1300000);

            webrtc::StreamParams videoRecvStreamParams;

            std::vector<uint32_t> allSsrcs;
            for (const auto &group : description.ssrcGroups) {
                if (group.ssrcs.empty()) {
                    continue;
                }
                for (auto ssrc : group.ssrcs) {
                    if (std::find(allSsrcs.begin(), allSsrcs.end(), ssrc) == allSsrcs.end()) {
                        allSsrcs.push_back(ssrc);
                    }
                }

                if (group.semantics == "SIM") {
                    if (_mainVideoSsrc == 0) {
                        _mainVideoSsrc = group.ssrcs[0];
                    }
                }

                webrtc::SsrcGroup parsedGroup(group.semantics, group.ssrcs);
                videoRecvStreamParams.ssrc_groups.push_back(parsedGroup);
            }
            videoRecvStreamParams.ssrcs = allSsrcs;

            if (_mainVideoSsrc == 0) {
                if (description.ssrcGroups.size() == 1 && !description.ssrcGroups[0].ssrcs.empty()) {
                    _mainVideoSsrc = description.ssrcGroups[0].ssrcs[0];
                }
            }

            videoRecvStreamParams.cname = "cname";
            videoRecvStreamParams.set_stream_ids({ streamId });

            auto incomingVideoDescription = std::make_unique<webrtc::VideoContentDescription>();
            incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
            incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
            incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
            incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kVideoRotationUri, webrtc::RtpHeaderExtensionId(13)));
            if (dependencyDescriptorId != 0) {
                incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(kGroupDependencyDescriptorUri, webrtc::RtpHeaderExtensionId(dependencyDescriptorId)));
            }
            incomingVideoDescription->set_rtcp_mux(true);
            incomingVideoDescription->set_rtcp_reduced_size(true);
            incomingVideoDescription->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);
            incomingVideoDescription->set_codecs(codecs);
            incomingVideoDescription->set_bandwidth(1300000);

            incomingVideoDescription->AddStream(videoRecvStreamParams);

            _videoChannel = _channelManager->CreateVideoChannel(_call, webrtc::MediaConfig(), std::string("video") + uint32ToString(mid), false, GroupNetworkManager::getDefaulCryptoOptions(), webrtc::VideoOptions(), _videoBitrateAllocatorFactory.get());

            _threads->getNetworkThread()->BlockingCall([&]() {
                _videoChannel->SetRtpTransport(rtpTransport);
            });

            setLocalContent(_videoChannel, outgoingVideoDescription.get(), webrtc::SdpType::kOffer);
            setRemoteContent(_videoChannel, incomingVideoDescription.get(), webrtc::SdpType::kAnswer);
            disablePayloadTypeDemuxing(_videoChannel);
            _videoChannel->receive_channel()->SetSink(_mainVideoSsrc, _videoSink.get());

            if (e2eEncryptDecrypt) {
                _videoChannel->receive_channel()->SetDepacketizerToDecoderFrameTransformer(_mainVideoSsrc, webrtc::make_ref_counted<FrameTransformer>(false, e2eEncryptDecrypt, userId, payloadTypeMapping, nullptr, nullptr));
            }
        });

        _videoChannel->Enable(true);
    }

    ~IncomingVideoChannel() {
        _videoChannel->Enable(false);
        _threads->getNetworkThread()->BlockingCall([&]() {
            _videoChannel->SetRtpTransport(nullptr);
        });
        _threads->getWorkerThread()->BlockingCall([this]() {
            _channelManager->DestroyChannel(_videoChannel);
            _videoChannel = nullptr;
        });
    }

    void addSink(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> impl) {
        _videoSink->addSink(impl);
    }

    std::vector<std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>> getSinks() {
        return _videoSink->getSinks();
    }

    std::string const &endpointId() {
        return _endpointId;
    }

    VideoChannelDescription::Quality requestedMinQuality() {
        return _requestedMinQuality;
    }

    VideoChannelDescription::Quality requestedMaxQuality() {
        return _requestedMaxQuality;
    }

    void setRequstedMinQuality(VideoChannelDescription::Quality quality) {
        _requestedMinQuality = quality;
    }

    void setRequstedMaxQuality(VideoChannelDescription::Quality quality) {
        _requestedMaxQuality = quality;
    }

    int32_t minPlayoutDelayMs() const {
        return _minPlayoutDelayMs;
    }

    // VideoChannelDescription::minPlayoutDelayMs: WebRTC's base minimum playout delay of the receive stream every
    // layer arrives on (the SFU rewrites them to the main SSRC). The stream holds it for the channel's life: M159
    // creates a receive stream once and reconfigures codecs on it in place (WebRtcVideoReceiveStream).
    void setMinPlayoutDelayMs(int32_t delayMs) {
        _minPlayoutDelayMs = delayMs;
        const uint32_t ssrc = _mainVideoSsrc;
        const int clamped = std::clamp(delayMs, 0, 10000);
        bool applied = false;
        _threads->getWorkerThread()->BlockingCall([&]() {
            applied = _videoChannel->receive_channel()->SetBaseMinimumPlayoutDelayMs(ssrc, clamped);
        });
        RTC_LOG(LS_INFO) << "IncomingVideoChannel: minimum playout delay " << clamped << " ms for endpoint "
                         << _endpointId << (applied ? "" : ", not applied (no receive stream)");
    }

    void setStats(std::optional<GroupInstanceStats::IncomingVideoStats> stats) {
        _stats = stats;
    }

    std::optional<GroupInstanceStats::IncomingVideoStats> getStats() {
        return _stats;
    }

private:
    void OnSentPacket_w(const webrtc::SentPacketInfo& sent_packet) {
        //_call->OnSentPacket(sent_packet);
    }

private:
    std::shared_ptr<Threads> _threads;
    uint32_t _mainVideoSsrc = 0;
    std::string _endpointId;
    std::unique_ptr<VideoSinkImpl> _videoSink;
    std::vector<GroupJoinPayloadVideoSourceGroup> _ssrcGroups;
    std::unique_ptr<webrtc::VideoBitrateAllocatorFactory> _videoBitrateAllocatorFactory;
    // Memory is managed by _channelManager
    VideoChannel *_videoChannel;
    // Memory is managed externally
    ChannelManager *_channelManager = nullptr;
    webrtc::Call *_call = nullptr;

    VideoChannelDescription::Quality _requestedMinQuality = VideoChannelDescription::Quality::Thumbnail;
    VideoChannelDescription::Quality _requestedMaxQuality = VideoChannelDescription::Quality::Thumbnail;
    int32_t _minPlayoutDelayMs = 0;

    std::optional<GroupInstanceStats::IncomingVideoStats> _stats;
};

class MissingSsrcPacketBuffer {
public:
    MissingSsrcPacketBuffer(int limit) :
    _limit(limit) {
    }

    ~MissingSsrcPacketBuffer() {
    }

    void add(uint32_t ssrc, webrtc::CopyOnWriteBuffer const &packet) {
        if (_packets.size() == _limit) {
            _packets.erase(_packets.begin());
        }
        _packets.push_back(std::make_pair(ssrc, packet));
    }

    std::vector<webrtc::CopyOnWriteBuffer> get(uint32_t ssrc) {
        std::vector<webrtc::CopyOnWriteBuffer> result;
        for (auto it = _packets.begin(); it != _packets.end(); ) {
            if (it->first == ssrc) {
                result.push_back(it->second);
                _packets.erase(it);
            } else {
                it++;
            }
        }
        return result;
    }

private:
    int _limit = 0;
    std::vector<std::pair<uint32_t, webrtc::CopyOnWriteBuffer>> _packets;

};

// Hands every 10 ms playout frame to GroupInstanceDescriptor::onPlayoutFrame,
// which may mix into it in place: Telegram-Mac's app-side broadcast player
// renders through it. Attached when the descriptor sets a frame hook; iOS
// attaches its player below the shared audio device instead and never sets it.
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

class CustomNetEqFactory: public webrtc::NetEqFactory {
public:
    virtual ~CustomNetEqFactory() = default;

    std::unique_ptr<webrtc::NetEq> Create(
        const webrtc::Environment& env,
        const webrtc::NetEq::Config& config,
        webrtc::scoped_refptr<webrtc::AudioDecoderFactory> decoder_factory
    ) const override {
        webrtc::NetEq::Config updatedConfig = config;
        updatedConfig.sample_rate_hz = 48000;
        return webrtc::DefaultNetEqFactory().Create(env, updatedConfig, std::move(decoder_factory));
    }
};

std::unique_ptr<webrtc::NetEqFactory> createNetEqFactory() {
    return std::make_unique<CustomNetEqFactory>();
}

class CustomEchoDetector : public webrtc::EchoDetector {
public:
    // (Re-)Initializes the submodule.
    virtual void Initialize(int capture_sample_rate_hz,
                            int num_capture_channels,
                            int render_sample_rate_hz,
                            int num_render_channels) override {
    }

    // Analysis (not changing) of the render signal.
    virtual void AnalyzeRenderAudio(webrtc::ArrayView<const float> render_audio) override {
    }

    // Analysis (not changing) of the capture signal.
    virtual void AnalyzeCaptureAudio(
                                     webrtc::ArrayView<const float> capture_audio) override {
    }

    // Collect current metrics from the echo detector.
    virtual Metrics GetMetrics() const override {
        return webrtc::EchoDetector::Metrics();
    }
};

template<typename T>
struct StateLogRecord {
    int64_t timestamp = 0;
    T record;

    explicit StateLogRecord(int32_t timestamp_, T &&record_) :
    timestamp(timestamp_),
    record(std::move(record_)) {
    }
};

struct NetworkStateLogRecord {
    bool isConnected = false;
    bool isFailed = false;

    bool operator==(NetworkStateLogRecord const &rhs) const {
        if (isConnected != rhs.isConnected) {
            return false;
        }
        if (isFailed != rhs.isFailed) {
            return false;
        }

        return true;
    }
};

struct NetworkBitrateLogRecord {
    int32_t bitrate = 0;
};

GroupLevelValue mappedAudioLevel(GroupLevelValue const &value) {
    GroupLevelValue result = value;
    result.level = result.level * 2.0f;
    return result;
}

} // namespace

class GroupInstanceCustomInternal : public std::enable_shared_from_this<GroupInstanceCustomInternal> {
public:
    GroupInstanceCustomInternal(GroupInstanceDescriptor &&descriptor, std::shared_ptr<Threads> threads) :
    _threads(std::move(threads)),
    _statsLogPath(descriptor.statsLogPath),
    _networkStateUpdated(descriptor.networkStateUpdated),
    _signalBarsUpdated(descriptor.signalBarsUpdated),
    _audioLevelsUpdated(descriptor.audioLevelsUpdated),
    _activitiesUpdated(descriptor.ssrcActivityUpdated),
    _onAudioFrame(descriptor.onAudioFrame),
    _onPlayoutFrame(std::move(descriptor.onPlayoutFrame)),
    _onCaptureFrame(std::move(descriptor.onCaptureFrame)),
    _requestMediaChannelDescriptions(descriptor.requestMediaChannelDescriptions),
    _dataChannelMessageReceived(descriptor.dataChannelMessageReceived),
    _videoCapture(descriptor.videoCapture),
    _videoCaptureSink(new VideoSinkImpl("VideoCapture")),
    _getVideoSource(descriptor.getVideoSource),
    _disableIncomingChannels(descriptor.disableIncomingChannels),
    _useDummyChannel(descriptor.useDummyChannel),
    // With DRED a fixed 40 kbit/s (GroupOpusDred.h), whatever the app asks; no DRED without usable weights.
    _outgoingAudioBitrateKbit(groupDredFixedPacketLossPercent(descriptor.dredFixedPacketLossPercent,
                                                              groupOpusDnnWeightsUsable(descriptor.opusDnnWeights)) > 0
                                  ? kGroupDredBitrateBps / 1000
                                  : descriptor.outgoingAudioBitrateKbit),
    _dredFixedPacketLossPercent(groupDredFixedPacketLossPercent(descriptor.dredFixedPacketLossPercent,
                                                                groupOpusDnnWeightsUsable(descriptor.opusDnnWeights))),
    _dredReceiveEnabled(groupDredReceiveEnabled(descriptor.dredReceiveEnabled,
                                                groupOpusDnnWeightsUsable(descriptor.opusDnnWeights))),
    _opusDnnWeights(descriptor.opusDnnWeights),
    _disableOutgoingAudioProcessing(descriptor.disableOutgoingAudioProcessing),
#ifdef WEBRTC_IOS
    _disableAudioInput(descriptor.disableAudioInput),
    _enableSystemMute(descriptor.ios_enableSystemMute),
#endif
    _isConference(descriptor.isConference),
    _minOutgoingVideoBitrateKbit(descriptor.minOutgoingVideoBitrateKbit),
    _videoContentType(descriptor.videoContentType),
    _iosInAppScreencast(descriptor.videoContentType == VideoContentType::Screencast && descriptor.iosInAppScreencast),
    _allowAv1ScreencastSending(descriptor.allowAv1ScreencastSending),
    _av1ScreencastLayers(descriptor.av1ScreencastLayers),
    _av1TestEncoderFails(descriptor.av1TestEncoderFails),
    _videoJitterTiming(descriptor.videoJitterTiming),
    _videoCodecPreferences(std::move(descriptor.videoCodecPreferences)),
    _e2eEncryptDecrypt(descriptor.e2eEncryptDecrypt),
    _eventLog(std::make_unique<webrtc::RtcEventLogNull>()),
    _webrtcEnvironment(webrtc::EnvironmentFactory().Create()),
    _netEqFactory(createNetEqFactory()),
    _createAudioDeviceModule(descriptor.createAudioDeviceModule),
    _createWrappedAudioDeviceModule(descriptor.createWrappedAudioDeviceModule),
    _initialInputDeviceId(std::move(descriptor.initialInputDeviceId)),
    _initialOutputDeviceId(std::move(descriptor.initialOutputDeviceId)),
    _missingPacketBuffer(50),
    _onMutedSpeechActivityDetected(std::move(descriptor.onMutedSpeechActivityDetected)) {
        assert(_threads->getMediaThread()->IsCurrent());

        _threads->getWorkerThread()->BlockingCall([this] {
            _workerThreadSafery = webrtc::PendingTaskSafetyFlag::Create();
        });
        _threads->getNetworkThread()->BlockingCall([this] {
            _networkThreadSafery = webrtc::PendingTaskSafetyFlag::Create();
        });

        if (_videoCapture) {
          assert(!_getVideoSource);
          _getVideoSource = videoCaptureToGetVideoSource(std::move(descriptor.videoCapture));
        }
        generateSsrcs();

        _noiseSuppressionConfiguration = std::make_shared<NoiseSuppressionConfiguration>(descriptor.initialEnableNoiseSuppression);

        _myAudioLevel = std::make_shared<MyAudioLevelHolder>();

        // A screencast's own level is its app audio's, measured where the recorder takes it (a share connection has
        // no microphone processor): an encrypted call's peers read it from the frame trailer only.
        _externalAudioRecorder.reset(new ExternalAudioRecorder(&_externalAudioSamples, &_externalAudioSamplesMutex, [myAudioLevel = _myAudioLevel](float level) {
            myAudioLevel->set(GroupLevelValue{ level, false });
        }));

        if (_e2eEncryptDecrypt) {
            _myAudioLevelAndSpeech = std::make_shared<AudioLevelAndSpeechHolder>();
        }
    }

    ~GroupInstanceCustomInternal() {
        // A later screen share no longer takes this connection's DRED trials (groupCustomEngineFieldTrialsForConnection).
        groupCustomEngineMainConnectionEnded(_mainConnectionTrialsToken);

        _incomingAudioChannels.clear();
        _incomingVideoChannels.clear();
        _serverBandwidthProbingVideoSsrc.reset();

        destroyOutgoingAudioChannel();
        destroyOutgoingVideoChannel();

        _threads->getNetworkThread()->BlockingCall([this]() {
            _rtpTransport->UnsubscribeSentPacket(this);
            // 8154's RtpTransportInternal cannot remove an RTCP subscriber, and the network manager's transport
            // outlives this engine (its teardown is posted): from now on the subscription does nothing.
            *_rtcpSubscriptionAlive = false;
        });

        _channelManager = nullptr;

        _threads->getWorkerThread()->BlockingCall([this]() {
            if (_audioDeviceModule) {
                _audioDeviceModule->Stop();
                _audioDeviceModule = nullptr;
            }
            _call.reset();
        });
    }

    void start() {
        _startTimestamp = webrtc::TimeMillis();

        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());

        // The audio allocation, DiscardPacketsWithUnknownSsrc, MixedCodecSimulcast (the screen share's Top mode) and,
        // with Opus DRED, its receive trials and a 40 kbit/s allocation: groupCustomEngineFieldTrials.
        // A screen share's connection keeps the call's DRED trials (groupCustomEngineFieldTrialsForConnection).
        webrtc::DeprecatedGlobalFieldTrials::Set(groupCustomEngineFieldTrialsForConnection(
            _videoContentType == VideoContentType::Screencast, _dredReceiveEnabled, _dredFixedPacketLossPercent > 0,
            &_mainConnectionTrialsToken));
        RTC_LOG(LS_INFO) << "GroupInstanceCustomImpl: Opus DRED "
            << groupOpusDredDescription(_dredFixedPacketLossPercent, _dredReceiveEnabled, _opusDnnWeights);
        if (_videoJitterTiming != GroupVideoJitterTiming::WebRtc) {
            RTC_LOG(LS_INFO) << "GroupInstanceCustomImpl: steady video timing is the reference engine's; WebRTC's timing";
        }

        bool takeAudioLevelFromNetwork = _e2eEncryptDecrypt == nullptr;

        _networkManager.reset(new ThreadLocalObject<GroupNetworkManager>(_threads->getNetworkThread(), [weak, threads = _threads, takeAudioLevelFromNetwork, env = _webrtcEnvironment] () mutable {
            return std::make_shared<GroupNetworkManager>(
                env,
                [=](const GroupNetworkManager::State &state) {
                    threads->getMediaThread()->PostTask([=] {
                        const auto strong = weak.lock();
                        if (!strong) {
                            return;
                        }
                        strong->setIsRtcConnected(state.isReadyToSendData);
                    });
                },
                [=](uint32_t ssrc, int payloadType) {
                    threads->getMediaThread()->PostTask([weak, ssrc, payloadType]() mutable {
                        if (const auto strong = weak.lock()) {
                            strong->receiveUnknownSsrcPacket(ssrc, payloadType);
                        }
                    });
                },
                [=](bool isDataChannelOpen) {
                    threads->getMediaThread()->PostTask([weak, isDataChannelOpen]() mutable {
                        if (const auto strong = weak.lock()) {
                            strong->updateIsDataChannelOpen(isDataChannelOpen);
                        }
                    });
                },
                [=](std::string const &message) {
                    threads->getMediaThread()->PostTask([weak, message]() {
                        if (const auto strong = weak.lock()) {
                            strong->receiveDataChannelMessage(message);
                        }
                    });
                },
                [=](uint32_t ssrc, uint8_t audioLevel, bool isSpeech) {
                    if (!takeAudioLevelFromNetwork) {
                        return;
                    }
                    threads->getMediaThread()->PostTask([weak, ssrc, audioLevel, isSpeech]() {
                        if (const auto strong = weak.lock()) {
                            strong->updateSsrcAudioLevel(ssrc, audioLevel, isSpeech);
                        }
                    });
                },
                !takeAudioLevelFromNetwork,
                [=](uint32_t ssrc) {
                    threads->getMediaThread()->PostTask([weak, ssrc]() {
                        if (const auto strong = weak.lock()) {
                            strong->updateSsrcActivity(ssrc);
                        }
                    });
                }, threads);
        }));

    #if USE_RNNOISE
        std::unique_ptr<webrtc::CustomProcessing> audioProcessor = nullptr;
    #endif
        if (_videoContentType != VideoContentType::Screencast) {
            int numChannels = 1;
#ifdef WEBRTC_IOS
            if (_disableAudioInput) {
                numChannels = 2;
            }
#endif
            PlatformInterface::SharedInstance()->configurePlatformAudio(numChannels);

    #if USE_RNNOISE
            audioProcessor = std::make_unique<AudioCapturePostProcessor>([myAudioLevel = _myAudioLevel](GroupLevelValue const &level) {
                if (myAudioLevel) {
                    myAudioLevel->set(level);
                }
            }, _noiseSuppressionConfiguration, nullptr, nullptr);
    #endif
        }

        _threads->getWorkerThread()->BlockingCall([this, isMuted = _isMuted]() mutable {
            _audioDeviceModule = createAudioDeviceModule();
            if (!_audioDeviceModule) {
                return;
            }

            bool isDeviceMuteAvailable = false;
            if (_audioDeviceModule->MicrophoneMuteIsAvailable(&isDeviceMuteAvailable) == 0) {
                if (isDeviceMuteAvailable) {
                    _audioDeviceModule->SetMicrophoneMute(isMuted);
                }
            }
        });

#if USE_RNNOISE
#ifdef WEBRTC_IOS
        if (_videoContentType == VideoContentType::Screencast && !_usesExternalAudioRecorder) {
            // External (screencast) audio has two possible consumers, and they must stay
            // mutually exclusive. When createAudioDeviceModule() produced the
            // FakeAudioDeviceModule, its ExternalAudioRecorder pumps the buffer straight
            // into the encoder and nothing else may touch it. Only when the host supplied
            // a real audio device module does capture run through APM, and then the samples
            // are injected there instead. Attaching both would drain the buffer twice and
            // sum consecutive 10 ms chunks into one frame. Decided from the module that was
            // actually created, not from which hooks are set, because a hook that returns
            // nothing also falls back to the fake module.
            audioProcessor = std::make_unique<AudioInjectionPostProcessor>(&_externalAudioSamples, &_externalAudioSamplesMutex);
        }
#endif
#endif

        webrtc::PeerConnectionFactoryDependencies peerConnectionFactoryDeps;
        peerConnectionFactoryDeps.signaling_thread = _threads->getMediaThread();
        peerConnectionFactoryDeps.network_thread = _threads->getNetworkThread();
        peerConnectionFactoryDeps.network_monitor_factory = PlatformInterface::SharedInstance()->createNetworkMonitorFactory();

        // Opus with the DRED weights (the decoders use them only with the receive trials on).
        peerConnectionFactoryDeps.audio_encoder_factory =
            CreateGroupAudioEncoderFactory(_dredFixedPacketLossPercent, _opusDnnWeights, true);
        peerConnectionFactoryDeps.audio_decoder_factory = CreateGroupAudioDecoderFactory(_opusDnnWeights, true);

        // preferHardwareEncoding is what selects the in-app screencast's encoder (DarwinInterface).
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_allowAv1ScreencastSending && _iosInAppScreencast) {
            // The in-app share may send its top layer in AV1 (decideAv1TopLayer turns the switch on); without the
            // Debug Settings switch the factory is today's.
            _av1TopLayer = std::make_shared<Av1TopLayerSwitch>();
#if defined(TGCALLS_ALLOW_TEST_KNOBS) && TGCALLS_ALLOW_TEST_KNOBS
            _av1TopLayer->setTestAv1Fails(_av1TestEncoderFails);
#endif
            const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
            const auto threads = _threads;
            _av1TopLayer->setOnFallback([weak, threads] {
                threads->getMediaThread()->PostTask([weak] {
                    if (const auto strong = weak.lock()) {
                        strong->onAv1TopLayerFailed();
                    }
                });
            });
            peerConnectionFactoryDeps.video_encoder_factory = PlatformInterface::SharedInstance()->makeScreencastVideoEncoderFactoryWithAv1TopLayer(_iosInAppScreencast, _av1TopLayer);
        } else {
            peerConnectionFactoryDeps.video_encoder_factory = PlatformInterface::SharedInstance()->makeVideoEncoderFactory(_iosInAppScreencast, _videoContentType == VideoContentType::Screencast);
        }
#else
        peerConnectionFactoryDeps.video_encoder_factory = PlatformInterface::SharedInstance()->makeVideoEncoderFactory(_iosInAppScreencast, _videoContentType == VideoContentType::Screencast);
#endif
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        // Every group call receives AV1 (GroupVideoPayloadTypes: 106/107 in every incoming channel). The decoder factory
        // must list it: WebRTC refuses a whole receive codec list holding one codec it cannot decode.
        peerConnectionFactoryDeps.video_decoder_factory = PlatformInterface::SharedInstance()->makeVideoDecoderFactoryWithAv1();
#else
        peerConnectionFactoryDeps.video_decoder_factory = PlatformInterface::SharedInstance()->makeVideoDecoderFactory();
#endif

#if USE_RNNOISE
        if (_audioLevelsUpdated && audioProcessor) {
            webrtc::BuiltinAudioProcessingBuilder builder;
            builder.SetCapturePostProcessing(std::move(audioProcessor));

            builder.SetEchoDetector(webrtc::make_ref_counted<CustomEchoDetector>());

            peerConnectionFactoryDeps.audio_processing_builder = webrtc::CustomAudioProcessing(builder.Build(_webrtcEnvironment));
        }
#endif

        peerConnectionFactoryDeps.adm = _audioDeviceModule;

        _availableVideoFormats = filterGroupVideoFormats(peerConnectionFactoryDeps.video_encoder_factory->GetSupportedFormats());

        _payloadTypeMapping.insert(std::make_pair(111, FrameTransformerPayloadType::Opus));
        auto tempVideoPayloadTypes = assignGroupVideoPayloadTypes(_availableVideoFormats);
        for (const auto &it : tempVideoPayloadTypes) {
            if (it.videoCodec.name == webrtc::kVp8CodecName) {
                _payloadTypeMapping.insert(std::make_pair((int32_t)it.videoCodec.id.value(), FrameTransformerPayloadType::VP8));
            } else if (it.videoCodec.name == webrtc::kH264CodecName) {
                _payloadTypeMapping.insert(std::make_pair((int32_t)it.videoCodec.id.value(), FrameTransformerPayloadType::H264));
            }
        }

        webrtc::EnableMedia(peerConnectionFactoryDeps);

        auto mediaEngine = peerConnectionFactoryDeps.media_factory->CreateMediaEngine(_webrtcEnvironment, peerConnectionFactoryDeps);

        _channelManager = ChannelManager::Create(
            _webrtcEnvironment,
            std::move(mediaEngine),
            _threads->getWorkerThread(),
            _threads->getNetworkThread()
        );

        setAudioInputDevice(_initialInputDeviceId);
        setAudioOutputDevice(_initialOutputDeviceId);

        _threads->getWorkerThread()->BlockingCall([&]() {
            webrtc::CallConfig callConfig(_webrtcEnvironment, _threads->getNetworkThread());
            callConfig.neteq_factory = _netEqFactory.get();
            callConfig.audio_state = _channelManager->media_engine()->voice().GetAudioState();
            _call = peerConnectionFactoryDeps.media_factory->CreateCall(std::move(callConfig));
        });

        _uniqueRandomIdGenerator.reset(new webrtc::UniqueRandomIdGenerator());

        _threads->getNetworkThread()->BlockingCall([this]() {
            _rtpTransport = _networkManager->getSyncAssumingSameThread()->getRtpTransport();
            _rtpTransport->SubscribeSentPacket(this, [this](const webrtc::SentPacketInfo &packet) {
                this->OnSentPacket_w(packet);
            });
            _rtpTransport->SubscribeRtcpPacketReceived(this, [this, alive = _rtcpSubscriptionAlive](webrtc::CopyOnWriteBuffer packet, std::optional<webrtc::Timestamp>, webrtc::EcnMarking) {
                if (!*alive) {
                    return;
                }
                this->OnRtcpPacketReceived_n(std::move(packet));
            });
        });

        _videoBitrateAllocatorFactory = webrtc::CreateBuiltinVideoBitrateAllocatorFactory();

        if (_audioLevelsUpdated) {
            beginLevelsTimer(100);
        }

        if (_getVideoSource) {
            setVideoSource(_getVideoSource, true);
        }

        if (_useDummyChannel && _videoContentType != VideoContentType::Screencast) {
            addIncomingAudioChannel(ChannelId(1), true);
        }

        if (_videoContentType == VideoContentType::Screencast) {
            setIsMuted(false);
        }

        /*if (_videoContentType != VideoContentType::Screencast) {
            createOutgoingAudioChannel();
        }*/

        beginLogTimer(0);
        //beginAudioChannelCleanupTimer(0);

        adjustBitratePreferences(true);

        beginRemoteConstraintsUpdateTimer(5000);
    }

    void beginLogTimer(int delayMs) {
        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }

            strong->writeStateLogRecords();
            strong->updateScreencastLayerSizesIfNeeded();

            strong->beginLogTimer(1000);
            
            //strong->generateVideoKeyframe();
        }, webrtc::TimeDelta::Millis(delayMs));
    }

    void writeStateLogRecords() {
        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        _threads->getWorkerThread()->PostTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }

            auto stats = strong->_call->GetStats();
            float sendBitrateKbps = ((float)stats.send_bandwidth_bps / 1000.0f);

            strong->_threads->getMediaThread()->PostTask([weak, sendBitrateKbps]() {
                auto strong = weak.lock();
                if (!strong) {
                    return;
                }

                float bitrateNorm = 16.0f;
                if (strong->_outgoingVideoChannel) {
                    bitrateNorm = 600.0f;
                }

                float signalBarsNorm = 4.0f;
                float adjustedQuality = sendBitrateKbps / bitrateNorm;
                adjustedQuality = fmaxf(0.0f, adjustedQuality);
                adjustedQuality = fminf(1.0f, adjustedQuality);
                if (strong->_signalBarsUpdated) {
                    strong->_signalBarsUpdated((int)(adjustedQuality * signalBarsNorm));
                }

                NetworkBitrateLogRecord networkBitrateLogRecord;
                networkBitrateLogRecord.bitrate = (int32_t)sendBitrateKbps;

                strong->_networkBitrateLogRecords.emplace_back(webrtc::TimeMillis(), std::move(networkBitrateLogRecord));
            });
        });
    }

    void destroyOutgoingVideoChannel() {
        if (!_outgoingVideoChannel) {
            return;
        }
        _outgoingVideoChannel->Enable(false);
        _threads->getNetworkThread()->BlockingCall([&]() {
            _outgoingVideoChannel->SetRtpTransport(nullptr);
        });
        _threads->getWorkerThread()->BlockingCall([this]() {
            _outgoingVideoChannel->send_channel()->SetVideoSend(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, nullptr, nullptr);
            _channelManager->DestroyChannel(_outgoingVideoChannel);
        });
        _outgoingVideoChannel = nullptr;
    }

    void createOutgoingVideoChannel() {
        if (_outgoingVideoChannel
            || _videoContentType == VideoContentType::None) {
            return;
        }
        configureVideoParams();

        if (!_selectedPayloadType) {
            RTC_LOG(LS_ERROR) << "Could not select payload type.";
            return;
        }
        decideAv1TopLayer();

        webrtc::VideoOptions videoOptions;
        if (_videoContentType == VideoContentType::Screencast) {
            #ifndef WEBRTC_IOS
            videoOptions.is_screencast = true;
            #endif
        }
        webrtc::MediaConfig mediaConfig;
        if (_iosInAppScreencast) {
            // Periodic bandwidth probes while the screen capture sends below its estimate (see
            // iosScreencastFieldTrial). This engine's field trials are the process's, so they also
            // run at the cap.
            mediaConfig.video.periodic_alr_bandwidth_probing = true;
            RTC_LOG(LS_INFO) << "Screencast: periodic bandwidth probing on";
        }
        _outgoingVideoChannel = _channelManager->CreateVideoChannel(_call.get(), mediaConfig, "1", false, GroupNetworkManager::getDefaulCryptoOptions(), videoOptions, _videoBitrateAllocatorFactory.get());
        if (!_outgoingVideoChannel) {
            RTC_LOG(LS_ERROR) << "Could not create outgoing video channel.";
            return;
        }
        _threads->getNetworkThread()->BlockingCall([&]() {
            _outgoingVideoChannel->SetRtpTransport(_rtpTransport);
        });

        webrtc::StreamParams videoSendStreamParams;

        std::vector<uint32_t> simulcastGroupSsrcs;
        std::vector<webrtc::SsrcGroup> fidGroups;
        for (const auto &layer : _outgoingVideoSsrcs.simulcastLayers) {
            simulcastGroupSsrcs.push_back(layer.ssrc);

            videoSendStreamParams.ssrcs.push_back(layer.ssrc);
            videoSendStreamParams.ssrcs.push_back(layer.fidSsrc);

            webrtc::SsrcGroup fidGroup(webrtc::kFidSsrcGroupSemantics, { layer.ssrc, layer.fidSsrc });
            fidGroups.push_back(fidGroup);
        }
        if (simulcastGroupSsrcs.size() > 1) {
            webrtc::SsrcGroup simulcastGroup(webrtc::kSimSsrcGroupSemantics, simulcastGroupSsrcs);
            videoSendStreamParams.ssrc_groups.push_back(simulcastGroup);

            GroupJoinPayloadVideoSourceGroup payloadSimulcastGroup;
            payloadSimulcastGroup.semantics = "SIM";
            payloadSimulcastGroup.ssrcs = simulcastGroupSsrcs;
        }

        for (auto fidGroup : fidGroups) {
            videoSendStreamParams.ssrc_groups.push_back(fidGroup);

            GroupJoinPayloadVideoSourceGroup payloadFidGroup;
            payloadFidGroup.semantics = "FID";
            payloadFidGroup.ssrcs = fidGroup.ssrcs;
        }

        videoSendStreamParams.cname = "cname";

        auto outgoingVideoDescription = std::make_unique<webrtc::VideoContentDescription>();
        // An AV1 share also sends the Dependency Descriptor, without which the SFU does not forward AV1: at the ID the
        // join response gives it, else the default (groupDependencyDescriptorExtensionId).
        auto outgoingVideoExtensions = _videoExtensionMap;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_av1TopLayerInUse) {
            const auto dependencyDescriptorId = groupDependencyDescriptorExtensionId(_sharedVideoInformation ? _sharedVideoInformation->extensionMap : std::vector<std::pair<uint32_t, std::string>>());
            if (dependencyDescriptorId != 0) {
                outgoingVideoExtensions.emplace_back(dependencyDescriptorId, kGroupDependencyDescriptorUri);
                RTC_LOG(LS_INFO) << "GroupAv1: dependency descriptor as header extension " << dependencyDescriptorId;
            } else {
                RTC_LOG(LS_WARNING) << "GroupAv1: no dependency descriptor: the server gives extension "
                    << kGroupDependencyDescriptorDefaultExtensionId << " to another header extension";
            }
        }
#endif
        for (const auto &extension : outgoingVideoExtensions) {
            outgoingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(extension.second, webrtc::RtpHeaderExtensionId(extension.first)));
        }
        outgoingVideoDescription->set_rtcp_mux(true);
        outgoingVideoDescription->set_rtcp_reduced_size(true);
        outgoingVideoDescription->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);
        std::vector<webrtc::Codec> outgoingVideoCodecs;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_av1TopLayerInUse && _av1ScreencastLayers != GroupAv1ScreencastLayers::Top) {
            // AV1 first, the send codec (Single: one stream; Every: WebRTC's AV1 simulcast); the base codec after it,
            // which WebRTC's encoder switch takes if AV1 fails (Av1TopLayerFactory's selector).
            for (const auto &payloadType : assignGroupVideoPayloadTypes({})) {
                if (payloadType.videoCodec.name == webrtc::kAv1CodecName) {
                    outgoingVideoCodecs.push_back(payloadType.videoCodec);
                    if (payloadType.rtxCodec) {
                        outgoingVideoCodecs.push_back(payloadType.rtxCodec.value());
                    }
                }
            }
        }
#endif
        outgoingVideoCodecs.push_back(_selectedPayloadType->videoCodec);
        if (_selectedPayloadType->rtxCodec) {
            outgoingVideoCodecs.push_back(_selectedPayloadType->rtxCodec.value());
        }
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_av1TopLayerInUse && _av1ScreencastLayers == GroupAv1ScreencastLayers::Top) {
            // After the base codec, so it stays the send codec: the top encoding names AV1 (setGroupAv1TopLayerCodecs,
            // WebRTC's mixed-codec simulcast), which needs AV1's payload types among the sender's codecs.
            for (const auto &payloadType : assignGroupVideoPayloadTypes({})) {
                if (payloadType.videoCodec.name == webrtc::kAv1CodecName) {
                    outgoingVideoCodecs.push_back(payloadType.videoCodec);
                    if (payloadType.rtxCodec) {
                        outgoingVideoCodecs.push_back(payloadType.rtxCodec.value());
                    }
                }
            }
        }
#endif
        outgoingVideoDescription->set_codecs(outgoingVideoCodecs);
        outgoingVideoDescription->set_bandwidth(1300000);
        outgoingVideoDescription->AddStream(videoSendStreamParams);

        auto incomingVideoDescription = std::make_unique<webrtc::VideoContentDescription>();
        // The send side's extensions are the remote description's (VideoChannel::SetRemoteContent_w).
        for (const auto &extension : outgoingVideoExtensions) {
            incomingVideoDescription->AddRtpHeaderExtension(webrtc::RtpExtension(extension.second, webrtc::RtpHeaderExtensionId(extension.first)));
        }
        incomingVideoDescription->set_rtcp_mux(true);
        incomingVideoDescription->set_rtcp_reduced_size(true);
        incomingVideoDescription->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
        incomingVideoDescription->set_codecs(outgoingVideoCodecs);
        incomingVideoDescription->set_bandwidth(1300000);

        _threads->getWorkerThread()->BlockingCall([&]() {
            // Local first, as an offerer's PeerConnection does: since M159 a remote answer applies the receive codecs the
            // local description set, and fails without them (the channel then never sends).
            setLocalContent(_outgoingVideoChannel, outgoingVideoDescription.get(), webrtc::SdpType::kOffer);
            setRemoteContent(_outgoingVideoChannel, incomingVideoDescription.get(), webrtc::SdpType::kAnswer);
            disablePayloadTypeDemuxing(_outgoingVideoChannel);

            if (_e2eEncryptDecrypt) {
                for (auto ssrc : simulcastGroupSsrcs) {
                    _outgoingVideoChannel->send_channel()->SetEncoderToPacketizerFrameTransformer(ssrc, webrtc::make_ref_counted<FrameTransformer>(true, _e2eEncryptDecrypt, int64_t(), _payloadTypeMapping, nullptr, nullptr));
                }
            }
        });

        adjustVideoSendParams();
        updateVideoSend();
    }

    // The outgoing source's frame size before adaptation, or (0, 0) while no frame has arrived.
    std::pair<int, int> currentOutgoingVideoFrameSize() {
        if (!_getVideoSource) {
            return std::make_pair(0, 0);
        }
        const auto source = _getVideoSource();
        webrtc::VideoTrackSourceInterface::Stats stats;
        if (!source || !source->GetStats(&stats)) {
            return std::make_pair(0, 0);
        }
        return std::make_pair(stats.input_width, stats.input_height);
    }

    // The in-app iOS screencast sizes its layers by the frame size, which changes when the phone
    // folds or rotates: called every second (the log timer).
    void updateScreencastLayerSizesIfNeeded() {
        if (!_iosInAppScreencast || !_outgoingVideoChannel) {
            return;
        }
        if (currentOutgoingVideoFrameSize() != _appliedScreencastFrameSize) {
            adjustVideoSendParams();
        }
    }

    // What GroupAv1Decision reads that is known before the join: the switch, the mode, the share, encryption, the chip.
    GroupAv1TopLayerInputs av1Inputs() const {
        GroupAv1TopLayerInputs inputs;
        inputs.allowed = _allowAv1ScreencastSending;
        inputs.layers = _av1ScreencastLayers;
        inputs.deviceCanEncode = _allowAv1ScreencastSending && PlatformInterface::SharedInstance()->canEncodeAv1Realtime();
        inputs.inAppScreencast = _iosInAppScreencast;
        inputs.encrypted = (bool)_e2eEncryptDecrypt;
        return inputs;
    }

    // Whether the screen share sends AV1 (GroupAv1Decision), and the log line that says so. Before the outgoing video
    // channel is created, after configureVideoParams chose the base codec.
    void decideAv1TopLayer() {
        auto inputs = av1Inputs();
        inputs.serverListsAv1 = _sharedVideoInformation && groupPayloadTypesListAv1(_sharedVideoInformation->payloadTypes);
        inputs.baseCodecName = _selectedPayloadType ? _selectedPayloadType->videoCodec.name : std::string();
        inputs.layerCount = (int)_outgoingVideoSsrcs.simulcastLayers.size();
        auto decision = decideGroupAv1TopLayer(inputs);
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (decision.useAv1 && !_av1TopLayer) {
            decision.useAv1 = false;
            decision.reason = "no AV1 encoder factory";
        }
        _av1TopLayerInUse = decision.useAv1;
        _av1TopLayerCodecsSet = false;
        if (_av1TopLayer) {
            _av1TopLayer->setLayers(_av1ScreencastLayers);
            _av1TopLayer->setEnabled(decision.useAv1);
        }
#else
        if (decision.useAv1) {
            decision.useAv1 = false;
            decision.reason = "no AV1 in this build";
        }
#endif
        if (decision.useAv1) {
            std::string layers;
            for (int i = 0; i + 1 < inputs.layerCount; i++) {
                layers += (_av1ScreencastLayers == GroupAv1ScreencastLayers::Every ? std::string("AV1") : inputs.baseCodecName) + ", ";
            }
            RTC_LOG(LS_INFO) << "GroupAv1: screen share layers: " << layers << "AV1";
        } else if (_allowAv1ScreencastSending) {
            RTC_LOG(LS_INFO) << "GroupAv1: not sending AV1: " << decision.reason
                << " (layers: " << inputs.layerCount << ", " << (inputs.baseCodecName.empty() ? std::string("no codec") : inputs.baseCodecName) << ")";
        }
    }

#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    // The top stream's AV1 encoder failed and H264 took over for good, at the screen share's own frame rate
    // (Av1TopStreamEncoder).
    void onAv1TopLayerFailed() {
        if (!_av1TopLayerInUse) {
            return;
        }
        _av1TopLayerInUse = false;
        if (_av1TopLayer) {
            _av1TopLayer->setEnabled(false);
        }
        RTC_LOG(LS_WARNING) << "GroupAv1: the AV1 encoder failed; the "
            << (_av1ScreencastLayers == GroupAv1ScreencastLayers::Top ? "layer" : "share") << " goes on in H264";
        // Every's scalability modes go with AV1.
        adjustVideoSendParams();
    }
#endif

    void adjustVideoSendParams() {
        if (!_outgoingVideoChannel) {
            return;
        }

#if TGCALLS_IOS_PRIVATE_CALL_SCREENCAST
        // The iOS screencast (in-app capture): top or only layer capped at 2 Mbit/s,
        // every layer up to 60 fps; see ScreencastSendParameters.h.
        if (_iosInAppScreencast) {
            // Layer sizes follow the frames (folding, rotation): see updateScreencastLayerSizesIfNeeded.
            const auto frameSize = currentOutgoingVideoFrameSize();
            _appliedScreencastFrameSize = frameSize;
            _threads->getWorkerThread()->BlockingCall([this, frameSize]() {
                webrtc::RtpParameters rtpParameters = _outgoingVideoChannel->send_channel()->GetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc);
                const auto layers = iosScreencastLayerParameters((int)rtpParameters.encodings.size(), frameSize.first, frameSize.second);
                const int minimumConstraintForLayer[3] = { 180, 360, 720 };
                // AV1 on every layer is WebRTC's AV1 simulcast: a scalability mode (with the scale, set below) on each
                // encoding, else WebRTC sends AV1 as one stream (IsCodecDisabledForSimulcast). L1T3: three temporal
                // layers in each stream, described by the dependency descriptor (SvtAv1Encoder). Cleared otherwise,
                // also when AV1 failed and the sender went on in H264.
                bool av1Simulcast = false;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
                av1Simulcast = _av1TopLayerInUse && _av1ScreencastLayers == GroupAv1ScreencastLayers::Every;
#endif
                for (size_t i = 0; i < rtpParameters.encodings.size() && i < layers.size(); i++) {
                    auto &encoding = rtpParameters.encodings[i];
                    if (layers[i].minBitrateBps > 0) {
                        encoding.min_bitrate_bps = layers[i].minBitrateBps;
                    }
                    encoding.max_bitrate_bps = layers[i].maxBitrateBps;
                    // An AV1 top layer runs at most 60 fps: its encoder drops frames above it (Av1TopStreamEncoder).
                    encoding.max_framerate = layers[i].maxFramerate;
                    // Also for a single layer (conference): the top layer is encoded at a video-like size.
                    encoding.scale_resolution_down_by = layers[i].scaleResolutionDownBy;
                    if (av1Simulcast) {
                        encoding.scalability_mode = webrtc::ScalabilityModeToString(webrtc::ScalabilityMode::kL1T3);
                    } else {
                        encoding.scalability_mode = std::nullopt;
                    }
                    if (rtpParameters.encodings.size() == 3) {
                        encoding.active = _outgoingVideoConstraint >= minimumConstraintForLayer[i];
                    }
                }

#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
                // Top: AV1 on the top layer, H264 below it; H264 on every layer once AV1 failed.
                if (_av1ScreencastLayers == GroupAv1ScreencastLayers::Top && (_av1TopLayerInUse || _av1TopLayerCodecsSet)) {
                    if (setGroupAv1TopLayerCodecs(rtpParameters, _av1TopLayerInUse)) {
                        _av1TopLayerCodecsSet = true;
                    }
                }
#endif

                const auto result = _outgoingVideoChannel->send_channel()->SetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, rtpParameters);
                const auto applied = _outgoingVideoChannel->send_channel()->GetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc);
                webrtc::StringBuilder description;
                for (size_t i = 0; i < applied.encodings.size(); i++) {
                    const auto &encoding = applied.encodings[i];
                    description << " {" << i << ": max " << encoding.max_bitrate_bps.value_or(-1)
                        << ", min " << encoding.min_bitrate_bps.value_or(-1)
                        << ", scale " << encoding.scale_resolution_down_by.value_or(-1.0)
                        << ", fps " << encoding.max_framerate.value_or(-1.0)
                        << ", active " << (encoding.active ? 1 : 0)
                        << (encoding.scalability_mode ? ", " + *encoding.scalability_mode : std::string())
                        << (encoding.codec ? ", " + encoding.codec->name : std::string()) << "}";
                }
                RTC_LOG(LS_INFO) << "Screencast send parameters for " << frameSize.first << "x" << frameSize.second
                    << (result.ok() ? "" : std::string(" rejected: ") + result.message()) << ", applied:" << description.str();
            });
            return;
        }
#endif

        if (_videoContentType == VideoContentType::Screencast) {
            _threads->getWorkerThread()->BlockingCall([this]() {
                webrtc::RtpParameters rtpParameters = _outgoingVideoChannel->send_channel()->GetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc);
                if (rtpParameters.encodings.size() == 3) {
                    for (int i = 0; i < (int)rtpParameters.encodings.size(); i++) {
                        if (i == 0) {
                            rtpParameters.encodings[i].min_bitrate_bps = 50000;
                            rtpParameters.encodings[i].max_bitrate_bps = 100000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 4.0;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 180;
                        } else if (i == 1) {
                            rtpParameters.encodings[i].min_bitrate_bps = 150000;
                            rtpParameters.encodings[i].max_bitrate_bps = 200000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 2.0;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 360;
                        } else if (i == 2) {
                            rtpParameters.encodings[i].min_bitrate_bps = 300000;
                            rtpParameters.encodings[i].max_bitrate_bps = 800000 + 100000;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 720;
                        }
                    }
                } else if (rtpParameters.encodings.size() == 2) {
                    for (int i = 0; i < (int)rtpParameters.encodings.size(); i++) {
                        if (i == 0) {
                            rtpParameters.encodings[i].min_bitrate_bps = 50000;
                            rtpParameters.encodings[i].max_bitrate_bps = 100000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 2.0;
                        } else if (i == 1) {
                            rtpParameters.encodings[i].min_bitrate_bps = 200000;
                            rtpParameters.encodings[i].max_bitrate_bps = 900000 + 100000;
                        }
                    }
                } else {
                    rtpParameters.encodings[0].max_bitrate_bps = (800000 + 100000) * 2;
                }

                _outgoingVideoChannel->send_channel()->SetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, rtpParameters);
            });
        } else {
            _threads->getWorkerThread()->BlockingCall([this]() {
                webrtc::RtpParameters rtpParameters = _outgoingVideoChannel->send_channel()->GetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc);
                if (rtpParameters.encodings.size() == 3) {
                    for (int i = 0; i < (int)rtpParameters.encodings.size(); i++) {
                        if (i == 0) {
                            rtpParameters.encodings[i].min_bitrate_bps = 50000;
                            rtpParameters.encodings[i].max_bitrate_bps = 60000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 4.0;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 180;
                        } else if (i == 1) {
                            rtpParameters.encodings[i].min_bitrate_bps = 100000;
                            rtpParameters.encodings[i].max_bitrate_bps = 110000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 2.0;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 360;
                        } else if (i == 2) {
                            rtpParameters.encodings[i].min_bitrate_bps = 300000;
                            rtpParameters.encodings[i].max_bitrate_bps = 800000 + 100000;
                            rtpParameters.encodings[i].active = _outgoingVideoConstraint >= 720;
                        }
                    }
                } else if (rtpParameters.encodings.size() == 2) {
                    for (int i = 0; i < (int)rtpParameters.encodings.size(); i++) {
                        if (i == 0) {
                            rtpParameters.encodings[i].min_bitrate_bps = 50000;
                            rtpParameters.encodings[i].max_bitrate_bps = 100000;
                            rtpParameters.encodings[i].scale_resolution_down_by = 4.0;
                        } else if (i == 1) {
                            rtpParameters.encodings[i].min_bitrate_bps = 200000;
                            rtpParameters.encodings[i].max_bitrate_bps = 900000 + 100000;
                        }
                    }
                } else {
                    rtpParameters.encodings[0].max_bitrate_bps = (800000 + 100000) * 2;
                }
                // One temporal layer per stream (VP8, VP9: H264 simulcast has none anyway), as before WebRTC dropped
                // the WebRTC-VP8ConferenceTemporalLayers trial that set it (its default is three).
                for (auto &encoding : rtpParameters.encodings) {
                    if (!encoding.scalability_mode) {
                        encoding.num_temporal_layers = 1;
                    }
                }

                _outgoingVideoChannel->send_channel()->SetRtpSendParameters(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, rtpParameters);
            });
        }
    }

    void updateVideoSend() {
        if (!_outgoingVideoChannel) {
            return;
        }

        webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> videoSource = _getVideoSource ? _getVideoSource() : nullptr;
        if (_getVideoSource) {
            _outgoingVideoChannel->Enable(true);
        } else {
            _outgoingVideoChannel->Enable(false);
        }
        _threads->getWorkerThread()->BlockingCall([this, videoSource]() {
            if (_getVideoSource) {
                _outgoingVideoChannel->send_channel()->SetVideoSend(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, nullptr, videoSource.get());
            } else {
                _outgoingVideoChannel->send_channel()->SetVideoSend(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, nullptr, nullptr);
            }
        });
    }
    
    void generateVideoKeyframe() {
        if (!_outgoingVideoChannel) {
            return;
        }
        _threads->getWorkerThread()->BlockingCall([this]() {
            auto sendChannel = _outgoingVideoChannel->send_channel();
            if (!sendChannel) {
                return;
            }
            sendChannel->GenerateSendKeyFrame(_outgoingVideoSsrcs.simulcastLayers[0].ssrc, {});
        });
    }

    void destroyOutgoingAudioChannel() {
        if (!_outgoingAudioChannel) {
            return;
        }

        _outgoingAudioChannel->Enable(false);
        _threads->getNetworkThread()->BlockingCall([&]() {
            _outgoingAudioChannel->SetRtpTransport(nullptr);
        });
        _threads->getWorkerThread()->BlockingCall([this]() {
            _outgoingAudioChannel->send_channel()->SetAudioSend(_outgoingAudioSsrc, false, nullptr, &_audioSource);
            _channelManager->DestroyChannel(_outgoingAudioChannel);
        });
        _outgoingAudioChannel = nullptr;
    }

    void createOutgoingAudioChannel() {
        if (_outgoingAudioChannel) {
            return;
        }

        webrtc::AudioOptions audioOptions;
        if (_disableOutgoingAudioProcessing || _videoContentType == VideoContentType::Screencast) {
            audioOptions.echo_cancellation = false;
            audioOptions.noise_suppression = false;
            audioOptions.auto_gain_control = false;
            audioOptions.highpass_filter = false;
            //audioOptions.typing_detection = false;
            //audioOptions.residual_echo_detector = false;
        } else {
            audioOptions.echo_cancellation = true;
            audioOptions.noise_suppression = true;
            //audioOptions.residual_echo_detector = true;
        }

        std::vector<std::string> streamIds;
        streamIds.push_back("1");

        _outgoingAudioChannel = _channelManager->CreateVoiceChannel(_call.get(), webrtc::MediaConfig(), "0", false, GroupNetworkManager::getDefaulCryptoOptions(), audioOptions);
        _threads->getNetworkThread()->BlockingCall([&]() {
            _outgoingAudioChannel->SetRtpTransport(_rtpTransport);
        });

        const uint8_t opusMinBitrateKbps = _outgoingAudioBitrateKbit;
        const uint8_t opusMaxBitrateKbps = _outgoingAudioBitrateKbit;
        const uint8_t opusStartBitrateKbps = _outgoingAudioBitrateKbit;
        const uint8_t opusPTimeMs = 120;

        webrtc::Codec opusCodec = webrtc::CreateAudioCodec(111, "opus", 48000, 2);
        opusCodec.AddFeedbackParam(webrtc::FeedbackParam(webrtc::kRtcpFbParamTransportCc));
        opusCodec.SetParam(webrtc::kCodecParamMinBitrate, opusMinBitrateKbps);
        opusCodec.SetParam(webrtc::kCodecParamStartBitrate, opusStartBitrateKbps);
        opusCodec.SetParam(webrtc::kCodecParamMaxBitrate, opusMaxBitrateKbps);
        opusCodec.SetParam(webrtc::kCodecParamUseInbandFec, 1);
        opusCodec.SetParam(webrtc::kCodecParamPTime, opusPTimeMs);

        auto outgoingAudioDescription = std::make_unique<webrtc::AudioContentDescription>();
        outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
        outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
        outgoingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
        outgoingAudioDescription->set_rtcp_mux(true);
        outgoingAudioDescription->set_rtcp_reduced_size(true);
        outgoingAudioDescription->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);
        outgoingAudioDescription->set_codecs({ opusCodec });
        outgoingAudioDescription->set_bandwidth(1300000);
        outgoingAudioDescription->AddStream(webrtc::StreamParams::CreateLegacy(_outgoingAudioSsrc));

        auto incomingAudioDescription = std::make_unique<webrtc::AudioContentDescription>();
        incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
        incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
        incomingAudioDescription->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));
        incomingAudioDescription->set_rtcp_mux(true);
        incomingAudioDescription->set_rtcp_reduced_size(true);
        incomingAudioDescription->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
        incomingAudioDescription->set_codecs({ opusCodec });
        incomingAudioDescription->set_bandwidth(1300000);

        _threads->getWorkerThread()->BlockingCall([&]() {
            setLocalContent(_outgoingAudioChannel, outgoingAudioDescription.get(), webrtc::SdpType::kOffer);
            setRemoteContent(_outgoingAudioChannel, incomingAudioDescription.get(), webrtc::SdpType::kAnswer);
            disablePayloadTypeDemuxing(_outgoingAudioChannel);

            if (_e2eEncryptDecrypt) {
                auto myAudioLevelAndSpeech = _myAudioLevelAndSpeech;
                _outgoingAudioChannel->send_channel()->SetEncoderToPacketizerFrameTransformer(_outgoingAudioSsrc, webrtc::make_ref_counted<FrameTransformer>(true, _e2eEncryptDecrypt, int64_t(), _payloadTypeMapping, [myAudioLevelAndSpeech]() -> std::pair<uint8_t, bool> {
                    if (myAudioLevelAndSpeech) {
                        return myAudioLevelAndSpeech->get();
                    } else {
                        return std::make_pair(0, false);
                    }
                }, nullptr));
            }
        });

        _outgoingAudioChannel->Enable(true);

        onUpdatedIsMuted();

        adjustBitratePreferences(false);
    }

    void stop() {
        _networkManager->perform([](GroupNetworkManager *networkManager) {
            networkManager->stop();
        });

        json11::Json::object statsLog;

        for (int i = (int)_networkStateLogRecords.size() - 1; i >= 1; i--) {
            // coalesce events within 5ms
            if (_networkStateLogRecords[i].timestamp - _networkStateLogRecords[i - 1].timestamp < 5) {
                _networkStateLogRecords.erase(_networkStateLogRecords.begin() + i - 1);
            }
        }

        for (int i = (int)_remoteNetworkStateLogRecords.size() - 1; i >= 1; i--) {
            // coalesce events within 5ms
            if (_remoteNetworkStateLogRecords[i].timestamp - _remoteNetworkStateLogRecords[i - 1].timestamp < 5) {
                _remoteNetworkStateLogRecords.erase(_remoteNetworkStateLogRecords.begin() + i - 1);
            }
        }

        json11::Json::array jsonNetworkStateLogRecords;
        int64_t baseTimestamp = 0;
        for (const auto &record : _networkStateLogRecords) {
            json11::Json::object jsonRecord;

            if (baseTimestamp == 0) {
                baseTimestamp = record.timestamp;
            }
            jsonRecord.insert(std::make_pair("t", json11::Json(std::to_string(record.timestamp - baseTimestamp))));
            jsonRecord.insert(std::make_pair("c", json11::Json(record.record.isConnected ? 1 : 0)));
            if (record.record.isFailed) {
                jsonRecord.insert(std::make_pair("failed", json11::Json(1)));
            }

            jsonNetworkStateLogRecords.push_back(std::move(jsonRecord));
        }
        statsLog.insert(std::make_pair("network", std::move(jsonNetworkStateLogRecords)));

        json11::Json::array jsonRemoteNetworkStateLogRecords;
        for (const auto &record : _remoteNetworkStateLogRecords) {
            json11::Json::object jsonRecord;

            jsonRecord.insert(std::make_pair("t", json11::Json(std::to_string(record.timestamp - baseTimestamp))));
            jsonRecord.insert(std::make_pair("c", json11::Json(record.record.isConnected ? 1 : 0)));
            if (record.record.isFailed) {
                jsonRecord.insert(std::make_pair("failed", json11::Json(1)));
            }

            jsonRemoteNetworkStateLogRecords.push_back(std::move(jsonRecord));
        }
        statsLog.insert(std::make_pair("remotenetwork", std::move(jsonRemoteNetworkStateLogRecords)));

        json11::Json::array jsonNetworkBitrateLogRecords;
        for (const auto &record : _networkBitrateLogRecords) {
            json11::Json::object jsonRecord;

            jsonRecord.insert(std::make_pair("b", json11::Json(record.record.bitrate)));

            jsonNetworkBitrateLogRecords.push_back(std::move(jsonRecord));
        }
        statsLog.insert(std::make_pair("bitrate", std::move(jsonNetworkBitrateLogRecords)));

        auto jsonStatsLog = json11::Json(std::move(statsLog));

        if (!_statsLogPath.empty()) {
            std::ofstream file;
            file.open(_statsLogPath);

            file << jsonStatsLog.dump();

            file.close();
        }
    }

    void updateSsrcAudioLevel(uint32_t ssrc, uint8_t audioLevel, bool isSpeech) {
        // Convert from -dBov (0 to -127 dBov) to linear scale
        // audioLevel of 0 means 0 dBov (maximum level)
        // audioLevel of 127 means -127 dBov (minimum level)
        float mappedLevel = pow(10.0f, -audioLevel / 20.0f);

        auto it = _audioLevels.find(ChannelId(ssrc));
        if (it != _audioLevels.end()) {
            it->second.value.level = fmax(it->second.value.level, mappedLevel);
            if (isSpeech) {
                it->second.value.voice = true;
            }
            it->second.timestamp = webrtc::TimeMillis();
        } else {
            InternalGroupLevelValue updated;
            updated.value.level = mappedLevel;
            updated.value.voice = isSpeech;
            updated.timestamp = webrtc::TimeMillis();
            _audioLevels.insert(std::make_pair(ChannelId(ssrc), std::move(updated)));
        }

        auto audioChannel = _incomingAudioChannels.find(ChannelId(ssrc));
        if (audioChannel != _incomingAudioChannels.end()) {
            audioChannel->second->updateActivity();
        }
    }

    void updateSsrcActivity(uint32_t ssrc) {
        auto it = _ssrcActivities.find(ChannelId(ssrc));
        if (it != _ssrcActivities.end()) {
            it->second.timestamp = webrtc::TimeMillis();
        } else {
            InternalGroupActivityValue updated;
            updated.timestamp = webrtc::TimeMillis();
            _ssrcActivities.insert(std::make_pair(ChannelId(ssrc), std::move(updated)));
        }
    }

    void beginLevelsTimer(int timeoutMs) {
        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }

            //int64_t timestamp = webrtc::TimeMillis();
            //int64_t maxSampleTimeout = 400;

            GroupLevelsUpdate levelsUpdate;
            levelsUpdate.updates.reserve(strong->_audioLevels.size() + 1);
            for (auto &it : strong->_audioLevels) {
                uint32_t effectiveSsrc = it.first.actualSsrc;
                if (std::find_if(levelsUpdate.updates.begin(), levelsUpdate.updates.end(), [&](GroupLevelUpdate const &item) {
                    return item.ssrc == effectiveSsrc;
                }) != levelsUpdate.updates.end()) {
                    continue;
                }
                levelsUpdate.updates.push_back(GroupLevelUpdate{
                    effectiveSsrc,
                    mappedAudioLevel(it.second.value),
                    });
                if (it.second.value.level > 0.001f) {
                    auto audioChannel = strong->_incomingAudioChannels.find(it.first);
                    if (audioChannel != strong->_incomingAudioChannels.end()) {
                        audioChannel->second->updateActivity();
                    }
                }
            }
            strong->_audioLevels.clear();

            auto myAudioLevel = strong->_myAudioLevel->get();
            myAudioLevel.isMuted = strong->_isMuted;
            levelsUpdate.updates.push_back(GroupLevelUpdate{ 0, mappedAudioLevel(myAudioLevel) });

            GroupActivitiesUpdate activitiesUpdate;
            activitiesUpdate.updates.reserve(strong->_ssrcActivities.size());
            for (auto &it : strong->_ssrcActivities) {
                uint32_t effectiveSsrc = it.first.actualSsrc;
                if (std::find_if(activitiesUpdate.updates.begin(), activitiesUpdate.updates.end(), [&](GroupActivityUpdate const &item) {
                    return item.ssrc == effectiveSsrc;
                }) != activitiesUpdate.updates.end()) {
                    continue;
                }
                activitiesUpdate.updates.push_back(GroupActivityUpdate{
                    effectiveSsrc
                });
            }
            strong->_ssrcActivities.clear();

            if (strong->_audioLevelsUpdated) {
                strong->_audioLevelsUpdated(levelsUpdate);
            }
            if (strong->_activitiesUpdated) {
                strong->_activitiesUpdated(activitiesUpdate);
            }

            if (strong->_myAudioLevelAndSpeech) {
                uint8_t compressedAudioLevel = 0;

                // Convert from linear scale to -dBov (0 to -127 dBov)
                // audioLevel of 0 means 0 dBov (maximum level)
                // audioLevel of 127 means -127 dBov (minimum level)
                if (myAudioLevel.level > 0.0f) {
                    float dBov = 20.0f * log10(myAudioLevel.level);
                    compressedAudioLevel = static_cast<uint8_t>(std::clamp(static_cast<int>(-dBov), 0, 127));
                } else {
                    compressedAudioLevel = 127; // Minimum level (-127 dBov)
                }

                strong->_myAudioLevelAndSpeech->set(compressedAudioLevel, myAudioLevel.voice && !myAudioLevel.isMuted);
            }
            bool isSpeech = myAudioLevel.voice && !myAudioLevel.isMuted;
            strong->_networkManager->perform([isSpeech = isSpeech](GroupNetworkManager *networkManager) {
                networkManager->setOutgoingVoiceActivity(isSpeech);
            });

            strong->beginLevelsTimer(100);
        }, webrtc::TimeDelta::Millis(timeoutMs));
    }

    void beginAudioChannelCleanupTimer(int delayMs) {
        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }

            auto timestamp = webrtc::TimeMillis();

            std::vector<ChannelId> removeChannels;
            for (const auto &it : strong->_incomingAudioChannels) {
                if (it.first.networkSsrc == 1) {
                    continue;
                }
                auto activity = it.second->getActivity();
                if (activity < timestamp - 1000) {
                    removeChannels.push_back(it.first);
                }
            }

            for (const auto &channelId : removeChannels) {
                strong->removeIncomingAudioChannel(channelId);
            }

            strong->beginAudioChannelCleanupTimer(500);
        }, webrtc::TimeDelta::Millis(delayMs));
    }

    void beginRemoteConstraintsUpdateTimer(int delayMs) {
        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }

            strong->maybeUpdateRemoteVideoConstraints();

            strong->beginRemoteConstraintsUpdateTimer(5000);
        }, webrtc::TimeDelta::Millis(delayMs));
    }

    void configureVideoParams() {
        if (!_sharedVideoInformation) {
            return;
        }
        if (_selectedPayloadType) {
            // Already configured.
            return;
        }

        _availablePayloadTypes = assignGroupVideoPayloadTypes(_availableVideoFormats);
        if (_availablePayloadTypes.empty()) {
            return;
        }

        for (const auto &payloadType : _availablePayloadTypes) {
            GroupJoinPayloadVideoPayloadType payload;
            payload.id = payloadType.videoCodec.id;
            payload.name = payloadType.videoCodec.name;
            payload.clockrate = payloadType.videoCodec.clockrate;
            payload.channels = 0;

            std::vector<GroupJoinPayloadVideoPayloadType::FeedbackType> feedbackTypes;

            GroupJoinPayloadVideoPayloadType::FeedbackType fbGoogRemb;
            fbGoogRemb.type = "goog-remb";
            feedbackTypes.push_back(fbGoogRemb);

            GroupJoinPayloadVideoPayloadType::FeedbackType fbTransportCc;
            fbTransportCc.type = "transport-cc";
            feedbackTypes.push_back(fbTransportCc);

            GroupJoinPayloadVideoPayloadType::FeedbackType fbCcmFir;
            fbCcmFir.type = "ccm";
            fbCcmFir.subtype = "fir";
            feedbackTypes.push_back(fbCcmFir);

            GroupJoinPayloadVideoPayloadType::FeedbackType fbNack;
            fbNack.type = "nack";
            feedbackTypes.push_back(fbNack);

            GroupJoinPayloadVideoPayloadType::FeedbackType fbNackPli;
            fbNackPli.type = "nack";
            fbNackPli.subtype = "pli";
            feedbackTypes.push_back(fbNackPli);

            payload.feedbackTypes = feedbackTypes;
            payload.parameters = {};

            _videoPayloadTypes.push_back(std::move(payload));

            if (payloadType.rtxCodec) {
                GroupJoinPayloadVideoPayloadType rtxPayload;
                rtxPayload.id = payloadType.rtxCodec->id;
                rtxPayload.name = payloadType.rtxCodec->name;
                rtxPayload.clockrate = payloadType.rtxCodec->clockrate;
                rtxPayload.parameters.push_back(std::make_pair("apt", intToString(payloadType.videoCodec.id)));
                _videoPayloadTypes.push_back(std::move(rtxPayload));
            }
        }

        std::vector<std::string> codecPriorities;
        for (const auto name : _videoCodecPreferences) {
            std::string codecName;
            switch (name) {
            case VideoCodecName::VP8: {
                codecName = webrtc::kVp8CodecName;
                break;
            }
            case VideoCodecName::VP9: {
                codecName = webrtc::kVp9CodecName;
                break;
            }
            case VideoCodecName::H264: {
                codecName = webrtc::kH264CodecName;
                break;
            }
            default: {
                break;
            }
            }
            if (codecName.size() != 0) {
                codecPriorities.push_back(std::move(codecName));
            }
        }
        std::vector<std::string> defaultCodecPriorities = {
            webrtc::kVp8CodecName,
            webrtc::kVp9CodecName
        };

        bool enableH264 = false;
        for (const auto &payloadType : _sharedVideoInformation->payloadTypes) {
            if (payloadType.name == webrtc::kH264CodecName) {
                enableH264 = true;
                break;
            }
        }
        if (enableH264) {
            defaultCodecPriorities.insert(defaultCodecPriorities.begin(), webrtc::kH264CodecName);
        }

        for (const auto &name : defaultCodecPriorities) {
            if (std::find(codecPriorities.begin(), codecPriorities.end(), name) == codecPriorities.end()) {
                codecPriorities.push_back(name);
            }
        }

        for (const auto &codecName : codecPriorities) {
            if (_selectedPayloadType) {
                break;
            }
            for (const auto &payloadType : _availablePayloadTypes) {
                if (payloadType.videoCodec.name == codecName) {
                    _selectedPayloadType = payloadType;
                    break;
                }
            }
        }
        if (!_selectedPayloadType) {
            return;
        }

        if (_videoContentType == VideoContentType::Screencast) {
            const auto profileLevelId = _selectedPayloadType->videoCodec.params.find("profile-level-id");
            RTC_LOG(LS_INFO) << "Screencast video codec: " << _selectedPayloadType->videoCodec.name
                << ", profile-level-id: " << (profileLevelId != _selectedPayloadType->videoCodec.params.end() ? profileLevelId->second : std::string("none"));
        }

        _videoExtensionMap.emplace_back(1, webrtc::RtpExtension::kAudioLevelUri);
        _videoExtensionMap.emplace_back(2, webrtc::RtpExtension::kAbsSendTimeUri);
        _videoExtensionMap.emplace_back(3, webrtc::RtpExtension::kTransportSequenceNumberUri);
        _videoExtensionMap.emplace_back(13, webrtc::RtpExtension::kVideoRotationUri);
    }

    void OnSentPacket_w(const webrtc::SentPacketInfo& sent_packet) {
        _call->OnSentPacket(sent_packet);
    }

    void OnRtcpPacketReceived_n(webrtc::CopyOnWriteBuffer packet) {
        if (_call) {
            _threads->getWorkerThread()->PostTask([this, packet]() {
                _call->Receiver()->DeliverRtcpPacket(packet);
            });
        }
    }

    void adjustBitratePreferences(bool resetStartBitrate) {
        webrtc::BitrateConstraints preferences;
        webrtc::BitrateSettings settings;
        if (_getVideoSource) {
            preferences.min_bitrate_bps = _minOutgoingVideoBitrateKbit * 1024;
            if (resetStartBitrate) {
                preferences.start_bitrate_bps = std::max(preferences.min_bitrate_bps, 400 * 1000);
            }
            if (_videoContentType == VideoContentType::Screencast) {
#ifdef WEBRTC_IOS
                if (_iosInAppScreencast) {
                    preferences.max_bitrate_bps = std::max(preferences.min_bitrate_bps, iosScreencastTotalMaxBitrateBps());
                } else {
                    preferences.max_bitrate_bps = std::max(preferences.min_bitrate_bps, (1020 + 32) * 1000);
                }
#else
                preferences.max_bitrate_bps = std::max(preferences.min_bitrate_bps, (1020 + 32) * 1000);
#endif
            } else {
                preferences.max_bitrate_bps = std::max(preferences.min_bitrate_bps, (1020 + 32) * 1000);
            }
        } else {
            preferences.min_bitrate_bps = 32000;
            if (resetStartBitrate) {
                preferences.start_bitrate_bps = 32000;
            }
            preferences.max_bitrate_bps = 32000;
        }

        settings.min_bitrate_bps = preferences.min_bitrate_bps;
        settings.start_bitrate_bps = preferences.start_bitrate_bps;
        settings.max_bitrate_bps = preferences.max_bitrate_bps;

        _threads->getWorkerThread()->BlockingCall([&]() {
            _call->GetTransportControllerSend()->SetSdpBitrateParameters(preferences);
            _call->SetClientBitratePreferences(settings);
        });
    }

    void setIsRtcConnected(bool isConnected) {
        if (_isRtcConnected == isConnected) {
            return;
        }
        _isRtcConnected = isConnected;

        RTC_LOG(LS_INFO) << formatTimestampMillis(webrtc::TimeMillis()) << ": " << "setIsRtcConnected: " << _isRtcConnected;

        updateIsConnected();
    }

    void updateIsConnected() {
        bool isEffectivelyConnected = false;
        switch (_connectionMode) {
            case GroupConnectionMode::GroupConnectionModeNone: {
                isEffectivelyConnected = false;
                break;
            }
            case GroupConnectionMode::GroupConnectionModeRtc: {
                isEffectivelyConnected = _isRtcConnected;
                break;
            }
        }

        GroupNetworkState effectiveNetworkState;
        effectiveNetworkState.isConnected = isEffectivelyConnected;
        effectiveNetworkState.connectionMode = _connectionMode;

        if (_effectiveNetworkState.isConnected != effectiveNetworkState.isConnected) {
            _effectiveNetworkState = effectiveNetworkState;

            if (_networkStateUpdated) {
                _networkStateUpdated(_effectiveNetworkState);
            }
        }

        NetworkStateLogRecord record;
        record.isConnected = effectiveNetworkState.isConnected;
        record.isFailed = false;

        if (effectiveNetworkState.isConnected && !_hasBeenConnected) {
            _hasBeenConnected = true;
            auto connectionTimeMs = webrtc::TimeMillis() - _startTimestamp;
            RTC_LOG(LS_INFO) << "Connected in " << connectionTimeMs << " ms";
        }

        if (!_currentNetworkStateLogRecord || !(_currentNetworkStateLogRecord.value() == record)) {
            _currentNetworkStateLogRecord = record;
            _networkStateLogRecords.emplace_back(webrtc::TimeMillis(), std::move(record));
        }
    }

    void updateIsDataChannelOpen(bool isDataChannelOpen) {
        if (_isDataChannelOpen == isDataChannelOpen) {
            return;
        }
        _isDataChannelOpen = isDataChannelOpen;

        if (_isDataChannelOpen) {
            maybeUpdateRemoteVideoConstraints();
        }
    }

    void receiveUnknownSsrcPacket(uint32_t ssrc, int payloadType) {
        if (ssrc == _outgoingAudioSsrc) {
            return;
        }

        auto ssrcInfo = _channelBySsrc.find(ssrc);
        if (ssrcInfo == _channelBySsrc.end()) {
            // opus
            if (payloadType == 111) {
                maybeRequestUnknownSsrc(ssrc);
            }
        } else {
            switch (ssrcInfo->second.type) {
                case ChannelSsrcInfo::Type::Audio: {
                    const auto it = _incomingAudioChannels.find(ChannelId(ssrc));
                    if (it != _incomingAudioChannels.end()) {
                        it->second->updateActivity();
                    }

                    break;
                }
                case ChannelSsrcInfo::Type::Video: {
                    break;
                }
                default: {
                    break;
                }
            }
        }
    }

    void receiveRtcpPacket(webrtc::CopyOnWriteBuffer const &packet, int64_t timestamp) {
        _threads->getWorkerThread()->PostTask([this, packet]() {
            _call->Receiver()->DeliverRtcpPacket(packet);
        });
    }

    void receiveDataChannelMessage(std::string const &message) {
        // Forward to app callback (for ActiveVideoSsrcs, etc.)
        if (_dataChannelMessageReceived) {
            _dataChannelMessageReceived(message);
        }

        std::string parsingError;
        auto json = json11::Json::parse(message, parsingError);
        if (json.type() != json11::Json::OBJECT) {
            RTC_LOG(LS_WARNING) << "receiveDataChannelMessage: error parsing message: " << parsingError;
            return;
        }

        if (json.is_object()) {
            const auto colibriClass = json.object_items().find("colibriClass");
            if (colibriClass != json.object_items().end() && colibriClass->second.is_string()) {
                const auto messageType = colibriClass->second.string_value();
                if (messageType == "SenderVideoConstraints") {
                    const auto videoConstraints = json.object_items().find("videoConstraints");
                    if (videoConstraints != json.object_items().end() && videoConstraints->second.is_object()) {
                        const auto idealHeight = videoConstraints->second.object_items().find("idealHeight");
                        if (idealHeight != videoConstraints->second.object_items().end() && idealHeight->second.is_number()) {
                            int outgoingVideoConstraint = idealHeight->second.int_value();
                            if (_outgoingVideoConstraint != outgoingVideoConstraint) {
                                if (_outgoingVideoConstraint > outgoingVideoConstraint) {
                                    _pendingOutgoingVideoConstraint = outgoingVideoConstraint;

                                    int requestId = _pendingOutgoingVideoConstraintRequestId;
                                    _pendingOutgoingVideoConstraintRequestId += 1;

                                    const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
                                    _threads->getMediaThread()->PostDelayedTask([weak, requestId]() {
                                        auto strong = weak.lock();
                                        if (!strong) {
                                            return;
                                        }
                                        if (strong->_pendingOutgoingVideoConstraint != -1 && strong->_pendingOutgoingVideoConstraintRequestId == requestId) {
                                            if (strong->_outgoingVideoConstraint != strong->_pendingOutgoingVideoConstraint) {
                                                strong->_outgoingVideoConstraint = strong->_pendingOutgoingVideoConstraint;
                                                strong->adjustVideoSendParams();
                                            }
                                            strong->_pendingOutgoingVideoConstraint = -1;
                                        }
                                    }, webrtc::TimeDelta::Millis(2000));
                                } else {
                                    _pendingOutgoingVideoConstraint = -1;
                                    _pendingOutgoingVideoConstraintRequestId += 1;
                                    _outgoingVideoConstraint = outgoingVideoConstraint;
                                    adjustVideoSendParams();
                                }
                            }
                        }
                    }
                } else if (messageType == "DebugMessage") {
                    const auto message = json.object_items().find("message");
                    if (message != json.object_items().end() && message->second.is_string()) {
                        std::vector<std::string> parts = splitString(message->second.string_value(), '\n');
                        for (const auto &part : parts) {
                            std::string cleanString = part;
                            std::size_t index = cleanString.find("=");
                            if (index == std::string::npos) {
                                continue;
                            }
                            cleanString.erase(cleanString.begin(), cleanString.begin() + index + 1);

                            index = cleanString.find("target=");
                            if (index == std::string::npos) {
                                continue;
                            }

                            std::string endpointId = cleanString.substr(0, index);
                            cleanString.erase(cleanString.begin(), cleanString.begin() + index + 7);

                            index = cleanString.find("p/");
                            if (index == std::string::npos) {
                                continue;
                            }

                            std::string targetQuality = cleanString.substr(0, index);
                            cleanString.erase(cleanString.begin(), cleanString.begin() + index + 2);

                            index = cleanString.find("ideal=");
                            if (index == std::string::npos) {
                                continue;
                            }

                            cleanString.erase(cleanString.begin(), cleanString.begin() + index + 6);

                            index = cleanString.find("p/");
                            if (index == std::string::npos) {
                                continue;
                            }

                            std::string availableQuality = cleanString.substr(0, index);

                            for (const auto &it : _incomingVideoChannels) {
                                if (it.second->endpointId() == endpointId) {
                                    GroupInstanceStats::IncomingVideoStats incomingVideoStats;
                                    incomingVideoStats.receivingQuality = stringToInt(targetQuality);
                                    incomingVideoStats.availableQuality = stringToInt(availableQuality);
                                    it.second->setStats(incomingVideoStats);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    void maybeRequestUnknownSsrc(uint32_t ssrc) {
        if (!_requestMediaChannelDescriptions) {
            MediaChannelDescription description;
            description.audioSsrc = ssrc;
            processMediaChannelDescriptionsResponse(-1, {description});
            return;
        }

        for (const auto &it : _requestedMediaChannelDescriptions) {
            if (std::find(it.second.ssrcs.begin(), it.second.ssrcs.end(), ssrc) != it.second.ssrcs.end()) {
                return;
            }
        }

        int requestId = _nextMediaChannelDescriptionsRequestId;
        _nextMediaChannelDescriptionsRequestId += 1;

        std::vector<uint32_t> requestSsrcs = { ssrc };

        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());
        auto task = _requestMediaChannelDescriptions(requestSsrcs, [weak, threads = _threads, requestId](std::vector<MediaChannelDescription> &&descriptions) {
            threads->getMediaThread()->PostTask([weak, requestId, descriptions = std::move(descriptions)]() mutable {
                auto strong = weak.lock();
                if (!strong) {
                    return;
                }

                strong->processMediaChannelDescriptionsResponse(requestId, descriptions);
            });
        });
        _requestedMediaChannelDescriptions.insert(std::make_pair(requestId, RequestedMediaChannelDescriptions(task, std::move(requestSsrcs))));
    }

    void processMediaChannelDescriptionsResponse(int requestId, std::vector<MediaChannelDescription> const &descriptions) {
        _requestedMediaChannelDescriptions.erase(requestId);

        if (_disableIncomingChannels) {
            return;
        }

        for (const auto &description : descriptions) {
            switch (description.type) {
                case MediaChannelDescription::Type::Audio: {
                    if (description.audioSsrc != 0) {
                        addIncomingAudioChannel(ChannelId(description.audioSsrc), description.userId);
                    }
                    break;
                }
                case MediaChannelDescription::Type::Video: {
                    break;
                }
                default: {
                    break;
                }
            }
        }
    }

    void maybeDeliverBufferedPackets(uint32_t ssrc) {
        // TODO: Re-enable after implementing custom transport
        /*auto packets = _missingPacketBuffer.get(ssrc);
        if (packets.size() != 0) {
            auto it = _ssrcMapping.find(ssrc);
            if (it != _ssrcMapping.end()) {
                for (const auto &packet : packets) {
                    _threads->getNetworkThread()->BlockingCall([this, packet]() {
                        _rtpTransport->DemuxPacketInternal(packet, -1);
                    });
                }
            }
        }*/
    }

    void maybeUpdateRemoteVideoConstraints() {
        if (!_isDataChannelOpen) {
            return;
        }

        std::string pinnedEndpoint;

        json11::Json::object json;
        json.insert(std::make_pair("colibriClass", json11::Json("ReceiverVideoConstraints")));

        json11::Json::object defaultConstraints;
        defaultConstraints.insert(std::make_pair("maxHeight", json11::Json(0)));
        json.insert(std::make_pair("defaultConstraints", json11::Json(std::move(defaultConstraints))));

        json11::Json::array onStageEndpoints;
        json11::Json::object constraints;

        for (const auto &incomingVideoChannel : _incomingVideoChannels) {
            json11::Json::object selectedConstraint;

            switch (incomingVideoChannel.second->requestedMinQuality()) {
                case VideoChannelDescription::Quality::Full: {
                    selectedConstraint.insert(std::make_pair("minHeight", json11::Json(720)));
                    break;
                }
                case VideoChannelDescription::Quality::Medium: {
                    selectedConstraint.insert(std::make_pair("minHeight", json11::Json(360)));
                    break;
                }
                case VideoChannelDescription::Quality::Thumbnail: {
                    selectedConstraint.insert(std::make_pair("minHeight", json11::Json(180)));
                    break;
                }
                default: {
                    break;
                }
            }
            switch (incomingVideoChannel.second->requestedMaxQuality()) {
                case VideoChannelDescription::Quality::Full: {
                    onStageEndpoints.push_back(json11::Json(incomingVideoChannel.first.endpointId));
                    selectedConstraint.insert(std::make_pair("maxHeight", json11::Json(720)));
                    break;
                }
                case VideoChannelDescription::Quality::Medium: {
                    selectedConstraint.insert(std::make_pair("maxHeight", json11::Json(360)));
                    break;
                }
                case VideoChannelDescription::Quality::Thumbnail: {
                    selectedConstraint.insert(std::make_pair("maxHeight", json11::Json(180)));
                    break;
                }
                default: {
                    break;
                }
            }

            constraints.insert(std::make_pair(incomingVideoChannel.first.endpointId, json11::Json(std::move(selectedConstraint))));
        }

        json.insert(std::make_pair("onStageEndpoints", json11::Json(std::move(onStageEndpoints))));
        json.insert(std::make_pair("constraints", json11::Json(std::move(constraints))));

        std::string result = json11::Json(std::move(json)).dump();
        _networkManager->perform([result = std::move(result)](GroupNetworkManager *networkManager) {
            networkManager->sendDataChannelMessage(result);
        });
    }

    void setConnectionMode(GroupConnectionMode connectionMode) {
        if (_connectionMode != connectionMode || connectionMode == GroupConnectionMode::GroupConnectionModeNone) {
            GroupConnectionMode previousMode = _connectionMode;
            _connectionMode = connectionMode;
            onConnectionModeUpdated(previousMode);
            
            GroupNetworkState effectiveNetworkState = _effectiveNetworkState;
            effectiveNetworkState.connectionMode = _connectionMode;

            if (_effectiveNetworkState.connectionMode != effectiveNetworkState.connectionMode) {
                _effectiveNetworkState = effectiveNetworkState;

                if (_networkStateUpdated) {
                    _networkStateUpdated(_effectiveNetworkState);
                }
            }
        }
    }

    void onConnectionModeUpdated(GroupConnectionMode previousMode) {
        RTC_CHECK(_connectionMode != previousMode || _connectionMode == GroupConnectionMode::GroupConnectionModeNone);

        if (previousMode == GroupConnectionMode::GroupConnectionModeRtc) {
            _networkManager->perform([](GroupNetworkManager *networkManager) {
                networkManager->stop();
            });
        }

        if (_connectionMode == GroupConnectionMode::GroupConnectionModeNone) {
            destroyOutgoingAudioChannel();
            destroyOutgoingVideoChannel();

            // Regenerate and reconfigure.
            generateSsrcs();

            if (!_isMuted) {
                createOutgoingAudioChannel();
            }
            createOutgoingVideoChannel();
        }

        switch (_connectionMode) {
            case GroupConnectionMode::GroupConnectionModeNone: {
                break;
            }
            case GroupConnectionMode::GroupConnectionModeRtc: {
                _networkManager->perform([](GroupNetworkManager *networkManager) {
                    networkManager->start();
                });
                break;
            }
            default: {
                RTC_FATAL() << "Unknown connectionMode";
                break;
            }
        }

        updateIsConnected();
    }

    void generateSsrcs() {
        auto generator = std::mt19937(std::random_device()());
        auto distribution = std::uniform_int_distribution<uint32_t>();
        do {
            _outgoingAudioSsrc = distribution(generator) & 0x7fffffffU;
        } while (!_outgoingAudioSsrc);

        uint32_t outgoingVideoSsrcBase = _outgoingAudioSsrc + 1;
        int numVideoSimulcastLayers = 3;
        if (_isConference) {
            numVideoSimulcastLayers = 1;
        } else if (_videoContentType == VideoContentType::Screencast) {
            // An AV1 share in Single joins with one layer (GroupAv1Decision): the SSRCs go into the join request, before
            // the server's answer says whether it takes AV1; without it that layer goes out in H264.
            numVideoSimulcastLayers = groupAv1JoinsWithSingleLayer(av1Inputs()) ? 1 : 2;
        }
        _outgoingVideoSsrcs.simulcastLayers.clear();
        for (int layerIndex = 0; layerIndex < numVideoSimulcastLayers; layerIndex++) {
            _outgoingVideoSsrcs.simulcastLayers.push_back(VideoSsrcs::SimulcastLayer(outgoingVideoSsrcBase + layerIndex * 2 + 0, outgoingVideoSsrcBase + layerIndex * 2 + 1));
        }

        _videoSourceGroups.clear();

        std::vector<uint32_t> simulcastGroupSsrcs;
        std::vector<webrtc::SsrcGroup> fidGroups;
        for (const auto &layer : _outgoingVideoSsrcs.simulcastLayers) {
            simulcastGroupSsrcs.push_back(layer.ssrc);

            webrtc::SsrcGroup fidGroup(webrtc::kFidSsrcGroupSemantics, { layer.ssrc, layer.fidSsrc });
            fidGroups.push_back(fidGroup);
        }
        if (simulcastGroupSsrcs.size() > 1) {
            webrtc::SsrcGroup simulcastGroup(webrtc::kSimSsrcGroupSemantics, simulcastGroupSsrcs);

            GroupJoinPayloadVideoSourceGroup payloadSimulcastGroup;
            payloadSimulcastGroup.semantics = "SIM";
            payloadSimulcastGroup.ssrcs = simulcastGroupSsrcs;
            _videoSourceGroups.push_back(payloadSimulcastGroup);
        }

        for (auto fidGroup : fidGroups) {
            GroupJoinPayloadVideoSourceGroup payloadFidGroup;
            payloadFidGroup.semantics = "FID";
            payloadFidGroup.ssrcs = fidGroup.ssrcs;
            _videoSourceGroups.push_back(payloadFidGroup);
        }
    }

    void emitJoinPayload(std::function<void(GroupJoinPayload const &)> completion) {
        _networkManager->perform([outgoingAudioSsrc = _outgoingAudioSsrc, /*videoPayloadTypes = _videoPayloadTypes, videoExtensionMap = _videoExtensionMap, */videoSourceGroups = _videoSourceGroups, videoContentType = _videoContentType, completion](GroupNetworkManager *networkManager) {
            GroupJoinInternalPayload payload;

            payload.audioSsrc = outgoingAudioSsrc;

            if (videoContentType != VideoContentType::None) {
                GroupParticipantVideoInformation videoInformation;
                videoInformation.ssrcGroups = videoSourceGroups;
                payload.videoInformation = std::move(videoInformation);
            }

            GroupJoinTransportDescription transportDescription;

            auto localIceParameters = networkManager->getLocalIceParameters();
            transportDescription.ufrag = localIceParameters.ufrag;
            transportDescription.pwd = localIceParameters.pwd;

            auto localFingerprint = networkManager->getLocalFingerprint();
            if (localFingerprint) {
                GroupJoinTransportDescription::Fingerprint serializedFingerprint;
                serializedFingerprint.hash = localFingerprint->algorithm;
                serializedFingerprint.fingerprint = localFingerprint->GetRfc4572Fingerprint();
                serializedFingerprint.setup = "passive";
                transportDescription.fingerprints.push_back(std::move(serializedFingerprint));
            }

            payload.transport = std::move(transportDescription);

            GroupJoinPayload result;
            result.audioSsrc = payload.audioSsrc;
            result.json = payload.serialize();
            completion(result);
        });
    }

    void setVideoSource(std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource, bool isInitializing) {
        bool resetBitrate = (!_getVideoSource) != (!getVideoSource) && !isInitializing;
        if (!isInitializing && _getVideoSource && getVideoSource && getVideoSource() == _getVideoSource()) {
            return;
        }

        _getVideoSource = std::move(getVideoSource);
        updateVideoSend();
        if (resetBitrate) {
            adjustBitratePreferences(true);
        }
    }

    void setVideoCapture(std::shared_ptr<VideoCaptureInterface> videoCapture, bool isInitializing) {
        _videoCapture = videoCapture;
        setVideoSource(videoCaptureToGetVideoSource(std::move(videoCapture)), isInitializing);
    }

    void setAudioOutputDevice(const std::string &id) {
#ifndef WEBRTC_IOS
        _threads->getWorkerThread()->BlockingCall([&] {
            SetAudioOutputDeviceById(_audioDeviceModule.get(), id);
        });
#endif // WEBRTC_IOS
    }

    void setAudioInputDevice(const std::string &id) {
#ifndef WEBRTC_IOS
        _threads->getWorkerThread()->BlockingCall([&] {
            SetAudioInputDeviceById(_audioDeviceModule.get(), id);
        });
#endif // WEBRTC_IOS
    }

    void addExternalAudioSamples(std::vector<uint8_t> &&samples) {
        appendGroupExternalAudioSamples(_externalAudioSamples, _externalAudioSamplesMutex, samples);
    }

    void setJoinResponsePayload(std::string const &payload) {
        RTC_LOG(LS_INFO) << formatTimestampMillis(webrtc::TimeMillis()) << ": " << "setJoinResponsePayload: " << payload;

        auto parsedPayload = GroupJoinResponsePayload::parse(payload);
        if (!parsedPayload) {
            RTC_LOG(LS_ERROR) << "Could not parse json response payload";
            return;
        }

        _sharedVideoInformation = parsedPayload->videoInformation;

        _serverBandwidthProbingVideoSsrc.reset();

        if (parsedPayload->videoInformation && parsedPayload->videoInformation->serverVideoBandwidthProbingSsrc) {
            setServerBandwidthProbingChannelSsrc(parsedPayload->videoInformation->serverVideoBandwidthProbingSsrc);
        }

        _networkManager->perform([parsedTransport = parsedPayload->transport](GroupNetworkManager *networkManager) {
            PeerIceParameters remoteIceParameters;
            remoteIceParameters.ufrag = parsedTransport.ufrag;
            remoteIceParameters.pwd = parsedTransport.pwd;

            std::vector<webrtc::Candidate> iceCandidates;
            for (auto const &candidate : parsedTransport.candidates) {
                webrtc::SocketAddress address(candidate.ip, stringToInt(candidate.port));

                webrtc::Candidate parsedCandidate(
                    /*component=*/stringToInt(candidate.component),
                    /*protocol=*/candidate.protocol,
                    /*address=*/address,
                    /*priority=*/stringToUInt32(candidate.priority),
                    /*username=*/parsedTransport.ufrag,
                    /*password=*/parsedTransport.pwd,
                    /*type=*/groupIceCandidateType(candidate.type),
                    /*generation=*/stringToUInt32(candidate.generation),
                    /*foundation=*/candidate.foundation,
                    /*network_id=*/stringToUInt16(candidate.network),
                    /*network_cost=*/0
                );
                iceCandidates.push_back(parsedCandidate);
            }

            std::unique_ptr<webrtc::SSLFingerprint> fingerprint;
            if (parsedTransport.fingerprints.size() != 0) {
                fingerprint = webrtc::SSLFingerprint::CreateUniqueFromRfc4572(parsedTransport.fingerprints[0].hash, parsedTransport.fingerprints[0].fingerprint);
            }

            networkManager->setRemoteParams(remoteIceParameters, iceCandidates, fingerprint.get());
        });

        configureVideoParams();
        createOutgoingVideoChannel();

        adjustBitratePreferences(true);

        if (!_pendingRequestedVideo.empty()) {
            setRequestedVideoChannels(std::move(_pendingRequestedVideo));
            _pendingRequestedVideo.clear();
        }
    }

    void setServerBandwidthProbingChannelSsrc(uint32_t probingSsrc) {
        RTC_CHECK(probingSsrc);

        if (!_sharedVideoInformation || _availablePayloadTypes.empty()) {
            return;
        }

        GroupParticipantVideoInformation videoInformation;

        GroupJoinPayloadVideoSourceGroup sourceGroup;
        sourceGroup.ssrcs.push_back(probingSsrc);
        sourceGroup.semantics = "SIM";

        videoInformation.ssrcGroups.push_back(std::move(sourceGroup));

        _serverBandwidthProbingVideoSsrc.reset(new IncomingVideoChannel(
            _channelManager.get(),
            _call.get(),
            _rtpTransport,
            _uniqueRandomIdGenerator.get(),
            _availableVideoFormats,
            _sharedVideoInformation.value(),
            123456,
            int64_t(),
            VideoChannelDescription::Quality::Thumbnail,
            VideoChannelDescription::Quality::Thumbnail,
            videoInformation,
            _threads,
            _e2eEncryptDecrypt,
            _payloadTypeMapping
        ));

        ChannelSsrcInfo mapping;
        mapping.type = ChannelSsrcInfo::Type::Video;
        mapping.allSsrcs.push_back(probingSsrc);
        _channelBySsrc.insert(std::make_pair(probingSsrc, std::move(mapping)));
    }

    void removeSsrcs(std::vector<uint32_t> ssrcs) {
    }

    void removeIncomingVideoSource(uint32_t ssrc) {
    }

    void setIsMuted(bool isMuted) {
        if (_isMuted == isMuted) {
            return;
        }
        _isMuted = isMuted;

        if (!_isMuted && !_outgoingAudioChannel) {
            createOutgoingAudioChannel();
        }

        onUpdatedIsMuted();
    }

    void onUpdatedIsMuted() {
        if (_outgoingAudioChannel) {
            _threads->getWorkerThread()->BlockingCall([this]() {
                _outgoingAudioChannel->send_channel()->SetAudioSend(_outgoingAudioSsrc, !_isMuted, nullptr, &_audioSource);

                if (_audioDeviceModule) {
                    bool isDeviceMuteAvailable = false;
                    if (_audioDeviceModule->MicrophoneMuteIsAvailable(&isDeviceMuteAvailable) == 0) {
                        if (isDeviceMuteAvailable) {
                            _audioDeviceModule->SetMicrophoneMute(_isMuted);
                        }
                    }
                }
            });

            _outgoingAudioChannel->Enable(!_isMuted);
        } else {
            _threads->getWorkerThread()->BlockingCall([this]() {
                if (_audioDeviceModule) {
                    bool isDeviceMuteAvailable = false;
                    if (_audioDeviceModule->MicrophoneMuteIsAvailable(&isDeviceMuteAvailable) == 0) {
                        if (isDeviceMuteAvailable) {
                            _audioDeviceModule->SetMicrophoneMute(_isMuted);
                        }
                    }
                }
            });

        }
    }

    void setIsNoiseSuppressionEnabled(bool isNoiseSuppressionEnabled) {
        _noiseSuppressionConfiguration->isEnabled = isNoiseSuppressionEnabled;
    }

    void addOutgoingVideoOutput(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
        _videoCaptureSink->addSink(sink);

        if (_videoCapture) {
            _videoCapture->setOutput(_videoCaptureSink);
        }
    }

    void addIncomingVideoOutput(std::string const &endpointId, std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
        if (_sharedVideoInformation && endpointId == _sharedVideoInformation->endpointId) {
            if (_videoCapture) {
                _videoCaptureSink->addSink(sink);
                _videoCapture->setOutput(_videoCaptureSink);
            }
        } else {
            auto it = _incomingVideoChannels.find(VideoChannelId(endpointId));
            if (it != _incomingVideoChannels.end()) {
                it->second->addSink(sink);
            } else {
                _pendingVideoSinks[VideoChannelId(endpointId)].push_back(sink);
            }
        }
    }

    void addIncomingAudioChannel(ChannelId ssrc, int64_t userId, bool isRawPcm = false) {
        if (_incomingAudioChannels.find(ssrc) != _incomingAudioChannels.end()) {
            return;
        }

        if (_incomingAudioChannels.size() > 10) {
            auto timestamp = webrtc::TimeMillis();

            int64_t minActivity = INT64_MAX;
            ChannelId minActivityChannelId(0, 0);

            for (const auto &it : _incomingAudioChannels) {
                if (it.first.networkSsrc == 1) {
                    continue;
                }
                auto activity = it.second->getActivity();
                if (activity < minActivity && activity < timestamp - 1000) {
                    minActivity = activity;
                    minActivityChannelId = it.first;
                }
            }

            if (minActivityChannelId.networkSsrc != 0) {
                removeIncomingAudioChannel(minActivityChannelId);
            }

            if (_incomingAudioChannels.size() > 10) {
                // Wait until there is a channel that hasn't been active in 1 second
                return;
            }
        }

        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());

        std::function<void(AudioSinkImpl::Update)> onAudioSinkUpdate;
        if (ssrc.actualSsrc != ssrc.networkSsrc) {
            if (_audioLevelsUpdated) {
                onAudioSinkUpdate = [weak, ssrc = ssrc, threads = _threads](AudioSinkImpl::Update update) {
                    threads->getMediaThread()->PostTask([weak, ssrc, update]() {
                        auto strong = weak.lock();
                        if (!strong) {
                            return;
                        }

                        auto it = strong->_audioLevels.find(ChannelId(ssrc));
                        if (it != strong->_audioLevels.end()) {
                            it->second.value.level = fmax(it->second.value.level, update.level);
                            if (update.hasSpeech) {
                                it->second.value.voice = true;
                            }
                            it->second.timestamp = webrtc::TimeMillis();
                        } else {
                            InternalGroupLevelValue updated;
                            updated.value.level = update.level;
                            updated.value.voice = update.hasSpeech;
                            updated.timestamp = webrtc::TimeMillis();
                            strong->_audioLevels.insert(std::make_pair(ChannelId(ssrc), std::move(updated)));
                        }
                    });
                };
            }
        }

        std::unique_ptr<IncomingAudioChannel> channel(new IncomingAudioChannel(
          _channelManager.get(),
            _call.get(),
            _rtpTransport,
            _uniqueRandomIdGenerator.get(),
            isRawPcm,
            ssrc,
            userId,
            std::move(onAudioSinkUpdate),
            _onAudioFrame,
            _threads,
            _e2eEncryptDecrypt,
            _payloadTypeMapping,
            [weak, threads = _threads](uint32_t ssrc, uint8_t audioLevel, bool hasSpeech) {
                threads->getMediaThread()->PostTask([weak, ssrc, audioLevel, hasSpeech]() {
                    if (const auto strong = weak.lock()) {
                        strong->updateSsrcAudioLevel(ssrc, audioLevel, hasSpeech);
                    }
                });
            }
        ));

        auto volume = _volumeBySsrc.find(ssrc.actualSsrc);
        if (volume != _volumeBySsrc.end()) {
            channel->setVolume(volume->second);
        }

        _incomingAudioChannels.insert(std::make_pair(ssrc, std::move(channel)));

        auto currentMapping = _channelBySsrc.find(ssrc.networkSsrc);
        if (currentMapping != _channelBySsrc.end()) {
            if (currentMapping->second.type == ChannelSsrcInfo::Type::Audio) {
                if (std::find(currentMapping->second.allSsrcs.begin(), currentMapping->second.allSsrcs.end(), ssrc.networkSsrc) == currentMapping->second.allSsrcs.end()) {
                    currentMapping->second.allSsrcs.push_back(ssrc.networkSsrc);
                }
            }
        } else {
            ChannelSsrcInfo mapping;
            mapping.type = ChannelSsrcInfo::Type::Audio;
            mapping.allSsrcs.push_back(ssrc.networkSsrc);
            _channelBySsrc.insert(std::make_pair(ssrc.networkSsrc, std::move(mapping)));
        }

        maybeDeliverBufferedPackets(ssrc.networkSsrc);

        adjustBitratePreferences(false);
    }

    void removeIncomingAudioChannel(ChannelId const &channelId) {
        const auto it = _incomingAudioChannels.find(channelId);
        if (it != _incomingAudioChannels.end()) {
            _incomingAudioChannels.erase(it);
        }

        auto currentMapping = _channelBySsrc.find(channelId.networkSsrc);
        if (currentMapping != _channelBySsrc.end()) {
            if (currentMapping->second.type == ChannelSsrcInfo::Type::Audio) {
                auto ssrcs = currentMapping->second.allSsrcs;
                for (auto ssrc : ssrcs) {
                    auto it = _channelBySsrc.find(ssrc);
                    if (it != _channelBySsrc.end()) {
                        _channelBySsrc.erase(it);
                    }
                }
            }
        }
    }

    void addIncomingVideoChannel(uint32_t audioSsrc, int64_t userId, GroupParticipantVideoInformation const &videoInformation, VideoChannelDescription::Quality minQuality, VideoChannelDescription::Quality maxQuality) {
        if (!_sharedVideoInformation) {
            return;
        }
        // A channel without a single ssrc would take the endpoint's slot and keep
        // the real channel from being created when its ssrcs arrive.
        bool hasSsrc = false;
        for (const auto &group : videoInformation.ssrcGroups) {
            if (!group.ssrcs.empty()) {
                hasSsrc = true;
                break;
            }
        }
        if (!hasSsrc) {
            return;
        }
        if (_incomingVideoChannels.find(VideoChannelId(videoInformation.endpointId)) != _incomingVideoChannels.end()) {
            return;
        }

        const auto weak = std::weak_ptr<GroupInstanceCustomInternal>(shared_from_this());

        std::unique_ptr<IncomingVideoChannel> channel(new IncomingVideoChannel(
            _channelManager.get(),
            _call.get(),
            _rtpTransport,
            _uniqueRandomIdGenerator.get(),
            _availableVideoFormats,
            _sharedVideoInformation.value(),
            audioSsrc,
            userId,
            minQuality,
            maxQuality,
            videoInformation,
            _threads,
            _e2eEncryptDecrypt,
            _payloadTypeMapping
        ));

        const auto pendingSinks = _pendingVideoSinks.find(VideoChannelId(videoInformation.endpointId));
        if (pendingSinks != _pendingVideoSinks.end()) {
            for (const auto &sink : pendingSinks->second) {
                channel->addSink(sink);
            }

            _pendingVideoSinks.erase(pendingSinks);
        }

        _incomingVideoChannels.insert(std::make_pair(VideoChannelId(videoInformation.endpointId), std::move(channel)));

        std::vector<uint32_t> allSsrcs;
        for (const auto &group : videoInformation.ssrcGroups) {
            for (auto ssrc : group.ssrcs) {
                if (std::find(allSsrcs.begin(), allSsrcs.end(), ssrc) == allSsrcs.end()) {
                    allSsrcs.push_back(ssrc);
                }
            }
        }

        for (auto ssrc : allSsrcs) {
            ChannelSsrcInfo mapping;
            mapping.type = ChannelSsrcInfo::Type::Video;
            mapping.allSsrcs = allSsrcs;
            mapping.videoEndpointId = videoInformation.endpointId;
            _channelBySsrc.insert(std::make_pair(ssrc, std::move(mapping)));
        }

        for (auto ssrc : allSsrcs) {
            maybeDeliverBufferedPackets(ssrc);
        }

        adjustBitratePreferences(false);
    }

    void setVolume(uint32_t ssrc, double volume) {
        auto current = _volumeBySsrc.find(ssrc);
        if (current != _volumeBySsrc.end() && std::abs(current->second - volume) < 0.0001) {
            return;
        }

        _volumeBySsrc[ssrc] = volume;

        auto it = _incomingAudioChannels.find(ChannelId(ssrc));
        if (it != _incomingAudioChannels.end()) {
            it->second->setVolume(volume);
        }

        it = _incomingAudioChannels.find(ChannelId(ssrc + 1000, ssrc));
        if (it != _incomingAudioChannels.end()) {
            it->second->setVolume(volume);
        }
    }

    void setRequestedVideoChannels(std::vector<VideoChannelDescription> &&requestedVideoChannels) {
        if (!_sharedVideoInformation) {
            _pendingRequestedVideo = std::move(requestedVideoChannels);
            return;
        }
        bool updated = false;
        std::vector<std::string> allEndpointIds;

        for (const auto &description : requestedVideoChannels) {
            if (_sharedVideoInformation && _sharedVideoInformation->endpointId == description.endpointId) {
                continue;
            }

            GroupParticipantVideoInformation videoInformation;
            videoInformation.endpointId = description.endpointId;
            for (const auto &group : description.ssrcGroups) {
                GroupJoinPayloadVideoSourceGroup parsedGroup;
                parsedGroup.semantics = group.semantics;
                parsedGroup.ssrcs = group.ssrcs;
                videoInformation.ssrcGroups.push_back(std::move(parsedGroup));
            }

            allEndpointIds.push_back(videoInformation.endpointId);

            auto current = _incomingVideoChannels.find(VideoChannelId(videoInformation.endpointId));
            if (current != _incomingVideoChannels.end()) {
                if (current->second->requestedMinQuality() != description.minQuality || current->second->requestedMaxQuality() != description.maxQuality) {
                    current->second->setRequstedMinQuality(description.minQuality);
                    current->second->setRequstedMaxQuality(description.maxQuality);
                    updated = true;
                }
                if (current->second->minPlayoutDelayMs() != description.minPlayoutDelayMs) {
                    current->second->setMinPlayoutDelayMs(description.minPlayoutDelayMs);
                }
                continue;
            }

            addIncomingVideoChannel(description.audioSsrc, description.userId, videoInformation, description.minQuality, description.maxQuality);
            if (description.minPlayoutDelayMs != 0) {
                const auto added = _incomingVideoChannels.find(VideoChannelId(videoInformation.endpointId));
                if (added != _incomingVideoChannels.end()) {
                    added->second->setMinPlayoutDelayMs(description.minPlayoutDelayMs);
                }
            }
            updated = true;
        }

        std::vector<std::string> removeEndpointIds;
        for (const auto &it : _incomingVideoChannels) {
            if (std::find(allEndpointIds.begin(), allEndpointIds.end(), it.first.endpointId) == allEndpointIds.end()) {
                removeEndpointIds.push_back(it.first.endpointId);
                updated = true;
            }
        }

        for (const auto &endpointId : removeEndpointIds) {
            const auto it = _incomingVideoChannels.find(VideoChannelId(endpointId));
            if (it != _incomingVideoChannels.end()) {
                auto sinks = it->second->getSinks();
                for (const auto &sink : sinks) {
                    _pendingVideoSinks[VideoChannelId(endpointId)].push_back(sink);
                }
                _incomingVideoChannels.erase(it);
            }
        }

        if (updated) {
            maybeUpdateRemoteVideoConstraints();
        }
    }

    void getStats(std::function<void(GroupInstanceStats)> completion) {
        GroupInstanceStats result;

        for (const auto &it : _incomingVideoChannels) {
            const auto videoStats = it.second->getStats();
            if (videoStats) {
                result.incomingVideoStats.push_back(std::make_pair(it.second->endpointId(), videoStats.value()));
            }
        }

        completion(result);
    }

    void internal_addCustomNetworkEvent(bool isRemoteConnected) {
        NetworkStateLogRecord record;
        record.isConnected = isRemoteConnected;
        record.isFailed = false;

        _remoteNetworkStateLogRecords.emplace_back(webrtc::TimeMillis(), std::move(record));
    }

private:
    webrtc::scoped_refptr<WrappedAudioDeviceModule> createAudioDeviceModule() {
        auto onMutedSpeechActivityDetected = _onMutedSpeechActivityDetected;
        const auto withFrameObserver = [&](webrtc::scoped_refptr<webrtc::AudioDeviceModule> module) -> webrtc::scoped_refptr<webrtc::AudioDeviceModule> {
            if (!_onPlayoutFrame && !_onCaptureFrame) {
                return module;
            }
            return webrtc::CreateAudioDeviceWithDataObserver(
                module, std::make_unique<AudioDeviceFrameObserver>(_onPlayoutFrame, _onCaptureFrame)
            );
        };
#ifdef WEBRTC_IOS
        bool disableRecording = _disableAudioInput;
        bool enableSystemMute = _enableSystemMute;
#endif
        const auto create = [&](webrtc::AudioDeviceModule::AudioLayer layer) {
#ifdef WEBRTC_IOS
            auto result = webrtc::make_ref_counted<webrtc::tgcalls_ios_adm::AudioDeviceModuleIOS>(false, disableRecording, enableSystemMute, disableRecording ? 2 : 1);
            if (result) {
                result->mutedSpeechDetectionChanged = ^(bool value) {
                    if (onMutedSpeechActivityDetected) {
                        onMutedSpeechActivityDetected(value);
                    }
                };
            }
            return result;
#else
            return webrtc::scoped_refptr<webrtc::AudioDeviceModule>() /* no platform ADM: WebRTC's own is not built; hosts pass createAudioDeviceModule */;
#endif
        };
        const auto check = [&](const webrtc::scoped_refptr<webrtc::AudioDeviceModule> &result) -> webrtc::scoped_refptr<WrappedAudioDeviceModule> {
            if (!result) {
                return nullptr;
            }

            const auto module = withFrameObserver(result);
            if (module->Init() == 0) {
                return PlatformInterface::SharedInstance()->wrapAudioDeviceModule(module);
            } else {
                return nullptr;
            }
        };
        if (_createWrappedAudioDeviceModule) {
            auto result = _createWrappedAudioDeviceModule(&_webrtcEnvironment.task_queue_factory());
            if (result) {
                return webrtc::make_ref_counted<DefaultWrappedAudioDeviceModule>(withFrameObserver(result));
            }
        }
        if (_createAudioDeviceModule) {
            if (const auto result = check(_createAudioDeviceModule(&_webrtcEnvironment.task_queue_factory()))) {
                return result;
            }
        } else if (_videoContentType == VideoContentType::Screencast) {
            FakeAudioDeviceModule::Options options;
            options.num_channels = 1;
            auto result = check(FakeAudioDeviceModule::Creator(nullptr, _externalAudioRecorder, options)(&_webrtcEnvironment.task_queue_factory()));
            _usesExternalAudioRecorder = result != nullptr;
            return result;
        }
        return check(create(webrtc::AudioDeviceModule::kPlatformDefaultAudio));
    }

private:
    std::shared_ptr<Threads> _threads;
    GroupConnectionMode _connectionMode = GroupConnectionMode::GroupConnectionModeNone;

    std::string _statsLogPath;
    std::function<void(GroupNetworkState)> _networkStateUpdated;
    std::function<void(int)> _signalBarsUpdated;
    std::function<void(GroupLevelsUpdate const &)> _audioLevelsUpdated;
    std::function<void(GroupActivitiesUpdate const &)> _activitiesUpdated;
    std::function<void(uint32_t, const AudioFrame &)> _onAudioFrame;
    std::function<void(int16_t *, size_t, size_t, uint32_t)> _onPlayoutFrame;
    std::function<void(const int16_t *, size_t, size_t, uint32_t)> _onCaptureFrame;
    std::function<std::shared_ptr<RequestMediaChannelDescriptionTask>(std::vector<uint32_t> const &, std::function<void(std::vector<MediaChannelDescription> &&)>)> _requestMediaChannelDescriptions;
    std::function<void(std::string const &)> _dataChannelMessageReceived;
    std::shared_ptr<VideoCaptureInterface> _videoCapture;
    std::shared_ptr<VideoSinkImpl> _videoCaptureSink;
    std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> _getVideoSource;
    bool _disableIncomingChannels = false;
    bool _useDummyChannel{true};
    int _outgoingAudioBitrateKbit{32};
    // See GroupInstanceDescriptor::dredFixedPacketLossPercent, dredReceiveEnabled, opusDnnWeights (GroupOpusDred.h).
    int _dredFixedPacketLossPercent{0};
    bool _dredReceiveEnabled{false};
    GroupOpusDnnWeights _opusDnnWeights;
    // From groupCustomEngineFieldTrialsForConnection for a main connection (0 for a screen share's).
    uint64_t _mainConnectionTrialsToken{0};
    bool _disableOutgoingAudioProcessing{false};
#ifdef WEBRTC_IOS
    bool _disableAudioInput{false};
    bool _enableSystemMute{false};
#endif
    bool _isConference{false};
    int _minOutgoingVideoBitrateKbit{100};
    VideoContentType _videoContentType{VideoContentType::None};
    // See GroupInstanceDescriptor::iosInAppScreencast.
    bool _iosInAppScreencast{false};
    // See GroupInstanceDescriptor::allowAv1ScreencastSending, av1TestEncoderFails.
    bool _allowAv1ScreencastSending{false};
    GroupAv1ScreencastLayers _av1ScreencastLayers{GroupAv1ScreencastLayers::Every};
    bool _av1TestEncoderFails{false};
    // See GroupInstanceDescriptor::videoJitterTiming: the reference engine's alone, logged here when asked for.
    GroupVideoJitterTiming _videoJitterTiming{GroupVideoJitterTiming::WebRtc};
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    // The in-app screen share's AV1 top layer: the switch its encoder factory reads (only when allowed), and whether
    // the top layer is AV1 now (decideAv1TopLayer; false again after the AV1 encoder failed).
    std::shared_ptr<Av1TopLayerSwitch> _av1TopLayer;
    bool _av1TopLayerInUse{false};
    // The outgoing channel's encodings name their codecs (Top, setGroupAv1TopLayerCodecs).
    bool _av1TopLayerCodecsSet{false};
#endif
    // The frame size the in-app screencast's layer sizes were last computed for.
    std::pair<int, int> _appliedScreencastFrameSize{0, 0};
    std::vector<VideoCodecName> _videoCodecPreferences;
    std::function<std::vector<uint8_t>(std::vector<uint8_t> const &, int64_t, bool, int32_t)> _e2eEncryptDecrypt;

    int _nextMediaChannelDescriptionsRequestId = 0;
    std::map<int, RequestedMediaChannelDescriptions> _requestedMediaChannelDescriptions;

    std::unique_ptr<ThreadLocalObject<GroupNetworkManager>> _networkManager;

    std::unique_ptr<webrtc::RtcEventLogNull> _eventLog;
    webrtc::Environment _webrtcEnvironment;
    std::unique_ptr<webrtc::NetEqFactory> _netEqFactory;
    std::unique_ptr<webrtc::Call> _call;
    webrtc::LocalAudioSinkAdapter _audioSource;
    webrtc::scoped_refptr<WrappedAudioDeviceModule> _audioDeviceModule;
    std::function<webrtc::scoped_refptr<webrtc::AudioDeviceModule>(webrtc::TaskQueueFactory*)> _createAudioDeviceModule;
    std::function<webrtc::scoped_refptr<WrappedAudioDeviceModule>(webrtc::TaskQueueFactory*)> _createWrappedAudioDeviceModule;
    std::string _initialInputDeviceId;
    std::string _initialOutputDeviceId;

    // _outgoingAudioChannel memory is managed by _channelManager
    VoiceChannel *_outgoingAudioChannel = nullptr;
    uint32_t _outgoingAudioSsrc = 0;

    std::vector<webrtc::SdpVideoFormat> _availableVideoFormats;
    std::vector<GroupVideoPayloadType> _availablePayloadTypes;
    std::optional<GroupVideoPayloadType> _selectedPayloadType;

    std::vector<GroupJoinPayloadVideoPayloadType> _videoPayloadTypes;
    std::vector<std::pair<uint32_t, std::string>> _videoExtensionMap;
    std::vector<GroupJoinPayloadVideoSourceGroup> _videoSourceGroups;

    std::unique_ptr<webrtc::UniqueRandomIdGenerator> _uniqueRandomIdGenerator;
    webrtc::RtpTransport *_rtpTransport = nullptr;
    // Read and cleared on the network thread only: whether the RTCP subscription on _rtpTransport may still reach this
    // engine (the destructor clears it; the transport has no way to remove the subscription).
    std::shared_ptr<bool> _rtcpSubscriptionAlive = std::make_shared<bool>(true);
    std::unique_ptr<ChannelManager> _channelManager;

    std::unique_ptr<webrtc::VideoBitrateAllocatorFactory> _videoBitrateAllocatorFactory;
    // _outgoingVideoChannel memory is managed by _channelManager
    VideoChannel *_outgoingVideoChannel = nullptr;
    VideoSsrcs _outgoingVideoSsrcs;
    int _outgoingVideoConstraint = 720;
    int _pendingOutgoingVideoConstraint = -1;
    int _pendingOutgoingVideoConstraintRequestId = 0;

    std::map<ChannelId, InternalGroupLevelValue> _audioLevels;
    std::shared_ptr<MyAudioLevelHolder> _myAudioLevel;
    std::shared_ptr<AudioLevelAndSpeechHolder> _myAudioLevelAndSpeech;
    std::map<ChannelId, InternalGroupActivityValue> _ssrcActivities;

    bool _isMuted = true;
    std::shared_ptr<NoiseSuppressionConfiguration> _noiseSuppressionConfiguration;

    MissingSsrcPacketBuffer _missingPacketBuffer;
    std::map<uint32_t, ChannelSsrcInfo> _channelBySsrc;
    std::map<uint32_t, double> _volumeBySsrc;
    std::map<ChannelId, std::unique_ptr<IncomingAudioChannel>> _incomingAudioChannels;
    std::map<VideoChannelId, std::unique_ptr<IncomingVideoChannel>> _incomingVideoChannels;

    std::map<VideoChannelId, std::vector<std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>>> _pendingVideoSinks;
    std::vector<VideoChannelDescription> _pendingRequestedVideo;

    std::unique_ptr<IncomingVideoChannel> _serverBandwidthProbingVideoSsrc;

    std::optional<GroupJoinVideoInformation> _sharedVideoInformation;

    std::vector<float> _externalAudioSamples;
    webrtc::Mutex _externalAudioSamplesMutex;
    std::shared_ptr<ExternalAudioRecorder> _externalAudioRecorder;
    // Set by createAudioDeviceModule() when the FakeAudioDeviceModule driven by
    // _externalAudioRecorder is the audio device, i.e. it is the sole consumer of
    // _externalAudioSamples.
    bool _usesExternalAudioRecorder = false;

    bool _isRtcConnected = false;
    bool _isDataChannelOpen = false;
    GroupNetworkState _effectiveNetworkState;

    int64_t _startTimestamp = 0;
    bool _hasBeenConnected = false;

    std::optional<NetworkStateLogRecord> _currentNetworkStateLogRecord;
    std::vector<StateLogRecord<NetworkStateLogRecord>> _networkStateLogRecords;
    std::vector<StateLogRecord<NetworkStateLogRecord>> _remoteNetworkStateLogRecords;
    std::vector<StateLogRecord<NetworkBitrateLogRecord>> _networkBitrateLogRecords;


    webrtc::scoped_refptr<webrtc::PendingTaskSafetyFlag> _workerThreadSafery;
    webrtc::scoped_refptr<webrtc::PendingTaskSafetyFlag> _networkThreadSafery;

    std::function<void(bool)> _onMutedSpeechActivityDetected;

    std::map<int32_t, FrameTransformerPayloadType> _payloadTypeMapping;
};

GroupInstanceCustomImpl::GroupInstanceCustomImpl(GroupInstanceDescriptor &&descriptor) {
    if (descriptor.config.need_log) {
      _logSink = std::make_unique<LogSinkImpl>(descriptor.config.logPath);
      webrtc::LogMessage::SetLogToStderr(true);
    } else {
        webrtc::LogMessage::SetLogToStderr(false);
    }
    webrtc::LogMessage::LogToDebug(webrtc::LS_INFO);
    if (_logSink) {
        webrtc::LogMessage::AddLogToStream(_logSink.get(), webrtc::LS_INFO);
    }

    _threads = descriptor.threads;
    _internal.reset(new ThreadLocalObject<GroupInstanceCustomInternal>(_threads->getMediaThread(), [descriptor = std::move(descriptor), threads = _threads]() mutable {
        return std::make_shared<GroupInstanceCustomInternal>(std::move(descriptor), threads);
    }));
    _internal->perform([](GroupInstanceCustomInternal *internal) {
        internal->start();
    });
}

GroupInstanceCustomImpl::~GroupInstanceCustomImpl() {
    if (_logSink) {
        webrtc::LogMessage::RemoveLogToStream(_logSink.get());
    }
    _internal.reset();

    // Wait until _internal is destroyed
    _threads->getMediaThread()->BlockingCall([] {});
}

void GroupInstanceCustomImpl::stop(std::function<void()> completion) {
    _internal->perform([completion](GroupInstanceCustomInternal *internal) {
        internal->stop();
        if (completion) {
            completion();
        }
    });
}

void GroupInstanceCustomImpl::setConnectionMode(GroupConnectionMode connectionMode) {
    _internal->perform([connectionMode](GroupInstanceCustomInternal *internal) {
        internal->setConnectionMode(connectionMode);
    });
}

void GroupInstanceCustomImpl::emitJoinPayload(std::function<void(GroupJoinPayload const &)> completion) {
    _internal->perform([completion](GroupInstanceCustomInternal *internal) {
        internal->emitJoinPayload(completion);
    });
}

void GroupInstanceCustomImpl::setJoinResponsePayload(std::string const &payload) {
    _internal->perform([payload](GroupInstanceCustomInternal *internal) {
        internal->setJoinResponsePayload(payload);
    });
}

void GroupInstanceCustomImpl::removeSsrcs(std::vector<uint32_t> ssrcs) {
    _internal->perform([ssrcs = std::move(ssrcs)](GroupInstanceCustomInternal *internal) mutable {
        internal->removeSsrcs(ssrcs);
    });
}

void GroupInstanceCustomImpl::removeIncomingVideoSource(uint32_t ssrc) {
    _internal->perform([ssrc](GroupInstanceCustomInternal *internal) mutable {
        internal->removeIncomingVideoSource(ssrc);
    });
}

void GroupInstanceCustomImpl::setIsMuted(bool isMuted) {
    _internal->perform([isMuted](GroupInstanceCustomInternal *internal) {
        internal->setIsMuted(isMuted);
    });
}

void GroupInstanceCustomImpl::setIsNoiseSuppressionEnabled(bool isNoiseSuppressionEnabled) {
    _internal->perform([isNoiseSuppressionEnabled](GroupInstanceCustomInternal *internal) {
        internal->setIsNoiseSuppressionEnabled(isNoiseSuppressionEnabled);
    });
}

void GroupInstanceCustomImpl::setVideoCapture(std::shared_ptr<VideoCaptureInterface> videoCapture) {
    _internal->perform([videoCapture](GroupInstanceCustomInternal *internal) {
        internal->setVideoCapture(videoCapture, false);
    });
}

void GroupInstanceCustomImpl::setVideoSource(std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource) {
  _internal->perform([getVideoSource](GroupInstanceCustomInternal *internal) {
    internal->setVideoSource(getVideoSource, false);
  });
}

void GroupInstanceCustomImpl::setAudioOutputDevice(std::string id) {
    _internal->perform([id](GroupInstanceCustomInternal *internal) {
        internal->setAudioOutputDevice(id);
    });
}

void GroupInstanceCustomImpl::setAudioInputDevice(std::string id) {
    _internal->perform([id](GroupInstanceCustomInternal *internal) {
        internal->setAudioInputDevice(id);
    });
}

void GroupInstanceCustomImpl::addExternalAudioSamples(std::vector<uint8_t> &&samples) {
    _internal->perform([samples = std::move(samples)](GroupInstanceCustomInternal *internal) mutable {
        internal->addExternalAudioSamples(std::move(samples));
    });
}

void GroupInstanceCustomImpl::addOutgoingVideoOutput(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
    _internal->perform([sink](GroupInstanceCustomInternal *internal) mutable {
        internal->addOutgoingVideoOutput(sink);
    });
}

void GroupInstanceCustomImpl::addIncomingVideoOutput(std::string const &endpointId, std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
    _internal->perform([endpointId, sink](GroupInstanceCustomInternal *internal) mutable {
        internal->addIncomingVideoOutput(endpointId, sink);
    });
}

void GroupInstanceCustomImpl::setVolume(uint32_t ssrc, double volume) {
    _internal->perform([ssrc, volume](GroupInstanceCustomInternal *internal) {
        internal->setVolume(ssrc, volume);
    });
}

void GroupInstanceCustomImpl::setRequestedVideoChannels(std::vector<VideoChannelDescription> &&requestedVideoChannels) {
    _internal->perform([requestedVideoChannels = std::move(requestedVideoChannels)](GroupInstanceCustomInternal *internal) mutable {
        internal->setRequestedVideoChannels(std::move(requestedVideoChannels));
    });
}

void GroupInstanceCustomImpl::getStats(std::function<void(GroupInstanceStats)> completion) {
    _internal->perform([completion = std::move(completion)](GroupInstanceCustomInternal *internal) mutable {
        internal->getStats(completion);
    });
}

void GroupInstanceCustomImpl::internal_addCustomNetworkEvent(bool isRemoteConnected) {
    _internal->perform([isRemoteConnected](GroupInstanceCustomInternal *internal) {
        internal->internal_addCustomNetworkEvent(isRemoteConnected);
    });
}

std::vector<GroupInstanceInterface::AudioDevice> GroupInstanceInterface::getAudioDevices(AudioDevice::Type type) {
  auto result = std::vector<AudioDevice>();
#ifdef WEBRTC_LINUX //Not needed for ios, and some crl::sync stuff is needed for windows
  const auto resolve = [&] {
    const auto queueFactory = webrtc::CreateDefaultTaskQueueFactory();
    const auto info = webrtc::scoped_refptr<webrtc::AudioDeviceModule>() /* no platform ADM: WebRTC's own is not built; hosts pass createAudioDeviceModule */;
    if (!info || info->Init() < 0) {
      return;
    }
    const auto count = type == AudioDevice::Type::Input ? info->RecordingDevices() : info->PlayoutDevices();
    if (count <= 0) {
      return;
    }
    for (auto i = int16_t(); i != count; ++i) {
      char name[webrtc::kAdmMaxDeviceNameSize + 1] = { 0 };
      char id[webrtc::kAdmMaxGuidSize + 1] = { 0 };
      if (type == AudioDevice::Type::Input) {
        info->RecordingDeviceName(i, name, id);
      } else {
        info->PlayoutDeviceName(i, name, id);
      }
      result.push_back({ id, name });
    }
  };
  resolve();
#endif
  return result;
}

} // namespace tgcalls
