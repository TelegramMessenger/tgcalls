#include "DesktopInterface.h"

#include "platform/tdesktop/VideoCapturerInterfaceImpl.h"
#include "platform/tdesktop/VideoCapturerTrackSource.h"

#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "pc/video_track_source_proxy.h"

#if TGCALLS_UWP_DESKTOP
#include "modules/video_coding/codecs/h264/win/h264_mf_factory.h"
#endif

#if TGCALLS_ENABLE_AV1
#include "av1/Av1TopLayerFactory.h"
#include "av1/Av1VideoCodecFactories.h"
#endif

namespace tgcalls {

std::unique_ptr<webrtc::VideoEncoderFactory> DesktopInterface::makeVideoEncoderFactory(bool preferHardwareEncoding, bool isScreencast) {
#if TGCALLS_UWP_DESKTOP
	return std::make_unique<webrtc::H264MFEncoderFactory>();
#else
	return webrtc::CreateBuiltinVideoEncoderFactory();
#endif
}

std::unique_ptr<webrtc::VideoDecoderFactory> DesktopInterface::makeVideoDecoderFactory() {
#if TGCALLS_UWP_DESKTOP
	return std::make_unique<webrtc::H264MFDecoderFactory>();
#else
	return webrtc::CreateBuiltinVideoDecoderFactory();
#endif
}

#if TGCALLS_ENABLE_AV1
std::unique_ptr<webrtc::VideoEncoderFactory> DesktopInterface::makeVideoEncoderFactoryWithAv1(bool preferHardwareEncoding, bool allowAv1Encoding) {
	return WrapEncoderFactoryWithAv1(makeVideoEncoderFactory(preferHardwareEncoding, false), allowAv1Encoding);
}

std::unique_ptr<webrtc::VideoDecoderFactory> DesktopInterface::makeVideoDecoderFactoryWithAv1() {
	// Composed as on Darwin: a decoder factory listing AV1 bare (dav1d), with the SDP defaults added on top.
	return WrapDecoderFactoryWithSdpDefaults(WrapDecoderFactoryWithDav1d(makeVideoDecoderFactory()));
}
#endif

#if TGCALLS_AV1_LIBAOM
bool DesktopInterface::canEncodeAv1Realtime() {
	return true;
}

std::unique_ptr<webrtc::VideoEncoderFactory> DesktopInterface::makeScreencastVideoEncoderFactoryWithAv1TopLayer(bool preferHardwareEncoding, std::shared_ptr<Av1TopLayerSwitch> av1TopLayer) {
	return WrapScreencastEncoderFactoryWithAv1TopLayer(makeVideoEncoderFactory(preferHardwareEncoding, true), {}, std::move(av1TopLayer));
}
#endif

webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> DesktopInterface::makeVideoSource(webrtc::Thread *signalingThread, webrtc::Thread *workerThread) {
	const auto videoTrackSource = webrtc::scoped_refptr<VideoCapturerTrackSource>(
		new webrtc::RefCountedObject<VideoCapturerTrackSource>());
	return videoTrackSource
		? webrtc::VideoTrackSourceProxy::Create(signalingThread, workerThread, videoTrackSource)
		: nullptr;
}

bool DesktopInterface::supportsEncoding(const std::string &codecName) {
	return (codecName == webrtc::kH264CodecName)
		|| (codecName == webrtc::kVp8CodecName);
}

void DesktopInterface::adaptVideoSource(webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> videoSource, int width, int height, int fps) {
}

std::unique_ptr<VideoCapturerInterface> DesktopInterface::makeVideoCapturer(webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> source, std::string deviceId, std::function<void(VideoState)> stateUpdated, std::function<void(PlatformCaptureInfo)> captureInfoUpdated, std::shared_ptr<PlatformContext> platformContext, std::pair<int, int> &outResolution) {
	return std::make_unique<VideoCapturerInterfaceImpl>(source, deviceId, stateUpdated, platformContext, outResolution);
}

std::unique_ptr<PlatformInterface> CreatePlatformInterface() {
	return std::make_unique<DesktopInterface>();
}

} // namespace tgcalls
