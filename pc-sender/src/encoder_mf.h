#pragma once
#include "session.h"
#include "common.h"
#include "protocol.h"
#include <d3d11.h>
#include <functional>
#include <memory>
#include <string>

namespace ts {
struct AccessUnit { Bytes data; bool idr = false; };
class ParameterSets {
    Bytes sps_, pps_;
    unsigned lengthBytes_ = 4;
public:
    void SequenceHeader(View bytes);
    AccessUnit Normalize(View bytes);
};
using VideoSink = std::function<void(AccessUnit&&, uint32_t)>;
class Encoder {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Encoder(ID3D11Device*, UINT sourceWidth, UINT sourceHeight, StreamConfigPayload,
            bool strictHardware, VideoSink, const LogSink& log);
    ~Encoder();
    std::string Name() const;
    void ForceKeyframe();
    void SetBitrate(uint16_t kbps);
    void Encode(ID3D11Texture2D*, uint32_t timestamp);
    void Poll();
};
} // namespace ts
