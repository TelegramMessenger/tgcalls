#include "group/GroupInstanceReferenceImpl.h"

#include "group/GroupAv1Decision.h"
#include "group/GroupVideoPayloadTypes.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/environment/environment_factory.h"
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
#include "av1/Av1TopLayerFactory.h"
#include "api/video_codecs/scalability_mode.h"
#endif
#include "LogSinkImpl.h"
#include "FakeAudioDeviceModule.h"
#include "StaticThreads.h"
#include "ThreadLocalObject.h"
#include "AudioDeviceHelper.h"
#include "VideoCaptureInterfaceImpl.h"

#include "api/audio_codecs/audio_decoder_factory_template.h"
#include "api/audio_codecs/audio_encoder_factory_template.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/audio_codecs/opus/audio_decoder_opus.h"
#include "api/audio_codecs/opus/audio_encoder_opus.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/enable_media.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/jsep.h"
#include "api/jsep.h"
#include "api/jsep_ice_candidate.h"
#include "api/candidate.h"
#include "api/units/time_delta.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"
#include "pc/session_description.h"

#include "pc/peer_connection.h"
#include "pc/media_session.h"
#include "media/base/codec.h"
#include "media/base/media_constants.h"
#include "absl/strings/match.h"
#include "p2p/client/basic_port_allocator.h"
#include "p2p/base/basic_packet_socket_factory.h"
#include "rtc_base/network.h"
#include "rtc_base/rtc_certificate_generator.h"
#include "rtc_base/crypto_random.h"
#include "rtc_base/time_utils.h"

#include "modules/audio_processing/audio_buffer.h"

#include "platform/PlatformInterface.h"
#ifdef WEBRTC_IOS
#include "platform/darwin/iOS/tgcalls_audio_device_module_ios.h"
#endif

#include "group/GroupJoinPayloadInternal.h"
#include "group/GroupFrameTransformer.h"
#include "group/GroupOpusDred.h"
#include "group/GroupAudioCapturePostProcessor.h"
#include "group/GroupExternalAudio.h"
#include "group/GroupAudioFrameObserver.h"
#include "group/GroupReferenceFieldTrials.h"
#include "group/ScreencastSendParameters.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "rtc_base/strings/string_builder.h"
#include "api/field_trials_view.h"

#include "third-party/json11.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

namespace tgcalls {

namespace {

// SFU JSON uses RFC 5245 ICE candidate type names ("host", "srflx", "prflx",
// "relay"). webrtc::Candidate stores its type using WebRTC-internal names
// ("local", "stun", "prflx", "relay" — see api/candidate.cc). Without this
// mapping, "host"/"srflx" candidates trip RTC_DCHECK(c.is_relay()) in
// p2p/base/connection.cc:86 (GetRtcEventLogCandidateType) because none of
// is_local()/is_stun()/is_prflx()/is_relay() returns true.
// The profile-level-id of the H264 entry (payload type 104, mungeVideoCodecsInOffer) of a local m-line,
// or fallback when it has none.
std::string offeredH264ProfileLevelId(const webrtc::MediaContentDescription *localMedia, std::string const &fallback) {
    if (!localMedia) {
        return fallback;
    }
    for (const auto &codec : localMedia->codecs()) {
        if (codec.id == 104 && absl::EqualsIgnoreCase(codec.name, webrtc::kH264CodecName)) {
            std::string profileLevelId;
            if (codec.GetParam(webrtc::kH264FmtpProfileLevelId, &profileLevelId) && !profileLevelId.empty()) {
                return profileLevelId;
            }
        }
    }
    return fallback;
}

// --- PeerConnection observer adapter ---

class GRPeerConnectionObserver : public webrtc::PeerConnectionObserver {
public:
    std::function<void()> onRenegotiationNeeded;
    std::function<void(const webrtc::IceCandidate *)> onIceCandidate;
    std::function<void(webrtc::PeerConnectionInterface::IceConnectionState)> onConnectionChange;
    std::function<void(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>)> onTrack;
    std::function<void(webrtc::scoped_refptr<webrtc::DataChannelInterface>)> onDataChannel;
    // Network thread, once per RTP packet the demuxer dropped. Keep it cheap.
    std::function<void(const webrtc::RtpPacketReceived &)> onUnDemuxableRtpPacket;

    void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState) override {}
    void OnAddStream(webrtc::scoped_refptr<webrtc::MediaStreamInterface>) override {}
    void OnRemoveStream(webrtc::scoped_refptr<webrtc::MediaStreamInterface>) override {}

    void OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) override {
        if (onTrack) onTrack(transceiver);
    }

    void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> dc) override {
        if (onDataChannel) onDataChannel(dc);
    }

    void OnRenegotiationNeeded() override {
        if (onRenegotiationNeeded) onRenegotiationNeeded();
    }

    void OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState state) override {
        if (onConnectionChange) onConnectionChange(state);
    }

    void OnStandardizedIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState) override {}
    void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState) override {}
    void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState) override {}

    void OnIceCandidate(const webrtc::IceCandidate *candidate) override {
        if (onIceCandidate) onIceCandidate(candidate);
    }

    void OnIceSelectedCandidatePairChanged(const webrtc::CandidatePairChangeEvent&) override {}
    void OnAddTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface>, const std::vector<webrtc::scoped_refptr<webrtc::MediaStreamInterface>>&) override {}
    void OnRemoveTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface>) override {}

    void OnUnDemuxableRtpPacket(const webrtc::RtpPacketReceived &packet) override {
        if (onUnDemuxableRtpPacket) onUnDemuxableRtpPacket(packet);
    }
};

// --- DataChannel observer adapter ---

class GRDataChannelObserver : public webrtc::DataChannelObserver {
public:
    std::function<void()> onStateChange;
    std::function<void(webrtc::DataBuffer const &)> onMessage;

    void OnStateChange() override { if (onStateChange) onStateChange(); }
    void OnMessage(webrtc::DataBuffer const &buffer) override { if (onMessage) onMessage(buffer); }
};

// --- SetSessionDescription observer ---

class GRSetSDPObserver : public webrtc::SetSessionDescriptionObserver {
public:
    GRSetSDPObserver(std::function<void(webrtc::RTCError)> callback) : _callback(std::move(callback)) {}
    void OnSuccess() override { _callback(webrtc::RTCError::OK()); }
    void OnFailure(webrtc::RTCError error) override { _callback(std::move(error)); }
private:
    std::function<void(webrtc::RTCError)> _callback;
};

// --- CreateSessionDescription observer ---

class GRCreateSDPObserver : public webrtc::CreateSessionDescriptionObserver {
public:
    GRCreateSDPObserver(std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface>)> onSuccess,
                        std::function<void(webrtc::RTCError)> onFailure)
        : _onSuccess(std::move(onSuccess)), _onFailure(std::move(onFailure)) {}

    void OnSuccess(webrtc::SessionDescriptionInterface* desc) override { _onSuccess(std::unique_ptr<webrtc::SessionDescriptionInterface>(desc)); }
    void OnFailure(webrtc::RTCError error) override { _onFailure(std::move(error)); }

private:
    std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface>)> _onSuccess;
    std::function<void(webrtc::RTCError)> _onFailure;
};

// --- Stats collector observer adapter ---

class GRStatsObserver : public webrtc::RTCStatsCollectorCallback {
public:
    explicit GRStatsObserver(std::function<void(webrtc::scoped_refptr<const webrtc::RTCStatsReport>)> cb)
        : _cb(std::move(cb)) {}
    void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report) override {
        if (_cb) _cb(report);
    }
private:
    std::function<void(webrtc::scoped_refptr<const webrtc::RTCStatsReport>)> _cb;
};

// --- Per-receiver audio level sink ---
//
// Computes a peak amplitude for one remote audio track by sinking decoded PCM
// samples from PeerConnection. The polling timer reads `consumeLevel()` to
// build `audioLevelsUpdated` reports.
class GRAudioLevelSink : public webrtc::AudioTrackSinkInterface {
public:
    GRAudioLevelSink() = default;

    // Also hands the decoded PCM to the descriptor's onAudioFrame under the SSRC, as CustomImpl's per-channel sink does
    // (the app's live captions read it).
    GRAudioLevelSink(uint32_t ssrc, std::function<void(uint32_t, const AudioFrame &)> onAudioFrame) :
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
    const uint32_t _ssrc = 0;
    const std::function<void(uint32_t, const AudioFrame &)> _onAudioFrame;
    std::mutex _mu;
    int32_t _runningPeak{0};
    size_t _samplesAccumulated{0};
    webrtc::scoped_refptr<webrtc::AudioTrackInterface> _attachedTrack;
    bool _loggedFirstSamples = false;
};

// --- ssrc -> userId registry ---
//
// Maps a remote SSRC to the participant id whose key decrypts it. Written on the
// media thread (from the requestMediaChannelDescriptions response and from
// setRequestedVideoChannels), read from the encoder/decoder queues inside
// FrameTransformer::Transform, hence the mutex.
//
// CustomImpl does not need this: it creates an incoming channel FROM the
// description response, so the userId is a constructor argument. The reference
// engine adds its recvonly transceiver on a 250 ms debounce after SSRC
// discovery, which can precede the response.
class GRUserIdRegistry {
public:
    void setUserId(uint32_t ssrc, int64_t userId) {
        webrtc::MutexLock lock(&_mutex);
        _userIdBySsrc[ssrc] = userId;
    }

    int64_t userIdForSsrc(uint32_t ssrc) const {
        webrtc::MutexLock lock(&_mutex);
        auto it = _userIdBySsrc.find(ssrc);
        return it == _userIdBySsrc.end() ? 0 : it->second;
    }

    bool isKnown(uint32_t ssrc) const {
        webrtc::MutexLock lock(&_mutex);
        return _userIdBySsrc.find(ssrc) != _userIdBySsrc.end();
    }

private:
    mutable webrtc::Mutex _mutex;
    std::map<uint32_t, int64_t> _userIdBySsrc RTC_GUARDED_BY(_mutex);
};

// --- Local audio level ---
//
// Latest capture level, written on the APM capture thread by
// AudioCapturePostProcessor and read on the media thread by the levels poll and
// by the outgoing encryptor's trailer.
class GRMyAudioLevelHolder {
public:
    void set(GroupLevelValue const &value) {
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

// Opus is fixed at 111 for every participant in a group call — payload types are
// pinned, never negotiated per pair (see mungeVideoCodecsInOffer). That is what
// lets the transport-level tap tell audio from video without parsing the payload.
static constexpr uint8_t kOpusPayloadType = 111;

// De-duplication for the un-demuxable-packet audio SSRC tap. Touched from the network
// thread once per Opus packet the demuxer dropped, so it does exactly one set lookup under a
// lock and nothing else; the real work is posted to the media thread.
class AudioSsrcTap {
public:
    // True the first time an SSRC is seen. The set is bounded so a peer that
    // churns SSRCs cannot grow it without limit — but hitting the cap degrades to
    // reporting EVERYTHING, never to reporting nothing. This set is only an
    // optimization; `handleDiscoveredAudioSsrc` de-duplicates authoritatively on
    // the media thread. Refusing to report past the cap would instead make the
    // call go permanently deaf to new speakers, silently, which is the exact
    // failure mode this whole tap exists to remove.
    bool shouldReport(uint32_t ssrc) {
        webrtc::MutexLock lock(&_mutex);
        if (_seen.size() >= kMaxSeen) {
            if (!_loggedFull) {
                _loggedFull = true;
                RTC_LOG(LS_WARNING) << "GroupRef: audio SSRC tap reached " << kMaxSeen
                                    << " distinct SSRCs; de-duplication disabled, still reporting";
            }
            return true;
        }
        return _seen.insert(ssrc).second;
    }

    void forget(uint32_t ssrc) {
        webrtc::MutexLock lock(&_mutex);
        _seen.erase(ssrc);
    }

private:
    static constexpr size_t kMaxSeen = 1024;

    webrtc::Mutex _mutex;
    std::set<uint32_t> _seen RTC_GUARDED_BY(_mutex);
    bool _loggedFull RTC_GUARDED_BY(_mutex) = false;
};

// Pass-through frame transformer instantiated once per recvonly audio
// receiver. Installed in renegotiate() right after AddTransceiver, BEFORE
// the SDP cycle assigns the signaled SSRC, so the transformer is propagated
// to the per-stream ChannelReceive when SetRemoteDescription processes the
// answer. Each receiver gets its OWN instance — sharing one instance
// across multiple receivers triggers Register{Sink,}TransformedFrameCallback
// last-writer-wins overwrites (verified empirically in the abandoned Task 7).
//
// It forwards every frame unchanged and marks the receiver's audio as arrived
// for pollAudioLevels().
class GRPerReceiverAudioTransformer : public webrtc::FrameTransformerInterface {
public:
    explicit GRPerReceiverAudioTransformer(std::shared_ptr<std::atomic<bool>> audioArrived)
        : _audioArrived(std::move(audioArrived)) {}

    void Transform(std::unique_ptr<webrtc::TransformableFrameInterface> frame) override {
        if (!frame) return;
        _audioArrived->store(true);
        const uint32_t ssrc = frame->GetSsrc();
        webrtc::scoped_refptr<webrtc::TransformedFrameCallback> sink;
        bool logFirst = false;
        {
            webrtc::MutexLock lock(&_mu);
            sink = _sink;
            if (!_loggedFirstTransform) {
                _loggedFirstTransform = true;
                logFirst = true;
            }
        }
        if (logFirst) {
            RTC_LOG(LS_WARNING) << "GroupRef perRecv[" << this << "]: first Transform ssrc="
                                << ssrc << " sink=" << (sink ? "ok" : "null");
        }
        if (sink) sink->OnTransformedFrame(std::move(frame));
    }

    void RegisterTransformedFrameCallback(
            webrtc::scoped_refptr<webrtc::TransformedFrameCallback> cb) override {
        RTC_LOG(LS_WARNING) << "GroupRef perRecv[" << this << "]: Register callback="
                            << cb.get();
        webrtc::MutexLock lock(&_mu);
        _sink = std::move(cb);
    }
    void RegisterTransformedFrameSinkCallback(
            webrtc::scoped_refptr<webrtc::TransformedFrameCallback> cb,
            uint32_t ssrc) override {
        RTC_LOG(LS_WARNING) << "GroupRef perRecv[" << this << "]: RegisterSink ssrc="
                            << ssrc << " callback=" << cb.get();
    }
    void UnregisterTransformedFrameCallback() override {
        RTC_LOG(LS_WARNING) << "GroupRef perRecv[" << this << "]: Unregister";
        webrtc::MutexLock lock(&_mu);
        _sink = nullptr;
    }
    void UnregisterTransformedFrameSinkCallback(uint32_t ssrc) override {
        RTC_LOG(LS_WARNING) << "GroupRef perRecv[" << this << "]: UnregisterSink ssrc=" << ssrc;
    }

private:
    const std::shared_ptr<std::atomic<bool>> _audioArrived;
    webrtc::Mutex _mu;
    webrtc::scoped_refptr<webrtc::TransformedFrameCallback> _sink RTC_GUARDED_BY(_mu);
    bool _loggedFirstTransform RTC_GUARDED_BY(_mu) = false;
};

// --- Incoming video sink proxy ---
//
// One per remote endpoint, owned by the engine, and the ONLY object ever
// registered on the receiver track (AddOrUpdateSink takes a raw pointer that
// the track's webrtc::VideoBroadcaster keeps until RemoveSink). The app hands
// the engine weak_ptrs because a tile's view owns its sink and is recreated
// on every quality switch; registering those sinks on the track directly
// left a dangling pointer behind and the next decoded frame crashed in
// webrtc::VideoBroadcaster::OnFrame. The proxy locks each weak sink per frame
// and prunes the dead ones — the same shape as GroupInstanceCustomImpl's
// VideoSinkImpl. Frames arrive on the decoder/incoming-video queue while
// sinks are added on the media thread, hence the mutex.
class GRVideoSinkProxy : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    void OnFrame(const webrtc::VideoFrame& frame) override {
        std::lock_guard<std::mutex> lock(_mu);
        for (int i = static_cast<int>(_sinks.size()) - 1; i >= 0; --i) {
            if (auto strong = _sinks[i].lock()) {
                strong->OnFrame(frame);
            } else {
                _sinks.erase(_sinks.begin() + i);
            }
        }
    }

    void OnDiscardedFrame() override {
        std::lock_guard<std::mutex> lock(_mu);
        for (int i = static_cast<int>(_sinks.size()) - 1; i >= 0; --i) {
            if (auto strong = _sinks[i].lock()) {
                strong->OnDiscardedFrame();
            } else {
                _sinks.erase(_sinks.begin() + i);
            }
        }
    }

    void addSink(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
        auto incoming = sink.lock();
        if (!incoming) return;
        std::lock_guard<std::mutex> lock(_mu);
        for (int i = static_cast<int>(_sinks.size()) - 1; i >= 0; --i) {
            auto strong = _sinks[i].lock();
            if (!strong) {
                _sinks.erase(_sinks.begin() + i);
            } else if (strong.get() == incoming.get()) {
                return; // already registered
            }
        }
        _sinks.push_back(std::move(sink));
    }

    bool hasLiveSinks() {
        std::lock_guard<std::mutex> lock(_mu);
        for (const auto& weak : _sinks) {
            if (!weak.expired()) return true;
        }
        return false;
    }

private:
    std::mutex _mu;
    std::vector<std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>> _sinks;
};

} // anonymous namespace

// ---------------------------------------------------------------------------
// GroupInstanceReferenceInternal
// ---------------------------------------------------------------------------

