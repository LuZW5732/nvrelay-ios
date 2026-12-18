#pragma once
#include "session.h"
#include "common.h"
#include <d3d11_4.h>
#include <dxgi1_2.h>

namespace ts {
class Desktop {
    ComPtr<IDXGIOutput1> output_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> cached_;
public:
    explicit Desktop(unsigned monitor, const LogSink& log);
    ID3D11Device* Device() const { return device_.Get(); }
    // Borrowed GPU snapshot. Null during mode changes or before the first frame.
    ID3D11Texture2D* Capture();
};
} // namespace ts
