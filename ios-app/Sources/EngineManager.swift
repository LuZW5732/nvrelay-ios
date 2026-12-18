import Foundation
import Combine
import UIKit

#if canImport(Ts6usbcore)
import Ts6usbcore
#elseif REQUIRE_TS6_CORE
#error("Release packaging requires the generated Ts6usbcore module")
#endif

struct EngineSettings {
    var serverAddress = ""
    var nickname = "TS6USBStream"
    var serverPassword = ""
    var defaultChannel = ""
    var streamName = "PC 屏幕"
    var stunURLs = "stun:turn.teamspeak.com:3478,stun:stun.l.google.com:19302"
    var maxViewers = 4
    var listenAddr = "127.0.0.1:12345"
    var enablePreview = true
    var enableBackgroundKeepAlive = true
    var enableLiveActivity = true

    init(defaults: UserDefaults = .standard) {
        serverAddress = defaults.string(forKey: "ServerAddress") ?? serverAddress
        nickname = defaults.string(forKey: "Nickname") ?? nickname
        serverPassword = defaults.string(forKey: "ServerPassword") ?? serverPassword
        defaultChannel = defaults.string(forKey: "DefaultChannel") ?? defaultChannel
        streamName = defaults.string(forKey: "StreamName") ?? streamName
        stunURLs = defaults.string(forKey: "StunURLs") ?? stunURLs
        maxViewers = defaults.object(forKey: "MaxViewers") as? Int ?? maxViewers
        listenAddr = defaults.string(forKey: "ListenAddr") ?? listenAddr
        enablePreview = defaults.object(forKey: "EnablePreview") as? Bool ?? enablePreview
        enableBackgroundKeepAlive = defaults.object(forKey: "EnableBackgroundKeepAlive") as? Bool ?? enableBackgroundKeepAlive
        enableLiveActivity = defaults.object(forKey: "EnableLiveActivity") as? Bool ?? enableLiveActivity
    }

    func save(to defaults: UserDefaults = .standard) {
        defaults.set(serverAddress, forKey: "ServerAddress")
        defaults.set(nickname, forKey: "Nickname")
        defaults.set(serverPassword, forKey: "ServerPassword")
        defaults.set(defaultChannel, forKey: "DefaultChannel")
        defaults.set(streamName, forKey: "StreamName")
        defaults.set(stunURLs, forKey: "StunURLs")
        defaults.set(maxViewers, forKey: "MaxViewers")
        defaults.set(listenAddr, forKey: "ListenAddr")
        defaults.set(enablePreview, forKey: "EnablePreview")
        defaults.set(enableBackgroundKeepAlive, forKey: "EnableBackgroundKeepAlive")
        defaults.set(enableLiveActivity, forKey: "EnableLiveActivity")
    }
}

struct EngineStatus: Codable {
    var connected = false
    var usbConnected = false
    var publishing = false
    var viewers = 0
    var width = 0
    var height = 0
    var fps = 0
    var videoFrames: Int64 = 0
    var channelID = ""
    var lastError = ""

    enum CodingKeys: String, CodingKey {
        case connected = "ts6_connected"
        case usbConnected = "usb_connected"
        case videoFrames = "video_frames"
        case channelID = "channel_id"
        case lastError = "last_error"
        case publishing, viewers, width, height, fps
    }
}

struct TSChannel: Codable, Identifiable {
    let id: String
    let name: String
}

@MainActor
final class EngineManager: ObservableObject {
    @Published var settings = EngineSettings() {
        didSet {
            settings.save()
            if settings.enableBackgroundKeepAlive != oldValue.enableBackgroundKeepAlive ||
                settings.enableLiveActivity != oldValue.enableLiveActivity {
                resumeServices()
            }
        }
    }
    @Published private(set) var status = EngineStatus()
    @Published private(set) var channels: [TSChannel] = []
    @Published private(set) var logs: [String] = []
    @Published private(set) var running = false {
        didSet {
            guard oldValue != running else { return }
            UIApplication.shared.isIdleTimerDisabled = running
            if running {
                resumeServices()
            } else {
                keepAlive.stop()
                liveActivity.stop()
            }
        }
    }
    @Published private(set) var busy = false
    @Published private(set) var preview = PreviewRenderer()
    private let worker = CoreWorker()
    private lazy var keepAlive = BackgroundKeepAlive { [weak self] in self?.log($0) }
    private let liveActivity = LiveActivityController()
    private var sessionID = UUID()

    func resumeServices() {
        guard running else { return }
        if settings.enableBackgroundKeepAlive { keepAlive.start() }
        else { keepAlive.stop() }
        if settings.enableLiveActivity { updateActivity() }
        else { liveActivity.stop() }
    }

    private func updateActivity() {
        guard running, settings.enableLiveActivity else { return }
        liveActivity.update(status: status, settings: settings, log: log)
    }

    func connect() {
        guard !running, !busy else { return }
        #if canImport(Ts6usbcore)
        let id = UUID()
        sessionID = id
        preview = PreviewRenderer()
        let delegate = MobileDelegate(renderer: preview) { [weak self] event in
            guard let self, sessionID == id else { return }
            switch event {
            case .status(let json): applyStatus(json)
            case .log(let line): log(line)
            }
        }
        let options = settings
        run {
            do {
                let json = try await self.worker.start(options, delegate: delegate)
                self.applyStatus(json)
                self.running = true
                self.log("已启动监听 · \(options.listenAddr)")
                if self.status.connected { try await self.loadChannels() }
            } catch {
                if !self.running { self.reset() }
                throw error
            }
        }
        #else
        log("未生成 Ts6usbcore.xcframework。请先运行 build-ios.sh。")
        #endif
    }

