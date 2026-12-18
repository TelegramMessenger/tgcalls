#ifndef TGCALLS_STEADY_VIDEO_JITTER_TIMING_H
#define TGCALLS_STEADY_VIDEO_JITTER_TIMING_H

// A video receive stream's timing model for a stream played at a large minimum playout delay (the debug smooth screen
// share's 300 ms): it maps a frame's RTP timestamp to the local time its playout delay counts from.
//
// WebRTC's own model (DefaultVideoJitterTiming, a least-squares fit of arrival against RTP time with outlier
// rejection and resets) follows the mean arrival. When the delay changes for seconds (a sender's queue, a slower
// path) it moves the whole schedule by the change at once: a forward move holds every queued frame back (a freeze
// of up to the change), a backward one schedules frames before the last one shown, which WebRTC's render queue drops
// (`Frame scheduled out of order`). Inside a 300 ms buffer none of that is needed. This model keeps the mapping at
// the fastest recent path (the lowest arrival offset over the last 3 s) and leaves it alone while frames arrive
// within the buffer; it moves it up at once only for a frame that would otherwise be late (that frame plays as it
// arrives, the ones behind it at their own pace), by at most 250 ms a second and to at most 250 ms above the fastest
// path (what a longer stall held back is skipped, as WebRTC skips it, rather than played out late), and otherwise
// only ramps, by 5% of the media time (playout 5%
// slower or faster), so render times only ever go forward. A jump of the sender's RTP clock (over 5 s against the
// mapping) starts a new mapping from that frame; frames already queued keep the old one.
//
// The model sees no stream: a factory gives it to every incoming video of the call, cameras included (they then play
// from the fastest path too, with only their own jitter delay as buffer). `Config::steady` false keeps WebRTC's
// mapping and only measures. Either way it reports every 5 s of arrivals what its input looked like.
//
// Header-only because the custom group engine is built from explicit source lists on other platforms.

#include "api/environment/environment.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/timing/video_jitter_timing_factory.h"
#include "api/video/timing/video_jitter_timing_interface.h"
#include "rtc_base/logging.h"
#include "video/timing/default_video_jitter_timing.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace tgcalls {

class SteadyVideoJitterTiming : public webrtc::VideoJitterTimingInterface {
public:
    struct Report {
        int modelId = 0;
        bool steady = false;
        int64_t minPlayoutDelayMs = 0;
        double seconds = 0.0;
        int frames = 0;
        double excessP50Ms = 0.0;       // a frame's arrival offset above the fastest path of the last 3 s
        double excessP95Ms = 0.0;
        double excessMaxMs = 0.0;
        int framesBeyondBuffer = 0;     // frames whose excess is more than the buffer takes
        int jumps = 0;                  // the steady mapping moved up for a frame that would be late
        double jumpMs = 0.0;
        double mappingAboveFloorMs = 0.0; // the steady mapping above the fastest path at the end
        double webrtcMappingSpreadMs = 0.0; // how far WebRTC's own mapping moved
        int reanchors = 0;
    };

    struct Config {
        // False: LocalTime is WebRTC's own; the model only measures.
        bool steady = true;
        // The playout delay the streams are played at: a frame up to this, less a margin for decoding and rendering,
        // later than the mapping is still on time.
        int64_t minPlayoutDelayMs = 300;
        // Every 5 s of arrivals; none: no reports.
        std::function<void(Report const &)> onReport;
    };

    SteadyVideoJitterTiming(webrtc::Environment const &env, Config config) :
    _default(env),
    _config(std::move(config)),
    _modelId(nextModelId()) {
    }

