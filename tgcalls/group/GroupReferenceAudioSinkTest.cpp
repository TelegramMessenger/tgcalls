// Host test for GRAudioLevelSink, the reference group engine's per-receiver sink of decoded PCM: its level, and the
// frames it hands to GroupInstanceDescriptor::onAudioFrame with the receiver's SSRC (live captions).
// Run: ./build-input/bazel-9.2.0-darwin-arm64 test //submodules/TgVoipWebrtc:group_reference_audio_sink_test --test_output=errors

#include "group/GroupReferenceAudioSink.h"

#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK_TRUE(cond)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

struct Recorded {
    uint32_t ssrc = 0;
    size_t frames = 0;
    size_t channels = 0;
    uint32_t rate = 0;
    int16_t first = 0;
};

void TestFramesReachTheCallbackWithTheSsrc() {
    std::vector<Recorded> recorded;
    tgcalls::GRAudioLevelSink sink(4242, [&recorded](uint32_t ssrc, const tgcalls::AudioFrame &frame) {
        Recorded entry;
        entry.ssrc = ssrc;
        entry.frames = frame.num_samples;
        entry.channels = frame.num_channels;
        entry.rate = frame.samples_per_sec;
        entry.first = frame.audio_samples ? frame.audio_samples[0] : 0;
        recorded.push_back(entry);
    });
    std::vector<int16_t> samples(480, 1234);
    sink.OnData(samples.data(), 16, 48000, 1, 480);
    CHECK_TRUE(recorded.size() == 1);
    if (!recorded.empty()) {
        CHECK_TRUE(recorded[0].ssrc == 4242);
        CHECK_TRUE(recorded[0].frames == 480);
        CHECK_TRUE(recorded[0].channels == 1);
        CHECK_TRUE(recorded[0].rate == 48000);
        CHECK_TRUE(recorded[0].first == 1234);
    }
    // The level is measured as before.
    CHECK_TRUE(sink.consumeLevel() > 0.0f);
}

void TestNoCallbackKeepsTheLevel() {
    tgcalls::GRAudioLevelSink sink;
    std::vector<int16_t> samples(480, 1234);
    sink.OnData(samples.data(), 16, 48000, 1, 480);
    CHECK_TRUE(sink.consumeLevel() > 0.0f);
}

void TestOtherSampleSizesAreNotForwarded() {
    int calls = 0;
    tgcalls::GRAudioLevelSink sink(7, [&calls](uint32_t, const tgcalls::AudioFrame &) {
        calls++;
    });
    std::vector<int32_t> samples(480, 1234);
    sink.OnData(samples.data(), 32, 48000, 1, 480);
    CHECK_TRUE(calls == 0);
}

} // namespace

int main() {
    TestFramesReachTheCallbackWithTheSsrc();
    TestNoCallbackKeepsTheLevel();
    TestOtherSampleSizesAreNotForwarded();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("all passed\n");
    return 0;
}
