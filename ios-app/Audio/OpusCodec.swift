import AudioToolbox
import CoreAudio
import Foundation

// Owned by one serial queue. Both targets use interleaved Float32 at 48 kHz.
// Each converter keeps its prediction state across packets.
final class OpusCodec {
    static let frames = 960
    let channels: Int
    private let converter: AudioConverterRef
    private let encoding: Bool
    let packetFrames: Int
    private let opusFramesPerPacket: UInt32
    private let usesInt16: Bool

    init?(channels: Int, encoding: Bool, packetFrames: Int = OpusCodec.frames,
          onError: (OSStatus) -> Void = { _ in }) {
        guard (1...2).contains(channels), (120...5760).contains(packetFrames) else {
            onError(kAudio_ParamError)
            return nil
        }
        self.channels = channels
        self.encoding = encoding
        self.packetFrames = packetFrames
        var candidates: [UInt32] = encoding ? [UInt32(packetFrames)] : [0, UInt32(Self.frames)]
        if !encoding && packetFrames != Self.frames { candidates.append(UInt32(packetFrames)) }
        var lastStatus: OSStatus = kAudio_ParamError
        for frames in candidates {
            let opus = AudioStreamBasicDescription(
                mSampleRate: 48_000, mFormatID: kAudioFormatOpus, mFormatFlags: 0,
                mBytesPerPacket: 0, mFramesPerPacket: frames, mBytesPerFrame: 0,
                mChannelsPerFrame: UInt32(channels), mBitsPerChannel: 0, mReserved: 0)
            for int16 in (encoding ? [false] : [false, true]) {
                let bits: UInt32 = int16 ? 16 : 32
                let stride = UInt32(channels) * (bits / 8)
                let flags = int16 ? (kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked)
                                  : kAudioFormatFlagsNativeFloatPacked
                let pcm = AudioStreamBasicDescription(
                    mSampleRate: 48_000, mFormatID: kAudioFormatLinearPCM, mFormatFlags: flags,
                    mBytesPerPacket: stride, mFramesPerPacket: 1, mBytesPerFrame: stride,
                    mChannelsPerFrame: UInt32(channels), mBitsPerChannel: bits, mReserved: 0)
                var from = encoding ? pcm : opus
                var to = encoding ? opus : pcm
                var ref: AudioConverterRef?
                lastStatus = AudioConverterNew(&from, &to, &ref)
                guard lastStatus == noErr, let ref else { continue }
                converter = ref
                opusFramesPerPacket = frames
                usesInt16 = int16
                if encoding {
                    var bitrate: UInt32 = channels == 1 ? 32_000 : 96_000
                    AudioConverterSetProperty(ref, kAudioConverterEncodeBitRate, 4, &bitrate)
                }
                return
            }
        }
        // Report this specific attempt without sharing mutable state between queues.
        onError(lastStatus)
        return nil
    }

    func accepts(frames: Int) -> Bool {
        opusFramesPerPacket == 0 || packetFrames == frames
    }

    deinit { AudioConverterDispose(converter) }

    private struct Input {
        var buffer: AudioBuffer
        var packets: UInt32
        let description: UnsafeMutablePointer<AudioStreamPacketDescription>?
    }

    // All storage (including the packet description) lives through FillComplexBuffer.
    private static let supply: AudioConverterComplexInputDataProc = { _, count, buffers, description, context in
        guard let context else { return kAudio_ParamError }
        let input = context.assumingMemoryBound(to: Input.self)
        count.pointee = input.pointee.packets
        if count.pointee == 0 { return noErr }
        buffers.pointee.mNumberBuffers = 1
        buffers.pointee.mBuffers = input.pointee.buffer
        description?.pointee = input.pointee.description
        input.pointee.packets = 0
        return noErr
    }

    private func convert(_ source: UnsafeRawBufferPointer, into dest: UnsafeMutableRawBufferPointer,
                         frames: Int) -> Int {
        let input = AudioBuffer(mNumberChannels: UInt32(channels), mDataByteSize: UInt32(source.count),
                                mData: UnsafeMutableRawPointer(mutating: source.baseAddress))
        var output = AudioBufferList(mNumberBuffers: 1, mBuffers: AudioBuffer(
            mNumberChannels: UInt32(channels), mDataByteSize: UInt32(dest.count), mData: dest.baseAddress))
        // The 960-frame fallback can also be selected for a non-20 ms packet.
        let variableFrames = opusFramesPerPacket == UInt32(frames) ? 0 : UInt32(frames)
        var inputDesc = AudioStreamPacketDescription(mStartOffset: 0, mVariableFramesInPacket: variableFrames,
                                                     mDataByteSize: UInt32(source.count))
        var outputDesc = AudioStreamPacketDescription()
        var count: UInt32 = encoding ? 1 : UInt32(frames)
        let result = withUnsafeMutablePointer(to: &inputDesc) { desc -> OSStatus in
            var context = Input(buffer: input, packets: encoding ? UInt32(frames) : 1,
                                description: encoding ? nil : desc)
            if encoding {
                return AudioConverterFillComplexBuffer(converter, Self.supply, &context, &count, &output, &outputDesc)
            }
            return AudioConverterFillComplexBuffer(converter, Self.supply, &context, &count, &output, nil)
        }
        let size = Int(output.mBuffers.mDataByteSize)
        guard result == noErr, count > 0, (1...dest.count).contains(size) else {
            AudioConverterReset(converter)
            return 0
        }
        return size
    }

