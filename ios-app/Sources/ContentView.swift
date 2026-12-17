import SwiftUI

struct ContentView: View {
    @ObservedObject var engine: EngineManager
    @State private var selectedChannel = ""
    @State private var editingSettings = false
    @State private var blackout = false
    @Environment(\.scenePhase) private var scenePhase

    private var status: EngineStatus { engine.status }
    private var ingestOnly: Bool {
        engine.settings.serverAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }
    private var canPublish: Bool {
        status.connected && status.usbConnected && status.fps > 0 && !status.channelID.isEmpty
    }

    var body: some View {
        ZStack {
            NavigationStack {
                List {
                    dashboard
                    controls
                    channelPicker
                    settings
                    recentLogs
                }
                .navigationTitle("TS6 USB Stream")
                .navigationBarTitleDisplayMode(.inline)
                .scrollDismissesKeyboard(.interactively)
                .toolbar {
                    if engine.busy {
                        ToolbarItem(placement: .navigationBarTrailing) { ProgressView() }
                    }
                }
            }
            .accessibilityHidden(blackout)
            .allowsHitTesting(!blackout)
            if blackout {
                Color.black.ignoresSafeArea()
                    .contentShape(Rectangle())
                    .onTapGesture(count: 2) { blackout = false }
                    .accessibilityLabel("退出黑屏")
                    .accessibilityAddTraits(.isButton)
                    .accessibilityAction { blackout = false }
            }
        }
        .statusBarHidden(blackout)
        .persistentSystemOverlays(blackout ? .hidden : .automatic)
        .onChange(of: engine.channels.map(\.id)) { ids in
            if !ids.contains(selectedChannel) {
                selectedChannel = ids.contains(status.channelID) ? status.channelID : ""
            }
        }
        .onChange(of: engine.running) { if !$0 { blackout = false } }
        .onAppear { editingSettings = ingestOnly && !engine.running }
    }

