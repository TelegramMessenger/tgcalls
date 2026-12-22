#include "AndroidInterface.h"

#include <rtc_base/ssl_adapter.h>
#include <modules/utility/include/jvm_android.h>
#include <sdk/android/src/jni/android_video_track_source.h>
#include <media/base/media_constants.h>

#include "VideoCapturerInterfaceImpl.h"

#include "sdk/android/native_api/base/init.h"
#include "sdk/android/native_api/codecs/wrapper.h"
#include "sdk/android/native_api/jni/class_loader.h"
#include "sdk/android/native_api/jni/jvm.h"
#include "sdk/android/native_api/jni/scoped_java_ref.h"
#include "sdk/android/native_api/video/video_source.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "pc/video_track_source_proxy.h"
#include "sdk/android/src/jni/android_network_monitor.h"
#include "AndroidContext.h"
#include "media/engine/simulcast_encoder_adapter.h"

#if TGCALLS_ENABLE_AV1
#include "absl/strings/match.h"
#include "api/video/i420_buffer.h"
#include "api/video_codecs/video_decoder_software_fallback_wrapper.h"
#include "modules/video_coding/codecs/av1/dav1d_decoder.h"
#include "rtc_base/logging.h"

#include "av1/Av1VideoCodecFactories.h"
#endif


namespace tgcalls {

void AndroidInterface::configurePlatformAudio(int numChannels) {

}

class SimulcastVideoEncoderFactory : public webrtc::VideoEncoderFactory {
public:

    std::unique_ptr<webrtc::VideoEncoderFactory> main_factory;
    std::unique_ptr<webrtc::SimulcastEncoderAdapter> simulcast_adapter;

    SimulcastVideoEncoderFactory(
        std::unique_ptr<webrtc::VideoEncoderFactory> main_factory
    ): main_factory(std::move(main_factory)) {}

    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        return main_factory->GetSupportedFormats();
    }

    std::vector<webrtc::SdpVideoFormat> GetImplementations() const override {
        return main_factory->GetImplementations();
    }

    std::unique_ptr<EncoderSelectorInterface> GetEncoderSelector() const override {
        return main_factory->GetEncoderSelector();
    }

    std::unique_ptr<webrtc::VideoEncoder> Create(const webrtc::Environment& env, const webrtc::SdpVideoFormat& format) override {
        return std::make_unique<webrtc::SimulcastEncoderAdapter>(env, main_factory.get(), nullptr, format);
    }

    CodecSupport QueryCodecSupport(
            const webrtc::SdpVideoFormat& format,
            std::optional<std::string> scalability_mode) const override {
        return main_factory->QueryCodecSupport(format, scalability_mode);
    }
};

std::unique_ptr<webrtc::VideoEncoderFactory> AndroidInterface::makeVideoEncoderFactory(bool preferHardwareEncoding, bool isScreencast) {
    JNIEnv *env = webrtc::AttachCurrentThreadIfNeeded();

    webrtc::ScopedJavaLocalRef<jclass> video_capturer_class =
            webrtc::GetClass(env, "org/telegram/messenger/voip/VideoCapturerDevice");
    jmethodID video_capturer_shared_egl_method = env->GetStaticMethodID(
            video_capturer_class.obj(), "getSharedEGLContext", "()Lorg/webrtc/EglBase$Context;");
    jobject eglContext = env->CallStaticObjectMethod(video_capturer_class.obj(),
                                                     video_capturer_shared_egl_method);

    webrtc::ScopedJavaLocalRef<jclass> factory_class =
            webrtc::GetClass(env, "org/webrtc/DefaultVideoEncoderFactory");
    jmethodID factory_constructor = env->GetMethodID(
            factory_class.obj(), "<init>", "(Lorg/webrtc/EglBase$Context;ZZ)V");
    webrtc::ScopedJavaLocalRef<jobject> factory_object = webrtc::ScopedJavaLocalRef<jobject>::Adopt(
            env, env->NewObject(factory_class.obj(), factory_constructor,
                                eglContext /* shared_context */,
                                false /* enable_intel_vp8_encoder */,
                                true /* enable_h264_high_profile */));

    return std::make_unique<SimulcastVideoEncoderFactory>(webrtc::JavaToNativeVideoEncoderFactory(env, factory_object.obj()));
}