class GroupInstanceReferenceInternal : public std::enable_shared_from_this<GroupInstanceReferenceInternal> {
private:
    struct VideoSinkProxyEntry;

public:
    GroupInstanceReferenceInternal(GroupInstanceDescriptor &&descriptor, std::shared_ptr<Threads> threads)
        : _threads(std::move(threads))
        , _networkStateUpdated(std::move(descriptor.networkStateUpdated))
        , _rtcConnectivityUpdated(std::move(descriptor.rtcConnectivityUpdated))
        , _audioLevelsUpdated(std::move(descriptor.audioLevelsUpdated))
        , _createAudioDeviceModule(std::move(descriptor.createAudioDeviceModule))
        , _createWrappedAudioDeviceModule(std::move(descriptor.createWrappedAudioDeviceModule))
        , _onMutedSpeechActivityDetected(std::move(descriptor.onMutedSpeechActivityDetected))
        , _requestMediaChannelDescriptions(std::move(descriptor.requestMediaChannelDescriptions))
        , _outgoingAudioBitrateKbit(descriptor.outgoingAudioBitrateKbit)
        , _dredFixedPacketLossPercent(groupDredFixedPacketLossPercent(descriptor.dredFixedPacketLossPercent,
                                                                      groupOpusDnnWeightsUsable(descriptor.opusDnnWeights)))
        , _dredReceiveEnabled(groupDredReceiveEnabled(descriptor.dredReceiveEnabled,
                                                      groupOpusDnnWeightsUsable(descriptor.opusDnnWeights)))
        , _opusDnnWeights(descriptor.opusDnnWeights)
#ifdef WEBRTC_IOS
        , _disableAudioInput(descriptor.disableAudioInput)
        , _enableSystemMute(descriptor.ios_enableSystemMute)
#endif
        , _videoContentType(descriptor.videoContentType)
        , _iosInAppScreencast(descriptor.iosInAppScreencast && descriptor.videoContentType != VideoContentType::None)
        , _allowAv1ScreencastSending(descriptor.allowAv1ScreencastSending)
        , _av1ScreencastLayers(descriptor.av1ScreencastLayers)
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        , _av1TestEncoderFails(descriptor.av1TestEncoderFails)
#endif
        , _videoCodecPreferences(std::move(descriptor.videoCodecPreferences))
        , _getVideoSource(std::move(descriptor.getVideoSource))
        , _dataChannelMessageReceived(std::move(descriptor.dataChannelMessageReceived))
        , _minOutgoingVideoBitrateKbit(descriptor.minOutgoingVideoBitrateKbit)
        , _userIds(std::make_shared<GRUserIdRegistry>())
        , _e2eEncryptDecrypt(std::move(descriptor.e2eEncryptDecrypt))
        , _onAudioFrame(std::move(descriptor.onAudioFrame))
        , _onPlayoutFrame(std::move(descriptor.onPlayoutFrame))
        , _onCaptureFrame(std::move(descriptor.onCaptureFrame))
        , _isConference(descriptor.isConference)
    {
        if (_e2eEncryptDecrypt) {
            _myAudioLevelAndSpeech = std::make_shared<AudioLevelAndSpeechHolder>();
        }

        _myAudioLevel = std::make_shared<GRMyAudioLevelHolder>();

        if (_videoContentType == VideoContentType::Screencast) {
            // A screencast connection has no microphone: its audio is the app audio from
            // addExternalAudioSamples, recorded by a FakeAudioDeviceModule (createAudioDeviceModule),
            // and it sends from the start, as CustomImpl's does (it unmutes itself in start()). Its own
            // level is that audio's, measured by the recorder: an encrypted call's CustomImpl peers read
            // it from the frame trailer only (pollAudioLevels stamps it).
            _isMuted = false;
            _externalAudioRecorder = std::make_shared<ExternalAudioRecorder>(&_externalAudioSamples, &_externalAudioSamplesMutex, [myAudioLevel = _myAudioLevel](float level) {
                myAudioLevel->set(GroupLevelValue{ level, false });
            });
        }
        _noiseSuppressionConfiguration =
            std::make_shared<NoiseSuppressionConfiguration>(descriptor.initialEnableNoiseSuppression);

        // The platform wrappers hand the camera over as a VideoCaptureInterface
        // (descriptor.videoCapture when the camera is already on at join,
        // setVideoCapture later); only the CLI harness sets getVideoSource
        // directly. Both must reach the same attach path.
        if (!_getVideoSource && descriptor.videoCapture) {
            _videoCapture = std::move(descriptor.videoCapture);
            _getVideoSource = videoCaptureToGetVideoSource(_videoCapture);
        }

        // Group calls never negotiate payload types per pair; mungeVideoCodecsInOffer
        // pins VP8 100 / VP9 102 / H264 104 and buildRemoteAnswer speaks 104 (100 for
        // an outgoing VP8). VP9 is absent here exactly as it is in CustomImpl's table.
        _payloadTypeMapping.insert(std::make_pair(kOpusPayloadType, FrameTransformerPayloadType::Opus));
        _payloadTypeMapping.insert(std::make_pair(100, FrameTransformerPayloadType::VP8));
        _payloadTypeMapping.insert(std::make_pair(104, FrameTransformerPayloadType::H264));
    }

    ~GroupInstanceReferenceInternal() {
        detachAllVideoSinkProxies();
        if (_peerConnection) {
            _peerConnection->Close();
        }
        _threads->getWorkerThread()->BlockingCall([this]() {
            _audioDeviceModule = nullptr;
        });
    }

    // Mirrors GroupInstanceCustomImpl::createAudioDeviceModule. The wrapped path
    // (production iOS shared-ADM) is preferred so the resulting child enrolls
    // itself as an active transport in the shared multiplexer when WebRTC calls
    // RegisterAudioCallback. Without that registration, the PeerConnection's
    // audio output sink is never wired into NeedMorePlayData and playout stays
    // silent (Finding 3 in the real-call audio investigation). Falls back to
    // raw `_createAudioDeviceModule` (then Init + wrapAudioDeviceModule), then, for
    // a screencast, to a FakeAudioDeviceModule recording the app audio
    // (`_externalAudioRecorder`, as CustomImpl; the iOS wrapper leaves both hooks
    // unset for a screencast so this branch is reached) and, ultimately, to the
    // platform-default ADM. The descriptor's frame hooks observe a module of this
    // engine's own (withAudioFrameObserver, as CustomImpl's), never a host's shared
    // device: neither its child, where that host attaches its own player, nor a
    // fallback after it.
    webrtc::scoped_refptr<WrappedAudioDeviceModule> createAudioDeviceModule(webrtc::TaskQueueFactory *taskQueueFactory) {
        auto onMutedSpeechActivityDetected = _onMutedSpeechActivityDetected;
#ifdef WEBRTC_ANDROID
        const auto onPlayoutFrame = _createAudioDeviceModule ? nullptr : _onPlayoutFrame;
#else
        const auto &onPlayoutFrame = _onPlayoutFrame;
#endif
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
            const auto module = _createWrappedAudioDeviceModule
                ? result
                : withAudioFrameObserver(result, onPlayoutFrame, _onCaptureFrame);
            if (module->Init() == 0) {
                return PlatformInterface::SharedInstance()->wrapAudioDeviceModule(module);
            } else {
                return nullptr;
            }
        };
        if (_createWrappedAudioDeviceModule) {
            auto result = _createWrappedAudioDeviceModule(taskQueueFactory);
            if (result) {
                return result;
            }
        }
        if (_createAudioDeviceModule) {
            if (const auto result = check(_createAudioDeviceModule(taskQueueFactory))) {
                return result;
            }
        } else if (_externalAudioRecorder) {
            FakeAudioDeviceModule::Options options;
            options.num_channels = 1;
            if (const auto result = check(FakeAudioDeviceModule::Creator(nullptr, _externalAudioRecorder, options)(taskQueueFactory))) {
                RTC_LOG(LS_INFO) << "GroupRef: screencast audio from addExternalAudioSamples";
                return result;
            }
        }
        return check(create(webrtc::AudioDeviceModule::kPlatformDefaultAudio));
    }

    void start() {
        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());

        // 1. Create AudioDeviceModule on the worker thread — platform ADMs (notably
        //    iOS) assert on the worker thread during Init/Terminate and touch
        //    AVAudioSession; mirrors GroupInstanceCustomImpl's worker-thread ADM
        //    creation. The helper prefers `_createWrappedAudioDeviceModule` when
        //    set (production iOS shared-ADM path) so the resulting child registers
        //    itself as an active transport in the shared multiplexer.
        auto taskQueueFactory = webrtc::CreateDefaultTaskQueueFactory();
        _threads->getWorkerThread()->BlockingCall([this, taskQueueFactoryPtr = taskQueueFactory.get()]() {
            _audioDeviceModule = createAudioDeviceModule(taskQueueFactoryPtr);
        });

        // 2. Create PeerConnectionFactory.
        webrtc::PeerConnectionFactoryDependencies deps;
        // M159: field trials and the task queue factory live in the factory's Environment; the network thread is
        // also the worker.
        deps.env = webrtc::CreateEnvironment(std::make_unique<GroupReferenceFieldTrials>(_iosInAppScreencast, _dredReceiveEnabled, _dredFixedPacketLossPercent > 0), std::move(taskQueueFactory));
        RTC_LOG(LS_INFO) << "GroupRef: Opus DRED "
            << groupOpusDredDescription(_dredFixedPacketLossPercent, _dredReceiveEnabled, _opusDnnWeights);
        deps.network_thread = _threads->getNetworkThread();
        deps.signaling_thread = _threads->getMediaThread();
        deps.adm = _audioDeviceModule;

        webrtc::BuiltinAudioProcessingBuilder builder;
#if USE_RNNOISE
        // Mirrors CustomImpl: the capture post-processor is the only source of a
        // local audio level, which the outgoing encryptor stamps into every Opus
        // frame's trailer — with encryption on, that trailer is how a CustomImpl
        // peer learns we are speaking (it sets takeAudioLevelFromNetwork = false).
        // Not for a screencast: its audio is the app's (music, video), which noise
        // suppression would mangle, and CustomImpl installs no such processor there.
        if (_audioLevelsUpdated && _videoContentType != VideoContentType::Screencast) {
            builder.SetCapturePostProcessing(std::make_unique<AudioCapturePostProcessor>(
                [myAudioLevel = _myAudioLevel](GroupLevelValue const &level) {
                    if (myAudioLevel) {
                        myAudioLevel->set(level);
                    }
                },
                _noiseSuppressionConfiguration, nullptr, nullptr));
        }
#endif
        deps.audio_processing_builder = webrtc::CustomAudioProcessing(builder.Build(*deps.env));

        // Opus with the DRED weights (the decoders use them only with the receive trials on).
        deps.audio_encoder_factory = CreateGroupAudioEncoderFactory(_dredFixedPacketLossPercent, _opusDnnWeights, false);
        deps.audio_decoder_factory = CreateGroupAudioDecoderFactory(_opusDnnWeights, false);

        // As CustomImpl: preferHardwareEncoding selects the in-app screen capture's encoder
        // (DarwinInterface: VideoToolbox H264 at level 5.2, screen-content rate control), also
        // for a main connection that sends the screen as its camera video.
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_allowAv1ScreencastSending && isAv1ScreenShare()) {
            // The in-app share may send AV1 (decideAv1Sending turns the switch on); without the Debug Settings switch
            // the factory is today's.
            _av1TopLayer = std::make_shared<Av1TopLayerSwitch>();
#if defined(TGCALLS_ALLOW_TEST_KNOBS) && TGCALLS_ALLOW_TEST_KNOBS
            _av1TopLayer->setTestAv1Fails(_av1TestEncoderFails);
#endif
            const auto threads = _threads;
            _av1TopLayer->setOnFallback([weak, threads] {
                threads->getMediaThread()->PostTask([weak] {
                    if (const auto strong = weak.lock()) {
                        strong->onAv1TopLayerFailed();
                    }
                });
            });
            deps.video_encoder_factory = PlatformInterface::SharedInstance()->makeScreencastVideoEncoderFactoryWithAv1TopLayer(_iosInAppScreencast, _av1TopLayer);
        } else {
            deps.video_encoder_factory = PlatformInterface::SharedInstance()->makeVideoEncoderFactory(_iosInAppScreencast, _videoContentType == VideoContentType::Screencast || _iosInAppScreencast);
        }
#else
        deps.video_encoder_factory = PlatformInterface::SharedInstance()->makeVideoEncoderFactory(_iosInAppScreencast, _videoContentType == VideoContentType::Screencast || _iosInAppScreencast);
#endif
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        // Every group call receives AV1 (106/107 on every recvonly video m-line, GroupVideoPayloadTypes). The decoder
        // factory must list it: WebRTC refuses a whole receive codec list holding one codec it cannot decode.
        deps.video_decoder_factory = PlatformInterface::SharedInstance()->makeVideoDecoderFactoryWithAv1();
#else
        deps.video_decoder_factory = PlatformInterface::SharedInstance()->makeVideoDecoderFactory();
#endif

        webrtc::EnableMedia(deps);

        deps.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();

        _peerConnectionFactory = webrtc::CreateModularPeerConnectionFactory(std::move(deps));
        if (!_peerConnectionFactory) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to create PeerConnectionFactory";
            return;
        }

        // Allow loopback network interfaces (needed for localhost SFU).
        {
            webrtc::PeerConnectionFactoryInterface::Options factoryOptions;
            factoryOptions.network_ignore_mask = 0; // Don't ignore loopback.
            _peerConnectionFactory->SetOptions(factoryOptions);
        }

        // 3. Create PeerConnection.
        _peerConnectionObserver = std::make_unique<GRPeerConnectionObserver>();

        // Called on the signaling thread, which is the media thread: handled before the observer returns, so a
        // change is seen in the order of the mode changes queued around it (rtcConnectivityUpdated).
        _peerConnectionObserver->onConnectionChange = [weak](
            webrtc::PeerConnectionInterface::IceConnectionState state) {
            if (auto strong = weak.lock()) {
                strong->onIceConnectionChange(state);
            }
        };

        _peerConnectionObserver->onTrack = [weak, threads = _threads](
            webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
            threads->getMediaThread()->PostTask([weak, transceiver]() {
                if (auto strong = weak.lock()) {
                    strong->onTrackAdded(transceiver);
                }
            });
        };

        webrtc::PeerConnectionInterface::RTCConfiguration config;
        config.type = webrtc::PeerConnectionInterface::IceTransportsType::kAll;
        config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
        config.bundle_policy = webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
        config.rtcp_mux_policy = webrtc::PeerConnectionInterface::RtcpMuxPolicy::kRtcpMuxPolicyRequire;
        config.continual_gathering_policy = webrtc::PeerConnectionInterface::ContinualGatheringPolicy::GATHER_CONTINUALLY;
        if (_iosInAppScreencast) {
            // Periodic bandwidth probes while the screen capture sends below its estimate, stopping near
            // the cap (GroupReferenceFieldTrials): see iosScreencastFieldTrial.
            config.media_config.video.periodic_alr_bandwidth_probing = true;
            RTC_LOG(LS_INFO) << "GroupRef: in-app screen capture, periodic bandwidth probing on, skipped within 10% of the cap";
        }
        config.audio_jitter_buffer_fast_accelerate = true;
        // Every audio SSRC is received through an m-line that signals it, and
        // unknown SSRCs are learned from the packets the demuxer drops (the tap
        // below). Payload-type routing would defeat both: WebRTC turns it on
        // for the lone receiving audio m-line of the BUNDLE (the answer carries
        // no MID extension), so while exactly one remote SSRC is negotiated a
        // new speaker's packets are routed to that channel by payload type,
        // create an "unsignaled" receive stream there, never reach the tap,
        // and keep the SSRC's demuxer binding away from the m-line added for
        // it later. A tgcalls seam in the vendored webrtc turns the mechanism
        // off for this PeerConnection.
        config.disable_payload_type_demuxing = true;

        webrtc::PeerConnectionDependencies pcDeps(nullptr);
        pcDeps.observer = _peerConnectionObserver.get();

        // Audio SSRC discovery, the only path. No audio m-line receives
        // without a signaled SSRC (mid 0 is sendonly, see below; each remote
        // SSRC gets its own recvonly m-line carrying that SSRC), so a packet
        // for an SSRC without an m-line yet - no MID extension (buildRemoteAnswer
        // strips it), no SSRC binding, no payload-type routing - is dropped by
        // RtpDemuxer before any receive stream exists. RtpTransport reports
        // exactly those drops through PeerConnectionObserver::OnUnDemuxableRtpPacket
        // (a tgcalls seam in the vendored webrtc), parsed and SRTP-unprotected,
        // on the network thread. A new speaker is therefore heard once the
        // discovery renegotiation has added their m-line
        // (kDiscoveryRenegotiationDelayMs plus one offer/answer), which is also
        // when CustomImpl starts playing an unknown SSRC.
        _audioSsrcTap = std::make_shared<AudioSsrcTap>();
        {
            auto tap = _audioSsrcTap;
            auto threads = _threads;
            auto userIds = _userIds;
            const bool hasE2e = (bool)_e2eEncryptDecrypt;
            _peerConnectionObserver->onUnDemuxableRtpPacket = [tap, weak, threads, userIds, hasE2e](const webrtc::RtpPacketReceived &packet) {
                // Payload types are pinned in group calls (mungeVideoCodecsInOffer),
                // so the audio stream is identifiable without parsing further.
                if (packet.PayloadType() != kOpusPayloadType) {
                    return;
                }
                const uint32_t ssrc = packet.Ssrc();
                if (ssrc == 0) {
                    return;
                }
                bool report = tap->shouldReport(ssrc);
                // While encryption is on and the sender is still unknown, keep
                // reporting so
                // handleDiscoveredAudioSsrc re-asks for the description (it de-dupes
                // on the in-flight request). A response that omits the SSRC would
                // otherwise leave that participant permanently undecryptable.
                if (!report && hasE2e && userIds && !userIds->isKnown(ssrc)) {
                    report = true;
                }
                if (!report) {
                    return;
                }
                threads->getMediaThread()->PostTask([weak, ssrc]() {
                    if (auto strong = weak.lock()) {
                        strong->handleDiscoveredAudioSsrc(ssrc);
                    }
                });
            };
        }

        _networkMonitorFactory = PlatformInterface::SharedInstance()->createNetworkMonitorFactory();
        _socketFactory = std::make_unique<webrtc::BasicPacketSocketFactory>(_threads->getNetworkThread()->socketserver());
        _networkManager = std::make_unique<webrtc::BasicNetworkManager>(webrtc::CreateEnvironment(), _threads->getNetworkThread()->socketserver(), _networkMonitorFactory.get());
        pcDeps.allocator = std::make_unique<webrtc::BasicPortAllocator>(webrtc::CreateEnvironment(), _networkManager.get(), _socketFactory.get());

        auto pcOrError = _peerConnectionFactory->CreatePeerConnectionOrError(config, std::move(pcDeps));
        if (!pcOrError.ok()) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to create PeerConnection: " << pcOrError.error().message();
            return;
        }
        _peerConnection = pcOrError.value();

