import Foundation

/// Splits an encoded map section into BLE write chunks.
/// Chunk layout, little-endian: routeID u32, sectionIndex u16, offset u32, totalLength u32, then payload bytes.
enum MapChunker {
    static let maxChunkBytes = 180
    static let headerBytes = 14

    static func splitSection(_ encodedSection: Data, routeID: UInt32, sectionIndex: UInt16) -> [Data] {
        let payloadBytes = maxChunkBytes - headerBytes
        let sectionBytes = [UInt8](encodedSection)
        var chunks: [Data] = []
        var offset = 0
        while offset < sectionBytes.count {
            let length = min(payloadBytes, sectionBytes.count - offset)
            var chunk = Data(capacity: headerBytes + length)
            appendInteger(routeID, to: &chunk)
            appendInteger(sectionIndex, to: &chunk)
            appendInteger(UInt32(offset), to: &chunk)
            appendInteger(UInt32(sectionBytes.count), to: &chunk)
            chunk.append(contentsOf: sectionBytes[offset..<offset + length])
            chunks.append(chunk)
            offset += length
        }
        return chunks
    }

    private static func appendInteger<Integer: FixedWidthInteger>(_ integer: Integer, to destination: inout Data) {
        var littleEndian = integer.littleEndian
        withUnsafeBytes(of: &littleEndian) { destination.append(contentsOf: $0) }
    }
}

/// Reassembles chunks into sections for the current route. Malformed chunks are ignored (nil), never trapped on.
struct SectionAssembler {
    enum Event: Equatable {
        case completed(MapSection, encodedSize: Int)
        case rejected(sectionIndex: UInt16)
    }

    /// Sanity cap on one encoded section, well above the 80 KB/km target.
    static let maxSectionBytes = 200_000
    /// Bounds memory against garbage: at most this many sections are reassembled at once.
    static let maxPartialSections = 16

    private struct PartialSection {
        var totalLength: Int
        var chunksByOffset: [Int: [UInt8]] = [:]
        var receivedBytes = 0
        /// Value of `updateCounter` when this partial last accepted a chunk; the smallest is the least recently updated.
        var lastUpdate = 0
    }

    private(set) var routeID: UInt32?
    private var partialSections: [UInt16: PartialSection] = [:]
    private var updateCounter = 0

    mutating func receiveChunk(_ chunk: Data) -> Event? {
        let chunkBytes = [UInt8](chunk)
        guard chunkBytes.count > MapChunker.headerBytes, chunkBytes.count <= MapChunker.maxChunkBytes else {
            return nil
        }
        let chunkRouteID = SectionAssembler.parseInteger(UInt32.self, from: chunkBytes, at: 0)
        let sectionIndex = SectionAssembler.parseInteger(UInt16.self, from: chunkBytes, at: 4)
        let offset = Int(SectionAssembler.parseInteger(UInt32.self, from: chunkBytes, at: 6))
        let totalLength = Int(SectionAssembler.parseInteger(UInt32.self, from: chunkBytes, at: 10))
        let payload = Array(chunkBytes[MapChunker.headerBytes...])
        guard totalLength > 0, totalLength <= SectionAssembler.maxSectionBytes,
              offset + payload.count <= totalLength else { return nil }

        if chunkRouteID != routeID {
            routeID = chunkRouteID
            partialSections.removeAll()
        }
        if let existing = partialSections[sectionIndex] {
            guard existing.totalLength == totalLength else { return nil }
        } else {
            if partialSections.count >= SectionAssembler.maxPartialSections {
                evictLeastRecentlyUpdatedPartial()
            }
            partialSections[sectionIndex] = PartialSection(totalLength: totalLength)
        }
        guard var partial = partialSections[sectionIndex], partial.chunksByOffset[offset] == nil else { return nil }
        partial.chunksByOffset[offset] = payload
        partial.receivedBytes += payload.count
        updateCounter += 1
        partial.lastUpdate = updateCounter
        guard partial.receivedBytes >= partial.totalLength else {
            partialSections[sectionIndex] = partial
            return nil
        }

        partialSections[sectionIndex] = nil
        guard let encodedSection = SectionAssembler.joinChunks(partial),
              let section = try? MapSectionCodec.decodeSection(encodedSection) else {
            return .rejected(sectionIndex: sectionIndex)
        }
        return .completed(section, encodedSize: encodedSection.count)
    }

