import AVFoundation
import SwiftUI

@MainActor
struct ContentView: View {
    @ObservedObject var engine: EngineManager
    @StateObject private var navigation = ClientNavigation()
    @AppStorage("AppColorScheme") private var scheme = "system"
    @Environment(\.scenePhase) private var phase

    var body: some View {
        TabView(selection: $navigation.tab) {
            ChannelsTabView(engine: engine)
                .safeAreaInset(edge: .bottom, spacing: 0) { controls }
                .tabItem { Label("频道", systemImage: "person.3.sequence.fill") }
                .tag(ClientTab.channels)
            ChatTabView(engine: engine)
                .safeAreaInset(edge: .bottom, spacing: 0) { controls }
                .tabItem { Label("聊天", systemImage: "bubble.left.and.bubble.right.fill") }
                .badge(engine.unreadCount)
                .tag(ClientTab.chat)
            ScreenShareTabView(engine: engine)
                .safeAreaInset(edge: .bottom, spacing: 0) { controls }
                .tabItem { Label("共享", systemImage: "rectangle.on.rectangle.angled") }
                .tag(ClientTab.share)
            SettingsTabView(engine: engine)
                .safeAreaInset(edge: .bottom, spacing: 0) { controls }
                .tabItem { Label("设置", systemImage: "gearshape.fill") }
                .tag(ClientTab.settings)
        }
        .environmentObject(navigation)
        .tint(.teal)
        .alert("TeamSpeak 6", isPresented: Binding(
            get: { engine.notice != nil }, set: { if !$0 { engine.notice = nil } }
        )) {
            Button("好", role: .cancel) { engine.notice = nil }
        } message: { Text(engine.notice ?? "") }
        .preferredColorScheme(scheme == "dark" ? .dark : scheme == "light" ? .light : nil)
        .fullScreenCover(item: $navigation.cover) { cover in
            if cover == .blackout {
                Color.black.ignoresSafeArea()
                    .contentShape(Rectangle())
                    .onTapGesture(count: 2) { navigation.cover = nil }
                    .accessibilityLabel("退出黑屏")
                    .accessibilityAddTraits(.isButton)
                    .accessibilityAction { navigation.cover = nil }
                    .statusBarHidden(true)
                    .persistentSystemOverlays(.hidden)
            } else {
                FullScreenPreviewView(engine: engine, remote: cover == .watch)
            }
        }
        .onChange(of: engine.running) { running in
            if !running {
                navigation.cover = nil
                navigation.partner = ""
                navigation.scope = .channel
            }
        }
        .onChange(of: engine.watchID) { id in
            if id.isEmpty && navigation.cover == .watch { navigation.cover = nil }
        }
        .onChange(of: phase) { state in
            if state == .active { engine.resumeServices() }
            else { engine.voice.pttActive = false }
            markVisibleChatRead()
        }
        .onChange(of: navigation.tab) { _ in
            engine.voice.pttActive = false
            markVisibleChatRead()
        }
        .onChange(of: navigation.cover) { _ in
            engine.voice.pttActive = false
            markVisibleChatRead()
        }
        .onChange(of: engine.unreadCount) { _ in markVisibleChatRead() }
    }

    private func markVisibleChatRead() {
        if navigation.tab == .chat, navigation.cover == nil, phase == .active, engine.unreadCount > 0 {
            engine.markRead()
        }
    }

    @ViewBuilder private var controls: some View {
        if engine.running || engine.status.connected {
            VoiceControlBar(engine: engine, voice: engine.voice) { navigation.tab = .share }
        }
    }
}

@MainActor
private struct FullScreenPreviewView: View {
    @ObservedObject var engine: EngineManager
    let remote: Bool
    private var pending: Bool { remote && engine.watchingStreamID.isEmpty }
    private func refresh() {
        if remote { engine.requestWatchKeyframe() } else { engine.requestKeyframe() }
    }

    @Environment(\.dismiss) private var dismiss
    @Environment(\.scenePhase) private var scenePhase
    @State private var fillScreen = false
    @State private var showHUD = true

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            if engine.running && scenePhase == .active {
                PreviewLayerView(renderer: remote ? engine.watchPreview : engine.preview,
                                 videoGravity: fillScreen ? .resizeAspectFill : .resizeAspect)
                    .ignoresSafeArea()
                    .onAppear(perform: refresh)
                if pending { ProgressView("正在加入直播…").tint(.white).foregroundStyle(.white) }
            }
        }
        .contentShape(Rectangle())
        .gesture(TapGesture(count: 2).exclusively(before: TapGesture()).onEnded { tap in
            switch tap {
            case .first: dismiss()
            case .second: withAnimation(.easeInOut(duration: 0.18)) { showHUD.toggle() }
            }
        })
        .overlay(alignment: .top) {
            if showHUD {
                ViewThatFits(in: .horizontal) {
                    HStack(spacing: 16) {
                        metrics
                        actions
                    }
                    .fixedSize(horizontal: true, vertical: false)
                    VStack(spacing: 8) {
                        metrics
                        actions
                    }
                }
                .font(.subheadline.weight(.medium))
                .foregroundStyle(.white)
                .padding(8)
                .background(.black.opacity(0.56), in: RoundedRectangle(cornerRadius: 20))
                .padding(12)
                .transition(.opacity)
            }
        }
        .statusBarHidden(true)
        .persistentSystemOverlays(.hidden)
        .onAppear { if !engine.running || (remote && engine.watchID.isEmpty) { dismiss() } }
        .onChange(of: pending) { if !$0 { refresh() } }
        .onChange(of: engine.watchID) { if remote && $0.isEmpty { dismiss() } }
        .onChange(of: engine.running) { if !$0 { dismiss() } }
    }

    private var metrics: some View {
        let status = engine.status
        return HStack(spacing: 12) {
            if remote {
                Label(engine.watchTitle, systemImage: "play.rectangle.fill")
            } else {
                Text(status.usbConnected && status.fps > 0
                 ? "\(status.width)×\(status.height) · \(status.fps) FPS" : "等待画面")
                Label("\(status.viewers)/\(engine.settings.maxViewers)", systemImage: "person.2.fill")
            }
        }
        .monospacedDigit()
        .lineLimit(1)
        .minimumScaleFactor(0.65)
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(.white.opacity(0.14), in: Capsule())
    }

    private var actions: some View {
        HStack(spacing: 8) {
            Button(action: refresh) {
                Label("刷新关键帧", systemImage: "arrow.clockwise")
            }
            .disabled(remote ? pending : !engine.status.usbConnected)
            if remote {
                Button(action: engine.stopWatch) { Label("停止观看", systemImage: "stop.fill") }
            }
            Button { fillScreen.toggle() } label: {
                Label(fillScreen ? "适应" : "铺满",
                      systemImage: fillScreen ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right")
            }
            Button { dismiss() } label: {
                Label("退出全屏", systemImage: "xmark")
            }
        }
        .lineLimit(1)
        .minimumScaleFactor(0.7)
        .labelStyle(.iconOnly)
        .buttonStyle(.bordered)
        .buttonBorderShape(.capsule)
    }
}
