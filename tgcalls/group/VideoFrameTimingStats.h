#ifndef TGCALLS_GROUP_VIDEO_FRAME_TIMING_STATS_H
#define TGCALLS_GROUP_VIDEO_FRAME_TIMING_STATS_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace tgcalls {

// The timing of the frames one endpoint's video sink receives, summed up once per window (5 s): where a
// hitch in received video comes from.
//
// - Media intervals: the steps between consecutive frames' RTP timestamps (the sender's stamps), as
//   multiples of their median. x2 and x3+ are frames the sender never sent (a skip shows as a hold of
//   two or more frame times however well the receiver plays), the spread around the median is the
//   sender's stamp jitter, which a receiver that plays frames at their stamps (WebRTC does, and more so
//   with a large minimum playout delay) reproduces on screen.
// - Arrival offset: when the sink got each frame minus the frame's media time, against the window's
//   median. Its spread is how unevenly WebRTC handed the frames over, independent of the sender.
//
// A frame without a stamp (RTP timestamp 0: a local preview) is ignored. A step back in media time, or
// one whose media and arrival steps differ by more than 2 s (a new stream, a switched layer), starts the
// measurement afresh (counted as a reset in the next report). Not thread-safe.
//
// Header-only: the custom group engine, which uses it, is built from explicit source lists on other
// platforms too.
class VideoFrameTimingStats {
public:
    struct Report {
        int frames = 0;
        double seconds = 0.0;
        double arrivalFps = 0.0;
        double mediaFps = 0.0;
        // Media intervals, ms.
        double intervalMedianMs = 0.0;
        // Intervals by round(interval / median): 0 (under half the median), 1, 2, 3 or more.
        int intervalsX0 = 0;
        int intervalsX1 = 0;
        int intervalsX2 = 0;
        int intervalsX3Plus = 0;
        // |interval - median| over the x1 intervals, ms.
        double intervalDeviationP95Ms = 0.0;
        double intervalMaxMs = 0.0;
        // |offset - median offset|, ms.
        double offsetJitterP50Ms = 0.0;
        double offsetJitterP95Ms = 0.0;
        double offsetJitterMaxMs = 0.0;
        int resets = 0;

        std::string description() const {
            char buffer[512];
            std::snprintf(buffer, sizeof(buffer),
                "%d frames in %.2f s (arrival %.1f fps, media %.1f fps); media interval median %.1f ms, "
                "x0 %d x1 %d x2 %d x3+ %d, x1 |dev| p95 %.1f ms, max %.1f ms; arrival offset jitter p50 %.1f p95 %.1f max %.1f ms; resets %d",
                frames, seconds, arrivalFps, mediaFps, intervalMedianMs,
                intervalsX0, intervalsX1, intervalsX2, intervalsX3Plus, intervalDeviationP95Ms, intervalMaxMs,
                offsetJitterP50Ms, offsetJitterP95Ms, offsetJitterMaxMs, resets);
            return buffer;
        }
    };

    explicit VideoFrameTimingStats(int64_t windowUs = 5000000) :
    _windowUs(windowUs) {
    }

    // A frame reached the sink at `arrivalUs` (any monotonic clock). Returns the window's report when this
    // frame closes it.
    std::optional<Report> onFrame(uint32_t rtpTimestamp, int64_t arrivalUs) {
        if (rtpTimestamp == 0) {
            return std::nullopt;
        }
        if (!_hasLast) {
            _hasLast = true;
            _lastRtp = rtpTimestamp;
            _lastArrivalUs = arrivalUs;
            restart(arrivalUs);
            return std::nullopt;
        }

        // The signed difference unwraps the 32-bit clock.
        const int32_t rtpStep = static_cast<int32_t>(rtpTimestamp - _lastRtp);
        const int64_t mediaStepUs = static_cast<int64_t>(rtpStep) * 1000 / 90;
        const int64_t arrivalStepUs = arrivalUs - _lastArrivalUs;
        _lastRtp = rtpTimestamp;
        _lastArrivalUs = arrivalUs;

        if (rtpStep < 0 || std::llabs(mediaStepUs - arrivalStepUs) > kDiscontinuityUs) {
            _resets += 1;
            restart(arrivalUs);
            return std::nullopt;
        }

        _mediaUs += mediaStepUs;
        _windowFrames += 1;
        _intervalsUs.push_back(mediaStepUs);
        _offsetsUs.push_back(arrivalUs - _mediaUs);

        if (arrivalUs - _windowStartUs < _windowUs) {
            return std::nullopt;
        }
        Report report = makeReport(arrivalUs);
        _resets = 0;
        _windowStartUs = arrivalUs;
        _windowStartMediaUs = _mediaUs;
        _windowFrames = 1;
        _intervalsUs.clear();
        _offsetsUs.clear();
        _offsetsUs.push_back(arrivalUs - _mediaUs);
        return report;
    }

private:
    // A step of more than this between media time and arrival time is not jitter: a new stream or another layer.
    static constexpr int64_t kDiscontinuityUs = 2000000;

