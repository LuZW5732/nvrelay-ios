#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace ts {
using Bytes = std::vector<uint8_t>;
using View = std::span<const uint8_t>;
constexpr uint16_t Magic = 0x5453;
constexpr uint8_t Version = 1, FLAG_KEYFRAME = 1;
constexpr uint32_t MaxPayload = 8u << 20;

enum Type : uint8_t {
    VIDEO_H264 = 1, AUDIO_OPUS = 2, STREAM_CONFIG = 3, PING = 4,
    FORCE_IDR = 0x10, PONG = 0x11, SET_BITRATE = 0x12
};
struct Header {
    Type type;
    uint8_t flags;
    uint32_t timestamp_us, payload_len;
    bool operator==(const Header&) const = default;
};
struct Frame { Header header; Bytes payload; };
struct StreamConfigPayload {
    uint16_t width, height, fps, video_bitrate_kbps;
    uint32_t audio_sample_rate;
    bool operator==(const StreamConfigPayload&) const = default;
};

inline void Put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
inline void Put32(uint8_t* p, uint32_t v) {
    Put16(p, uint16_t(v >> 16));
    Put16(p + 2, uint16_t(v));
}
inline uint16_t Get16(const uint8_t* p) {
    return uint16_t((p[0] << 8) | p[1]);
}
inline uint32_t Get32(const uint8_t* p) {
    return (uint32_t(Get16(p)) << 16) | Get16(p + 2);
}
inline void Validate(Header h) {
    if (h.payload_len > MaxPayload || (h.flags && (h.type != VIDEO_H264 || h.flags != FLAG_KEYFRAME)))
        throw std::invalid_argument("Invalid TSUSB flags or length");
    switch (h.type) {
    case VIDEO_H264: case AUDIO_OPUS: return;
    case STREAM_CONFIG: if (h.payload_len == 12) return; break;
    case PING: case PONG: case FORCE_IDR: if (!h.payload_len) return; break;
    case SET_BITRATE: if (h.payload_len == 4) return; break;
    }
    throw std::invalid_argument("Unknown TSUSB frame type or wrong payload size");
}
inline std::array<uint8_t, 16> EncodeHeader(Header h) {
    Validate(h);
    std::array<uint8_t, 16> b{};
    Put16(b.data(), Magic);
    b[2] = Version;
    b[3] = h.type;
    b[4] = h.flags;
    Put32(b.data() + 8, h.timestamp_us);
    Put32(b.data() + 12, h.payload_len);
    return b;
}
inline Header DecodeHeader(View b) {
    if (b.size() != 16 || Get16(b.data()) != Magic || b[2] != Version || b[5] || b[6] || b[7])
        throw std::invalid_argument("Invalid TSUSB header");
    Header h{Type(b[3]), b[4], Get32(b.data()+8), Get32(b.data()+12)};
    Validate(h);
    return h;
}
inline std::array<uint8_t, 12> EncodeConfig(StreamConfigPayload c) {
    std::array<uint8_t, 12> b{};
    Put16(b.data(), c.width);
    Put16(b.data()+2, c.height);
    Put16(b.data()+4, c.fps);
    Put16(b.data()+6, c.video_bitrate_kbps);
    Put32(b.data()+8, c.audio_sample_rate);
    return b;
}
inline StreamConfigPayload DecodeConfig(View b) {
    if (b.size() != 12) throw std::invalid_argument("Invalid STREAM_CONFIG size");
    return {Get16(b.data()), Get16(b.data()+2), Get16(b.data()+4),
            Get16(b.data()+6), Get32(b.data()+8)};
}
} // namespace ts
