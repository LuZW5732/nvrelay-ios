import AVFoundation
import AudioToolbox
import Combine
import Foundation

enum VoiceTransmitMode: String, CaseIterable, Codable { case vad, ptt, open }

@MainActor
final class VoiceAudioEngine: ObservableObject {
    @Published var transmitMode: VoiceTransmitMode = .vad {
        didSet {
            UserDefaults.standard.set(transmitMode.rawValue, forKey: "VoiceTransmitMode")
            if pttActive { pttActive = false }
            update()
        }
    }
    @Published var vadThresholdDB: Float = -45 {
        didSet { UserDefaults.standard.set(vadThresholdDB, forKey: "VoiceVADThreshold"); update() }
    }
    @Published var vadHoldMs: Double = 550 {
        didSet { UserDefaults.standard.set(vadHoldMs, forKey: "VoiceVADHoldMs"); update() }
    }
    @Published var inputGain: Float = 1 {
        didSet { UserDefaults.standard.set(inputGain, forKey: "VoiceInputGain"); update() }
    }
    @Published var outputGain: Float = 1 {
        didSet { UserDefaults.standard.set(outputGain, forKey: "VoiceOutputGain"); update() }
    }
    @Published var inputMuted = false { didSet { update() } }
    @Published var outputMuted = false { didSet { update() } }
    @Published var pttActive = false { didSet { update() } }
    @Published private(set) var micLevelDB: Float = -120
    @Published private(set) var transmitting = false
    @Published private(set) var listenOnly = true

    // Invoked on the audio worker, never on the render thread.
    var onEncodedOpus: ((Data) -> Void)? { didSet { update() } }
    var onLog: ((String) -> Void)?
    private let session = AVAudioSession.sharedInstance()
    private nonisolated let audio = VoiceGraph()
    private var observers = [NSObjectProtocol]()
    private var active = false
    private var interrupted = false
    private var keepAlive = false
    private var requesting = false
    private var generation = 0

    init() {
        let defaults = UserDefaults.standard
        transmitMode = VoiceTransmitMode(rawValue: defaults.string(forKey: "VoiceTransmitMode") ?? "") ?? .vad
        vadThresholdDB = min(-15, max(-65, defaults.object(forKey: "VoiceVADThreshold") as? Float ?? -45))
        vadHoldMs = min(1200, max(200, defaults.object(forKey: "VoiceVADHoldMs") as? Double ?? 550))
        inputGain = min(2, max(0, defaults.object(forKey: "VoiceInputGain") as? Float ?? 1))
        outputGain = min(2, max(0, defaults.object(forKey: "VoiceOutputGain") as? Float ?? 1))
    }

    private func update() {
        let controls = VoiceGraph.Controls(mode: transmitMode, threshold: vadThresholdDB, vadHoldMs: vadHoldMs,
            inputGain: inputGain, outputGain: outputGain, inputMuted: inputMuted,
            outputMuted: outputMuted, pressed: pttActive, send: onEncodedOpus)
        audio.configure(controls)
    }

    func start(keepAlive: Bool = true) {
        let changed = self.keepAlive != keepAlive
        self.keepAlive = keepAlive
        if !active {
            active = true
            observe()
        } else if !changed && audio.running && listenOnly == (session.recordPermission != .granted) {
            return
        }
        restart()
    }

    private func restart() {
        guard active, !interrupted else { return }
        generation &+= 1
        let ticket = generation
        audio.stop()
        micLevelDB = -120
        transmitting = false
        listenOnly = true
        do {
            try session.setCategory(.playAndRecord, mode: .voiceChat,
                options: [.mixWithOthers, .defaultToSpeaker, .allowBluetooth, .allowBluetoothA2DP])
            try? session.setPreferredSampleRate(48_000)
            try? session.setPreferredIOBufferDuration(0.02)
            try session.setActive(true)
            update()
            let record = session.recordPermission == .granted
            let report: (Float, Bool) -> Void = { [weak self] level, speaking in
                DispatchQueue.main.async {
                    guard let self, self.generation == ticket else { return }
                    self.micLevelDB = level
                    self.transmitting = speaking
                }
            }
            let log: (String) -> Void = { [weak self] line in
                DispatchQueue.main.async { self?.onLog?(line) }
            }
            do {
                let capturing = try audio.start(capture: record, keepAlive: keepAlive, report: report, log: log)
                listenOnly = !capturing
            } catch where record {
                audio.stop()
                _ = try audio.start(capture: false, keepAlive: keepAlive, report: report, log: log)
            }
            if record && listenOnly { onLog?("麦克风或 Opus 编码器不可用，已切换为仅收听") }
            if session.recordPermission == .denied { onLog?("未授权麦克风，语音频道仅收听") }
            if session.recordPermission == .undetermined && !requesting {
                requesting = true
                session.requestRecordPermission { [weak self] _ in
                    DispatchQueue.main.async {
                        self?.requesting = false
                        self?.restart()
                    }
                }
            }
        } catch {
            audio.stop()
            onLog?("语音启动失败 · \(error.localizedDescription)")
        }
    }

