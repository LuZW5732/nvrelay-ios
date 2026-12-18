import AudioToolbox
import CoreMedia
import CoreVideo
import Foundation
import Network
import ReplayKit
import VideoToolbox

final class SampleHandler: RPBroadcastSampleHandler {
    // ReplayKit callbacks synchronously borrow their sample. Only compressed
    // output crosses queues. This queue also serializes controls with encoding.
    private let queue = DispatchQueue(label: "TS6USBStream.broadcast", qos: .userInitiated)
    private var connection: NWConnection?
    private var ready = false
    private var pendingBytes = 0
    private let writes = DispatchGroup()
    private let writeLimit = 2 * 1024 * 1024
    private var session: VTCompressionSession?
    private var transfer: VTPixelTransferSession?
    private var generation = 0
    private var inFlight = 0
    private var forceNextKeyframe = true
    private var needsIDR = true
    private var width = 0
    private var height = 0
    private var fps = 60
    private var bitrate = 4_000_000
    private var lastConfig = Data()
    private var audio: OpusCodec?
    private var framer = PCMFramer(channels: 2)
    private var audioTime: Int64?

    override func broadcastStarted(withSetupInfo setupInfo: [String: NSObject]?) {
        queue.sync {
            audio = OpusCodec(channels: 2, encoding: true)
            let tcp = NWProtocolTCP.Options()
            tcp.noDelay = true
            let link = NWConnection(host: "127.0.0.1", port: 12346,
                                    using: NWParameters(tls: nil, tcp: tcp))
            connection = link
            link.stateUpdateHandler = { [weak self, weak link] state in
                guard let self, let link, connection === link else { return }
                switch state {
                case .ready:
                    ready = true
                    receiveControl()
                case .failed(let error), .waiting(let error):
                    fail("无法连接主应用 · \(error.localizedDescription)")
                default: break
                }
            }
            link.start(queue: queue)
        }
    }

    private func read(_ length: Int, then: @escaping (SampleHandler, Data) -> Void) {
        guard let link = connection else { return }
        link.receive(minimumIncompleteLength: length, maximumLength: length) {
            [weak self, weak link] data, _, complete, error in
            guard let self, let link, connection === link else { return }
            guard error == nil, !complete, let data, data.count == length else {
                fail("主应用已断开连接")
                return
            }
            then(self, data)
        }
    }