#if defined(WEBRTC_ANDROID) || defined(WEBRTC_WIN)
        // Android and Windows hosts render the group broadcast over the call's playout (an ADM data observer), so playout must
        // run before any RTP audio arrives, as CustomImpl starts it (setAudioOutputDevice at start). WebRTC itself
        // starts playout only with a receive stream. Not before the PeerConnection: creating it initializes the voice
        // engine, which registers its audio transport on the ADM, and the ADM refuses that while playing.
        if (_audioDeviceModule && _videoContentType != VideoContentType::Screencast) {
            _threads->getWorkerThread()->BlockingCall([adm = _audioDeviceModule]() {
                SetAudioOutputDeviceById(adm.get(), "default");
            });
        }
#endif

        if (_iosInAppScreencast) {
            // CustomImpl's bitrate preferences for the in-app screen capture (adjustBitratePreferences):
            // the 2 Mbit/s video cap plus the audio headroom.
            webrtc::BitrateSettings bitrateSettings;
            bitrateSettings.min_bitrate_bps = _minOutgoingVideoBitrateKbit * 1024;
            bitrateSettings.start_bitrate_bps = std::max(_minOutgoingVideoBitrateKbit * 1024, 400 * 1000);
            bitrateSettings.max_bitrate_bps = std::max(_minOutgoingVideoBitrateKbit * 1024, iosScreencastTotalMaxBitrateBps());
            const auto bitrateResult = _peerConnection->SetBitrate(bitrateSettings);
            RTC_LOG(LS_INFO) << "GroupRef: in-app screen capture encoding, max " << *bitrateSettings.max_bitrate_bps << " bps"
                << (bitrateResult.ok() ? "" : std::string(", SetBitrate failed: ") + bitrateResult.message());
            scheduleScreencastEncodingCheck();
        }

        // 3.5. Pre-allocate video simulcast SSRCs if video is configured: three
        // layers, two for a screencast (as CustomImpl), one for an AV1 share in Single: the SSRCs go into the join
        // request, before the server's answer says whether it takes AV1 (GroupAv1Decision).
        if (_videoContentType != VideoContentType::None) {
            const int layerCount = _videoContentType == VideoContentType::Screencast
                ? (groupAv1JoinsWithSingleLayer(av1Inputs()) ? 1 : 2)
                : (_isConference ? 1 : 3);
            for (int i = 0; i < layerCount; i++) {
                SimulcastLayer layer;
                layer.ssrc = webrtc::CreateRandomId();
                layer.fidSsrc = webrtc::CreateRandomId();
                _outgoingVideoSsrcs.push_back(layer);
            }
        }

        // 4. Create data channel.
        webrtc::DataChannelInit dcInit;
        auto dcOrError = _peerConnection->CreateDataChannelOrError("data", &dcInit);
        if (dcOrError.ok()) {
            _dataChannel = dcOrError.value();
            setupDataChannel();
        }

        // 5. Add outgoing audio transceiver.
        webrtc::AudioOptions audioOpts;
        if (_videoContentType == VideoContentType::Screencast) {
            // App audio, not a microphone: no voice processing (as CustomImpl).
            audioOpts.echo_cancellation = false;
            audioOpts.noise_suppression = false;
            audioOpts.auto_gain_control = false;
            audioOpts.highpass_filter = false;
        }
        auto audioSource = _peerConnectionFactory->CreateAudioSource(audioOpts);
        auto audioTrack = _peerConnectionFactory->CreateAudioTrack("audio0", audioSource.get());

        webrtc::RtpTransceiverInit transceiverInit;
        transceiverInit.stream_ids = {"0"};
        // Send-only: this m-line never receives. Every remote audio SSRC gets
        // its own recvonly m-line that signals the SSRC (renegotiate), and is
        // found through the un-demuxable-packet tap below. Were mid 0 sendrecv,
        // it would be the only receiving audio channel until the first
        // renegotiation, so WebRTC would route unknown SSRCs to it by payload
        // type and create "unsignaled" receive streams there. Those streams
        // are reset exactly once, when the first dedicated m-line disables
        // payload-type demuxing, and a packet already handed to the worker
        // thread at that moment recreates one; nothing ever resets mid 0
        // again, so the SSRC's dedicated m-line can never register in the
        // Call's demuxer ("Sink could not be added for SSRC"): the participant
        // is heard through the stray stream but their level sink, which sits
        // on the dedicated receiver, never fires, and they are never shown as
        // speaking. With no receiving role there is nothing for WebRTC to
        // create such a stream on.
        transceiverInit.direction = webrtc::RtpTransceiverDirection::kSendOnly;

        auto result = _peerConnection->AddTransceiver(audioTrack, transceiverInit);
        if (result.ok()) {
            _outgoingAudioTransceiver = result.value();
            _outgoingAudioTrack = audioTrack;

            webrtc::RtpParameters params = _outgoingAudioTransceiver->sender()->GetParameters();
            if (params.encodings.empty()) {
                params.encodings.push_back(webrtc::RtpEncodingParameters());
            }
            // With DRED a fixed 40000 bps (WebRTC-Audio-Allocation pins it under congestion too), not the ×1024.
            params.encodings[0].max_bitrate_bps = _dredFixedPacketLossPercent > 0
                ? kGroupDredBitrateBps
                : _outgoingAudioBitrateKbit * 1024;
            _outgoingAudioTransceiver->sender()->SetParameters(params);

            if (_e2eEncryptDecrypt) {
                // RtpSenderBase stores the transformer and re-applies it from
                // SetSsrc, so installing before negotiation is fine.
                auto myAudioLevelAndSpeech = _myAudioLevelAndSpeech;
                _outgoingAudioTransceiver->sender()->SetEncoderToPacketizerFrameTransformer(
                    webrtc::make_ref_counted<FrameTransformer>(
                        true, _e2eEncryptDecrypt, int64_t(), _payloadTypeMapping,
                        [myAudioLevelAndSpeech]() -> std::pair<uint8_t, bool> {
                            if (myAudioLevelAndSpeech) {
                                return myAudioLevelAndSpeech->get();
                            }
                            return std::make_pair(0, false);
                        },
                        nullptr));
            }

            startStatsLogging();

            // Muted by default (`_isMuted` starts true): this leaves the send
            // stream stopped from the first negotiation on, not merely silent.
            applyOutgoingAudioMuteState();
        }

        // 6. Add outgoing video transceiver (no track yet — track attached later
        //    via setVideoSource). This ensures the initial offer includes a video
        //    m-line with our pre-allocated SSRCs, avoiding mid-session renegotiation.
        if (_videoContentType != VideoContentType::None && !_outgoingVideoSsrcs.empty()) {
            webrtc::RtpTransceiverInit videoInit;
            videoInit.direction = webrtc::RtpTransceiverDirection::kSendOnly;
            videoInit.stream_ids = {"video"};

            auto videoResult = _peerConnection->AddTransceiver(webrtc::MediaType::VIDEO, videoInit);
            if (videoResult.ok()) {
                _outgoingVideoTransceiver = videoResult.value();
                if (_e2eEncryptDecrypt) {
                    // One instance covers every simulcast layer:
                    // WebRtcVideoSendChannel's send_streams_ is keyed by
                    // StreamParams::first_ssrc() only, and FrameTransformer routes
                    // per-layer sinks through _sinkCallbackBySsrc.
                    _outgoingVideoTransceiver->sender()->SetEncoderToPacketizerFrameTransformer(
                        webrtc::make_ref_counted<FrameTransformer>(
                            true, _e2eEncryptDecrypt, int64_t(), _payloadTypeMapping,
                            nullptr, nullptr));
                }
                RTC_LOG(LS_INFO) << "GroupRef: Added outgoing video transceiver (no track yet)";
            }
        }

        RTC_LOG(LS_INFO) << "GroupRef: PeerConnection created successfully";

        // Levels from the start, connected or not, as CustomImpl reports them (every 100 ms in any mode, its own level
        // at least): the app's call state waits for the first report, and a voice chat's stream listener never gets a
        // connection (its join answers with a stream). Test: group_reference_levels_test.
        startAudioLevelPolling();
    }

    void emitJoinPayload(std::function<void(GroupJoinPayload const &)> completion) {
        if (!_peerConnection) return;
        _joinCompletion = std::move(completion);

        // Create offer to get local SDP with ICE/DTLS params.
        auto observer = webrtc::make_ref_counted<GRCreateSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](
                std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
                auto strong = weak.lock();
                if (!strong) return;
                strong->_threads->getMediaThread()->PostTask([weak, ownedDesc = std::move(desc)]() mutable {
                    if (auto s = weak.lock()) {
                        s->onLocalOfferCreated(std::move(ownedDesc));
                    }
                });
            },
            [](webrtc::RTCError error) {
                RTC_LOG(LS_ERROR) << "GroupRef: CreateOffer failed: " << error.message();
            }
        );

        webrtc::PeerConnectionInterface::RTCOfferAnswerOptions offerOptions;
        _peerConnection->CreateOffer(observer.get(), offerOptions);
    }

    void onLocalOfferCreated(std::unique_ptr<webrtc::SessionDescriptionInterface> offer) {
        // Munge video SSRCs and payload types in the initial offer.
        mungeVideoSsrcsInOffer(offer.get());
        mungeVideoCodecsInOffer(offer.get());

        // Set local description.
        auto* rawOffer = offer.release();
        auto observer = webrtc::make_ref_counted<GRSetSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](webrtc::RTCError error) {
                if (!error.ok()) {
                    RTC_LOG(LS_ERROR) << "GroupRef: SetLocalDescription failed: " << error.message();
                    return;
                }
                auto strong = weak.lock();
                if (!strong) return;
                strong->_threads->getMediaThread()->PostTask([weak]() {
                    if (auto s = weak.lock()) {
                        s->onLocalDescriptionSet();
                    }
                });
            }
        );
        _peerConnection->SetLocalDescription(observer.get(), rawOffer);
    }

    void onLocalDescriptionSet() {
        auto localDesc = _peerConnection->local_description();
        if (!localDesc) {
            RTC_LOG(LS_ERROR) << "GroupRef: local_description is null after SetLocalDescription";
            return;
        }

        // Extract ICE/DTLS params from local SDP.
        auto* cricketDesc = localDesc->description();
        if (!cricketDesc || cricketDesc->contents().empty()) {
            RTC_LOG(LS_ERROR) << "GroupRef: empty local description";
            return;
        }

        const auto& firstContent = cricketDesc->contents()[0];
        const auto* transportInfo = cricketDesc->GetTransportInfoByName(firstContent.mid());
        if (!transportInfo) {
            RTC_LOG(LS_ERROR) << "GroupRef: no transport info in local description";
            return;
        }

        std::string ufrag = transportInfo->description.ice_ufrag;
        std::string pwd = transportInfo->description.ice_pwd;

        // Get DTLS fingerprint.
        std::string fingerprintHash;
        std::string fingerprintValue;
        if (transportInfo->description.identity_fingerprint) {
            fingerprintHash = transportInfo->description.identity_fingerprint->algorithm;
            fingerprintValue = transportInfo->description.identity_fingerprint->GetRfc4572Fingerprint();
        }

        // Get outgoing audio SSRC from the first audio content.
        uint32_t audioSsrc = 0;
        auto* audioDesc = firstContent.media_description();
        if (audioDesc && !audioDesc->streams().empty()) {
            audioSsrc = audioDesc->streams()[0].first_ssrc();
        }

        _localUfrag = ufrag;
        _localPwd = pwd;
        _outgoingSsrc = audioSsrc;

        // Build join JSON.
        GroupJoinInternalPayload internalPayload;
        internalPayload.audioSsrc = audioSsrc;
        internalPayload.transport.ufrag = ufrag;
        internalPayload.transport.pwd = pwd;

        GroupJoinTransportDescription::Fingerprint fp;
        fp.hash = fingerprintHash;
        fp.fingerprint = fingerprintValue;
        fp.setup = "passive"; // Client is DTLS server (SSL_SERVER).
        internalPayload.transport.fingerprints.push_back(fp);

        // Include video SSRC groups if video is configured.
        if (_videoContentType != VideoContentType::None && !_outgoingVideoSsrcs.empty()) {
            GroupParticipantVideoInformation videoInfo;

            // SIM group: primary SSRCs from all layers; none for one layer (an AV1 share in Single), as CustomImpl.
            if (_outgoingVideoSsrcs.size() > 1) {
                GroupJoinPayloadVideoSourceGroup simGroup;
                simGroup.semantics = "SIM";
                for (const auto& layer : _outgoingVideoSsrcs) {
                    simGroup.ssrcs.push_back(layer.ssrc);
                }
                videoInfo.ssrcGroups.push_back(std::move(simGroup));
            }

            // FID groups: primary + RTX per layer.
            for (const auto& layer : _outgoingVideoSsrcs) {
                GroupJoinPayloadVideoSourceGroup fidGroup;
                fidGroup.semantics = "FID";
                fidGroup.ssrcs = {layer.ssrc, layer.fidSsrc};
                videoInfo.ssrcGroups.push_back(std::move(fidGroup));
            }

            internalPayload.videoInformation = std::move(videoInfo);
        }

        GroupJoinPayload payload;
        payload.audioSsrc = audioSsrc;
        payload.json = internalPayload.serialize();

        if (_joinCompletion) {
            _joinCompletion(payload);
            _joinCompletion = nullptr;
        }

        // The local description gave the sender its simulcast encodings.
        applySimulcastScale();
        applyScreencastEncodingIfNeeded();
    }

    void setJoinResponsePayload(std::string const &payload) {
        // Parse the SFU response JSON.
        auto parsed = GroupJoinResponsePayload::parse(payload);
        if (!parsed) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to parse join response";
            return;
        }

        _remoteTransport = parsed->transport;

        // The server names our own video endpoint here. The app hands the
        // engine its full participant roster — including itself — both in
        // setRequestedVideoChannels and in addIncomingVideoOutput (the local
        // tile), and relies on the engine to know which entry is "me": that
        // one is never requested from the SFU and is served from the camera
        // preview, exactly as GroupInstanceCustomImpl does.
        _ownVideoEndpointId = parsed->videoInformation ? parsed->videoInformation->endpointId : std::string();
        updateOwnPreviewOutput();

        // What the AV1 screen share needs from the server: whether it lists AV1, and the Dependency Descriptor's ID.
        // Decided before the first answer, which carries the outgoing m-line's send codecs and extensions.
        _serverVideoPayloadTypes = parsed->videoInformation ? parsed->videoInformation->payloadTypes : std::vector<GroupJoinPayloadVideoPayloadType>();
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_av1TopLayer) {
            _dependencyDescriptorId = groupDependencyDescriptorExtensionId(parsed->videoInformation ? parsed->videoInformation->extensionMap : std::vector<std::pair<uint32_t, std::string>>());
            if (_dependencyDescriptorId != 0) {
                if (const auto taken = localVideoExtensionAt(_dependencyDescriptorId)) {
                    // The first offer gave that ID to another extension, and an ID can't be re-mapped once negotiated.
                    RTC_LOG(LS_WARNING) << "GroupRef: no dependency descriptor: extension " << _dependencyDescriptorId
                        << " is " << *taken << " here";
                    _dependencyDescriptorId = 0;
                }
            }
        }
