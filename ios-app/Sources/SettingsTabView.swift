import SwiftUI
import UIKit

@MainActor
struct SettingsTabView: View {
    @ObservedObject var engine: EngineManager
    @AppStorage("AppColorScheme") private var scheme = "system"
    @State private var editing = false
    @State private var nickname = ""
    @State private var awayText = ""

    var body: some View {
        NavigationStack {
            Form {
                Section("服务器") {
                    NavigationLink {
                        BookmarkList(engine: engine, quick: false)
                    } label: {
                        Label("服务器书签", systemImage: "bookmark.fill")
                    }
                    Button { editing = true } label: {
                        Label("连接设置", systemImage: "network")
                    }.disabled(engine.running || engine.busy)
                }
                profile
                VoiceSettings(voice: engine.voice)
                publishing
                Section("后台运行") {
                    Toggle("后台保活", isOn: $engine.settings.enableBackgroundKeepAlive)
                    Toggle("灵动岛实时状态", isOn: $engine.settings.enableLiveActivity)
                }
                Section("身份密钥管理") {
                    NavigationLink {
                        IdentitySettings(engine: engine)
                    } label: {
                        Label("导出与导入身份", systemImage: "key.fill")
                    }
                }
                Section("外观与诊断") {
                    Picker("主题", selection: $scheme) {
                        Text("跟随系统").tag("system")
                        Text("浅色").tag("light")
                        Text("深色").tag("dark")
                    }
                    NavigationLink {
                        DiagnosticsView(engine: engine)
                    } label: {
                        Label("诊断日志", systemImage: "doc.text.magnifyingglass")
                    }
                }
            }
            .scrollDismissesKeyboard(.interactively)
            .navigationTitle("设置")
            .sheet(isPresented: $editing) { ConnectionEditor(engine: engine, mode: .current) }
        }
    }

    private var profile: some View {
        Section {
            HStack {
                TextField("临时昵称", text: $nickname)
                Button("应用") {
                    engine.setNickname(nickname)
                    nickname = ""
                }.disabled(nickname.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }
            if !engine.status.away { TextField("离开留言（可选）", text: $awayText) }
            Toggle("离开", isOn: Binding(get: { engine.status.away },
                                       set: { engine.setAway($0, message: awayText) }))
        } header: {
            Text("个人资料与状态")
        } footer: {
            Text(engine.status.connected ? "临时昵称仅用于本次连接。" : "连接服务器后即可修改在线状态和临时昵称。")
        }.disabled(!engine.status.connected || engine.busy)
    }

    private var publishing: some View {
        Section {
            Stepper("最多 \(engine.settings.maxViewers) 位观众", value: $engine.settings.maxViewers, in: 1...65535)
            LabeledContent("共享名称") {
                TextField("屏幕共享", text: $engine.settings.streamName).multilineTextAlignment(.trailing)
            }
            VStack(alignment: .leading, spacing: 6) {
                Text("STUN 服务器").font(.subheadline)
                TextField("用逗号分隔多个地址", text: $engine.settings.stunURLs, axis: .vertical)
                    .font(.callout).foregroundStyle(.secondary)
            }
            NavigationLink {
                PortSettings(engine: engine)
            } label: {
                Label("USB 与 ReplayKit 端口", systemImage: "cable.connector")
            }
        } header: {
            Text("推流设置")
        } footer: {
            Text("断开连接后可修改，下次启动接收时生效。")
        }
        .textInputAutocapitalization(.never).autocorrectionDisabled()
        .disabled(engine.running || engine.busy)
    }
}

@MainActor
private struct VoiceSettings: View {
    @ObservedObject var voice: VoiceAudioEngine

