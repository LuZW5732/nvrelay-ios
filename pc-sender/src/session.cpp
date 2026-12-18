#include "session.h"
#include "audio_wasapi.h"
#include "capture_dxgi.h"
#include "encoder_mf.h"
#include "send_queue.h"
#include "usbmux.h"
#include <exception>
#include <mfapi.h>
#include <mmsystem.h>
#include <thread>
#include <utility>

namespace ts {
namespace {
using namespace std::chrono_literals;

struct TransportThreads {
    Connection* socket;
    SendQueue queue;
    std::atomic_bool disconnected{}, idr{};
    std::atomic_uint32_t bitrate{};
    std::exception_ptr writeError;
    std::jthread reader, writer;

    explicit TransportThreads(Connection* s) : socket(s) {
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
            } catch (const std::exception&) { Disconnect(); }
        });
        try {
            writer = std::jthread([this] {
                try {
                    while (auto frame = queue.WaitPop()) {
                        const auto& h = frame->header;
                        socket->SendFrame(h.type, h.flags, h.timestamp_us, frame->payload);
                    }
                } catch (...) {
                    writeError = std::current_exception();
                    Disconnect();
                }
            });
        } catch (...) {
            Disconnect(); // Unblock the reader before constructor unwinding joins it.
            throw;
        }
    }
    void Disconnect() {
        if (disconnected.exchange(true)) return;
        queue.Stop();
        if (socket) socket->Shutdown();
    }
    ~TransportThreads() { Disconnect(); } // jthreads join before queue/socket destruction
};

void Stream(const Options& o, Desktop& desktop, Connection* socket,
            std::atomic_bool& stopping, const LogSink& log, const StatsSink& stats) {
    if (stopping) return;
    TransportThreads control(socket);
    Audio audio(o.audioMode, o.audioTarget, log);
    std::unique_ptr<Encoder> encoder;
    UINT sourceWidth = 0, sourceHeight = 0;
    StreamConfigPayload config{0,0,o.fps,o.kbps,audio.Rate()};
    bool started = false;
    uint64_t frames = 0, bytes = 0, keys = 0, packets = 0, totalFrames = 0;
    auto start = Clock::now(), last = start, next = start, ping = start;
    auto interval = std::chrono::nanoseconds(1000000000 / o.fps);
    auto video = [&](AccessUnit&& au, uint32_t time) {
        if (!started && !au.idr) return;
        started = true;
        bytes += au.data.size();
        if (socket) {
            auto result = control.queue.Push(VIDEO_H264, au.idr ? FLAG_KEYFRAME : 0, time, std::move(au.data));
            if (result.needKeyframe) encoder->ForceKeyframe();
        }
        ++frames;
        ++totalFrames;
        keys += au.idr;
    };
    auto status = [&](Clock::time_point now) {
        double seconds = std::chrono::duration<double>(now-last).count();
        if (seconds <= 0) return;
        const auto drops = control.queue.TakeDrops();
        stats({o.seconds ? "testing" : "streaming", encoder ? encoder->Name() : "Waiting for desktop",
               config.width, config.height, double(frames)/seconds, double(bytes)*0.008/seconds,
               keys, packets, socket && !control.disconnected, drops.droppedVideo, drops.droppedAudio});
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
                    if (socket) {
                        const auto data = EncodeConfig(config);
                        control.queue.Push(STREAM_CONFIG, 0, timestamp, Bytes(data.begin(), data.end()));
                    }
                    encoder = std::make_unique<Encoder>(desktop.Device(), d.Width, d.Height, config,
                                                        o.strictHardware, video, log);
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
                if (socket) control.queue.Push(AUDIO_OPUS, 0, time, Bytes(packet.begin(), packet.end()));
                ++packets;
            }
        });
        if (started && socket && now-ping >= 2s) {
            control.queue.Push(PING, 0, Timestamp());
            ping = now;
        }
        if (now-last >= 2s) status(now);
        std::this_thread::sleep_for(1ms);
    }
    control.Disconnect();
    if (control.writer.joinable()) control.writer.join();
    // A short stall can end in a disconnect before the next stats interval.
    const auto tail = control.queue.TakeDrops();
    if (tail.droppedVideo || tail.droppedAudio)
        log("Send queue dropped " + std::to_string(tail.droppedVideo) + " video, "
            + std::to_string(tail.droppedAudio) + " audio since the last report");
    if (!stopping && control.writeError) {
        try { std::rethrow_exception(control.writeError); }
        catch (const std::exception& e) { log(e.what()); }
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
