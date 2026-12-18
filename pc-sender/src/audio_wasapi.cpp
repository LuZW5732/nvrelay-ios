#include "audio_wasapi.h"
#include "common.h"
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <algorithm>
#include <charconv>
#include <map>
#ifdef TS6USB_HAVE_OPUS
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <wrl/implements.h>
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif
#endif

namespace ts {
namespace {
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::string Utf8(std::wstring_view value) {
    std::string result(value.size() * 3, 0);
    result.resize(WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()),
                                     result.data(), int(result.size()), nullptr, nullptr));
    return result;
}

std::string_view Basename(std::string_view path) {
    return path.substr(path.find_last_of("/\\") + 1);
}

std::string Fold(std::string_view text) {
    std::string result(text);
    for (char& c : result)
        if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
    return result;
}

using Apps = std::map<DWORD, AudioAppInfo>;
AudioAppInfo* FindApp(Apps& apps, DWORD pid) {
    if (!pid || pid == GetCurrentProcessId()) return nullptr;
    if (auto it = apps.find(pid); it != apps.end()) return &it->second;
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.value) return nullptr;
    wchar_t path[32768];
    DWORD length = DWORD(std::size(path));
    if (!QueryFullProcessImageNameW(process.value, 0, path, &length)) return nullptr;
    std::wstring_view image(path, length);
    auto exe = Utf8(image.substr(image.find_last_of(L'\\') + 1));
    return &apps.emplace(pid, AudioAppInfo{pid, std::move(exe), {}, false}).first->second;
}

void CollectSessions(Apps& apps) {
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDeviceCollection> endpoints;
    UINT count{};
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&devices))) ||
        FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints)) ||
        FAILED(endpoints->GetCount(&count))) return;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> endpoint;
        ComPtr<IAudioSessionManager2> manager;
        ComPtr<IAudioSessionEnumerator> sessions;
        int total{};
        if (FAILED(endpoints->Item(i, &endpoint)) ||
            FAILED(endpoint->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr, &manager)) ||
            FAILED(manager->GetSessionEnumerator(&sessions)) || FAILED(sessions->GetCount(&total))) continue;
        for (int j = 0; j < total; ++j) {
            ComPtr<IAudioSessionControl> session;
            ComPtr<IAudioSessionControl2> control;
            AudioSessionState state{};
            DWORD pid{};
            if (FAILED(sessions->GetSession(j, &session)) ||
                FAILED(session->GetState(&state)) || state != AudioSessionStateActive ||
                FAILED(session.As(&control)) || FAILED(control->GetProcessId(&pid))) continue;
            if (auto app = FindApp(apps, pid)) app->hasAudioSession = true;
        }
    }
}

BOOL CALLBACK CollectWindow(HWND window, LPARAM param) {
    if (!IsWindowVisible(window)) return TRUE;
    DWORD pid{};
    GetWindowThreadProcessId(window, &pid);
    auto app = FindApp(*reinterpret_cast<Apps*>(param), pid);
    if (app && app->title.empty()) {
        wchar_t title[512]{};
        if (GetWindowTextW(window, title, int(std::size(title)))) app->title = Utf8(title);
    }
    return TRUE;
}
} // namespace

std::vector<AudioAppInfo> ListAudioApps() {
    Apps apps;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
        struct Apartment {
            bool owned;
            ~Apartment() { if (owned) CoUninitialize(); }
        } apartment{SUCCEEDED(hr)};
        CollectSessions(apps);
    }
    EnumWindows(CollectWindow, reinterpret_cast<LPARAM>(&apps));
    std::vector<AudioAppInfo> result;
    for (auto& entry : apps) result.push_back(std::move(entry.second));
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        if (a.hasAudioSession != b.hasAudioSession) return a.hasAudioSession;
        return Fold(a.exe) < Fold(b.exe);
    });
    return result;
}

uint32_t MatchAudioTarget(std::string_view target, std::span<const AudioAppInfo> apps) {
    const auto name = Fold(Basename(target));
    if (name.empty()) return 0;
    if (name.find_first_not_of("0123456789") == std::string::npos) {
        uint32_t pid{};
        if (std::from_chars(name.data(), name.data() + name.size(), pid).ec != std::errc{}) return 0;
        for (const auto& app : apps) if (app.pid == pid) return pid;
        return 0;
    }
    uint32_t stem{}, alias{}, partial{};
    for (const auto& app : apps) {
        if (!app.pid) continue;
        const auto exe = Fold(Basename(app.exe));
        if (exe == name) return app.pid;
        if (!stem && exe.ends_with(".exe") && std::string_view(exe).substr(0, exe.size()-4) == name)
            stem = app.pid;
        if (!alias && name == "teamspeak.exe" &&
            (exe == "ts3client_win64.exe" || exe == "ts3client_win32.exe" || exe == "teamspeak6.exe"))
            alias = app.pid;
        if (!partial && exe.find(name) != std::string::npos) partial = app.pid;
    }
    if (stem) return stem;
    return alias ? alias : partial;
}

