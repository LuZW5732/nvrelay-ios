import AVFoundation
import CoreMedia
import SwiftUI
import UIKit

struct PreviewLayerView: UIViewRepresentable {
    let renderer: PreviewRenderer
    var videoGravity: AVLayerVideoGravity = .resizeAspect

    final class Surface: UIView {
        override class var layerClass: AnyClass { AVSampleBufferDisplayLayer.self }
        weak var renderer: PreviewRenderer?
    }

    func makeUIView(context: Context) -> Surface {
        let view = Surface()
        view.backgroundColor = .black
        return view
    }

    func updateUIView(_ view: Surface, context: Context) {
        guard let layer = view.layer as? AVSampleBufferDisplayLayer else { return }
        layer.videoGravity = videoGravity
        guard view.renderer !== renderer else { return }
        view.renderer?.detach(layer)
        view.renderer = renderer
        renderer.attach(layer)
    }

    static func dismantleUIView(_ view: Surface, coordinator: ()) {
        guard let layer = view.layer as? AVSampleBufferDisplayLayer else { return }
        view.renderer?.detach(layer)
        view.renderer = nil
    }
}

// Go may lend us its byte storage only for the duration of the callback.
// Bound both conversion work and main-queue deliveries, including during UI stalls.
final class PreviewRenderer {
    private let queue = DispatchQueue(label: "TS6USBStream.preview", qos: .userInitiated)
    private let converter = AnnexBConverter()
    private let lock = NSLock()
    private var attached = false
    private var generation = 0
    private var pending = 0
    private var discontinuity = true

    @MainActor private weak var layer: AVSampleBufferDisplayLayer?
    @MainActor private var needsIDR = true

    @MainActor func attach(_ next: AVSampleBufferDisplayLayer?) {
        layer?.flushAndRemoveImage()
        layer = next
        needsIDR = true
        lock.withLock {
            generation &+= 1
            // Older deliveries must not consume the new layer's first IDR slot.
            pending = 0
            attached = next != nil
            discontinuity = true
        }
    }

    @MainActor func detach(_ target: AVSampleBufferDisplayLayer) {
        guard self.layer === target else { return }
        attach(nil)
    }

    @MainActor func clear() { attach(layer) }

    func receive(_ data: Data, keyframe: Bool, timestampUs: Int64) {
        guard !data.isEmpty, data.count <= 8 * 1024 * 1024 else { return }
        let ticket: Int? = lock.withLock {
            guard attached else { return nil }
            guard pending < 3 else {
                discontinuity = true
                return nil
            }
            guard keyframe || !discontinuity else { return nil }
            discontinuity = false
            pending += 1
            return generation
        }
        guard let ticket else { return }
        let owned = data.withUnsafeBytes { Data(bytes: $0.baseAddress!, count: $0.count) }
        queue.async { [self] in
            guard lock.withLock({ ticket == generation }) else { return }
            let sample = converter.sample(owned, keyframe: keyframe, timestampUs: timestampUs)
            DispatchQueue.main.async { [self] in
                let current = lock.withLock {
                    guard ticket == generation else { return false }
                    pending -= 1
                    return true
                }
                guard current, let layer else { return }
                if layer.status == .failed || layer.requiresFlushToResumeDecoding {
                    layer.flush()
                    needsIDR = true
                }
                guard let sample, layer.isReadyForMoreMediaData else {
                    needsIDR = true
                    return
                }
                guard keyframe || !needsIDR else { return }
                layer.enqueue(sample)
                needsIDR = false
            }
        }
    }
}

private final class AnnexBConverter {
    private var sps = Data()
    private var pps = Data()
    private var format: CMVideoFormatDescription?

    // A zero run followed by 01 covers both start codes and trailing_zero_8bits.
    private func split(_ bytes: UnsafeBufferPointer<UInt8>) -> [Range<Int>] {
        var ranges: [Range<Int>] = []
        var start: Int?
        var zeros = 0
        for i in bytes.indices {
            if bytes[i] == 0 {
                zeros += 1
                continue
            }
            if bytes[i] == 1 && zeros >= 2 {
                if let start, start < i - zeros { ranges.append(start..<(i - zeros)) }
                start = i + 1
            }
            zeros = 0
        }
        if let start, start < bytes.count - zeros { ranges.append(start..<(bytes.count - zeros)) }
        return ranges
    }

