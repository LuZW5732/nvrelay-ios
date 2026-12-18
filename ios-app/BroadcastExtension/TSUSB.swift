import CoreMedia
import Foundation

enum TSUSB {
    static let maxPayload = 8 * 1024 * 1024

    static func append<T: FixedWidthInteger>(_ value: T, to data: inout Data) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    static func config(width: Int, height: Int, fps: Int, kbps: Int, audio: Bool) -> Data {
        var payload = Data(capacity: 12)
        for value in [width, height, fps, kbps] { append(UInt16(clamping: value), to: &payload) }
        append(UInt32(audio ? 48_000 : 0), to: &payload)
        return payload
    }

    static func frame(_ type: UInt8, _ payload: Data, time: Int64, keyframe: Bool = false) -> Data {
        var data = Data(capacity: 16 + payload.count)
        data.append(contentsOf: [0x54, 0x53, 1, type, keyframe ? 1 : 0, 0, 0, 0])
        append(UInt32(truncatingIfNeeded: time), to: &data)
        append(UInt32(payload.count), to: &data)
        data.append(payload)
        return data
    }

    static func control(_ header: Data) -> UInt8? {
        guard header.count == 16, header.prefix(3).elementsEqual([0x54, 0x53, 1]),
              header.dropFirst(5).prefix(3).allSatisfy({ $0 == 0 }) else { return nil }
        let type = header[header.startIndex + 3]
        let length = header.suffix(4).reduce(UInt32(0)) { ($0 << 8) | UInt32($1) }
        switch (type, length) {
        case (0x10, 0), (0x11, 0), (0x12, 4): return type
        default: return nil
        }
    }

    // Copy directly out of potentially fragmented CMBlockBuffer storage.
    static func annexB(_ sample: CMSampleBuffer) -> (Data, Bool)? {
        guard let block = CMSampleBufferGetDataBuffer(sample),
              let format = CMSampleBufferGetFormatDescription(sample) else { return nil }
        let size = CMBlockBufferGetDataLength(block)
        guard (1...maxPayload).contains(size) else { return nil }
        var lengthSize: Int32 = 0
        var count = 0
        guard CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
            format, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil,
            parameterSetCountOut: &count, nalUnitHeaderLengthOut: &lengthSize) == noErr,
              (1...4).contains(lengthSize) else { return nil }

        let startCode: [UInt8] = [0, 0, 0, 1]
        var result = Data(capacity: size + 128)
        var offset = 0
        var idr = false
        var slice = false
        while offset < size {
            let n = Int(lengthSize)
            guard size - offset > n else { return nil }
            var header: UInt64 = 0
            guard CMBlockBufferCopyDataBytes(block, atOffset: offset, dataLength: n + 1,
                                              destination: &header) == noErr else { return nil }
            let bits = UInt64(bigEndian: header)
            let length = Int(bits >> (64 - 8 * n))
            offset += n
            guard length > 0, length <= size - offset,
                  result.count + length + 4 <= maxPayload else { return nil }
            let type = Int((bits >> (56 - 8 * n)) & 0x1f)
            if type == 5 { idr = true }
            if (1...5).contains(type) { slice = true }
            result.append(contentsOf: startCode)
            let base = result.count
            result.count += length
            let status = result.withUnsafeMutableBytes { (bytes: UnsafeMutableRawBufferPointer) in
                CMBlockBufferCopyDataBytes(block, atOffset: offset, dataLength: length,
                                           destination: bytes.baseAddress!.advanced(by: base))
            }
            guard status == noErr else { return nil }
            offset += length
        }
        guard slice else { return nil }
        if idr {
            guard count >= 2 else { return nil }
            var prefix = Data()
            for index in 0..<count {
                var pointer: UnsafePointer<UInt8>?
                var length = 0
                guard CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: index, parameterSetPointerOut: &pointer,
                    parameterSetSizeOut: &length, parameterSetCountOut: nil,
                    nalUnitHeaderLengthOut: nil) == noErr, let pointer, length > 0,
                    prefix.count + 4 + length + result.count <= maxPayload else { return nil }
                prefix.append(contentsOf: startCode)
                prefix.append(pointer, count: length)
            }
            result.insert(contentsOf: prefix, at: 0)
        }
        return (result, idr)
    }
}
