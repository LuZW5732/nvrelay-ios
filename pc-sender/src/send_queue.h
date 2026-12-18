#pragma once
#include "protocol.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>

namespace ts {
struct PushResult { bool accepted{}, needKeyframe{}; };
struct Drops { uint64_t droppedVideo{}, droppedAudio{}; };

// Single producer, single writer. Push never waits for space or socket I/O.
class SendQueue {
public:
    static constexpr unsigned MaxVideo = 8, MaxAudio = 16;
    PushResult Push(Type type, uint8_t flags, uint32_t timestamp, Bytes payload = {});
    // Control first, then interleaved media in enqueue order. Stop aborts pending work.
    std::optional<Frame> WaitPop();
    Drops TakeDrops(); // since previous call
    void Stop();
private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::optional<Frame> config_, ping_;
    std::deque<Frame> media_;
    unsigned video_ = 0;
    bool needIdr_ = false, stopped_ = false;
    Drops drops_;
};
} // namespace ts