    func stop() {
        guard active else { return }
        active = false
        generation &+= 1
        observers.forEach { NotificationCenter.default.removeObserver($0) }
        observers.removeAll()
        audio.stop()
        interrupted = false
        pttActive = false
        listenOnly = true
        micLevelDB = -120
        transmitting = false
        try? session.setActive(false, options: [.notifyOthersOnDeactivation])
    }

    // Go worker threads can submit packets even while the UI is busy.
    nonisolated func playOpus(clientID: Int, data: Data, seq: Int) {
        audio.play(clientID: clientID, packet: data, seq: seq)
    }

    // Client IDs are positive. Reserve zero for the independent watch audio track.
    func stopWatchAudio() { audio.removeWatch() }

    private func observe() {
        let center = NotificationCenter.default
        let names = [AVAudioSession.interruptionNotification, AVAudioSession.mediaServicesWereResetNotification,
                     AVAudioSession.routeChangeNotification, Notification.Name.AVAudioEngineConfigurationChange]
        for name in names {
            observers.append(center.addObserver(forName: name, object: nil, queue: nil) { [weak self] note in
                // AVAudioEngine may post while holding internal locks. Return
                // before rebuilding the graph or synchronizing with its queue.
                DispatchQueue.main.async { [weak self] in
                    guard let self, self.active else { return }
                    switch name {
                    case AVAudioSession.interruptionNotification:
                        guard let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt else { return }
                        self.interrupted = raw == AVAudioSession.InterruptionType.began.rawValue
                        if self.interrupted {
                            self.generation &+= 1
                            self.audio.stop()
                            self.transmitting = false
                            self.micLevelDB = -120
                        } else { self.restart() }
                    case AVAudioSession.routeChangeNotification:
                        guard let raw = note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt,
                              let reason = AVAudioSession.RouteChangeReason(rawValue: raw),
                              reason == .oldDeviceUnavailable || reason == .newDeviceAvailable else { return }
                        self.restart()
                    case .AVAudioEngineConfigurationChange:
                        if !self.audio.running { self.restart() }
                    default:
                        self.interrupted = false
                        self.restart()
                    }
                }
            })
        }
    }
}

// One 20 ms mono frame per call. Count captured samples so tap batching and
// worker scheduling cannot shorten the release hold.
private struct VoiceGate {
    private var silenceSamples = 0
    private var preRoll = [[Float]?](repeating: nil, count: 4)
    private var next = 0

    mutating func shouldSend(_ pcm: [Float], level: Float, speaking: Bool,
                             threshold: Float, holdMs: Double) -> Bool {
        if level >= (speaking ? threshold - 6 : threshold) {
            silenceSamples = 0
            return true
        }
        if speaking {
            silenceSamples += pcm.count
            if Double(silenceSamples) <= holdMs * 48 { return true }
        }
        // This frame was not sent. Keep it for the next onset.
        preRoll[next] = pcm
        next = (next + 1) % preRoll.count
        return false
    }

    mutating func takePreRoll() -> [[Float]] {
        let result = preRoll.indices.compactMap { preRoll[(next + $0) % preRoll.count] }
        self = VoiceGate()
        return result
    }
}

// All graph mutations and converter calls are serialized. The input tap owns
// only a framer and drops work instead of waiting for the worker or network.
private final class VoiceGraph: @unchecked Sendable {
    struct Controls {
        let mode: VoiceTransmitMode
        let threshold: Float
        let vadHoldMs: Double
        let inputGain, outputGain: Float
        let inputMuted, outputMuted, pressed: Bool
        let send: ((Data) -> Void)?
    }

    private final class Speaker {
        let node = AVAudioPlayerNode()
        let format: AVAudioFormat
        var codec: OpusCodec
        var last = ProcessInfo.processInfo.systemUptime
        var sequence: UInt16?
        var scheduled = 0

        init?(codec: OpusCodec) {
            guard let format = AVAudioFormat(standardFormatWithSampleRate: 48_000,
                                             channels: AVAudioChannelCount(codec.channels))
            else { return nil }
            self.format = format
            self.codec = codec
        }
    }

