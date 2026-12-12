import Foundation
import Network

/// Expands a short link (maps.app.goo.gl/..., maps.apple/p/...) to the full Maps link it redirects to.
///
/// Some networks' DNS blocks maps.app.goo.gl (Jio points it at an address that never answers), so when the plain
/// request fails, this asks Google's DNS over HTTPS for the real address and reads the redirect from it directly.
enum ShortLinkExpander {
    private static let requestTimeoutSeconds: TimeInterval = 4
    private static let maxRedirects = 5

    enum ExpandError: LocalizedError {
        case noAddress(String)
        case noRedirect(String)

        var errorDescription: String? {
            switch self {
            case .noAddress(let host): "Could not find \(host)"
            case .noRedirect(let host): "\(host) did not open the shared place"
            }
        }
    }

    static func expandLink(_ link: URL) async throws -> URL {
        do {
            let expandedLink = try await expandWithSystemNetwork(link)
            ShareTrace.record("expanded (system network): \(expandedLink.absoluteString.prefix(200))")
            return expandedLink
        } catch {
            ShareTrace.record("system network failed: \(error.localizedDescription); trying Google DNS")
        }
        do {
            let expandedLink = try await expandBypassingDNS(link)
            ShareTrace.record("expanded (Google DNS): \(expandedLink.absoluteString.prefix(200))")
            return expandedLink
        } catch {
            ShareTrace.record("Google DNS path failed: \(error)")
            throw error
        }
    }

    // MARK: - Plain request

    /// Follows redirects one hop at a time and stops at the first link that names the place. Letting URLSession
    /// follow them all ends on Google's map page, whose link can hold only where the map is centred (near the
    /// requester, not the place).
    private static func expandWithSystemNetwork(_ link: URL) async throws -> URL {
        var currentLink = link
        for _ in 0..<maxRedirects {
            if SharedLinkParser.parseMapsLink(currentLink) != nil { break }
            let request = URLRequest(url: currentLink, timeoutInterval: requestTimeoutSeconds)
            let (_, response) = try await URLSession.shared.data(for: request, delegate: RedirectBlocker.shared)
            guard let location = (response as? HTTPURLResponse)?.value(forHTTPHeaderField: "Location"),
                  let nextLink = URL(string: location, relativeTo: currentLink)?.absoluteURL else { break }
            ShareTrace.record("redirect: \(nextLink.absoluteString.prefix(200))")
            currentLink = readConsentTarget(nextLink)
        }
        return currentLink
    }

    /// Google may stop at its cookie-consent page, which carries the real link as `continue`.
    private static func readConsentTarget(_ link: URL) -> URL {
        guard link.host?.hasPrefix("consent.") == true,
              let target = URLComponents(url: link, resolvingAgainstBaseURL: false)?
                  .queryItems?.first(where: { $0.name == "continue" })?.value.flatMap(URL.init(string:)) else { return link }
        return target
    }

    // MARK: - Around blocked DNS

    /// Follows redirects by hand: each hop's host is looked up with Google's DNS and asked over TLS (certificate
    /// still checked against the host name) for its `Location`.
    private static func expandBypassingDNS(_ link: URL) async throws -> URL {
        var currentLink = link
        for _ in 0..<maxRedirects {
            guard let host = currentLink.host, SharedLinkParser.parseMapsLink(currentLink) == nil else { break }
            let address = try await lookupAddressWithGoogleDNS(host: host)
            ShareTrace.record("\(host) is \(address) (Google DNS)")
            guard let location = try await fetchRedirectLocation(of: currentLink, host: host, address: address),
                  let nextLink = URL(string: location, relativeTo: currentLink)?.absoluteURL else {
                throw ExpandError.noRedirect(host)
            }
            currentLink = readConsentTarget(nextLink)
        }
        return currentLink
    }

    /// The host's IPv4 address from Google's DNS-over-HTTPS (dns.google answers even where the network's DNS lies).
    private static func lookupAddressWithGoogleDNS(host: String) async throws -> String {
        var components = URLComponents(string: "https://dns.google/resolve")!
        components.queryItems = [URLQueryItem(name: "name", value: host), URLQueryItem(name: "type", value: "A")]
        let request = URLRequest(url: components.url!, timeoutInterval: requestTimeoutSeconds)
        let (body, _) = try await URLSession.shared.data(for: request)
        struct DNSAnswer: Decodable {
            let type: Int
            let data: String
        }
        struct DNSResponse: Decodable {
            let Answer: [DNSAnswer]?  // swiftlint:disable:this identifier_name
        }
        let response = try JSONDecoder().decode(DNSResponse.self, from: body)
        guard let address = response.Answer?.first(where: { $0.type == 1 })?.data else { throw ExpandError.noAddress(host) }
        return address
    }

