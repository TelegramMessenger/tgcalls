#include "av1/LibaomAv1Encoder.h"

#if TGCALLS_AV1_LIBAOM

#include <aom/aom_encoder.h>
#include <aom/aomcx.h>

#include <algorithm>
#include <utility>
#include <vector>

#include "api/scoped_refptr.h"
#include "api/video/encoded_image.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/scalability_mode.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "modules/video_coding/svc/create_scalability_structure.h"
#include "modules/video_coding/svc/scalable_video_controller.h"
#include "rtc_base/logging.h"

namespace tgcalls {

namespace {

constexpr int kTicksPerSecond = 90000;
constexpr int kMinQuantizer = 10;
constexpr int kDropFramesBelowBufferPercent = 30;
constexpr int kMaxConsecutiveDropsMs = 250;
constexpr int kScreenSharingSpeed = 11;
constexpr int kCyclicRefresh = 3;
constexpr int kNeverUpdate = 3;

constexpr std::pair<int, int> kControls[] = {
    {AOME_SET_CPUUSED, kScreenSharingSpeed},
    {AV1E_SET_TUNE_CONTENT, AOM_CONTENT_SCREEN},
    {AV1E_SET_ROW_MT, 1},
    {AV1E_SET_AUTO_TILES, 1},
    {AV1E_SET_MAX_CONSEC_FRAME_DROP_MS_CBR, kMaxConsecutiveDropsMs},
    {AV1E_SET_AQ_MODE, kCyclicRefresh},
    {AOME_SET_MAX_INTRA_BITRATE_PCT, 300},
    {AV1E_SET_ENABLE_ORDER_HINT, 0},
    {AV1E_SET_ENABLE_TPL_MODEL, 0},
    {AV1E_SET_DELTAQ_MODE, 0},
    {AV1E_SET_COEFF_COST_UPD_FREQ, kNeverUpdate},
    {AV1E_SET_MODE_COST_UPD_FREQ, kNeverUpdate},
    {AV1E_SET_MV_COST_UPD_FREQ, kNeverUpdate},
};

int ThreadsCount(int width, int height, int cores) {
    const int pixels = width * height;
    if (pixels > 1280 * 720 && cores > 8) {
        return 8;
    } else if (pixels >= 640 * 360 && cores > 4) {
        return 4;
    } else if (pixels >= 320 * 180 && cores > 2) {
        return 2;
    }
    return 1;
}

class LibaomAv1Encoder final : public webrtc::VideoEncoder {
public:
    ~LibaomAv1Encoder() override;

    int32_t InitEncode(const webrtc::VideoCodec *codecSettings, const Settings &settings) override;
    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback *callback) override;
    int32_t Release() override;
    int32_t Encode(const webrtc::VideoFrame &frame, const std::vector<webrtc::VideoFrameType> *frameTypes) override;
    void SetRates(const RateControlParameters &parameters) override;
    EncoderInfo GetEncoderInfo() const override;

private:
    int32_t fail(const char *operation);