    static std::string formatReport(Report const &report) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer), "SteadyVideoTiming #%d (%s, %lld ms): %.1f s, %d frames; excess over the fastest path p50 %.1f ms, p95 %.1f ms, max %.1f ms, %d beyond the buffer; steady mapping %d jumps (%.0f ms), %.1f ms above the fastest path, %d re-anchors; WebRTC's mapping moved %.1f ms", report.modelId, report.steady ? "steady" : "measuring", (long long)report.minPlayoutDelayMs, report.seconds, report.frames, report.excessP50Ms, report.excessP95Ms, report.excessMaxMs, report.framesBeyondBuffer, report.jumps, report.jumpMs, report.mappingAboveFloorMs, report.reanchors, report.webrtcMappingSpreadMs);
        return buffer;
    }

    void Reset() override {
        _default.Reset();
        _current = Mapping();
        _previous = Mapping();
        _floor.clear();
        _inputFloor.clear();
        _window = Window();
    }

    void OnCompleteFrame(FrameInfo const &info) override {
        _default.OnCompleteFrame(info);
        if (info.was_retransmitted || !info.last_spatial_layer || !info.time.IsFinite()) {
            return;
        }
        update(double(info.time.us()) / 1000.0, info.rtp_timestamp);
    }

    std::optional<webrtc::TimeDelta> OnContinuousTemporalUnits(std::span<const uint32_t> rtpTimestamps, webrtc::Timestamp now) override {
        return _default.OnContinuousTemporalUnits(rtpTimestamps, now);
    }

    std::optional<webrtc::TimeDelta> OnDecodableTemporalUnit(TemporalUnitInfo const &info) override {
        return _default.OnDecodableTemporalUnit(info);
    }

    void OnNetworkUpdate(NetworkInfo const &info) override {
        _default.OnNetworkUpdate(info);
    }

    std::optional<webrtc::Timestamp> LocalTime(uint32_t rtpTimestamp) const override {
        if (!_config.steady) {
            return _default.LocalTime(rtpTimestamp);
        }
        Mapping const *mapping = mappingFor(rtpTimestamp);
        if (!mapping) {
            return std::nullopt;
        }
        double mediaMs = mapping->mediaMs(rtpTimestamp);
        double localMs = mediaMs + mapping->offsetAt(mediaMs);
        return webrtc::Timestamp::Micros(int64_t(std::llround(localMs * 1000.0)));
    }

