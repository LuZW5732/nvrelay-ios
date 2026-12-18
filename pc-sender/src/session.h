#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ts {
enum class AudioMode : uint8_t { ExcludeApp, IncludeApp, SystemAll, Off };

struct Options {
    std::string host, serial;
    uint16_t tcpPort = 0, port = 12345, width = 0, height = 0, fps = 60, kbps = 6000;
    unsigned monitor = 0, seconds = 0;
    AudioMode audioMode = AudioMode::ExcludeApp;
    std::string audioTarget = "TeamSpeak.exe";
    bool list = false, listAudioApps = false, help = false;
    bool strictHardware = false;
};
Options ParseOptions(int argc, const char* const* argv);
bool ValidAudioTarget(const std::string& target);

struct MonitorInfo {
    unsigned index;
    std::string name;
    unsigned width, height;
    std::string adapter;
};
// Primary first, in the same order as Desktop capture.
std::vector<MonitorInfo> ListMonitors();

struct LiveStats {
    std::string state, encoder;
    uint16_t width{}, height{};
    double fps{}, kbps{};
    uint64_t idr{}, opus{};
    bool connected{};
    uint64_t droppedVideo{}, droppedAudio{};
};
using LogSink = std::function<void(const std::string&)>;
using StatsSink = std::function<void(const LiveStats&)>;

// Synchronous. Callbacks run on this thread, text is UTF-8, errors throw.
// State changes have no encoder. Periodic samples report encoded output
// and queue drops separately, both per interval.
void RunSession(const Options& opt, std::atomic_bool& stopFlag, LogSink onLog, StatsSink onStats);
} // namespace ts