    aom_codec_ctx_t _context = {};
    aom_codec_enc_cfg_t _config = {};
    bool _initialized = false;
    webrtc::EncodedImageCallback *_callback = nullptr;
    std::unique_ptr<webrtc::ScalableVideoController> _svcController;
    double _framerate = 0.0;
    int64_t _timestamp = 0;

};

LibaomAv1Encoder::~LibaomAv1Encoder() {
    Release();
}

int32_t LibaomAv1Encoder::InitEncode(const webrtc::VideoCodec *codecSettings, const Settings &settings) {
    if (!codecSettings || codecSettings->width < 1 || codecSettings->height < 1 || codecSettings->maxFramerate < 1) {
        return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    Release();
    if (aom_codec_enc_config_default(aom_codec_av1_cx(), &_config, AOM_USAGE_REALTIME) != AOM_CODEC_OK) {
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    _config.g_w = codecSettings->width;
    _config.g_h = codecSettings->height;
    _config.g_threads = ThreadsCount(codecSettings->width, codecSettings->height, settings.number_of_cores);
    _config.g_timebase = {1, kTicksPerSecond};
    _config.g_pass = AOM_RC_ONE_PASS;
    _config.g_lag_in_frames = 0;
    _config.kf_mode = AOM_KF_DISABLED;
    _config.rc_end_usage = AOM_CBR;
    _config.rc_target_bitrate = codecSettings->startBitrate;
    _config.rc_dropframe_thresh = codecSettings->GetFrameDropEnabled() ? kDropFramesBelowBufferPercent : 0;
    _config.rc_min_quantizer = kMinQuantizer;
    _config.rc_undershoot_pct = 50;
    _config.rc_overshoot_pct = 50;
    _config.rc_buf_initial_sz = 600;
    _config.rc_buf_optimal_sz = 600;
    _config.rc_buf_sz = 1000;
    if (aom_codec_enc_init(&_context, aom_codec_av1_cx(), &_config, 0) != AOM_CODEC_OK) {
        return fail("init");
    }
    _initialized = true;
    for (const auto &[id, value] : kControls) {
        if (aom_codec_control(&_context, id, value) != AOM_CODEC_OK) {
            return fail("control");
        }
    }
    _svcController = webrtc::CreateScalabilityStructure(webrtc::ScalabilityMode::kL1T1);
    _framerate = codecSettings->maxFramerate;
    _timestamp = 0;
    RTC_LOG(LS_INFO) << "LibaomAv1Encoder: initialized " << _config.g_w << "x" << _config.g_h << ", "
                     << _config.rc_target_bitrate << " kbps, " << _config.g_threads << " threads, libaom "
                     << aom_codec_version_str();
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t LibaomAv1Encoder::RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback *callback) {
    _callback = callback;
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t LibaomAv1Encoder::Release() {
    if (_initialized) {
        aom_codec_destroy(&_context);
        _initialized = false;
    }
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t LibaomAv1Encoder::Encode(const webrtc::VideoFrame &frame, const std::vector<webrtc::VideoFrameType> *frameTypes) {
    if (!_initialized || !_callback) {
        return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    const webrtc::scoped_refptr<webrtc::I420BufferInterface> buffer = frame.video_frame_buffer()->ToI420();
    if (!buffer || buffer->width() != int(_config.g_w) || buffer->height() != int(_config.g_h)) {
        RTC_LOG(LS_ERROR) << "LibaomAv1Encoder: the frame is not I420 of the configured size";
        return WEBRTC_VIDEO_CODEC_ENCODER_FAILURE;
    }
    const bool keyRequested = frameTypes
        && std::count(frameTypes->begin(), frameTypes->end(), webrtc::VideoFrameType::kVideoFrameKey) > 0;
    auto layers = _svcController->NextFrameConfig(keyRequested);
    aom_image_t image = {};
    if (layers.empty() || !aom_img_wrap(&image, AOM_IMG_FMT_I420, buffer->width(), buffer->height(), 1, const_cast<uint8_t *>(buffer->DataY()))) {
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    auto &layer = layers.front();
    image.planes[AOM_PLANE_U] = const_cast<uint8_t *>(buffer->DataU());
    image.planes[AOM_PLANE_V] = const_cast<uint8_t *>(buffer->DataV());
    image.stride[AOM_PLANE_Y] = buffer->StrideY();
    image.stride[AOM_PLANE_U] = buffer->StrideU();
    image.stride[AOM_PLANE_V] = buffer->StrideV();

    // The frames' own timestamps would make libaom's rate control misbehave.
    const auto duration = static_cast<unsigned long>(kTicksPerSecond / _framerate);
    _timestamp += duration;
    if (aom_codec_encode(&_context, &image, _timestamp, duration, layer.IsKeyframe() ? AOM_EFLAG_FORCE_KF : 0) != AOM_CODEC_OK) {
        return fail("encode");
    }
    aom_codec_iter_t iterator = nullptr;
    const aom_codec_cx_pkt_t *packet = aom_codec_get_cx_data(&_context, &iterator);
    while (packet && (packet->kind != AOM_CODEC_CX_FRAME_PKT || !packet->data.frame.sz)) {
        packet = aom_codec_get_cx_data(&_context, &iterator);
    }
    if (!packet) {
        _callback->OnFrameDropped(frame.rtp_timestamp(), 0, true);
        return WEBRTC_VIDEO_CODEC_OK;
    }
    if (packet->data.frame.flags & AOM_FRAME_IS_KEY) {
        layer.Keyframe();
    }

    webrtc::EncodedImage encoded;
    encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(static_cast<const uint8_t *>(packet->data.frame.buf), packet->data.frame.sz));
    if (aom_codec_control(&_context, AOME_GET_LAST_QUANTIZER, &encoded.qp_) != AOM_CODEC_OK) {
        return fail("quantizer");
    }
    encoded._frameType = layer.IsKeyframe() ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
    encoded.SetRtpTimestamp(frame.rtp_timestamp());
    encoded.capture_time_ms_ = frame.render_time_ms();
    encoded.rotation_ = frame.rotation();
    encoded.SetColorSpace(frame.color_space());
    encoded.timing_.flags = webrtc::VideoSendTiming::kInvalid;
    encoded._encodedWidth = _config.g_w;
    encoded._encodedHeight = _config.g_h;

    webrtc::CodecSpecificInfo info;
    info.codecType = webrtc::kVideoCodecAV1;
    info.end_of_picture = true;
    info.scalability_mode = webrtc::ScalabilityMode::kL1T1;
    info.generic_frame_info = _svcController->OnEncodeDone(layer);
    if (layer.IsKeyframe() && info.generic_frame_info) {
        info.template_structure = _svcController->DependencyStructure();
        info.template_structure->resolutions = {webrtc::RenderResolution(int(_config.g_w), int(_config.g_h))};
    }
    _callback->OnEncodedImage(encoded, &info);
    return WEBRTC_VIDEO_CODEC_OK;
}

void LibaomAv1Encoder::SetRates(const RateControlParameters &parameters) {
    const uint32_t bitrate = parameters.bitrate.get_sum_kbps();
    if (!_initialized || bitrate == 0 || parameters.framerate_fps < 1.0) {
        return;
    }
    _framerate = parameters.framerate_fps;
    _config.rc_target_bitrate = bitrate;
    if (aom_codec_enc_config_set(&_context, &_config) != AOM_CODEC_OK) {
        fail("rate update");
    }
}

webrtc::VideoEncoder::EncoderInfo LibaomAv1Encoder::GetEncoderInfo() const {
    EncoderInfo info;
    info.supports_native_handle = false;
    info.implementation_name = "libaom";
    info.has_trusted_rate_controller = true;
    info.is_hardware_accelerated = false;
    info.preferred_pixel_formats = {webrtc::VideoFrameBuffer::Type::kI420};
    return info;
}

int32_t LibaomAv1Encoder::fail(const char *operation) {
    RTC_LOG(LS_ERROR) << "LibaomAv1Encoder: " << operation << " failed: " << aom_codec_error(&_context);
    Release();
    return WEBRTC_VIDEO_CODEC_ERROR;
}

} // namespace

std::unique_ptr<webrtc::VideoEncoder> CreateLibaomAv1Encoder() {
    return std::make_unique<LibaomAv1Encoder>();
}

} // namespace tgcalls

#endif
