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
    var stunURLs = "stun:stun.miwifi.com:3478,stun:stun.qq.com:3478,stun:turn.teamspeak.com:3478,stun:stun.l.google.com:19302"
    var maxViewers = 4
    var listenAddr = "127.0.0.1:12345"
    var devicePort = 12346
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
        devicePort = defaults.object(forKey: "DevicePort") as? Int ?? devicePort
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
        defaults.set(devicePort, forKey: "DevicePort")
        defaults.set(enablePreview, forKey: "EnablePreview")
        defaults.set(enableBackgroundKeepAlive, forKey: "EnableBackgroundKeepAlive")
        defaults.set(enableLiveActivity, forKey: "EnableLiveActivity")
    }
}

struct ServerBookmark: Codable, Identifiable, Equatable {
    var id = UUID()
    var name: String
    var address: String
    var nickname: String
    var password = ""
    var defaultChannel = ""
    var hiddenAddressDisplay = true

    static func load(from defaults: UserDefaults = .standard) -> [ServerBookmark] {
        guard let data = defaults.data(forKey: "ServerBookmarks") else { return [] }
        return (try? JSONDecoder().decode([ServerBookmark].self, from: data)) ?? []
    }
}

struct TSServerTree: Codable {
    var serverName = ""
    var selfClientID = 0
    var selfUID = ""
    var selfChannelID = ""
    var channels: [TSChannelNode] = []
    var streams: [TSStreamNode] = []

    enum CodingKeys: String, CodingKey {
        case serverName = "server_name", selfClientID = "self_client_id"
        case selfUID = "self_uid", selfChannelID = "self_channel_id"
        case channels, streams
    }
}

struct TSChannelNode: Codable, Identifiable {
    let id, parentID, name: String
    let order: UInt64
    let clients: [TSClientNode]

    enum CodingKeys: String, CodingKey {
        case id, name, order, clients
        case parentID = "parent_id"
    }
}

struct TSClientNode: Codable, Identifiable {
    let id: Int
    let nickname, uid: String
    let talking, inputMuted, outputMuted, away, streaming: Bool

    enum CodingKeys: String, CodingKey {
        case id, nickname, uid, talking, away, streaming
        case inputMuted = "input_muted", outputMuted = "output_muted"
    }
}

struct TSStreamNode: Codable, Identifiable {
    let id, name: String
    let publisherID: Int
    let publisherName, channelID: String
    let audio: Bool

    enum CodingKeys: String, CodingKey {
        case id, name, audio
        case publisherID = "publisher_id", publisherName = "publisher_name", channelID = "channel_id"
    }
}

struct TSChatMessage: Codable, Identifiable {
    // Local metadata. A client ID can be reused as soon as a member leaves.
    var partnerKey = ""
    var partnerName = ""
    var channelID = ""
    let id, scope: String
    let senderID: Int
    let senderName, senderUID: String
    let targetID: Int
    let text: String
    let timestampMS: Int64
    let outgoing: Bool

    enum CodingKeys: String, CodingKey {
        case id, scope, text, outgoing
        case senderID = "sender_id", senderName = "sender_name", senderUID = "sender_uid"
        case targetID = "target_id", timestampMS = "timestamp_ms"
    }
}

