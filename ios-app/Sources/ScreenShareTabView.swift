import ReplayKit
import SwiftUI

private struct BroadcastPicker: UIViewRepresentable {
    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let picker = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 48, height: 48))
        picker.preferredExtension = "com.ts6usbstream.app.broadcast"
        picker.showsMicrophoneButton = false
        picker.accessibilityLabel = "开启或停止本机屏幕录制"
        return picker
    }

    func updateUIView(_ view: RPSystemBroadcastPickerView, context: Context) {}
}

@MainActor
struct ScreenShareTabView: View {
    @ObservedObject var engine: EngineManager
    @EnvironmentObject private var navigation: ClientNavigation
    @Environment(\.scenePhase) private var phase
    private var status: EngineStatus { engine.status }
    private var pc: Bool { engine.activeSource == "pc_usb" }
    private var ready: Bool { status.usbConnected && status.fps > 0 }
    private var canPublish: Bool { ready && status.connected && !engine.currentChannelID.isEmpty }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    HStack(spacing: 12) {
                        source("pc_usb", "共享 PC 画面", "USB 采集卡", "desktopcomputer", status.pcUSBConnected)
                        source("device_screen", "共享本机屏幕", "iOS ReplayKit", "iphone", status.deviceScreenConnected)
                    }
                    setup
                    if !engine.watchID.isEmpty { watching }
                    VStack(spacing: 14) {
                        if engine.settings.enablePreview { preview }
                        Toggle("本机画面预览", isOn: $engine.settings.enablePreview)
                        Divider()
                        metrics
                        publish
                        HStack {
                            Button(action: engine.requestKeyframe) {
                                Label("刷新关键帧", systemImage: "arrow.clockwise")
                            }.disabled(!status.usbConnected)
                            Spacer()
                            Button { navigation.cover = .blackout } label: {
                                Label("息屏省电模式", systemImage: "moon.fill")
                            }.disabled(!engine.running)
                        }.font(.subheadline)
                        Text("防烧屏模式下双击退出黑屏。").font(.caption).foregroundStyle(.secondary)
                    }
                    .padding(16).background(.background, in: RoundedRectangle(cornerRadius: 20))
                }.padding()
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle("屏幕共享")
        }
    }

    private func source(_ id: String, _ name: String, _ subtitle: String, _ icon: String, _ online: Bool) -> some View {
        let active = engine.activeSource == id
        return Button {
            if !active { engine.setActiveSource(id) }
        } label: {
            VStack(alignment: .leading, spacing: 7) {
                HStack {
                    Image(systemName: icon).font(.title2).frame(height: 30)
                    Spacer()
                    Image(systemName: active ? "checkmark.circle.fill" : "circle")
                }.foregroundStyle(active ? Color.teal : Color.secondary)
                Text(name).font(.headline).minimumScaleFactor(0.78).lineLimit(1)
                Text(subtitle).font(.caption).foregroundStyle(.secondary)
                Label(online ? "已接入" : "未接入", systemImage: "circle.fill")
                    .font(.caption2.bold()).foregroundStyle(online ? Color.green : Color.secondary)
            }
            .frame(maxWidth: .infinity, alignment: .leading).padding(14)
            .background(.background, in: RoundedRectangle(cornerRadius: 18))
            .overlay(RoundedRectangle(cornerRadius: 18)
                .stroke(active ? Color.teal : Color.clear, lineWidth: 2))
        }
        .buttonStyle(.plain).disabled(engine.busy)
        .accessibilityAddTraits(active ? .isSelected : [])
    }

    private var setup: some View {
        VStack(alignment: .leading, spacing: 10) {
            if !engine.running {
                Button(action: engine.connect) {
                    Label(engine.settings.serverAddress.isEmpty ? "启动接收 · 仅预览" : "连接 TS6 并启动接收",
                          systemImage: "power")
                }.disabled(engine.busy)
            }
            if pc {
                Text("用 USB 连接电脑，在 Windows 上运行 ts6usb-sender-gui.exe，选择要共享的画面。")
            } else {
                HStack {
                    BroadcastPicker().frame(width: 48, height: 48)
                        .background(.red.opacity(0.12), in: Circle())
                        .allowsHitTesting(engine.running)
                        .opacity(engine.running ? 1 : 0.45)
                    VStack(alignment: .leading, spacing: 4) {
                        Text("开启 / 停止本机屏幕录制").font(.subheadline.bold()).foregroundStyle(.primary)
                        Text(engine.running ? "点左侧录制按钮，在系统弹窗中确认。" : "请先启动接收。")
                    }
                }
                Text("录制会包含屏幕上的通知和敏感信息。共享时建议关闭本机预览，避免画面递归。")
            }
            if status.publishing {
                Label("正在共享，切换来源会改变观众看到的画面。", systemImage: "eye.fill").foregroundStyle(.orange)
            }
        }
        .font(.footnote).foregroundStyle(.secondary)
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(14).background(.thinMaterial, in: RoundedRectangle(cornerRadius: 16))
    }

    private var preview: some View {
        Color.black.aspectRatio(16.0 / 9.0, contentMode: .fit)
            .overlay {
                if engine.running && phase == .active && navigation.cover == nil && navigation.tab == .share {
                    PreviewLayerView(renderer: engine.preview).onAppear { engine.requestKeyframe() }
                }
                if !ready {
                    Label(pc ? "等待电脑画面" : "等待本机画面", systemImage: pc ? "desktopcomputer" : "iphone")
                        .foregroundStyle(.white.opacity(0.75))
                }
            }
            .overlay(alignment: .topTrailing) {
                Button { navigation.cover = .preview } label: {
                    Label("全屏预览", systemImage: "arrow.up.left.and.arrow.down.right")
                        .font(.caption.bold()).foregroundStyle(.white)
                        .padding(9).background(.black.opacity(0.66), in: Capsule())
                }.padding(8).disabled(!engine.running)
            }
            .clipShape(RoundedRectangle(cornerRadius: 14))
    }

    private var metrics: some View {
        HStack(alignment: .top, spacing: 6) {
            metric("观众数", "\(status.viewers)/\(engine.settings.maxViewers)")
            metric("分辨率 / FPS", ready ? "\(status.width)×\(status.height) / \(status.fps)" : "—")
            metric("累计视频帧数", "\(status.videoFrames)")
        }
    }

    private func metric(_ title: String, _ value: String) -> some View {
        VStack(spacing: 5) {
            Text(title).font(.caption).foregroundStyle(.secondary)
            Text(value).font(.subheadline.bold().monospacedDigit()).lineLimit(1).minimumScaleFactor(0.6)
        }.frame(maxWidth: .infinity)
    }

    private var publish: some View {
        VStack(spacing: 8) {
            Button {
                if status.publishing { engine.stopPublish() } else { engine.startPublish() }
            } label: {
                Label(status.publishing ? "停止共享到 TS6" : "开始共享到 TS6",
                      systemImage: status.publishing ? "stop.fill" : "dot.radiowaves.left.and.right")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(.borderedProminent).controlSize(.large)
            .tint(status.publishing ? Color.red : Color.teal)
            .disabled(!engine.running || engine.busy || (!status.publishing && !canPublish))
            if !status.publishing && !canPublish {
                Text(!status.connected ? "请在频道页连接服务器后共享。" : "加入频道并接入画面后即可共享。")
                    .font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private var watching: some View {
        VStack(alignment: .leading, spacing: 12) {
            Label((engine.watchingStreamID.isEmpty ? "正在加入 · " : "正在观看 · ") + engine.watchTitle,
                  systemImage: "play.rectangle.fill").font(.headline)
            HStack {
                Button("全屏观看") { navigation.cover = .watch }
                Spacer()
                Button("停止观看", role: .destructive, action: engine.stopWatch)
            }.buttonStyle(.bordered)
        }
        .padding(16).background(.teal.opacity(0.10), in: RoundedRectangle(cornerRadius: 18))
    }
}
