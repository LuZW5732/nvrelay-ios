#include "session.h"
#include <charconv>
#include <stdexcept>
#include <string_view>

namespace ts {
namespace {
uint16_t Number(std::string_view arg, unsigned min = 1, unsigned max = 65535) {
    unsigned v{};
    auto end = arg.data()+arg.size();
    auto [p, ec] = std::from_chars(arg.data(), end, v);
    if (ec != std::errc{} || p != end || v < min || v > max)
        throw std::invalid_argument("Invalid numeric argument: " + std::string(arg));
    return uint16_t(v);
}
} // namespace

Options ParseOptions(int argc, const char* const* argv) {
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
        else if (a == "--strict-hw") o.strictHardware = true;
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
} // namespace ts
