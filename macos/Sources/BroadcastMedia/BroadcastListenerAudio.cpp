#include "BroadcastListenerAudio.h"

#include "BroadcastAudioCore.h"
#include "BroadcastMediaIO.h"

#include "rtc_base/base64.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
}

#include <opus_multistream.h>

#include <algorithm>
#include <bitset>
#include <climits>
#include <cstdint>
#include <optional>
#include <set>
#include <sstream>

// A port of the engine's AudioStreamingPart, AudioStreamingPartInternal and AudioStreamingPartPersistentDecoder
// (their test-only copy: Tests/EngineReference/), keeping their decisions so the output matches the engine's sample for sample. The
// engine's decoder was FFmpeg's libopus wrapper, which an FFmpeg build may lack (its native Opus decoder orders 3 to 8 channels
// differently and gives other samples), so the packets go to libopus set up as that wrapper does, and are trimmed as FFmpeg's
// decode layer trims them. Differences: a channel id the stream does not have reads as unmapped (the engine read past its buffer),
// at most a part's first second is read (what the core keeps of a segment), a part larger than a listener downloads (128 KiB) is
// refused, and one whose map names more ssrcs than the core keeps of a segment (32) has no audio.

namespace broadcast_media {

namespace {

constexpr int kFrameSamples = 480;
constexpr int kMaxChannels = 8;
constexpr size_t kMaxPartSize = 128 * 1024;
constexpr int kMaxSamples = (int)broadcast_audio::Core::kSampleRate;
constexpr int kMaxFrames = kMaxSamples / kFrameSamples;
// libavcodec/libopusdec.c: OPUS_HEAD_SIZE and MAX_FRAME_SIZE.
constexpr int kOpusHeadSize = 19;
constexpr int kMaxPacketSamples = 960 * 6;
// libavcodec/vorbis_data.c ff_vorbis_channel_layout_offsets, by which the libopus wrapper reorders 3 to 8 channels.
constexpr uint8_t kVorbisChannelLayoutOffsets[kMaxChannels][kMaxChannels] = {
    { 0 },
    { 0, 1 },
    { 0, 2, 1 },
    { 0, 1, 2, 3 },
    { 0, 2, 1, 3, 4 },
    { 0, 2, 1, 5, 3, 4 },
    { 0, 2, 1, 6, 5, 3, 4 },
    { 0, 2, 1, 7, 5, 6, 3, 4 },
};

struct ChannelUpdate {
    int32_t frameIndex = 0;
    int32_t channelId = 0;
    uint32_t ssrc = 0;
};

std::optional<uint32_t> readUInt32(std::string const &data, size_t &offset) {
    if (offset + 4 > data.size()) {
        return std::nullopt;
    }
    uint32_t value = 0;
    for (int i = 0; i < 4; i++) {
        value |= (uint32_t)(uint8_t)data[offset + (size_t)i] << (8 * i);
    }
    offset += 4;
    return value;
}

// int32 channels, int32 count, count × {int32 frameIndex, int32 channelId, int32 ssrc}; any short read drops them all.
std::vector<ChannelUpdate> parseChannelUpdates(std::string const &data) {
    size_t offset = 0;
    if (!readUInt32(data, offset)) {
        return {};
    }
    const auto count = readUInt32(data, offset);
    if (!count || *count > (data.size() - offset) / 12) {
        return {};
    }
    std::vector<ChannelUpdate> result;
    result.reserve(*count);
    for (uint32_t i = 0; i < *count; i++) {
        const auto frameIndex = readUInt32(data, offset);
        const auto channelId = readUInt32(data, offset);
        const auto ssrc = readUInt32(data, offset);
        if (!frameIndex || !channelId || !ssrc) {
            return {};
        }
        result.push_back(ChannelUpdate{(int32_t)*frameIndex, (int32_t)*channelId, *ssrc});
    }
    return result;
}

uint32_t stringToUInt32(std::string const &string) {
    std::stringstream stream(string);
    uint32_t value = 0;
    stream >> value;
    return value;
}

std::vector<std::string> splitString(std::string const &string, char delimiter) {
    std::vector<std::string> result;
    std::istringstream stream(string);
    std::string item;
    while (std::getline(stream, item, delimiter)) {
        result.push_back(item);
    }
    return result;
}

// The stream's duration in milliseconds, rounded down; 0 when it is unknown or does not fit.
int streamDurationMs(AVStream const *stream) {
    if (stream->duration <= 0 || stream->time_base.den <= 0) {
        return 0;
    }
    const int64_t durationMs = av_rescale_rnd(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den, AV_ROUND_DOWN);
    return (durationMs >= 0 && durationMs <= INT_MAX) ? (int)durationMs : 0;
}

// The part opened for reading: its Ogg demuxer over a copy of the bytes, the first audio stream and its metadata.
class OpenedPart {
public:
    static std::unique_ptr<OpenedPart> open(const uint8_t *data, size_t size) {
        if (!data || size == 0 || size > kMaxPartSize) {
            return nullptr;
        }
        auto part = std::unique_ptr<OpenedPart>(new OpenedPart(data, size));
        if (!part->_format || part->streamIndex < 0) {
            return nullptr;
        }
        return part;
    }