    private let queue = DispatchQueue(label: "TS6USBStream.voice", qos: .userInitiated)
    private let captureSlots = DispatchSemaphore(value: 4)
    private let playbackSlots = DispatchSemaphore(value: 32)
    private var graph: AVAudioEngine?
    private var speakers: [Int: Speaker] = [:]
    private var timer: DispatchSourceTimer?
    private var encoder: OpusCodec?
    private var hasTap = false
    private var controls: Controls?
    private var speaking = false
    private var gate = VoiceGate()
    private var meterDB: Float = -120
    private var lastMeter = 0.0
    private var report: ((Float, Bool) -> Void)?
    private var log: ((String) -> Void)?
    private var warnedDecoder = false

    var running: Bool { queue.sync { graph?.isRunning == true } }

    func configure(_ next: Controls) {
        queue.sync {
            if controls?.mode != next.mode || next.inputMuted || next.send == nil ||
                (next.mode == .ptt && !next.pressed) {
                gate = VoiceGate()
                endSpeech()
            }
            controls = next
            graph?.mainMixerNode.outputVolume = next.outputMuted ? 0 : max(0, min(1, next.outputGain))
            if next.outputMuted {
                for id in Array(speakers.keys) { remove(id) }
            }
        }
    }

    func start(capture: Bool, keepAlive: Bool, report: @escaping (Float, Bool) -> Void,
               log: @escaping (String) -> Void) throws -> Bool {
        try queue.sync {
            self.report = report
            self.log = log
            warnedDecoder = false
            let engine = AVAudioEngine()
            graph = engine
            let mixer = engine.mainMixerNode
            let output = engine.outputNode.outputFormat(forBus: 0)
            guard output.sampleRate > 0, output.channelCount > 0 else {
                throw NSError(domain: "TS6USBStream.Audio", code: 1,
                              userInfo: [NSLocalizedDescriptionKey: "无可用音频输出"])
            }
            if let controls {
                mixer.outputVolume = controls.outputMuted ? 0 : max(0, min(1, controls.outputGain))
            }
            if keepAlive, let format = AVAudioFormat(standardFormatWithSampleRate: 8_000, channels: 1) {
                let silence = AVAudioSourceNode(format: format, renderBlock: renderSilence)
                engine.attach(silence)
                engine.connect(silence, to: mixer, format: format)
            }
            if capture, let codec = OpusCodec(channels: 1, encoding: true) {
                let input = engine.inputNode
                let format = input.outputFormat(forBus: 0)
                if format.sampleRate > 0, format.channelCount > 0 {
                    encoder = codec
                    let framer = PCMFramer(channels: 1)
                    input.installTap(onBus: 0, bufferSize: 960, format: format) { [weak self, weak engine] pcm, _ in
                        guard let self, let engine else { return }
                        _ = framer.append(UnsafeMutableAudioBufferListPointer(pcm.mutableAudioBufferList),
                                          format: pcm.format.streamDescription.pointee,
                                          frames: Int(pcm.frameLength)) { samples in
                            guard self.captureSlots.wait(timeout: .now()) == .success else { return }
                            self.queue.async {
                                defer { self.captureSlots.signal() }
                                guard self.graph === engine else { return }
                                self.capture(samples)
                            }
                        }
                    }
                    hasTap = true
                }
            }
            engine.prepare()
            try engine.start()
            let timer = DispatchSource.makeTimerSource(queue: queue)
            timer.schedule(deadline: .now() + 1, repeating: 1)
            timer.setEventHandler { [weak self] in
                guard let self else { return }
                let now = ProcessInfo.processInfo.systemUptime
                for (id, speaker) in speakers where now - speaker.last >= 10 { remove(id) }
            }
            timer.resume()
            self.timer = timer
            return hasTap
        }
    }

    private func endSpeech() {
        guard speaking else { return }
        speaking = false
        controls?.send?(Data())
        lastMeter = ProcessInfo.processInfo.systemUptime
        report?(meterDB, false)
    }