#endif
        if (_videoContentType != VideoContentType::None && !_outgoingVideoSsrcs.empty()) {
            decideAv1Sending();
        }

        // Build remote answer SDP from the parsed transport.
        auto remoteAnswer = buildRemoteAnswer();
        if (!remoteAnswer) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to build remote answer";
            return;
        }

        auto observer = webrtc::make_ref_counted<GRSetSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](webrtc::RTCError error) {
                if (!error.ok()) {
                    RTC_LOG(LS_ERROR) << "GroupRef: SetRemoteDescription failed: " << error.message();
                    return;
                }
                auto strong = weak.lock();
                if (!strong) return;
                strong->_threads->getMediaThread()->PostTask([weak]() {
                    if (auto s = weak.lock()) {
                        s->addRemoteIceCandidates();
                    }
                });
            }
        );
        _peerConnection->SetRemoteDescription(observer.get(), remoteAnswer.release());
    }

    void addRemoteIceCandidates() {
        if (!_peerConnection) return;

        // Determine the first mid (bundle transport).
        std::string bundleMid = "0";
        auto localDesc = _peerConnection->local_description();
        if (localDesc && !localDesc->description()->contents().empty()) {
            bundleMid = localDesc->description()->contents()[0].mid();
        }

        for (const auto& candidate : _remoteTransport.candidates) {
            int port = 0;
            try { port = std::stoi(candidate.port); } catch (...) { continue; }
            int component = 0;
            try { component = std::stoi(candidate.component); } catch (...) { continue; }
            int priority = 0;
            try { priority = std::stoi(candidate.priority); } catch (...) {}

            webrtc::Candidate c;
            c.set_foundation(candidate.foundation);
            c.set_component(component);
            c.set_protocol(candidate.protocol);
            c.set_priority(priority);
            c.set_address(webrtc::SocketAddress(candidate.ip, port));
            c.set_type(groupIceCandidateType(candidate.type));

            auto iceCandidate = webrtc::CreateIceCandidate(bundleMid, 0, c);
            if (iceCandidate) {
                if (!_peerConnection->AddIceCandidate(iceCandidate.get())) {
                    RTC_LOG(LS_WARNING) << "GroupRef: Failed to add ICE candidate " << candidate.ip << ":" << candidate.port;
                } else {
                    RTC_LOG(LS_INFO) << "GroupRef: Added ICE candidate " << candidate.ip << ":" << candidate.port;
                }
            }
        }

        // Activate outgoing video if configured (after join response is fully applied).
        // The video transceiver was added in start() with no track — now attach it.
        if (_getVideoSource && _videoContentType != VideoContentType::None && !_outgoingVideoTrack) {
            setVideoSource(_getVideoSource);
        }
        // The answer set the send codec: an AV1 share on every layer needs its scalability modes now, or WebRTC sends
        // AV1 as one stream until the next check (also when the track was attached before the join).
        applyScreencastEncodingIfNeeded();

        onJoined();
    }

    // The initial offer/answer is applied: every transceiver is associated
    // with a mid and _remoteTransport is populated, so renegotiation is now
    // well-defined. Apply whatever was requested before this point.
    void onJoined() {
        if (_isJoined) return;
        _isJoined = true;

        if (_hasPendingRequestedVideoChannels) {
            applyRequestedVideoChannels();
        }
        if (_pendingRenegotiation && !_isRenegotiating) {
            _pendingRenegotiation = false;
            renegotiate();
        }
    }

    // A share connection fed by the in-app capture: what may send AV1. Not a main connection that sends the screen as
    // its camera video (the app's debug "screen share as camera", also _iosInAppScreencast here), which CustomImpl never
    // runs and which keeps its three H264 layers.
    bool isAv1ScreenShare() const {
        return _iosInAppScreencast && _videoContentType == VideoContentType::Screencast;
    }

    // What GroupAv1Decision reads that is known before the join: the switch, the mode, the share, encryption, the chip.
    GroupAv1TopLayerInputs av1Inputs() const {
        GroupAv1TopLayerInputs inputs;
        inputs.allowed = _allowAv1ScreencastSending;
        inputs.layers = _av1ScreencastLayers;
        inputs.deviceCanEncode = _allowAv1ScreencastSending && PlatformInterface::SharedInstance()->canEncodeAv1Realtime();
        inputs.inAppScreencast = isAv1ScreenShare();
        inputs.encrypted = (bool)_e2eEncryptDecrypt;
        return inputs;
    }

    // As CustomImpl's configureVideoParams: the first preference our outgoing m-line offers (VP8 at 100), else H264.
    bool outgoingVideoSendsVp8() const {
        if (_videoCodecPreferences.empty()
            || _videoCodecPreferences.front() != VideoCodecName::VP8
            || !_outgoingVideoTransceiver) {
            return false;
        }
        const auto mid = _outgoingVideoTransceiver->mid();
        const auto localDesc = _peerConnection->local_description();
        if (!mid || !localDesc || !localDesc->description()) {
            return false;
        }
        const auto localMedia = localDesc->description()->GetContentDescriptionByName(*mid);
        const auto vp8 = localMedia ? webrtc::FindCodecById(localMedia->codecs(), 100) : nullptr;
        return vp8 && absl::EqualsIgnoreCase(vp8->name, webrtc::kVp8CodecName);
    }

    // Whether the screen share sends AV1 (GroupAv1Decision), and the log lines that say so, as CustomImpl's. At the join
    // response, before the first answer: its outgoing m-line carries the send codecs (the base codec: VP8 when
    // outgoingVideoSendsVp8, else H264) and the descriptor.
    void decideAv1Sending() {
        auto inputs = av1Inputs();
        inputs.serverListsAv1 = groupPayloadTypesListAv1(_serverVideoPayloadTypes);
        inputs.baseCodecName = outgoingVideoSendsVp8() ? webrtc::kVp8CodecName : webrtc::kH264CodecName;
        inputs.layerCount = (int)_outgoingVideoSsrcs.size();
        auto decision = decideGroupAv1TopLayer(inputs);
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (decision.useAv1 && !_av1TopLayer) {
            decision.useAv1 = false;
            decision.reason = "no AV1 encoder factory";
        }
        _av1InUse = decision.useAv1;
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
            if (_dependencyDescriptorId != 0) {
                RTC_LOG(LS_INFO) << "GroupAv1: dependency descriptor as header extension " << _dependencyDescriptorId;
            } else {
                RTC_LOG(LS_WARNING) << "GroupAv1: no dependency descriptor (the server gives extension "
                    << kGroupDependencyDescriptorDefaultExtensionId << " to another header extension, or this side does)";
            }
        } else if (_allowAv1ScreencastSending) {
            RTC_LOG(LS_INFO) << "GroupAv1: not sending AV1: " << decision.reason
                << " (layers: " << inputs.layerCount << ", " << inputs.baseCodecName << ")";
        }
    }

#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    // The AV1 encoder failed and H264 took over for good (Single and Every: WebRTC's encoder switch, the answer listing
    // H264 after AV1; Top: the top stream's own fallback). The next answers send H264 only and no descriptor.
    void onAv1TopLayerFailed() {
        if (!_av1InUse) {
            return;
        }
        _av1InUse = false;
        if (_av1TopLayer) {
            _av1TopLayer->setEnabled(false);
        }
        RTC_LOG(LS_WARNING) << "GroupAv1: the AV1 encoder failed; the "
            << (_av1ScreencastLayers == GroupAv1ScreencastLayers::Top ? "layer" : "share") << " goes on in H264";
        // Every's scalability modes go with AV1.
        applyScreencastEncodingIfNeeded();
    }

    // The table's AV1 106 (with L1T1/L1T3 and the group feedback) and its RTX 107.
    static void addGroupAv1Codecs(webrtc::VideoContentDescription *videoContent) {
        for (const auto &payloadType : assignGroupVideoPayloadTypes({})) {
            if (payloadType.videoCodec.name == webrtc::kAv1CodecName) {
                videoContent->AddCodec(payloadType.videoCodec);
                if (payloadType.rtxCodec) {
                    videoContent->AddCodec(*payloadType.rtxCodec);
                }
            }
        }
    }

    // The URI of an extension other than the descriptor that a video m-line of the local description has at `id`.
    std::optional<std::string> localVideoExtensionAt(uint32_t id) const {
        const auto localDesc = _peerConnection ? _peerConnection->local_description() : nullptr;
        if (!localDesc || !localDesc->description()) {
            return std::nullopt;
        }
        for (const auto &content : localDesc->description()->contents()) {
            const auto media = content.media_description();
            if (!media || media->type() != webrtc::MediaType::VIDEO) {
                continue;
            }
            for (const auto &extension : media->rtp_header_extensions()) {
                if (extension.id.value() == (int)id && extension.uri != kGroupDependencyDescriptorUri) {
                    return extension.uri;
                }
            }
        }
        return std::nullopt;
    }
