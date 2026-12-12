import Foundation

/// Rider position in the local frame (metres east / north) of one map section, as drawn by the ESP32.
struct RiderPose: Sendable, Equatable {
    var sectionIndex: UInt16
    var x: Double
    var y: Double
    var headingDegrees: Double
}

/// The simulated ESP32's own state: receives live packets and map chunks, keeps sections in its store, reports
/// status, and interpolates the rider pose between 1 Hz packets for ~10 fps drawing.
struct ESP32Core: Sendable {
    static let framesPerSecond: UInt8 = 10
    /// A pose glides from the previous packet's pose to the latest one over this long, from the latest packet's arrival.
    static let interpolationSeconds = 1.0

    private struct TimedPose: Sendable {
        var pose: RiderPose
        var receivedAt: Date
    }

    private(set) var latestFrame: NavFrame?
    private(set) var store = MapSectionStore()
    private var assembler = SectionAssembler()
    private var previousMapPose: TimedPose?
    private var latestMapPose: TimedPose?

    mutating func receiveLivePacket(_ packet: Data, now: Date) {
        guard let frame = try? NavPacketCodec.decodePacket(packet) else { return }
        latestFrame = frame
        guard frame.mode == .map, let sectionIndex = frame.sectionIndex.flatMap({ UInt16(exactly: $0) }),
              let localX = frame.localX, let localY = frame.localY, let heading = frame.headingDegrees else { return }
        store.updateRiderSection(sectionIndex)
        previousMapPose = latestMapPose
        latestMapPose = TimedPose(pose: RiderPose(sectionIndex: sectionIndex, x: Double(localX), y: Double(localY),
                                                  headingDegrees: Double(heading)),
                                  receivedAt: now)
    }

    mutating func receiveMapChunk(_ chunk: Data) {
        guard case .completed(let section, let encodedSize)? = assembler.receiveChunk(chunk) else { return }
        store.insertSection(section, encodedSize: encodedSize)
    }

    /// Nil until any section of a route has arrived.
    func buildStatus() -> ESP32Status? {
        guard let routeID = store.routeID else { return nil }
        return ESP32Status(routeID: routeID, completeSections: store.completeSectionIndices,
                           freeBytes: UInt32(clamping: max(0, store.freeBytes)),
                           framesPerSecond: ESP32Core.framesPerSecond)
    }

    /// The rider pose at `date`, in the local frame of the latest packet's section. Without a second map packet, or
    /// when a section origin needed to bridge a section change is unknown, it is the latest pose unchanged.
    func calculatePose(at date: Date) -> RiderPose? {
        guard let latest = latestMapPose else { return nil }
        guard let previous = previousMapPose,
              let previousInLatestFrame = convertPoseToSection(previous.pose, targetIndex: latest.pose.sectionIndex) else {
            return latest.pose
        }
        let elapsedSeconds = date.timeIntervalSince(latest.receivedAt)
        let fraction = min(max(elapsedSeconds / ESP32Core.interpolationSeconds, 0), 1)
        let headingDelta = GeoMath.normalizeAngleDelta(latest.pose.headingDegrees - previousInLatestFrame.headingDegrees)
        return RiderPose(sectionIndex: latest.pose.sectionIndex,
                         x: previousInLatestFrame.x + (latest.pose.x - previousInLatestFrame.x) * fraction,
                         y: previousInLatestFrame.y + (latest.pose.y - previousInLatestFrame.y) * fraction,
                         headingDegrees: GeoMath.normalizeBearing(previousInLatestFrame.headingDegrees
                                                                  + headingDelta * fraction))
    }

    /// Re-expresses `pose` in the local frame of section `targetIndex` through both section origins; nil when
    /// either section is not in the store.
    private func convertPoseToSection(_ pose: RiderPose, targetIndex: UInt16) -> RiderPose? {
        guard pose.sectionIndex != targetIndex else { return pose }
        guard let sourceSection = store.lookupSection(pose.sectionIndex),
              let targetSection = store.lookupSection(targetIndex) else { return nil }
        let geoPosition = MapSectionCodec.convertToGeo(LocalPoint(x: Int16(clamping: Int(pose.x.rounded())),
                                                                  y: Int16(clamping: Int(pose.y.rounded()))),
                                                       origin: sourceSection.origin)
        let offset = GeoMath.calculateLocalOffset(of: geoPosition, from: targetSection.origin)
        return RiderPose(sectionIndex: targetIndex, x: offset.east, y: offset.north,
                         headingDegrees: pose.headingDegrees)
    }
}