    private func receiveControl() {
        read(16) { handler, header in
            guard let type = TSUSB.control(header) else {
                handler.fail("无效的 TSUSB 控制帧")
                return
            }
            if type == 0x12 {
                handler.read(4) { handler, payload in
                    let kbps = payload.reduce(0) { ($0 << 8) | Int($1) }
                    if (1...65535).contains(kbps) {
                        let rate = kbps * 1000
                        if let session = handler.session {
                            if VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AverageBitRate,
                                                    value: NSNumber(value: rate)) == noErr {
                                handler.bitrate = rate
                            }
                        } else { handler.bitrate = rate }
                    }
                    handler.receiveControl()
                }
            } else {
                if type == 0x10 { handler.forceNextKeyframe = true }
                handler.receiveControl()
            }
        }
    }

    private func send(_ type: UInt8, _ payload: Data, at time: Int64, idr: Bool = false) {
        guard ready, let link = connection, width > 0, height > 0 else { return }
        let config = TSUSB.config(width: width, height: height, fps: fps,
                                  kbps: bitrate / 1000, audio: audio != nil)
        let changed = lastConfig != config
        let size = (changed ? 28 : 0) + (type == 3 ? 0 : 16 + payload.count)
        guard size > 0 else { return }
        guard pendingBytes + size <= writeLimit else {
            if type == 1 { requireIDR() }
            return
        }
        var bytes = Data()
        if changed {
            bytes = TSUSB.frame(3, config, time: time)
            lastConfig = config
        }
        if type != 3 {
            let media = TSUSB.frame(type, payload, time: time, keyframe: idr)
            if bytes.isEmpty { bytes = media } else { bytes.append(media) }
        }
        pendingBytes += size
        writes.enter()
        link.send(content: bytes, completion: .contentProcessed { [weak self, weak link, writes] error in
            defer { writes.leave() }
            guard let self, let link, connection === link else { return }
            pendingBytes -= size
            if error != nil { fail("发送屏幕共享数据失败") }
        })
    }

    override func processSampleBuffer(_ sampleBuffer: CMSampleBuffer, with sampleBufferType: RPSampleBufferType) {
        queue.sync {
            guard ready, CMSampleBufferDataIsReady(sampleBuffer) else { return }
            let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
            guard pts.isNumeric else { return }
            let us = CMTimeConvertScale(pts, timescale: 1_000_000, method: .default).value
            switch sampleBufferType {
            case .video: video(sampleBuffer, pts: pts, us: us)
            case .audioApp: appAudio(sampleBuffer, us: us)
            default: break // Never include the ReplayKit microphone in screen audio.
            }
        }
    }

    private func requireIDR() {
        needsIDR = true
        forceNextKeyframe = true
    }

    private func video(_ sample: CMSampleBuffer, pts: CMTime, us: Int64) {
        guard let source = CMSampleBufferGetImageBuffer(sample) else { return }
        let w = CVPixelBufferGetWidth(source), h = CVPixelBufferGetHeight(source)
        guard w >= 2, h >= 2 else { return }
        let scale = min(1.0, 1920.0 / Double(max(w, h)))
        let targetW = max(2, Int(Double(w) * scale / 2) * 2)
        let targetH = max(2, Int(Double(h) * scale / 2) * 2)
        let duration = CMSampleBufferGetDuration(sample)
        if duration.isNumeric, duration.seconds >= 1.0 / 120, duration.seconds <= 1 {
            fps = Int((1 / duration.seconds).rounded())
        }
        if width != targetW || height != targetH || session == nil {
            invalidateVideo()
            width = targetW
            height = targetH
            guard createSession() else { fail("无法创建 H.264 编码器"); return }
            requireIDR()
            send(3, Data(), at: us)
        }
        guard let session, inFlight < 2, pendingBytes < writeLimit else { return }
        let image: CVPixelBuffer
        if w == width && h == height {
            image = source
        } else {
            if transfer == nil {
                VTPixelTransferSessionCreate(allocator: nil, pixelTransferSessionOut: &transfer)
            }
            var scaled: CVPixelBuffer?
            guard let transfer, let pool = VTCompressionSessionGetPixelBufferPool(session),
                  CVPixelBufferPoolCreatePixelBuffer(nil, pool, &scaled) == kCVReturnSuccess,
                  let scaled, VTPixelTransferSessionTransferImage(transfer, from: source, to: scaled) == noErr
            else { fail("无法缩放共享画面"); return }
            image = scaled
        }
        let properties: CFDictionary? = forceNextKeyframe
            ? [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary : nil
        forceNextKeyframe = false
        let ticket = generation
        inFlight += 1
        let result = VTCompressionSessionEncodeFrame(
            session, imageBuffer: image, presentationTimeStamp: pts, duration: duration,
            frameProperties: properties, infoFlagsOut: nil
        ) { [weak self] status, _, output in
            self?.queue.async { [weak self] in
                guard let self, generation == ticket else { return }
                inFlight -= 1
                guard status == noErr, let output, let (bytes, idr) = TSUSB.annexB(output) else {
                    requireIDR()
                    return
                }
                guard idr || !needsIDR else { forceNextKeyframe = true; return }
                needsIDR = false
                send(1, bytes, at: us, idr: idr)
            }
        }
        if result != noErr {
            inFlight -= 1
            fail("H.264 编码失败 · \(result)")
        }
    }

    private func createSession() -> Bool {
        let attributes: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelBufferWidthKey: width, kCVPixelBufferHeightKey: height,
            kCVPixelBufferIOSurfacePropertiesKey: [:] as [String: Any]
        ]
        guard VTCompressionSessionCreate(
            allocator: nil, width: Int32(width), height: Int32(height), codecType: kCMVideoCodecType_H264,
            encoderSpecification: nil, imageBufferAttributes: attributes as CFDictionary,
            compressedDataAllocator: nil, outputCallback: nil, refcon: nil, compressionSessionOut: &session
        ) == noErr, let session else { return false }
        let properties: [CFString: Any] = [
            kVTCompressionPropertyKey_ProfileLevel: kVTProfileLevel_H264_Baseline_AutoLevel,
            kVTCompressionPropertyKey_AllowFrameReordering: false,
            kVTCompressionPropertyKey_RealTime: true,
            kVTCompressionPropertyKey_MaxKeyFrameInterval: 60,
            kVTCompressionPropertyKey_AverageBitRate: bitrate
        ]
        guard VTSessionSetProperties(session, propertyDictionary: properties as CFDictionary) == noErr else {
            return false
        }
        VTSessionSetProperty(session, key: kVTCompressionPropertyKey_MaxFrameDelayCount, value: NSNumber(value: 1))
        return VTCompressionSessionPrepareToEncodeFrames(session) == noErr
    }

    private func appAudio(_ sample: CMSampleBuffer, us: Int64) {
        guard audio != nil, width > 0, !needsIDR,
              let format = CMSampleBufferGetFormatDescription(sample),
              let asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee else { return }
        if audioTime == nil || abs((audioTime ?? us) - us) > 100_000 {
            audioTime = us
            framer = PCMFramer(channels: 2)
        }
        let accepted = try? sample.withAudioBufferList { buffers, _ in
            framer.append(buffers, format: asbd, frames: CMSampleBufferGetNumSamples(sample)) { pcm in
                guard let audio, let time = audioTime else { return }
                guard let packet = audio.encode(pcm) else {
                    self.audio = nil
                    return
                }
                send(2, packet, at: time)
                audioTime = time + 20_000
            }
        }
        if accepted != true || audio == nil {
            audio = nil
            send(3, Data(), at: us)
        }
    }

    private func invalidateVideo() {
        generation &+= 1
        if let session {
            VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid)
            VTCompressionSessionInvalidate(session)
        }
        session = nil
        inFlight = 0
    }

    private func close() {
        ready = false
        invalidateVideo()
        if let transfer { VTPixelTransferSessionInvalidate(transfer) }
        transfer = nil
        audio = nil
        connection?.cancel()
        connection = nil
        pendingBytes = 0
        lastConfig = Data()
        width = 0
        height = 0
        audioTime = nil
    }

    private func fail(_ message: String) {
        close()
        let error = NSError(domain: "TS6USBStream.Broadcast", code: 1,
                            userInfo: [NSLocalizedDescriptionKey: message])
        DispatchQueue.main.async { [weak self] in self?.finishBroadcastWithError(error) }
    }

    override func broadcastResumed() { queue.sync { requireIDR() } }

    override func broadcastFinished() {
        queue.sync {
            if let session { VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid) }
        }
        // Drain callbacks before waiting for TCP. Never wait on the network
        // queue itself, and bound shutdown if the app has stopped reading.
        queue.sync { ready = false }
        _ = writes.wait(timeout: .now() + .milliseconds(200))
        queue.sync { close() }
    }
}
