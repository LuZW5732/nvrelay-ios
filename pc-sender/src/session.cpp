#include "session.h"
#include "audio_wasapi.h"
#include "capture_dxgi.h"
#include "encoder_mf.h"
#include "usbmux.h"
#include <mfapi.h>
#include <mmsystem.h>
#include <thread>

namespace ts {
namespace {
using namespace std::chrono_literals;

struct Controls {
    Connection* socket;
    const LogSink& log;
    const std::atomic_bool& stopping;
    std::atomic_bool disconnected{}, idr{};
    std::atomic_uint32_t bitrate{};
    std::jthread reader;
    Controls(Connection* s, const LogSink& sink, const std::atomic_bool& stop)
        : socket(s), log(sink), stopping(stop) {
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
        if (!socket || disconnected) return;
        try { socket->SendFrame(type, flags, time, data); }
        catch (const std::exception& e) {
            disconnected = true;
            if (!stopping) log(e.what());
        }
    }
};

void Stream(const Options& o, Desktop& desktop, Connection* socket,
            std::atomic_bool& stopping, const LogSink& log, const StatsSink& stats) {
    if (stopping) return;
    Controls control(socket, log, stopping);
    Audio audio(o.audio, log);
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
        stats({o.seconds ? "testing" : "streaming", encoder ? encoder->Name() : "Waiting for desktop",
               config.width, config.height, double(frames)/seconds, double(bytes)*0.008/seconds,
               keys, packets, socket && !control.disconnected});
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
                    encoder = std::make_unique<Encoder>(desktop.Device(), d.Width, d.Height, config, video, log);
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

} // namespace

void RunSession(const Options& o, std::atomic_bool& stopping, LogSink log, StatsSink stats) {
    if (stopping) return;
    if (!log) log = [](const std::string&) {};
    if (!stats) stats = [](const LiveStats&) {};
    HR(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    struct Com { ~Com() { CoUninitialize(); } } com;
    if (o.list) {
        std::vector<Device> devices;
        try { devices = ListDevices(&stopping); }
        catch (const std::exception&) {
            if (stopping) return;
            throw;
        }
        if (devices.empty()) log("No USB iOS devices");
        for (auto& d : devices) log(std::to_string(d.id) + '\t' + d.serial);
        return;
    }
    if (!o.fps || o.fps > 240 || !o.kbps || ((o.width | o.height) & 1))
        throw std::invalid_argument("Invalid frame rate, bitrate or NV12 dimensions");
    HR(MFStartup(MF_VERSION));
    struct Runtime {
        Runtime() { timeBeginPeriod(1); }
        ~Runtime() { timeEndPeriod(1); MFShutdown(); }
    } runtime;
    Desktop desktop(o.monitor, log);
    if (o.seconds) {
        stats({"testing"});
        Stream(o, desktop, nullptr, stopping, log, stats);
        return;
    }
    while (!stopping) {
        stats({"connecting"});
        std::unique_ptr<Connection> connection;
        try {
            connection = o.host.empty() ? Connection::Usb(o.serial, o.port, &stopping)
                                        : std::make_unique<Connection>(o.host, o.tcpPort, &stopping);
        } catch (const std::exception& e) {
            if (!stopping) log(e.what());
        }
        if (stopping) break;
        if (connection) {
            log(o.host.empty() ? "Connected via usbmuxd" : "Connected via TCP");
            LiveStats connected{"connected"};
            connected.connected = true;
            stats(connected);
            Stream(o, desktop, connection.get(), stopping, log, stats);
            connection.reset();
        }
        if (stopping) break;
        stats({"reconnecting"});
        log("Reconnecting in 1 second");
        for (int i = 0; i < 25 && !stopping; ++i) std::this_thread::sleep_for(40ms);
    }
}
} // namespace ts