    private mutating func evictLeastRecentlyUpdatedPartial() {
        guard let staleIndex = partialSections.min(by: { $0.value.lastUpdate < $1.value.lastUpdate })?.key else { return }
        partialSections[staleIndex] = nil
    }

    /// Joins the chunks in offset order; nil when they overlap or leave a gap.
    private static func joinChunks(_ partial: PartialSection) -> Data? {
        var joined = Data(capacity: partial.totalLength)
        for offset in partial.chunksByOffset.keys.sorted() {
            guard offset == joined.count, let payload = partial.chunksByOffset[offset] else { return nil }
            joined.append(contentsOf: payload)
        }
        return joined.count == partial.totalLength ? joined : nil
    }

    fileprivate static func parseInteger<Integer: FixedWidthInteger>(_ type: Integer.Type, from bytes: [UInt8],
                                                                     at start: Int) -> Integer {
        var assembled: Integer = 0
        for byteIndex in 0..<MemoryLayout<Integer>.size {
            assembled |= Integer(bytes[start + byteIndex]) << (8 * byteIndex)
        }
        return assembled
    }
}

/// ESP32 -> phone status notification, little-endian:
/// routeID u32, freeBytes u32, framesPerSecond u8, bitmapByteCount u8, bitmap (bit i of the bitmap = section i).
struct ESP32Status: Sendable, Equatable {
    static let fixedBytes = 10

    var routeID: UInt32
    var completeSections: Set<UInt16>
    var freeBytes: UInt32
    var framesPerSecond: UInt8

    func encodeStatus() -> Data {
        let bitmapByteCount = min(255, ((completeSections.max().map { Int($0) + 1 } ?? 0) + 7) / 8)
        var bitmap = [UInt8](repeating: 0, count: bitmapByteCount)
        for section in completeSections where Int(section) / 8 < bitmapByteCount {
            bitmap[Int(section) / 8] |= 1 << UInt8(section % 8)
        }
        var encoded = Data(capacity: ESP32Status.fixedBytes + bitmapByteCount)
        for field in [routeID, freeBytes] {
            var littleEndian = field.littleEndian
            withUnsafeBytes(of: &littleEndian) { encoded.append(contentsOf: $0) }
        }
        encoded.append(framesPerSecond)
        encoded.append(UInt8(bitmapByteCount))
        encoded.append(contentsOf: bitmap)
        return encoded
    }

    static func decodeStatus(_ encoded: Data) -> ESP32Status? {
        let statusBytes = [UInt8](encoded)
        guard statusBytes.count >= fixedBytes else { return nil }
        let bitmapByteCount = Int(statusBytes[9])
        guard statusBytes.count >= fixedBytes + bitmapByteCount else { return nil }
        var completeSections = Set<UInt16>()
        for bitIndex in 0..<(bitmapByteCount * 8) {
            let bitmapByte = statusBytes[fixedBytes + bitIndex / 8]
            if bitmapByte & (1 << UInt8(bitIndex % 8)) != 0 { completeSections.insert(UInt16(bitIndex)) }
        }
        return ESP32Status(routeID: SectionAssembler.parseInteger(UInt32.self, from: statusBytes, at: 0),
                           completeSections: completeSections,
                           freeBytes: SectionAssembler.parseInteger(UInt32.self, from: statusBytes, at: 4),
                           framesPerSecond: statusBytes[8])
    }
}
