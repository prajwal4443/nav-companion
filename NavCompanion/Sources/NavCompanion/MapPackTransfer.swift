import Foundation

/// Phone-side queue of map-section chunks for the ESP32: decides what to write next and re-sends unconfirmed sections.
/// The window is the sections from the rider's index onward that fit in the ESP32 budget, sent in ascending index.
struct MapPackTransfer {
    static let resendAfterSeconds: TimeInterval = 5

    private struct SectionProgress {
        var chunks: [Data]
        var takenChunkCount = 0
        var sentAt: Date?
    }

    let routeID: UInt32
    let spans: [SectionSpan]
    private let sections: [MapSection]
    private let encodedSizes: [Int]
    private var riderSection: UInt16 = 0
    private var confirmedSections: Set<UInt16> = []
    private var progressBySection: [UInt16: SectionProgress] = [:]

    init(routeID: UInt32, sections: [MapSection]) {
        self.routeID = routeID
        self.sections = sections
        spans = sections.map {
            SectionSpan(index: $0.index, startDistance: $0.startDistance, endDistance: $0.endDistance, origin: $0.origin)
        }
        encodedSizes = sections.map { MapSectionCodec.encodeSection($0).count }
    }

    var confirmedSectionCount: Int {
        confirmedSections.count
    }

    mutating func updateRiderSection(_ index: UInt16) {
        riderSection = index
    }

    /// The latest status replaces the confirmed set, so a section the ESP32 dropped becomes eligible again.
    /// No status (a board that just restarted) or another route's status means the board holds none of this pack.
    mutating func applyStatus(_ status: ESP32Status?, now: Date) {
        guard let status, status.routeID == routeID else {
            confirmedSections = []
            return
        }
        confirmedSections = status.completeSections
    }

    /// Returns the next chunks in order, totalling at most `maxBytes`. The first chunk is returned even if it alone
    /// exceeds `maxBytes`, so a small budget can never stall the transfer.
    mutating func takeNextChunks(maxBytes: Int, now: Date) -> [Data] {
        var takenChunks: [Data] = []
        var takenBytes = 0
        for windowSection in findWindowSections() where !confirmedSections.contains(windowSection.index) {
            var progress = progressBySection[windowSection.index] ?? SectionProgress(
                chunks: MapChunker.splitSection(MapSectionCodec.encodeSection(windowSection),
                                                routeID: routeID, sectionIndex: windowSection.index))
            if let sentAt = progress.sentAt, now.timeIntervalSince(sentAt) >= MapPackTransfer.resendAfterSeconds {
                progress.takenChunkCount = 0
                progress.sentAt = nil
            }
            while progress.takenChunkCount < progress.chunks.count {
                let nextChunk = progress.chunks[progress.takenChunkCount]
                if !takenChunks.isEmpty && takenBytes + nextChunk.count > maxBytes { break }
                takenChunks.append(nextChunk)
                takenBytes += nextChunk.count
                progress.takenChunkCount += 1
                if progress.takenChunkCount == progress.chunks.count { progress.sentAt = now }
            }
            let isSectionPending = progress.takenChunkCount < progress.chunks.count
            progressBySection[windowSection.index] = progress
            if isSectionPending { break }
        }
        return takenChunks
    }

    /// Sections from the rider's index onward, as many (contiguous, ascending) as fit in the ESP32 budget.
    private func findWindowSections() -> [MapSection] {
        var windowSections: [MapSection] = []
        var windowBytes = 0
        for (section, encodedSize) in zip(sections, encodedSizes) where section.index >= riderSection {
            guard windowBytes + encodedSize <= MapSectionStore.budgetBytes else { break }
            windowSections.append(section)
            windowBytes += encodedSize
        }
        return windowSections
    }
}
