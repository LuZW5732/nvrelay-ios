#include "session.h"
#include <windows.h>
#include <atomic>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ts;
std::atomic_bool stopping{};
BOOL WINAPI Stop(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    stopping = true;
    return TRUE;
}
uint16_t Number(std::string_view arg, unsigned min = 1, unsigned max = 65535) {
    unsigned v{};
    auto end = arg.data()+arg.size();
    auto [p, ec] = std::from_chars(arg.data(), end, v);
    if (ec != std::errc{} || p != end || v < min || v > max)
        throw std::invalid_argument("Invalid numeric argument: " + std::string(arg));
    return uint16_t(v);
}
Options Parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (++i == argc) throw std::invalid_argument("Missing value for " + a);
            return argv[i];
        };
        if (a == "--tcp") {
            auto s = next();
            auto pos = s.rfind(':');
            if (!pos || pos == std::string::npos) throw std::invalid_argument("Expected host:port");
            o.host = s.substr(0,pos);
            if (o.host.starts_with('[') && o.host.ends_with(']')) o.host = o.host.substr(1,pos-2);
            if (o.host.empty()) throw std::invalid_argument("Empty TCP host");
            o.tcpPort = Number(s.substr(pos+1));
        } else if (a == "--usbmux") o.host.clear();
        else if (a == "--port") o.port = Number(next());
        else if (a == "--udid") o.serial = next();
        else if (a == "--monitor") o.monitor = Number(next(), 0);
        else if (a == "--width") o.width = Number(next(), 0, 16384);
        else if (a == "--height") o.height = Number(next(), 0, 16384);
        else if (a == "--fps") o.fps = Number(next(), 1, 240);
        else if (a == "--bitrate") o.kbps = Number(next());
        else if (a == "--no-audio") o.audio = false;
        else if (a == "--list-devices") o.list = true;
        else if (a == "--dry-run") o.seconds = Number(next());
        else if (a == "--help" || a == "-h") o.help = true;
        else throw std::invalid_argument("Unknown argument: " + a);
    }
    if ((o.width | o.height) & 1) throw std::invalid_argument("NV12 requires even dimensions");
    if (o.list && o.seconds) throw std::invalid_argument("Select either --list-devices or --dry-run");
    return o;
}

} // namespace

int main(int argc, char** argv) {
    try {
        auto options = Parse(argc, argv);
        if (options.help) {
            std::cout << "ts6usb-sender [--usbmux | --tcp host:port] [--port 12345] [--udid serial]\n"
                "  [--monitor 0] [--width 0] [--height 0] (0 = native) [--fps 60] [--bitrate 6000] (kbps)\n"
                "  [--no-audio] [--list-devices | --dry-run seconds]\n";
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
                      << " kbps | " << stats.idr << " IDR | " << stats.opus << " Opus\n" << std::flush;
        });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
