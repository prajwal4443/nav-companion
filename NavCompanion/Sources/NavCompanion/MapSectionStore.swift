import Foundation

/// The ESP32's rolling window of map sections inside a fixed flash budget (simulated in the app).
/// One route at a time; sections behind the rider are dropped first, then the farthest-ahead ones.
struct MapSectionStore: Sendable {
    static let budgetBytes = 1_500_000
    /// Sections kept behind the rider's section.
    static let sectionsKeptBehind = 1

    private struct StoredSection: Sendable {
        var section: MapSection
        var encodedSize: Int
    }

    let budget: Int
    private var storedSections: [UInt16: StoredSection] = [:]
    private var currentRouteID: UInt32?
    private var riderSection: UInt16 = 0
    private var usedBytes = 0

    init(budgetBytes: Int = MapSectionStore.budgetBytes) {
        budget = budgetBytes
    }

    var routeID: UInt32? {
        currentRouteID
    }

    var completeSectionIndices: Set<UInt16> {
        Set(storedSections.keys)
    }

    var freeBytes: Int {
        budget - usedBytes
    }

    func lookupSection(_ index: UInt16) -> MapSection? {
        storedSections[index]?.section
    }

    mutating func updateRiderSection(_ index: UInt16) {
        riderSection = index
        let oldestKept = Int(index) - Self.sectionsKeptBehind
        for storedIndex in Array(storedSections.keys) where Int(storedIndex) < oldestKept {
            removeSection(storedIndex)
        }
    }

    /// Stores `section`, replacing any stored section with the same index. A section of a different route always
    /// clears the store and resets the rider to 0 first. When the section can't fit even after evicting everything
    /// allowed, it is not stored and the sections of the current route are left unchanged.
    mutating func insertSection(_ section: MapSection, encodedSize: Int) {
        if currentRouteID != section.routeID {
            storedSections.removeAll()
            usedBytes = 0
            riderSection = 0
            currentRouteID = section.routeID
        }
        let replacedSize = storedSections[section.index]?.encodedSize ?? 0
        let bytesToFree = encodedSize - replacedSize - freeBytes
        var evictionPlan: [UInt16] = []
        if bytesToFree > 0 {
            guard let plan = planEvictions(toFree: bytesToFree, protecting: section.index) else { return }
            evictionPlan = plan
        }
        for evictedIndex in evictionPlan {
            removeSection(evictedIndex)
        }
        removeSection(section.index)
        storedSections[section.index] = StoredSection(section: section, encodedSize: encodedSize)
        usedBytes += encodedSize
    }

    private mutating func removeSection(_ index: UInt16) {
        guard let removed = storedSections.removeValue(forKey: index) else { return }
        usedBytes -= removed.encodedSize
    }

    /// Indices to evict, behind-the-rider first (oldest first), then farthest-ahead first. Never the rider's
    /// section or the one being inserted; ahead sections nearer than the inserted one are kept too, so a
    /// far-ahead insert can't push out sections the rider needs sooner. Nil when not enough can be freed.
    private func planEvictions(toFree bytesToFree: Int, protecting insertedIndex: UInt16) -> [UInt16]? {
        let candidates = storedSections.keys.filter { $0 != insertedIndex && $0 != riderSection }
        let behindRider = candidates.filter { $0 < riderSection }.sorted()
        let aheadFarthestFirst = candidates.filter { $0 > riderSection && $0 > insertedIndex }.sorted(by: >)
        var plan: [UInt16] = []
        var freedBytes = 0
        for index in behindRider + aheadFarthestFirst {
            guard freedBytes < bytesToFree else { break }
            plan.append(index)
            freedBytes += storedSections[index]?.encodedSize ?? 0
        }
        return freedBytes >= bytesToFree ? plan : nil
    }
}
