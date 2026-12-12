import UIKit
import UniformTypeIdentifiers

/// "NavCompanion" in the share sheet: takes the place shared from Google Maps / Apple Maps (a link, often with the
/// place's name) and opens the app with it as navcompanion://share?text=<shared text>; the app finds the place.
@objc(ShareViewController)
final class ShareViewController: UIViewController {
    private let statusLabel = UILabel()

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = .systemBackground
        statusLabel.text = "Opening NavCompanion…"
        statusLabel.numberOfLines = 0
        statusLabel.textAlignment = .center
        statusLabel.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(statusLabel)
        NSLayoutConstraint.activate([
            statusLabel.centerXAnchor.constraint(equalTo: view.centerXAnchor),
            statusLabel.centerYAnchor.constraint(equalTo: view.centerYAnchor),
            statusLabel.leadingAnchor.constraint(greaterThanOrEqualTo: view.leadingAnchor, constant: 24),
        ])
    }

    override func viewDidAppear(_ animated: Bool) {
        super.viewDidAppear(animated)
        // Opening the app walks the responder chain up to the application, so the view must be in its window first.
        Task { await forwardSharedText() }
    }

    private func forwardSharedText() async {
        let sharedText = await collectSharedText()
        guard !sharedText.isEmpty else {
            showFailure("Nothing to open: share a place from Google Maps or Apple Maps.")
            return
        }
        if let appURL = buildAppURL(sharedText: sharedText), openContainingApp(appURL) {
            extensionContext?.completeRequest(returningItems: nil)
            return
        }
        UIPasteboard.general.string = sharedText
        showFailure("Copied. Open NavCompanion, tap Search and then Paste.")
    }

    /// The shared item's text and link, text first ("Lalbagh Botanical Garden\nhttps://maps.app.goo.gl/...").
    private func collectSharedText() async -> String {
        var texts: [String] = []
        var links: [String] = []
        for case let item as NSExtensionItem in extensionContext?.inputItems ?? [] {
            if let contentText = item.attributedContentText?.string, !contentText.isEmpty { texts.append(contentText) }
            for provider in item.attachments ?? [] {
                if provider.hasItemConformingToTypeIdentifier(UTType.url.identifier),
                   let link = await loadText(from: provider, typeIdentifier: UTType.url.identifier) {
                    links.append(link)
                } else if provider.hasItemConformingToTypeIdentifier(UTType.plainText.identifier),
                          let text = await loadText(from: provider, typeIdentifier: UTType.plainText.identifier) {
                    texts.append(text)
                }
            }
        }
        // Drop a link that the text already contains, and repeated texts.
        var seen = Set<String>()
        let parts = texts + links.filter { link in !texts.contains { $0.contains(link) } }
        return parts.filter { seen.insert($0).inserted }.joined(separator: "\n")
    }

    private func loadText(from provider: NSItemProvider, typeIdentifier: String) async -> String? {
        await withCheckedContinuation { continuation in
            provider.loadItem(forTypeIdentifier: typeIdentifier, options: nil) { item, _ in
                switch item {
                case let url as URL: continuation.resume(returning: url.absoluteString)
                case let text as String: continuation.resume(returning: text)
                case let data as Data: continuation.resume(returning: String(data: data, encoding: .utf8))
                default: continuation.resume(returning: nil)
                }
            }
        }
    }

    /// Same link as the app's SharedPlaceResolver.buildShareURL (the extension does not link the app's code).
    private func buildAppURL(sharedText: String) -> URL? {
        var components = URLComponents()
        components.scheme = "navcompanion"
        components.host = "share"
        components.queryItems = [URLQueryItem(name: "text", value: sharedText)]
        return components.url
    }

    /// Extensions get no UIApplication.shared, but the application is still at the end of the responder chain.
    private func openContainingApp(_ url: URL) -> Bool {
        var responder: UIResponder? = self
        while let current = responder {
            if let application = current as? UIApplication {
                application.open(url, options: [:], completionHandler: nil)
                return true
            }
            responder = current.next
        }
        return false
    }

    private func showFailure(_ message: String) {
        let alert = UIAlertController(title: "NavCompanion", message: message, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "OK", style: .default) { [weak self] _ in
            self?.extensionContext?.completeRequest(returningItems: nil)
        })
        present(alert, animated: true)
    }
}