    private func capture(_ samples: [Float]) {
        guard let controls, let encoder else { return }
        var energy: Float = 0
        var peak: Float = 0
        let gain = max(0, controls.inputGain)
        let pcm = samples.map { sample -> Float in
            let value = max(-1, min(1, sample * gain))
            energy += value * value
            peak = max(peak, abs(value))
            return value
        }
        let rmsDB = 10 * log10f(max(energy / Float(pcm.count), 1e-12))
        let peakDB = 20 * log10f(max(peak, 1e-6))
        let level = 0.65 * rmsDB + 0.35 * peakDB
        // Only the display is smoothed. Attack immediately on the triggering frame.
        meterDB = max(level, meterDB + 0.10 * (level - meterDB))
        let wasSpeaking = speaking
        defer {
            let now = ProcessInfo.processInfo.systemUptime
            if now - lastMeter >= 0.08 || (!wasSpeaking && speaking) {
                report?(meterDB, speaking)
                lastMeter = now
            }
        }
        // configure() already closed speech and discarded pre-roll when disabled.
        guard !controls.inputMuted, let send = controls.send else { return }
        func transmit(_ frame: [Float]) -> Bool {
            guard let packet = encoder.encode(frame) else {
                endSpeech()
                self.encoder = nil
                log?("Opus 编码失败，已暂停发言")
                return false
            }
            send(packet)
            speaking = true
            return true
        }
        switch controls.mode {
        case .vad:
            guard gate.shouldSend(pcm, level: level, speaking: speaking,
                                  threshold: controls.threshold, holdMs: controls.vadHoldMs) else {
                if speaking { endSpeech() }
                return
            }
            if !speaking {
                for frame in gate.takePreRoll() {
                    guard transmit(frame) else { return }
                }
            }
        case .ptt:
            guard controls.pressed else { return }
        case .open:
            break
        }
        _ = transmit(pcm)
    }

    private func decoder(channels: Int, frames: Int) -> OpusCodec? {
        OpusCodec(channels: channels, encoding: false, packetFrames: frames) { status in
            guard !self.warnedDecoder else { return }
            self.warnedDecoder = true
            self.log?("设备无法创建 Opus 解码器 (OSStatus \(status))")
        }
    }

    func play(clientID: Int, packet borrowed: Data, seq: Int) {
        guard borrowed.count <= 8192, playbackSlots.wait(timeout: .now()) == .success else { return }
        // Go owns []byte only for the delegate callback's lifetime.
        let packet = borrowed.withUnsafeBytes { (bytes: UnsafeRawBufferPointer) in Data(bytes) }
        queue.async { [self] in
            defer { playbackSlots.signal() }
            guard let graph, graph.isRunning, controls?.outputMuted != true else { return }
            guard let toc = packet.first, let frames = OpusCodec.duration(packet) else {
                speakers[clientID]?.sequence = nil
                return
            }
            let channels = toc & 4 == 0 ? 1 : 2
            if let old = speakers[clientID], old.codec.channels != channels { remove(clientID) }
            if speakers[clientID] == nil {
                guard speakers.count < 64 else { return }
                guard let codec = decoder(channels: channels, frames: frames),
                      let speaker = Speaker(codec: codec) else { return }
                graph.attach(speaker.node)
                graph.connect(speaker.node, to: graph.mainMixerNode, format: speaker.format)
                speakers[clientID] = speaker
            }
            guard let speaker = speakers[clientID], speaker.scheduled < 8 else { return }
            let now = ProcessInfo.processInfo.systemUptime
            if seq >= 0 {
                let current = UInt16(truncatingIfNeeded: seq)
                if let previous = speaker.sequence, now - speaker.last < 0.5 {
                    let delta = current &- previous
                    guard delta > 0, delta < 32768 else { return }
                }
                speaker.sequence = current
            }
            if !speaker.codec.accepts(frames: frames) {
                guard let codec = decoder(channels: channels, frames: frames) else { return }
                speaker.codec = codec
            }
            guard let samples = speaker.codec.decode(packet),
                  let buffer = AVAudioPCMBuffer(pcmFormat: speaker.format, frameCapacity: AVAudioFrameCount(frames)),
                  let output = buffer.floatChannelData else { return }
            let length = samples.count / channels
            buffer.frameLength = AVAudioFrameCount(length)
            let boost = max(1, controls?.outputGain ?? 1)
            for i in 0..<length {
                for ch in 0..<channels {
                    output[ch][i] = max(-1, min(1, samples[i * channels + ch] * boost))
                }
            }
            speaker.last = now
            speaker.scheduled += 1
            speaker.node.scheduleBuffer(buffer, completionCallbackType: .dataPlayedBack) { [weak self, weak speaker] _ in
                self?.queue.async { [weak speaker] in speaker?.scheduled -= 1 }
            }
            if !speaker.node.isPlaying { speaker.node.play() }
        }
    }

    private func remove(_ id: Int) {
        guard let speaker = speakers.removeValue(forKey: id) else { return }
        speaker.node.stop()
        graph?.detach(speaker.node)
    }

    func removeWatch() { queue.async { self.remove(0) } }

    func stop() {
        queue.sync {
            timer?.cancel()
            timer = nil
            gate = VoiceGate()
            meterDB = -120
            endSpeech()
            lastMeter = 0
            if hasTap { graph?.inputNode.removeTap(onBus: 0) }
            hasTap = false
            graph?.stop()
            for id in Array(speakers.keys) { remove(id) }
            graph = nil
            encoder = nil
            report = nil
            log = nil
        }
    }
}
