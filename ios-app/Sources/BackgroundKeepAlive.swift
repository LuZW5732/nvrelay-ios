import AVFoundation
import Foundation

// This render block runs on the audio thread. Never capture main-actor state here.
private let renderSilence: AVAudioSourceNodeRenderBlock = { silence, _, _, output in
    for buffer in UnsafeMutableAudioBufferListPointer(output) {
        if let data = buffer.mData {
            memset(data, 0, Int(buffer.mDataByteSize))
        }
    }
    silence.pointee = true
    return noErr
}

@MainActor
final class BackgroundKeepAlive {
    private let session = AVAudioSession.sharedInstance()
    private var engine: AVAudioEngine?
    private var observers: [NSObjectProtocol] = []
    private var interrupted = false
    private var sessionActive = false
    private let log: (String) -> Void

    init(log: @escaping (String) -> Void) {
        self.log = log
    }

    func start() {
        if observers.isEmpty { observeSession() }
        guard !interrupted, engine?.isRunning != true else { return }
        engine?.stop()
        engine = nil
        do {
            try session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
            try session.setActive(true)
            sessionActive = true

            let graph = AVAudioEngine()
            let output = graph.outputNode.outputFormat(forBus: 0)
            guard output.sampleRate > 0, output.channelCount > 0,
                  let format = AVAudioFormat(standardFormatWithSampleRate: 8_000, channels: 1)
            else {
                deactivate()
                log("后台保活暂停 · 当前无可用音频输出")
                return
            }
            let source = AVAudioSourceNode(format: format, renderBlock: renderSilence)
            graph.attach(source)
            graph.connect(source, to: graph.mainMixerNode, format: format)
            graph.prepare()
            try graph.start()
            engine = graph
        } catch {
            deactivate()
            log("后台保活启动失败 · \(error.localizedDescription)")
        }
    }

    func stop() {
        for token in observers { NotificationCenter.default.removeObserver(token) }
        observers.removeAll()
        interrupted = false
        engine?.stop()
        engine = nil
        deactivate()
    }

    private func deactivate() {
        guard sessionActive else { return }
        do {
            try session.setActive(false, options: [.notifyOthersOnDeactivation])
            sessionActive = false
        } catch {
            log("释放音频会话失败 · \(error.localizedDescription)")
        }
    }

    private func observeSession() {
        let center = NotificationCenter.default
        observers.append(center.addObserver(forName: AVAudioSession.interruptionNotification,
                                            object: session, queue: .main) { [weak self] note in
            guard let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
                  let type = AVAudioSession.InterruptionType(rawValue: raw) else { return }
            MainActor.assumeIsolated {
                guard let self, !self.observers.isEmpty else { return }
                switch type {
                case .began:
                    self.interrupted = true
                    self.engine?.stop()
                    self.engine = nil
                case .ended:
                    self.interrupted = false
                    self.start()
                @unknown default: break
                }
            }
        })
        observers.append(center.addObserver(forName: AVAudioSession.mediaServicesWereResetNotification,
                                            object: nil, queue: .main) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, !self.observers.isEmpty else { return }
                // A reset invalidates the entire audio graph and session configuration.
                self.engine = nil
                self.sessionActive = false
                self.interrupted = false
                self.start()
            }
        })
    }
}