    private var dashboard: some View {
        Section {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 130), spacing: 10)], spacing: 10) {
                metric("TS6 连接", status.connected ? "已连接" : (engine.running && ingestOnly ? "仅接收" : "未连接"),
                       "network", status.connected)
                metric("USB 画面", status.usbConnected ? (status.fps > 0 ? "已接入" : "等待配置") : "等待电脑",
                       "cable.connector", status.usbConnected && status.fps > 0)
                metric("推流状态", status.publishing ? "共享中" : "未推流", "dot.radiowaves.left.and.right", status.publishing)
                metric("观众数", "\(status.viewers) / \(engine.settings.maxViewers)", "person.2", status.viewers > 0)
                metric("分辨率 / FPS", status.fps > 0 ? "\(status.width)×\(status.height) / \(status.fps)" : "—",
                       "display", status.fps > 0)
                metric("视频帧数", "\(status.videoFrames)", "film", status.videoFrames > 0)
            }
            .listRowInsets(EdgeInsets())
            .listRowBackground(Color.clear)

            Toggle("本机画面预览", isOn: $engine.settings.enablePreview)
            if engine.settings.enablePreview && engine.running && !blackout && scenePhase == .active {
                PreviewLayerView(renderer: engine.preview)
                    .aspectRatio(status.width > 0 && status.height > 0
                                 ? CGFloat(status.width) / CGFloat(status.height) : 16.0 / 9.0,
                                 contentMode: .fit)
                    .frame(maxHeight: 340)
                    .overlay {
                        if !status.usbConnected {
                            Label("等待电脑发送画面", systemImage: "desktopcomputer")
                                .font(.callout).foregroundStyle(.white)
                        }
                    }
                    .clipShape(RoundedRectangle(cornerRadius: 12))
                    .onAppear { engine.requestKeyframe() }
            }
        }
    }

    private func metric(_ title: String, _ value: String, _ icon: String, _ active: Bool) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Label(title, systemImage: icon)
                .font(.caption.weight(.medium))
                .foregroundStyle(active ? Color.teal : Color.secondary)
            Text(value).font(.headline.monospacedDigit()).lineLimit(1).minimumScaleFactor(0.65)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(12)
        .background(Color(uiColor: .secondarySystemGroupedBackground), in: RoundedRectangle(cornerRadius: 14))
        .accessibilityElement(children: .combine)
    }

    private var controls: some View {
        Section {
            HStack {
                Button {
                    if engine.running { engine.disconnect() }
                    else {
                        editingSettings = false
                        engine.connect()
                    }
                } label: {
                    Text(engine.running ? (ingestOnly ? "停止接收" : "断开 TS6") : (ingestOnly ? "开始接收" : "连接 TS6"))
                        .frame(maxWidth: .infinity)
                }
                .tint(engine.running ? Color.red : Color.blue)
                Button {
                    if status.publishing { engine.stopPublish() } else { engine.startPublish() }
                } label: {
                    Text(status.publishing ? "停止共享" : "开始共享").frame(maxWidth: .infinity)
                }
                .tint(status.publishing ? Color.red : Color.teal)
                .disabled(!engine.running || (!status.publishing && !canPublish))
            }
            .buttonStyle(.borderedProminent)
            .disabled(engine.busy)

            Button(action: engine.requestKeyframe) {
                Label("请求关键帧（Force IDR）", systemImage: "arrow.clockwise")
            }
            .disabled(!status.usbConnected || engine.busy)
            Button { blackout = true } label: {
                Label("息屏省电模式 (防烧屏黑屏)", systemImage: "moon.fill")
            }
            .disabled(!engine.running || engine.busy)
        } footer: {
            Text("双击退出黑屏。请保持应用在前台，锁屏或切到后台可能中断推流。")
        }
    }

    private var channelPicker: some View {
        Section {
            Picker("目标频道", selection: $selectedChannel) {
                Text("选择频道").tag("")
                ForEach(engine.channels) { channel in
                    Text("\(channel.name) · \(channel.id)").tag(channel.id)
                }
            }
            .pickerStyle(.menu)
            HStack {
                Button("刷新频道", action: engine.refreshChannels)
                Spacer()
                Button("移动到频道") { engine.moveToChannel(id: selectedChannel) }
                    .disabled(selectedChannel.isEmpty || selectedChannel == status.channelID)
            }
            .buttonStyle(.borderless)
        } header: {
            Text(status.channelID.isEmpty ? "频道" : "当前频道 ID · \(status.channelID)")
        } footer: {
            if status.publishing { Text("移动频道会停止共享，到达后请重新开始共享。") }
        }
        .disabled(!status.connected || engine.busy)
    }

    private var settings: some View {
        Section {
            DisclosureGroup("连接设置", isExpanded: $editingSettings) {
                Group {
                    TextField("TS6 服务器地址（留空仅接收）", text: $engine.settings.serverAddress)
                    TextField("昵称", text: $engine.settings.nickname)
                    SecureField("服务器密码（可选）", text: $engine.settings.serverPassword)
                    TextField("默认频道名称或 ID", text: $engine.settings.defaultChannel)
                    TextField("共享名称", text: $engine.settings.streamName)
                    VStack(alignment: .leading) {
                        Text("监听地址与端口").font(.caption).foregroundStyle(.secondary)
                        TextField("127.0.0.1:12345", text: $engine.settings.listenAddr)
                    }
                    VStack(alignment: .leading) {
                        Text("STUN 地址（逗号或换行分隔）").font(.caption).foregroundStyle(.secondary)
                        TextField("stun:host:port", text: $engine.settings.stunURLs, axis: .vertical)
                    }
                    Stepper("最多 \(engine.settings.maxViewers) 位观众",
                            value: $engine.settings.maxViewers, in: 1...65535)
                }
                .autocorrectionDisabled()
                .textInputAutocapitalization(.never)
                .disabled(engine.running || engine.busy)
            }
        } footer: {
            if editingSettings {
                Text("断开后可修改。服务器密码随设置保存在本机 UserDefaults 中。")
            }
        }
    }

    private var recentLogs: some View {
        Section("最近日志") {
            if engine.logs.isEmpty { Text("尚无日志").foregroundStyle(.secondary) }
            ForEach(Array(engine.logs.enumerated()), id: \.offset) { _, line in
                Text(line).font(.system(.caption, design: .monospaced)).textSelection(.enabled)
            }
        }
    }
}