#endif

    std::unique_ptr<webrtc::SessionDescriptionInterface> buildRemoteAnswer() {
        auto localDesc = _peerConnection->local_description();
        if (!localDesc || !localDesc->description()) {
            RTC_LOG(LS_ERROR) << "GroupRef: No local description available for building answer";
            return nullptr;
        }

        auto* localCricketDesc = localDesc->description();
        auto cricketDesc = std::make_unique<webrtc::SessionDescription>();
        std::vector<std::string> bundleMids;

        // Build TransportDescription from SFU response.
        webrtc::TransportDescription transportDesc;
        transportDesc.ice_ufrag = _remoteTransport.ufrag;
        transportDesc.ice_pwd = _remoteTransport.pwd;
        transportDesc.ice_mode = webrtc::ICEMODE_LITE;

        if (!_remoteTransport.fingerprints.empty()) {
            auto& fp = _remoteTransport.fingerprints[0];
            auto fingerprint = webrtc::SSLFingerprint::CreateUniqueFromRfc4572(fp.hash, fp.fingerprint);
            if (fingerprint) {
                transportDesc.identity_fingerprint = std::move(fingerprint);
            }
            // SFU sends setup=active (DTLS client).
            transportDesc.connection_role = webrtc::CONNECTIONROLE_ACTIVE;
        }

        // Build a map from mid -> SSRC for remote audio m-lines.
        // We need to find which SSRC corresponds to each recvonly transceiver mid.
        std::map<std::string, uint32_t> midToSsrc;
        for (const auto& [ssrc, info] : _remoteSsrcs) {
            if (info.transceiver) {
                auto mid = info.transceiver->mid();
                if (mid.has_value()) {
                    midToSsrc[*mid] = ssrc;
                }
            }
        }

        // Mirror the local offer: for each content in the local description,
        // create a matching content in the remote answer with the SAME mid.
        bool isFirstAudio = true;
        for (const auto& localContent : localCricketDesc->contents()) {
            const std::string& mid = localContent.mid();
            auto* localMedia = localContent.media_description();
            if (!localMedia) continue;

            if (localContent.rejected) {
                cricketDesc->AddContent(mid, localContent.type, true, localMedia->Clone());
                cricketDesc->AddTransportInfo(webrtc::TransportInfo(mid, transportDesc));
                continue;
            }

            if (localMedia->type() == webrtc::MediaType::DATA) {
                // --- Data channel: clone from local offer ---
                auto dataContent = localMedia->Clone();
                dataContent->set_direction(webrtc::RtpTransceiverDirection::kSendRecv);

                webrtc::ContentInfo ci(localContent.type, mid, std::move(dataContent));
                ci.rejected = false;
                ci.bundle_only = false;

                cricketDesc->AddContent(std::move(ci));
                cricketDesc->AddTransportInfo(webrtc::TransportInfo(mid, transportDesc));
                bundleMids.push_back(mid);

            } else if (localMedia->type() == webrtc::MediaType::AUDIO) {
                auto audioContent = std::make_unique<webrtc::AudioContentDescription>();

                // Opus codec.
                webrtc::Codec opus = webrtc::CreateAudioCodec(111, "opus", 48000, 2);
                opus.params["minptime"] = "10";
                opus.params["useinbandfec"] = "1";
                // Frame duration of OUR outgoing audio: WebRTC derives the send
                // codec from the remote answer (VoiceChannel::SetRemoteContent_w),
                // and this answer is built here, so this is where it is decided.
                // Without `ptime` the encoder uses WebRTC's 20 ms default, i.e.
                // ~50 packets/s — three times the iOS CustomImpl (requests 120,
                // clamped to 60 because this build lacks
                // WEBRTC_OPUS_SUPPORT_120MS_PTIME) and six times Android/desktop
                // (real 120 ms). In an SFU call every uplink packet is fanned out
                // to all participants, so per-packet overhead (~60 B of
                // IP/UDP/RTP/SRTP) dominates: ~24 kbit/s at 20 ms vs ~8 kbit/s at
                // 60 ms. 60 ms is what iOS has shipped since the 2024 Opus upgrade,
                // needs no build flag, and keeps small conference calls responsive;
                // 120 would save a further ~4 kbit/s for another 60 ms of delay and
                // a 120 ms hole per lost packet. maxptime leaves 120 negotiable if
                // a server-produced answer ever asks for it.
                opus.params["ptime"] = "60";
                opus.params["maxptime"] = "120";
                audioContent->AddCodec(opus);
                audioContent->set_rtcp_mux(true);

                if (isFirstAudio) {
                    // --- First audio m-line: our outgoing audio only ---
                    // The local transceiver is sendonly, so the SFU's side is
                    // recvonly: no stream ever demuxes here (see start()).
                    isFirstAudio = false;

                    // Copy RTP header extensions from local offer, excluding MID.
                    // The SFU forwards raw RTP with the sender's MID value, which
                    // would cause BUNDLE demux to route packets to the wrong channel.
                    // Without MID in the extension map, incoming media demuxes by
                    // signaled SSRC only (payload-type routing is off for this
                    // PeerConnection, see start()).
                    for (const auto& ext : localMedia->rtp_header_extensions()) {
                        if (ext.uri == webrtc::RtpExtension::kMidUri) {
                            continue;
                        }
                        audioContent->AddRtpHeaderExtension(ext);
                    }

                    audioContent->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
                } else {
                    // --- Recvonly audio transceiver: answer with sendonly ---
                    // Include the remote SSRC so PeerConnection's AudioRtpReceiver
                    // calls SetRawAudioSink for that specific SSRC; without a
                    // signaled SSRC the receiver uses SetDefaultRawAudioSink and
                    // only one transceiver wins the unsignaled stream, while the
                    // others' RemoteAudioSource never receives PCM and our
                    // GRAudioLevelSink::OnData never fires. MID is excluded from
                    // the m-line below so BUNDLE demux falls back to SSRC.
                    audioContent->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAudioLevelUri, webrtc::RtpHeaderExtensionId(1)));
                    audioContent->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kAbsSendTimeUri, webrtc::RtpHeaderExtensionId(2)));
                    audioContent->AddRtpHeaderExtension(webrtc::RtpExtension(webrtc::RtpExtension::kTransportSequenceNumberUri, webrtc::RtpHeaderExtensionId(3)));

                    audioContent->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);

                    auto ssrcIt = midToSsrc.find(mid);
                    if (ssrcIt != midToSsrc.end()) {
                        webrtc::StreamParams stream;
                        stream.cname = "sfu-audio";
                        stream.add_ssrc(ssrcIt->second);
                        audioContent->AddStream(stream);
                    }
                }

                webrtc::ContentInfo ci(webrtc::MediaProtocolType::kRtp, mid, std::move(audioContent));
                ci.rejected = false;
                ci.bundle_only = false;

                cricketDesc->AddContent(std::move(ci));
                cricketDesc->AddTransportInfo(webrtc::TransportInfo(mid, transportDesc));
                bundleMids.push_back(mid);

            } else if (localMedia->type() == webrtc::MediaType::VIDEO) {
                auto videoContent = std::make_unique<webrtc::VideoContentDescription>();

                // Determine if this is our outgoing video or an incoming recvonly.
                bool isOutgoing = (_outgoingVideoTransceiver &&
                                   _outgoingVideoTransceiver->mid().has_value() &&
                                   *_outgoingVideoTransceiver->mid() == mid);

                // Primary codec: H264 PT 104, or VP8 PT 100 on our outgoing m-line when it sends VP8
                // (outgoingVideoSendsVp8). Our outgoing m-line answers H264 with the profile it
                // offered: an answer naming another H264 profile negotiates no H264 at all, and the
                // in-app screen capture's encoder offers constrained high at level 5.2 only.
                const bool sendsVp8 = isOutgoing && outgoingVideoSendsVp8();
                const int primaryPayloadType = sendsVp8 ? 100 : 104;
                webrtc::Codec primary = webrtc::CreateVideoCodec(primaryPayloadType, sendsVp8 ? webrtc::kVp8CodecName : webrtc::kH264CodecName);
                if (!sendsVp8) {
                    primary.SetParam("level-asymmetry-allowed", "1");
                    primary.SetParam("packetization-mode", "1");
                    primary.SetParam("profile-level-id", isOutgoing ? offeredH264ProfileLevelId(localMedia, "42e01f") : "42e01f");
                    if (isOutgoing && _iosInAppScreencast) {
                        RTC_LOG(LS_INFO) << "GroupRef: Screencast video codec: H264, profile-level-id: " << offeredH264ProfileLevelId(localMedia, "none");
                    }
                }
                primary.AddFeedbackParam(webrtc::FeedbackParam("nack"));
                primary.AddFeedbackParam(webrtc::FeedbackParam("nack", "pli"));
                primary.AddFeedbackParam(webrtc::FeedbackParam("ccm", "fir"));
                primary.AddFeedbackParam(webrtc::FeedbackParam("goog-remb"));
                primary.AddFeedbackParam(webrtc::FeedbackParam("transport-cc"));

                // RTX codec: PT 105 (apt=104), or 101 (apt=100) for VP8.
                webrtc::Codec rtx = webrtc::CreateVideoRtxCodec(primaryPayloadType + 1, primaryPayloadType);

#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
                // Our AV1 screen share (decideAv1Sending): the answer's first codec is the send codec. Single and Every
                // send AV1, with H264 after it for WebRTC's encoder switch if AV1 fails (the factory's selector); Top
                // sends H264 and lists AV1 after it, the codec its top encoding names (setGroupAv1TopLayerCodecs,
                // WebRTC's mixed-codec simulcast). The table's entry lists L1T3, which Every sets on each encoding.
                const bool outgoingAv1 = isOutgoing && _av1InUse;
                const bool av1First = outgoingAv1 && _av1ScreencastLayers != GroupAv1ScreencastLayers::Top;
                if (av1First) {
                    addGroupAv1Codecs(videoContent.get());
                }
#endif
                videoContent->AddCodec(primary);
                videoContent->AddCodec(rtx);
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
                if (outgoingAv1 && !av1First) {
                    addGroupAv1Codecs(videoContent.get());
                }
                // AV1 106/107 on every incoming m-line whose local offer lists it (mungeVideoCodecsInOffer pins it
                // there): any sender's top screen-share layer may be AV1 (GroupVideoPayloadTypes).
                if (!isOutgoing && localOfferListsGroupAv1(localMedia)) {
                    webrtc::Codec av1 = webrtc::CreateVideoCodec(groupAv1VideoFormat());
                    av1.id = kGroupAv1PayloadType;
                    av1.AddFeedbackParam(webrtc::FeedbackParam("nack"));
                    av1.AddFeedbackParam(webrtc::FeedbackParam("nack", "pli"));
                    av1.AddFeedbackParam(webrtc::FeedbackParam("ccm", "fir"));
                    av1.AddFeedbackParam(webrtc::FeedbackParam("goog-remb"));
                    av1.AddFeedbackParam(webrtc::FeedbackParam("transport-cc"));
                    videoContent->AddCodec(av1);
                    videoContent->AddCodec(webrtc::CreateVideoRtxCodec(kGroupAv1RtxPayloadType, kGroupAv1PayloadType));
                }
#endif
                videoContent->set_rtcp_mux(true);

                // RTP header extensions: copy from the local offer's video m-line.
                // Exclude MID from ALL video m-lines. The SFU forwards raw RTP
                // with the sender's MID value, and the transport-level demuxer would
                // route packets to the wrong channel. Without MID negotiated for
                // video, PeerConnection uses SSRC/PT-based routing instead.
                std::vector<webrtc::RtpExtension> videoExtensions = localMedia->rtp_header_extensions();
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
                if (isOutgoing && _av1TopLayer) {
                    // An AV1 share's send extensions are this answer's: the Dependency Descriptor goes out with AV1 only,
                    // as from CustomImpl (after a fallback the H264 encoder may describe its frames too). Other
                    // instances answer with their offer's extensions, as before.
                    videoExtensions = groupReferenceVideoHeaderExtensions(videoExtensions, _av1InUse ? _dependencyDescriptorId : 0);
                }
#endif
                for (const auto& ext : videoExtensions) {
                    if (ext.uri == webrtc::RtpExtension::kMidUri) {
                        continue;
                    }
                    videoContent->AddRtpHeaderExtension(ext);
                }

                if (isOutgoing) {
                    // Outgoing video is sendonly — answer with recvonly.
                    videoContent->set_direction(webrtc::RtpTransceiverDirection::kRecvOnly);
                } else {
                    videoContent->set_direction(webrtc::RtpTransceiverDirection::kSendOnly);

                    // Include remote SSRCs for SSRC-based demux. Required: the
                    // factory discards video packets with unsignaled SSRCs (see
                    // GroupReferenceFieldTrials), so an endpoint is only received through
                    // the SSRC groups signaled here.
                    for (const auto& [epId, ep] : _remoteVideoEndpoints) {
                        if (ep.transceiver && ep.transceiver->mid().has_value() &&
                            *ep.transceiver->mid() == mid) {

                            webrtc::StreamParams stream;
                            stream.cname = "sfu-video";
                            std::vector<uint32_t> allSsrcs;

                            for (const auto& group : ep.ssrcGroups) {
                                webrtc::SsrcGroup cricketGroup(group.semantics, group.ssrcs);
                                stream.ssrc_groups.push_back(cricketGroup);
                                for (uint32_t s : group.ssrcs) {
                                    if (std::find(allSsrcs.begin(), allSsrcs.end(), s) == allSsrcs.end()) {
                                        allSsrcs.push_back(s);
                                    }
                                }
                            }
                            for (uint32_t s : allSsrcs) {
                                stream.add_ssrc(s);
                            }

                            videoContent->AddStream(stream);
                            break;
                        }
                    }
                }

                webrtc::ContentInfo ci(webrtc::MediaProtocolType::kRtp, mid, std::move(videoContent));
                ci.rejected = false;
                ci.bundle_only = false;

                cricketDesc->AddContent(std::move(ci));
                cricketDesc->AddTransportInfo(webrtc::TransportInfo(mid, transportDesc));
                bundleMids.push_back(mid);
            }
        }

        // Bundle group.
        if (!bundleMids.empty()) {
            webrtc::ContentGroup bundleGroup(webrtc::GROUP_TYPE_BUNDLE);
            for (const auto& name : bundleMids) {
                bundleGroup.AddContentName(name);
            }
            cricketDesc->AddGroup(bundleGroup);
        }

        auto jsepAnswer = webrtc::CreateSessionDescription(
            webrtc::SdpType::kAnswer, "0", "0", std::move(cricketDesc));

        // Add ICE candidates.
        if (!bundleMids.empty()) {
            for (const auto& candidate : _remoteTransport.candidates) {
                int port = 0;
                try { port = std::stoi(candidate.port); } catch (...) { continue; }
                int component = 0;
                try { component = std::stoi(candidate.component); } catch (...) { continue; }
                int priority = 0;
                try { priority = std::stoi(candidate.priority); } catch (...) {}

                webrtc::Candidate c;
                c.set_foundation(candidate.foundation);
                c.set_component(component);
                c.set_protocol(candidate.protocol);
                c.set_priority(priority);
                c.set_address(webrtc::SocketAddress(candidate.ip, port));
                c.set_type(groupIceCandidateType(candidate.type));

                // Add to the first transport (bundled).
                auto iceCandidate = webrtc::CreateIceCandidate(bundleMids[0], 0, c);
                if (iceCandidate) {
                    jsepAnswer->AddCandidate(iceCandidate.get());
                }
            }
        }

        return jsepAnswer;
    }

    void setConnectionMode(GroupConnectionMode mode) {
        // PeerConnection manages its own connection state; the mode scopes rtcConnectivityUpdated.
        _connectionMode = mode;
        updateRtcConnectivity();
    }

    // Only for a non-screencast main connection whose onPlayoutFrame observes this engine's own module
    // (createAudioDeviceModule): start the selected output if it is not playing (WebRTC starts it only with a receive
    // stream and AudioState stops it with the last one), keeping a running one as it is.
    void ensurePlayoutRunning() {
        if (!_onPlayoutFrame
            || _createWrappedAudioDeviceModule
            || _videoContentType == VideoContentType::Screencast
            || !_audioDeviceModule
            || !_peerConnection) {
            return;
        }
        _threads->getWorkerThread()->BlockingCall([adm = _audioDeviceModule]() {
            if (!adm->Playing() && adm->InitPlayout() == 0) {
                adm->StartPlayout();
            }
        });
    }

    void setIsMuted(bool isMuted) {
        _isMuted = isMuted;
        applyOutgoingAudioMuteState();
    }

    // Mute has to stop the outgoing RTP stream, not just silence it. A disabled
    // track only reaches ChannelSend::SetInputMute, which zeroes the samples but
    // keeps encoding and sending, so a muted participant still cost the SFU and
    // every peer a full Opus stream (~50 packets/s at level 0 — the CLI's
    // "Muted audio leaks" check counts them at the SFU). What actually starts
    // and stops the AudioSendStream is the sender's `encodings[0].active`
    // (WebRtcAudioSendStream::UpdateSendState), toggled here without a
    // renegotiation — the PeerConnection counterpart of CustomImpl's
    // `_outgoingAudioChannel->Enable(!_isMuted)`. The track is disabled as well
    // so the AGC/level path still sees the mute, and the ADM microphone mute
    // (on iOS the system mute, which is also what drives the muted-speech hint)
    // is applied exactly as CustomImpl's onUpdatedIsMuted does. Before the
    // first negotiation the parameters land in the sender's init parameters and
    // are applied from RtpSenderBase::SetSsrc, so calling this from start() is
    // fine. Runs on the media thread, which is the PeerConnection's signaling
    // thread, as GetParameters/SetParameters require.
    void applyOutgoingAudioMuteState() {
        const bool sending = !_isMuted;
        if (_outgoingAudioTrack) {
            _outgoingAudioTrack->set_enabled(sending);
        }
        if (_outgoingAudioTransceiver) {
            auto sender = _outgoingAudioTransceiver->sender();
            webrtc::RtpParameters params = sender->GetParameters();
            if (params.encodings.empty()) {
                RTC_LOG(LS_WARNING) << "GroupRef: outgoing audio sender has no encodings, cannot apply mute state";
            } else if (params.encodings[0].active != sending) {
                params.encodings[0].active = sending;
                webrtc::RTCError error = sender->SetParameters(params);
                if (!error.ok()) {
                    RTC_LOG(LS_WARNING) << "GroupRef: failed to set outgoing audio active=" << sending << ": " << error.message();
                }
            }
        }
        if (_audioDeviceModule) {
            _threads->getWorkerThread()->BlockingCall([adm = _audioDeviceModule, isMuted = _isMuted]() {
                bool isDeviceMuteAvailable = false;
                if (adm->MicrophoneMuteIsAvailable(&isDeviceMuteAvailable) == 0 && isDeviceMuteAvailable) {
                    adm->SetMicrophoneMute(isMuted);
                }
            });
        }
    }

    // A participant's playout volume (the app's per-participant slider and "mute for me", 0), as CustomImpl's
    // channel gain: the receive stream's output gain, through the remote track's source. Kept per SSRC and applied
    // again when the SSRC's receiver appears (wireRemoteAudioLevelSinks), since the app sets it before that.
    void setVolume(uint32_t ssrc, double volume) {
        _ssrcVolumes[ssrc] = volume;
        applyVolume(ssrc);
    }

    void applyVolume(uint32_t ssrc) {
        const auto volume = _ssrcVolumes.find(ssrc);
        const auto info = _remoteSsrcs.find(ssrc);
        if (volume == _ssrcVolumes.end() || info == _remoteSsrcs.end() || !info->second.transceiver) {
            return;
        }
        const auto receiver = info->second.transceiver->receiver();
        const auto track = receiver ? receiver->track() : nullptr;
        if (!track || track->kind() != webrtc::MediaStreamTrackInterface::kAudioKind) {
            return;
        }
        if (const auto source = static_cast<webrtc::AudioTrackInterface *>(track.get())->GetSource()) {
            source->SetVolume(volume->second);
            RTC_LOG(LS_INFO) << "GroupRef: volume " << volume->second << " for SSRC " << ssrc;
        }
    }

    void stop(std::function<void()> completion) {
        _isPollingAudioLevels = false;
        _isLoggingStats = false;
        _isScreencastEncodingCheckStopped = true;
        if (_videoCapture && _ownPreviewOutputSet) {
            _videoCapture->setOutput(nullptr);
            _ownPreviewOutputSet = false;
        }
        detachAllVideoSinkProxies();
        if (_peerConnection) {
            _peerConnection->Close();
        }
        if (completion) {
            completion();
        }
    }

    void removeSsrcs(std::vector<uint32_t> ssrcs) {
        bool stopped = false;
        for (uint32_t ssrc : ssrcs) {
            auto it = _remoteSsrcs.find(ssrc);
            if (it == _remoteSsrcs.end()) {
                continue;
            }
            if (it->second.transceiver) {
                it->second.transceiver->StopStandard();
                stopped = true;
            }
            _remoteSsrcs.erase(it);
            _audioSsrcTap->forget(ssrc);
            RTC_LOG(LS_INFO) << "GroupRef: removed audio SSRC " << ssrc;
        }
        if (stopped) {
            renegotiate();
        }
    }
    void removeIncomingVideoSource(uint32_t) {}
    void setIsNoiseSuppressionEnabled(bool isNoiseSuppressionEnabled) {
        if (_noiseSuppressionConfiguration) {
            _noiseSuppressionConfiguration->isEnabled = isNoiseSuppressionEnabled;
        }
    }
    void setVideoCapture(std::shared_ptr<VideoCaptureInterface> videoCapture) {
        if (_videoCapture && _videoCapture != videoCapture && _ownPreviewOutputSet) {
            _videoCapture->setOutput(nullptr);
            _ownPreviewOutputSet = false;
        }
        _videoCapture = std::move(videoCapture);
        setVideoSource(_videoCapture ? videoCaptureToGetVideoSource(_videoCapture) : nullptr);
        updateOwnPreviewOutput();
    }
    void setVideoSource(std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource) {
        // Remember the getter even when the track cannot be attached yet, and
        // forget it on disable: addRemoteIceCandidates re-applies _getVideoSource
        // after the join handshake, and must not resurrect a camera the app
        // switched off in between.
        _getVideoSource = getVideoSource;

        if (!_peerConnection || !_peerConnectionFactory) return;
        if (!_outgoingVideoTransceiver) return;

        if (!getVideoSource) {
            if (_outgoingVideoTransceiver) {
                _outgoingVideoTransceiver->sender()->SetTrack(nullptr);
            }
            _outgoingVideoTrack = nullptr;
            return;
        }

        auto source = getVideoSource();
        if (!source) return;

        auto videoTrack = _peerConnectionFactory->CreateVideoTrack(source, "video0");
        if (!videoTrack) return;

        _outgoingVideoTrack = videoTrack;

        // Just attach track — transceiver was already added in start(),
        // and SSRCs were munged into the initial offer.
        _outgoingVideoTransceiver->sender()->SetTrack(videoTrack.get());
        applyScreencastEncodingIfNeeded();
    }
    // The outgoing track's frame size before adaptation, or (0, 0) while no frame has arrived.
    std::pair<int, int> currentOutgoingVideoFrameSize() const {
        if (!_outgoingVideoTrack || !_outgoingVideoTrack->GetSource()) {
            return std::make_pair(0, 0);
        }
        webrtc::VideoTrackSourceInterface::Stats stats;
        if (!_outgoingVideoTrack->GetSource()->GetStats(&stats)) {
            return std::make_pair(0, 0);
        }
        return std::make_pair(stats.input_width, stats.input_height);
    }

    // Each simulcast layer has half the width and height of the layer above it, as in CustomImpl and as the SFU
    // expects (180/360/720). AddTransceiver gives its one encoding a scale of 1, the first of our munged SSRCs takes
    // it over, and with a scale on any encoding WebRTC no longer halves the others itself: every layer would be sent
    // at the full size of the frame. The in-app screen capture sets its own scales.
    void applySimulcastScale() {
        if (_iosInAppScreencast || !_outgoingVideoTransceiver) {
            return;
        }
        auto sender = _outgoingVideoTransceiver->sender();
        webrtc::RtpParameters parameters = sender->GetParameters();
        if (parameters.encodings.size() < 2) {
            return;
        }
        double scale = 1.0;
        for (auto encoding = parameters.encodings.rbegin(); encoding != parameters.encodings.rend(); ++encoding) {
            encoding->scale_resolution_down_by = scale;
            scale *= 2.0;
        }
        const webrtc::RTCError error = sender->SetParameters(parameters);
        if (!error.ok()) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to scale the simulcast layers: " << error.message();
        }
    }

    // The in-app screen capture's encodings (iosScreencastLayerParameters for the frame size: top layer
    // at most 1 Mpx and 2 Mbit/s, low layer 240p, every layer up to 60 fps), applied whenever the
    // sender's differ: after every negotiation step and once a second, since folding or rotating the
    // phone changes the frame size. CustomImpl does the same through its send channel
    // (adjustVideoSendParams); the encodings exist only once a local description assigned the SSRCs.
    void applyScreencastEncodingIfNeeded() {
        if (!_iosInAppScreencast || !_outgoingVideoTransceiver) {
            return;
        }
        auto sender = _outgoingVideoTransceiver->sender();
        webrtc::RtpParameters parameters = sender->GetParameters();
        if (parameters.encodings.empty()) {
            return;
        }
        const auto frameSize = currentOutgoingVideoFrameSize();
        const auto layers = iosScreencastLayerParameters((int)parameters.encodings.size(), frameSize.first, frameSize.second);
        // AV1 on every layer is WebRTC's AV1 simulcast: a scalability mode (with the scale) on each encoding, else
        // WebRTC sends AV1 as one stream (IsCodecDisabledForSimulcast). L1T3: three temporal layers in each stream,
        // described by the dependency descriptor (SvtAv1Encoder). Cleared otherwise, also after AV1 failed.
        std::optional<std::string> scalabilityMode;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        if (_av1InUse && _av1ScreencastLayers == GroupAv1ScreencastLayers::Every) {
            scalabilityMode = std::string(webrtc::ScalabilityModeToString(webrtc::ScalabilityMode::kL1T3));
        }
#endif
        bool changed = false;
        for (size_t i = 0; i < parameters.encodings.size() && i < layers.size(); i++) {
            auto &encoding = parameters.encodings[i];
            const auto &layer = layers[i];
            const std::optional<int> minBitrateBps = layer.minBitrateBps > 0 ? std::optional<int>(layer.minBitrateBps) : encoding.min_bitrate_bps;
            if (encoding.min_bitrate_bps != minBitrateBps
                || encoding.max_bitrate_bps != layer.maxBitrateBps
                || encoding.max_framerate != (double)layer.maxFramerate
                || encoding.scale_resolution_down_by != layer.scaleResolutionDownBy
                || encoding.scalability_mode != scalabilityMode) {
                changed = true;
                encoding.min_bitrate_bps = minBitrateBps;
                encoding.max_bitrate_bps = layer.maxBitrateBps;
                encoding.max_framerate = (double)layer.maxFramerate;
                encoding.scale_resolution_down_by = layer.scaleResolutionDownBy;
                encoding.scalability_mode = scalabilityMode;
            }
        }
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
        // Top: AV1 on the top layer, H264 below it; H264 on every layer once AV1 failed. Set once the sender has its
        // negotiated codecs (the check runs every second).
        if (_av1ScreencastLayers == GroupAv1ScreencastLayers::Top && (_av1InUse || _av1TopLayerCodecsSet)) {
            std::vector<std::optional<webrtc::RtpCodec>> codecsBefore;
            for (const auto &encoding : parameters.encodings) {
                codecsBefore.push_back(encoding.codec);
            }
            if (setGroupAv1TopLayerCodecs(parameters, _av1InUse)) {
                _av1TopLayerCodecsSet = true;
                for (size_t i = 0; i < parameters.encodings.size(); i++) {
                    if (parameters.encodings[i].codec != codecsBefore[i]) {
                        changed = true;
                    }
                }
            }
        }
#endif
        if (!changed) {
            return;
        }
        const auto result = sender->SetParameters(parameters);
        const auto applied = sender->GetParameters();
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
        if (result.ok()) {
            RTC_LOG(LS_INFO) << "GroupRef: Screencast send parameters for " << frameSize.first << "x" << frameSize.second
                << ", applied:" << description.str();
        } else {
            // The sender keeps its previous parameters, so the next check (in a second) sees the change again and
            // retries it; until one is accepted the share sends with the previous encodings (after an AV1 failure in
            // Top: a silent top layer, the lower layers unaffected).
            RTC_LOG(LS_WARNING) << "GroupRef: Screencast send parameters for " << frameSize.first << "x" << frameSize.second
                << " rejected: " << result.message() << ", applied:" << description.str();
        }
    }

    void scheduleScreencastEncodingCheck() {
        if (!_iosInAppScreencast || _isScreencastEncodingCheckScheduled || _isScreencastEncodingCheckStopped) {
            return;
        }
        _isScreencastEncodingCheckScheduled = true;
        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask([weak]() {
            auto strong = weak.lock();
            if (!strong) {
                return;
            }
            strong->_isScreencastEncodingCheckScheduled = false;
            if (!strong->_peerConnection || strong->_isScreencastEncodingCheckStopped) {
                return;
            }
            strong->applyScreencastEncodingIfNeeded();
            strong->scheduleScreencastEncodingCheck();
        }, webrtc::TimeDelta::Millis(1000));
    }

    void setAudioOutputDevice(const std::string &id) {
#ifndef WEBRTC_IOS
        _threads->getWorkerThread()->BlockingCall([&] {
            if (_audioDeviceModule) {
                SetAudioOutputDeviceById(_audioDeviceModule.get(), id);
            }
        });
#endif // WEBRTC_IOS
    }

    void setAudioInputDevice(const std::string &id) {
#ifndef WEBRTC_IOS
        _threads->getWorkerThread()->BlockingCall([&] {
            if (_audioDeviceModule) {
                SetAudioInputDeviceById(_audioDeviceModule.get(), id);
            }
        });
#endif // WEBRTC_IOS
    }

    void addExternalAudioSamples(std::vector<uint8_t> &&samples) {
        if (_externalAudioRecorder) {
            appendGroupExternalAudioSamples(_externalAudioSamples, _externalAudioSamplesMutex, samples);
        }
    }
    void addOutgoingVideoOutput(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>) {}
    void addIncomingVideoOutput(std::string const &endpointId, std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
        auto& entry = _videoSinkProxies[endpointId];
        if (!entry.proxy) {
            entry.proxy = std::make_shared<GRVideoSinkProxy>();
        }
        entry.proxy->addSink(std::move(sink));

        if (!_ownVideoEndpointId.empty() && endpointId == _ownVideoEndpointId) {
            // The local tile: fed from the camera preview, never from a track.
            updateOwnPreviewOutput();
            return;
        }

        // The endpoint's track may not exist yet (video requested before the
        // join, or its renegotiation still in flight); wirePendingVideoSinks /
        // onTrackAdded attach the proxy once it does.
        attachVideoSinkProxy(endpointId, entry);
    }

    // Points the camera's preview output at the proxy holding the app's sinks
    // for our own endpoint. Safe to call whenever either side changes: the
    // capture (setVideoCapture), the endpoint id (join response) or the sinks
    // (addIncomingVideoOutput) — it is a no-op until all three exist.
    void updateOwnPreviewOutput() {
        if (!_videoCapture || _ownVideoEndpointId.empty()) return;
        auto it = _videoSinkProxies.find(_ownVideoEndpointId);
        if (it == _videoSinkProxies.end() || !it->second.proxy) return;
        _videoCapture->setOutput(it->second.proxy);
        _ownPreviewOutputSet = true;
    }

    // The requested set minus our own endpoint: what may actually be asked of
    // the SFU. The own entry is filtered here rather than in
    // setRequestedVideoChannels because the app's first request usually
    // arrives before the join response has told us which endpoint is ours.
    std::vector<VideoChannelDescription> remoteRequestedVideoChannels() const {
        std::vector<VideoChannelDescription> result;
        result.reserve(_requestedVideoChannels.size());
        for (const auto& ch : _requestedVideoChannels) {
            if (!_ownVideoEndpointId.empty() && ch.endpointId == _ownVideoEndpointId) {
                continue;
            }
            result.push_back(ch);
        }
        return result;
    }
    void setRequestedVideoChannels(std::vector<VideoChannelDescription>&& channels) {
        if (!_peerConnection) return;

        // Keep the full requested set: it is applied once the join handshake
        // completes and re-sent to the SFU when the data channel opens.
        _requestedVideoChannels = std::move(channels);

        if (!_isJoined) {
            // The app requests video for the participants it already knows
            // about right after emitJoinPayload, before the join response is
            // applied. Renegotiating then cannot work: none of the transceivers
            // has a mid yet, so CreateOffer hands EVERY m-line a fresh mid from
            // PeerConnection's monotonic generator and SetLocalDescription
            // rejects the offer ("order of m-lines in subsequent offer doesn't
            // match"), and the remote answer would be built from an empty
            // _remoteTransport anyway. Defer until the initial offer/answer
            // has been applied.
            _hasPendingRequestedVideoChannels = true;
            RTC_LOG(LS_INFO) << "GroupRef: deferring " << _requestedVideoChannels.size()
                             << " requested video channel(s) until joined";
            return;
        }

        applyRequestedVideoChannels();
    }

    void applyRequestedVideoChannels() {
        _hasPendingRequestedVideoChannels = false;
        const std::vector<VideoChannelDescription> channels = remoteRequestedVideoChannels();

        bool changed = false;

        std::set<std::string> requestedEndpoints;
        for (const auto& ch : channels) {
            requestedEndpoints.insert(ch.endpointId);
        }

        // Record every video SSRC's owner before any transceiver is added, so a
        // decryptor installed below already resolves. Done for the whole
        // requested set rather than only new endpoints: a later request can
        // carry a userId the first one lacked.
        for (const auto& ch : channels) {
            for (const auto& group : ch.ssrcGroups) {
                for (uint32_t s : group.ssrcs) {
                    _userIds->setUserId(s, ch.userId);
                }
            }
        }

        // Add new endpoints.
        for (const auto& ch : channels) {
            auto existing = _remoteVideoEndpoints.find(ch.endpointId);
            if (existing != _remoteVideoEndpoints.end()) {
                // A transceiver without a mid was never negotiated (its
                // renegotiation failed, or is still in flight); ask again
                // rather than leaving it orphaned.
                if (existing->second.transceiver && !existing->second.transceiver->mid().has_value()) {
                    changed = true;
                }
                continue;
            }

            webrtc::RtpTransceiverInit init;
            init.direction = webrtc::RtpTransceiverDirection::kRecvOnly;
            init.stream_ids = {"video-" + ch.endpointId};

            auto result = _peerConnection->AddTransceiver(webrtc::MediaType::VIDEO, init);
            if (!result.ok()) {
                RTC_LOG(LS_ERROR) << "GroupRef: Failed to add video transceiver for endpoint "
                                  << ch.endpointId << ": " << result.error().message();
                continue;
            }

            RemoteVideoEndpoint ep;
            ep.transceiver = result.value();

            if (_e2eEncryptDecrypt) {
                // Runs after the loop above registered this endpoint's SSRCs, so
                // the resolver already has the userId before the first frame.
                auto userIds = _userIds;
                ep.transceiver->receiver()->SetDepacketizerToDecoderFrameTransformer(
                    webrtc::make_ref_counted<FrameTransformer>(
                        false, _e2eEncryptDecrypt,
                        [userIds](uint32_t frameSsrc) -> int64_t {
                            return userIds->userIdForSsrc(frameSsrc);
                        },
                        _payloadTypeMapping, nullptr, nullptr));
            }
            ep.ssrcGroups = ch.ssrcGroups;
            _remoteVideoEndpoints[ch.endpointId] = std::move(ep);
            changed = true;

            RTC_LOG(LS_INFO) << "GroupRef: Added recvonly video transceiver for endpoint " << ch.endpointId;
        }

        // Remove gone endpoints.
        for (auto it = _remoteVideoEndpoints.begin(); it != _remoteVideoEndpoints.end(); ) {
            if (requestedEndpoints.find(it->first) == requestedEndpoints.end()) {
                RTC_LOG(LS_INFO) << "GroupRef: Removing video endpoint " << it->first;
                detachVideoSinkProxy(it->first);
                it->second.transceiver->StopStandard();
                it = _remoteVideoEndpoints.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }

        if (changed) {
            renegotiate();
        }

        sendReceiverVideoConstraints(channels);
    }
    void getStats(std::function<void(GroupInstanceStats)> completion) {
        if (!_peerConnection) {
            if (completion) completion(GroupInstanceStats{});
            return;
        }
        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
        auto observer = webrtc::make_ref_counted<GRStatsObserver>(
            [weak, completion = std::move(completion)](webrtc::scoped_refptr<const webrtc::RTCStatsReport> report) {
                if (auto strong = weak.lock()) {
                    strong->logAudioStatsFromReport(std::move(report));
                }
                if (completion) completion(GroupInstanceStats{});
            });
        _peerConnection->GetStats(observer.get());
    }
    void internal_addCustomNetworkEvent(bool) {}

private:
    void setupDataChannel() {
        _dataChannelObserver = std::make_unique<GRDataChannelObserver>();

        _dataChannelObserver->onStateChange = [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())]() {
            auto strong = weak.lock();
            if (!strong) return;
            strong->_threads->getMediaThread()->PostTask([weak]() {
                if (auto s = weak.lock()) {
                    s->onDataChannelStateChanged();
                }
            });
        };

        _dataChannelObserver->onMessage = [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](
            webrtc::DataBuffer const &buffer) {
            if (buffer.binary) return;
            std::string msg(buffer.data.data(), buffer.data.data() + buffer.data.size());
            auto strong = weak.lock();
            if (!strong) return;
            strong->_threads->getMediaThread()->PostTask([weak, msg = std::move(msg)]() {
                if (auto s = weak.lock()) {
                    s->onDataChannelMessage(msg);
                }
            });
        };

        _dataChannel->RegisterObserver(_dataChannelObserver.get());
    }

    void onDataChannelStateChanged() {
        if (_dataChannel && _dataChannel->state() == webrtc::DataChannelInterface::DataState::kOpen) {
            const bool wasOpen = _isDataChannelOpen;
            _isDataChannelOpen = true;
            RTC_LOG(LS_INFO) << "GroupRef: Data channel open";
            if (!wasOpen && !_requestedVideoChannels.empty()) {
                // Constraints requested while the channel was still connecting
                // were dropped by sendReceiverVideoConstraints, and the SFU
                // forwards no video until it receives them.
                sendReceiverVideoConstraints(remoteRequestedVideoChannels());
            }
        } else {
            _isDataChannelOpen = false;
        }
    }

    void onDataChannelMessage(std::string const &msg) {
        // Forward all data channel messages to the application.
        // Audio SSRCs are discovered reactively from incoming RTP via
        // a frame-transformer tap (added in a follow-up commit); video
        // channel requests are app-driven via setRequestedVideoChannels.
        if (_dataChannelMessageReceived) {
            _dataChannelMessageReceived(msg);
        }
    }

    static constexpr int kDiscoveryRenegotiationDelayMs = 250;

    void scheduleDiscoveryRenegotiation() {
        if (_discoveryRenegotiationScheduled) return;
        _discoveryRenegotiationScheduled = true;

        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask(
            [weak]() {
                auto strong = weak.lock();
                if (!strong) return;
                strong->_discoveryRenegotiationScheduled = false;
                strong->renegotiate();
            },
            webrtc::TimeDelta::Millis(kDiscoveryRenegotiationDelayMs));
    }

    void renegotiate() {
        // Nothing can be renegotiated before the initial offer/answer has been
        // applied (see setRequestedVideoChannels); onJoined() picks this up.
        if (!_isJoined) {
            _pendingRenegotiation = true;
            return;
        }
        // Serialize renegotiations: if one is already in flight, defer.
        if (_isRenegotiating) {
            _pendingRenegotiation = true;
            return;
        }
        _isRenegotiating = true;

        // Create new offer (with recvonly transceivers for remote SSRCs),
        // then build a matching remote answer.

        // First, add recvonly transceivers for SSRCs that don't have one yet.
        for (auto& [ssrc, info] : _remoteSsrcs) {
            if (!info.transceiver) {
                webrtc::RtpTransceiverInit init;
                init.direction = webrtc::RtpTransceiverDirection::kRecvOnly;
                init.stream_ids = {std::to_string(ssrc)};

                auto result = _peerConnection->AddTransceiver(webrtc::MediaType::AUDIO, init);
                if (result.ok()) {
                    info.transceiver = result.value();
                    // Install a per-receiver pass-through transformer BEFORE SDP negotiation
                    // assigns the signaled SSRC. AudioRtpReceiver stores it on the receiver
                    // member field; when Reconfigure runs later (during SetRemoteDescription
                    // processing of the answer's m-line), media_channel propagates it to the
                    // newly-created ChannelReceive's frame_transformer_delegate_, which calls
                    // RegisterTransformedFrameCallback on our instance. Without this, the
                    // signaled stream constructs with frame_transformer=nullptr, and the e2e
                    // decrypt hook would have no attachment point.
                    // Each receiver gets its OWN instance: sharing one across
                    // receivers makes Register{Sink,}TransformedFrameCallback
                    // overwrite valid registrations (verified empirically).
                    if (_e2eEncryptDecrypt) {
                        auto userIds = _userIds;
                        auto threads = _threads;
                        const auto weakSelf = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
                        auto audioArrived = info.audioArrived;
                        info.perReceiverTransformer = webrtc::make_ref_counted<FrameTransformer>(
                            false, _e2eEncryptDecrypt,
                            [userIds, threads, weakSelf, audioArrived](uint32_t frameSsrc) -> int64_t {
                                // FrameTransformer calls this once per received frame.
                                audioArrived->store(true);
                                if (!userIds->isKnown(frameSsrc)) {
                                    // Once this m-line exists the SSRC's packets demux here and
                                    // nowhere else (OnUnDemuxableRtpPacket no longer fires for
                                    // them), so this is the only place left that can ask for the
                                    // sender's identity again. handleDiscoveredAudioSsrc de-dupes
                                    // on the in-flight request; a description response that
                                    // omitted the SSRC would otherwise leave this participant
                                    // permanently undecryptable. Decoder thread, per frame, but
                                    // only while the sender is unknown.
                                    threads->getMediaThread()->PostTask([weakSelf, frameSsrc]() {
                                        if (auto strong = weakSelf.lock()) {
                                            strong->handleDiscoveredAudioSsrc(frameSsrc);
                                        }
                                    });
                                }
                                return userIds->userIdForSsrc(frameSsrc);
                            },
                            _payloadTypeMapping, nullptr, nullptr);
                    } else {
                        info.perReceiverTransformer =
                            webrtc::make_ref_counted<GRPerReceiverAudioTransformer>(info.audioArrived);
                    }
                    info.transceiver->receiver()
                        ->SetDepacketizerToDecoderFrameTransformer(info.perReceiverTransformer);
                    RTC_LOG(LS_WARNING) << "GroupRef: Added recvonly transceiver for SSRC " << ssrc
                                        << " perRecvTransformer=" << info.perReceiverTransformer.get()
                                        << " receiver=" << info.transceiver->receiver().get();
                }
            }
        }

        // Create a new offer.
        auto observer = webrtc::make_ref_counted<GRCreateSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](
                std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
                auto strong = weak.lock();
                if (!strong) return;
                strong->_threads->getMediaThread()->PostTask([weak, ownedDesc = std::move(desc)]() mutable {
                    if (auto s = weak.lock()) {
                        s->onRenegotiationOfferCreated(std::move(ownedDesc));
                    }
                });
            },
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](webrtc::RTCError error) {
                RTC_LOG(LS_ERROR) << "GroupRef: Renegotiation CreateOffer failed: " << error.message();
                // Release _isRenegotiating like the SLD/SRD failure paths do,
                // or every later renegotiation is deferred forever and new
                // participants never get a receive transceiver.
                if (auto strong = weak.lock()) {
                    strong->_threads->getMediaThread()->PostTask([weak]() {
                        if (auto s = weak.lock()) { s->onRenegotiationComplete(); }
                    });
                }
            }
        );

        webrtc::PeerConnectionInterface::RTCOfferAnswerOptions opts;
        _peerConnection->CreateOffer(observer.get(), opts);
    }

    // Replace PeerConnection's auto-generated video SSRCs with our pre-allocated
    // simulcast SSRCs (SIM + FID groups). Matches the sendrecv video m-line by
    // direction since transceiver->mid() may be nullopt before SetLocalDescription.
    void mungeVideoSsrcsInOffer(webrtc::SessionDescriptionInterface* offer) {
        if (!_outgoingVideoTransceiver || _outgoingVideoSsrcs.empty()) return;

        auto* cricketDesc = offer->description();
        if (!cricketDesc) return;

        for (auto& content : cricketDesc->contents()) {
            if (!content.media_description() ||
                content.media_description()->type() != webrtc::MediaType::VIDEO ||
                content.media_description()->direction() != webrtc::RtpTransceiverDirection::kSendOnly) {
                continue;
            }

            auto* videoDesc = content.media_description()->as_video();
            if (!videoDesc) break;

            webrtc::StreamParams stream;
            stream.id = _outgoingVideoTransceiver->sender()->id();

            // Copy CNAME from existing audio stream if available.
            auto* localDesc = _peerConnection->local_description();
            if (localDesc) {
                for (const auto& c : localDesc->description()->contents()) {
                    auto* media = c.media_description();
                    if (media && media->type() == webrtc::MediaType::AUDIO && !media->streams().empty()) {
                        stream.cname = media->streams()[0].cname;
                        break;
                    }
                }
            }
            // For the initial offer, local_description doesn't exist yet.
            // Try getting CNAME from the offer's own audio content.
            if (stream.cname.empty()) {
                for (const auto& c : cricketDesc->contents()) {
                    auto* media = c.media_description();
                    if (media && media->type() == webrtc::MediaType::AUDIO && !media->streams().empty()) {
                        stream.cname = media->streams()[0].cname;
                        break;
                    }
                }
            }
            if (stream.cname.empty()) {
                stream.cname = "ref-video";
            }

            std::vector<uint32_t> simSsrcs;
            for (const auto& layer : _outgoingVideoSsrcs) {
                stream.add_ssrc(layer.ssrc);
                stream.add_ssrc(layer.fidSsrc);
                simSsrcs.push_back(layer.ssrc);
                stream.ssrc_groups.push_back(
                    webrtc::SsrcGroup(webrtc::kFidSsrcGroupSemantics, {layer.ssrc, layer.fidSsrc}));
            }
            if (simSsrcs.size() > 1) {
                stream.ssrc_groups.push_back(
                    webrtc::SsrcGroup(webrtc::kSimSsrcGroupSemantics, simSsrcs));
            }
            stream.set_stream_ids({"video"});

            videoDesc->mutable_streams().clear();
            videoDesc->mutable_streams().push_back(stream);

            break;
        }
    }

    // Group calls do not negotiate video payload types per pair: every client
    // sends with the table GroupInstanceCustomImpl::assignPayloadTypes produces
    // (VP8 100, VP9 102, H264 104, each followed by its RTX at +1) and the SFU
    // forwards RTP unchanged. PeerConnection's RECEIVE table, however, comes
    // from our local description (VideoChannel::SetLocalContent_w), whose
    // numbers CreateOffer assigns by walking the platform factory's format
    // list — 96, 98, 100, ... with RTX at +1. On iOS that list is H264, H264,
    // VP8, VP9, H265, so PT 104 was H265: a remote participant's H264 packets
    // were handed to the H265 depacketizer, nothing ever decoded, and the
    // stream sat "active" (RTP timestamps advancing) requesting keyframes
    // forever. Pin the convention on every video m-line of the offer. Entries
    // are copied from the engine's own codec list so the feedback parameters
    // stay what it supports; the synthesized remote answer already speaks this
    // table (buildRemoteAnswer).
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    static bool localOfferListsGroupAv1(const webrtc::MediaContentDescription* localMedia) {
        for (const auto& codec : localMedia->codecs()) {
            if (codec.id == kGroupAv1PayloadType && absl::EqualsIgnoreCase(codec.name, webrtc::kAv1CodecName)) {
                return true;
            }
        }
        return false;
    }
