import Foundation

/// Apps offered in the board's notification list before the board has seen them. iOS does not let an app list the
/// apps installed on the phone, so this is a fixed list of common ones; the board adds every other app it gets a
/// notification from. Keep the names in step with the firmware's PhoneNotification::lookupAppName.
enum NotificationAppCatalog {
    static let commonApps: [(bundleIdentifier: String, name: String)] = [
        ("com.apple.mobilephone", "Phone"), ("com.apple.MobileSMS", "Messages"), ("com.apple.facetime", "FaceTime"),
        ("com.apple.mobilemail", "Mail"), ("com.apple.mobilecal", "Calendar"), ("com.apple.reminders", "Reminders"),
        ("com.apple.mobiletimer", "Clock"), ("com.apple.Passbook", "Wallet"), ("com.apple.findmy", "Find My"),
        ("com.apple.Health", "Health"), ("com.apple.Home", "Home"),
        ("net.whatsapp.WhatsApp", "WhatsApp"), ("net.whatsapp.WhatsAppSMB", "WhatsApp Business"),
        ("ph.telegra.Telegraph", "Telegram"), ("org.whispersystems.signal", "Signal"),
        ("com.burbn.instagram", "Instagram"), ("com.facebook.Facebook", "Facebook"),
        ("com.facebook.Messenger", "Messenger"), ("com.atebits.Tweetie2", "X"), ("com.linkedin.LinkedIn", "LinkedIn"),
        ("com.toyopagroup.picaboo", "Snapchat"), ("com.reddit.Reddit", "Reddit"), ("com.hammerandchisel.discord", "Discord"),
        ("com.google.Gmail", "Gmail"), ("com.microsoft.Office.Outlook", "Outlook"), ("com.google.calendar", "Google Calendar"),
        ("com.tinyspeck.chatlyio", "Slack"), ("com.microsoft.skype.teams", "Teams"), ("us.zoom.videomeetings", "Zoom"),
        ("com.google.ios.youtube", "YouTube"), ("com.spotify.client", "Spotify"), ("com.netflix.Netflix", "Netflix"),
        ("com.google.Maps", "Google Maps"), ("com.ubercab.UberClient", "Uber"), ("com.amazon.Amazon", "Amazon"),
        ("com.phonepe.PhonePeApp", "PhonePe"), ("com.google.paisa", "Google Pay"), ("com.one97.paytm", "Paytm"),
        ("com.truesoftware.TrueCallerOther", "Truecaller"),
        ("com.appflipkart.flipkart", "Flipkart"), ("bike.rapido.customer", "Rapido"),
        ("com.urbanclap.customer", "Urban Company"), ("com.bigbasket.mobileapp", "bigbasket"),
        ("com.qatarairways.qrmobile", "Qatar Airways"), ("finance.global.travel.niyo", "Niyo"),
    ]

    private static let namesByBundleIdentifier = Dictionary(uniqueKeysWithValues: commonApps.map { ($0.bundleIdentifier, $0.name) })

    private static let genericParts: Set<String> = ["customer", "mobileapp", "app", "ios", "iphone", "mobile", "client",
                                                    "consumer", "user", "prod", "release"]

    /// The catalogue name, else the last part of the identifier that is not a generic word ("bike.rapido.customer" ->
    /// "Rapido"), capitalised. Same rule as the firmware.
    static func lookupAppName(_ bundleIdentifier: String) -> String {
        if let name = namesByBundleIdentifier[bundleIdentifier] { return name }
        let parts = bundleIdentifier.split(separator: ".").map(String.init)
        let name = parts.last { !genericParts.contains($0.lowercased()) } ?? parts.last ?? bundleIdentifier
        return name.prefix(1).uppercased() + name.dropFirst()
    }
}
