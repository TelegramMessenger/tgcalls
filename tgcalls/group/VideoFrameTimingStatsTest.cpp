// The per-endpoint frame timing summary the group engines' video sinks log: skips and stamp jitter from the RTP
// timestamps, delivery jitter from the arrival times.

#include "group/VideoFrameTimingStats.h"

#include <cmath>
#include <cstdio>
#include <optional>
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

using tgcalls::VideoFrameTimingStats;

constexpr uint32_t kTicks60 = 1500; // 90 kHz ticks per frame at 60 fps
constexpr int64_t kMicros60 = 16667;

bool near(double value, double expected, double tolerance) {
    return std::fabs(value - expected) <= tolerance;
}

// Frames at 60 fps from `rtp` and `arrivalUs` until the first report, each step adjusted by `adjust(i, rtpStep,
// arrivalStep)`.
template <typename Adjust>
std::optional<VideoFrameTimingStats::Report> run(VideoFrameTimingStats &stats, uint32_t rtp, int64_t arrivalUs, int maxFrames, Adjust adjust) {
    for (int i = 0; i < maxFrames; i++) {
        if (auto report = stats.onFrame(rtp, arrivalUs)) {
            return report;
        }
        int64_t rtpStep = kTicks60;
        int64_t arrivalStep = kMicros60;
        adjust(i, rtpStep, arrivalStep);
        rtp += static_cast<uint32_t>(rtpStep);
        arrivalUs += arrivalStep;
    }
    return std::nullopt;
}

void TestSteadyStreamReportsOneCleanWindow() {
    VideoFrameTimingStats stats;
    auto report = run(stats, 1000, 1000000, 400, [](int, int64_t &, int64_t &) {});
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->frames == 301);
    CHECK_TRUE(near(report->seconds, 5.0, 0.02));
    CHECK_TRUE(near(report->arrivalFps, 60.0, 0.1));
    CHECK_TRUE(near(report->mediaFps, 60.0, 0.1));
    CHECK_TRUE(near(report->intervalMedianMs, 16.67, 0.01));
    CHECK_TRUE(report->intervalsX1 == 300);
    CHECK_TRUE(report->intervalsX0 == 0 && report->intervalsX2 == 0 && report->intervalsX3Plus == 0);
    CHECK_TRUE(report->intervalDeviationP95Ms < 0.01);
    CHECK_TRUE(report->offsetJitterMaxMs < 0.2);
    CHECK_TRUE(report->resets == 0);
}

void TestNoReportBeforeTheWindowCloses() {
    VideoFrameTimingStats stats;
    auto report = run(stats, 1000, 0, 299, [](int, int64_t &, int64_t &) {});
    CHECK_TRUE(!report.has_value());
}

void TestSkippedFramesAreCountedAsMultiples() {
    VideoFrameTimingStats stats;
    // Frame 50 is two frame times after the one before, frame 100 three.
    auto report = run(stats, 1000, 0, 400, [](int i, int64_t &rtpStep, int64_t &arrivalStep) {
        if (i == 50) {
            rtpStep *= 2;
            arrivalStep *= 2;
        } else if (i == 100) {
            rtpStep *= 3;
            arrivalStep *= 3;
        }
    });
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->intervalsX2 == 1);
    CHECK_TRUE(report->intervalsX3Plus == 1);
    CHECK_TRUE(near(report->intervalMaxMs, 50.0, 0.1));
    // A skip the sender stamped honestly is not delivery jitter.
    CHECK_TRUE(report->offsetJitterMaxMs < 0.2);
}

void TestStampJitterShowsInBothIntervalsAndOffsets() {
    VideoFrameTimingStats stats;
    // The sender stamps every fourth frame 3 ms late (270 ticks) while frames arrive evenly: intervals of 19.7 and
    // 13.7 ms around a median of 16.7.
    auto report = run(stats, 1000, 0, 400, [](int i, int64_t &rtpStep, int64_t &) {
        if (i % 4 == 0) {
            rtpStep += 270;
        } else if (i % 4 == 1) {
            rtpStep -= 270;
        }
    });
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->intervalsX1 == 300);
    CHECK_TRUE(near(report->intervalDeviationP95Ms, 3.0, 0.05));
    CHECK_TRUE(near(report->offsetJitterMaxMs, 3.0, 0.2));
}

void TestDeliveryJitterShowsInOffsetsOnly() {
    VideoFrameTimingStats stats;
    // Frames stamped evenly, handed over 4 ms late every third frame.
    auto report = run(stats, 1000, 0, 400, [](int i, int64_t &, int64_t &arrivalStep) {
        if (i % 3 == 0) {
            arrivalStep += 4000;
        } else if (i % 3 == 1) {
            arrivalStep -= 4000;
        }
    });
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->intervalDeviationP95Ms < 0.01);
    CHECK_TRUE(report->intervalsX1 == report->frames - 1);
    CHECK_TRUE(near(report->offsetJitterP95Ms, 4.0, 0.2));
}

void TestRtpWrapIsNotAReset() {
    VideoFrameTimingStats stats;
    auto report = run(stats, 0xFFFFFFFFu - 100 * kTicks60, 0, 400, [](int, int64_t &, int64_t &) {});
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->resets == 0);
    CHECK_TRUE(report->intervalsX1 == 300);
    CHECK_TRUE(report->offsetJitterMaxMs < 0.2);
}

void TestStepBackStartsAfresh() {
    VideoFrameTimingStats stats;
    // A new stream at frame 30: its stamps start far below the old ones.
    auto report = run(stats, 900000000, 0, 600, [](int i, int64_t &rtpStep, int64_t &) {
        if (i == 30) {
            rtpStep = -800000000;
        }
    });
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    CHECK_TRUE(report->resets == 1);
    // The window restarts at the new stream's first frame.
    CHECK_TRUE(report->intervalsX1 == 300);
    CHECK_TRUE(report->offsetJitterMaxMs < 0.2);
}

void TestUnstampedFramesAreIgnored() {
    VideoFrameTimingStats stats;
    bool reported = false;
    for (int i = 0; i < 1000; i++) {
        if (stats.onFrame(0, int64_t(i) * kMicros60)) {
            reported = true;
        }
    }
    CHECK_TRUE(!reported);
}

void TestDescriptionNamesTheBuckets() {
    VideoFrameTimingStats stats;
    auto report = run(stats, 1000, 0, 400, [](int, int64_t &, int64_t &) {});
    CHECK_TRUE(report.has_value());
    if (!report) {
        return;
    }
    const std::string text = report->description();
    CHECK_TRUE(text.find("301 frames in 5.00 s") == 0);
    CHECK_TRUE(text.find("x1 300 x2 0 x3+ 0") != std::string::npos);
    CHECK_TRUE(text.find("resets 0") != std::string::npos);
}

} // namespace

int main() {
    TestSteadyStreamReportsOneCleanWindow();
    TestNoReportBeforeTheWindowCloses();
    TestSkippedFramesAreCountedAsMultiples();
    TestStampJitterShowsInBothIntervalsAndOffsets();
    TestDeliveryJitterShowsInOffsetsOnly();
    TestRtpWrapIsNotAReset();
    TestStepBackStartsAfresh();
    TestUnstampedFramesAreIgnored();
    TestDescriptionNamesTheBuckets();
    if (failures > 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("video_frame_timing_stats_test: all passed\n");
    return 0;
}