#endif

    void mungeVideoCodecsInOffer(webrtc::SessionDescriptionInterface* offer) {
        auto* cricketDesc = offer->description();
        if (!cricketDesc) return;

        struct Slot {
            const char* name;
            int payloadType;
        };
        static constexpr Slot kSlots[] = {
            {webrtc::kVp8CodecName, 100},
            {webrtc::kVp9CodecName, 102},
            {webrtc::kH264CodecName, 104},
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
            // Received on every recvonly m-line (GroupVideoPayloadTypes); present only where the local
            // description lists AV1, i.e. where the AV1-capable decoder factory put it.
            {webrtc::kAv1CodecName, kGroupAv1PayloadType},
#endif
        };

        for (auto& content : cricketDesc->contents()) {
            auto* media = content.media_description();
            if (!media || media->type() != webrtc::MediaType::VIDEO) continue;
            auto* videoDesc = media->as_video();
            if (!videoDesc) continue;

#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
            if (_av1TopLayer) {
                // An in-app share that may send AV1: no stream IDs on any video m-line, from the first offer on (unused
                // here, and 11 is the descriptor's default ID; an ID can't be re-mapped once negotiated). The
                // descriptor itself goes only into the answer's outgoing m-line (buildRemoteAnswer). Other instances
                // keep PeerConnection's extensions: viewers do not register the descriptor (registering it made the
                // harness's quality switches stall, cause not found).
                videoDesc->set_rtp_header_extensions(groupReferenceVideoHeaderExtensions(videoDesc->rtp_header_extensions(), 0));
            }
#endif

            const std::vector<webrtc::Codec> original = videoDesc->codecs();
            std::vector<webrtc::Codec> pinned;

            for (const auto& slot : kSlots) {
                const webrtc::Codec* chosen = nullptr;
                for (const auto& codec : original) {
                    if (!absl::EqualsIgnoreCase(codec.name, slot.name)) continue;

                    bool preferred = true;
                    if (absl::EqualsIgnoreCase(codec.name, webrtc::kH264CodecName)) {
                        // The constrained-baseline, packetization-mode 1 entry:
                        // what the answer advertises and every platform decodes.
                        std::string profile;
                        std::string mode;
                        codec.GetParam(webrtc::kH264FmtpProfileLevelId, &profile);
                        codec.GetParam(webrtc::kH264FmtpPacketizationMode, &mode);
                        preferred = absl::StartsWithIgnoreCase(profile, "42e0") && mode == "1";
                    } else if (absl::EqualsIgnoreCase(codec.name, webrtc::kVp9CodecName)) {
                        std::string profile;
                        preferred = !codec.GetParam("profile-id", &profile) || profile == "0";
                    }

                    if (!chosen || preferred) {
                        chosen = &codec;
                    }
                    if (preferred) break;
                }
                if (!chosen) continue;

                webrtc::Codec codec = *chosen;
                codec.id = slot.payloadType;
                pinned.push_back(codec);
                pinned.push_back(webrtc::CreateVideoRtxCodec(slot.payloadType + 1, slot.payloadType));
            }

            if (pinned.empty()) continue;
            videoDesc->set_codecs(pinned);
        }
    }

    void onRenegotiationOfferCreated(std::unique_ptr<webrtc::SessionDescriptionInterface> offer) {
        mungeVideoSsrcsInOffer(offer.get());
        mungeVideoCodecsInOffer(offer.get());

        auto* rawOffer = offer.release();
        auto observer = webrtc::make_ref_counted<GRSetSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](webrtc::RTCError error) {
                if (!error.ok()) {
                    RTC_LOG(LS_ERROR) << "GroupRef: Renegotiation SetLocalDescription failed: " << error.message();
                    if (auto strong2 = weak.lock()) {
                        strong2->_threads->getMediaThread()->PostTask([weak]() {
                            if (auto s = weak.lock()) { s->onRenegotiationComplete(); }
                        });
                    }
                    return;
                }
                if (auto strong = weak.lock()) {
                    strong->_threads->getMediaThread()->PostTask([weak]() {
                        if (auto s = weak.lock()) {
                            s->onRenegotiationLocalDescSet();
                        }
                    });
                }
            }
        );
        _peerConnection->SetLocalDescription(observer.get(), rawOffer);
    }

    void onRenegotiationLocalDescSet() {
        // Now build a matching remote answer with the updated m-lines.
        // Need to update mids to match what PeerConnection generated in the offer.
        auto localDesc = _peerConnection->local_description();
        if (!localDesc) {
            RTC_LOG(LS_ERROR) << "GroupRef: local_description is null after renegotiation SetLocalDescription";
            onRenegotiationComplete();
            return;
        }

        // Update _remoteSsrcs mids to match the actual mids from the local offer transceivers.
        for (auto& [ssrc, info] : _remoteSsrcs) {
            if (info.transceiver) {
                info.mid = info.transceiver->mid().value_or(info.mid);
            }
        }

        // Update video endpoint mids from transceivers.
        for (auto& [endpointId, ep] : _remoteVideoEndpoints) {
            if (ep.transceiver) {
                ep.mid = ep.transceiver->mid().value_or(ep.mid);
            }
        }

        auto remoteAnswer = buildRemoteAnswer();
        if (!remoteAnswer) {
            RTC_LOG(LS_ERROR) << "GroupRef: Failed to build renegotiation answer";
            // Same release as above: a stuck _isRenegotiating is a silent stall
            // (the mirror image of the 18/19 offer/answer loop).
            onRenegotiationComplete();
            return;
        }

        auto observer = webrtc::make_ref_counted<GRSetSDPObserver>(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())](webrtc::RTCError error) {
                if (!error.ok()) {
                    RTC_LOG(LS_ERROR) << "GroupRef: Renegotiation SetRemoteDescription failed: " << error.message();
                    if (auto strong2 = weak.lock()) {
                        strong2->_threads->getMediaThread()->PostTask([weak]() {
                            if (auto s = weak.lock()) { s->onRenegotiationComplete(); }
                        });
                    }
                    return;
                }
                auto strong = weak.lock();
                if (!strong) return;
                strong->_threads->getMediaThread()->PostTask([weak]() {
                    if (auto s = weak.lock()) {
                        s->onRenegotiationComplete();
                    }
                });
            }
        );
        _peerConnection->SetRemoteDescription(observer.get(), remoteAnswer.release());
    }

    void onRenegotiationComplete() {
        RTC_LOG(LS_WARNING) << "GroupRef: renegotiation complete (audioSsrcs=" << _remoteSsrcs.size()
                            << " videoEndpoints=" << _remoteVideoEndpoints.size()
                            << " pending=" << _pendingRenegotiation << ")";
        wirePendingVideoSinks();
        wireRemoteAudioLevelSinks();
        applyScreencastEncodingIfNeeded();

        _isRenegotiating = false;
        if (_pendingRenegotiation) {
            _pendingRenegotiation = false;
            renegotiate();
        }
    }

    void wirePendingVideoSinks() {
        // After renegotiation, attach every not-yet-attached sink proxy to its
        // endpoint's receiver track. OnTrack doesn't fire for locally-created
        // recvonly transceivers, so this runs explicitly after
        // SetRemoteDescription completes.
        for (auto& [endpointId, entry] : _videoSinkProxies) {
            attachVideoSinkProxy(endpointId, entry);
        }
    }

    // Registers the endpoint's proxy on its receiver track, once. A proxy is
    // registered by raw pointer, so it must stay alive (it is owned by
    // _videoSinkProxies) until detachVideoSinkProxy removes it again.
    void attachVideoSinkProxy(const std::string& endpointId, VideoSinkProxyEntry& entry) {
        if (!entry.proxy || entry.attachedTrack) return;
        if (!_ownVideoEndpointId.empty() && endpointId == _ownVideoEndpointId) return;

        auto epIt = _remoteVideoEndpoints.find(endpointId);
        if (epIt == _remoteVideoEndpoints.end() || !epIt->second.transceiver) return;

        auto receiver = epIt->second.transceiver->receiver();
        if (!receiver || !receiver->track()) return;
        if (receiver->track()->kind() != webrtc::MediaStreamTrackInterface::kVideoKind) return;

        webrtc::scoped_refptr<webrtc::VideoTrackInterface> videoTrack(
            static_cast<webrtc::VideoTrackInterface*>(receiver->track().get()));
        videoTrack->AddOrUpdateSink(entry.proxy.get(), webrtc::VideoSinkWants());
        entry.attachedTrack = videoTrack;
        RTC_LOG(LS_INFO) << "GroupRef: Attached video sink proxy for endpoint " << endpointId;
    }

    void detachVideoSinkProxy(const std::string& endpointId) {
        auto it = _videoSinkProxies.find(endpointId);
        if (it == _videoSinkProxies.end()) return;
        auto& entry = it->second;
        if (entry.attachedTrack && entry.proxy) {
            entry.attachedTrack->RemoveSink(entry.proxy.get());
        }
        entry.attachedTrack = nullptr;
        // Keep the proxy while the app still holds sinks for this endpoint: a
        // re-requested endpoint gets a new transceiver and re-attaches to it.
        if (!entry.proxy || !entry.proxy->hasLiveSinks()) {
            _videoSinkProxies.erase(it);
        }
    }

    void detachAllVideoSinkProxies() {
        for (auto& [endpointId, entry] : _videoSinkProxies) {
            if (entry.attachedTrack && entry.proxy) {
                entry.attachedTrack->RemoveSink(entry.proxy.get());
            }
            entry.attachedTrack = nullptr;
        }
    }

    void sendReceiverVideoConstraints(const std::vector<VideoChannelDescription>& channels) {
        if (!_dataChannel || !_isDataChannelOpen) return;

        // The same message GroupInstanceCustomImpl::maybeUpdateRemoteVideoConstraints
        // sends, which is the one the production SFU is known to honour: the
        // heights are the SFU's simulcast layer scale (180/360/720, the
        // thresholds a CustomImpl sender enables its layers at), minHeight
        // comes from minQuality, maxHeight from maxQuality, and a Full
        // endpoint goes on stage. This engine used to send min = max =
        // 90/180/360 from maxQuality alone, so a thumbnail tile asked for a
        // height below the lowest layer; on real calls such endpoints
        // received no RTP at all (device log 2026-09-22).
        const auto heightForQuality = [](VideoChannelDescription::Quality quality) {
            switch (quality) {
                case VideoChannelDescription::Quality::Thumbnail: return 180;
                case VideoChannelDescription::Quality::Medium: return 360;
                case VideoChannelDescription::Quality::Full: return 720;
            }
            return 180;
        };

        json11::Json::array onStageEndpoints;
        json11::Json::object constraints;
        for (const auto& ch : channels) {
            if (ch.maxQuality == VideoChannelDescription::Quality::Full) {
                onStageEndpoints.push_back(ch.endpointId);
            }
            constraints[ch.endpointId] = json11::Json::object{
                {"minHeight", heightForQuality(ch.minQuality)},
                {"maxHeight", heightForQuality(ch.maxQuality)}
            };
        }

        json11::Json msg = json11::Json::object{
            {"colibriClass", "ReceiverVideoConstraints"},
            {"defaultConstraints", json11::Json::object{{"maxHeight", 0}}},
            {"onStageEndpoints", onStageEndpoints},
            {"constraints", constraints}
        };

        std::string msgStr = msg.dump();
        webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(msgStr.data()), msgStr.size())), false);
        _dataChannel->Send(buffer);
        // The whole message, not a count: when an endpoint receives no video,
        // the log must show exactly what the SFU was asked for.
        RTC_LOG(LS_INFO) << "GroupRef: Sent ReceiverVideoConstraints " << msgStr;
    }

    void onIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState state) {
        bool connected = (state == webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionConnected ||
                         state == webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionCompleted);

        if (connected != _isConnected) {
            _isConnected = connected;
            if (connected) {
                startAudioLevelPolling();
            }
            if (_networkStateUpdated) {
                GroupNetworkState netState;
                netState.isConnected = connected;
                netState.connectionMode = GroupConnectionMode::GroupConnectionModeRtc;
                _networkStateUpdated(netState);
            }
            updateRtcConnectivity();
        }
    }

    // CustomImpl's transport runs only in rtc; this PeerConnection outlives the modes, so its state counts only there.
    void updateRtcConnectivity() {
        const auto connected = _isConnected && (_connectionMode == GroupConnectionMode::GroupConnectionModeRtc);
        if (_isRtcConnected == connected) {
            return;
        }
        _isRtcConnected = connected;
        RTC_LOG(LS_INFO) << "GroupRef: rtc connectivity " << connected;
        if (_rtcConnectivityUpdated) {
            _rtcConnectivityUpdated(connected);
        }
    }

    void onTrackAdded(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
        auto mid = transceiver->mid().value_or("?");
        auto kind = transceiver->receiver()->track() ? transceiver->receiver()->track()->kind() : "unknown";
        RTC_LOG(LS_INFO) << "GroupRef: Remote track added (mid=" << mid << ", kind=" << kind << ")";

        if (kind != webrtc::MediaStreamTrackInterface::kVideoKind) return;

        // Find which endpoint this transceiver belongs to and attach its proxy.
        for (const auto& [endpointId, ep] : _remoteVideoEndpoints) {
            if (ep.transceiver && ep.transceiver->mid().has_value() &&
                *ep.transceiver->mid() == mid) {
                auto proxyIt = _videoSinkProxies.find(endpointId);
                if (proxyIt != _videoSinkProxies.end()) {
                    attachVideoSinkProxy(endpointId, proxyIt->second);
                }
                break;
            }
        }
    }

    void logAudioStatsFromReport(webrtc::scoped_refptr<const webrtc::RTCStatsReport> report) {
        for (const auto& stats : *report) {
            if (stats.type() != std::string("inbound-rtp")) continue;
            const auto& inbound = stats.cast_to<webrtc::RTCInboundRtpStreamStats>();
            if (!inbound.kind.has_value() || *inbound.kind != "audio") continue;
            RTC_LOG(LS_WARNING)
                << "GroupRef stats:"
                << " ssrc=" << inbound.ssrc.value_or(0)
                << " packets=" << inbound.packets_received.value_or(0)
                << " bytes=" << inbound.bytes_received.value_or(0)
                << " audioLevel=" << inbound.audio_level.value_or(0.0)
                << " totalSamples=" << inbound.total_samples_received.value_or(0)
                << " concealedSamples=" << inbound.concealed_samples.value_or(0)
                << " jitterBufferEmittedCount=" << inbound.jitter_buffer_emitted_count.value_or(0);
        }
    }

    void startStatsLogging() {
        if (_isLoggingStats) return;
        _isLoggingStats = true;
        scheduleStatsLog();
    }

    void scheduleStatsLog() {
        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
        _threads->getMediaThread()->PostDelayedTask(
            [weak]() {
                auto strong = weak.lock();
                if (!strong) return;
                strong->pollStatsForLogging();
                if (strong->_isLoggingStats) {
                    strong->scheduleStatsLog();
                }
            },
            webrtc::TimeDelta::Millis(kStatsLogIntervalMs));
    }

    void pollStatsForLogging() {
        if (!_peerConnection) return;
        const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
        auto observer = webrtc::make_ref_counted<GRStatsObserver>(
            [weak](webrtc::scoped_refptr<const webrtc::RTCStatsReport> report) {
                if (auto strong = weak.lock()) {
                    strong->logAudioStatsFromReport(std::move(report));
                }
            });
        _peerConnection->GetStats(observer.get());
    }

    void startAudioLevelPolling() {
        if (_isPollingAudioLevels) return;
        _isPollingAudioLevels = true;
        scheduleAudioLevelPoll();
    }

    void scheduleAudioLevelPoll() {
        _threads->getMediaThread()->PostDelayedTask(
            [weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this())]() {
                if (auto strong = weak.lock()) {
                    strong->pollAudioLevels();
                    if (strong->_isPollingAudioLevels) {
                        strong->scheduleAudioLevelPoll();
                    }
                }
            },
            webrtc::TimeDelta::Millis(100));
    }

    void pollAudioLevels() {
        if (!_audioLevelsUpdated || !_peerConnection) return;

        const GroupLevelValue myLevel = _myAudioLevel ? _myAudioLevel->get() : GroupLevelValue();
        const bool isSpeaking = myLevel.voice && !_isMuted;

        GroupLevelsUpdate update;

        // ssrc 0 is the local participant, matching CustomImpl's levels report.
        GroupLevelUpdate selfEntry;
        selfEntry.ssrc = 0;
        selfEntry.value.level = _isMuted ? 0.0f : myLevel.level;
        selfEntry.value.voice = isSpeaking;
        update.updates.push_back(selfEntry);

        if (_myAudioLevelAndSpeech) {
            // Linear level -> -dBov, 0 = full scale, 127 = minimum. Identical to
            // CustomImpl's conversion so the two engines stamp the same numbers.
            uint8_t compressedAudioLevel = 127;
            if (myLevel.level > 0.0f) {
                float dBov = 20.0f * log10(myLevel.level);
                compressedAudioLevel = static_cast<uint8_t>(std::clamp(static_cast<int>(-dBov), 0, 127));
            }
            _myAudioLevelAndSpeech->set(compressedAudioLevel, isSpeaking);
        }

        // Each per-receiver sink is fed every mixed frame, silence included, so
        // report an SSRC only when its audio arrived since the previous poll, as
        // CustomImpl does; each sink is drained every poll.
        constexpr float kVoiceThreshold = 0.02f;
        for (auto& [ssrc, info] : _remoteSsrcs) {
            if (!info.levelSink) continue;
            float level = info.levelSink->consumeLevel();
            if (!info.audioArrived->exchange(false)) continue;
            GroupLevelUpdate entry;
            entry.ssrc = ssrc;
            entry.value.level = level;
            entry.value.voice = level >= kVoiceThreshold;
            update.updates.push_back(entry);
        }

        if (!update.updates.empty()) {
            _audioLevelsUpdated(update);
        }
    }

    // Single entry point for adding a remote audio SSRC. Runs on the
    // media thread (posted to from the worker-thread frame transformer
    // callback).
    void handleDiscoveredAudioSsrc(uint32_t ssrc) {
        if (ssrc == 0) return;
        if (ssrc == _outgoingSsrc) return;

        const bool isNew = _remoteSsrcs.count(ssrc) == 0;
        if (isNew) {
            std::string mid = std::to_string(_nextMid++);
            RemoteSsrcInfo info;
            info.mid = mid;
            _remoteSsrcs.emplace(ssrc, std::move(info));
            RTC_LOG(LS_INFO) << "GroupRef: queued discovered audio SSRC " << ssrc
                             << " (mid=" << mid << ")";
        }

        // Ask again while the sender is unknown, de-duped on the in-flight
        // request exactly as CustomImpl's maybeRequestUnknownSsrc does. Two
        // callers re-ask: OnUnDemuxableRtpPacket while the SSRC has no m-line
        // yet, and the per-receiver FrameTransformer's userIdForSsrc lookup once
        // it has one. Transceiver creation below stays one-shot.
        const bool needsUserId = _e2eEncryptDecrypt && !_userIds->isKnown(ssrc);
        if ((isNew || needsUserId) &&
            _requestMediaChannelDescriptions &&
            _pendingDescriptionRequests.insert(ssrc).second) {
            const auto weak = std::weak_ptr<GroupInstanceReferenceInternal>(shared_from_this());
            auto threads = _threads;
            _requestMediaChannelDescriptions({ssrc},
                [weak, threads, ssrc](std::vector<MediaChannelDescription> &&descriptions) {
                    threads->getMediaThread()->PostTask([weak, ssrc, descriptions]() mutable {
                        if (auto strong = weak.lock()) {
                            strong->_pendingDescriptionRequests.erase(ssrc);
                            strong->processMediaChannelDescriptions(std::move(descriptions));
                        }
                    });
                });
        }

        if (isNew) {
            scheduleDiscoveryRenegotiation();
        }
    }

    // Records the sender of each described SSRC. Decryption resolves the key
    // through this; an SSRC the response omits stays unknown, its frames are
    // dropped, and the discovery tap re-asks.
    void processMediaChannelDescriptions(std::vector<MediaChannelDescription> descriptions) {
        for (const auto &description : descriptions) {
            if (description.audioSsrc == 0) {
                continue;
            }
            _userIds->setUserId(description.audioSsrc, description.userId);
            RTC_LOG(LS_INFO) << "GroupRef: ssrc " << description.audioSsrc
                             << " belongs to user " << description.userId;
        }
    }

    // Attach a GRAudioLevelSink to every remote audio receiver track that
    // doesn't already have one. Called after each successful renegotiation
    // (recvonly audio transceivers are added there). OnTrack does not fire
    // for locally-added recvonly transceivers, so we wire here instead.
    void wireRemoteAudioLevelSinks() {
        for (auto& [ssrc, info] : _remoteSsrcs) {
            if (info.levelSink) continue;
            if (!info.transceiver) continue;

            auto receiver = info.transceiver->receiver();
            if (!receiver) continue;
            auto track = receiver->track();
            if (!track || track->kind() != webrtc::MediaStreamTrackInterface::kAudioKind) continue;

            auto* audioTrack = static_cast<webrtc::AudioTrackInterface*>(track.get());
            info.levelSink = std::make_unique<GRAudioLevelSink>(ssrc, _onAudioFrame);
            info.levelSink->attachTo(audioTrack);
            RTC_LOG(LS_INFO) << "GroupRef: wired audio level sink for SSRC " << ssrc;
            applyVolume(ssrc);
        }
    }

