// Host test for GroupReferenceFieldTrials, the reference group engine's field trials.
// - It answers its own keys and nothing from the process-wide trial string: the custom group engine (a ReplayKit
//   share's, started during a reference call) and the 1:1 engines rewrite that string, which would change a running
//   reference call's trials, and its trials at start would depend on which calls ran before.
// - An in-app screen capture's connection also answers iosScreencastFieldTrial's keys: its probing configuration, and
//   its video pacing as WebRTC's PacingConfig reads it, and its congestion window as RateControlSettings reads it.
// - A copy (an Environment may copy its field trials) answers the same.

#include "group/GroupReferenceFieldTrials.h"

#include "api/environment/deprecated_global_field_trials.h"
#include "api/units/time_delta.h"
#include "rtc_base/experiments/rate_control_settings.h"
#include "video/video_send_stream_impl.h"

#include <cstdio>
#include <memory>
#include <string>

namespace {

int g_failures = 0;

#define CHECK_TRUE(cond)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

// What the custom group engine's start() sets.
const char kCustomEngineTrials[] =
    "WebRTC-Audio-Allocation/min:32kbps,max:32kbps/"
    "WebRTC-BweLossExperiment/Enabled/";

void TestTheProcessWideTrialsDoNotReachTheEngine() {
    webrtc::DeprecatedGlobalFieldTrials::Set("");
    tgcalls::GroupReferenceFieldTrials trials(false);
    webrtc::DeprecatedGlobalFieldTrials::Set(kCustomEngineTrials);

    CHECK_TRUE(trials.Lookup("WebRTC-Audio-Allocation").empty());
    CHECK_TRUE(trials.Lookup("WebRTC-BweLossExperiment").empty());
    CHECK_TRUE(trials.CreateCopy()->Lookup("WebRTC-Audio-Allocation").empty());

    webrtc::DeprecatedGlobalFieldTrials::Set("");
}

void TestItsOwnKeysAreOn() {
    tgcalls::GroupReferenceFieldTrials trials(false);
    CHECK_TRUE(trials.Lookup("WebRTC-Video-DiscardPacketsWithUnknownSsrc") == "Enabled");
    CHECK_TRUE(trials.Lookup("WebRTC-MixedCodecSimulcast") == "Enabled");
    CHECK_TRUE(trials.CreateCopy()->Lookup("WebRTC-MixedCodecSimulcast") == "Enabled");
    CHECK_TRUE(trials.Lookup("WebRTC-Bwe-ProbingConfiguration").empty());
}

void TestAnInAppScreenCaptureAnswersItsProbingKey() {
    tgcalls::GroupReferenceFieldTrials trials(true);
    CHECK_TRUE(trials.Lookup("WebRTC-Bwe-ProbingConfiguration") == "skip_if_est_larger_than_fraction_of_max:0.9");
    CHECK_TRUE(trials.CreateCopy()->Lookup("WebRTC-Bwe-ProbingConfiguration") == "skip_if_est_larger_than_fraction_of_max:0.9");
    CHECK_TRUE(trials.Lookup("WebRTC-Video-DiscardPacketsWithUnknownSsrc") == "Enabled");
}

// An in-app screen capture paces its video at 2.5 times the target and empties its pacer queue within 150 ms. M159's
// strict pacing (1.1 times, a 2 s queue) let a VideoToolbox overshoot at a scroll's start wait 75-455 ms in the
// sender's queue on the Duo. The share is sent as kRealtimeVideo, so WebRTC's screenshare ALR settings (1.0 times,
// 2875 ms) do not replace these; VideoSendStreamImpl reads them through PacingConfig.
void TestAnInAppScreenCapturePacesItsVideo() {
    tgcalls::GroupReferenceFieldTrials share(true);
    CHECK_TRUE(share.Lookup("WebRTC-Video-Pacing") == "factor:2.5,max_delay:150ms");
    CHECK_TRUE(share.CreateCopy()->Lookup("WebRTC-Video-Pacing") == "factor:2.5,max_delay:150ms");
    CHECK_TRUE(share.Lookup("WebRTC-StrictPacingAndProbing").empty());

    webrtc::internal::PacingConfig config(share);
    CHECK_TRUE(config.pacing_factor.Get() == 2.5);
    CHECK_TRUE(config.max_pacing_delay.Get() == webrtc::TimeDelta::Millis(150));

    tgcalls::GroupReferenceFieldTrials camera(false);
    CHECK_TRUE(camera.Lookup("WebRTC-Video-Pacing").empty());
    webrtc::internal::PacingConfig cameraConfig(camera);
    CHECK_TRUE(cameraConfig.pacing_factor.Get() == 1.1);
    CHECK_TRUE(cameraConfig.max_pacing_delay.Get() == webrtc::TimeDelta::Seconds(2));
}

// An in-app screen capture lowers its rate when its congestion window fills instead of dropping frames. M159's
// default (DropFrame:true) made the encoder drop up to every second frame while the window was over-full: 19 and 28
// frames per share on the Duo (2026-12-14, DroppedFrames.CongestionWindow), each a gap the viewer sees. With
// DropFrame:false goog_cc pushes its target down instead (CongestionWindowPushbackController), the same window
// (350 ms over the RTT) and floor (30 kbit/s); RateControlSettings is what goog_cc reads.
void TestAnInAppScreenCaptureLowersItsRateInsteadOfDroppingFrames() {
    tgcalls::GroupReferenceFieldTrials share(true);
    CHECK_TRUE(share.Lookup("WebRTC-CongestionWindow") == "QueueSize:350,MinBitrate:30000,DropFrame:false");
    CHECK_TRUE(share.CreateCopy()->Lookup("WebRTC-CongestionWindow") == "QueueSize:350,MinBitrate:30000,DropFrame:false");

    webrtc::RateControlSettings settings(share);
    CHECK_TRUE(settings.UseCongestionWindow());
    CHECK_TRUE(settings.UseCongestionWindowPushback());
    CHECK_TRUE(!settings.UseCongestionWindowDropFrameOnly());
    CHECK_TRUE(settings.GetCongestionWindowAdditionalTimeMs() == 350);
    CHECK_TRUE(settings.CongestionWindowMinPushbackTargetBitrateBps() == 30000);

    tgcalls::GroupReferenceFieldTrials camera(false);
    CHECK_TRUE(camera.Lookup("WebRTC-CongestionWindow").empty());
    webrtc::RateControlSettings cameraSettings(camera);
    CHECK_TRUE(cameraSettings.UseCongestionWindowDropFrameOnly());
    CHECK_TRUE(cameraSettings.UseCongestionWindowPushback());
}

// Opus DRED (docs/superpowers/specs/2026-11-26-opus-dred-group-calls-design.md): receiving turns DRED recovery and
// Opus's concealment on, sending pins the audio allocation at 40 kbit/s; neither answers anything otherwise.
void TestOpusDredKeys() {
    tgcalls::GroupReferenceFieldTrials both(false, true, true);
    CHECK_TRUE(both.Lookup("WebRTC-Audio-OpusDred") == "Enabled");
    CHECK_TRUE(both.Lookup("WebRTC-Audio-OpusGeneratePlc") == "Enabled");
    CHECK_TRUE(both.Lookup("WebRTC-Audio-Allocation") == "min:40kbps,max:40kbps");
    CHECK_TRUE(both.CreateCopy()->Lookup("WebRTC-Audio-Allocation") == "min:40kbps,max:40kbps");
    CHECK_TRUE(both.CreateCopy()->Lookup("WebRTC-Audio-OpusDred") == "Enabled");
    CHECK_TRUE(both.Lookup("WebRTC-MixedCodecSimulcast") == "Enabled");

    tgcalls::GroupReferenceFieldTrials neither(false, false, false);
    CHECK_TRUE(neither.Lookup("WebRTC-Audio-OpusDred").empty());
    CHECK_TRUE(neither.Lookup("WebRTC-Audio-OpusGeneratePlc").empty());
    CHECK_TRUE(neither.Lookup("WebRTC-Audio-Allocation").empty());
}

}  // namespace

int main() {
    TestTheProcessWideTrialsDoNotReachTheEngine();
    TestItsOwnKeysAreOn();
    TestAnInAppScreenCaptureAnswersItsProbingKey();
    TestAnInAppScreenCapturePacesItsVideo();
    TestAnInAppScreenCaptureLowersItsRateInsteadOfDroppingFrames();
    TestOpusDredKeys();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