    var body: some View {
        Section("语音设置") {
            Picker("发言模式", selection: $voice.transmitMode) {
                Text("语音激活 (VAD)").tag(VoiceTransmitMode.vad)
                Text("按住说话 (PTT)").tag(VoiceTransmitMode.ptt)
                Text("自由麦").tag(VoiceTransmitMode.open)
            }
            VStack(alignment: .leading, spacing: 8) {
                LabeledContent("麦克风电平", value: voice.listenOnly ? "未采集" : "\(Int(voice.micLevelDB)) dB")
                ProgressView(value: min(65, max(0, voice.micLevelDB + 65)), total: 65)
                    .tint(voice.transmitting ? .green : .teal)
                if voice.transmitMode == .vad {
                    LabeledContent("VAD 触发阈值", value: "\(Int(voice.vadThresholdDB)) dB")
                    Slider(value: $voice.vadThresholdDB, in: -65 ... -15, step: 1)
                        .accessibilityLabel("语音激活阈值")
                    LabeledContent("尾音保持时间 (防掐尾)", value: "\(Int(voice.vadHoldMs)) ms")
                    Slider(value: $voice.vadHoldMs, in: 200 ... 1200, step: 50)
                        .accessibilityLabel("尾音保持时间")
                        .accessibilityValue("\(Int(voice.vadHoldMs)) 毫秒")
                }
            }
            gain("输入增益", $voice.inputGain)
            gain("输出增益", $voice.outputGain)
        }
    }

    private func gain(_ title: String, _ value: Binding<Float>) -> some View {
        VStack {
            LabeledContent(title, value: "\(Int((value.wrappedValue * 100).rounded()))%")
            Slider(value: value, in: 0...2, step: 0.05).accessibilityLabel(title)
        }
    }
}

@MainActor
private struct PortSettings: View {
    @ObservedObject var engine: EngineManager
    @Environment(\.dismiss) private var dismiss
    @State private var usb = ""
    @State private var device = ""

    private var valid: Bool {
        guard let pc = UInt16(usb), let local = UInt16(device) else { return false }
        return pc > 0 && local > 0 && pc != local && pc != 12346
    }

    var body: some View {
        Form {
            Section {
                LabeledContent("PC USB 端口") { TextField("12345", text: $usb) }
                LabeledContent("本机 ReplayKit 端口") { TextField("12346", text: $device) }
            } footer: {
                Text("端口范围为 1 到 65535，两者不能相同。录制扩展固定使用 12346，修改本机端口时由主应用在回环地址转发。")
            }.multilineTextAlignment(.trailing).keyboardType(.numberPad)
            Button("保存端口") {
                guard valid, let port = Int(device) else { return }
                var next = engine.settings
                let host = next.listenAddr.lastIndex(of: ":").map { String(next.listenAddr[..<$0]) } ?? "127.0.0.1"
                next.listenAddr = "\(host):\(usb)"
                next.devicePort = port
                engine.settings = next
                dismiss()
            }.disabled(!valid || engine.busy || engine.running)
        }
        .navigationTitle("监听端口")
        .onAppear {
            usb = String(engine.settings.listenAddr.split(separator: ":").last ?? "12345")
            device = String(engine.settings.devicePort)
        }
    }
}

@MainActor
private struct DiagnosticsView: View {
    @ObservedObject var engine: EngineManager
    @State private var copied = false

    var body: some View {
        List {
            Text("日志可能包含服务器地址，分享前请检查。").font(.caption).foregroundStyle(.secondary)
            if engine.logs.isEmpty { Text("暂无日志") }
            ForEach(Array(engine.logs.enumerated()), id: \.offset) { _, line in
                Text(verbatim: line).font(.system(.caption, design: .monospaced)).textSelection(.enabled)
            }
        }
        .navigationTitle("诊断日志")
        .toolbar {
            ToolbarItem(placement: .navigationBarTrailing) {
                Button(copied ? "已复制" : "复制全部") {
                    UIPasteboard.general.string = engine.logs.joined(separator: "\n")
                    copied = true
                    DispatchQueue.main.asyncAfter(deadline: .now() + 2) { copied = false }
                }.disabled(engine.logs.isEmpty)
            }
        }
    }
}