// A Java decoder factory whose constructor takes the EGL context shared with the renderers.
static std::unique_ptr<webrtc::VideoDecoderFactory> makeJavaVideoDecoderFactory(const char *className) {
    JNIEnv *env = webrtc::AttachCurrentThreadIfNeeded();

    webrtc::ScopedJavaLocalRef<jclass> video_capturer_class =
            webrtc::GetClass(env, "org/telegram/messenger/voip/VideoCapturerDevice");
    jmethodID video_capturer_shared_egl_method = env->GetStaticMethodID(
            video_capturer_class.obj(), "getSharedEGLContext", "()Lorg/webrtc/EglBase$Context;");
    jobject eglContext = env->CallStaticObjectMethod(video_capturer_class.obj(),
                                                     video_capturer_shared_egl_method);

    webrtc::ScopedJavaLocalRef<jclass> factory_class =
            webrtc::GetClass(env, className);
    jmethodID factory_constructor = env->GetMethodID(
            factory_class.obj(), "<init>", "(Lorg/webrtc/EglBase$Context;)V");
    webrtc::ScopedJavaLocalRef<jobject> factory_object = webrtc::ScopedJavaLocalRef<jobject>::Adopt(
            env, env->NewObject(factory_class.obj(), factory_constructor,
                                eglContext /* shared_context */));
    return webrtc::JavaToNativeVideoDecoderFactory(env, factory_object.obj());
}

std::unique_ptr<webrtc::VideoDecoderFactory> AndroidInterface::makeVideoDecoderFactory() {
    return makeJavaVideoDecoderFactory("org/webrtc/DefaultVideoDecoderFactory");
}

#if TGCALLS_ENABLE_AV1
namespace {

uint8_t FullToLimitedLuma(uint8_t value) {
    return uint8_t(16 + ((uint32_t(value) * 219 * 257 + 32768) >> 16));
}

uint8_t FullToLimitedChroma(uint8_t value) {
    return uint8_t(128 + (((int32_t(value) - 128) * 224 * 257 + 32768) >> 16));
}

template <typename Convert>
void ConvertPlane(const uint8_t *source, int sourceStride, uint8_t *destination, int destinationStride, int width, int height, Convert convert) {
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            destination[x] = convert(source[x]);
        }
        source += sourceStride;
        destination += destinationStride;
    }
}

// dav1d with limited-range output. The iOS and macOS encoders send full-range AV1, the range is only in the frame's
// color space, and the app's renderers draw every I420 frame as limited range. MediaCodec's texture frames need none of
// this: the platform converts them to RGB by the stream's own range.
class LimitedRangeDav1dDecoder : public webrtc::VideoDecoder, private webrtc::DecodedImageCallback {
public:
    LimitedRangeDav1dDecoder() : _decoder(webrtc::CreateDav1dDecoder()) {}

    bool Configure(const Settings &settings) override {
        return _decoder->Configure(settings);
    }

    int32_t Decode(const webrtc::EncodedImage &image, int64_t renderTimeMs) override {
        return _decoder->Decode(image, renderTimeMs);
    }

    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback *callback) override {
        _callback = callback;
        return _decoder->RegisterDecodeCompleteCallback(callback ? this : nullptr);
    }

    int32_t Release() override {
        return _decoder->Release();
    }

    DecoderInfo GetDecoderInfo() const override {
        return _decoder->GetDecoderInfo();
    }