struct EngineStatus: Codable {
    var activeSource = "pc_usb"
    var pcUSBConnected = false
    var deviceScreenConnected = false
    var watchingStreamID = ""
    var serverName = ""
    var selfClientID = 0
    var inputMuted = false
    var outputMuted = false
    var away = false
    var streamName = ""
    var audioFrames: Int64 = 0
    var videoBytes: Int64 = 0
    var keyframes: Int64 = 0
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
        case activeSource = "active_source", pcUSBConnected = "pc_usb_connected"
        case deviceScreenConnected = "device_screen_connected", watchingStreamID = "watching_stream_id"
        case serverName = "server_name", selfClientID = "self_client_id"
        case inputMuted = "input_muted", outputMuted = "output_muted", away
        case streamName = "stream_name", audioFrames = "audio_frames", videoBytes = "video_bytes", keyframes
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
            if settings.serverAddress != oldValue.serverAddress {
                messages.removeAll()
                unreadCounts.removeAll()
            }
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
                voice.stop()
                voice.onEncodedOpus = nil
                keepAlive.stop()
                liveActivity.stop()
            }
        }
    }
    @Published private(set) var busy = false
    @Published private(set) var preview = PreviewRenderer()
    @Published var bookmarks = ServerBookmark.load() {
        didSet {
            if let data = try? JSONEncoder().encode(bookmarks) {
                UserDefaults.standard.set(data, forKey: "ServerBookmarks")
            }
        }
    }
    @Published private(set) var serverTree = TSServerTree()
    @Published private(set) var messages: [TSChatMessage] = []
    @Published var notice: String?
    private var sentPartners: [TSClientNode] = []
    @Published private(set) var unreadCounts: [String: Int] = [:]
    var unreadCount: Int { unreadCounts.values.reduce(0, +) }
    @Published private(set) var activeSource = "pc_usb"
    @Published private(set) var watchPreview = PreviewRenderer()
    @Published private(set) var watchingStreamID = ""
    @Published private(set) var joiningStreamID = ""
    let voice = VoiceAudioEngine()
    private var awayMessage = ""
    private var mutingInput = false
    private var watchToken = UUID()
    private let worker = CoreWorker()
    private lazy var keepAlive = BackgroundKeepAlive { [weak self] in self?.log($0) }
    private let liveActivity = LiveActivityController()
    private var sessionID = UUID()

    func resumeServices() {
        guard running else { return }
        // A single owner configures AVAudioSession. During TS6 voice the
        // silent source lives on the voice mixer, including in listen-only mode.
        if status.connected {
            keepAlive.stop()
            voice.start(keepAlive: settings.enableBackgroundKeepAlive)
        } else {
            voice.stop()
            if settings.enableBackgroundKeepAlive { keepAlive.start() }
            else { keepAlive.stop() }
        }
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
        watchPreview = PreviewRenderer()
        voice.onLog = { [weak self] in self?.log($0) }
        let delegate = MobileDelegate(renderer: preview, watch: watchPreview, voice: voice) { [weak self] event in
            guard let self, sessionID == id else { return }
            switch event {
            case .status(let json): applyStatus(json)
            case .log(let line): log(line)
            case .tree(let json): applyTree(json)
            case .chat(let json): appendMessage(json)
            case .watch(let streamID, let active, let error):
                guard streamID == joiningStreamID || streamID == watchingStreamID else { return }
                if active {
                    watchingStreamID = streamID
                    joiningStreamID = ""
                } else {
                    clearWatch()
                    if !error.isEmpty { reportFailure("观看失败 · " + error) }
                }
            }
        }
        let options = settings
        let source = activeSource
        run {
            do {
                let result = try await self.worker.start(options, source: source, delegate: delegate)
                self.voice.onEncodedOpus = result.send
                self.applyStatus(result.json)
                self.running = true
                self.log("已启动监听 · \(options.listenAddr)")
                if self.status.connected { try await self.loadChannels() }
            } catch {
                if !self.running { self.reset() }
                throw error
            }
        }
        #else
        reportFailure("未生成 Ts6usbcore.xcframework。请先运行 build-ios.sh。")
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

    func useBookmark(_ bookmark: ServerBookmark) {
        guard !running, !busy else { return }
        var next = settings
        next.serverAddress = bookmark.address
        next.nickname = bookmark.nickname
        next.serverPassword = bookmark.password
        next.defaultChannel = bookmark.defaultChannel
        settings = next
    }

    func switchServer(to bookmark: ServerBookmark) {
        guard !busy else { return }
        guard running else { useBookmark(bookmark); return }
        sessionID = UUID()
        running = false
        busy = true
        Task {
            await worker.stop()
            reset()
            busy = false
            useBookmark(bookmark)
            connect()
        }
    }

    func markRead(scope: String? = nil) {
        if let scope { unreadCounts[scope] = nil } else { unreadCounts.removeAll() }
    }

    private func appendMessage(_ json: String) {
        do {
            var message = try JSONDecoder().decode(TSChatMessage.self, from: Data(json.utf8))
            if message.scope == "channel" {
                message.channelID = currentChannelID
            } else if message.scope == "private" || message.scope == "poke" {
                let id = message.outgoing ? message.targetID : message.senderID
                let peer: TSClientNode?
                if message.outgoing, let index = sentPartners.firstIndex(where: { $0.id == id }) {
                    peer = sentPartners.remove(at: index)
                } else {
                    peer = serverTree.channels.lazy.flatMap(\.clients).first { $0.id == id }
                }
                let uid = message.outgoing || message.senderUID.isEmpty ? peer?.uid ?? "" : message.senderUID
                message.partnerKey = uid.isEmpty ? "client:\(id)" : "uid:\(uid)"
                message.partnerName = message.outgoing ? peer?.nickname ?? "成员 \(id)" : message.senderName
            }
            messages.append(message)
            if messages.count > 1000 { messages.removeFirst() }
            if !message.outgoing { unreadCounts[message.scope, default: 0] += 1 }
        } catch { log("无法解析聊天消息 · \(error.localizedDescription)") }
    }

    private func applyTree(_ json: String) {
        do {
            serverTree = try JSONDecoder().decode(TSServerTree.self, from: Data(json.utf8))
            channels = serverTree.channels.map { TSChannel(id: $0.id, name: $0.name) }
        } catch { log("无法解析服务器树 · \(error.localizedDescription)") }
    }

    func setActiveSource(_ mode: String) {
        guard !busy, mode == "pc_usb" || mode == "device_screen" else { return }
        if running { perform(.source(mode)) } else { activeSource = mode }
    }

    func sendChannelMessage(_ text: String) { perform(.channel(text)) }
    func sendServerMessage(_ text: String) { perform(.server(text)) }
    func sendPrivateMessage(clientID: Int, text: String) { send(.direct(clientID, text), to: clientID) }
    func pokeClient(clientID: Int, message: String) { send(.poke(clientID, message), to: clientID) }

    private func send(_ command: Command, to id: Int) {
        guard running, status.connected, !busy,
              let peer = serverTree.channels.lazy.flatMap(\.clients).first(where: { $0.id == id }) else { return }
        sentPartners.append(peer)
        run {
            do {
                let json = try await self.worker.perform(command)
                self.applyStatus(json)
            } catch {
                if let index = self.sentPartners.lastIndex(where: { $0.id == id }) {
                    self.sentPartners.remove(at: index)
                }
                throw error
            }
        }
    }
    func setNickname(_ name: String) { perform(.nickname(name.trimmingCharacters(in: .whitespacesAndNewlines))) }
    func toggleInputMute() { setSelfState(!status.inputMuted, status.outputMuted, status.away, awayMessage) }
    func toggleOutputMute() { setSelfState(status.inputMuted, !status.outputMuted, status.away, awayMessage) }
    func setAway(_ away: Bool, message: String = "") {
        setSelfState(status.inputMuted, status.outputMuted, away, away ? message : "")
    }

    private func setSelfState(_ input: Bool, _ output: Bool, _ away: Bool, _ message: String) {
        guard running, status.connected, !busy else { return }
        // Go rejects even an end marker once the mute has taken effect.
        mutingInput = input
        if input { voice.inputMuted = true }
        run {
            defer {
                self.mutingInput = false
                self.voice.inputMuted = self.status.inputMuted
            }
            let json = try await self.worker.perform(.state(input, output, away, message))
            self.awayMessage = message
            self.applyStatus(json)
        }
    }

    // Identity data is returned directly to the caller, never published or logged.
    func exportIdentity() async throws -> String { try await worker.exportIdentity() }
    func importIdentity(_ raw: String) async throws {
        guard !running, !busy else {
            throw NSError(domain: "TS6USBStream", code: 2,
                          userInfo: [NSLocalizedDescriptionKey: "请先断开连接再导入身份"])
        }
        busy = true
        defer { busy = false }
        try await worker.importIdentity(raw)
        messages.removeAll()
    }

    func startWatch(streamID: String) {
        let stream = streamID.trimmingCharacters(in: .whitespacesAndNewlines)
        guard running, status.connected, !stream.isEmpty,
              watchingStreamID.isEmpty, joiningStreamID.isEmpty else { return }
        watchPreview.clear()
        let ticket = UUID()
        watchToken = ticket
        joiningStreamID = stream
        Task {
            guard watchToken == ticket else { return }
            do { try await worker.startWatch(stream) }
            catch {
                guard watchToken == ticket else { return }
                clearWatch()
                reportFailure("观看失败 · \(error.localizedDescription)")
            }
        }
    }

    func stopWatch() {
        guard !joiningStreamID.isEmpty || !watchingStreamID.isEmpty else { return }
        let ticket = watchToken
        Task {
            guard watchToken == ticket else { return }
            do { try await worker.stopWatch() }
            catch { if watchToken == ticket { log("停止观看失败 · \(error.localizedDescription)") } }
            if watchToken == ticket { clearWatch() }
        }
    }

    private func clearWatch() {
        watchToken = UUID()
        joiningStreamID = ""
        watchingStreamID = ""
        watchPreview.clear()
        voice.stopWatchAudio()
    }

    func requestWatchKeyframe() {
        guard running else { return }
        Task { await worker.requestWatchKeyframe() }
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
        applyTree(await worker.tree())
    }

    private func run(_ operation: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        busy = true
        Task {
            defer { busy = false }
            do { try await operation() }
            catch { reportFailure("操作失败 · \(error.localizedDescription)") }
        }
    }

    private func applyStatus(_ json: String) {
        do {
            let next = try JSONDecoder().decode(EngineStatus.self, from: Data(json.utf8))
            if status.pcUSBConnected != next.pcUSBConnected {
                log(next.pcUSBConnected ? "已连接电脑" : "电脑已断开")
            }
            if status.deviceScreenConnected != next.deviceScreenConnected {
                log(next.deviceScreenConnected ? "已连接本机屏幕" : "本机屏幕已断开")
            }
            if status.activeSource != next.activeSource || (status.usbConnected && !next.usbConnected) {
                preview.clear()
            }
            activeSource = next.activeSource
            let connectionChanged = status.connected != next.connected
            if connectionChanged {
                log(next.connected ? "TS6 已连接" : "TS6 已断开")
                if !next.connected {
                    channels = []
                    serverTree = TSServerTree()
                    clearWatch()
                }
            }
            if status.publishing != next.publishing {
                log(next.publishing ? "已开始共享屏幕" : "已停止共享")
            }
            status = next
            if !mutingInput && voice.inputMuted != next.inputMuted { voice.inputMuted = next.inputMuted }
            if voice.outputMuted != next.outputMuted { voice.outputMuted = next.outputMuted }
            if connectionChanged { resumeServices() } else { updateActivity() }
        } catch {
            log("无法解析引擎状态 · \(error.localizedDescription)")
        }
    }

    private func reset() {
        sessionID = UUID()
        preview.attach(nil)
        clearWatch()
        watchPreview.attach(nil)
        serverTree = TSServerTree()
        messages.removeAll { !$0.partnerKey.hasPrefix("uid:") }
        sentPartners.removeAll()
        unreadCounts.removeAll()
        awayMessage = ""
        status = EngineStatus()
        channels = []
        running = false
    }

    private func reportFailure(_ line: String) {
        log(line)
        notice = "操作未完成，请在设置中查看诊断日志。"
    }

    private func log(_ line: String) {
        let time = Date.now.formatted(date: .omitted, time: .standard)
        let password = settings.serverPassword
        let message = password.isEmpty ? line : line.replacingOccurrences(of: password, with: "••••")
        logs.insert("\(time)  \(message)", at: 0)
        if logs.count > 80 { logs.removeLast() }
    }
}

