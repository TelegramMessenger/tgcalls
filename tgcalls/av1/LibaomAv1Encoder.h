#ifndef TGCALLS_AV1_LIBAOMAV1ENCODER_H
#define TGCALLS_AV1_LIBAOMAV1ENCODER_H

#include <memory>

#include "api/video_codecs/video_encoder.h"

namespace tgcalls {

std::unique_ptr<webrtc::VideoEncoder> CreateLibaomAv1Encoder();

} // namespace tgcalls

#endif
