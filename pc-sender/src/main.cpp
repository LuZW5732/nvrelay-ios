#include "audio_wasapi.h"
#include "capture_dxgi.h"
#include "encoder_mf.h"
#include "usbmux.h"
#include <mfapi.h>
#include <mmsystem.h>
#include <atomic>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <thread>

namespace {
using namespace ts;
using namespace std::chrono_literals;
std::atomic_bool stopping{};
BOOL WINAPI Stop(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    stopping = true;
    return TRUE;
}
struct Options {
    std::string host, serial;
    uint16_t tcpPort = 0, port = 12345, width = 0, height = 0, fps = 60, kbps = 6000;
    unsigned monitor = 0, seconds = 0;
    bool audio = true, list = false, help = false;
};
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

struct Controls {
    Connection* socket;
    std::atomic_bool disconnected{}, idr{};
    std::atomic_uint32_t bitrate{};
    std::jthread reader;
    explicit Controls(Connection* s) : socket(s) {
        if (!s) return;
        reader = std::jthread([this] {
            try {
                for (;;) {
                    auto f = socket->RecvFrame();
                    switch (f.header.type) {
                    case FORCE_IDR: idr = true; break;
                    case SET_BITRATE: bitrate = Get32(f.payload.data()); break;
                    case PONG: break;
                    default: throw std::runtime_error("Unexpected back-channel frame");
                    }
                }
            } catch (const std::exception&) { disconnected = true; }
        });
    }
    ~Controls() { if (socket) socket->Shutdown(); } // jthread joins before socket destruction
    void Send(Type type, uint8_t flags, uint32_t time, View data = {}) {
        if (!socket) return;
        try { socket->SendFrame(type, flags, time, data); }
        catch (const std::exception& e) {
            disconnected = true;
            std::cerr << e.what() << '\n';
        }
    }
};

void Stream(const Options& o, Desktop& desktop, Connection* socket) {
    Controls control(socket);
    Audio audio(o.audio);
    std::unique_ptr<Encoder> encoder;
    UINT sourceWidth = 0, sourceHeight = 0;
    StreamConfigPayload config{0,0,o.fps,o.kbps,audio.Rate()};
    bool started = false;
    uint64_t frames = 0, bytes = 0, keys = 0, packets = 0, totalFrames = 0;
    auto start = Clock::now(), last = start, next = start, ping = start;
    auto interval = std::chrono::nanoseconds(1000000000 / o.fps);
    auto video = [&](const AccessUnit& au, uint32_t time) {
        if (!started && !au.idr) return;
        started = true;
        control.Send(VIDEO_H264, au.idr ? FLAG_KEYFRAME : 0, time, au.data);
        ++frames;
        ++totalFrames;
        keys += au.idr;
        bytes += au.data.size();
    };
    auto status = [&](Clock::time_point now) {
        double seconds = std::chrono::duration<double>(now-last).count();
        if (seconds <= 0) return;
        std::cout << std::fixed << std::setprecision(1) << (encoder ? encoder->Name() : "Waiting for desktop")
                  << " | " << config.width << 'x' << config.height << " | "
                  << double(frames)/seconds << " FPS | " << double(bytes)*0.008/seconds
                  << " kbps | " << keys << " IDR | " << packets << " Opus\n" << std::flush;
        frames = bytes = keys = packets = 0;
        last = now;
    };
    while (!stopping && !control.disconnected) {
        auto now = Clock::now();
        if (o.seconds && now-start >= std::chrono::seconds(o.seconds)) {
            status(now);
            if (!totalFrames) throw std::runtime_error("Dry run produced no decodable video");
            return;
        }
        if (now >= next) {
            next += interval;
            if (next <= now) next = now + interval;
            if (auto texture = desktop.Capture()) {
                auto timestamp = Timestamp();
                D3D11_TEXTURE2D_DESC d{};
                texture->GetDesc(&d);
                if (!encoder || sourceWidth != d.Width || sourceHeight != d.Height) {
                    encoder.reset();
                    started = false;
                    sourceWidth = d.Width;
                    sourceHeight = d.Height;
                    config.width = o.width ? o.width : uint16_t(d.Width & ~1u);
                    config.height = o.height ? o.height : uint16_t(d.Height & ~1u);
                    control.Send(STREAM_CONFIG, 0, timestamp, EncodeConfig(config));
                    encoder = std::make_unique<Encoder>(desktop.Device(), d.Width, d.Height, config, video);
                    encoder->ForceKeyframe();
                    ping = Clock::now();
                }
                if (auto rate = control.bitrate.exchange(0); rate && rate <= 65535) {
                    encoder->SetBitrate(uint16_t(rate));
                    config.video_bitrate_kbps = uint16_t(rate);
                }
                if (control.idr.exchange(false)) encoder->ForceKeyframe();
                encoder->Encode(texture, timestamp);
            }
        }
        if (encoder) encoder->Poll();
        audio.Poll([&](View packet, uint32_t time) {
            if (started) {
                control.Send(AUDIO_OPUS, 0, time, packet);
                ++packets;
            }
        });
        if (started && socket && now-ping >= 2s) {
            control.Send(PING, 0, Timestamp());
            ping = now;
        }
        if (now-last >= 2s) status(now);
        std::this_thread::sleep_for(1ms);
    }
}

void Run(const Options& o) {
    if (o.list) {
        auto devices = ListDevices();
        if (devices.empty()) std::cout << "No USB iOS devices\n";
        for (auto& d : devices) std::cout << d.id << '\t' << d.serial << '\n';
        return;
    }
    HR(MFStartup(MF_VERSION));
    struct Runtime {
        Runtime() { timeBeginPeriod(1); }
        ~Runtime() { timeEndPeriod(1); MFShutdown(); }
    } runtime;
    Desktop desktop(o.monitor);
    if (o.seconds) { Stream(o, desktop, nullptr); return; }
    while (!stopping) {
        std::unique_ptr<Connection> connection;
        try {
            connection = o.host.empty() ? Connection::Usb(o.serial, o.port)
                                        : std::make_unique<Connection>(o.host, o.tcpPort);
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; }
        if (connection) {
            std::cerr << "Connected via " << (o.host.empty() ? "usbmuxd" : "TCP") << '\n';
            Stream(o, desktop, connection.get());
        }
        if (!stopping) std::cerr << "Reconnecting in 1 second\n";
        for (int i = 0; i < 10 && !stopping; ++i) std::this_thread::sleep_for(100ms);
    }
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
        HR(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        struct Com { ~Com() { CoUninitialize(); } } com;
        SetConsoleCtrlHandler(Stop, TRUE);
        Run(options);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
