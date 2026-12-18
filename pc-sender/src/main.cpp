#include "session.h"
#include <windows.h>
#include <atomic>
#include <iomanip>
#include <iostream>
#include <exception>

namespace {
using namespace ts;
std::atomic_bool stopping{};
BOOL WINAPI Stop(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    stopping = true;
    return TRUE;
}
} // namespace

int main(int argc, char** argv) {
    try {
        auto options = ParseOptions(argc, argv);
        if (options.help) {
            std::cout << "ts6usb-sender [--usbmux | --tcp host:port] [--port 12345] [--udid serial]\n"
                "  [--monitor 0] [--width 0] [--height 0] (0 = native) [--fps 60] [--bitrate 6000] (kbps)\n"
                "  [--no-audio] [--strict-hw] [--list-devices | --dry-run seconds]\n"
                "  --strict-hw  Require hardware H.264 with D3D11 input (no CPU or software fallback)\n";
            return 0;
        }
        SetConsoleCtrlHandler(Stop, TRUE);
        RunSession(options, stopping, [&](const std::string& line) {
            (options.list ? std::cout : std::cerr) << line << '\n';
        }, [](const LiveStats& stats) {
            if (stats.encoder.empty()) return;
            std::cout << std::fixed << std::setprecision(1) << stats.encoder
                      << " | " << stats.width << 'x' << stats.height << " | "
                      << stats.fps << " FPS | " << stats.kbps
                      << " kbps | " << stats.idr << " IDR | " << stats.opus << " Opus";
            if (stats.droppedVideo || stats.droppedAudio)
                std::cout << " | dropped " << stats.droppedVideo << " video, " << stats.droppedAudio << " audio";
            std::cout << '\n' << std::flush;
        });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