    /// One HTTPS GET request (headers only are read) to `address`, with `host` as the TLS server name and Host header; returns `Location`.
    private static func fetchRedirectLocation(of link: URL, host: String, address: String) async throws -> String? {
        let tlsOptions = NWProtocolTLS.Options()
        sec_protocol_options_set_tls_server_name(tlsOptions.securityProtocolOptions, host)
        let parameters = NWParameters(tls: tlsOptions)
        let connection = NWConnection(host: NWEndpoint.Host(address), port: 443, using: parameters)
        var path = link.path.isEmpty ? "/" : link.path
        if let query = link.query { path += "?" + query }
        let request = "GET \(path) HTTP/1.1\r\nHost: \(host)\r\nUser-Agent: NavCompanion\r\nConnection: close\r\n\r\n"
        let responseHead = try await exchange(Data(request.utf8), over: connection)
        for line in responseHead.components(separatedBy: "\r\n") {
            let parts = line.split(separator: ":", maxSplits: 1)
            if parts.count == 2, parts[0].lowercased() == "location" {
                return parts[1].trimmingCharacters(in: .whitespaces)
            }
        }
        return nil
    }

    /// Sends `request` once the connection is ready and returns the response headers (up to the blank line).
    private static func exchange(_ request: Data, over connection: NWConnection) async throws -> String {
        let exchange = ConnectionExchange(connection: connection, request: request)
        return try await withTaskCancellationHandler {
            try await exchange.run(timeoutSeconds: requestTimeoutSeconds)
        } onCancel: {
            connection.cancel()
        }
    }
}

/// Stops URLSession from following redirects, so each hop's Location can be read.
private final class RedirectBlocker: NSObject, URLSessionTaskDelegate, Sendable {
    static let shared = RedirectBlocker()

    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest) async -> URLRequest? {
        nil
    }
}

/// Drives one NWConnection request/response on its own queue and resumes the caller exactly once.
private final class ConnectionExchange: @unchecked Sendable {
    private let connection: NWConnection
    private let request: Data
    private let queue = DispatchQueue(label: "ShortLinkExpander")
    private var continuation: CheckedContinuation<String, Error>?
    private var received = Data()

    init(connection: NWConnection, request: Data) {
        self.connection = connection
        self.request = request
    }

    func run(timeoutSeconds: TimeInterval) async throws -> String {
        try await withCheckedThrowingContinuation { continuation in
            queue.async {
                self.continuation = continuation
                self.connection.stateUpdateHandler = { [self] state in
                    switch state {
                    case .ready:
                        connection.send(content: request, completion: .contentProcessed { error in
                            if let error { self.finish(.failure(error)) } else { self.receiveMore() }
                        })
                    case .failed(let error):
                        finish(.failure(error))
                    case .waiting(let error):
                        // Can be passing (iOS still evaluating the network); the timeout ends a real dead end.
                        ShareTrace.record("connection waiting: \(error)")
                    default:
                        break
                    }
                }
                self.connection.start(queue: self.queue)
                self.queue.asyncAfter(deadline: .now() + timeoutSeconds) {
                    self.finish(.failure(URLError(.timedOut)))
                }
            }
        }
    }

    private func receiveMore() {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 16_384) { [self] content, _, isComplete, error in
            if let content { received.append(content) }
            let text = String(decoding: received, as: UTF8.self)
            if let headEnd = text.range(of: "\r\n\r\n") {
                finish(.success(String(text[..<headEnd.lowerBound])))
            } else if let error {
                finish(.failure(error))
            } else if isComplete {
                finish(.success(text))
            } else {
                receiveMore()
            }
        }
    }

    /// Runs on `queue`; later calls (timeout after success, etc.) do nothing.
    private func finish(_ result: Result<String, Error>) {
        guard let continuation else { return }
        self.continuation = nil
        connection.cancel()
        continuation.resume(with: result)
    }
}
