#pragma once
#include <windows.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdio>
#include <stdexcept>

namespace ts {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
inline uint32_t Timestamp() {
    return uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now().time_since_epoch()).count());
}
inline void Check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char message[512];
        std::snprintf(message, sizeof(message), "%s failed (0x%08lX)", operation, DWORD(hr));
        throw std::runtime_error(message);
    }
}
#define HR(expr) ::ts::Check((expr), #expr)
} // namespace ts
