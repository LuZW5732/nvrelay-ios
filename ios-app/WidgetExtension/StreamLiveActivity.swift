import ActivityKit
import SwiftUI
import WidgetKit

@main
struct TS6USBStreamWidgetBundle: WidgetBundle {
    var body: some Widget {
        StreamLiveActivityWidget()
    }
}

private extension StreamActivityAttributes.ContentState {
    var status: String {
        if publishing { return "共享中" }
        return usbConnected || ts6Connected ? "已连接" : "等待电脑"
    }

    var tint: Color {
        if publishing { return .mint }
        return usbConnected || ts6Connected ? .cyan : .orange
    }

    var symbol: String {
        publishing ? "dot.radiowaves.left.and.right" : "cable.connector"
    }

    var video: String {
        guard usbConnected, width > 0, height > 0, fps > 0 else { return "等待画面" }
        return "\(width)×\(height) · \(fps) FPS"
    }

    var compact: String {
        guard publishing else { return "USB" }
        return (1...99).contains(viewers) ? "\(viewers)人" : "LIVE"
    }
}

struct StreamLiveActivityWidget: Widget {
    var body: some WidgetConfiguration {
        ActivityConfiguration(for: StreamActivityAttributes.self) { context in
            let state = context.state
            VStack(spacing: 12) {
                HStack {
                    Label(title(context), systemImage: state.symbol)
                        .font(.headline)
                    Spacer(minLength: 6)
                    badge(state)
                }
                HStack {
                    Text(state.video)
                    Spacer(minLength: 6)
                    viewers(state)
                }
                .font(.subheadline)
                .monospacedDigit()
                .minimumScaleFactor(0.7)
            }
            .lineLimit(1)
            .padding(16)
            .foregroundStyle(.white)
            .activityBackgroundTint(Color(white: 0.08))
            .activitySystemActionForegroundColor(.white)
        } dynamicIsland: { context in
            let state = context.state
            return DynamicIsland {
                DynamicIslandExpandedRegion(.leading) {
                    VStack(alignment: .leading, spacing: 5) {
                        Text(title(context)).font(.headline).lineLimit(1)
                        badge(state)
                    }
                }
                DynamicIslandExpandedRegion(.trailing) {
                    viewers(state).font(.subheadline)
                }
                DynamicIslandExpandedRegion(.bottom) {
                    HStack {
                        Label(state.usbConnected ? "USB 已连接" : "USB 未连接",
                              systemImage: "cable.connector")
                            .foregroundStyle(state.usbConnected ? Color.mint : Color.orange)
                        Spacer(minLength: 6)
                        Text(state.video).monospacedDigit()
                    }
                    .font(.caption)
                    .lineLimit(1)
                    .minimumScaleFactor(0.75)
                    .padding(.top, 6)
                }
            } compactLeading: {
                HStack(spacing: 4) {
                    Circle().frame(width: 5, height: 5)
                    Image(systemName: state.symbol)
                }
                .foregroundStyle(state.tint)
                .accessibilityLabel(Text(state.status))
            } compactTrailing: {
                Text(state.compact)
                    .font(.caption.bold().monospacedDigit())
                    .foregroundStyle(state.tint)
            } minimal: {
                Image(systemName: state.symbol)
                    .foregroundStyle(state.tint)
                    .accessibilityLabel(Text(state.status))
            }
            .keylineTint(state.tint)
        }
    }

    private func title(_ context: ActivityViewContext<StreamActivityAttributes>) -> String {
        let name = context.attributes.streamName
        return name.isEmpty ? "TS6 USB Stream" : name
    }

    private func badge(_ state: StreamActivityAttributes.ContentState) -> some View {
        Text(state.status)
            .font(.caption.bold())
            .foregroundStyle(state.tint)
            .padding(.horizontal, 9)
            .padding(.vertical, 4)
            .background(state.tint.opacity(0.16), in: Capsule())
            .fixedSize()
    }

    private func viewers(_ state: StreamActivityAttributes.ContentState) -> some View {
        Text("观众 \(state.viewers)/\(state.maxViewers)")
            .monospacedDigit()
            .lineLimit(1)
            .minimumScaleFactor(0.7)
    }
}