    ~OpenedPart() {
        if (_format) {
            avformat_close_input(&_format);
        }
    }

    AVFormatContext *format() const {
        return _format;
    }

    AVCodecParameters const *codecParameters() const {
        return _format->streams[streamIndex]->codecpar;
    }

    int streamIndex = -1;
    int durationMs = 0;
    std::vector<ChannelUpdate> updates;
    // Endpoint → ACTIVE_MASK bit.
    std::map<std::string, int32_t> endpointBits;

private:
    OpenedPart(const uint8_t *data, size_t size) :
    _io(data, size) {
        const AVInputFormat *inputFormat = av_find_input_format("ogg");
        if (!inputFormat || !_io.context()) {
            return;
        }
        _format = avformat_alloc_context();
        if (!_format) {
            return;
        }
        _format->pb = _io.context();
        // The Ogg demuxer reads the headers, the comments and the length here; probing the stream would decode it.
        if (avformat_open_input(&_format, "", inputFormat, nullptr) < 0) {
            // avformat_open_input frees the context on failure.
            _format = nullptr;
            return;
        }
        for (unsigned int i = 0; i < _format->nb_streams; i++) {
            AVStream *stream = _format->streams[i];
            if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
                continue;
            }
            streamIndex = (int)i;
            durationMs = streamDurationMs(stream);
            readMetadata(stream->metadata);
            break;
        }
    }

    void readMetadata(AVDictionary *metadata) {
        if (!metadata) {
            return;
        }
        AVDictionaryEntry *entry = av_dict_get(metadata, "TG_META", nullptr, 0);
        if (entry && entry->value) {
            std::optional<std::string> decoded = webrtc::Base64Decode(entry->value, webrtc::Base64DecodeOptions::kForgiving);
            if (decoded && !decoded->empty()) {
                updates = parseChannelUpdates(*decoded);
            }
        }
        uint32_t mask = 0;
        entry = av_dict_get(metadata, "ACTIVE_MASK", nullptr, 0);
        if (entry && entry->value) {
            mask = stringToUInt32(entry->value);
        }
        std::vector<std::string> endpoints;
        entry = av_dict_get(metadata, "ENDPOINTS", nullptr, 0);
        if (entry && entry->value) {
            endpoints = splitString(entry->value, ' ');
        }
        const std::bitset<32> bits(mask);
        if (bits.count() == endpoints.size()) {
            size_t index = 0;
            for (size_t bit = 0; bit < bits.size(); bit++) {
                if (bits[bit]) {
                    endpointBits.insert(std::make_pair(endpoints[index], (int32_t)bit));
                    index++;
                }
            }
        }
    }

    MemoryIO _io;
    AVFormatContext *_format = nullptr;
};

// One part's Opus decoder: a fresh one per part, as the old engine's MediaSegment carried its own (its
// StreamingMediaContext); the engine's persistent decoder serves only unified AAC.
struct ListenerAudioCodec {
    OpusMSDecoder *decoder = nullptr;
    int channels = 0;
    int preSkip = 0;

    ~ListenerAudioCodec() {
        if (decoder) {
            opus_multistream_decoder_destroy(decoder);
        }
    }