private:
    std::map<uint32_t, double> _ssrcVolumes;

    struct RemoteSsrcInfo {
        std::string mid;
        webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver;
        std::unique_ptr<GRAudioLevelSink> levelSink;
        webrtc::scoped_refptr<webrtc::FrameTransformerInterface> perReceiverTransformer;
        std::shared_ptr<std::atomic<bool>> audioArrived = std::make_shared<std::atomic<bool>>(false);
    };

    // Remote video endpoints.
    struct RemoteVideoEndpoint {
        std::string mid;
        webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver;
        std::vector<MediaSsrcGroup> ssrcGroups;
    };

    struct VideoSinkProxyEntry {
        std::shared_ptr<GRVideoSinkProxy> proxy;
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> attachedTrack;
    };

    std::shared_ptr<Threads> _threads;

    // Callbacks from descriptor.
    std::function<void(GroupNetworkState)> _networkStateUpdated;
    std::function<void(bool)> _rtcConnectivityUpdated;
    std::function<void(GroupLevelsUpdate const &)> _audioLevelsUpdated;
    std::function<webrtc::scoped_refptr<webrtc::AudioDeviceModule>(webrtc::TaskQueueFactory*)> _createAudioDeviceModule;
    std::function<webrtc::scoped_refptr<WrappedAudioDeviceModule>(webrtc::TaskQueueFactory*)> _createWrappedAudioDeviceModule;
    std::function<void(bool)> _onMutedSpeechActivityDetected;
    std::function<std::shared_ptr<RequestMediaChannelDescriptionTask>(std::vector<uint32_t> const &, std::function<void(std::vector<MediaChannelDescription> &&)>)> _requestMediaChannelDescriptions;
    int _outgoingAudioBitrateKbit = 32;
    // See GroupInstanceDescriptor::dredFixedPacketLossPercent, dredReceiveEnabled, opusDnnWeights (GroupOpusDred.h).
    int _dredFixedPacketLossPercent = 0;
    bool _dredReceiveEnabled = false;
    GroupOpusDnnWeights _opusDnnWeights;