private:
    int32_t Decoded(webrtc::VideoFrame &frame) override {
        toLimitedRange(frame);
        return _callback->Decoded(frame);
    }

    void Decoded(webrtc::VideoFrame &frame, std::optional<int32_t> decodeTimeMs, std::optional<uint8_t> qp) override {
        toLimitedRange(frame);
        _callback->Decoded(frame, decodeTimeMs, qp);
    }

    static void toLimitedRange(webrtc::VideoFrame &frame) {
        const auto colorSpace = frame.color_space();
        if (!colorSpace || colorSpace->range() != webrtc::ColorSpace::RangeID::kFull ||
            frame.video_frame_buffer()->type() != webrtc::VideoFrameBuffer::Type::kI420) {
            return;
        }
        const auto source = frame.video_frame_buffer()->GetI420();
        const auto result = webrtc::I420Buffer::Create(source->width(), source->height());
        ConvertPlane(source->DataY(), source->StrideY(), result->MutableDataY(), result->StrideY(), source->width(), source->height(), FullToLimitedLuma);
        ConvertPlane(source->DataU(), source->StrideU(), result->MutableDataU(), result->StrideU(), source->ChromaWidth(), source->ChromaHeight(), FullToLimitedChroma);
        ConvertPlane(source->DataV(), source->StrideV(), result->MutableDataV(), result->StrideV(), source->ChromaWidth(), source->ChromaHeight(), FullToLimitedChroma);
        frame.set_video_frame_buffer(result);
        frame.set_color_space(webrtc::ColorSpace(colorSpace->primaries(), colorSpace->transfer(), colorSpace->matrix(), webrtc::ColorSpace::RangeID::kLimited));
    }

    std::unique_ptr<webrtc::VideoDecoder> _decoder;
    webrtc::DecodedImageCallback *_callback = nullptr;
};

// AV1 from MediaCodec where the device decodes it in hardware, with dav1d as the fallback, else from dav1d alone. The
// platform's software decoders (c2.android.av1*) are never used: dav1d is on every device and API level.
class HardwareAv1DecoderFactory : public webrtc::VideoDecoderFactory {
public:
    HardwareAv1DecoderFactory(std::unique_ptr<webrtc::VideoDecoderFactory> inner, std::unique_ptr<webrtc::VideoDecoderFactory> hardware)
        : _inner(std::move(inner)), _hardware(std::move(hardware)) {
        for (const auto &format : _hardware->GetSupportedFormats()) {
            if (absl::EqualsIgnoreCase(format.name, webrtc::kAv1CodecName)) {
                _hardwareAv1Format = format;
                break;
            }
        }
    }

    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        return _inner->GetSupportedFormats();
    }

    CodecSupport QueryCodecSupport(const webrtc::SdpVideoFormat &format, bool referenceScaling) const override {
        return _inner->QueryCodecSupport(format, referenceScaling);
    }

    std::unique_ptr<webrtc::VideoDecoder> Create(const webrtc::Environment &env, const webrtc::SdpVideoFormat &format) override {
        if (!absl::EqualsIgnoreCase(format.name, webrtc::kAv1CodecName)) {
            return _inner->Create(env, format);
        }
        auto dav1d = std::make_unique<LimitedRangeDav1dDecoder>();
        if (_hardwareAv1Format) {
            if (auto decoder = _hardware->Create(env, *_hardwareAv1Format)) {
                RTC_LOG(LS_INFO) << "AndroidInterface: AV1 decoder: hardware, dav1d as the fallback";
                return webrtc::CreateVideoDecoderSoftwareFallbackWrapper(env, std::move(dav1d), std::move(decoder));
            }
        }
        return dav1d;
    }

private:
    std::unique_ptr<webrtc::VideoDecoderFactory> _inner;
    std::unique_ptr<webrtc::VideoDecoderFactory> _hardware;
    std::optional<webrtc::SdpVideoFormat> _hardwareAv1Format;
};

} // namespace

std::unique_ptr<webrtc::VideoEncoderFactory> AndroidInterface::makeVideoEncoderFactoryWithAv1(bool preferHardwareEncoding, bool allowAv1Encoding) {
    return WrapEncoderFactoryWithAv1(makeVideoEncoderFactory(preferHardwareEncoding, false), allowAv1Encoding);
}

