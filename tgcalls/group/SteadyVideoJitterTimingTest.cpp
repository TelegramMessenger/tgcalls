// The render schedule a receive stream gets from its jitter timing model, replayed the way WebRTC's
// VideoStreamBufferController asks for it: a frame's render time is taken when it becomes the next one to decode
// (on arrival, or when the frame before it is released), from the model as it stands then, plus the minimum
// playout delay. The replay drops frames where WebRTC does: a late frame with a newer one already complete is
// fast-forwarded (FrameDecodeTiming), a frame whose render time is over 500 ms past is too old, and one scheduled
// before the last accepted frame is out of order (VideoRenderFrames).

#include "group/SteadyVideoJitterTiming.h"

#include "api/environment/environment.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/timing/video_jitter_timing_interface.h"
#include "system_wrappers/include/clock.h"
#include "video/timing/default_video_jitter_timing.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK_TRUE(cond)                                                                   \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "%s:%d: CHECK_TRUE(%s) failed\n", __FILE__, __LINE__, #cond); \
            failures++;                                                                    \
        }                                                                                  \
    } while (0)

namespace {

constexpr double kFrameMs = 1000.0 / 60.0;
constexpr int64_t kMinPlayoutDelayMs = 300;
constexpr double kReleaseLeadMs = 13.0; // render delay 10 ms + decode 3 ms
constexpr double kFastForwardMs = 5.0;  // FrameDecodeTiming's kMaxAllowedFrameDelay
constexpr double kTooOldMs = 500.0;     // VideoRenderFrames' kOldRenderTimestampMS

struct Frame {
    uint32_t rtp = 0;
    double mediaMs = 0.0;
    double arrivalMs = 0.0;
    bool retransmitted = false;
};

struct Schedule {
    std::vector<double> renderMs;    // per frame, NAN for a dropped frame
    int outOfOrder = 0;              // dropped by the render queue: scheduled before the last accepted frame
    int fastForwarded = 0;           // dropped by the frame buffer: late with a newer frame complete
    int tooOld = 0;                  // dropped by the render queue: render time over 500 ms past
    int late = 0;                    // decoded after its release time (shown late)
    double worstLateMs = 0.0;
    double offsetSpreadMs = 0.0;     // max - min of (render - media) after the first second
    double maxStepMs = 0.0;          // the largest jump of (render - media) between consecutive frames
    bool strictlyIncreasing = true;  // over the frames the render queue accepted