    func disconnect() {
        guard running, !busy else { return }
        sessionID = UUID()
        running = false
        run {
            await self.worker.stop()
            self.reset()
            self.log("已停止监听并断开连接")
        }
    }

    func startPublish() { perform(.startPublish) }
    func stopPublish() { perform(.stopPublish) }
    func moveToChannel(id: String) {
        guard !id.isEmpty else { return }
        perform(.move(id))
    }

    func requestKeyframe() {
        guard running, status.usbConnected else { return }
        Task { await worker.requestKeyframe() }
    }

    func refreshChannels() {
        guard running, status.connected else { return }
        run { try await self.loadChannels() }
    }

    private func perform(_ command: Command) {
        guard running else { return }
        run {
            let json = try await self.worker.perform(command)
            self.applyStatus(json)
        }
    }

    private func loadChannels() async throws {
        let json = await worker.channels()
        channels = try JSONDecoder().decode([TSChannel].self, from: Data(json.utf8))
    }

    private func run(_ operation: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        busy = true
        Task {
            defer { busy = false }
            do { try await operation() }
            catch { log("操作失败 · \(error.localizedDescription)") }
        }
    }

    private func applyStatus(_ json: String) {
        do {
            let next = try JSONDecoder().decode(EngineStatus.self, from: Data(json.utf8))
            if status.usbConnected != next.usbConnected {
                log(next.usbConnected ? "已连接电脑" : "电脑已断开")
                if !next.usbConnected { preview.clear() }
            }
            if status.connected != next.connected {
                log(next.connected ? "TS6 已连接" : "TS6 已断开")
                if !next.connected { channels = [] }
            }
            if status.publishing != next.publishing {
                log(next.publishing ? "已开始共享屏幕" : "已停止共享")
            }
            status = next
            updateActivity()
        } catch {
            log("无法解析引擎状态 · \(error.localizedDescription)")
        }
    }

    private func reset() {
        sessionID = UUID()
        preview.attach(nil)
        status = EngineStatus()
        channels = []
        running = false
    }

    private func log(_ line: String) {
        let time = Date.now.formatted(date: .omitted, time: .standard)
        let password = settings.serverPassword
        let message = password.isEmpty ? line : line.replacingOccurrences(of: password, with: "••••")
        logs.insert("\(time)  \(message)", at: 0)
        if logs.count > 80 { logs.removeLast() }
    }
}

private enum Command { case startPublish, stopPublish, move(String) }

// Go Start/Stop and TS6 operations may block on networking. Keep all engine
// references inside this actor and never wait synchronously for the main actor.
private actor CoreWorker {
    #if canImport(Ts6usbcore)
    private var engine: Ts6usbcoreEngine?

    func start(_ settings: EngineSettings, delegate: MobileDelegate) throws -> String {
        let documents = try FileManager.default.url(for: .documentDirectory, in: .userDomainMask,
                                                    appropriateFor: nil, create: true)
        let config = Ts6usbcoreConfig()
        config.serverAddress = settings.serverAddress
        config.nickname = settings.nickname
        config.serverPassword = settings.serverPassword
        config.identityPath = documents.appendingPathComponent("ts6_identity.key").path
        config.defaultChannel = settings.defaultChannel
        config.streamName = settings.streamName
        config.listenAddr = settings.listenAddr
        config.iceUDPPort = 0
        config.stunURLs = settings.stunURLs
        config.maxViewers = settings.maxViewers
        // Config is copied at startup. Keep the callback available for live toggles.
        // A detached renderer rejects frames before copying or decoding them.
        config.enablePreview = true

        var error: NSError?
        guard let core = Ts6usbcoreNewEngine(config, delegate, &error) else {
            throw error ?? NSError(domain: "TS6USBStream", code: 1,
                                   userInfo: [NSLocalizedDescriptionKey: "无法创建 Go 引擎"])
        }
        try core.start()
        engine = core
        return core.statusJSON()
    }

    func stop() {
        engine?.stop()
        engine = nil
    }

    func perform(_ command: Command) throws -> String {
        guard let engine else { throw CancellationError() }
        switch command {
        case .startPublish: try engine.startPublish()
        case .stopPublish: try engine.stopPublish()
        case .move(let id): try engine.move(toChannel: id)
        }
        return engine.statusJSON()
    }

    func channels() -> String { engine?.listChannelsJSON() ?? "[]" }
    func requestKeyframe() { engine?.requestKeyframe() }
    #else
    func stop() {}
    func perform(_ command: Command) throws -> String { throw CancellationError() }
    func channels() -> String { "[]" }
    func requestKeyframe() {}
    #endif
}

#if canImport(Ts6usbcore)
private final class MobileDelegate: NSObject, Ts6usbcoreDelegateProtocol {
    enum Event { case status(String), log(String) }
    private let renderer: PreviewRenderer
    private let deliver: @MainActor (Event) -> Void

    init(renderer: PreviewRenderer, deliver: @escaping @MainActor (Event) -> Void) {
        self.renderer = renderer
        self.deliver = deliver
        super.init()
    }

    func onStatusJSON(_ statusJSON: String?) {
        guard let statusJSON else { return }
        DispatchQueue.main.async { [deliver] in deliver(.status(statusJSON)) }
    }

    func onVideoFrame(_ annexB: Data?, keyframe: Bool, timestampUs: Int64) {
        guard let annexB else { return }
        renderer.receive(annexB, keyframe: keyframe, timestampUs: timestampUs)
    }

    func onLog(_ level: String?, message: String?) {
        guard let message else { return }
        DispatchQueue.main.async { [deliver] in deliver(.log("[\(level ?? "Go")] \(message)")) }
    }
}
#endif
