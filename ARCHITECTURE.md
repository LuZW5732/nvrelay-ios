# TS6USBStream Architecture & Contract

## 1. Overview

`TS6USBStream` is a low-overhead dual-device streaming solution designed for a Windows gaming PC (e.g., RTX 4060 Laptop) + iOS device (iPhone / iPad) to broadcast PC screen & system audio directly into a **TeamSpeak 6** channel as a native TS6 screen share.

```
[Windows PC - pc-sender (C++20)]
  DXGI Desktop Duplication (ID3D11Texture2D, GPU-only)
    -> D3D11 Video Processor (BGRA -> NV12, GPU-only)
    -> Media Foundation Hardware H.264 MFT (NVENC on RTX 4060, Zero-Latency, 0 B-frames)
  WASAPI Loopback (48kHz stereo PCM) -> libopus (20ms Opus frames)
    -> TSUSB v1 framed TCP stream over usbmuxd (127.0.0.1:27015 -> iOS TCP port 12345)
    <- 1-byte/framed ForceIDR control messages from iOS

[iOS Device - ios-app (SwiftUI) + go-core (Go 1.24+/gomobile .xcframework)]
  Go Core (package ts6usbcore):
    - Local TCP server listening on 127.0.0.1:12345 (accepts PC via usbmuxd)
    - Parses TSUSB v1 video (H.264 Annex-B) & audio (Opus) frames
    - Optional preview callback to Swift (AVSampleBufferDisplayLayer hardware decode)
    - TeamSpeak 6 client (github.com/honeybbq/teamspeak-go v1.0.0-beta.26)
    - Publishes native TS6 screen share via stream.Streams.Publish
    - Pion WebRTC v4 (TrackLocalStaticSample) zero-transcode fan-out to N TS6 viewers
    - Forwards downstream RTCP PLI/FIR keyframe requests back to PC as ForceIDR over USB
```

## 2. Repository Layout

```
TS6USBStream/
├── ARCHITECTURE.md            # This document
├── PROTOCOL.md                # TSUSB v1 binary framing & control protocol
├── README.md                  # Build & usage guide (Windows, macOS VM, GitHub Actions)
├── go-core/                   # Pure Go core (CGO_ENABLED=0, gomobile-compatible)
│   ├── go.mod
│   ├── protocol.go            # TSUSB v1 framing reader/writer + ForceIDR control
│   ├── protocol_test.go       # Framing unit & round-trip tests
│   ├── media.go               # Pion WebRTC v4 media engine, SDP interop, TrackLocalStaticSample
│   ├── media_test.go          # SDP & media tests
│   ├── bridge.go              # Core Engine: TS6 client, USB ingest server, TS6 fan-out
│   ├── mobile.go              # gomobile-friendly exported facade (Engine, Delegate, Config)
│   ├── bridge_test.go         # End-to-end mock USB -> TrackLocalStaticSample & ForceIDR tests
│   └── cmd/ts6usb-sim/        # Desktop CLI test harness (runs Go core on Windows/macOS/Linux)
├── pc-sender/                 # Windows C++20 low-overhead capture & usbmuxd sender
│   ├── CMakeLists.txt         # MSVC + FetchContent(opus) or optional audio-off fallback
│   ├── src/
│   │   ├── main.cpp           # CLI & orchestrator
│   │   ├── protocol.h         # TSUSB v1 binary framing (mirrors PROTOCOL.md)
│   │   ├── usbmux.h / .cpp    # Pure WinSock2 usbmuxd plist client (127.0.0.1:27015) + direct TCP mode
│   │   ├── capture_dxgi.h/.cpp# DXGI Desktop Duplication API (zero-copy D3D11 texture)
│   │   ├── encoder_mf.h/.cpp  # Media Foundation H.264 Hardware MFT (NVENC, D3D11 NV12, ForceIDR)
│   │   └── audio_wasapi.h/.cpp# WASAPI Loopback + Opus encoder (optional graceful disable)
│   └── tests/                 # Protocol & usbmux framing unit tests
├── ios-app/                   # SwiftUI iOS host application
│   ├── project.yml            # XcodeGen spec (reproducible .xcodeproj for Mac VM & CI)
│   ├── Sources/
│   │   ├── TS6USBStreamApp.swift
│   │   ├── ContentView.swift  # Server config, channel picker, start/stop, stats, dark-screen mode
│   │   ├── EngineManager.swift# ObservableObject wrapping Go Core (Ts6usbcoreEngine)
│   │   ├── PreviewLayerView.swift # AVSampleBufferDisplayLayer H.264 hardware preview
│   │   └── Info.plist
│   └── scripts/
│       └── build-ios.sh       # Builds Go .xcframework via gomobile + XcodeGen + unsigned .ipa
└── .github/workflows/
    ├── ios-build.yml          # macos-latest CI: gomobile bind -> XcodeGen -> unsigned .ipa artifact
    └── pc-and-go-ci.yml       # windows-latest + ubuntu-latest CI: go test + MSVC pc-sender build
```

## 3. Hard Constraints & Invariants

1. **Zero-transcode on iOS**: PC outputs WebRTC-ready H.264 Annex-B (Constrained Baseline or High `640c1f` with **0 B-frames**, periodic SPS/PPS before IDR) and 48kHz stereo Opus (20ms frames). iOS never decodes-and-reencodes for TS6 viewers.
2. **TS6 Native Interoperability** (proven from `TS6relaybot`):
   - Always include `m=audio` transceiver before `m=video` in downstream Offer SDP.
   - Downstream `MediaEngine` registers Opus (48kHz/2ch, PT 111) and H.264 (`profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1` and/or `640c1f`, PT 96) with `nack`, `nack pli`, `ccm fir`, `goog-remb`, `transport-cc`.
   - `ICEUDPMux` shares a single UDP port (default `0` ephemeral or user-specified port on iOS) with configurable STUN URLs (default `stun:turn.teamspeak.com:3478` and `stun:stun.l.google.com:19302`).
3. **gomobile Compatibility**:
   - Exported Go API in `mobile.go` uses only gomobile-supported types (`string`, `int`, `int64`, `bool`, `[]byte`, `error`, exported structs/interfaces). No slices of structs, no `uint32`/`uint64` in exported signatures.
4. **Low PC Overhead**:
   - Capture and BGRA->NV12 conversion stay on GPU (`ID3D11Texture2D` + `ID3D11VideoProcessor`).
   - Hardware H.264 MFT uses `IMFDXGIDeviceManager` with `CODECAPI_AVLowLatencyMode = TRUE`, `CODECAPI_AVEncMPVDefaultBPictureCount = 0`, `CODECAPI_AVEncCommonRateControlMode = eAVEncCommonRateControlMode_CBR`.
   - Supports `--tcp <host:port>` direct mode in addition to `--usbmux` so end-to-end testing works on a single Windows PC against `cmd/ts6usb-sim` without requiring an iPhone plugged in.