private:
    static constexpr double kMarginMs = 40.0;            // decoding, WebRTC's 10 ms render delay, a safety margin
    static constexpr double kBandMs = 50.0;              // the mapping may sit this far under the fastest path
    static constexpr double kFloorWindowMs = 3000.0;
    static constexpr double kRamp = 0.05;                // of the media time
    static constexpr double kStartupRampDown = 0.5;
    static constexpr double kStartupMs = 1000.0;
    static constexpr double kDiscontinuityMs = 5000.0;
    static constexpr double kSegmentHistoryMs = 10000.0;
    static constexpr double kEpsilonMs = 0.5;
    static constexpr double kReportIntervalMs = 5000.0;
    static constexpr double kMaxJumpMs = 250.0;          // the mapping moves up by at most this much a second,
                                                         // and to at most this much above the fastest path

    // The offset (local minus media time) from `startMediaMs` on: `startOffsetMs`, moving by `slope` per media ms
    // until it reaches `targetMs`.
    struct Segment {
        double startMediaMs = 0.0;
        double startOffsetMs = 0.0;
        double slope = 0.0;
        double targetMs = 0.0;

        double offsetAt(double mediaMs) const {
            double value = startOffsetMs + slope * (mediaMs - startMediaMs);
            if (slope > 0.0) {
                value = std::min(value, targetMs);
            } else if (slope < 0.0) {
                value = std::max(value, targetMs);
            }
            return value;
        }
    };

    // One RTP clock's mapping: its media time is its RTP time unwrapped against its newest frame.
    struct Mapping {
        bool valid = false;
        int64_t newestRtp = 0;
        double anchorMediaMs = 0.0;
        std::deque<Segment> segments;

        int64_t unwrap(uint32_t rtpTimestamp) const {
            return newestRtp + int64_t(int32_t(rtpTimestamp - uint32_t(newestRtp)));
        }

        double mediaMs(uint32_t rtpTimestamp) const {
            return double(unwrap(rtpTimestamp)) / 90.0;
        }

        double offsetAt(double mediaMs) const {
            for (auto it = segments.rbegin(); it != segments.rend(); ++it) {
                if (it->startMediaMs <= mediaMs) {
                    return it->offsetAt(mediaMs);
                }
            }
            return segments.front().startOffsetMs;
        }

        uint32_t distance(uint32_t rtpTimestamp) const {
            int32_t delta = int32_t(rtpTimestamp - uint32_t(newestRtp));
            return delta < 0 ? uint32_t(-int64_t(delta)) : uint32_t(delta);
        }
    };

    struct FloorEntry {
        double arrivalMs = 0.0;
        double offsetMs = 0.0;
    };

    struct Window {
        bool started = false;
        double startArrivalMs = 0.0;
        int frames = 0;
        std::vector<double> excessMs;
        int framesBeyondBuffer = 0;
        int jumps = 0;
        double jumpMs = 0.0;
        int reanchors = 0;
        bool haveWebrtcOffset = false;
        double webrtcOffsetMinMs = 0.0;
        double webrtcOffsetMaxMs = 0.0;
    };

    static int nextModelId() {
        static std::atomic<int> counter{0};
        return ++counter;
    }

    double slackMs() const {
        return std::max(0.0, double(_config.minPlayoutDelayMs) - kMarginMs);
    }

    Mapping const *mappingFor(uint32_t rtpTimestamp) const {
        if (!_current.valid) {
            return nullptr;
        }
        if (_previous.valid && _previous.distance(rtpTimestamp) < _current.distance(rtpTimestamp)) {
            return &_previous;
        }
        return &_current;
    }

    void anchor(double arrivalMs, uint32_t rtpTimestamp) {
        if (_current.valid) {
            _previous = std::move(_current);
            _window.reanchors++;
        }
        _current = Mapping();
        _current.valid = true;
        _current.newestRtp = int64_t(rtpTimestamp);
        double mediaMs = _current.mediaMs(rtpTimestamp);
        double offsetMs = arrivalMs - mediaMs;
        _current.anchorMediaMs = mediaMs;
        _current.segments.push_back(Segment{ mediaMs, offsetMs, 0.0, offsetMs });
        _floor.clear();
        _floor.push_back(FloorEntry{ arrivalMs, offsetMs });
        _inputFloor.clear();
        _inputFloor.push_back(FloorEntry{ arrivalMs, offsetMs });
        _jumpBudgetMs = kMaxJumpMs;
        _jumpBudgetArrivalMs = arrivalMs;
    }

    void pushSegment(Segment segment) {
        _current.segments.push_back(segment);
        while (_current.segments.size() > 1 && _current.segments[1].startMediaMs < segment.startMediaMs - kSegmentHistoryMs) {
            _current.segments.pop_front();
        }
    }

    // The lowest offset of the last 3 s of arrivals.
    static void pushFloor(std::deque<FloorEntry> &floor, double arrivalMs, double offsetMs) {
        while (!floor.empty() && floor.back().offsetMs >= offsetMs) {
            floor.pop_back();
        }
        floor.push_back(FloorEntry{ arrivalMs, offsetMs });
        while (floor.size() > 1 && floor.front().arrivalMs < arrivalMs - kFloorWindowMs) {
            floor.pop_front();
        }
    }

    void update(double arrivalMs, uint32_t rtpTimestamp) {
        maybeReport(arrivalMs);
        _window.frames++;
        updateMapping(arrivalMs, rtpTimestamp);
        measureWebrtcMapping(rtpTimestamp);
    }

    void updateMapping(double arrivalMs, uint32_t rtpTimestamp) {
        if (!_current.valid) {
            anchor(arrivalMs, rtpTimestamp);
            _window.excessMs.push_back(0.0);
            return;
        }
        double mediaMs = _current.mediaMs(rtpTimestamp);
        double offsetMs = arrivalMs - mediaMs;
        double mappedMs = _current.offsetAt(mediaMs);
        if (std::fabs(offsetMs - mappedMs) > kDiscontinuityMs) {
            anchor(arrivalMs, rtpTimestamp);
            _window.excessMs.push_back(0.0);
            return;
        }
        int64_t unwrapped = _current.unwrap(rtpTimestamp);
        if (unwrapped <= _current.newestRtp) {
            return;
        }
        _current.newestRtp = unwrapped;

        pushFloor(_inputFloor, arrivalMs, offsetMs);
        double excessMs = offsetMs - _inputFloor.front().offsetMs;
        _window.excessMs.push_back(excessMs);
        if (excessMs > slackMs()) {
            _window.framesBeyondBuffer++;
        }

        pushFloor(_floor, arrivalMs, offsetMs);
        double floorMs = _floor.front().offsetMs;

        _jumpBudgetMs = std::min(kMaxJumpMs, _jumpBudgetMs + (arrivalMs - _jumpBudgetArrivalMs) * kMaxJumpMs / 1000.0);
        _jumpBudgetArrivalMs = arrivalMs;

        // A frame that would be late: the mapping moves up to it at once, by as much as the budget allows and to at
        // most 250 ms above the fastest path of the last 3 s, and the path it came by is the fastest one from now
        // on. What that does not cover stays late: WebRTC skips such a frame when a newer one is complete (the stale
        // part of a long stall), or shows it as it arrives.
        double neededMs = offsetMs - mappedMs - slackMs();
        if (neededMs > 0.0) {
            double headroomMs = kMaxJumpMs - (mappedMs - _inputFloor.front().offsetMs);
            double raiseMs = std::min(neededMs, std::min(_jumpBudgetMs, headroomMs));
            if (raiseMs > kEpsilonMs) {
                double raisedMs = mappedMs + raiseMs;
                pushSegment(Segment{ mediaMs, raisedMs, 0.0, raisedMs });
                _jumpBudgetMs -= raiseMs;
                _window.jumps++;
                _window.jumpMs += raiseMs;
                _floor.clear();
                _floor.push_back(FloorEntry{ arrivalMs, offsetMs });
            }
            return;
        }

        // Otherwise the mapping ramps toward the fastest path: down when frames come faster than it, up (to at most
        // 250 ms above the fastest path of the last 3 s) when even the fastest frames are more than 50 ms later.
        Segment const &last = _current.segments.back();
        bool startup = mediaMs - _current.anchorMediaMs < kStartupMs;
        double floorLateMs = floorMs - mappedMs;
        double slope = 0.0;
        double targetMs = floorMs;
        if (floorLateMs < -kEpsilonMs) {
            slope = -(startup ? kStartupRampDown : kRamp);
        } else if (floorLateMs > kBandMs || (last.slope > 0.0 && floorLateMs > kEpsilonMs)) {
            targetMs = std::min(floorMs, _inputFloor.front().offsetMs + kMaxJumpMs);
            if (targetMs > mappedMs + kEpsilonMs) {
                slope = kRamp;
            }
        }
        if (slope == 0.0) {
            if (last.slope != 0.0) {
                pushSegment(Segment{ mediaMs, mappedMs, 0.0, mappedMs });
            }
            return;
        }
        if (last.slope != slope || std::fabs(last.targetMs - targetMs) > kEpsilonMs) {
            pushSegment(Segment{ mediaMs, mappedMs, slope, targetMs });
        }
    }

    // WebRTC's mapping as an offset from the media time: what it adds to every frame's render time.
    void measureWebrtcMapping(uint32_t rtpTimestamp) {
        auto local = _default.LocalTime(rtpTimestamp);
        if (!local || !_current.valid) {
            return;
        }
        double offsetMs = double(local->us()) / 1000.0 - _current.mediaMs(rtpTimestamp);
        if (!_window.haveWebrtcOffset) {
            _window.haveWebrtcOffset = true;
            _window.webrtcOffsetMinMs = offsetMs;
            _window.webrtcOffsetMaxMs = offsetMs;
        } else {
            _window.webrtcOffsetMinMs = std::min(_window.webrtcOffsetMinMs, offsetMs);
            _window.webrtcOffsetMaxMs = std::max(_window.webrtcOffsetMaxMs, offsetMs);
        }
    }

    static double percentile(std::vector<double> values, double fraction) {
        if (values.empty()) {
            return 0.0;
        }
        size_t rank = size_t(std::ceil(fraction * double(values.size())));
        size_t index = std::min(values.size() - 1, rank == 0 ? 0 : rank - 1);
        std::nth_element(values.begin(), values.begin() + index, values.end());
        return values[index];
    }

    void maybeReport(double arrivalMs) {
        if (!_window.started) {
            _window.started = true;
            _window.startArrivalMs = arrivalMs;
            return;
        }
        if (arrivalMs - _window.startArrivalMs < kReportIntervalMs) {
            return;
        }
        if (_config.onReport) {
            Report report;
            report.modelId = _modelId;
            report.steady = _config.steady;
            report.minPlayoutDelayMs = _config.minPlayoutDelayMs;
            report.seconds = (arrivalMs - _window.startArrivalMs) / 1000.0;
            report.frames = _window.frames;
            report.excessP50Ms = percentile(_window.excessMs, 0.5);
            report.excessP95Ms = percentile(_window.excessMs, 0.95);
            report.excessMaxMs = _window.excessMs.empty() ? 0.0 : *std::max_element(_window.excessMs.begin(), _window.excessMs.end());
            report.framesBeyondBuffer = _window.framesBeyondBuffer;
            report.jumps = _window.jumps;
            report.jumpMs = _window.jumpMs;
            if (_current.valid && !_inputFloor.empty()) {
                double newestMediaMs = double(_current.newestRtp) / 90.0;
                report.mappingAboveFloorMs = _current.offsetAt(newestMediaMs) - _inputFloor.front().offsetMs;
            }
            report.webrtcMappingSpreadMs = _window.haveWebrtcOffset ? _window.webrtcOffsetMaxMs - _window.webrtcOffsetMinMs : 0.0;
            report.reanchors = _window.reanchors;
            _config.onReport(report);
        }
        _window = Window();
        _window.started = true;
        _window.startArrivalMs = arrivalMs;
    }

    webrtc::DefaultVideoJitterTiming _default;
    Config _config;
    int _modelId = 0;
    Mapping _current;
    Mapping _previous;
    std::deque<FloorEntry> _floor;      // what the mapping follows; restarts at a frame that moved it up
    std::deque<FloorEntry> _inputFloor; // what the reports measure against
    double _jumpBudgetMs = kMaxJumpMs;
    double _jumpBudgetArrivalMs = 0.0;
    Window _window;
};

class SteadyVideoJitterTimingFactory : public webrtc::VideoJitterTimingFactory {
public:
    // Without `config.onReport` every model logs its reports.
    explicit SteadyVideoJitterTimingFactory(SteadyVideoJitterTiming::Config config) : _config(std::move(config)) {
        if (!_config.onReport) {
            _config.onReport = [](SteadyVideoJitterTiming::Report const &report) {
                RTC_LOG(LS_INFO) << SteadyVideoJitterTiming::formatReport(report);
            };
        }
    }

    std::unique_ptr<webrtc::VideoJitterTimingInterface> Create(webrtc::Environment const &env) const override {
        return std::make_unique<SteadyVideoJitterTiming>(env, _config);
    }

private:
    SteadyVideoJitterTiming::Config _config;
};

} // namespace tgcalls

#endif
