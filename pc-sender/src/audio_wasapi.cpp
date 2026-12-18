#include "audio_wasapi.h"
#include "common.h"
#ifdef TS6USB_HAVE_OPUS
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <algorithm>
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif
#endif

namespace ts {
struct Audio::Impl {
#ifdef TS6USB_HAVE_OPUS
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder{nullptr, opus_encoder_destroy};
    std::array<float, 960*2> samples{};
    unsigned used = 0;
    uint32_t timestamp = 0;
    Impl() {
        ComPtr<IMMDeviceEnumerator> devices;
        HR(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices)));
        ComPtr<IMMDevice> device;
        HR(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device));
        HR(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &client));
        // Let the shared audio engine remix and resample the endpoint format.
        WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000*8, 8, 32, 0};
        HR(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            1000000, 0, &format, nullptr));
        HR(client->GetService(IID_PPV_ARGS(&capture)));
        int error = 0;
        encoder.reset(opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &error));
        if (!encoder) throw std::runtime_error(opus_strerror(error));
        auto check = [](int result) {
            if (result != OPUS_OK) throw std::runtime_error(opus_strerror(result));
        };
        auto* enc = encoder.get();
        check(opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5)));
        check(opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000)));
        check(opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1)));
        check(opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5)));
        HR(client->Start());
    }
    ~Impl() { client->Stop(); }
    void Poll(const std::function<void(View, uint32_t)>& sink) {
        UINT32 n{};
        for (;;) {
            HR(capture->GetNextPacketSize(&n));
            if (!n) return;
            BYTE* raw{};
            DWORD flags{};
            UINT64 qpc{};
            HR(capture->GetBuffer(&raw, &n, &flags, nullptr, &qpc));
            struct Release {
                IAudioCaptureClient* c;
                UINT32 frames;
                ~Release() { c->ReleaseBuffer(frames); }
            } release{capture.Get(), n};
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) used = 0;
            uint32_t start = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
                ? Timestamp() - uint32_t(uint64_t(n)*1000000/48000) : uint32_t(qpc/10);
            for (unsigned offset = 0; offset < n;) {
                if (!used) timestamp = start + uint32_t(uint64_t(offset)*1000000/48000);
                unsigned take = std::min(n-offset, 960u-used);
                float* dst = samples.data() + 2*used;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::fill_n(dst, take*2, 0.0f);
                else std::copy_n(reinterpret_cast<const float*>(raw)+2*offset, take*2, dst);
                used += take;
                offset += take;
                if (used == 960) {
                    std::array<uint8_t, 4000> packet;
                    int bytes = opus_encode_float(encoder.get(), samples.data(), 960,
                                                  packet.data(), int(packet.size()));
                    used = 0;
                    if (bytes < 0) throw std::runtime_error(opus_strerror(bytes));
                    sink(View(packet.data(), size_t(bytes)), timestamp);
                }
            }
        }
    }
#endif
};
Audio::Audio(bool enabled, const LogSink& log) {
    if (!enabled) {
        log("Audio disabled (--no-audio)");
        return;
    }
#ifdef TS6USB_HAVE_OPUS
    try {
        impl_ = std::make_unique<Impl>();
        log("Audio: WASAPI loopback, Opus stereo 48 kHz / 20 ms");
    } catch (const std::exception& e) {
        log(std::string("Audio disabled: ") + e.what());
    }
#else
    log("Audio disabled (built without Opus)");
#endif
}
Audio::~Audio() = default;
uint32_t Audio::Rate() const { return impl_ ? 48000u : 0u; }
void Audio::Poll(const std::function<void(View, uint32_t)>& sink) {
#ifdef TS6USB_HAVE_OPUS
    if (impl_) impl_->Poll(sink);
#else
    (void)sink;
#endif
}
} // namespace ts
