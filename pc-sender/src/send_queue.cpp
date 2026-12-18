#include "send_queue.h"
#include <algorithm>
#include <utility>

namespace ts {
PushResult SendQueue::Push(Type type, uint8_t flags, uint32_t timestamp, Bytes payload) {
    if (payload.size() > MaxPayload) throw std::length_error("TSUSB payload too large");
    Frame frame{{type, flags, timestamp, uint32_t(payload.size())}, std::move(payload)};
    Validate(frame.header);
    std::unique_lock lock(mutex_);
    if (stopped_) return {};
    bool requestIdr = false;
    switch (type) {
    case STREAM_CONFIG:
        // A priority config must never overtake media from the previous format.
        drops_.droppedVideo += video_;
        drops_.droppedAudio += media_.size() - video_;
        media_.clear();
        video_ = 0;
        needIdr_ = true;
        config_ = std::move(frame);
        break;
    case PING:
        ping_ = std::move(frame);
        break;
    case VIDEO_H264:
        if (video_ == MaxVideo) {
            // Abandon the entire stale GOP. Even already encoded deltas arriving
            // after ForceKeyframe still depend on the discarded references.
            std::erase_if(media_, [](const Frame& f) { return f.header.type == VIDEO_H264; });
            drops_.droppedVideo += video_;
            video_ = 0;
            needIdr_ = true;
            requestIdr = true;
        }
        if (needIdr_ && !(flags & FLAG_KEYFRAME)) {
            ++drops_.droppedVideo;
            return {false, requestIdr};
        }
        needIdr_ = false;
        media_.push_back(std::move(frame));
        ++video_;
        break;
    case AUDIO_OPUS:
        if (media_.size() - video_ == MaxAudio) {
            auto oldest = std::find_if(media_.begin(), media_.end(),
                [](const Frame& f) { return f.header.type == AUDIO_OPUS; });
            media_.erase(oldest);
            ++drops_.droppedAudio;
        }
        media_.push_back(std::move(frame));
        break;
    default:
        throw std::invalid_argument("Not an outbound TSUSB frame");
    }
    lock.unlock();
    ready_.notify_one();
    return {true, requestIdr};
}

std::optional<Frame> SendQueue::WaitPop() {
    std::unique_lock lock(mutex_);
    ready_.wait(lock, [&] { return stopped_ || config_ || ping_ || !media_.empty(); });
    if (stopped_) return {};
    if (config_) return std::exchange(config_, std::nullopt);
    if (ping_) return std::exchange(ping_, std::nullopt);
    Frame frame = std::move(media_.front());
    media_.pop_front();
    if (frame.header.type == VIDEO_H264) --video_;
    return frame;
}

Drops SendQueue::TakeDrops() {
    std::lock_guard lock(mutex_);
    return std::exchange(drops_, Drops{});
}

void SendQueue::Stop() {
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    ready_.notify_all();
}
} // namespace ts
