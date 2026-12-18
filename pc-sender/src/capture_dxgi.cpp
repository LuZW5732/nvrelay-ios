#include "capture_dxgi.h"
#include <algorithm>
#include <vector>

namespace ts {
namespace {
struct Screen {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC desc;
};
std::string Utf8(const wchar_t* value) {
    char text[512]{};
    WideCharToMultiByte(CP_UTF8, 0, value, -1, text, sizeof text, nullptr, nullptr);
    return text;
}
std::vector<Screen> Screens() {
    ComPtr<IDXGIFactory1> factory;
    HR(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    std::vector<Screen> screens;
    HMONITOR primary = MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY);
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT status = factory->EnumAdapters1(i, &adapter);
        if (status == DXGI_ERROR_NOT_FOUND) break;
        HR(status);
        for (UINT j = 0;; ++j) {
            ComPtr<IDXGIOutput> output;
            status = adapter->EnumOutputs(j, &output);
            if (status == DXGI_ERROR_NOT_FOUND) break;
            HR(status);
            DXGI_OUTPUT_DESC desc{};
            HR(output->GetDesc(&desc));
            if (desc.AttachedToDesktop) screens.push_back({adapter, output, desc});
        }
    }
    std::stable_partition(screens.begin(), screens.end(), [primary](auto& s) {
        return s.desc.Monitor == primary;
    });
    return screens;
}
} // namespace

std::vector<MonitorInfo> ListMonitors() {
    std::vector<MonitorInfo> monitors;
    for (auto& screen : Screens()) {
        DXGI_ADAPTER_DESC1 info{};
        HR(screen.adapter->GetDesc1(&info));
        const RECT& r = screen.desc.DesktopCoordinates;
        monitors.push_back({unsigned(monitors.size()), Utf8(screen.desc.DeviceName),
            unsigned(r.right - r.left), unsigned(r.bottom - r.top), Utf8(info.Description)});
    }
    return monitors;
}

Desktop::Desktop(unsigned monitor, const LogSink& log) {
    auto screens = Screens();
    if (monitor >= screens.size()) throw std::runtime_error("No such attached monitor");
    auto& chosen = screens[monitor];
    HR(chosen.output.As(&output_));
    DXGI_ADAPTER_DESC1 info{};
    HR(chosen.adapter->GetDesc1(&info));
    log("Monitor " + std::to_string(monitor) + " on " + Utf8(info.Description));
    HR(D3D11CreateDevice(chosen.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_));
    ComPtr<ID3D11Multithread> threading;
    HR(context_.As(&threading));
    threading->SetMultithreadProtected(TRUE);
}

ID3D11Texture2D* Desktop::Capture() {
    if (!duplication_) {
        HRESULT status = output_->DuplicateOutput(device_.Get(), &duplication_);
        if (status == DXGI_ERROR_ACCESS_LOST || status == E_ACCESSDENIED ||
            status == DXGI_ERROR_UNSUPPORTED || status == DXGI_ERROR_SESSION_DISCONNECTED)
            return nullptr;
        HR(status);
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT status = duplication_->AcquireNextFrame(0, &info, &resource);
    if (status == DXGI_ERROR_WAIT_TIMEOUT) return cached_.Get();
    if (status == DXGI_ERROR_ACCESS_LOST) {
        cached_.Reset();
        duplication_.Reset();
        return nullptr;
    }
    HR(status);
    ComPtr<ID3D11Texture2D> frame;
    HR(resource.As(&frame));
    if (!cached_) {
        D3D11_TEXTURE2D_DESC d{};
        frame->GetDesc(&d);
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.CPUAccessFlags = 0;
        HR(device_->CreateTexture2D(&d, nullptr, &cached_));
    }
    // The duplication surface is only valid until ReleaseFrame. Keep the snapshot
    // on the same adapter so a static desktop can still service an IDR request.
    context_->CopyResource(cached_.Get(), frame.Get());
    status = duplication_->ReleaseFrame();
    if (status == DXGI_ERROR_ACCESS_LOST) {
        cached_.Reset();
        duplication_.Reset();
    } else HR(status);
    return cached_.Get();
}
} // namespace ts