#ifdef TS6USB_HAVE_OPUS
namespace {
DWORD ResolveAudioTarget(const std::string& target) {
    // Include minimized/tray apps before they start rendering any sound.
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (snapshot.value == INVALID_HANDLE_VALUE) HR(HRESULT_FROM_WIN32(GetLastError()));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.value, &entry)) HR(HRESULT_FROM_WIN32(GetLastError()));
    std::vector<AudioAppInfo> candidates;
    std::map<DWORD, DWORD> parents;
    DWORD currentSession{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &currentSession)) HR(HRESULT_FROM_WIN32(GetLastError()));
    do {
        DWORD pid = entry.th32ProcessID, session{};
        if (!pid || pid == GetCurrentProcessId() ||
            !ProcessIdToSessionId(pid, &session) || session != currentSession) continue;
        candidates.push_back({pid, Utf8(entry.szExeFile), {}, false});
        parents.emplace(pid, entry.th32ParentProcessID);
    } while (Process32NextW(snapshot.value, &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) HR(HRESULT_FROM_WIN32(GetLastError()));

    DWORD pid = MatchAudioTarget(target, candidates);
    if (!pid || target.find_first_not_of("0123456789") == std::string::npos) return pid;
    // A renderer and its parent may both be TeamSpeak.exe. Cover siblings too.
    auto image = [&](DWORD id) -> std::string_view {
        for (const auto& app : candidates) if (app.pid == id) return app.exe;
        return {};
    };
    const auto name = Fold(image(pid));
    while (parents.contains(pid)) {
        const DWORD parent = parents.at(pid);
        parents.erase(pid); // Bound the walk even if a parent PID has been reused.
        if (Fold(image(parent)) != name) break;
        pid = parent;
    }
    return pid;
}

class Activation final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IActivateAudioInterfaceCompletionHandler, IAgileObject> {
    Handle done_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT result_ = E_PENDING;
    ComPtr<IAudioClient> client_;
    AUDIOCLIENT_ACTIVATION_PARAMS params_{};
    PROPVARIANT blob_{};
public:
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT status = E_FAIL;
        ComPtr<IUnknown> object;
        result_ = operation->GetActivateResult(&status, &object);
        if (SUCCEEDED(result_)) result_ = status;
        if (SUCCEEDED(result_)) result_ = object ? object.As(&client_) : E_NOINTERFACE;
        SetEvent(done_.value);
        return S_OK;
    }

    ComPtr<IAudioClient> Open(DWORD pid, AudioMode mode) {
        if (!done_.value) throw std::runtime_error("Cannot create audio activation event");
        params_.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params_.ProcessLoopbackParams = AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS{pid,
            mode == AudioMode::IncludeApp ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
                                          : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE};
        // Borrow handler-owned storage. Windows retains the handler until the callback,
        // even if the caller times out and releases its operation.
        blob_.vt = VT_BLOB;
        blob_.blob = {sizeof(params_), reinterpret_cast<BYTE*>(&params_)};
        ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
        HR(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient), &blob_, this, &operation));
        const DWORD wait = WaitForSingleObject(done_.value, 5000);
        if (wait == WAIT_TIMEOUT) throw std::runtime_error("Process loopback activation timed out");
        if (wait != WAIT_OBJECT_0) HR(HRESULT_FROM_WIN32(GetLastError()));
        Check(result_, "Process loopback activation (requires Windows build 20348+)");
        return client_;
    }
};

ComPtr<IAudioClient> OpenClient(AudioMode mode, const std::string& target, const LogSink& log) {
    if (mode == AudioMode::IncludeApp || mode == AudioMode::ExcludeApp) {
        const DWORD pid = ResolveAudioTarget(target);
        if (pid) {
            log(std::string("Audio: ") + (mode == AudioMode::IncludeApp ? "including " : "excluding ") +
                target + " process tree (PID " + std::to_string(pid) + ")");
            auto activation = Microsoft::WRL::Make<Activation>();
            if (!activation) throw std::bad_alloc();
            return activation->Open(pid, mode);
        }
        if (mode == AudioMode::IncludeApp)
            throw std::runtime_error("Target app not running: " + target + " (include only)");
        log("Target app not running, capturing all system audio (" + target +
            "). Restart streaming after launching the app to exclude it.");
    }
    ComPtr<IMMDeviceEnumerator> devices;
    HR(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices)));
    ComPtr<IMMDevice> device;
    HR(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device));
    ComPtr<IAudioClient> client;
    HR(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &client));
    return client;
}
} // namespace
#endif

struct Audio::Impl {
#ifdef TS6USB_HAVE_OPUS
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder{nullptr, opus_encoder_destroy};
    std::array<float, 960*2> samples{};
    unsigned used = 0;
    uint32_t timestamp = 0;
    explicit Impl(ComPtr<IAudioClient> source) : client(std::move(source)) {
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
Audio::Audio(AudioMode mode, const std::string& target, const LogSink& log) {
    if (mode == AudioMode::Off) {
        log("Audio disabled (off)");
        return;
    }
#ifdef TS6USB_HAVE_OPUS
    try {
        impl_ = std::make_unique<Impl>(OpenClient(mode, target, log));
        log("Audio: WASAPI loopback, Opus stereo 48 kHz / 20 ms");
    } catch (const std::exception& e) {
        log(std::string("Audio disabled: ") + e.what());
    }
#else
    (void)target;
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
