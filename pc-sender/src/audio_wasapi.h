#pragma once
#include "session.h"
#include "protocol.h"
#include <functional>
#include <memory>

namespace ts {
class Audio {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit Audio(bool enabled, const LogSink& log);
    ~Audio();
    uint32_t Rate() const;
    void Poll(const std::function<void(View, uint32_t)>& sink);
};
} // namespace ts