    // libopus_decode_init() from the stream's OpusHead (the whole header packet), for 1 to 8 channels.
    bool open(AVCodecParameters const *parameters) {
        if (parameters->codec_id != AV_CODEC_ID_OPUS || !parameters->extradata || parameters->extradata_size < kOpusHeadSize) {
            return false;
        }
        const uint8_t *head = parameters->extradata;
        channels = head[9];
        if (channels < 1 || channels > kMaxChannels) {
            return false;
        }
        preSkip = AV_RL16(head + 10);
        const int gain = (int16_t)AV_RL16(head + 16);
        const int channelMap = head[18];
        int streams = 1;
        int coupled = channels > 1 ? 1 : 0;
        uint8_t mapping[kMaxChannels] = { 0, 1 };
        const uint8_t *table = mapping;
        if (parameters->extradata_size >= kOpusHeadSize + 2 + channels) {
            streams = head[kOpusHeadSize];
            coupled = head[kOpusHeadSize + 1];
            table = head + kOpusHeadSize + 2;
        } else if (channels > 2 || channelMap != 0) {
            return false;
        }
        // libopus allocates by the stream counts, which may name more coded channels than there are outputs.
        if (streams + coupled > kMaxChannels) {
            return false;
        }
        if (channels > 2) {
            for (int i = 0; i < channels; i++) {
                mapping[i] = table[kVorbisChannelLayoutOffsets[channels - 1][i]];
            }
            table = mapping;
        }
        int error = OPUS_OK;
        decoder = opus_multistream_decoder_create((opus_int32)broadcast_audio::Core::kSampleRate, channels, streams, coupled, table, &error);
        return decoder && opus_multistream_decoder_ctl(decoder, OPUS_SET_GAIN(gain)) == OPUS_OK;
    }
};

// Interleaved PCM in 10 ms reads, as AudioStreamingPartInternal::readPcm gives it.
class PcmReader {
public:
    PcmReader(OpenedPart &part, ListenerAudioCodec &codec) :
    _part(part),
    _codec(codec),
    _skip(codec.preSkip),
    _decodeLimit(kMaxSamples + codec.preSkip) {
        _packet = av_packet_alloc();
        _buffer.resize((size_t)(kMaxPacketSamples * codec.channels));
    }

    ~PcmReader() {
        av_packet_free(&_packet);
    }

    struct Result {
        int samples = 0;
        int channels = 0;
    };

    Result read(std::vector<int16_t> &out) {
        if (_readToEnd || !_packet) {
            return Result();
        }
        Result result;
        const int channels = _codec.channels;
        if (out.size() != (size_t)(kFrameSamples * channels)) {
            out.resize((size_t)(kFrameSamples * channels));
        }
        while (result.samples < kFrameSamples) {
            if (_bufferOffset >= _bufferSize) {
                fill();
                if (_bufferOffset >= _bufferSize) {
                    break;
                }
            }
            const int count = std::min(_bufferSize - _bufferOffset, kFrameSamples - result.samples);
            std::copy(_buffer.begin() + _bufferOffset * channels, _buffer.begin() + (_bufferOffset + count) * channels, out.begin() + result.samples * channels);
            _bufferOffset += count;
            result.samples += count;
        }
        result.channels = channels;
        return result;
    }

private:
    // libopus_decode() of the stream's next packets, trimmed as the decode layer's discard_samples() trims them, until
    // one leaves samples. A packet that fails to decode ends the part, and so does the decode limit: one second past
    // the pre-skip, however much of it the trimming drops.
    void fill() {
        _bufferSize = 0;
        _bufferOffset = 0;
        while (!_readToEnd) {
            if (_decoded >= _decodeLimit || av_read_frame(_part.format(), _packet) < 0) {
                _readToEnd = true;
                return;
            }
            if (_packet->stream_index != _part.streamIndex || _packet->size <= 0) {
                av_packet_unref(_packet);
                continue;
            }
            const int samples = opus_multistream_decode(_codec.decoder, _packet->data, _packet->size, _buffer.data(), kMaxPacketSamples, 0);
            if (samples < 0) {
                av_packet_unref(_packet);
                _readToEnd = true;
                return;
            }
            _decoded += samples;
            uint32_t padding = 0;
            size_t sideSize = 0;
            const uint8_t *side = av_packet_get_side_data(_packet, AV_PKT_DATA_SKIP_SAMPLES, &sideSize);
            if (side && sideSize >= 10) {
                _skip = std::max<int>(0, (int32_t)AV_RL32(side));
                padding = AV_RL32(side + 4);
            }
            const bool discard = (_packet->flags & AV_PKT_FLAG_DISCARD) != 0;
            av_packet_unref(_packet);
            if (discard) {
                _skip = std::max(0, _skip - samples);
                continue;
            }
            const int start = std::min(_skip, samples);
            _skip -= start;
            int end = samples;
            if (padding > 0 && padding <= (uint32_t)(samples - start)) {
                end -= (int)padding;
            }
            if (start < end) {
                _bufferOffset = start;
                _bufferSize = end;
                return;
            }
        }
    }

