#ifndef TGCALLS_GROUP_INSTANCE_IMPL_H
#define TGCALLS_GROUP_INSTANCE_IMPL_H

#include <cstdint>
#include <functional>
#include <vector>
#include <string>
#include <memory>
#include <map>
#include <optional>

#include "../Instance.h"

#include "../StaticThreads.h"
#include "GroupJoinPayload.h"
#include "GroupAv1Decision.h"

namespace webrtc {
class AudioDeviceModule;
class TaskQueueFactory;
class VideoTrackSourceInterface;
}

namespace webrtc {
template <class T>
class scoped_refptr;
}

namespace tgcalls {

class LogSinkImpl;
class GroupInstanceManager;
class WrappedAudioDeviceModule;
struct AudioFrame;

struct GroupConfig {
    bool need_log{true};
    FilePath logPath;
};

struct GroupLevelValue {
    float level = 0.;
    bool voice = false;
    bool isMuted = false;
};

struct GroupLevelUpdate {
    uint32_t ssrc = 0;
    GroupLevelValue value;
};

struct GroupLevelsUpdate {
    std::vector<GroupLevelUpdate> updates;
};

struct GroupActivityUpdate {
    uint32_t ssrc = 0;
};

struct GroupActivitiesUpdate {
    std::vector<GroupActivityUpdate> updates;
};


enum class GroupConnectionMode {
    GroupConnectionModeNone,
    GroupConnectionModeRtc
};

struct GroupNetworkState {
    bool isConnected = false;
    GroupConnectionMode connectionMode = GroupConnectionMode::GroupConnectionModeRtc;
};

enum class VideoContentType {
    None,
    Screencast,
    Generic
};

enum class VideoCodecName {
    VP8,
    VP9,
    H264
};

// How incoming video frames are scheduled for display (group/SteadyVideoJitterTiming.h). WebRtc: WebRTC's own timing
// model. Measure: WebRTC's model, with the steady model's report on every incoming video in the log every 5 s. Steady:
// the steady model, which keeps a video's render schedule still while its delays stay inside a 300 ms minimum playout
// delay. GroupInstanceReferenceImpl only, and only in builds that define TGCALLS_ENABLE_STEADY_VIDEO_TIMING; it applies
// to every incoming video of the call, cameras included.
enum class GroupVideoJitterTiming {
    WebRtc,
    Measure,
    Steady
};

class RequestMediaChannelDescriptionTask {
public:
    virtual ~RequestMediaChannelDescriptionTask() = default;

    virtual void cancel() = 0;
};

struct MediaChannelDescription {
    enum class Type {
        Audio,
        Video
    };

    Type type = Type::Audio;
    uint32_t audioSsrc = 0;
    int64_t userId = 0;
    std::string videoInformation;
};

struct MediaSsrcGroup {
    std::string semantics;
    std::vector<uint32_t> ssrcs;
};

struct VideoChannelDescription {
    enum class Quality {
        Thumbnail,
        Medium,
        Full
    };
    uint32_t audioSsrc = 0;
    int64_t userId = 0;
    std::string endpointId;
    std::vector<MediaSsrcGroup> ssrcGroups;
    Quality minQuality = Quality::Thumbnail;
    Quality maxQuality = Quality::Thumbnail;
    // The least time this channel's frames wait between arriving and being shown (WebRTC's minimum playout delay: the
    // jitter buffer's target never drops below it). 0: WebRTC's own delay. The iOS app's debug smooth screen share
    // asks 300 for a screen share's channel.
    int32_t minPlayoutDelayMs = 0;
};

struct GroupInstanceStats {
    struct IncomingVideoStats {
        int receivingQuality = 0;
        int availableQuality = 0;
    };