    private func makeFormat() -> CMVideoFormatDescription? {
        guard !sps.isEmpty, !pps.isEmpty else { return nil }
        return sps.withUnsafeBytes { (s: UnsafeRawBufferPointer) in
            pps.withUnsafeBytes { (p: UnsafeRawBufferPointer) in
                let pointers = [s.bindMemory(to: UInt8.self).baseAddress!,
                                p.bindMemory(to: UInt8.self).baseAddress!]
                var result: CMVideoFormatDescription?
                let code = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                    allocator: kCFAllocatorDefault, parameterSetCount: 2,
                    parameterSetPointers: pointers, parameterSetSizes: [s.count, p.count],
                    nalUnitHeaderLength: 4, formatDescriptionOut: &result)
                return code == noErr ? result : nil
            }
        }
    }

    func sample(_ annexB: Data, keyframe: Bool, timestampUs: Int64) -> CMSampleBuffer? {
        var avcc = Data(capacity: annexB.count)
        var hasSlice = false
        var hasIDR = false
        var newSPS: Data?
        var newPPS: Data?
        annexB.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            let bytes = raw.bindMemory(to: UInt8.self)
            for range in split(bytes) {
                let type = bytes[range.lowerBound] & 0x1f
                switch type {
                case 7: newSPS = Data(bytes[range]); continue
                case 8: newPPS = Data(bytes[range]); continue
                case 9: continue // Access unit delimiter
                case 1...5:
                    hasSlice = true
                    if type == 5 { hasIDR = true }
                default: break
                }
                var length = UInt32(range.count).bigEndian
                withUnsafeBytes(of: &length) { avcc.append(contentsOf: $0) }
                avcc.append(bytes.baseAddress!.advanced(by: range.lowerBound), count: range.count)
            }
        }
        guard hasSlice, keyframe == hasIDR else { return nil }
        if keyframe {
            // TSUSB v1 requires both parameter sets on every IDR, including after a reconnect.
            guard let newSPS, let newPPS else { return nil }
            if sps != newSPS || pps != newPPS || format == nil {
                sps = newSPS
                pps = newPPS
                format = makeFormat()
            }
        }
        guard let format else { return nil }

        var block: CMBlockBuffer?
        guard CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault, memoryBlock: nil, blockLength: avcc.count,
            blockAllocator: kCFAllocatorDefault, customBlockSource: nil, offsetToData: 0,
            dataLength: avcc.count, flags: 0, blockBufferOut: &block) == noErr,
            let block else { return nil }
        let copied = avcc.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            CMBlockBufferReplaceDataBytes(with: raw.baseAddress!, blockBuffer: block,
                                          offsetIntoDestination: 0, dataLength: raw.count)
        }
        guard copied == noErr else { return nil }
        var timing = CMSampleTimingInfo(duration: .invalid,
                                        presentationTimeStamp: CMTime(value: timestampUs, timescale: 1_000_000),
                                        decodeTimeStamp: .invalid)
        var size = avcc.count
        var result: CMSampleBuffer?
        guard CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault, dataBuffer: block, formatDescription: format,
            sampleCount: 1, sampleTimingEntryCount: 1, sampleTimingArray: &timing,
            sampleSizeEntryCount: 1, sampleSizeArray: &size, sampleBufferOut: &result) == noErr,
            let result, let attachments = CMSampleBufferGetSampleAttachmentsArray(
                result, createIfNecessary: true) else { return nil }
        let flags = unsafeBitCast(CFArrayGetValueAtIndex(attachments, 0), to: CFMutableDictionary.self)
        // Capture PTS uses the PC clock and wraps at 32 bits. Never schedule it against iOS uptime.
        CFDictionarySetValue(flags, Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                             Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
        if !keyframe {
            CFDictionarySetValue(flags, Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
                                 Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
        }
        return result
    }
}