    OpenedPart &_part;
    ListenerAudioCodec &_codec;
    AVPacket *_packet = nullptr;
    std::vector<int16_t> _buffer;
    int _bufferSize = 0;
    int _bufferOffset = 0;
    // The decode layer's skip_samples: the pre-skip, then what a packet's skip side data sets.
    int _skip = 0;
    int _decoded = 0;
    int _decodeLimit = 0;
    bool _readToEnd = false;
};

struct Mapping {
    uint32_t ssrc = 0;
    int32_t channel = 0;
};

// AudioStreamingPartState::updateCurrentMapping.
void updateMapping(std::vector<Mapping> &mapping, uint32_t ssrc, int32_t channel) {
    for (int i = (int)mapping.size() - 1; i >= 0; i--) {
        Mapping const &entry = mapping[(size_t)i];
        if (entry.ssrc == ssrc && entry.channel == channel) {
            return;
        } else if (entry.ssrc == ssrc || entry.channel == channel) {
            mapping.erase(mapping.begin() + i);
        }
    }
    mapping.push_back(Mapping{ssrc, channel});
}

std::optional<int32_t> mappedChannel(std::vector<Mapping> const &mapping, uint32_t ssrc) {
    for (auto const &entry : mapping) {
        if (entry.ssrc == ssrc) {
            return entry.channel;
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<ListenerAudioInfo> readListenerAudioInfo(const uint8_t *data, size_t size) {
    const auto part = OpenedPart::open(data, size);
    if (!part) {
        return std::nullopt;
    }
    ListenerAudioInfo info;
    // The engine never sets a part's remaining time when the part has no channel map (AudioStreamingPart's constructor).
    info.durationMs = part->updates.empty() ? 0 : part->durationMs;
    for (auto const &it : part->endpointBits) {
        info.videoChannels[it.first] = it.second + 1;
    }
    return info;
}

std::optional<DecodedListenerAudio> decodeListenerAudio(const uint8_t *data, size_t size) {
    const auto part = OpenedPart::open(data, size);
    if (!part) {
        return std::nullopt;
    }
    DecodedListenerAudio result;
    // The engine reads nothing from a part without a channel map, and reports no audio length for it.
    if (part->updates.empty()) {
        return result;
    }
    result.durationMs = part->durationMs;

    std::set<uint32_t> ssrcs;
    for (auto const &update : part->updates) {
        ssrcs.insert(update.ssrc);
        if (ssrcs.size() > broadcast_audio::Core::kMaxChannelsPerSegment) {
            return result;
        }
    }
    struct Accumulated {
        std::vector<int16_t> samples;
        size_t first = SIZE_MAX;
        size_t end = 0;
    };
    std::map<uint32_t, Accumulated> accumulated;
    for (uint32_t ssrc : ssrcs) {
        accumulated[ssrc];
    }

    ListenerAudioCodec codec;
    if (!codec.open(part->codecParameters())) {
        return result;
    }
    PcmReader reader(*part, codec);
    std::vector<Mapping> mapping;
    std::vector<int16_t> pcm;
    int frameIndex = 0;
    size_t position = 0;
    while (frameIndex < kMaxFrames) {
        for (auto const &update : part->updates) {
            if (update.frameIndex == frameIndex) {
                updateMapping(mapping, update.ssrc, update.channelId);
            }
        }
        const auto read = reader.read(pcm);
        if (read.samples <= 0) {
            break;
        }
        for (auto &it : accumulated) {
            Accumulated &entry = it.second;
            entry.samples.resize(position + (size_t)read.samples, 0);
            const auto channel = mappedChannel(mapping, it.first);
            if (!channel || *channel < 0 || *channel >= read.channels) {
                continue;
            }
            for (int j = 0; j < read.samples; j++) {
                entry.samples[position + (size_t)j] = pcm[(size_t)(*channel + j * read.channels)];
            }
            entry.first = std::min(entry.first, position);
            entry.end = position + (size_t)read.samples;
        }
        position += (size_t)read.samples;
        frameIndex++;
    }

    for (auto &it : accumulated) {
        Accumulated &entry = it.second;
        if (entry.first == SIZE_MAX) {
            continue;
        }
        SsrcAudio audio;
        audio.ssrc = it.first;
        audio.startSample = entry.first;
        audio.samples.assign(entry.samples.begin() + (long)entry.first, entry.samples.begin() + (long)entry.end);
        result.ssrcs.push_back(std::move(audio));
    }
    return result;
}

bool enqueueListenerAudio(broadcast_audio::Core &core, int64_t timestampMs, DecodedListenerAudio const &audio) {
    std::vector<broadcast_audio::ChannelSamples> entries;
    entries.reserve(audio.ssrcs.size());
    for (auto const &ssrc : audio.ssrcs) {
        broadcast_audio::ChannelSamples entry;
        entry.ssrc = ssrc.ssrc;
        entry.samples = ssrc.samples.data();
        entry.count = ssrc.samples.size();
        entry.startSample = ssrc.startSample;
        entries.push_back(entry);
    }
    return core.enqueueSegment(timestampMs, entries.data(), entries.size());
}

} // namespace broadcast_media