    std::vector<std::pair<std::string, IncomingVideoStats>> incomingVideoStats;
};

struct GroupInstanceDescriptor {
    std::shared_ptr<Threads> threads;
    GroupConfig config;
    std::string statsLogPath;
    std::function<void(GroupNetworkState)> networkStateUpdated;
    std::function<void(int)> signalBarsUpdated;
    std::function<void(GroupLevelsUpdate const &)> audioLevelsUpdated;
    std::function<void(uint32_t, const AudioFrame &)> onAudioFrame;
    std::function<void(GroupActivitiesUpdate const &)> ssrcActivityUpdated;
    std::string initialInputDeviceId;
    std::string initialOutputDeviceId;
    bool useDummyChannel{true};
    bool disableIncomingChannels{false};
    std::function<webrtc::scoped_refptr<webrtc::AudioDeviceModule>(webrtc::TaskQueueFactory*)> createAudioDeviceModule;
    std::function<webrtc::scoped_refptr<WrappedAudioDeviceModule>(webrtc::TaskQueueFactory*)> createWrappedAudioDeviceModule;
    std::shared_ptr<VideoCaptureInterface> videoCapture; // deprecated
    std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource;
    int outgoingAudioBitrateKbit{32};
    // Opus DRED (GroupOpusDred.h): > 0 sends 1 s of DRED in every audio packet, libopus told this loss figure
    // (percent) whatever the network reports, at a fixed 40 kbit/s (outgoingAudioBitrateKbit then unused), without
    // in-band FEC; 0 sends none.
    int dredFixedPacketLossPercent{0};
    // Opus DRED: rebuild lost audio from incoming DRED and conceal the rest with Opus's concealment.
    bool dredReceiveEnabled{false};
    // Opus DRED: libopus's neural weights (GroupOpusDred.h, the blob //third-party/opus:opus_dnn_weights), which libopus
    // is built without. None, or a malformed blob: no DRED, sending or receiving, whatever the two settings above say.
    std::shared_ptr<const std::vector<uint8_t>> opusDnnWeights;
    bool disableOutgoingAudioProcessing{false};
    bool disableAudioInput{false};
    bool ios_enableSystemMute{false};
    VideoContentType videoContentType{VideoContentType::None};
    // A screencast captured in-app on iOS (ScreenCaptureKit): hardware H264 at level 5.2, up to 60 fps,
    // 2 Mbit/s. Otherwise (the ReplayKit broadcast, other platforms) a screencast encodes as before.
    // GroupInstanceReferenceImpl also honours it on a Generic (main) connection, whose camera video is
    // then the screen capture (the iOS app's debug "screen share as camera"); CustomImpl ignores it there.
    bool iosInAppScreencast{false};
    // Debug Settings "Group calls: AV1 screen sharing": the in-app screen share may send AV1 when the SFU lists AV1
    // (GroupAv1Decision has every condition). Both engines; not the reference engine's main connection that sends the
    // screen as its camera video.
    bool allowAv1ScreencastSending{false};
    // How it sends AV1: on both of two layers, as WebRTC's AV1 simulcast with L1T3 on each (Every, the default), on the
    // top layer beside an H264 one (Top), or as one AV1 layer (Single).
    GroupAv1ScreencastLayers av1ScreencastLayers{GroupAv1ScreencastLayers::Every};
    // The iOS app's debug smooth screen share: how incoming video is scheduled (GroupVideoJitterTiming).
    GroupVideoJitterTiming videoJitterTiming{GroupVideoJitterTiming::WebRtc};
    // The CLI's --av1-test-encoder-fails: that AV1 encoder fails to initialise. Read only in builds with
    // TGCALLS_ALLOW_TEST_KNOBS.
    bool av1TestEncoderFails{false};
    bool initialEnableNoiseSuppression{false};
    std::vector<VideoCodecName> videoCodecPreferences;
    std::function<std::shared_ptr<RequestMediaChannelDescriptionTask>(std::vector<uint32_t> const &, std::function<void(std::vector<MediaChannelDescription> &&)>)> requestMediaChannelDescriptions;
    int minOutgoingVideoBitrateKbit{100};
    std::function<void(std::string const &)> dataChannelMessageReceived;
    std::function<void(bool)> onMutedSpeechActivityDetected;
    std::function<std::vector<uint8_t>(std::vector<uint8_t> const &, int64_t, bool, int32_t)> e2eEncryptDecrypt;
    bool isConference{false};
    std::function<void(int16_t *, size_t, size_t, uint32_t)> onPlayoutFrame;
    std::function<void(const int16_t *, size_t, size_t, uint32_t)> onCaptureFrame;
};

template <typename T>
class ThreadLocalObject;

class GroupInstanceInterface {
protected:
    GroupInstanceInterface() = default;

public:
    virtual ~GroupInstanceInterface() = default;

    virtual void stop(std::function<void()> completion) = 0;

    virtual void setConnectionMode(GroupConnectionMode connectionMode) = 0;

    virtual void emitJoinPayload(std::function<void(GroupJoinPayload const &)> completion) = 0;
    virtual void setJoinResponsePayload(std::string const &payload) = 0;
    virtual void removeSsrcs(std::vector<uint32_t> ssrcs) = 0;
    virtual void removeIncomingVideoSource(uint32_t ssrc) = 0;

    virtual void setIsMuted(bool isMuted) = 0;
    virtual void setIsNoiseSuppressionEnabled(bool isNoiseSuppressionEnabled) = 0;
    virtual void setVideoCapture(std::shared_ptr<VideoCaptureInterface> videoCapture) = 0;
    virtual void setVideoSource(std::function<webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>()> getVideoSource) = 0;
    virtual void setAudioOutputDevice(std::string id) = 0;
    virtual void setAudioInputDevice(std::string id) = 0;
    virtual void addExternalAudioSamples(std::vector<uint8_t> &&samples) = 0;

    virtual void addOutgoingVideoOutput(std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) = 0;
    virtual void addIncomingVideoOutput(std::string const &endpointId, std::weak_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> sink) = 0;

    virtual void setVolume(uint32_t ssrc, double volume) = 0;
    virtual void setRequestedVideoChannels(std::vector<VideoChannelDescription> &&requestedVideoChannels) = 0;

    virtual void getStats(std::function<void(GroupInstanceStats)> completion) = 0;
    virtual void internal_addCustomNetworkEvent(bool isRemoteConnected) = 0;

    struct AudioDevice {
      enum class Type {Input, Output};
      std::string name;
      std::string guid;
    };
    static std::vector<GroupInstanceInterface::AudioDevice> getAudioDevices(AudioDevice::Type type);
};

} // namespace tgcalls

#endif