    int dropped() const {
        return outOfOrder + fastForwarded + tooOld;
    }
};

uint32_t nextRandom(uint32_t &state) {
    state = state * 1664525u + 1013904223u;
    return state >> 8;
}

// Frames at `mediaMs` whose arrival is `1000 + clock(media) + 40 ms + jitter(0..6 ms) + extra(media)`, kept in
// arrival order (a frame that would arrive before its predecessor arrives with it).
std::vector<Frame> makeFramesAt(std::vector<double> const &mediaMs, uint32_t rtpStart, std::function<double(double)> extraDelayMs, std::function<double(double)> clock = [](double mediaMs) { return mediaMs; }) {
    std::vector<Frame> frames;
    uint32_t random = 12345;
    double previousArrival = 0.0;
    for (double media : mediaMs) {
        Frame frame;
        frame.mediaMs = media;
        frame.rtp = rtpStart + uint32_t(int64_t(std::llround(media * 90.0)));
        double jitter = double(nextRandom(random) % 6000) / 1000.0;
        frame.arrivalMs = std::max(previousArrival, 1000.0 + clock(media) + 40.0 + jitter + extraDelayMs(media));
        previousArrival = frame.arrivalMs;
        frames.push_back(frame);
    }
    return frames;
}

std::vector<double> every(double intervalMs, double fromMs, double toMs) {
    std::vector<double> result;
    for (double media = fromMs; media < toMs - 0.001; media += intervalMs) {
        result.push_back(media);
    }
    return result;
}

std::vector<Frame> makeFrames(int count, uint32_t rtpStart, std::function<double(double)> extraDelayMs) {
    return makeFramesAt(every(kFrameMs, 0.0, count * kFrameMs), rtpStart, extraDelayMs);
}

std::function<double(double)> cleanPath() {
    return [](double) { return 0.0; };
}

// Stalls of `stallMs` every `everyMs`: frames due inside a stall arrive together at its end, 0.2 ms apart.
std::function<double(double)> stalls(double everyMs, std::vector<double> stallMs) {
    return [everyMs, stallMs](double mediaMs) {
        int index = int(mediaMs / everyMs);
        double start = index * everyMs + everyMs / 2.0;
        double length = stallMs[index % stallMs.size()];
        if (mediaMs >= start && mediaMs < start + length) {
            return (start + length - mediaMs) + (mediaMs - start) / kFrameMs * 0.2;
        }
        return 0.0;
    };
}

// A sender's queue that builds to `peakMs` over `buildMs`, drains in `drainMs`, every `everyMs`.
std::function<double(double)> queueRamps(double everyMs, double buildMs, double drainMs, double peakMs) {
    return [=](double mediaMs) {
        double phase = std::fmod(mediaMs, everyMs);
        if (phase < buildMs) {
            return phase / buildMs * peakMs;
        } else if (phase < buildMs + drainMs) {
            return peakMs * (1.0 - (phase - buildMs) / drainMs);
        }
        return 0.0;
    };
}

// `stepMs` more delay from `fromMs` for `holdMs`, every `everyMs`.
std::function<double(double)> heldSteps(double everyMs, double fromMs, double holdMs, double stepMs) {
    return [=](double mediaMs) {
        double phase = std::fmod(mediaMs, everyMs);
        return phase >= fromMs && phase < fromMs + holdMs ? stepMs : 0.0;
    };
}

Schedule replay(webrtc::VideoJitterTimingInterface &model, std::vector<Frame> const &frames) {
    Schedule schedule;
    size_t fed = 0;
    double previousRelease = 0.0;
    double lastAcceptedRender = -1e18;
    double previousOffset = 0.0;
    bool havePreviousOffset = false;
    double minOffset = 1e18;
    double maxOffset = -1e18;
    for (size_t i = 0; i < frames.size(); i++) {
        double askedAt = std::max(frames[i].arrivalMs, previousRelease);
        while (fed < frames.size() && frames[fed].arrivalMs <= askedAt) {
            webrtc::VideoJitterTimingInterface::FrameInfo info;
            info.rtp_timestamp = frames[fed].rtp;
            info.time = webrtc::Timestamp::Micros(int64_t(std::llround(frames[fed].arrivalMs * 1000.0)));
            info.last_spatial_layer = true;
            info.was_retransmitted = frames[fed].retransmitted;
            model.OnCompleteFrame(info);
            fed++;
        }
        auto local = model.LocalTime(frames[i].rtp);
        double render = local ? double(local->us()) / 1000.0 + double(kMinPlayoutDelayMs) : askedAt;
        double maxWait = render - askedAt - kReleaseLeadMs;
        bool newerComplete = fed > i + 1;
        if (maxWait <= -kFastForwardMs && newerComplete) {
            schedule.fastForwarded++;
            schedule.renderMs.push_back(NAN);
            previousRelease = askedAt;
            continue;
        }
        if (maxWait <= -kFastForwardMs) {
            schedule.late++;
            schedule.worstLateMs = std::max(schedule.worstLateMs, -maxWait);
        }
        double release = askedAt + std::max(0.0, maxWait);
        previousRelease = release;
        if (render + kTooOldMs < release) {
            schedule.tooOld++;
            schedule.renderMs.push_back(NAN);
            continue;
        }
        if (render < lastAcceptedRender) {
            schedule.outOfOrder++;
            schedule.renderMs.push_back(NAN);
            continue;
        }
        if (render <= lastAcceptedRender) {
            schedule.strictlyIncreasing = false;
        }
        lastAcceptedRender = render;
        schedule.renderMs.push_back(render);
        double offset = render - frames[i].mediaMs;
        if (frames[i].mediaMs >= 1000.0) {
            minOffset = std::min(minOffset, offset);
            maxOffset = std::max(maxOffset, offset);
            if (havePreviousOffset) {
                schedule.maxStepMs = std::max(schedule.maxStepMs, std::fabs(offset - previousOffset));
            }
            previousOffset = offset;
            havePreviousOffset = true;
        }
    }
    schedule.offsetSpreadMs = maxOffset - minOffset;
    return schedule;
}

void print(std::string const &name, Schedule const &schedule) {
    std::printf("%s: dropped %d (out of order %d, fast-forwarded %d, too old %d), late %d (worst %.1f ms), render offset spread %.1f ms, largest step %.1f ms\n", name.c_str(), schedule.dropped(), schedule.outOfOrder, schedule.fastForwarded, schedule.tooOld, schedule.late, schedule.worstLateMs, schedule.offsetSpreadMs, schedule.maxStepMs);
}

struct Harness {
    webrtc::SimulatedClock clock{webrtc::Timestamp::Seconds(1)};
    webrtc::Environment env;

