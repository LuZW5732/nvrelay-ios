# TS6USBStream

将 Windows PC（如 RTX 4060 Laptop）的屏幕画面与系统音频以**极低开销**通过 **USB（`usbmuxd`）** 传输到 iOS 设备，并由 iOS 直接作为原生 **TeamSpeak 6** 屏幕共享发布给频道内的多位观众。

> **核心价值**：PC 端只做 **1 路** GPU 显存零拷贝硬件编码（NVENC）+ USB 发送，CPU 占用通常 **< 2%**；多人 P2P WebRTC 分发、加密与网络拥塞控制全部转移到 iOS 端（且 iOS 端 **0 重编码直通 RTP**），彻底消除游戏笔记本多人 P2P 直播掉帧卡顿。

---

## 架构概览

```
[Windows PC - pc-sender (C++20)]                 [USB 线]                 [iOS App (SwiftUI + Go Core)]
DXGI Desktop Duplication (GPU 显存)                                      ┌──▶ AVSampleBufferDisplayLayer (可选硬解预览)
  -> D3D11 VideoProcessor (BGRA -> NV12)                                 │
  -> Media Foundation H.264 硬件编码 (NVENC) ──▶ usbmuxd ──▶ TCP 12345 ──┼──▶ Go Core (Pion TrackLocalStaticSample)
WASAPI Loopback -> Opus 48kHz ─────────────────┘       ▲                 └──▶ 原生 TS6 频道发布 & 多人 P2P 扇出
                                                       │ (1 字节 ForceIDR)
                                                       └────────────────────── 下游观众加入 / RTCP PLI 自动触发关键帧
```

详细设计见 [ARCHITECTURE.md](ARCHITECTURE.md) 与 [PROTOCOL.md](PROTOCOL.md)。

---

## 1. Windows PC 端（`pc-sender/`）

### 环境要求
- Windows 10 / 11 x64（已安装 Visual Studio 2022/2026 C++ 桌面开发工具与 CMake）
- 已安装 **Apple Devices** 或 **iTunes**（确保 `Apple Mobile Device Service` 运行在 `127.0.0.1:27015`）
- NVIDIA / AMD / Intel 显卡（RTX 4060 将自动调用硬件 NVENC MFT）

### 编译与测试
```powershell
cd pc-sender
cmake -S . -B build -A x64
# 如需同时启用 WASAPI 系统音频 Opus 编码（需联网拉取或本地已装 libopus）：
# cmake -S . -B build -A x64 -DENABLE_OPUS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### 常用运行命令
```powershell
# 1. 本地验证 RTX 4060 硬件 NVENC 采集与编码（不连网络，跑 5 秒打印实测 FPS/码率）
.\build\Release\ts6usb-sender.exe --dry-run 5 --width 1920 --height 1080 --fps 60 --bitrate 6000

# 2. 列出已通过 USB 连接的 iOS 设备
.\build\Release\ts6usb-sender.exe --list-devices

# 3. 通过 USB 线直连 iOS App（默认监听端口 12345）
.\build\Release\ts6usb-sender.exe --usbmux --port 12345 --width 1920 --height 1080 --fps 60 --bitrate 6000

# 4. 本地环回 / 局域网直连测试（配合 go-core/cmd/ts6usb-sim）
.\build\Release\ts6usb-sender.exe --tcp 127.0.0.1:12345 --width 1920 --height 1080 --fps 60 --bitrate 6000
```

---

## 2. iOS 端打包与安装（`ios-app/` + `go-core/`）

### 方式 A：在 Mac 虚拟机本地构建
在 macOS 中安装好 Xcode、Go 1.24+ 和 `xcodegen`（`brew install xcodegen`），在仓库根目录执行：
```bash
bash ios-app/scripts/build-ios.sh
```
脚本会自动：
1. 使用 `gomobile bind` 将 `go-core/` 编译为 `ios-app/Frameworks/Ts6usbcore.xcframework`
2. 使用 `xcodegen` 生成 `ios-app/TS6USBStream.xcodeproj`
3. 编译 Release 版并打包未签名安装包：`ios-app/build/TS6USBStream-unsigned.ipa`

### 方式 B：通过 GitHub Actions 云端自动构建
将仓库推送到 GitHub 后，手动触发（或 push 触发）`.github/workflows/ios-build.yml`，等待 `macos-latest` 构建完成后在 Artifacts 中直接下载 **`TS6USBStream-unsigned.ipa`**。

### 安装到 iPhone / iPad
在 Windows 上使用 **Sideloadly**、**AltStore** 或 **SideStore** 将 `TS6USBStream-unsigned.ipa` 签名安装到设备即可（普通个人 Apple ID 即可，无需越狱）。

### App 内使用流程
1. 打开 App，在「设置」中填入 TS6 服务器地址（如 `ts.example.com:9987`）、昵称、服务器密码（可选）和默认频道。
2. 点击「启动监听并连接 TS6」，手机会在本地监听 `127.0.0.1:12345`。
3. 用数据线将 iPhone 连接到 Windows PC，在 PC 上运行 `ts6usb-sender.exe --usbmux`。
4. 确认 App 显示「USB 已连接」并看到分辨率/帧率后，点击「开始共享到 TS6」；频道内其他成员即可直接在原版 TS6 桌面客户端点击观看。
5. 推流期间可点击「息屏省电模式」进入全黑防烧屏界面（双击退出），既防止 OLED 烧屏又保持 iOS 前台保活不断流。

---

## 3. 本地端到端联调（不插 iPhone 也能测全链路）

在安装了 Go 1.24+ 的机器上，可以先用桌面模拟器 `ts6usb-sim` 测试 PC 采集端与 Go 核心的完整协议与 TS6 推流：
```powershell
# 终端 1：启动 Go 桌面模拟器（留空 -ts6-addr 为纯本地收流测速；填入 TS6 地址则直接推流到 TS6）
cd go-core
go run ./cmd/ts6usb-sim -listen 127.0.0.1:12345 -ts6-addr ""

# 终端 2：启动 PC 发送端直连本地模拟器
cd pc-sender
.\build\Release\ts6usb-sender.exe --tcp 127.0.0.1:12345 --width 1920 --height 1080 --fps 60 --bitrate 6000
```