private enum Command {
    case startPublish, stopPublish, move(String), source(String)
    case channel(String), server(String), direct(Int, String), poke(Int, String)
    case state(Bool, Bool, Bool, String), nickname(String)
}

// Serialize lifecycle and signaling here. Go explicitly permits concurrent
// real-time voice writes and cancellation of a blocking StartWatch.
private actor CoreWorker {
    #if canImport(Ts6usbcore)
    private var engine: Ts6usbcoreEngine?
    private var replayRelay: ReplayKitPortRelay?
    private var joining: Task<Void, Error>?

    private func makeEngine(_ settings: EngineSettings, source: String,
                            delegate: MobileDelegate?) throws -> Ts6usbcoreEngine {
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
        config.deviceListenAddr = "127.0.0.1:\(settings.devicePort)"
        config.activeSource = source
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
        return core
    }

    func start(_ settings: EngineSettings, source: String, delegate: MobileDelegate) throws
        -> (json: String, send: (Data) -> Void) {
        let core = try makeEngine(settings, source: source, delegate: delegate)
        core.setClientDelegate(delegate)
        core.setVoiceDelegate(delegate)
        core.setWatchDelegate(delegate)
        try core.start()
        if settings.devicePort != 12346 {
            do {
                replayRelay = try ReplayKitPortRelay(port: settings.devicePort) { [weak delegate] line in
                    delegate?.onLog("ReplayKit", message: line)
                }
            } catch {
                core.stop()
                throw error
            }
        }
        engine = core
        return (core.statusJSON(), { [weak core, weak delegate] packet in
            do { try core?.sendVoiceOpus(packet) }
            catch { delegate?.voiceError(error) }
        })
    }

    // The identity file belongs to Config. An offline engine can validate,
    // import or export it without starting listeners or connecting to TS6.
    private func identityEngine() throws -> Ts6usbcoreEngine {
        if let engine { return engine }
        return try makeEngine(EngineSettings(), source: "pc_usb", delegate: nil)
    }

    // The Objective-C generator can mark NSString results nonnull even
    // for (string, error). In that case Swift retains the NSError argument.
    // Resolve the actual imported method type at compile time.
    private func readExport(_ export: (AutoreleasingUnsafeMutablePointer<NSError?>?) -> String) throws -> String {
        var error: NSError?
        let raw = export(&error)
        if let error { throw error }
        return raw
    }

    private func readExport(_ export: () throws -> String) throws -> String { try export() }

    func exportIdentity() throws -> String {
        let core = try identityEngine()
        return try readExport(core.exportIdentity)
    }
    func importIdentity(_ raw: String) throws { try identityEngine().importIdentity(raw) }

    func startWatch(_ id: String) async throws {
        guard let engine, joining == nil else { throw CancellationError() }
        // Approval can take 25 seconds. Leave this actor free for StopWatch,
        // disconnect, messages and mute changes throughout negotiation.
        let task = Task.detached(priority: .userInitiated) {
            try Task.checkCancellation()
            try engine.startWatch(id)
            // Stop may have raced ahead of Go installing the pending watch.
            if Task.isCancelled { try engine.stopWatch() }
        }
        joining = task
        defer { if joining == task { joining = nil } }
        try await task.value
    }

    func stopWatch() throws {
        joining?.cancel()
        try engine?.stopWatch()
    }

    func requestWatchKeyframe() { engine?.requestWatchKeyframe() }
    func tree() -> String { engine?.serverTreeJSON() ?? "{}" }
    private func releaseDelegates() {
        engine?.setVoiceDelegate(nil)
        engine?.setClientDelegate(nil)
        engine?.setWatchDelegate(nil)
    }

    func stop() {
        replayRelay?.stop()
        replayRelay = nil
        joining?.cancel()
        joining = nil
        releaseDelegates()
        engine?.stop()
        engine = nil
    }

    func perform(_ command: Command) throws -> String {
        guard let engine else { throw CancellationError() }
        switch command {
        case .startPublish: try engine.startPublish()
        case .stopPublish: try engine.stopPublish()
        case .move(let id): try engine.move(toChannel: id)
        case .source(let mode): try engine.setActiveSource(mode)
        case .channel(let text): try engine.sendChannelMessage(text)
        case .server(let text): try engine.sendServerMessage(text)
        case .direct(let id, let text): try engine.sendPrivateMessage(id, text: text)
        case .poke(let id, let message): try engine.pokeClient(id, message: message)
        case .nickname(let name): try engine.setNickname(name)
        case .state(let input, let output, let away, let message):
            try engine.setSelfState(input, outputMuted: output, away: away, awayMessage: message)
        }
        return engine.statusJSON()
    }

    func channels() -> String { engine?.listChannelsJSON() ?? "[]" }
    func requestKeyframe() { engine?.requestKeyframe() }
    #else
    func stop() {}
    func startWatch(_ id: String) throws { throw CancellationError() }
    func stopWatch() throws { throw CancellationError() }
    func requestWatchKeyframe() {}
    func tree() -> String { "{}" }
    func exportIdentity() throws -> String { throw CancellationError() }
    func importIdentity(_ raw: String) throws { throw CancellationError() }
    func perform(_ command: Command) throws -> String { throw CancellationError() }
    func channels() -> String { "[]" }
    func requestKeyframe() {}
    #endif
}

