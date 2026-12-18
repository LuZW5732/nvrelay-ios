import ActivityKit
import UIKit

@MainActor
final class LiveActivityController {
    private typealias Stream = Activity<StreamActivityAttributes>
    private typealias State = StreamActivityAttributes.ContentState

    private var activity: Stream?
    private var lastSent: State?
    private var pending: State?
    private var sending = false
    private var attemptedStart = false

    init() {
        // The in-process Go engine cannot survive an app termination.
        if #available(iOS 16.2, *) {
            for old in Stream.activities {
                Task { await old.end(nil, dismissalPolicy: .immediate) }
            }
        }
    }

    func update(status: EngineStatus, settings: EngineSettings, log: (String) -> Void) {
        guard #available(iOS 16.2, *) else { return }
        let state = State(usbConnected: status.usbConnected, ts6Connected: status.connected,
                          publishing: status.publishing, viewers: status.viewers,
                          maxViewers: settings.maxViewers, fps: status.fps,
                          width: status.width, height: status.height)

        if let activity {
            guard activity.activityState == .active || activity.activityState == .stale else {
                // Respect a dismissal until the next stream or explicit toggle.
                self.activity = nil
                return
            }
            guard state != (pending ?? lastSent) else { return }
            pending = state
            sendChanges(to: activity)
            return
        }

        // A connection may finish while backgrounded. Retry on foreground entry.
        guard !attemptedStart, UIApplication.shared.applicationState == .active else { return }
        attemptedStart = true
        guard ActivityAuthorizationInfo().areActivitiesEnabled else {
            log("实时活动不可用 · 请检查系统设置中的实时活动权限")
            return
        }
        let attributes = StreamActivityAttributes(streamName: settings.streamName)
        do {
            activity = try Stream.request(attributes: attributes,
                                          content: ActivityContent(state: state, staleDate: nil),
                                          pushType: nil)
            lastSent = state
        } catch {
            let details = "\(error.localizedDescription) \(String(reflecting: error)) \((error as NSError).userInfo)"
            if details.localizedCaseInsensitiveContains("NSSupportsLiveActivities") {
                log("实时活动启动失败 · 侧载或重签名工具必须保留主应用和小组件 Info.plist 中的 "
                    + "NSSupportsLiveActivities 键，以及内嵌的 PlugIns/TS6USBStreamWidget.appex · "
                    + error.localizedDescription)
            } else {
                log("实时活动启动失败 · 请检查小组件扩展和签名 · \(error.localizedDescription)")
            }
        }
    }

    // Serialize updates and keep only the newest snapshot while ActivityKit is busy.
    private func sendChanges(to stream: Stream) {
        guard !sending else { return }
        sending = true
        Task {
            while activity?.id == stream.id, let next = pending {
                pending = nil
                if next != lastSent {
                    lastSent = next
                    await stream.update(ActivityContent(state: next, staleDate: nil))
                }
            }
            if activity?.id == stream.id { sending = false }
        }
    }

    func stop() {
        if let activity {
            Task { await activity.end(nil, dismissalPolicy: .immediate) }
        }
        activity = nil
        pending = nil
        lastSent = nil
        sending = false
        attemptedStart = false
    }
}