    static double percentile(std::vector<int64_t> values, double fraction) {
        if (values.empty()) {
            return 0.0;
        }
        std::sort(values.begin(), values.end());
        size_t index = static_cast<size_t>(std::ceil(fraction * static_cast<double>(values.size()))) - 1;
        index = std::min(index, values.size() - 1);
        return static_cast<double>(values[index]);
    }

    static int64_t median(std::vector<int64_t> values) {
        if (values.empty()) {
            return 0;
        }
        const size_t middle = values.size() / 2;
        std::nth_element(values.begin(), values.begin() + middle, values.end());
        return values[middle];
    }

    void restart(int64_t arrivalUs) {
        _mediaUs = 0;
        _windowStartUs = arrivalUs;
        _windowStartMediaUs = 0;
        _windowFrames = 1;
        _intervalsUs.clear();
        _offsetsUs.clear();
        _offsetsUs.push_back(arrivalUs);
    }

    Report makeReport(int64_t arrivalUs) const {
        Report report;
        report.frames = _windowFrames;
        const int64_t spanUs = arrivalUs - _windowStartUs;
        const int64_t mediaSpanUs = _mediaUs - _windowStartMediaUs;
        report.seconds = static_cast<double>(spanUs) / 1e6;
        if (_windowFrames > 1 && spanUs > 0) {
            report.arrivalFps = static_cast<double>(_windowFrames - 1) * 1e6 / static_cast<double>(spanUs);
        }
        if (_windowFrames > 1 && mediaSpanUs > 0) {
            report.mediaFps = static_cast<double>(_windowFrames - 1) * 1e6 / static_cast<double>(mediaSpanUs);
        }
        report.resets = _resets;

        const int64_t intervalMedianUs = median(_intervalsUs);
        report.intervalMedianMs = static_cast<double>(intervalMedianUs) / 1000.0;
        std::vector<int64_t> deviations;
        int64_t maxIntervalUs = 0;
        for (int64_t intervalUs : _intervalsUs) {
            maxIntervalUs = std::max(maxIntervalUs, intervalUs);
            if (intervalMedianUs <= 0) {
                report.intervalsX1 += 1;
                continue;
            }
            const int64_t multiple = static_cast<int64_t>(std::llround(static_cast<double>(intervalUs) / static_cast<double>(intervalMedianUs)));
            if (multiple <= 0) {
                report.intervalsX0 += 1;
            } else if (multiple == 1) {
                report.intervalsX1 += 1;
                deviations.push_back(std::llabs(intervalUs - intervalMedianUs));
            } else if (multiple == 2) {
                report.intervalsX2 += 1;
            } else {
                report.intervalsX3Plus += 1;
            }
        }
        report.intervalDeviationP95Ms = percentile(deviations, 0.95) / 1000.0;
        report.intervalMaxMs = static_cast<double>(maxIntervalUs) / 1000.0;

        const int64_t offsetMedianUs = median(_offsetsUs);
        std::vector<int64_t> jitters;
        jitters.reserve(_offsetsUs.size());
        for (int64_t offsetUs : _offsetsUs) {
            jitters.push_back(std::llabs(offsetUs - offsetMedianUs));
        }
        report.offsetJitterP50Ms = percentile(jitters, 0.5) / 1000.0;
        report.offsetJitterP95Ms = percentile(jitters, 0.95) / 1000.0;
        report.offsetJitterMaxMs = percentile(jitters, 1.0) / 1000.0;
        return report;
    }

    int64_t _windowUs = 0;

    bool _hasLast = false;
    uint32_t _lastRtp = 0;
    int64_t _lastArrivalUs = 0;
    // Media time of the last frame in µs, unwrapped from the 90 kHz RTP clock, since the last reset.
    int64_t _mediaUs = 0;

    int64_t _windowStartUs = 0;
    int64_t _windowStartMediaUs = 0;
    int _windowFrames = 0;
    int _resets = 0;
    std::vector<int64_t> _intervalsUs;
    std::vector<int64_t> _offsetsUs;
};

} // namespace tgcalls

#endif