    explicit Harness(std::string const &fieldTrials = "") : env(fieldTrials.empty() ? webrtc::CreateEnvironment(&clock) : webrtc::CreateEnvironment(&clock, std::make_unique<webrtc::FieldTrials>(fieldTrials))) {
    }
};

Schedule runDefault(std::vector<Frame> const &frames, std::string const &fieldTrials = "") {
    Harness harness(fieldTrials);
    webrtc::DefaultVideoJitterTiming model(harness.env);
    return replay(model, frames);
}

tgcalls::SteadyVideoJitterTiming::Config steadyConfig() {
    tgcalls::SteadyVideoJitterTiming::Config config;
    config.steady = true;
    config.minPlayoutDelayMs = kMinPlayoutDelayMs;
    return config;
}

Schedule runSteady(std::vector<Frame> const &frames, tgcalls::SteadyVideoJitterTiming::Config config = steadyConfig()) {
    Harness harness;
    tgcalls::SteadyVideoJitterTiming model(harness.env, config);
    return replay(model, frames);
}

Schedule runSteadyAndPrint(std::string const &name, std::vector<Frame> const &frames) {
    Schedule schedule = runSteady(frames);
    print("steady, " + name, schedule);
    return schedule;
}

// WebRTC's own model on the same paths, printed for comparison, and with the extrapolator's field trials loosened:
// the control that a trial alone does not fix it.
void ReportDefaultModel() {
    struct Case {
        char const *name;
        std::function<double(double)> extra;
    };
    std::vector<Case> cases = {
        { "clean path", cleanPath() },
        { "stalls 80/150/220 ms every 2 s", stalls(2000.0, {80.0, 150.0, 220.0}) },
        { "150 ms queue ramps every 3 s", queueRamps(3000.0, 500.0, 200.0, 150.0) },
        { "stalls 400/600/800 ms every 5 s", stalls(5000.0, {400.0, 600.0, 800.0}) },
        { "600 ms queue over 3 s, drained in 0.5 s, every 8 s", queueRamps(8000.0, 3000.0, 500.0, 600.0) },
        { "250 ms queue over 1 s, drained in 0.2 s, every 4 s", queueRamps(4000.0, 1000.0, 200.0, 250.0) },
        { "400 ms step held 4 s, every 10 s", heldSteps(10000.0, 2000.0, 4000.0, 400.0) },
    };
    std::vector<std::string> trials = {
        "",
        "WebRTC-TimestampExtrapolatorConfig/outlier_rejection_max_consecutive:1000,outlier_rejection_startup_delay:0/",
        "WebRTC-TimestampExtrapolatorConfig/alarm_threshold:900000,acc_max_error:900000/",
    };
    for (auto const &trial : trials) {
        for (auto const &item : cases) {
            auto frames = makeFrames(60 * 40, 1000000, item.extra);
            print(std::string("default") + (trial.empty() ? "" : " [" + trial + "]") + ", " + item.name, runDefault(frames, trial));
        }
    }
}

void TestSteadyOnACleanPath() {
    auto schedule = runSteadyAndPrint("clean path", makeFrames(60 * 60, 1000000, cleanPath()));
    CHECK_TRUE(schedule.dropped() == 0);
    CHECK_TRUE(schedule.late == 0);
    CHECK_TRUE(schedule.offsetSpreadMs <= 10.0);
    CHECK_TRUE(schedule.strictlyIncreasing);
}

// Delay excursions that stay inside the buffer move nothing: every frame plays at its own time, 300 ms after the
// fastest path.
void TestSteadyRidesExcursionsInsideTheBuffer() {
    std::vector<std::pair<char const *, std::function<double(double)>>> cases = {
        { "stalls 80/150/220 ms every 2 s", stalls(2000.0, {80.0, 150.0, 220.0}) },
        { "150 ms queue ramps every 3 s", queueRamps(3000.0, 500.0, 200.0, 150.0) },
        { "250 ms queue over 1 s, drained in 0.2 s, every 4 s", queueRamps(4000.0, 1000.0, 200.0, 250.0) },
    };
    for (auto const &item : cases) {
        auto schedule = runSteadyAndPrint(item.first, makeFrames(60 * 40, 1000000, item.second));
        CHECK_TRUE(schedule.dropped() == 0);
        CHECK_TRUE(schedule.late == 0);
        CHECK_TRUE(schedule.offsetSpreadMs <= 10.0);
        CHECK_TRUE(schedule.strictlyIncreasing);
    }
}

// Delays beyond the buffer that one move of up to 250 ms covers: the mapping moves up at the first frame that would be
// late (that frame plays as it arrives), never down faster than the media advances, so nothing is dropped and nothing
// plays late.
void TestSteadyRidesDelaysBeyondTheBuffer() {
    std::vector<std::pair<char const *, std::function<double(double)>>> cases = {
        { "stalls 400/500 ms every 5 s", stalls(5000.0, {400.0, 500.0}) },
        { "500 ms queue over 3 s, drained in 0.5 s, every 8 s", queueRamps(8000.0, 3000.0, 500.0, 500.0) },
        { "400 ms step held 4 s, every 10 s", heldSteps(10000.0, 2000.0, 4000.0, 400.0) },
    };
    for (auto const &item : cases) {
        auto schedule = runSteadyAndPrint(item.first, makeFrames(60 * 40, 1000000, item.second));
        CHECK_TRUE(schedule.dropped() == 0);
        CHECK_TRUE(schedule.late == 0);
        CHECK_TRUE(schedule.strictlyIncreasing);
    }
}

double maxLatencyMs(std::vector<Frame> const &frames, Schedule const &schedule) {
    double result = 0.0;
    for (size_t i = 0; i < frames.size(); i++) {
        if (!std::isnan(schedule.renderMs[i])) {
            result = std::max(result, schedule.renderMs[i] - frames[i].arrivalMs);
        }
    }
    return result;
}

int heldBackFrames(std::vector<Frame> const &frames, std::function<double(double)> const &extra) {
    int count = 0;
    for (auto const &frame : frames) {
        if (extra(frame.mediaMs) > 0.0) {
            count++;
        }
    }
    return count;
}

// Longer delays are not played out: the mapping moves up by at most 250 ms a second and to at most 250 ms above the
// fastest path of the last 3 s, so after a stall the playout stays within 300 + 250 ms of the arrivals. What a long
// stall held back is skipped (WebRTC drops it as fast-forwarded or too old) and only that. A queue that builds for 3 s
// raises the fastest path of the last 3 s with it (by 100 ms when 600 ms build over 3 s), so the mapping follows it
// that much further and no frame plays late; the latency then peaks when the queue drains.
void TestSteadyBoundsTheLatency() {
    struct Case {
        char const *name;
        std::function<double(double)> extra;
        bool skips;
        double latencyBoundMs;
    };
    std::vector<Case> cases = {
        { "stalls 600/800 ms every 5 s", stalls(5000.0, {600.0, 800.0}), true, double(kMinPlayoutDelayMs) + 250.0 + 10.0 },
        { "stalls 2000 ms every 8 s", stalls(8000.0, {2000.0}), true, double(kMinPlayoutDelayMs) + 250.0 + 10.0 },
        { "600 ms queue over 3 s, drained in 0.5 s, every 8 s", queueRamps(8000.0, 3000.0, 500.0, 600.0), false, double(kMinPlayoutDelayMs) + 250.0 + 100.0 + 10.0 },
    };
    for (auto const &item : cases) {
        auto frames = makeFrames(60 * 40, 1000000, item.extra);
        auto schedule = runSteadyAndPrint(item.name, frames);
        CHECK_TRUE(schedule.outOfOrder == 0);
        CHECK_TRUE(schedule.strictlyIncreasing);
        CHECK_TRUE(schedule.dropped() <= heldBackFrames(frames, item.extra));
        CHECK_TRUE(!item.skips || schedule.dropped() > 0);
        double latency = maxLatencyMs(frames, schedule);
        std::printf("  largest render - arrival %.1f ms\n", latency);
        CHECK_TRUE(latency <= item.latencyBoundMs);
    }
}

// A path that becomes 400 ms slower for good: no frame dropped or late, and the playout settles 300 ms after the new
// fastest path within seconds.
void TestSteadySettlesAfterAPermanentStep() {
    auto frames = makeFrames(60 * 40, 1000000, [](double mediaMs) { return mediaMs >= 5000.0 ? 400.0 : 0.0; });
    auto schedule = runSteadyAndPrint("permanent 400 ms step at 5 s", frames);
    CHECK_TRUE(schedule.dropped() == 0);
    CHECK_TRUE(schedule.late == 0);
    CHECK_TRUE(schedule.strictlyIncreasing);
    double minOffset = 1e18;
    double maxOffset = -1e18;
    for (size_t i = 0; i < frames.size(); i++) {
        if (frames[i].mediaMs >= 20000.0 && !std::isnan(schedule.renderMs[i])) {
            double latency = schedule.renderMs[i] - frames[i].arrivalMs;
            minOffset = std::min(minOffset, latency);
            maxOffset = std::max(maxOffset, latency);
        }
    }
    std::printf("  after 20 s: render - arrival %.1f..%.1f ms\n", minOffset, maxOffset);
    CHECK_TRUE(minOffset >= 280.0);
    CHECK_TRUE(maxOffset <= 320.0);
}

// A path that becomes faster after an excursion, then a 2 s stall: the mapping comes down while frames are queued and
// arrive in bursts, and the render times still only go forward.
void TestSteadyStrictlyIncreasingAcrossAStallAfterAnExcursion() {
    std::function<double(double)> extra = [](double mediaMs) {
        if (mediaMs < 4000.0) {
            return 250.0;
        }
        if (mediaMs >= 6000.0 && mediaMs < 8000.0) {
            return (8000.0 - mediaMs) + (mediaMs - 6000.0) / kFrameMs * 0.2;
        }
        return 0.0;
    };
    auto frames = makeFrames(60 * 30, 1000000, extra);
    auto schedule = runSteadyAndPrint("faster path after 4 s, then a 2 s stall", frames);
    CHECK_TRUE(schedule.outOfOrder == 0);
    CHECK_TRUE(schedule.strictlyIncreasing);
    int stalled = 0;
    for (auto const &frame : frames) {
        if (frame.mediaMs >= 6000.0 && frame.mediaMs < 8000.0) {
            stalled++;
        }
    }
    CHECK_TRUE(schedule.dropped() <= stalled);
    double latency = maxLatencyMs(frames, schedule);
    std::printf("  largest render - arrival %.1f ms\n", latency);
    CHECK_TRUE(latency <= double(kMinPlayoutDelayMs) + 250.0 + 10.0);
}

void TestSteadyUnwrapsRtp() {
    auto frames = makeFrames(60 * 20, 0xFFFFFFFFu - 90 * 500, cleanPath());
    auto schedule = runSteadyAndPrint("RTP wrapping after 0.5 s", frames);
    CHECK_TRUE(schedule.dropped() == 0);
    CHECK_TRUE(schedule.late == 0);
    CHECK_TRUE(schedule.offsetSpreadMs <= 10.0);
}

// A still screen sends an image every 0.5 s, then the screen moves at 60 fps.
void TestSteadyStillThenMotion() {
    std::vector<double> media = every(500.0, 0.0, 5000.0);
    for (double value : every(kFrameMs, 5000.0, 20000.0)) {
        media.push_back(value);
    }
    auto schedule = runSteadyAndPrint("still screen for 5 s, then motion", makeFramesAt(media, 1000000, cleanPath()));
    CHECK_TRUE(schedule.dropped() == 0);
    CHECK_TRUE(schedule.late == 0);
    CHECK_TRUE(schedule.offsetSpreadMs <= 10.0);
}

void TestSteadyFollowsClockDrift() {
    for (double ppm : {-300.0, 300.0}) {
        auto frames = makeFramesAt(every(kFrameMs, 0.0, 5.0 * 60.0 * 1000.0), 1000000, cleanPath(), [ppm](double mediaMs) { return mediaMs * (1.0 + ppm * 1e-6); });
        auto schedule = runSteadyAndPrint(ppm < 0.0 ? "receiver clock 300 ppm slow over 5 min" : "receiver clock 300 ppm fast over 5 min", frames);
        CHECK_TRUE(schedule.dropped() == 0);
        CHECK_TRUE(schedule.late == 0);
        CHECK_TRUE(schedule.strictlyIncreasing);
    }
}

// The sender's RTP clock jumps (a new capture session) while the frames keep arriving: the mapping starts again from
// the frame, so it neither waits for the jump nor drops what follows.
void TestSteadyReanchorsOnAnRtpJump() {
    for (int64_t jumpMs : {60000, -60000}) {
        auto frames = makeFrames(60 * 20, 10000000, cleanPath());
        for (auto &frame : frames) {
            if (frame.mediaMs >= 10000.0) {
                frame.rtp += uint32_t(int32_t(jumpMs * 90));
            }
        }
        auto schedule = runSteadyAndPrint(jumpMs > 0 ? "RTP jumping 60 s forward at 10 s" : "RTP jumping 60 s back at 10 s", frames);
        CHECK_TRUE(schedule.dropped() == 0);
        bool latencyInRange = true;
        for (size_t i = 0; i < frames.size(); i++) {
            double latency = schedule.renderMs[i] - frames[i].arrivalMs;
            if (std::isnan(latency) || latency < 20.0 || latency > 400.0) {
                latencyInRange = false;
            }
        }
        CHECK_TRUE(latencyInRange);
    }
}

void TestSteadyResetForgetsTheMapping() {
    Harness harness;
    tgcalls::SteadyVideoJitterTiming model(harness.env, steadyConfig());
    auto frames = makeFrames(60 * 3, 1000000, cleanPath());
    for (auto const &frame : frames) {
        webrtc::VideoJitterTimingInterface::FrameInfo info;
        info.rtp_timestamp = frame.rtp;
        info.time = webrtc::Timestamp::Micros(int64_t(frame.arrivalMs * 1000.0));
        info.last_spatial_layer = true;
        model.OnCompleteFrame(info);
    }
    CHECK_TRUE(model.LocalTime(frames.back().rtp).has_value());
    model.Reset();
    CHECK_TRUE(!model.LocalTime(frames.back().rtp).has_value());

    webrtc::VideoJitterTimingInterface::FrameInfo info;
    info.rtp_timestamp = 777777;
    info.time = webrtc::Timestamp::Millis(50000);
    info.last_spatial_layer = true;
    model.OnCompleteFrame(info);
    auto local = model.LocalTime(777777);
    CHECK_TRUE(local.has_value() && std::llabs(local->ms() - 50000) <= 1);
}

void feed(webrtc::VideoJitterTimingInterface &model, Frame const &frame) {
    webrtc::VideoJitterTimingInterface::FrameInfo info;
    info.rtp_timestamp = frame.rtp;
    info.time = webrtc::Timestamp::Micros(int64_t(std::llround(frame.arrivalMs * 1000.0)));
    info.last_spatial_layer = true;
    info.was_retransmitted = frame.retransmitted;
    model.OnCompleteFrame(info);
}

// A retransmitted frame's arrival says nothing about the path: it moves nothing.
void TestSteadyIgnoresRetransmittedFrames() {
    auto frames = makeFrames(60 * 10, 1000000, cleanPath());
    Harness harness;
    tgcalls::SteadyVideoJitterTiming plain(harness.env, steadyConfig());
    tgcalls::SteadyVideoJitterTiming retransmitted(harness.env, steadyConfig());
    Frame late = frames[300];
    late.arrivalMs += 700.0;
    late.retransmitted = true;
    bool lateFed = false;
    for (size_t i = 0; i < frames.size(); i++) {
        feed(plain, frames[i]);
        if (i != 300) {
            if (!lateFed && frames[i].arrivalMs >= late.arrivalMs) {
                feed(retransmitted, late);
                lateFed = true;
            }
            feed(retransmitted, frames[i]);
        }
    }
    CHECK_TRUE(lateFed);
    bool sameAfter = true;
    for (size_t i = 400; i < frames.size(); i++) {
        auto a = plain.LocalTime(frames[i].rtp);
        auto b = retransmitted.LocalTime(frames[i].rtp);
        if (!a || !b || std::llabs(a->us() - b->us()) > 10) {
            sameAfter = false;
        }
    }
    CHECK_TRUE(sameAfter);
}

// Measuring only, the model hands WebRTC its own mapping, frame for frame.
void TestMeasuringModeReturnsWebRtcsMapping() {
    auto frames = makeFrames(60 * 40, 1000000, heldSteps(10000.0, 2000.0, 4000.0, 400.0));
    auto config = steadyConfig();
    config.steady = false;
    auto measuring = runSteady(frames, config);
    auto webrtc = runDefault(frames);
    bool same = measuring.renderMs.size() == webrtc.renderMs.size();
    for (size_t i = 0; same && i < frames.size(); i++) {
        bool bothDropped = std::isnan(measuring.renderMs[i]) && std::isnan(webrtc.renderMs[i]);
        if (!bothDropped && std::fabs(measuring.renderMs[i] - webrtc.renderMs[i]) > 0.001) {
            same = false;
        }
    }
    CHECK_TRUE(same);
}

// Every 5 s of arrivals the model reports what the input looked like: the excess over the fastest path, the frames
// beyond the buffer, and how far each mapping moved.
void TestReports() {
    std::vector<tgcalls::SteadyVideoJitterTiming::Report> reports;
    auto config = steadyConfig();
    config.steady = false;
    config.onReport = [&reports](tgcalls::SteadyVideoJitterTiming::Report const &report) {
        reports.push_back(report);
    };
    // 10 s clean, then 10 s with 400 ms held from 2 s to 6 s of the second half: the second half's two reports hold
    // the step.
    auto frames = makeFrames(60 * 21, 1000000, [](double mediaMs) { return mediaMs >= 12000.0 && mediaMs < 16000.0 ? 400.0 : 0.0; });
    Harness harness;
    tgcalls::SteadyVideoJitterTiming model(harness.env, config);
    replay(model, frames);
    CHECK_TRUE(reports.size() == 4);
    if (reports.size() == 4) {
        for (auto const &report : reports) {
            std::printf("  %s\n", tgcalls::SteadyVideoJitterTiming::formatReport(report).c_str());
        }
        CHECK_TRUE(!reports[0].steady);
        CHECK_TRUE(reports[0].frames >= 295 && reports[0].frames <= 301);
        CHECK_TRUE(reports[0].excessMaxMs <= 10.0);
        CHECK_TRUE(reports[0].framesBeyondBuffer == 0);
        CHECK_TRUE(reports[1].excessMaxMs <= 10.0);
        CHECK_TRUE(reports[2].excessMaxMs >= 390.0);
        CHECK_TRUE(reports[2].framesBeyondBuffer >= 100);
        CHECK_TRUE(reports[2].webrtcMappingSpreadMs >= 300.0);
        CHECK_TRUE(reports[2].jumps >= 1);
    }
    std::string line = tgcalls::SteadyVideoJitterTiming::formatReport(reports.empty() ? tgcalls::SteadyVideoJitterTiming::Report() : reports.back());
    CHECK_TRUE(line.find("excess over the fastest path") != std::string::npos);
}

void TestFactoryCreatesConfiguredModels() {
    Harness harness;
    auto config = steadyConfig();
    config.steady = false;
    tgcalls::SteadyVideoJitterTimingFactory factory(config);
    auto model = factory.Create(harness.env);
    CHECK_TRUE(model != nullptr);
    if (model) {
        auto frames = makeFrames(60 * 40, 1000000, heldSteps(10000.0, 2000.0, 4000.0, 400.0));
        auto fromFactory = replay(*model, frames);
        auto webrtc = runDefault(frames);
        CHECK_TRUE(fromFactory.outOfOrder == webrtc.outOfOrder);
        CHECK_TRUE(std::fabs(fromFactory.offsetSpreadMs - webrtc.offsetSpreadMs) < 0.001);
    }
}

} // namespace

int main() {
    ReportDefaultModel();
    TestSteadyOnACleanPath();
    TestSteadyRidesExcursionsInsideTheBuffer();
    TestSteadyRidesDelaysBeyondTheBuffer();
    TestSteadyBoundsTheLatency();
    TestSteadySettlesAfterAPermanentStep();
    TestSteadyStrictlyIncreasingAcrossAStallAfterAnExcursion();
    TestSteadyUnwrapsRtp();
    TestSteadyStillThenMotion();
    TestSteadyFollowsClockDrift();
    TestSteadyReanchorsOnAnRtpJump();
    TestSteadyResetForgetsTheMapping();
    TestSteadyIgnoresRetransmittedFrames();
    TestMeasuringModeReturnsWebRtcsMapping();
    TestReports();
    TestFactoryCreatesConfiguredModels();
    if (failures != 0) {
        std::fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