std::unique_ptr<webrtc::VideoDecoderFactory> AndroidInterface::makeVideoDecoderFactoryWithAv1() {
    auto factory = std::make_unique<HardwareAv1DecoderFactory>(
        WrapDecoderFactoryWithDav1d(makeVideoDecoderFactory()),
        makeJavaVideoDecoderFactory("org/webrtc/HardwareVideoDecoderFactory"));
    // The SDP defaults go on top, as on Darwin and the desktop (Av1VideoCodecFactories.h).
    return WrapDecoderFactoryWithSdpDefaults(std::move(factory));
}
#endif

void AndroidInterface::adaptVideoSource(webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> videoSource, int width, int height, int fps) {

}

// Every source handed out here is a VideoTrackSourceProxy around a Java source,
// so a capturer finds its own Java source from the proxy it is given.
static webrtc::JavaVideoTrackSourceInterface *getJavaVideoSource(const webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> &source) {
    auto proxy = static_cast<webrtc::VideoTrackSourceProxy *>(source.get());
    return static_cast<webrtc::JavaVideoTrackSourceInterface *>(proxy->internal());
}

webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> AndroidInterface::makeVideoSource(webrtc::Thread *signalingThread, webrtc::Thread *workerThread) {
    JNIEnv *env = webrtc::AttachCurrentThreadIfNeeded();
    webrtc::scoped_refptr<webrtc::JavaVideoTrackSourceInterface> source = webrtc::CreateJavaVideoSource(env, signalingThread, false, false);
    return webrtc::VideoTrackSourceProxy::Create(signalingThread, workerThread, source);
}

bool AndroidInterface::supportsEncoding(const std::string &codecName) {
    if (hardwareVideoEncoderFactory == nullptr) {
        JNIEnv *env = webrtc::AttachCurrentThreadIfNeeded();

        webrtc::ScopedJavaLocalRef<jclass> video_capturer_class =
                webrtc::GetClass(env, "org/telegram/messenger/voip/VideoCapturerDevice");
        jmethodID video_capturer_shared_egl_method = env->GetStaticMethodID(
                video_capturer_class.obj(), "getSharedEGLContext", "()Lorg/webrtc/EglBase$Context;");
        jobject eglContext = env->CallStaticObjectMethod(video_capturer_class.obj(),
                video_capturer_shared_egl_method);

        webrtc::ScopedJavaLocalRef<jclass> factory_class =
                webrtc::GetClass(env, "org/webrtc/HardwareVideoEncoderFactory");
        jmethodID factory_constructor = env->GetMethodID(
                factory_class.obj(), "<init>", "(Lorg/webrtc/EglBase$Context;ZZ)V");
        webrtc::ScopedJavaLocalRef<jobject> factory_object = webrtc::ScopedJavaLocalRef<jobject>::Adopt(
            env, env->NewObject(factory_class.obj(), factory_constructor,
                                    eglContext,
                                    false,
                                    true));
        hardwareVideoEncoderFactory = webrtc::JavaToNativeVideoEncoderFactory(env, factory_object.obj());
    }
    auto formats = hardwareVideoEncoderFactory->GetSupportedFormats();
    for (auto format : formats) {
        if (format.name == codecName) {
            return true;
        }
    }
    return codecName == webrtc::kVp8CodecName;
}

std::unique_ptr<VideoCapturerInterface> AndroidInterface::makeVideoCapturer(
    webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> source,
    std::string deviceId,
    std::function<void(VideoState)> stateUpdated,
    std::function<void(PlatformCaptureInfo)> captureInfoUpdated,
    std::shared_ptr<PlatformContext> platformContext,
    std::pair<int, int> &outResolution
) {
    return std::make_unique<VideoCapturerInterfaceImpl>(webrtc::scoped_refptr<webrtc::JavaVideoTrackSourceInterface>(getJavaVideoSource(source)), deviceId, stateUpdated, platformContext);
}

std::unique_ptr<webrtc::NetworkMonitorFactory> AndroidInterface::createNetworkMonitorFactory() {
    return std::make_unique<webrtc::jni::AndroidNetworkMonitorFactory>();
}

std::unique_ptr<PlatformInterface> CreatePlatformInterface() {
	return std::make_unique<AndroidInterface>();
}

} // namespace tgcalls
