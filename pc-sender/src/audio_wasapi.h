#pragma once
#include "session.h"
#include "protocol.h"
#include <functional>
#include <memory>
#include <string_view>

namespace ts {
struct AudioAppInfo {
    uint32_t pid;
    std::string exe;
    std::string title;
    bool hasAudioSession;
};
// UTF-8. Safe to call with or without a COM apartment.
std::vector<AudioAppInfo> ListAudioApps();
// Exact PID or case-insensitive basename, then TS aliases and substring.
// Returns zero if no candidate matches. Input order breaks ties.
uint32_t MatchAudioTarget(std::string_view target, std::span<const AudioAppInfo> apps);

class Audio {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Audio(AudioMode mode, const std::string& target, const LogSink& log);
    ~Audio();
    uint32_t Rate() const;
    void Poll(const std::function<void(View, uint32_t)>& sink);
};
} // namespace ts