    func encode(_ pcm: [Float]) -> Data? {
        guard encoding, pcm.count == packetFrames * channels else { return nil }
        var packet = Data(count: 4096)
        let size = pcm.withUnsafeBytes { source in
            packet.withUnsafeMutableBytes { convert(source, into: $0, frames: packetFrames) }
        }
        guard size > 0 else { return nil }
        packet.count = size
        return packet
    }

    func decode(_ packet: Data) -> [Float]? {
        guard !encoding, packet.count <= 8192, let frames = Self.duration(packet) else { return nil }
        // A variable-duration converter may receive a longer packet than its first one.
        func unpack<T: Numeric>(_ type: T.Type) -> [T]? {
            var samples = [T](repeating: .zero, count: frames * channels)
            let size = packet.withUnsafeBytes { source in
                samples.withUnsafeMutableBytes { convert(source, into: $0, frames: frames) }
            }
            let stride = MemoryLayout<T>.stride
            guard size > 0, size % (stride * channels) == 0 else { return nil }
            samples.removeLast(samples.count - size / stride)
            return samples
        }
        if usesInt16 { return unpack(Int16.self)?.map { Float($0) / 32768.0 } }
        return unpack(Float.self)
    }

    // Opus TOC, RFC 6716 section 3.1. A remote packet can contain multiple frames.
    static func duration(_ packet: Data) -> Int? {
        guard let toc = packet.first else { return nil }
        let config = Int(toc >> 3)
        let frames: Int
        switch toc & 3 {
        case 0: frames = 1
        case 3:
            guard packet.count > 1 else { return nil }
            frames = Int(packet[packet.startIndex + 1] & 63)
        default: frames = 2
        }
        let samples: Int
        switch config {
        case 0..<12: samples = [480, 960, 1920, 2880][config & 3]
        case 12..<16: samples = [480, 960][config & 1]
        default: samples = 120 << (config & 3)
        }
        let total = frames * samples
        return (120...5760).contains(total) ? total : nil
    }
}

// Stream through the input without holding any ReplayKit or tap buffer after
// its callback. Fractional phase and the previous frame span buffer boundaries.
final class PCMFramer {
    private let channels: Int
    private var samples = [Float]()
    private var rate = 0.0
    private var phase = 0.0
    private var previous: (Float, Float)?

    init(channels: Int) {
        self.channels = channels
        samples.reserveCapacity(OpusCodec.frames * channels)
    }

    func append(_ buffers: UnsafeMutableAudioBufferListPointer, format: AudioStreamBasicDescription,
                frames: Int, emit: ([Float]) -> Void) -> Bool {
        let flags = format.mFormatFlags
        let isFloat = flags & kAudioFormatFlagIsFloat != 0
        let planar = flags & kAudioFormatFlagIsNonInterleaved != 0
        let stride = Int(format.mBytesPerFrame)
        let bytes = Int(format.mBitsPerChannel / 8)
        let inputs = Int(format.mChannelsPerFrame)
        guard format.mFormatID == kAudioFormatLinearPCM, flags & kAudioFormatFlagIsBigEndian == 0,
              isFloat ? bytes == 4 : (flags & kAudioFormatFlagIsSignedInteger != 0 && (bytes == 2 || bytes == 4)),
              (8_000...192_000).contains(format.mSampleRate), inputs > 0, frames > 0,
              stride >= (planar ? 1 : inputs) * bytes,
              buffers.count >= (planar ? inputs : 1),
              buffers.allSatisfy({ $0.mData != nil && Int($0.mDataByteSize) >= frames * stride })
        else { return false }
        if rate != format.mSampleRate {
            rate = format.mSampleRate
            phase = 0
            previous = nil
            samples.removeAll(keepingCapacity: true)
        }
        let left = buffers[0].mData!
        let right = inputs == 1 ? left : (planar ? buffers[1].mData! : left.advanced(by: bytes))
        func read(_ base: UnsafeMutableRawPointer, _ offset: Int) -> Float {
            if isFloat { return base.loadUnaligned(fromByteOffset: offset, as: Float.self) }
            if bytes == 2 { return Float(base.loadUnaligned(fromByteOffset: offset, as: Int16.self)) / 32768 }
            return Float(base.loadUnaligned(fromByteOffset: offset, as: Int32.self)) / 2147483648
        }
        func push(_ l: Float, _ r: Float) {
            if channels == 1 { samples.append((l + r) * 0.5) }
            else { samples.append(l); samples.append(r) }
            if samples.count == OpusCodec.frames * channels {
                emit(samples)
                samples.removeAll(keepingCapacity: true)
            }
        }
        for frame in 0..<frames {
            let l = read(left, frame * stride)
            let r = read(right, frame * stride)
            if rate == 48_000 {
                push(l, r)
            } else if let last = previous {
                while phase <= 1 {
                    let fraction = Float(phase)
                    push(last.0 + (l - last.0) * fraction, last.1 + (r - last.1) * fraction)
                    phase += rate / 48_000
                }
                phase -= 1
            }
            previous = (l, r)
        }
        return true
    }
}
