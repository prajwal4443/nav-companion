import Foundation
import Observation

/// Supplies nearby roads from OpenFreeMap vector tiles (OpenStreetMap data served as static files from a CDN).
///
/// - When a route is loaded, every tile within `coverageRadiusMeters` of it is downloaded to the Caches
///   folder in route order, so the ride works without signal.
/// - While riding, tiles around the rider are loaded from disk (downloading first if missing) and decoded.
@MainActor
@Observable
final class NearbyRoadFetcher {
    nonisolated static let tileJSONURL = URL(string: "https://tiles.openfreemap.org/planet")!
    nonisolated static let savedTemplateKey = "openFreeMapTileURLTemplate"
    /// Visible screen area is ~300 m ahead and ~220 m to each side; this adds margin.
    static let coverageRadiusMeters = 450.0
    static let retryDelaySeconds: TimeInterval = 30
    /// Decoded tiles kept in memory (a dense city tile decodes to ~800 road lines).
    static let maxDecodedTiles = 12
    nonisolated static let tileExpirySeconds: TimeInterval = 30 * 24 * 3600

    var isEnabled = true
    private(set) var savedRouteTileCount = 0
    private(set) var routeTileCount = 0
    private(set) var isWorking = false
    private(set) var lastError: String?

    private struct TileJob: Equatable {
        let tile: MapTileKey
        /// false = only make sure it is saved on disk (route prefetch).
        let loadsIntoMemory: Bool
    }

    private var roadsByTile: [MapTileKey: [NearbyRoad]] = [:]
    private var routeTiles: Set<MapTileKey> = []
    private var pendingJobs: [TileJob] = []
    /// The job the worker is processing right now (not in `pendingJobs` any more, not finished yet).
    private var activeJob: TileJob?
    private var retryTimes: [MapTileKey: Date] = [:]
    /// Last known tile URL (saved for offline use); refreshed from TileJSON once per launch.
    private var tileURLTemplate: String?
    private var hasRefreshedTemplate = false
    private var workerTask: Task<Void, Never>?
    private let cacheDirectory: URL

    init() {
        let cachesDirectory = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
        cacheDirectory = cachesDirectory.appendingPathComponent("RoadTiles", isDirectory: true)
        tileURLTemplate = UserDefaults.standard.string(forKey: Self.savedTemplateKey)
        let directory = cacheDirectory
        Task {
            await Self.prepareCacheDirectory(directory)
        }
    }

    /// Queues download of every tile along the route (in route order) so the ride works offline.
    func prefetchTiles(along route: RoutePath) {
        let corridorTiles = MapTileGrid.findTilesAlongRoute(route, radiusMeters: Self.coverageRadiusMeters)
        routeTiles = Set(corridorTiles)
        routeTileCount = corridorTiles.count
        savedRouteTileCount = corridorTiles.filter { FileManager.default.fileExists(atPath: buildCachePath(for: $0).path) }.count
        guard isEnabled else { return }
        pendingJobs.removeAll { !$0.loadsIntoMemory }
        pendingJobs += corridorTiles.map { TileJob(tile: $0, loadsIntoMemory: false) }
        startWorkerIfNeeded()
    }

    /// Makes sure the tiles around the rider get decoded, ahead of any route prefetching.
    func requestMissingTiles(around position: GeoPoint, now: Date = Date()) {
        guard isEnabled else { return }
        let neededTiles = MapTileGrid.findTilesCovering(center: position, radiusMeters: Self.coverageRadiusMeters)
        let urgentJobs = neededTiles
            .filter { roadsByTile[$0] == nil && (retryTimes[$0].map { now >= $0 } ?? true) }
            .map { TileJob(tile: $0, loadsIntoMemory: true) }
            .filter { !pendingJobs.contains($0) && activeJob != $0 }
        guard !urgentJobs.isEmpty else { return }
        pendingJobs.insert(contentsOf: urgentJobs, at: 0)
        startWorkerIfNeeded()
    }

    /// Decoded roads around `position` (empty while tiles are still loading or when disabled).
    func collectRoads(around position: GeoPoint) -> [NearbyRoad] {
        guard isEnabled else { return [] }
        let neededTiles = MapTileGrid.findTilesCovering(center: position, radiusMeters: Self.coverageRadiusMeters)
        evictDecodedTiles(keeping: Set(neededTiles))
        return MapTileGrid.mergeRoads(fromTiles: neededTiles, cache: roadsByTile)
    }

    /// Buildings, roads and names of the given tiles, read from the disk cache only (tiles not saved yet
    /// are absent). Decoding runs off the main actor; a tile that fails to read or decode is skipped.
    func loadMapFeatures(for tiles: [MapTileKey]) async -> [MapTileKey: MapTileFeatures] {
        let tilePaths = tiles.map { (tile: $0, cachePath: buildCachePath(for: $0)) }
        return await Self.decodeSavedTiles(tilePaths)
    }

    private func startWorkerIfNeeded() {
        guard workerTask == nil else { return }
        isWorking = true
        workerTask = Task { [weak self] in
            while let job = self?.takeNextJob() {
                self?.activeJob = job
                await self?.processJob(job)
                self?.activeJob = nil
            }
            self?.workerTask = nil
            self?.isWorking = false
        }
    }

    private func takeNextJob() -> TileJob? {
        pendingJobs.isEmpty ? nil : pendingJobs.removeFirst()
    }

