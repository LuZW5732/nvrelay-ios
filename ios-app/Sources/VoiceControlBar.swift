import SwiftUI

@MainActor
struct VoiceControlBar: View {
    @ObservedObject var engine: EngineManager
    @ObservedObject var voice: VoiceAudioEngine
    let openShare: () -> Void
    @GestureState private var pressed = false

    private var connected: Bool { engine.status.connected }
    private var canTalk: Bool { connected && !voice.inputMuted && !voice.listenOnly }
    private var level: Double { min(1, max(0, Double(voice.micLevelDB + 60) / 60)) }

    var body: some View {
        HStack(spacing: 2) {
            VStack(alignment: .leading, spacing: 3) {
                Text(engine.currentChannel?.name ?? (connected ? "已连接" : "仅接收"))
                    .font(.subheadline.bold()).lineLimit(1)
                HStack(spacing: 5) {
                    Circle().fill(connected ? Color.green : Color.orange).frame(width: 7, height: 7)
                    Text(voice.listenOnly && connected ? "仅收听" : connected ? "在线" : "监听中")
                        .font(.caption2).foregroundStyle(.secondary)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            Button(action: engine.toggleInputMute) {
                Image(systemName: voice.inputMuted ? "mic.slash.fill" : "mic.fill")
                    .foregroundStyle(voice.inputMuted ? Color.red : Color.primary)
                    .overlay(alignment: .topTrailing) {
                        Circle().fill(voice.transmitting ? Color.green : Color.teal)
                            .frame(width: 8, height: 8)
                            .opacity(canTalk ? 0.22 + level * 0.78 : 0)
                            .offset(x: 8, y: -3)
                    }
                    .frame(width: 44, height: 44)
            }
            .accessibilityLabel(voice.inputMuted ? "取消麦克风静音" : "静音麦克风")
            .disabled(!connected || engine.busy || voice.listenOnly)
            Button(action: engine.toggleOutputMute) {
                Image(systemName: voice.outputMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                    .foregroundStyle(voice.outputMuted ? Color.red : Color.primary)
                    .frame(width: 44, height: 44)
            }
            .accessibilityLabel(voice.outputMuted ? "打开扬声器" : "关闭扬声器")
            .disabled(!connected || engine.busy)
            if voice.transmitMode == .ptt { talkButton }
            Button(action: openShare) {
                Image(systemName: "rectangle.on.rectangle.angled")
                    .foregroundStyle(engine.status.publishing ? Color.green : Color.secondary)
                    .frame(width: 44, height: 44)
            }
            .accessibilityLabel(engine.status.publishing ? "正在共享屏幕" : "屏幕共享")
        }
        .buttonStyle(.plain)
        .padding(.leading, 14).padding(.trailing, 4).padding(.vertical, 5)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 20))
        .overlay(RoundedRectangle(cornerRadius: 20).stroke(.secondary.opacity(0.16)))
        .padding(.horizontal, 10).padding(.vertical, 5)
    }

    private var talkButton: some View {
        Text(pressed && canTalk ? "说话中" : "按住说话")
            .font(.caption.bold()).lineLimit(1).minimumScaleFactor(0.8)
            .frame(minWidth: 64, minHeight: 40)
            .background(pressed && canTalk ? Color.orange : Color.teal.opacity(0.16), in: Capsule())
            .contentShape(Capsule())
            .opacity(canTalk ? 1 : 0.45)
            .gesture(DragGesture(minimumDistance: 0).updating($pressed) { _, state, _ in state = true })
            .onChange(of: pressed) { down in voice.pttActive = down && canTalk }
            .onChange(of: canTalk) { if !$0 { voice.pttActive = false } }
            .onDisappear { voice.pttActive = false }
    }
}