#ifdef WEBRTC_IOS
    bool _disableAudioInput = false;
    bool _enableSystemMute = false;
#endif

    // Video configuration from descriptor.
    VideoContentType _videoContentType = VideoContentType::None;
    // See GroupInstanceDescriptor::iosInAppScreencast. On this engine also a main connection
    // (Generic) whose camera video is the screen (the app's debug "screen share as camera").
    bool _iosInAppScreencast = false;
    // See GroupInstanceDescriptor::allowAv1ScreencastSending, av1ScreencastLayers, av1TestEncoderFails.
    bool _allowAv1ScreencastSending = false;
    GroupAv1ScreencastLayers _av1ScreencastLayers = GroupAv1ScreencastLayers::Every;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    [[maybe_unused]] bool _av1TestEncoderFails = false;
#endif
    // From the join response: the SFU's video payload types (whether it lists AV1) and, for an AV1 share, the
    // Dependency Descriptor's header extension ID (groupDependencyDescriptorExtensionId; 0: none, also without AV1).
    std::vector<GroupJoinPayloadVideoPayloadType> _serverVideoPayloadTypes;
    uint32_t _dependencyDescriptorId = 0;
#if defined(TGCALLS_ENABLE_AV1) && TGCALLS_ENABLE_AV1
    // Whether the screen share sends AV1 (decideAv1Sending; false again after the AV1 encoder failed).
    bool _av1InUse = false;
    // The outgoing sender's encodings name their codecs (Top, setGroupAv1TopLayerCodecs).
    bool _av1TopLayerCodecsSet = false;
    // The AV1 screen-share encoder factory's switch: set only for an in-app share with the Debug switch on.
    std::shared_ptr<Av1TopLayerSwitch> _av1TopLayer;
#endif
    bool _isScreencastEncodingCheckScheduled = false;
    bool _isScreencastEncodingCheckStopped = false;
    // A screencast's app audio (addExternalAudioSamples) and its recorder.
    std::vector<float> _externalAudioSamples;
    webrtc::Mutex _externalAudioSamplesMutex;
    std::shared_ptr<ExternalAudioRecorder> _externalAudioRecorder;
    std::vector<VideoCodecName> _videoCodecPreferences;
    std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> _getVideoSource;
    std::function<void(std::string const &)> _dataChannelMessageReceived;
    int _minOutgoingVideoBitrateKbit = 100;

    // Video SSRCs (pre-allocated at construction, used in join payload and later SDP munging).
    struct SimulcastLayer {
        uint32_t ssrc;
        uint32_t fidSsrc;
    };
    std::vector<SimulcastLayer> _outgoingVideoSsrcs;

    // Outgoing video.
    webrtc::scoped_refptr<webrtc::VideoTrackInterface> _outgoingVideoTrack;
    webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> _outgoingVideoTransceiver;
    // The app's camera, when it came in as a VideoCaptureInterface (the
    // platform wrappers' path); _getVideoSource is derived from it. Also the
    // preview source for the app's own-endpoint sinks.
    std::shared_ptr<VideoCaptureInterface> _videoCapture;
    // Its output is ours to clear only after updateOwnPreviewOutput() set it.
    bool _ownPreviewOutputSet = false;
    // Our own video endpoint, from the join response. Empty until then.
    std::string _ownVideoEndpointId;

    // Join flow.
    std::function<void(GroupJoinPayload const &)> _joinCompletion;
    GroupJoinTransportDescription _remoteTransport;
    std::string _localUfrag;
    std::string _localPwd;

    // PeerConnection.
    webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> _peerConnectionFactory;
    std::unique_ptr<GRPeerConnectionObserver> _peerConnectionObserver;
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> _peerConnection;
    webrtc::scoped_refptr<WrappedAudioDeviceModule> _audioDeviceModule;

    std::unique_ptr<webrtc::NetworkMonitorFactory> _networkMonitorFactory;
    std::unique_ptr<webrtc::BasicPacketSocketFactory> _socketFactory;
    std::unique_ptr<webrtc::BasicNetworkManager> _networkManager;

    // Audio.
    webrtc::scoped_refptr<webrtc::AudioTrackInterface> _outgoingAudioTrack;
    webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> _outgoingAudioTransceiver;

    // Data channel.
    webrtc::scoped_refptr<webrtc::DataChannelInterface> _dataChannel;
    std::unique_ptr<GRDataChannelObserver> _dataChannelObserver;
    bool _isDataChannelOpen = false;

    // Remote SSRCs.
    std::map<uint32_t, RemoteSsrcInfo> _remoteSsrcs;
    std::shared_ptr<GRUserIdRegistry> _userIds;
    std::set<uint32_t> _pendingDescriptionRequests;
    std::shared_ptr<GRMyAudioLevelHolder> _myAudioLevel;
    std::shared_ptr<NoiseSuppressionConfiguration> _noiseSuppressionConfiguration;
    bool _isMuted = true;
    GroupEncryptDecryptFunction _e2eEncryptDecrypt;
    std::function<void(uint32_t, const AudioFrame &)> _onAudioFrame;
    std::function<void(int16_t *, size_t, size_t, uint32_t)> _onPlayoutFrame;
    std::function<void(const int16_t *, size_t, size_t, uint32_t)> _onCaptureFrame;
    // A conference sends its camera as one layer, as CustomImpl does.
    bool _isConference = false;
    std::map<int32_t, FrameTransformerPayloadType> _payloadTypeMapping;
    std::shared_ptr<AudioLevelAndSpeechHolder> _myAudioLevelAndSpeech;
    int _nextMid = 10; // Start after reserved mids (0=audio, 1-9=reserved).
    uint32_t _outgoingSsrc = 0;

    // Remote video endpoints.
    std::map<std::string, RemoteVideoEndpoint> _remoteVideoEndpoints; // keyed by endpointId

    // The FULL set of incoming video the app last asked for. Applied once the
    // join handshake completes, re-sent to the SFU when the data channel opens.
    std::vector<VideoChannelDescription> _requestedVideoChannels;
    bool _hasPendingRequestedVideoChannels = false;

    // Set once the join response (remote answer) has been applied.
    bool _isJoined = false;

    // Incoming video sinks: endpointId -> the engine-owned proxy registered on
    // the endpoint's receiver track (see GRVideoSinkProxy). `attachedTrack`
    // is the track it is currently registered on, null until the endpoint's
    // transceiver has a track.
    std::map<std::string, VideoSinkProxyEntry> _videoSinkProxies;

    // Audio level polling.
    bool _isPollingAudioLevels = false;

    // Periodic stats logging.
    static constexpr int kStatsLogIntervalMs = 5000;
    bool _isLoggingStats = false;

    // Renegotiation serialization.
    bool _isRenegotiating = false;
    bool _pendingRenegotiation = false;

    // Discovery-renegotiation debounce.
    bool _discoveryRenegotiationScheduled = false;

    // Shared with the ICE transport's packet observer, which outlives nothing in
    // particular: the lambda holds its own reference.
    std::shared_ptr<AudioSsrcTap> _audioSsrcTap;

    // State.
    bool _isConnected = false;
    // The app's mode (setConnectionMode) and whether rtc is ready in it (rtcConnectivityUpdated); like _isConnected,
    // only on the media thread.
    GroupConnectionMode _connectionMode = GroupConnectionMode::GroupConnectionModeNone;
    bool _isRtcConnected = false;
};

// ---------------------------------------------------------------------------
// GroupInstanceReferenceImpl (public wrapper)
// ---------------------------------------------------------------------------

GroupInstanceReferenceImpl::GroupInstanceReferenceImpl(GroupInstanceDescriptor &&descriptor) {
    // Mirrors GroupInstanceCustomImpl. Creating the sink is not enough: without
    // AddLogToStream every reference-engine call wrote an EMPTY log file, so no
    // call using this engine could be diagnosed from a log at all (the
    // destructor's RemoveLogToStream was removing a stream that was never added).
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

    _internal.reset(new ThreadLocalObject<GroupInstanceReferenceInternal>(_threads->getMediaThread(), [descriptor = std::move(descriptor), threads = _threads]() mutable {
        return std::make_shared<GroupInstanceReferenceInternal>(std::move(descriptor), threads);
    }));
    _internal->perform([](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->start();
    });
}

GroupInstanceReferenceImpl::~GroupInstanceReferenceImpl() {
    if (_logSink) {
        webrtc::LogMessage::RemoveLogToStream(_logSink.get());
    }
    _internal.reset();
    _threads->getMediaThread()->BlockingCall([] {});
}

void GroupInstanceReferenceImpl::stop(std::function<void()> completion) {
    _internal->perform([completion = std::move(completion)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->stop(std::move(completion));
    });
}

void GroupInstanceReferenceImpl::setConnectionMode(GroupConnectionMode mode) {
    _internal->perform([mode](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setConnectionMode(mode);
    });
}

void GroupInstanceReferenceImpl::ensurePlayoutRunning() {
    _internal->perform([](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->ensurePlayoutRunning();
    });
}

void GroupInstanceReferenceImpl::emitJoinPayload(std::function<void(GroupJoinPayload const &)> completion) {
    _internal->perform([completion = std::move(completion)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->emitJoinPayload(std::move(completion));
    });
}

void GroupInstanceReferenceImpl::setJoinResponsePayload(std::string const &payload) {
    auto payloadCopy = payload;
    _internal->perform([payloadCopy = std::move(payloadCopy)](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setJoinResponsePayload(payloadCopy);
    });
}

void GroupInstanceReferenceImpl::removeSsrcs(std::vector<uint32_t> ssrcs) {
    _internal->perform([ssrcs = std::move(ssrcs)](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->removeSsrcs(ssrcs);
    });
}

void GroupInstanceReferenceImpl::removeIncomingVideoSource(uint32_t ssrc) {}

void GroupInstanceReferenceImpl::setIsMuted(bool isMuted) {
    _internal->perform([isMuted](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setIsMuted(isMuted);
    });
}

void GroupInstanceReferenceImpl::setIsNoiseSuppressionEnabled(bool isNoiseSuppressionEnabled) {
    _internal->perform([isNoiseSuppressionEnabled](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setIsNoiseSuppressionEnabled(isNoiseSuppressionEnabled);
    });
}
void GroupInstanceReferenceImpl::setVideoCapture(std::shared_ptr<VideoCaptureInterface> videoCapture) {
    _internal->perform([videoCapture = std::move(videoCapture)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->setVideoCapture(std::move(videoCapture));
    });
}
void GroupInstanceReferenceImpl::setVideoSource(std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource) {
    _internal->perform([getVideoSource = std::move(getVideoSource)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->setVideoSource(std::move(getVideoSource));
    });
}
void GroupInstanceReferenceImpl::setAudioOutputDevice(std::string id) {
    _internal->perform([id = std::move(id)](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setAudioOutputDevice(id);
    });
}
void GroupInstanceReferenceImpl::setAudioInputDevice(std::string id) {
    _internal->perform([id = std::move(id)](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setAudioInputDevice(id);
    });
}
void GroupInstanceReferenceImpl::addExternalAudioSamples(std::vector<uint8_t> &&samples) {
    // A screencast's app audio (the in-app share's screen audio), recorded by its FakeAudioDeviceModule.
    _internal->perform([samples = std::move(samples)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->addExternalAudioSamples(std::move(samples));
    });
}
void GroupInstanceReferenceImpl::addOutgoingVideoOutput(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>>) {
    // Preview sink — not needed for test validation.
}
void GroupInstanceReferenceImpl::addIncomingVideoOutput(std::string const &endpointId, std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) {
    _internal->perform([endpointId, sink](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->addIncomingVideoOutput(endpointId, sink);
    });
}

void GroupInstanceReferenceImpl::setVolume(uint32_t ssrc, double volume) {
    _internal->perform([ssrc, volume](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->setVolume(ssrc, volume);
    });
}

void GroupInstanceReferenceImpl::setRequestedVideoChannels(std::vector<VideoChannelDescription>&& channels) {
    _internal->perform([channels = std::move(channels)](GroupInstanceReferenceInternal *unwrapped) mutable {
        unwrapped->setRequestedVideoChannels(std::move(channels));
    });
}

void GroupInstanceReferenceImpl::getStats(std::function<void(GroupInstanceStats)> completion) {
    _internal->perform([completion = std::move(completion)](GroupInstanceReferenceInternal *unwrapped) {
        unwrapped->getStats(std::move(completion));
    });
}

void GroupInstanceReferenceImpl::internal_addCustomNetworkEvent(bool) {}

} // namespace tgcalls