    private func processJob(_ job: TileJob) async {
        if job.loadsIntoMemory, roadsByTile[job.tile] != nil { return }
        let cachePath = buildCachePath(for: job.tile)
        let wasSaved = FileManager.default.fileExists(atPath: cachePath.path)
        if !job.loadsIntoMemory, wasSaved { return }
        do {
            let tileData: Data
            if wasSaved {
                tileData = try await Self.readTile(at: cachePath)
            } else {
                let template = try await resolveTileURLTemplate()
                tileData = try await Self.downloadTile(job.tile, template: template, savingTo: cachePath)
                if routeTiles.contains(job.tile) { savedRouteTileCount += 1 }
            }
            if job.loadsIntoMemory {
                roadsByTile[job.tile] = try await Self.decodeTile(tileData, tile: job.tile)
            }
            retryTimes[job.tile] = nil
            lastError = nil
        } catch {
            retryTimes[job.tile] = Date().addingTimeInterval(Self.retryDelaySeconds)
            lastError = "Road tile \(job.tile.x)/\(job.tile.y) failed: \(error.localizedDescription)"
        }
    }

    /// The tile URL contains a data version that changes over time, so fetch TileJSON once per launch;
    /// if that fails (offline), fall back to the last saved URL.
    private func resolveTileURLTemplate() async throws -> String {
        if hasRefreshedTemplate, let tileURLTemplate { return tileURLTemplate }
        do {
            let template = try await Self.fetchTileURLTemplate()
            tileURLTemplate = template
            hasRefreshedTemplate = true
            UserDefaults.standard.set(template, forKey: Self.savedTemplateKey)
            return template
        } catch {
            guard let tileURLTemplate else { throw error }
            return tileURLTemplate
        }
    }

    private func evictDecodedTiles(keeping neededTiles: Set<MapTileKey>) {
        guard roadsByTile.count > Self.maxDecodedTiles else { return }
        for tile in roadsByTile.keys where !neededTiles.contains(tile) {
            roadsByTile[tile] = nil
            if roadsByTile.count <= Self.maxDecodedTiles { break }
        }
    }

    private func buildCachePath(for tile: MapTileKey) -> URL {
        cacheDirectory.appendingPathComponent("\(MapTileGrid.zoom)_\(tile.x)_\(tile.y).pbf")
    }

    // MARK: - Off-main-actor work (network, disk, decoding)

    nonisolated private static func fetchTileURLTemplate() async throws -> String {
        let (tileJSONData, response) = try await URLSession.shared.data(from: tileJSONURL)
        try checkHTTPStatus(response)
        return try MapTileGrid.parseTileURLTemplate(fromTileJSON: tileJSONData)
    }

    nonisolated private static func downloadTile(_ tile: MapTileKey, template: String, savingTo cachePath: URL) async throws -> Data {
        guard let tileURL = MapTileGrid.buildTileURL(template: template, tile: tile) else {
            throw URLError(.badURL)
        }
        let (tileData, response) = try await URLSession.shared.data(from: tileURL)
        try checkHTTPStatus(response)
        try FileManager.default.createDirectory(
            at: cachePath.deletingLastPathComponent(), withIntermediateDirectories: true
        )
        try tileData.write(to: cachePath, options: .atomic)
        return tileData
    }

    nonisolated private static func readTile(at cachePath: URL) async throws -> Data {
        try Data(contentsOf: cachePath)
    }

    nonisolated private static func decodeTile(_ tileData: Data, tile: MapTileKey) async throws -> [NearbyRoad] {
        try VectorTileDecoder.decodeRoads(from: tileData, tile: tile)
    }

    nonisolated private static func decodeSavedTiles(
        _ tilePaths: [(tile: MapTileKey, cachePath: URL)]
    ) async -> [MapTileKey: MapTileFeatures] {
        var featuresByTile: [MapTileKey: MapTileFeatures] = [:]
        for (tile, cachePath) in tilePaths {
            guard let tileData = try? Data(contentsOf: cachePath),
                  let features = try? VectorTileDecoder.decodeMapFeatures(from: tileData, tile: tile) else { continue }
            featuresByTile[tile] = features
        }
        return featuresByTile
    }

    nonisolated private static func checkHTTPStatus(_ response: URLResponse) throws {
        guard let httpResponse = response as? HTTPURLResponse else { throw URLError(.badServerResponse) }
        guard httpResponse.statusCode == 200 else { throw TileDownloadError.httpStatus(httpResponse.statusCode) }
    }

    /// Creates the cache folder and deletes tiles older than 30 days. Best effort: a failure here
    /// only means old tiles stay on disk, and downloads create the folder themselves.
    nonisolated private static func prepareCacheDirectory(_ directory: URL) async {
        let fileManager = FileManager.default
        try? fileManager.createDirectory(at: directory, withIntermediateDirectories: true)
        let tileFiles = (try? fileManager.contentsOfDirectory(
            at: directory, includingPropertiesForKeys: [.contentModificationDateKey]
        )) ?? []
        let expiryDate = Date().addingTimeInterval(-tileExpirySeconds)
        for tileFile in tileFiles {
            let modifiedDate = try? tileFile.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate
            if let modifiedDate, modifiedDate < expiryDate {
                try? fileManager.removeItem(at: tileFile)
            }
        }
    }
}

enum TileDownloadError: LocalizedError {
    case httpStatus(Int)

    var errorDescription: String? {
        switch self {
        case .httpStatus(let code): "tile server HTTP \(code)"
        }
    }
}