#if canImport(Ts6usbcore)
private final class MobileDelegate: NSObject, Ts6usbcoreDelegateProtocol, Ts6usbcoreClientDelegateProtocol,
                                    Ts6usbcoreVoiceDelegateProtocol, Ts6usbcoreWatchDelegateProtocol {
    enum Event {
        case status(String), log(String), tree(String), chat(String)
        case watch(String, Bool, String)
    }
    private let watch: PreviewRenderer
    private weak var voice: VoiceAudioEngine?
    private var lastVoiceError = -Double.infinity
    private let renderer: PreviewRenderer
    private let deliver: @MainActor (Event) -> Void

    init(renderer: PreviewRenderer, watch: PreviewRenderer, voice: VoiceAudioEngine,
         deliver: @escaping @MainActor (Event) -> Void) {
        self.renderer = renderer
        self.watch = watch
        self.voice = voice
        self.deliver = deliver
        super.init()
    }

    func onTreeJSON(_ treeJSON: String?) {
        guard let treeJSON else { return }
        DispatchQueue.main.async { [deliver] in deliver(.tree(treeJSON)) }
    }

    func onChatMessageJSON(_ messageJSON: String?) {
        guard let messageJSON else { return }
        DispatchQueue.main.async { [deliver] in deliver(.chat(messageJSON)) }
    }

    func onVoicePacket(_ clientID: Int, opus: Data?, codec: Int, seq: Int) {
        // TeamSpeak Opus Voice and Opus Music. Ignore legacy non-Opus codecs.
        guard codec == 4 || codec == 5 else { return }
        voice?.playOpus(clientID: clientID, data: opus ?? Data(), seq: seq)
    }

    func onWatchAudioOpus(_ opus: Data?) {
        guard let opus else { return }
        voice?.playOpus(clientID: 0, data: opus, seq: -1)
    }

    func onWatchVideoFrame(_ annexB: Data?, keyframe: Bool, timestampUs: Int64) {
        guard let annexB else { return }
        watch.receive(annexB, keyframe: keyframe, timestampUs: timestampUs)
    }

    func onWatchState(_ streamID: String?, active: Bool, errMsg: String?) {
        guard let streamID else { return }
        DispatchQueue.main.async { [deliver] in deliver(.watch(streamID, active, errMsg ?? "")) }
    }

    // Called only by the serial microphone worker.
    func voiceError(_ error: Error) {
        let now = ProcessInfo.processInfo.systemUptime
        guard now - lastVoiceError >= 5 else { return }
        lastVoiceError = now
        onLog("voice", message: error.localizedDescription)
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
