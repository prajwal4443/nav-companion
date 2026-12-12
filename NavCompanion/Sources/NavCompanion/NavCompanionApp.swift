import os
import SwiftUI

enum AppLog {
    /// Per-tick navigation trace; read it with `idevicesyslog -p NavCompanion | grep tick`.
    static let tick = Logger(subsystem: "com.example.NavCompanion", category: "tick")
}

@main
struct NavCompanionApp: App {
    @State private var session = NavigationSession()

    var body: some Scene {
        WindowGroup {
            ContentView(session: session)
        }
    }
}
